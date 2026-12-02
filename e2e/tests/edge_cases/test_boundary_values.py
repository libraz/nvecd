"""Tests for boundary values at the edges of the documented parameter ranges."""

import pytest

from lib.assertions import assert_error


@pytest.mark.edge_cases
class TestBoundaryValues:
    """EVENT scores are documented as integers in the inclusive range 0-100."""

    def test_event_score_lower_bound_accepted(self, nvecd):
        resp = nvecd.event("boundary_ctx", "item_zero", 0)
        assert resp is not None
        assert resp.startswith("OK"), resp

    def test_event_score_upper_bound_accepted(self, nvecd):
        resp = nvecd.event("boundary_ctx", "item_hundred", 100)
        assert resp is not None
        assert resp.startswith("OK"), resp

    def test_event_negative_score(self, nvecd):
        resp = nvecd.event("boundary_ctx", "item_neg", -100)
        assert resp is not None
        assert resp.startswith("ERROR"), resp
        assert "Score must be in range [0, 100]" in resp

    def test_event_score_just_above_upper_bound(self, nvecd):
        resp = nvecd.event("boundary_ctx", "item_101", 101)
        assert resp is not None
        assert resp.startswith("ERROR"), resp
        assert "Score must be in range [0, 100]" in resp

    def test_event_large_score(self, nvecd):
        resp = nvecd.event("boundary_ctx", "item_large", 999999)
        assert resp is not None
        assert resp.startswith("ERROR"), resp

    def test_sim_top_k_zero(self, nvecd):
        """top_k is documented as > 0, so zero is rejected at parse time."""
        resp = nvecd.sim("any_item", 0, mode="events")
        assert resp is not None
        assert resp.startswith("ERROR"), resp
        assert "top_k must be positive" in resp

    def test_sim_top_k_negative(self, nvecd):
        resp = nvecd.sim("any_item", -1, mode="events")
        assert resp is not None
        assert resp.startswith("ERROR"), resp
        assert "top_k must be positive" in resp

    def test_long_item_id(self, nvecd):
        """Item IDs carry no documented length limit, so a long one is stored."""
        long_id = "x" * 200
        resp = nvecd.event("long_id_ctx", long_id, 50)
        assert resp is not None
        assert resp.startswith("OK"), resp

        # The ID must survive intact rather than being silently truncated: a
        # co-occurring item in the same context lists it back verbatim.
        assert nvecd.event("long_id_ctx", "long_id_peer", 50).startswith("OK")
        results = nvecd.sim("long_id_peer", 10, mode="events")
        assert results is not None
        assert results.startswith("OK RESULTS"), results
        assert long_id in results.split()


@pytest.mark.edge_cases
class TestExcludeAndBatchLimits:
    """An empty exclude list excludes nothing; the list is capped at 10000 ids."""

    def test_empty_exclude_is_accepted_over_tcp(self, nvecd):
        resp = nvecd.tcp_command("TOP 5 exclude=")
        assert resp is not None
        assert resp.startswith("OK RESULTS"), resp

    def test_empty_exclude_is_accepted_over_http(self, nvecd_http):
        status, payload = nvecd_http.post("/top", {"top_k": 5, "exclude": []})
        assert status == 200, payload
        assert payload["status"] == "ok"

    def test_exclude_accepts_ten_thousand_ids(self, nvecd):
        ids = "|".join(f"excl_{n}" for n in range(10000))
        resp = nvecd.tcp_command(f"TOP 5 exclude={ids}")
        assert resp is not None
        assert resp.startswith("OK RESULTS"), resp

    def test_exclude_rejects_more_than_ten_thousand_ids(self, nvecd):
        ids = "|".join(f"excl_{n}" for n in range(10001))
        assert_error(
            nvecd.tcp_command(f"TOP 5 exclude={ids}"),
            "ARG",
            "exclude accepts at most 10000 IDs, got 10001",
        )

    def test_exclude_cap_applies_over_http(self, nvecd_http):
        ids = [f"excl_{n}" for n in range(10001)]
        status, payload = nvecd_http.post("/top", {"top_k": 5, "exclude": ids})
        assert status == 400, payload
        assert payload["error"] == "exclude accepts at most 10000 IDs, got 10001"
        assert payload["code"] == "ARG"

    def test_empty_events_batch_is_accepted(self, nvecd_http):
        status, payload = nvecd_http.post("/events", {"events": []})
        assert status == 200, payload
        assert payload == {"status": "ok", "accepted": 0, "rejected": 0, "results": []}
