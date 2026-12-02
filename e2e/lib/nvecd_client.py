"""Persistent, first-line-framed nvecd TCP client for E2E tests."""

from __future__ import annotations

import re
import socket
from typing import Any

# Words whose "OK <WORD>" first line opens a reply that runs up to a line that is exactly END.
# Same order as kMultiLineReplyWords in src/utils/response_words.h.
MULTI_LINE_REPLY_WORDS = (
    "RESULTS",
    "VARIABLES",
    "CTXGET",
    "CACHE_STATS",
    "INFO",
    "DUMP_INFO",
    "DUMP_STATUS",
    "REPLICATION_STATUS",
)

_MULTI_LINE_OK_LINE = b"+OK"
_OK_PREFIX = b"OK "
_END_LINE = b"END"


def _line_end(data: bytes, start: int = 0) -> int | None:
    position = data.find(b"\n", start)
    return None if position < 0 else position + 1


def _line(data: bytes, start: int, end: int) -> bytes:
    return data[start : end - 1].removesuffix(b"\r")


_EXPLAIN_OPTION = "explain="
_EXPLORE_OPTION = "explore="
_EXPLORE_HEADER = re.compile(r"# EXPLORE (\d+)")
_RESULT_ROW = re.compile(r"^(\S+) (-?\d+\.\d{4})$")


def _on_off(flag: bool) -> str:
    """Wire spelling of a boolean option value."""
    return "on" if flag else "off"


def _search_options(
    filter_expr: str | None = None,
    exclude: list[str] | None = None,
    diversify: str | None = None,
    explain: bool | None = None,
    events_norm: str | None = None,
    fusion: str | None = None,
) -> str:
    """Render the search options SIM, SIMV, REC and TOP share, each with a leading space."""
    parts = []
    if filter_expr is not None:
        parts.append(f"filter={filter_expr}")
    if exclude:
        parts.append("exclude=" + "|".join(exclude))
    if diversify is not None:
        parts.append(f"diversify={diversify}")
    if explain is not None:
        parts.append(f"{_EXPLAIN_OPTION}{_on_off(explain)}")
    if events_norm is not None:
        parts.append(f"events_norm={events_norm}")
    if fusion is not None:
        parts.append(f"fusion_method={fusion}")
    return "".join(f" {part}" for part in parts)


def explore_rows(resp: str | None) -> list[tuple[str, float]] | None:
    """Rows of the ``# EXPLORE <n>`` block of a REC reply, or None when it has no such block."""
    assert resp is not None
    lines = resp.replace("\r\n", "\n").split("\n")
    for index, line in enumerate(lines):
        header = _EXPLORE_HEADER.fullmatch(line)
        if header is None:
            continue
        count = int(header.group(1))
        body = lines[index + 1 : index + 1 + count]
        assert len(body) == count, resp
        rows = []
        for row in body:
            match = _RESULT_ROW.match(row)
            assert match, f"malformed explore line {row!r} in {resp!r}"
            rows.append((match.group(1), float(match.group(2))))
        tail = lines[index + 1 + count :]
        assert tail and (tail[0] == "END" or tail[0].startswith("# DEBUG ")), resp
        return rows
    return None


def _opens_end_terminated_reply(header: bytes) -> bool:
    """Whether a first line (without its terminator) opens a reply that ends at END."""
    if header == _MULTI_LINE_OK_LINE:
        return True
    if not header.startswith(_OK_PREFIX):
        return False
    word = header[len(_OK_PREFIX) :].split(b" ", 1)[0]
    return word.decode("ascii", errors="replace") in MULTI_LINE_REPLY_WORDS


def _complete_response_length(data: bytes) -> int | None:
    """Length of the first complete reply in ``data``, or None while it is still partial.

    The first line alone decides the shape: ``+OK`` or ``OK <WORD>`` with WORD in
    MULTI_LINE_REPLY_WORDS runs up to the first line that is exactly ``END``;
    every other reply, errors included, is that one line.
    """
    first_end = _line_end(data)
    if first_end is None:
        return None
    if not _opens_end_terminated_reply(_line(data, 0, first_end)):
        return first_end
    cursor = first_end
    while True:
        line_end = _line_end(data, cursor)
        if line_end is None:
            return None
        if _line(data, cursor, line_end) == _END_LINE:
            return line_end
        cursor = line_end


def _metadata_literal(value: Any) -> str:
    """Render a Python value using the server's metadata value spelling."""
    if isinstance(value, bool):
        return "true" if value else "false"
    return str(value)


