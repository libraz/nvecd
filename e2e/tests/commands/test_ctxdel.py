"""Tests for CTXDEL, which deletes a context and retracts what it contributed.

The suite shares one server, so every context and item here is minted inside the
test that uses it. TOP is read through a metadata tag unique to the test.
"""

import pytest

from lib.assertions import assert_error, parse_results, result_ids
from lib.ids import unique_id


@pytest.fixture
def scene(nvecd, new_item):
    """Context ``ctx`` holds a, b and c; ``other`` holds a and d; ``third`` holds r.

    Popularity: a = 100 + 30, b = 80, c = 60, d = 50, r = 65 (every context is a
    single write per item, so states equal the scores sent).
    """
    tag = unique_id("ctxdel_suite")
    items = {name: new_item(f"ctxdel_{name}") for name in ("a", "b", "c", "d", "r")}
    ctx, other, third = (unique_id(f"ctxdel_{name}") for name in ("ctx", "other", "third"))
    for item in items.values():
        assert nvecd.metaset(item, {"suite": tag}) == "OK METASET"
    for context, writes in (
        (ctx, (("a", 100), ("b", 80), ("c", 60))),
        (other, (("a", 30), ("d", 50))),
        (third, (("r", 65),)),
    ):
        for name, score in writes:
            assert nvecd.event(context, items[name], score) == "OK EVENT"
    return {"items": items, "ctx": ctx, "other": other, "third": third, "tag": tag}


def popularity_order(nvecd, scene) -> list[str]:
    return result_ids(nvecd.top(100, filter_expr=f"suite:{scene['tag']}"))


@pytest.mark.commands
class TestCtxdel:
    def test_acknowledges_and_is_idempotent(self, nvecd, scene):
        assert nvecd.ctxdel(scene["ctx"]) == "OK CTXDEL"
        assert nvecd.ctxdel(scene["ctx"]) == "OK CTXDEL"

    def test_unknown_context_is_accepted(self, nvecd):
        assert nvecd.ctxdel(unique_id("ctxdel_unknown")) == "OK CTXDEL"

    def test_context_state_is_gone(self, nvecd, scene):
        """REC seeds from the context; with its states removed there is nothing to seed."""
        assert result_ids(nvecd.rec(scene["ctx"], 100, mode="events")) == [scene["items"]["d"]]
        assert nvecd.ctxdel(scene["ctx"]) == "OK CTXDEL"
        assert nvecd.rec(scene["ctx"], 100, mode="events") == "OK RESULTS 0\r\nEND"

    def test_co_occurrence_is_retracted(self, nvecd, scene):
        a, b, c, d = (scene["items"][name] for name in ("a", "b", "c", "d"))
        assert sorted(result_ids(nvecd.sim(a, 100, mode="events"))) == sorted([b, c, d])
        assert nvecd.ctxdel(scene["ctx"]) == "OK CTXDEL"
        # Only the pair a-d came from the context that survives.
        assert result_ids(nvecd.sim(a, 100, mode="events")) == [d]
        assert nvecd.sim(b, 100, mode="events") == "OK RESULTS 0\r\nEND"
        assert nvecd.sim(c, 100, mode="events") == "OK RESULTS 0\r\nEND"

    def test_popularity_is_retracted(self, nvecd, scene):
        a, b, c, d, r = (scene["items"][name] for name in ("a", "b", "c", "d", "r"))
        assert popularity_order(nvecd, scene) == [a, b, r, c, d]
        assert nvecd.ctxdel(scene["ctx"]) == "OK CTXDEL"
        # a keeps only the 30 the other context gave it; b and c lose everything.
        after = popularity_order(nvecd, scene)
        assert after == [r, d, a]
        assert b not in after
        assert c not in after

    def test_other_contexts_are_untouched(self, nvecd, scene):
        a, d = scene["items"]["a"], scene["items"]["d"]
        assert nvecd.ctxdel(scene["ctx"]) == "OK CTXDEL"
        found = result_ids(nvecd.rec(scene["other"], 100, mode="events", exclude_seen=False))
        assert sorted(found) == sorted([a, d])
        assert popularity_order(nvecd, scene) == [scene["items"]["r"], d, a]

    def test_the_context_is_usable_again(self, nvecd, scene):
        """A write after the deletion starts a fresh context (SET is not subject to the ADD window)."""
        a, b = scene["items"]["a"], scene["items"]["b"]
        assert nvecd.ctxdel(scene["ctx"]) == "OK CTXDEL"
        assert nvecd.event(scene["ctx"], a, 90, action="SET") == "OK EVENT"
        assert nvecd.event(scene["ctx"], b, 70, action="SET") == "OK EVENT"
        assert result_ids(nvecd.sim(b, 100, mode="events")) == [a]
        rows = parse_results(nvecd.top(100, filter_expr=f"suite:{scene['tag']}"))
        assert dict(rows)[b] > 0

    def test_requires_exactly_one_context(self, nvecd, scene):
        assert_error(nvecd.tcp_command("CTXDEL"), "SYNTAX", "CTXDEL requires 1 argument: <ctx>")
        assert_error(
            nvecd.tcp_command(f"CTXDEL {scene['ctx']} {scene['other']}"),
            "SYNTAX",
            "CTXDEL requires 1 argument: <ctx>",
        )


@pytest.mark.commands
class TestCtxdelHttp:
    def test_deletes_over_http_with_the_same_effect(self, nvecd, nvecd_http, scene):
        b = scene["items"]["b"]
        assert popularity_order(nvecd, scene).count(b) == 1
        assert nvecd_http.ctxdel(scene["ctx"]) == (200, {"status": "ok"})
        assert b not in popularity_order(nvecd, scene)
        assert nvecd.rec(scene["ctx"], 100, mode="events") == "OK RESULTS 0\r\nEND"

    def test_is_idempotent_and_accepts_an_unknown_context(self, nvecd_http, scene):
        assert nvecd_http.ctxdel(scene["ctx"]) == (200, {"status": "ok"})
        assert nvecd_http.ctxdel(scene["ctx"]) == (200, {"status": "ok"})
        assert nvecd_http.ctxdel(unique_id("ctxdel_unknown")) == (200, {"status": "ok"})

    def test_a_missing_or_malformed_ctx_is_400(self, nvecd_http):
        # A body without the field has the wrong shape; a value that is refused is an argument error.
        for body, code in (({}, "SYNTAX"), ({"ctx": ""}, "ARG"), ({"ctx": "has space"}, "ARG")):
            status, payload = nvecd_http.delete("/context", body)
            assert status == 400, (body, payload)
            assert "error" in payload
            assert payload["code"] == code, (body, payload)

    def test_requires_credentials(self, nvecd_http, scene):
        status, payload = nvecd_http.delete("/context", {"ctx": scene["ctx"]}, authenticated=False)
        assert (status, payload) == (
            401,
            {"error": "Authentication required", "code": "NOAUTH"},
        )
