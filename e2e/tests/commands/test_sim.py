"""Tests for SIM command."""

import pytest

from lib.assertions import assert_error, explain_rows, parse_results, result_ids
from lib.ids import unique_id


@pytest.mark.commands
class TestSim:
    @pytest.fixture(autouse=True)
    def setup_data(self, nvecd):
        """Seed test data for similarity searches."""
        for item, score in (("sim_a", 100), ("sim_b", 90), ("sim_c", 80)):
            assert nvecd.event("sim_ctx", item, score) == "OK EVENT"
        assert nvecd.vecset("sim_a", [1.0, 0.0, 0.0]) == "OK VECSET"
        assert nvecd.vecset("sim_b", [0.9, 0.1, 0.0]) == "OK VECSET"
        assert nvecd.vecset("sim_c", [0.5, 0.5, 0.0]) == "OK VECSET"

    def test_sim_events(self, nvecd):
        # sim_a pairs with sim_b at 100*90 and with sim_c at 100*80.
        resp = nvecd.sim("sim_a", 10, mode="events")
        assert result_ids(resp) == ["sim_b", "sim_c"]

    def test_sim_vectors(self, nvecd):
        rows = dict(parse_results(nvecd.sim("sim_a", 100, mode="vectors")))
        ids = list(rows)
        assert "sim_a" not in ids
        assert ids.index("sim_b") < ids.index("sim_c")
        assert rows["sim_b"] == pytest.approx(0.9939, abs=1e-3)
        assert rows["sim_c"] == pytest.approx(0.7071, abs=1e-3)

    def test_sim_fusion(self, nvecd):
        ids = result_ids(nvecd.sim("sim_a", 100, mode="fusion"))
        assert "sim_a" not in ids
        assert ids.index("sim_b") < ids.index("sim_c")

    @pytest.mark.parametrize("mode", ["events", "vectors", "fusion"])
    def test_sim_unknown_id_is_empty(self, nvecd, mode):
        resp = nvecd.sim("nonexistent_item_xyz", 10, mode=mode)
        assert resp == "OK RESULTS 0\r\nEND"

    def test_sim_exclude_drops_named_ids(self, nvecd):
        assert result_ids(nvecd.sim("sim_a", 10, mode="events", exclude=["sim_b"])) == ["sim_c"]

    def test_sim_explain_block_follows_results(self, nvecd):
        resp = nvecd.sim("sim_a", 10, mode="events", explain=True)
        rows = parse_results(resp)
        explained = explain_rows(resp)
        assert [line.split()[0] for line in explained] == [item for item, _ in rows]
        assert all("seeds=" not in line for line in explained)  # seeds= belongs to REC only

    def test_sim_explain_off_and_repeated_option(self, nvecd):
        assert "# EXPLAIN" not in nvecd.tcp_command("SIM sim_a 10 mode=events explain=off")
        assert "# EXPLAIN" in nvecd.tcp_command("SIM sim_a 10 mode=events explain=on")
        for repeated in ("explain=on explain=off", "explain=off explain=on"):
            assert_error(
                nvecd.tcp_command(f"SIM sim_a 10 mode=events {repeated}"),
                "SYNTAX",
                "Duplicate SIM option: explain",
            )

    def test_sim_boolean_spellings_and_option_names_ignore_case(self, nvecd):
        for spelling in ("on", "ON", "True", "yes", "1"):
            assert "# EXPLAIN" in nvecd.tcp_command(f"SIM sim_a 10 mode=events explain={spelling}")
        for spelling in ("off", "False", "no", "0"):
            assert "# EXPLAIN" not in nvecd.tcp_command(
                f"SIM sim_a 10 mode=events explain={spelling}"
            )
        assert "# EXPLAIN" in nvecd.tcp_command("SIM sim_a 10 MODE=EVENTS Explain=On")

    def test_sim_rejects_a_bad_explain_value(self, nvecd):
        assert_error(
            nvecd.tcp_command("SIM sim_a 10 explain=2"),
            "ARG",
            "Invalid explain value: 2 (must be true, false, on, off, yes, no, 1 or 0)",
        )

    def test_simv_still_refuses_explain(self, nvecd):
        assert_error(
            nvecd.tcp_command("SIMV 10 explain=on 1 0 0"),
            "SYNTAX",
            "explain option is not supported",
        )

    def test_sim_diversify_caps_each_value(self, nvecd, new_item):
        query, top, second, other = (
            new_item(f"sim_div_{name}") for name in ("q", "top", "second", "other")
        )
        ctx = unique_id("sim_div_ctx")
        for item, score in ((query, 100), (top, 90), (second, 80), (other, 70)):
            assert nvecd.event(ctx, item, score) == "OK EVENT"
        for item, group in ((top, "x"), (second, "x"), (other, "y")):
            assert nvecd.metaset(item, {"group": group}) == "OK METASET"
        assert result_ids(nvecd.sim(query, 10, mode="events", diversify="group:1")) == [top, other]

    def test_sim_ranking_options(self, nvecd, nvecd_http):
        """Explicit defaults answer as the bare query; the other values keep the candidates."""
        # events_norm applies to events and fusion, fusion_method to fusion only.
        options_by_mode = {
            "events": {"events_norm": ("none", "popularity")},
            "vectors": {},
            "fusion": {"events_norm": ("none", "popularity"), "fusion": ("linear", "rrf")},
        }
        for mode, options in options_by_mode.items():
            plain = nvecd.sim("sim_a", 100, mode=mode)
            defaults = {name: values[0] for name, values in options.items()}
            assert nvecd.sim("sim_a", 100, mode=mode, **defaults) == plain
            others = {name: values[1] for name, values in options.items()}
            ranked = nvecd.sim("sim_a", 100, mode=mode, **others)
            assert sorted(result_ids(ranked)) == sorted(result_ids(plain)), mode
        # Reciprocal ranks with weights summing to one never exceed 1.
        fused = parse_results(nvecd.sim("sim_a", 100, mode="fusion", fusion="rrf"))
        assert all(0.0 < score <= 1.0 for _, score in fused), fused

        # One bad value is refused with the same text on both surfaces.
        for field, value, message in (
            (
                "events_norm",
                "zipf",
                "Invalid events_norm value: zipf (must be none or popularity)",
            ),
            (
                "fusion_method",
                "bm25",
                "Invalid fusion_method value: bm25 (must be linear or rrf)",
            ),
        ):
            assert_error(nvecd.tcp_command(f"SIM sim_a 10 {field}={value}"), "ARG", message)
            status, payload = nvecd_http.sim("sim_a", 10, **{field: value})
            assert status == 400, payload
            assert payload["error"] == message
            assert payload["code"] == "ARG"

        # TCP ignores the case of an enum value; HTTP does not.
        for field, value, allowed in (
            ("events_norm", "Popularity", "none or popularity"),
            ("fusion_method", "RRF", "linear or rrf"),
        ):
            assert result_ids(nvecd.tcp_command(f"SIM sim_a 10 {field}={value}"))
            status, payload = nvecd_http.sim("sim_a", 10, **{field: value})
            assert status == 400, payload
            assert payload["error"] == f"Invalid {field} value: {value} (must be {allowed})"
            assert payload["code"] == "ARG"
        assert_error(
            nvecd.tcp_command("SIMV 10 events_norm=popularity 1 0 0"),
            "SYNTAX",
            "Invalid SIMV option: events_norm=popularity",
        )
        assert_error(
            nvecd.tcp_command("SIM sim_a 10 explore=0.1:5"),
            "SYNTAX",
            "Invalid SIM option: explore=0.1:5",
        )
