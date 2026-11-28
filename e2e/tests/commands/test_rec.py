"""Tests for REC, the context-seeded recommendation command."""

from uuid import uuid4

import pytest

from lib.assertions import assert_error, explain_rows, parse_results, result_ids


@pytest.fixture
def ids(created_items):
    """Ids unique to one test, so the shared server's earlier state never leaks in."""
    tag = uuid4().hex
    names = {name: f"rec_{name}_{tag}" for name in ("a", "b", "c", "novec", "ctx", "user")}
    created_items.extend(names[item] for item in ("a", "b", "c", "novec"))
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
        assert nvecd.rec(f"rec_unknown_{uuid4().hex}", 10) == "OK RESULTS 0"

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
        assert nvecd.rec(ids["user"], 10, mode="vectors") == "OK RESULTS 0"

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
        resp = nvecd.rec(f"rec_unknown_{uuid4().hex}", 10, explain=True)
        assert resp is not None
        assert resp.replace("\r\n", "\n") == "OK RESULTS 0\n# EXPLAIN 0", resp

    def test_explain_off_appends_nothing(self, nvecd, ids):
        assert nvecd.event(ids["user"], ids["a"], 100) == "OK EVENT"
        resp = nvecd.rec(ids["user"], 100, mode="events", explain=False)
        assert "# EXPLAIN" not in resp, resp

    def test_an_operand_spelled_like_explain_is_not_the_option(self, nvecd):
        """Operand slots hold ids even when they read explain=on, so no EXPLAIN block follows."""
        assert nvecd.tcp_command("REC explain=on 1") == "OK RESULTS 0"
        assert nvecd.tcp_command("SIM explain=on 1 using=events") == "OK RESULTS 0"

    def test_seeds_limits_the_seed_count(self, nvecd, ids, created_items):
        """seeds=1 keeps only the latest arrival, so only its neighbours score."""
        tag = uuid4().hex
        early, early_peer = f"rec_early_{tag}", f"rec_early_peer_{tag}"
        late, late_peer = f"rec_late_{tag}", f"rec_late_peer_{tag}"
        created_items.extend((early, early_peer, late, late_peer))
        for ctx, pair in (
            (f"rec_ctx_early_{tag}", (early, early_peer)),
            (f"rec_ctx_late_{tag}", (late, late_peer)),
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
        assert_error(nvecd.tcp_command("REC"), "REC requires at least 2 arguments: <ctx> <top_k>")
        assert_error(
            nvecd.tcp_command("REC only_ctx"), "REC requires at least 2 arguments: <ctx> <top_k>"
        )

    def test_rejects_an_unknown_option(self, nvecd, ids):
        assert_error(
            nvecd.tcp_command(f"REC {ids['user']} 5 bogus=1"), "Invalid REC option: bogus=1"
        )

    def test_rejects_a_bad_on_off_value(self, nvecd, ids):
        assert_error(
            nvecd.tcp_command(f"REC {ids['user']} 5 exclude_seen=yes"),
            "Invalid exclude_seen value: yes (must be on or off)",
        )

    def test_rejects_seeds_out_of_range(self, nvecd, ids):
        assert_error(
            nvecd.tcp_command(f"REC {ids['user']} 5 seeds=0"),
            "Invalid seeds value: 0 (must be between 1 and 10000)",
        )
