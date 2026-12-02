"""Tests for REC, the context-seeded recommendation command."""

import pytest

from lib.assertions import assert_error, explain_rows, parse_results, result_ids
from lib.ids import unique_id
from lib.nvecd_client import explore_rows
from lib.nvecd_http import explored_rows


@pytest.fixture
def ids(new_item):
    """Ids unique to one test, so the shared server's earlier state never leaks in."""
    names = {name: new_item(f"rec_{name}") for name in ("a", "b", "c", "novec")}
    names.update({name: unique_id(f"rec_{name}") for name in ("ctx", "user")})
    return names


@pytest.mark.commands
class TestRec:
    @pytest.fixture(autouse=True)
    def setup_data(self, nvecd, ids):
        """Co-occurrence a-b (100*90) and a-c (100*80) in one context; vectors on a, b, c."""
        for item, score in (("a", 100), ("b", 90), ("c", 80)):
            assert nvecd.event(ids["ctx"], ids[item], score) == "OK EVENT"
        assert nvecd.vecset(ids["a"], [1.0, 0.0, 0.0]) == "OK VECSET"
        assert nvecd.vecset(ids["b"], [0.9, 0.1, 0.0]) == "OK VECSET"
        assert nvecd.vecset(ids["c"], [0.5, 0.5, 0.0]) == "OK VECSET"

    @pytest.mark.parametrize("mode", ["events", "vectors", "fusion"])
    def test_single_seed_matches_sim(self, nvecd, ids, mode):
        """With one id in the buffer, REC answers exactly what SIM on that id answers."""
        assert nvecd.event(ids["user"], ids["a"], 100) == "OK EVENT"
        assert nvecd.rec(ids["user"], 100, mode=mode) == nvecd.sim(ids["a"], 100, mode=mode)

    def test_unknown_context_is_empty(self, nvecd, ids):
        assert nvecd.rec(unique_id("rec_unknown"), 10) == "OK RESULTS 0\r\nEND"

    def test_seen_items_are_excluded_by_default(self, nvecd, ids):
        assert nvecd.event(ids["user"], ids["a"], 100) == "OK EVENT"
        assert nvecd.event(ids["user"], ids["b"], 100) == "OK EVENT"
        found = result_ids(nvecd.rec(ids["user"], 100, mode="events"))
        assert ids["a"] not in found
        assert ids["b"] not in found
        assert ids["c"] in found

    def test_exclude_seen_off_returns_buffered_items(self, nvecd, ids):
        assert nvecd.event(ids["user"], ids["a"], 100) == "OK EVENT"
        assert nvecd.event(ids["user"], ids["b"], 100) == "OK EVENT"
        found = result_ids(nvecd.rec(ids["user"], 100, mode="events", exclude_seen=False))
        # b is a neighbour of the seed a, and a of the seed b.
        assert ids["a"] in found
        assert ids["b"] in found

    def test_exclude_drops_named_ids(self, nvecd, ids):
        assert nvecd.event(ids["user"], ids["a"], 100) == "OK EVENT"
        found = result_ids(nvecd.rec(ids["user"], 100, mode="events", exclude=[ids["b"]]))
        assert found == [ids["c"]]

    def test_vectors_mode_without_vector_seeds_is_empty(self, nvecd, ids):
        """Seeds without a vector leave nothing to search with, which is not an error."""
        assert nvecd.event(ids["user"], ids["novec"], 100) == "OK EVENT"
        assert nvecd.rec(ids["user"], 10, mode="vectors") == "OK RESULTS 0\r\nEND"

    def test_explain_lists_components_and_seeds(self, nvecd, ids):
        assert nvecd.event(ids["user"], ids["a"], 100) == "OK EVENT"
        resp = nvecd.rec(ids["user"], 100, mode="events", explain=True)
        rows = parse_results(resp)
        explained = explain_rows(resp)
        assert len(explained) == len(rows)
        for (item, _), line in zip(rows, explained, strict=True):
            fields = line.split()
            assert fields[0] == item, resp
            keys = dict(field.split("=", 1) for field in fields[1:])
            assert "event_score" in keys, line
            assert "vector_score" not in keys, line
            assert keys["seeds"] == ids["a"], line

    def test_explain_on_an_empty_result_is_an_empty_block(self, nvecd, ids):
        resp = nvecd.rec(unique_id("rec_unknown"), 10, explain=True)
        assert resp is not None
        assert resp.replace("\r\n", "\n") == "OK RESULTS 0\n# EXPLAIN 0\nEND", resp

    def test_explain_off_appends_nothing(self, nvecd, ids):
        assert nvecd.event(ids["user"], ids["a"], 100) == "OK EVENT"
        resp = nvecd.rec(ids["user"], 100, mode="events", explain=False)
        assert "# EXPLAIN" not in resp, resp

    def test_an_operand_spelled_like_explain_is_not_the_option(self, nvecd):
        """Operand slots hold ids even when they read explain=on, so no EXPLAIN block follows."""
        assert nvecd.tcp_command("REC explain=on 1") == "OK RESULTS 0\r\nEND"
        assert nvecd.tcp_command("SIM explain=on 1 mode=events") == "OK RESULTS 0\r\nEND"

    def test_seeds_limits_the_seed_count(self, nvecd, ids, new_item):
        """max_seeds=1 keeps only the latest arrival, so only its neighbours score."""
        early, early_peer = new_item("rec_early"), new_item("rec_early_peer")
        late, late_peer = new_item("rec_late"), new_item("rec_late_peer")
        for ctx, pair in (
            (unique_id("rec_ctx_early"), (early, early_peer)),
            (unique_id("rec_ctx_late"), (late, late_peer)),
        ):
            for item in pair:
                assert nvecd.event(ctx, item, 100) == "OK EVENT"
        assert nvecd.event(ids["user"], early, 100) == "OK EVENT"
        assert nvecd.event(ids["user"], late, 100) == "OK EVENT"

        assert result_ids(nvecd.rec(ids["user"], 100, mode="events", seeds=1)) == [late_peer]
        assert sorted(result_ids(nvecd.rec(ids["user"], 100, mode="events"))) == sorted(
            [early_peer, late_peer]
        )

    def test_requires_a_context_and_top_k(self, nvecd):
        assert_error(
            nvecd.tcp_command("REC"),
            "SYNTAX",
            "REC requires at least 2 arguments: <ctx> <top_k>",
        )
        assert_error(
            nvecd.tcp_command("REC only_ctx"),
            "SYNTAX",
            "REC requires at least 2 arguments: <ctx> <top_k>",
        )

    def test_rejects_an_unknown_option(self, nvecd, ids):
        assert_error(
            nvecd.tcp_command(f"REC {ids['user']} 5 bogus=1"),
            "SYNTAX",
            "Invalid REC option: bogus=1",
        )

    def test_rejects_a_bad_on_off_value(self, nvecd, ids):
        assert_error(
            nvecd.tcp_command(f"REC {ids['user']} 5 exclude_seen=maybe"),
            "ARG",
            "Invalid exclude_seen value: maybe (must be true, false, on, off, yes, no, 1 or 0)",
        )

    def test_rejects_seeds_out_of_range(self, nvecd, ids):
        assert_error(
            nvecd.tcp_command(f"REC {ids['user']} 5 max_seeds=0"),
            "ARG",
            "Invalid max_seeds value: 0 (must be between 1 and 10000)",
        )

    def test_rec_ranking_options(self, nvecd, nvecd_http, ids):
        """One seed answers as SIM on it in every mode, events_norm and fusion combination."""
        assert nvecd.event(ids["user"], ids["a"], 100) == "OK EVENT"
        # events_norm applies to events and fusion, fusion_method to fusion only.
        for mode, norms, fusions in (
            ("events", ("none", "popularity"), (None,)),
            ("vectors", (None,), (None,)),
            ("fusion", ("none", "popularity"), ("linear", "rrf")),
        ):
            for events_norm in norms:
                for fusion in fusions:
                    options = {"mode": mode, "events_norm": events_norm, "fusion": fusion}
                    rec = nvecd.rec(ids["user"], 100, **options)
                    assert rec == nvecd.sim(ids["a"], 100, **options), options

        message = "Invalid fusion_method value: bm25 (must be linear or rrf)"
        assert_error(nvecd.tcp_command(f"REC {ids['user']} 5 fusion_method=bm25"), "ARG", message)
        status, payload = nvecd_http.rec(ids["user"], 5, fusion_method="bm25")
        assert status == 400, payload
        assert payload["error"] == message
        assert payload["code"] == "ARG"

        # TCP ignores the case of an enum value; HTTP does not.
        assert result_ids(nvecd.tcp_command(f"REC {ids['user']} 5 fusion_method=RRF"))
        status, payload = nvecd_http.rec(ids["user"], 5, fusion_method="RRF")
        assert status == 400, payload
        assert payload["error"] == "Invalid fusion_method value: RRF (must be linear or rrf)"

    def _cold_items(self, nvecd, new_item):
        """Two vectors near the seed a with no events, so their popularity is 0."""
        cold = [new_item("rec_cold1"), new_item("rec_cold2")]
        assert nvecd.vecset(cold[0], [0.95, 0.05, 0.0]) == "OK VECSET"
        assert nvecd.vecset(cold[1], [0.8, 0.2, 0.0]) == "OK VECSET"
        return cold

    def test_rec_explore_block(self, nvecd, ids, new_item):
        self._cold_items(nvecd, new_item)
        assert nvecd.event(ids["user"], ids["a"], 100) == "OK EVENT"
        top_k = 4
        unexplored = parse_results(nvecd.rec(ids["user"], top_k, mode="events"))
        assert explore_rows(nvecd.rec(ids["user"], top_k, mode="events")) is None

        # ratio 0 reserves no slot: the block is present and empty, the results unchanged.
        resp = nvecd.rec(ids["user"], top_k, mode="events", explore=(0, 0))
        assert explore_rows(resp) == []
        assert parse_results(resp) == unexplored

        # ratio 0.5 of 4 reserves 2 slots, filled by items without popularity.
        resp = nvecd.rec(ids["user"], top_k, mode="events", explore=(0.5, 0))
        results = parse_results(resp)
        explored = explore_rows(resp)
        assert len(explored) == 2, resp
        assert results == unexplored[: min(len(unexplored), top_k - len(explored))]
        assert not {item for item, _ in explored} & {item for item, _ in unexplored}, resp
        assert ids["a"] not in {item for item, _ in explored}, resp
        scores = [score for _, score in explored]
        assert scores == sorted(scores, reverse=True), resp

        # A context without seeds still answers the block.
        empty = nvecd.rec(unique_id("rec_unknown"), top_k, explore=(0.5, 0))
        assert empty is not None
        assert empty.replace("\r\n", "\n") == "OK RESULTS 0\n# EXPLORE 0\nEND", empty

        message = "explore ratio 1.5 is out of range (0 to 1)"
        assert_error(nvecd.tcp_command(f"REC {ids['user']} 5 explore=1.5:0"), "ARG", message)
        assert_error(
            nvecd.tcp_command(f"REC {ids['user']} 5 explore=0.1"),
            "ARG",
            "Invalid explore value: 0.1 (expected <ratio>:<max_popularity>)",
        )

    def test_rec_explain_with_explore(self, nvecd, ids, new_item):
        """EXPLAIN covers the kept main rows only, and the EXPLORE block follows it."""
        self._cold_items(nvecd, new_item)
        assert nvecd.event(ids["user"], ids["a"], 100) == "OK EVENT"
        top_k = 4
        unexplained = nvecd.rec(ids["user"], top_k, mode="events", explore=(0.5, 0))
        resp = nvecd.rec(ids["user"], top_k, mode="events", explain=True, explore=(0.5, 0))
        rows = parse_results(resp)
        assert rows == parse_results(unexplained)
        explained = explain_rows(resp)
        assert [line.split()[0] for line in explained] == [item for item, _ in rows], resp
        explored = explore_rows(resp)
        assert explored == explore_rows(unexplained), resp
        assert len(explored) == 2, resp
        lines = resp.replace("\r\n", "\n").split("\n")
        assert lines.index(f"# EXPLAIN {len(rows)}") < lines.index("# EXPLORE 2"), resp

    def test_rec_explore_block_http(self, nvecd, nvecd_http, ids, new_item):
        self._cold_items(nvecd, new_item)
        assert nvecd.event(ids["user"], ids["a"], 100) == "OK EVENT"
        top_k = 4
        status, plain = nvecd_http.rec(ids["user"], top_k, mode="events")
        assert status == 200, plain
        assert explored_rows(plain) is None
        unexplored = plain["results"]

        status, payload = nvecd_http.rec(ids["user"], top_k, explore=(0, 0), mode="events")
        assert status == 200, payload
        assert explored_rows(payload) == []
        assert payload["results"] == unexplored

        status, payload = nvecd_http.rec(ids["user"], top_k, explore=(0.5, 0), mode="events")
        assert status == 200, payload
        explored = explored_rows(payload)
        assert len(explored) == 2, payload
        assert payload["count"] == len(payload["results"])
        assert payload["results"] == unexplored[: min(len(unexplored), top_k - len(explored))]
        assert not {item for item, _ in explored} & {row["id"] for row in unexplored}, payload

        # The TCP answer for the same request carries the same explored rows.
        tcp_explored = explore_rows(nvecd.rec(ids["user"], top_k, mode="events", explore=(0.5, 0)))
        assert [item for item, _ in tcp_explored] == [item for item, _ in explored]

        message = "explore ratio 1.5 is out of range (0 to 1)"
        assert_error(nvecd.tcp_command(f"REC {ids['user']} 5 explore=1.5:0"), "ARG", message)
        status, payload = nvecd_http.rec(ids["user"], 5, explore=(1.5, 0))
        assert status == 400, payload
        assert payload["error"] == message
        assert payload["code"] == "ARG"
