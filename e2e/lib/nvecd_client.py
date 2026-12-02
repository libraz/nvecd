"""Persistent, length-framed nvecd TCP client for E2E tests."""

from __future__ import annotations

import re
import socket
from typing import Any

_END_TERMINATED = ("INFO", "CONFIG", "CACHE STATS", "DUMP INFO", "DUMP STATUS", "CTXGET")


def _line_end(data: bytes, start: int = 0) -> int | None:
    position = data.find(b"\n", start)
    return None if position < 0 else position + 1


def _line(data: bytes, start: int, end: int) -> bytes:
    return data[start : end - 1].removesuffix(b"\r")


def _decimal(value: bytes) -> int | None:
    try:
        return int(value.decode("ascii"))
    except (UnicodeDecodeError, ValueError):
        return None


def _complete_value_length(data: bytes, start: int = 0, depth: int = 0) -> int | None:
    line_end = _line_end(data, start)
    if line_end is None:
        return None
    header = _line(data, start, line_end)
    if not header or depth > 8:
        return line_end
    if header.startswith(b"$"):
        length = _decimal(header[1:])
        if length is None or length < -1:
            return line_end
        if length == -1:
            return line_end
        payload_end = line_end + length
        if payload_end >= len(data):
            return None
        if data[payload_end : payload_end + 2] == b"\r\n":
            return payload_end + 2
        if data[payload_end : payload_end + 1] == b"\n":
            return payload_end + 1
        return line_end
    if header.startswith(b"*"):
        count = _decimal(header[1:])
        if count is None or count < -1:
            return line_end
        cursor = line_end
        for _ in range(max(0, count)):
            cursor = _complete_value_length(data, cursor, depth + 1)
            if cursor is None:
                return None
        return cursor
    return line_end


# Positional operands before the options: SIM/REC take <id|ctx> <top_k>, SIMV/TOP take <top_k>.
_SEARCH_OPERANDS = {"SIM": 2, "REC": 2, "SIMV": 1, "TOP": 1}

_EXPLAIN_OPTION = "explain="
_EXPLORE_OPTION = "explore="
_EXPLAIN_PREFIX = b"# EXPLAIN "
_EXPLORE_PREFIX = b"# EXPLORE "
_DEBUG_PREFIX = b"# DEBUG "
_EXPLORE_HEADER = re.compile(r"# EXPLORE (\d+)")
_RESULT_ROW = re.compile(r"^(\S+) (-?\d+\.\d{4})$")


def _on_off(flag: bool) -> str:
    """Wire spelling of a boolean option value."""
    return "on" if flag else "off"


def _option_value(command: str, option: str) -> tuple[str | None, str | None]:
    """A search command's verb and the last value of ``option``, read with the server's rules.

    Tokens split on the literal space the wire uses. The verb and its operands
    are skipped, so an id spelled like an option is not one. The key is
    case-sensitive and the last occurrence wins.
    """
    tokens = [token for token in command.strip().split(" ") if token]
    if not tokens:
        return None, None
    verb = tokens[0].upper()
    operands = _SEARCH_OPERANDS.get(verb)
    if operands is None:
        return None, None
    value = None
    for token in tokens[1 + operands :]:
        if token.startswith(option):
            value = token[len(option) :]
    return verb, value


def _explain_requested(command: str) -> bool:
    """Whether the server will append an EXPLAIN block.

    Only the exact value ``on`` produces a block. Verbs that refuse
    ``explain=`` answer ERROR, which ends the frame before any block.
    """
    return _option_value(command, _EXPLAIN_OPTION)[1] == "on"


def _explore_requested(command: str) -> bool:
    """Whether the server will append an EXPLORE block: any ``explore=`` on a REC.

    The block follows every successful REC that carries the option, even with
    no explored rows; a value the server refuses answers ERROR instead.
    """
    verb, value = _option_value(command, _EXPLORE_OPTION)
    return verb == "REC" and value is not None


def _counted_block_end(data: bytes, cursor: int, prefix: bytes) -> int | None:
    """End of a ``<prefix><n>`` header plus its n lines; a foreign header ends the frame."""
    header_end = _line_end(data, cursor)
    if header_end is None:
        return None
    header = _line(data, cursor, header_end)
    if not header.startswith(prefix):
        return header_end
    count = _decimal(header[len(prefix) :])
    if count is None or count < 0:
        return header_end
    cursor = header_end
    for _ in range(count):
        cursor = _line_end(data, cursor)
        if cursor is None:
            return None
    return cursor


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
        assert not tail or tail[0].startswith("# DEBUG "), resp
        return rows
    return None


def _complete_response_length(data: bytes, command: str, debug_mode: bool = False) -> int | None:
    first_end = _line_end(data)
    if first_end is None:
        return None
    header = _line(data, 0, first_end)
    is_error = header.startswith((b"ERROR", b"-ERR", b"(error)"))
    upper = command.strip().upper()
    end_terminated = any(
        upper == prefix or upper.startswith(prefix + " ") for prefix in _END_TERMINATED
    )
    if end_terminated and not is_error:
        for terminator in (b"\nEND\r\n", b"\nEND\n"):
            position = data.find(terminator)
            if position >= 0:
                return position + len(terminator)
        return None
    if header.startswith(b"OK RESULTS "):
        count = _decimal(header[len(b"OK RESULTS ") :])
        if count is None or count < 0:
            return first_end
        cursor = first_end
        for _ in range(count):
            cursor = _line_end(data, cursor)
            if cursor is None:
                return None
        if _explain_requested(command):
            cursor = _counted_block_end(data, cursor, _EXPLAIN_PREFIX)
            if cursor is None:
                return None
        if _explore_requested(command):
            cursor = _counted_block_end(data, cursor, _EXPLORE_PREFIX)
            if cursor is None:
                return None
        if debug_mode:
            cursor = _counted_block_end(data, cursor, _DEBUG_PREFIX)
        return cursor
    return _complete_value_length(data)


def _metadata_literal(value: Any) -> str:
    """Render a Python value using the server's metadata value spelling."""
    if isinstance(value, bool):
        return "true" if value else "false"
    return str(value)


class NvecdClient:
    """Persistent nvecd client with command-aware response framing."""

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
        self._debug_mode = False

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
        self._debug_mode = False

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
            length = _complete_response_length(self._buffer, command, self._debug_mode)
            if length is not None:
                response, self._buffer = self._buffer[:length], self._buffer[length:]
                upper = command.strip().upper()
                if upper == "DEBUG ON" and response.startswith((b"OK", b"+OK")):
                    self._debug_mode = True
                elif upper == "DEBUG OFF" and response.startswith((b"OK", b"+OK")):
                    self._debug_mode = False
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
