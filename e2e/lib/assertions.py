"""Exact-shape assertions for nvecd wire replies."""

from __future__ import annotations

import re

_RESULT_LINE = re.compile(r"^(\S+) (-?\d+\.\d{4})$")
_EXPLAIN_HEADER = re.compile(r"# EXPLAIN (\d+)")


def assert_error(resp: str | None, token: str, message: str) -> None:
    """Assert the reply is exactly ``ERROR <token> <message>``."""
    assert resp == f"ERROR {token} {message}", resp


def assert_status(resp: str | None, status: str) -> None:
    """Assert the reply is exactly the status line ``<status>``."""
    assert resp == status, resp


def _reply_lines(resp: str | None) -> list[str]:
    assert resp is not None
    return resp.replace("\r\n", "\n").split("\n")


def block_header(resp: str) -> str:
    """First line of a reply, without its line terminator."""
    return _reply_lines(resp)[0]


def assert_block(resp: str | None, header: str) -> list[str]:
    """Assert an END-terminated block opened by ``header``; return its body lines."""
    lines = _reply_lines(resp)
    assert lines[0] == header, resp
    assert lines[-1] == "END", resp
    return lines[1:-1]


def parse_results(resp: str | None) -> list[tuple[str, float]]:
    """Parse ``OK RESULTS <n>`` and its n ``<id> <score>`` rows.

    The reply ends with a line that is exactly ``END``; anything between the rows
    and it must be a ``# `` block (EXPLAIN, EXPLORE, DEBUG), which its own helper reads.
    """
    lines = _reply_lines(resp)
    header = re.fullmatch(r"OK RESULTS (\d+)", lines[0])
    assert header, resp
    count = int(header.group(1))
    assert len(lines) >= 1 + count, resp
    rows = []
    for line in lines[1 : 1 + count]:
        match = _RESULT_LINE.match(line)
        assert match, f"malformed result line {line!r} in {resp!r}"
        rows.append((match.group(1), float(match.group(2))))
    tail = lines[1 + count :]
    assert tail and tail[-1] == "END", resp
    assert tail[0] == "END" or tail[0].startswith("# "), resp
    return rows


def explain_rows(resp: str | None) -> list[str]:
    """Lines of the ``# EXPLAIN <n>`` block that follows a reply's result rows."""
    lines = _reply_lines(resp)
    start = 1 + len(parse_results(resp))
    assert len(lines) > start, resp
    header = _EXPLAIN_HEADER.fullmatch(lines[start])
    assert header, resp
    count = int(header.group(1))
    body = lines[start + 1 : start + 1 + count]
    assert len(body) == count, resp
    tail = lines[start + 1 + count :]
    # REC with explore= puts its EXPLORE block between EXPLAIN and DEBUG.
    assert tail and (tail[0] == "END" or tail[0].startswith(("# EXPLORE ", "# DEBUG "))), resp
    return body


def result_ids(resp: str | None) -> list[str]:
    """Ids of a SIM, SIMV, REC or TOP reply in rank order."""
    return [item for item, _ in parse_results(resp)]
