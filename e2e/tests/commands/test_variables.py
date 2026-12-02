"""Tests for SET/GET/SHOW VARIABLES commands."""

import re

import pytest

from lib.assertions import assert_error

_VARIABLE_LINE = re.compile(r"^(\S+): (.*) \((mutable|immutable)\)$")


def _show(nvecd, command: str) -> list[tuple[str, str, str]]:
    """Run a SHOW VARIABLES command and return its (name, value, mutability) rows."""
    resp = nvecd.tcp_command(command)
    assert resp is not None
    lines = resp.split("\r\n")
    header = re.fullmatch(r"OK VARIABLES (\d+)", lines[0])
    assert header, resp
    count = int(header.group(1))
    assert len(lines) == count + 2, resp
    assert lines[-1] == "END", resp
    rows = []
    for line in lines[1:-1]:
        match = _VARIABLE_LINE.match(line)
        assert match, f"malformed variable line {line!r} in {resp!r}"
        rows.append((match.group(1), match.group(2), match.group(3)))
    assert [name for name, _, _ in rows] == sorted(name for name, _, _ in rows), resp
    return rows


@pytest.mark.commands
class TestVariables:
    def test_set_get_variable(self, nvecd):
        assert nvecd.tcp_command("SET cache.ttl_sec 120") == "OK SET"
        assert (
            nvecd.tcp_command("GET cache.ttl_sec")
            == "OK VARIABLES 1\r\ncache.ttl_sec: 120 (mutable)\r\nEND"
        )

    def test_get_immutable_variable_reports_it(self, nvecd):
        resp = nvecd.tcp_command("GET cache.max_memory_mb")
        assert resp is not None
        assert resp.startswith("OK VARIABLES 1\r\ncache.max_memory_mb: "), resp
        assert resp.endswith(" (immutable)\r\nEND"), resp

    def test_unknown_variable_is_not_found(self, nvecd):
        message = "Unknown variable: no.such_variable"
        assert_error(nvecd.tcp_command("GET no.such_variable"), "NOTFOUND", message)
        assert_error(nvecd.tcp_command("SET no.such_variable 1"), "NOTFOUND", message)

    @pytest.mark.parametrize(
        "old_name",
        [
            "api.tcp.enable",
            "api.http.enable",
            "api.http.enable_cors",
            "api.rate_limiting.enable",
            "replication.listen.enable",
            "cache.ttl_seconds",
            "similarity.ivf_enabled",
            "vectors.default_dimension",
            "similarity.fusion_alpha",
            "similarity.fusion_beta",
            "similarity.adaptive_min_alpha",
            "similarity.adaptive_max_alpha",
            "events.decay_alpha",
            "events.ctx_buffer_size",
            "wal.max_file_size",
            "performance.max_query_length",
            "performance.recv_buffer_size",
            "performance.send_buffer_size",
        ],
    )
    def test_renamed_variable_old_name_is_unknown(self, nvecd, old_name):
        message = f"Unknown variable: {old_name}"
        assert_error(nvecd.tcp_command(f"GET {old_name}"), "NOTFOUND", message)
        assert_error(nvecd.tcp_command(f"SET {old_name} 1"), "NOTFOUND", message)

    def test_renamed_variable_new_names_are_readable(self, nvecd):
        for name in (
            "cache.ttl_sec",
            "events.context_buffer_size",
            "events.decay_factor",
            "vectors.index_presize_dimension",
            "similarity.fusion_vector_weight",
            "similarity.fusion_event_weight",
            "performance.max_query_bytes",
        ):
            resp = nvecd.tcp_command(f"GET {name}")
            assert resp is not None
            assert resp.startswith(f"OK VARIABLES 1\r\n{name}: "), resp

    def test_show_variables_without_like_lists_every_variable(self, nvecd):
        rows = _show(nvecd, "SHOW VARIABLES")
        names = {name for name, _, _ in rows}
        assert {"cache.ttl_sec", "cache.max_memory_mb", "memory.limit_mb"} <= names

    def test_show_variables(self, nvecd):
        assert nvecd.tcp_command("SET cache.ttl_sec 130") == "OK SET"
        rows = _show(nvecd, "SHOW VARIABLES LIKE cache.%")
        assert rows
        assert all(name.startswith("cache.") for name, _, _ in rows)
        assert ("cache.ttl_sec", "130", "mutable") in rows

    def test_like_underscore_matches_exactly_one_character(self, nvecd):
        assert [name for name, _, _ in _show(nvecd, "SHOW VARIABLES LIKE cache.ttl_se_")] == [
            "cache.ttl_sec"
        ]
        assert _show(nvecd, "SHOW VARIABLES LIKE cache.ttl_se__") == []

    def test_like_is_case_insensitive(self, nvecd):
        assert [name for name, _, _ in _show(nvecd, "SHOW VARIABLES LIKE CACHE.TTL%")] == [
            "cache.ttl_sec"
        ]

    def test_like_without_a_wildcard_is_an_exact_match(self, nvecd):
        assert nvecd.tcp_command("SHOW VARIABLES LIKE cache") == "OK VARIABLES 0\r\nEND"
        assert [name for name, _, _ in _show(nvecd, "SHOW VARIABLES LIKE cache.ttl_sec")] == [
            "cache.ttl_sec"
        ]

    def test_show_variables_requires_like(self, nvecd):
        resp = nvecd.tcp_command("SHOW VARIABLES cache.%")
        assert_error(resp, "SYNTAX", "SHOW VARIABLES takes at most 2 arguments: [LIKE <pattern>]")