class NvecdClient:
    """Persistent nvecd client; replies are framed by their first line alone."""

    def __init__(
        self,
        host: str = "127.0.0.1",
        tcp_port: int = 11117,
        password: str | None = None,
    ) -> None:
        self.host = host
        self.tcp_port = tcp_port
        self.password = password
        self._socket: socket.socket | None = None
        self._buffer = b""

    def connect(self, timeout: float = 30.0) -> None:
        if self._socket is not None:
            return
        sock = socket.create_connection((self.host, self.tcp_port), timeout=timeout)
        sock.settimeout(timeout)
        self._socket = sock
        if self.password is not None:
            response = self._round_trip(f"AUTH {self.password}")
            if response.startswith(("ERROR", "-ERR", "(error)")):
                self.close()
                raise PermissionError("nvecd authentication failed")

    def close(self) -> None:
        if self._socket is not None:
            self._socket.close()
        self._socket = None
        self._buffer = b""

    def ping(self) -> bool:
        """Check both process protocol readiness and response framing."""
        try:
            return self.tcp_command("INFO") is not None
        except Exception:
            return False

    def _round_trip(self, command: str, timeout: float = 30.0) -> str:
        if self._socket is None:
            raise ConnectionError("not connected")
        self._socket.settimeout(timeout)
        self._socket.sendall((command + "\r\n").encode("utf-8"))
        while True:
            length = _complete_response_length(self._buffer)
            if length is not None:
                response, self._buffer = self._buffer[:length], self._buffer[length:]
                return response.decode("utf-8", errors="replace").strip()
            chunk = self._socket.recv(65536)
            if not chunk:
                raise ConnectionError("server closed an incomplete response")
            self._buffer += chunk

    def tcp_command(self, cmd: str, timeout: float = 30.0) -> str | None:
        """Send a command on the persistent authenticated connection."""
        if not cmd.strip():
            return None
        try:
            self.connect(timeout)
            return self._round_trip(cmd, timeout)
        except (OSError, ConnectionError, PermissionError):
            self.close()
            return None

    def event(self, ctx: str, item: str, score: int | float, action: str = "ADD") -> str | None:
        """Send an event; DEL carries no score on the wire, so ``score`` is ignored for it."""
        if action == "DEL":
            return self.tcp_command(f"EVENT {ctx} DEL {item}")
        return self.tcp_command(f"EVENT {ctx} {action} {item} {score}")

    def vecset(self, item: str, vector: list[float]) -> str | None:
        vec_str = " ".join(str(v) for v in vector)
        return self.tcp_command(f"VECSET {item} {vec_str}")

    def metaset(self, item: str, metadata: dict[str, Any] | str) -> str | None:
        """Replace an item's metadata map; the item needs no vector.

        Accepts either a ready-made ``key:value,key:value`` expression or a
        mapping, which is rendered with the wire spelling the server expects
        (lowercase ``true``/``false`` for booleans).
        """
        if isinstance(metadata, str):
            pairs = metadata
        else:
            pairs = ",".join(f"{key}:{_metadata_literal(value)}" for key, value in metadata.items())
        return self.tcp_command(f"METASET {item} {pairs}")

    def sim(
        self,
        item: str,
        top_k: int = 10,
        mode: str = "fusion",
        filter_expr: str | None = None,
        exclude: list[str] | None = None,
        diversify: str | None = None,
        explain: bool | None = None,
        events_norm: str | None = None,
        fusion: str | None = None,
    ) -> str | None:
        options = _search_options(filter_expr, exclude, diversify, explain, events_norm, fusion)
        return self.tcp_command(f"SIM {item} {top_k} mode={mode}{options}")

    def simv(
        self,
        vector: list[float],
        top_k: int = 10,
        filter_expr: str | None = None,
        exclude: list[str] | None = None,
        diversify: str | None = None,
    ) -> str | None:
        vec_str = " ".join(str(v) for v in vector)
        options = _search_options(filter_expr, exclude, diversify)
        return self.tcp_command(f"SIMV {top_k}{options} {vec_str}")

    def rec(
        self,
        ctx: str,
        top_k: int = 10,
        mode: str = "fusion",
        filter_expr: str | None = None,
        exclude: list[str] | None = None,
        diversify: str | None = None,
        explain: bool | None = None,
        seeds: int | None = None,
        exclude_seen: bool | None = None,
        events_norm: str | None = None,
        fusion: str | None = None,
        explore: tuple[float, float] | None = None,
    ) -> str | None:
        """REC; ``explore`` is ``(ratio, max_popularity)``, sent as ``explore=<ratio>:<max>``."""
        command = f"REC {ctx} {top_k} mode={mode}" + _search_options(
            filter_expr, exclude, diversify, explain, events_norm, fusion
        )
        if seeds is not None:
            command += f" max_seeds={seeds}"
        if exclude_seen is not None:
            command += f" exclude_seen={_on_off(exclude_seen)}"
        if explore is not None:
            command += f" {_EXPLORE_OPTION}{explore[0]}:{explore[1]}"
        return self.tcp_command(command)

    def top(
        self,
        top_k: int = 10,
        filter_expr: str | None = None,
        exclude: list[str] | None = None,
        diversify: str | None = None,
    ) -> str | None:
        return self.tcp_command(f"TOP {top_k}" + _search_options(filter_expr, exclude, diversify))

    def itemdel(self, item: str) -> str | None:
        return self.tcp_command(f"ITEMDEL {item}")

    def ctxdel(self, ctx: str) -> str | None:
        return self.tcp_command(f"CTXDEL {ctx}")

    def ctxget(self, ctx: str) -> str | None:
        return self.tcp_command(f"CTXGET {ctx}")

    def info(self) -> dict[str, Any]:
        resp = self.tcp_command("INFO")
        if not resp:
            return {}
        result: dict[str, Any] = {}
        for line in resp.split("\n"):
            line = line.strip()
            if ":" in line and not line.startswith("#"):
                key, _, value = line.partition(":")
                try:
                    result[key.strip()] = int(value.strip())
                except ValueError:
                    try:
                        result[key.strip()] = float(value.strip())
                    except ValueError:
                        result[key.strip()] = value.strip()
        return result

    def cache_stats(self) -> str | None:
        return self.tcp_command("CACHE STATS")

    def cache_clear(self) -> bool:
        resp = self.tcp_command("CACHE CLEAR")
        return resp is not None and "OK" in resp

    def cache_enable(self) -> bool:
        resp = self.tcp_command("CACHE ENABLE")
        return resp is not None and "OK" in resp

    def cache_disable(self) -> bool:
        resp = self.tcp_command("CACHE DISABLE")
        return resp is not None and "OK" in resp
