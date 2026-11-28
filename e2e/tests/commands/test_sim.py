"""Tests for SIM command."""

from uuid import uuid4

import pytest

from lib.assertions import assert_error, explain_rows, parse_results, result_ids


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

    def test_sim_events_unknown_id_is_empty(self, nvecd):
        resp = nvecd.sim("nonexistent_item_xyz", 10, mode="events")
        assert resp == "OK RESULTS 0"

    @pytest.mark.parametrize("mode", ["vectors", "fusion"])
    def test_sim_unknown_id_is_an_error(self, nvecd, mode):
        resp = nvecd.sim("nonexistent_item_xyz", 10, mode=mode)
        assert_error(resp, "Query vector not found: nonexistent_item_xyz")

    def test_sim_exclude_drops_named_ids(self, nvecd):
        assert result_ids(nvecd.sim("sim_a", 10, mode="events", exclude=["sim_b"])) == ["sim_c"]

    def test_sim_explain_block_follows_results(self, nvecd):
        resp = nvecd.sim("sim_a", 10, mode="events", explain=True)
        rows = parse_results(resp)
        explained = explain_rows(resp)
        assert [line.split()[0] for line in explained] == [item for item, _ in rows]
        assert all("seeds=" not in line for line in explained)  # seeds= belongs to REC only

    def test_sim_explain_off_and_last_value_wins(self, nvecd):
        assert "# EXPLAIN" not in nvecd.tcp_command(
            "SIM sim_a 10 using=events explain=on explain=off"
        )
        assert "# EXPLAIN" in nvecd.tcp_command("SIM sim_a 10 using=events explain=off explain=on")

    def test_sim_rejects_a_bad_explain_value(self, nvecd):
        assert_error(
            nvecd.tcp_command("SIM sim_a 10 explain=1"),
            "Invalid explain value: 1 (must be on or off)",
        )

    def test_simv_still_refuses_explain(self, nvecd):
        assert_error(
            nvecd.tcp_command("SIMV 10 explain=on 1 0 0"), "explain option is not supported"
        )

    def test_sim_diversify_caps_each_value(self, nvecd, created_items):
        tag = uuid4().hex
        query, top, second, other = (
            f"sim_div_{name}_{tag}" for name in ("q", "top", "second", "other")
        )
        created_items.extend((query, top, second, other))
        ctx = f"sim_div_ctx_{tag}"
        for item, score in ((query, 100), (top, 90), (second, 80), (other, 70)):
            assert nvecd.event(ctx, item, score) == "OK EVENT"
        for item, group in ((top, "x"), (second, "x"), (other, "y")):
            assert nvecd.metaset(item, {"group": group}) == "OK METASET"
        assert result_ids(nvecd.sim(query, 10, mode="events", diversify="group:1")) == [top, other]
