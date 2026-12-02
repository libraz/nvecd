"""Tests for CTXGET and GET /context, which list the states a context currently holds.

The suite shares one server, so every context and item is minted inside the test
that uses it. Rows come oldest first: the head is the next state to be evicted.
"""

import pytest

from lib.assertions import assert_block, assert_error
from lib.ids import unique_id
from lib.nvecd_client import NvecdClient
from lib.nvecd_http import NvecdHttp

from conftest import NVECD_HOST


def tcp_states(resp: str | None) -> list[tuple[str, float, int]]:
    """Parse ``OK CTXGET <n>``, its n ``<id> <score> <timestamp>`` rows and END."""
    assert resp is not None
    header = resp.replace("\r\n", "\n").split("\n")[0]
    assert header.startswith("OK CTXGET "), resp
    count = int(header[len("OK CTXGET ") :])
    body = assert_block(resp, header)
    assert len(body) == count, resp
    rows = []
    for line in body:
        fields = line.split(" ")
        assert len(fields) == 3, line
        rows.append((fields[0], float(fields[1]), int(fields[2])))
    return rows


def http_states(nvecd_http: NvecdHttp, ctx: str) -> list[tuple[str, float, int]]:
    status, payload = nvecd_http.ctxget(ctx)
    assert status == 200, payload
    assert payload["status"] == "ok"
    assert payload["ctx"] == ctx
    assert payload["count"] == len(payload["states"])
    for state in payload["states"]:
        assert set(state) == {"id", "score", "timestamp"}, state
    return [(s["id"], float(s["score"]), int(s["timestamp"])) for s in payload["states"]]


@pytest.fixture
def scene(nvecd, new_item):
    """Context ``ctx`` written in the order a (100), b (60), c (30)."""
    items = {name: new_item(f"ctxget_{name}") for name in ("a", "b", "c")}
    ctx = unique_id("ctxget_ctx")
    for name, score in (("a", 100), ("b", 60), ("c", 30)):
        assert nvecd.event(ctx, items[name], score) == "OK EVENT"
    return {"items": items, "ctx": ctx}


@pytest.mark.commands
class TestCtxget:
    def test_rows_carry_id_score_and_timestamp_oldest_first(self, nvecd, scene):
        a, b, c = (scene["items"][name] for name in ("a", "b", "c"))
        rows = tcp_states(nvecd.ctxget(scene["ctx"]))
        assert [(item, score) for item, score, _ in rows] == [(a, 100.0), (b, 60.0), (c, 30.0)]
        stamps = [stamp for _, _, stamp in rows]
        assert all(stamp > 0 for stamp in stamps)
        assert stamps == sorted(stamps)

    def test_reply_is_end_terminated_with_a_count(self, nvecd, scene):
        resp = nvecd.ctxget(scene["ctx"])
        assert resp.startswith("OK CTXGET 3\r\n")
        assert resp.endswith("\r\nEND")

    def test_a_changed_state_moves_to_the_tail(self, nvecd, scene):
        a, b, c = (scene["items"][name] for name in ("a", "b", "c"))
        assert nvecd.event(scene["ctx"], a, 90, action="SET") == "OK EVENT"
        rows = tcp_states(nvecd.ctxget(scene["ctx"]))
        assert [(item, score) for item, score, _ in rows] == [(b, 60.0), (c, 30.0), (a, 90.0)]

    def test_reading_does_not_change_the_order(self, nvecd, scene):
        first = tcp_states(nvecd.ctxget(scene["ctx"]))
        second = tcp_states(nvecd.ctxget(scene["ctx"]))
        assert first == second
        assert [item for item, _, _ in first] == [scene["items"][n] for n in ("a", "b", "c")]

    def test_a_zero_score_state_is_listed(self, nvecd, scene):
        a = scene["items"]["a"]
        assert nvecd.event(scene["ctx"], a, 0, action="SET") == "OK EVENT"
        rows = dict((item, score) for item, score, _ in tcp_states(nvecd.ctxget(scene["ctx"])))
        assert rows.get(a) == 0.0

    def test_unknown_context_succeeds_with_no_rows(self, nvecd):
        assert nvecd.ctxget(unique_id("ctxget_unknown")) == "OK CTXGET 0\r\nEND"

    def test_a_deleted_context_is_empty(self, nvecd, scene):
        assert nvecd.ctxdel(scene["ctx"]) == "OK CTXDEL"
        assert tcp_states(nvecd.ctxget(scene["ctx"])) == []

    def test_requires_exactly_one_context(self, nvecd, scene):
        assert_error(nvecd.tcp_command("CTXGET"), "SYNTAX", "CTXGET requires 1 argument: <ctx>")
        assert_error(
            nvecd.tcp_command(f"CTXGET {scene['ctx']} extra"),
            "SYNTAX",
            "CTXGET requires 1 argument: <ctx>",
        )

    def test_is_readable_without_authentication(self, nvecd_process, scene):
        _, tcp_port, _ = nvecd_process
        anonymous = NvecdClient(host=NVECD_HOST, tcp_port=tcp_port)
        try:
            assert len(tcp_states(anonymous.ctxget(scene["ctx"]))) == 3
        finally:
            anonymous.close()

    def test_is_counted_in_info(self, nvecd, scene):
        before = nvecd.info().get("cmdstat_ctxget")
        nvecd.ctxget(scene["ctx"])
        after = nvecd.info().get("cmdstat_ctxget")
        assert after is not None
        assert before is None or after != before


@pytest.mark.commands
class TestCtxgetHttp:
    def test_matches_tcp(self, nvecd, nvecd_http, scene):
        assert http_states(nvecd_http, scene["ctx"]) == tcp_states(nvecd.ctxget(scene["ctx"]))

    def test_matches_tcp_after_a_state_moves(self, nvecd, nvecd_http, scene):
        assert nvecd.event(scene["ctx"], scene["items"]["a"], 90, action="SET") == "OK EVENT"
        tcp = tcp_states(nvecd.ctxget(scene["ctx"]))
        assert [item for item, _, _ in tcp][-1] == scene["items"]["a"]
        assert http_states(nvecd_http, scene["ctx"]) == tcp

    def test_body_shape_and_cache_header(self, nvecd_http, scene):
        status, headers, payload = nvecd_http.request_with_headers(
            "GET", "/context?ctx=" + scene["ctx"]
        )
        assert status == 200
        assert headers["cache-control"] == "no-store"
        assert set(payload) == {"status", "ctx", "count", "states"}
        assert payload["count"] == 3

    def test_unknown_context_is_200_and_empty(self, nvecd_http):
        ctx = unique_id("ctxget_unknown")
        status, payload = nvecd_http.ctxget(ctx)
        assert status == 200
        assert payload["ctx"] == ctx
        assert payload["count"] == 0
        assert payload["states"] == []

    def test_is_readable_without_credentials(self, nvecd_http, scene):
        status, payload = nvecd_http.ctxget(scene["ctx"], authenticated=False)
        assert status == 200
        assert payload["count"] == 3

    @pytest.mark.parametrize(
        ("query", "message"),
        [
            ("", "Missing required field: ctx"),
            ("other=1", "Unknown field: other"),
            ("ctx=a&ctx=a", "Field given more than once: ctx"),
            ("ctx=a&ctx=b", "Field given more than once: ctx"),
            ("ctx=%zz", "Invalid percent-encoding in query string"),
            ("ctx=a&trace=50%", "Invalid percent-encoding in query string"),
            ("trace=50%", "Invalid percent-encoding in query string"),
        ],
    )
    def test_malformed_query_is_400(self, nvecd_http, query, message):
        status, payload = nvecd_http.get("/context" + (f"?{query}" if query else ""))
        assert (status, payload) == (400, {"error": message, "code": "ARG"})

    def test_a_malformed_context_id_is_400(self, nvecd_http):
        status, payload = nvecd_http.get("/context?ctx=has%20space")
        assert status == 400
        assert "error" in payload
        assert payload["code"] == "ARG"


@pytest.mark.commands
class TestQueryStringDelete:
    def test_context_is_deleted_by_query(self, nvecd, nvecd_http, scene):
        status, payload = nvecd_http.delete_by_query("/context", f"ctx={scene['ctx']}")
        assert (status, payload) == (200, {"status": "ok"})
        assert tcp_states(nvecd.ctxget(scene["ctx"])) == []

    def test_item_is_deleted_by_query(self, nvecd, nvecd_http, scene):
        a = scene["items"]["a"]
        status, payload = nvecd_http.delete_by_query("/item", f"id={a}")
        assert (status, payload) == (200, {"status": "ok"})
        assert a not in [item for item, _, _ in tcp_states(nvecd.ctxget(scene["ctx"]))]

    def test_vecset_is_deleted_by_query(self, nvecd, nvecd_http, new_item):
        item = new_item("ctxget_vec")
        assert nvecd.vecset(item, [1.0, 0.0, 0.0]) == "OK VECSET"
        status, payload = nvecd_http.delete_by_query("/vecset", f"id={item}")
        assert (status, payload) == (200, {"status": "ok"})
        assert_error(nvecd.tcp_command(f"VECDEL {item}"), "NOTFOUND", f"Vector not found: {item}")

    def test_body_is_still_accepted_when_the_query_has_no_field(self, nvecd, nvecd_http, scene):
        status, payload = nvecd_http.request(
            "DELETE", "/context?trace=1", {"ctx": scene["ctx"]}
        )
        assert (status, payload) == (200, {"status": "ok"})
        assert tcp_states(nvecd.ctxget(scene["ctx"])) == []

    def test_query_and_body_together_are_400(self, nvecd_http, scene):
        status, payload = nvecd_http.request(
            "DELETE", f"/context?ctx={scene['ctx']}", {"ctx": scene["ctx"]}
        )
        assert (status, payload) == (
            400,
            {
                "error": "Give ctx in the query string or in the body, not both",
                "code": "SYNTAX",
            },
        )

    @pytest.mark.parametrize(
        ("path", "query", "message"),
        [
            ("/context", "ctx=a&other=1", "Unknown field: other"),
            ("/context", "ctx=a&ctx=a", "Field given more than once: ctx"),
            ("/item", "id=a&id=b", "Field given more than once: id"),
            ("/vecset", "id=a&other=1", "Unknown field: other"),
            ("/context", "ctx=a&trace=50%", "Invalid percent-encoding in query string"),
        ],
    )
    def test_malformed_query_is_400(self, nvecd_http, path, query, message):
        status, payload = nvecd_http.delete_by_query(path, query)
        assert (status, payload) == (400, {"error": message, "code": "ARG"})

    def test_requires_credentials(self, nvecd_http, scene):
        status, payload = nvecd_http.delete_by_query(
            "/context", f"ctx={scene['ctx']}", authenticated=False
        )
        assert (status, payload) == (
            401,
            {"error": "Authentication required", "code": "NOAUTH"},
        )
