#!/usr/bin/env python3
"""Reject documentation drift from the shipped protocol, config and client ABI.

The same promise -- a wire field name, a default, a status word, an endpoint --
is written down in several places: `docs/en/*.md`, `docs/ja/*.md`,
`src/config/config-schema.json`, public headers and the CLI help. Nothing keeps
those copies equal except this file, so each check below fixes one
correspondence rather than spot-checking one sentence:

* the configuration reference and the example config are generated from the
  schema and must be current;
* every schema key is parsed, introspectable and actually read by the server;
* every field name, status word and JSON key the docs promise exists verbatim
  in a string literal of the source that produces it, never only in a comment;
* the protocol error table lists exactly the ERROR messages a TCP client can
  receive, and the metric, cache-statistics and IVF figures match the code;
* every limit the docs, a metric HELP text or a client header comment restate
  is the value of the constant that sets it;
* every JSON response sample lists its keys in the sorted order the server
  emits them;
* the words that make a TCP reply multi-line are the same in
  src/utils/response_words.h, both protocol.md framing tables and the e2e
  client;
* the English and Japanese guides state the same set of facts;
* every error code is reachable from a `MakeError` call site.
"""

from collections import defaultdict
from pathlib import Path
import json
import re
import subprocess
import sys

# Schema keys that no code outside src/config reads. A key here is parsed,
# validated and echoed by CONFIG SHOW while configuring nothing, so it lies
# about being configurable. Nothing may be added to this tuple.
UNREAD_SCHEMA_KEYS: tuple[str, ...] = ()

# Error codes that no MakeError call site constructs yet. Each is declared for
# a refusal or limit path that will construct it once that path carries a
# code; an entry leaves the tuple by being wired up or removed. kSuccess is
# exempt in the check itself, since it is not an error.
ERROR_CODES_WITHOUT_CONSTRUCTOR: tuple[str, ...] = ()

# The owner of the multi-line reply words and the e2e client that mirrors them.
RESPONSE_WORDS = Path("src/utils/response_words.h")
E2E_CLIENT = Path("e2e/lib/nvecd_client.py")

# Documentation pages whose vocabulary the server must produce verbatim.
WIRE_DOCS = ("protocol.md", "http-api.md", "persistence.md")

# Pages among WIRE_DOCS that also name on-disk and process mechanics. There a
# token may instead be an identifier in comment-free code, or a file magic that
# a 32-bit constant spells in little-endian byte order.
FORMAT_DOCS = ("persistence.md",)

# Sources whose error text reaches a TCP client as "ERROR <TOKEN> <message>". A
# file paired with a function name contributes only that function's messages.
WIRE_ERROR_SOURCES: tuple[tuple[str, str | None], ...] = (
    ("src/server/command_parser.cpp", None),
    ("src/server/argument_validation.cpp", None),
    ("src/server/filter_parser.cpp", None),
    ("src/utils/quoted_value.h", None),
    ("src/server/request_dispatcher.cpp", None),
    ("src/server/write_execution.cpp", None),
    ("src/server/query_execution.cpp", None),
    ("src/server/reactor_connection.cpp", None),
    ("src/server/nvecd_server.cpp", None),
    ("src/server/snapshot_coordinator.cpp", None),
    ("src/server/handlers/admin_handler.cpp", None),
    ("src/server/handlers/cache_handler.cpp", None),
    ("src/server/handlers/debug_handler.cpp", None),
    ("src/server/handlers/dump_handler.cpp", None),
    ("src/server/handlers/info_handler.cpp", None),
    ("src/server/handlers/variable_handler.cpp", None),
    ("src/config/runtime_variable_manager.cpp", None),
    ("src/events/id_validation.h", None),
    ("src/events/event_store.cpp", None),
    ("src/events/event_store.h", "InvalidEventTypeText"),
    ("src/vectors/vector_store.cpp", None),
    ("src/similarity/similarity_engine.cpp", None),
    ("src/similarity/recommendation.cpp", None),
    ("src/storage/snapshot_fork.cpp", None),
    ("src/utils/path_utils.h", "ValidateDumpPath"),
    ("src/server/write_admission.cpp", None),
    ("src/server/refusals.h", None),
    ("src/server/handlers/replication_handler.cpp", None),
    ("src/server/replication/manager.cpp", None),
)

# Messages from WIRE_ERROR_SOURCES that the protocol error table does not list,
# because a TCP client cannot provoke them. "<>" stands for a computed part.
UNLISTED_ERROR_MESSAGES = (
    # Internal invariants and unwired components.
    "Cannot save snapshot: required stores not initialized",
    "Cannot save snapshot: server configuration is not available",
    "Cannot load snapshot: required stores not initialized",
    "Event apply diverged after WAL acceptance",
    "Event deleted-item state changed during acceptance",
    "Event dedup state changed during acceptance",
    "EventStore not initialized",
    "Fork snapshot writer not initialized",
    "MetadataStore not initialized",
    "METASET carries no metadata",
    "No value resolver for variable: <>",
    "Not a search command: <>",
    "Not a write command: <>",
    "RuntimeVariableManager not initialized",
    "Server configuration is not available",
    "SimilarityEngine not initialized",
    "Unknown command",
    "Variable not implemented: <>",
    "Vector delete diverged after WAL acceptance",
    "VectorStore not initialized",
    "Write produced an unformattable outcome",
    # Values the parser rejects before the layer that would report them.
    "<> exceeds the finite float range",
    "Cannot normalize zero vector",
    "DEL score must be 0, got <>",
    "Invalid event type: <>",
    "Invalid filepath: must not be empty",
    "top_k exceeds maximum allowed: <>",
    "top_k must be positive",
    "Vector components must be finite",
    # HTTP spellings of the no-effect refusal; http-api.md lists them.
    "adaptive applies only to mode fusion",
    "events_norm applies only to mode events or mode fusion",
    "fusion_method applies only to mode fusion",
    # A startup failure printed as "Error: <message>"; persistence.md documents it.
    "snapshot <> has no WAL checkpoint and wal.dir <> holds records; move one of them aside",
    # A legacy METASET WAL record without pairs: a skipped-record reason at replay.
    "METASET record carries no key:value pair",
    # Snapshot restore reasons, which reach the wire only inside
    # "Failed to load snapshot from <path>: <reason>".
    "Cannot restore dimension <> onto a store holding <>-dimensional vectors",
    "Restored dimension out of range: <>",
    # Lifecycle paths that are not requests.
    "Server already running",
    "Server is read-only; decay maintenance skipped",
    # Startup checks: Start() returns them and the process exits before serving.
    "--standby requires wal.enabled and wal.include_vectors to be true",
    "Failed to create WAL directory <>: <>",
    # Replica-side full-sync install and replicated apply: they end the
    # replication link (link_state) and never answer a request.
    "Cannot load a replicated snapshot: stores or WAL missing",
    "Failed to fsync snapshot directory <>",
    "Failed to list snapshot directory <>: <>",
    "Failed to load replicated snapshot <>: <>",
    "Failed to remove <>: <>",
    "Failed to rename <> to <>: <>",
    "Replicated record refused: this node is not a replica",
    "Replicated record refused: writes are stopped by a durability failure",
    "WAL not initialized",
)

# A token that names something the reader can type or receive: an identifier,
# a dotted path, an endpoint, an HTTP verb plus path, or a status code. Prose
# fragments and signature spellings are excluded so translation style does not
# count as a difference in fact.
IDENTIFIER = re.compile(
    r"^(?:[A-Za-z_][A-Za-z0-9_.]*(?:\(\))?"
    r"|/[A-Za-z0-9/._-]+"
    r"|[A-Z]+ /[A-Za-z0-9/._-]+"
    r"|[1-5][0-9]{2})$"
)

# A response field name: snake_case with at least two words, which makes it
# specific enough that finding it in the source means something.
FIELD_NAME = re.compile(r"^[a-z][a-z0-9]*(?:_[a-z0-9]+)+$")

# A protocol status or keyword token.
STATUS_WORD = re.compile(r"^[A-Z][A-Z0-9_]+$")

FENCED_BLOCK = re.compile(r"```(\w*)\n(.*?)```", re.DOTALL)

# A success line in a documented protocol transcript, with or without the arrow
# the examples use to mark the server's side.
RESPONSE_LINE = re.compile(r"^(?:→\s*)?\+?OK(?:\s+(?P<status>\S+))?")

# The word that follows OK on such a line. Matching any case rather than only
# ALL-CAPS matters: an invented "OK Snapshot saved: ..." reads like a real
# response precisely because it is not shouted.
RESPONSE_STATUS = re.compile(r"^[A-Za-z][A-Za-z0-9_]*$")

# A C++ method as the client guide spells it, e.g.
# "Expected<SaveResult> Save(filepath)", the same with ", Error" spelled out,
# or "bool IsConnected()".
CPP_SIGNATURE = re.compile(
    r"^(?:Expected<\s*(?P<returns>[\w:<>, ]+?)(?:\s*,\s*Error)?\s*>|void|bool)"
    r"\s+(?P<name>\w+)\("
)

# A C entry point as the guide spells it, e.g. "nvecdclient_auth()".
C_FUNCTION = re.compile(r"^nvecdclient_\w+\(\)$")

# Limits restated outside the code that sets them. Each entry names the
# constant, the file whose initializer is evaluated, the unit the prose uses,
# and every (file, phrase) restating it; `{n}` in a phrase matches the number.
# Every phrase must occur at least once, and each occurrence must state the
# constant's value.
DOCUMENTED_LIMITS: tuple[tuple[str, str, str, tuple[tuple[str, str], ...]], ...] = (
    (
        "kMaxRequestTargetBytes",
        "src/server/http_server.h",
        "",
        (
            ("src/server/handlers/info_fields.h", "an HTTP request target over {n} bytes"),
            ("src/client/nvecdclient.h", "target over {n} bytes"),
            ("src/client/nvecdclient_c.h", "target over {n} bytes"),
            ("docs/en/client-library.md", "an HTTP request target over {n} bytes"),
            ("docs/ja/client-library.md", "an HTTP request target over {n} bytes"),
            ("docs/en/http-api.md", "an HTTP request target over {n} bytes"),
            ("docs/en/http-api.md", "request target longer than {n} bytes"),
            ("docs/ja/http-api.md", "an HTTP request target over {n} bytes"),
            ("docs/ja/http-api.md", "リクエストターゲットが {n} バイトより長い"),
            ("docs/ja/http-api.md", "リクエストターゲットが {n} バイトを超えた"),
            ("docs/en/configuration.md", "its request target exceeded {n} bytes"),
            ("docs/en/configuration.md", "a request target over {n} bytes"),
            ("docs/ja/configuration.md", "リクエストターゲットが {n} バイトを超えた"),
            ("docs/ja/configuration.md", "リクエストターゲットが {n} バイトを超える"),
        ),
    ),
    (
        "kMaxWriteQueueBytes",
        "src/server/reactor_connection.h",
        "MiB",
        (
            ("docs/en/performance.md", "unsent replies past {n} MiB"),
            ("docs/en/performance.md", "replies larger than {n} MiB"),
            ("docs/en/http-api.md", "fit the {n} MiB per-connection response buffer"),
            ("docs/en/configuration.md", "fit the {n} MiB per-connection response buffer"),
            ("docs/en/client-library.md", "fit the {n} MiB per-connection response buffer"),
            ("docs/en/protocol.md", "fit the {n} MiB per-connection response buffer"),
            ("docs/ja/performance.md", "未送信の応答が {n} MiB を超える"),
            ("docs/ja/performance.md", "{n} MiB を超える応答"),
            ("docs/ja/http-api.md", "fit the {n} MiB per-connection response buffer"),
            ("docs/ja/http-api.md", "接続あたり {n} MiB のレスポンスのバッファ"),
            ("docs/ja/configuration.md", "接続ごとの {n} MiB のレスポンスバッファ"),
            ("docs/ja/client-library.md", "fit the {n} MiB per-connection response buffer"),
            ("docs/ja/protocol.md", "接続あたり {n} MiB のレスポンスのバッファ"),
            ("src/server/handlers/info_fields.h", "fit the {n} MiB per-connection response buffer"),
            ("src/client/nvecdclient.h", "fit the {n} MiB per-connection response buffer"),
            ("src/client/nvecdclient_c.h", "fit the {n} MiB per-connection response buffer"),
        ),
    ),
    (
        "kReplicationConnectionBudget",
        "src/server/nvecd_server.cpp",
        "",
        (
            ("docs/en/replication.md", "its {n} connection slots were taken"),
            ("docs/en/replication.md", "accepts at most {n} connections"),
            ("docs/en/http-api.md", "its {n} connection slots were taken"),
            ("docs/ja/replication.md", "{n} の接続枠が埋まっていた"),
            ("docs/ja/replication.md", "最大 {n} 接続"),
            ("docs/ja/http-api.md", "its {n} connection slots were taken"),
            ("src/server/handlers/info_fields.h", "its {n} connection slots were taken"),
            ("src/client/nvecdclient.h", "its {n} connection slots were taken"),
            ("src/client/nvecdclient_c.h", "its {n} connection slots were taken"),
        ),
    ),
    *(
        (
            name,
            "src/storage/snapshot_format_v1.h",
            "MiB",
            (
                ("docs/en/persistence.md", "statistics sections are capped at {n} MiB"),
                ("docs/ja/persistence.md", "設定セクションと統計セクションは {n} MiB"),
            ),
        )
        for name in ("kMaxConfigSize", "kMaxStatsSize", "kMaxStoreStatsSize")
    ),
    (
        "kMaxStringLength",
        "src/storage/snapshot_section_codec.h",
        "MiB",
        (
            ("docs/en/persistence.md", "a single string at {n} MiB"),
            ("docs/ja/persistence.md", "1 つの文字列は {n} MiB"),
        ),
    ),
    (
        "kMaxBufferedResponseMiB",
        "src/client/protocol_transport.h",
        "",
        (
            ("docs/en/client-library.md", "a reply over the {n} MiB limit"),
            ("docs/ja/client-library.md", "応答が {n} MiB の上限"),
        ),
    ),
    # The range error texts compute their upper bound from these constants, so
    # the documented error text and value range are checked against them here.
    (
        "kMaxRecSeeds",
        "src/utils/wire_limits.h",
        "",
        (
            ("docs/en/protocol.md", "`max_seeds=` | integer from 1 to {n} |"),
            ("docs/en/protocol.md", "(must be between 1 and {n})"),
            ("docs/en/protocol.md", "that is not an integer from 1 to {n}"),
            ("docs/en/http-api.md", "every seed; 1 to {n}"),
            ("docs/ja/protocol.md", "`max_seeds=` | 1〜{n} の整数"),
            ("docs/ja/protocol.md", "(must be between 1 and {n})"),
            ("docs/ja/protocol.md", "`max_seeds=` が 1 から {n} の整数でない"),
            ("docs/ja/http-api.md", "すべてのシード（1〜{n}）"),
        ),
    ),
    (
        "kMaxHostBytes",
        "src/server/replication/state_file.h",
        "",
        (
            ("docs/en/protocol.md", "`<host>` is 1 to {n} printable ASCII bytes"),
            ("docs/en/protocol.md", "Invalid host: <v> (must be 1 to {n} printable ASCII bytes)"),
            ("docs/en/protocol.md", "longer than {n} bytes, or holds a byte outside printable ASCII"),
            ("docs/en/replication.md", "Invalid host: <v> (must be 1 to {n} printable ASCII bytes)"),
            ("docs/ja/protocol.md", "`<host>` は空白を含まない 1 から {n} バイト"),
            ("docs/ja/protocol.md", "Invalid host: <v> (must be 1 to {n} printable ASCII bytes)"),
            ("docs/ja/protocol.md", "空、{n} バイト超"),
            ("docs/ja/replication.md", "Invalid host: <v> (must be 1 to {n} printable ASCII bytes)"),
        ),
    ),
    (
        "kMaxPort",
        "src/server/handlers/replication_handler.cpp",
        "",
        (
            ("docs/en/protocol.md", "`<port>` a decimal from 1 to {n}"),
            ("docs/en/protocol.md", "Invalid port: <v> (must be 1 to {n})"),
            ("docs/en/protocol.md", "port that is not a decimal from 1 to {n}"),
            ("docs/en/replication.md", "Invalid port: <v> (must be 1 to {n})"),
            ("docs/ja/protocol.md", "`<port>` は 1 から {n} の 10 進数"),
            ("docs/ja/protocol.md", "Invalid port: <v> (must be 1 to {n})"),
            ("docs/ja/protocol.md", "1 から {n} の 10 進数でないポート"),
            ("docs/ja/replication.md", "Invalid port: <v> (must be 1 to {n})"),
        ),
    ),
    (
        "kMaxHandoverTimeoutMs",
        "src/server/handlers/replication_handler.h",
        "",
        (
            ("docs/en/protocol.md", "`<timeout_ms>` a decimal from 1 to {n}"),
            ("docs/en/protocol.md", "Invalid timeout_ms: <v> (must be 1 to {n})"),
            ("docs/en/protocol.md", "timeout that is not a decimal from 1 to {n}"),
            ("docs/en/replication.md", "Invalid timeout_ms: <v> (must be 1 to {n})"),
            ("docs/ja/protocol.md", "`<timeout_ms>` は 1 から {n} の 10 進数"),
            ("docs/ja/protocol.md", "Invalid timeout_ms: <v> (must be 1 to {n})"),
            ("docs/ja/protocol.md", "1 から {n} の 10 進数でない `REPLICATION HANDOVER`"),
            ("docs/ja/replication.md", "Invalid timeout_ms: <v> (must be 1 to {n})"),
        ),
    ),
)

# JSON samples that are requests although no `### \`POST` heading directly
# precedes them: (page, a root key that marks the request among the later blocks).
JSON_REQUEST_SAMPLES = (("http-api.md", "explore"), ("http-api.md", "explain"))

# Objects in prose or ```text blocks that carry a `code` key without being a
# reply: a metadata filter whose field is named `code`. Matched by their start.
PROSE_JSON_NON_REPLIES = (("http-api.md", '{"code":"007",'),)

failures: list[str] = []


def fail(message: str) -> None:
    """Record a broken contract; every check runs before the test exits."""
    failures.append(message)


def strip_code(text: str) -> str:
    """Drop fenced blocks so prose checks do not read sample code."""
    return FENCED_BLOCK.sub("", text)


def backticked(text: str) -> set[str]:
    """Return every inline-code token in a document."""
    return set(re.findall(r"`([^`\n]+)`", strip_code(text)))


def unescape(literal: str) -> str:
    """Decode the escapes of a C++ string literal body that matter to text."""
    controls = {"n": "\n", "r": "\r", "t": "\t", "0": "\0"}
    return re.sub(r"\\(.)", lambda m: controls.get(m.group(1), m.group(1)), literal)


def scan_cpp(text: str) -> tuple[str, list[str]]:
    """Split C++ source into comment-free code and its string literals.

    Literals stay in the returned code; only comments are dropped. A quote
    after a digit is a digit separator, not a character literal.
    """
    code: list[str] = []
    literals: list[str] = []
    index = 0
    while index < len(text):
        char = text[index]
        if text.startswith("//", index):
            end = text.find("\n", index)
            index = len(text) if end < 0 else end
            continue
        if text.startswith("/*", index):
            end = text.find("*/", index + 2)
            end = len(text) if end < 0 else end + 2
            # Keep the comment's line breaks so code offsets map to source lines.
            code.append("\n" * text.count("\n", index, end))
            index = end
            continue
        raw = re.match(r'R"([^()\\\s]{0,16})\(', text[index:])
        if raw is not None and (index == 0 or not text[index - 1].isalnum()):
            terminator = ")" + raw.group(1) + '"'
            start = index + raw.end()
            end = text.find(terminator, start)
            end = len(text) if end < 0 else end
            literals.append(text[start:end])
            code.append(text[index : end + len(terminator)])
            index = end + len(terminator)
            continue
        if char == '"' or (char == "'" and not (index > 0 and text[index - 1].isdigit())):
            end = index + 1
            while end < len(text) and text[end] != char and text[end] != "\n":
                end += 2 if text[end] == "\\" else 1
            if char == '"':
                literals.append(unescape(text[index + 1 : end]))
            code.append(text[index : end + 1])
            index = end + 1
            continue
        code.append(char)
        index += 1
    return "".join(code), literals


def balanced(text: str, start: int, opener: str = "(", closer: str = ")") -> int:
    """Index just past the bracket that closes the one before @p start.

    String and character literals are skipped, so a bracket inside a message
    does not end the span.
    """
    depth = 1
    index = start
    while index < len(text) and depth > 0:
        char = text[index]
        if char in "\"'" and not (char == "'" and text[index - 1].isdigit()):
            index += 1
            while index < len(text) and text[index] != char:
                index += 2 if text[index] == "\\" else 1
        elif char == opener:
            depth += 1
        elif char == closer:
            depth -= 1
        index += 1
    return index


def split_top_level(expression: str, separators: str) -> list[str]:
    """Split on separators that sit outside brackets and literals."""
    parts = [""]
    depth = 0
    index = 0
    while index < len(expression):
        char = expression[index]
        if char == '"':
            end = index + 1
            while end < len(expression) and expression[end] != '"':
                end += 2 if expression[end] == "\\" else 1
            parts[-1] += expression[index : end + 1]
            index = end + 1
            continue
        if char in "([{":
            depth += 1
        elif char in ")]}":
            depth -= 1
        scope = expression[index : index + 2] == "::" or (index > 0 and expression[index - 1] == ":")
        if depth == 0 and char in separators and not (char == ":" and scope):
            parts.append("")
            index += 1
            continue
        parts[-1] += char
        index += 1
    return [part.strip() for part in parts]


def message_templates(expression: str) -> list[str]:
    """Message text an expression can produce, with "<>" for computed parts.

    Each branch of a conditional is its own template. An expression that holds
    no literal forwards a message from elsewhere and yields nothing.
    """
    templates = []
    for branch in split_top_level(expression, "?:")[-2:] if "?" in expression else [expression]:
        text = ""
        has_literal = False
        for piece in split_top_level(branch, "+"):
            literal = re.fullmatch(r'(?:std::string\()?((?:"(?:[^"\\]|\\.)*"\s*)+)\)?', piece)
            if literal is None:
                text += "<>"
                continue
            has_literal = True
            text += "".join(
                unescape(part) for part in re.findall(r'"((?:[^"\\]|\\.)*)"', literal.group(1))
            )
        if has_literal:
            templates.append(text)
    return templates


def function_body(code: str, name: str) -> str:
    """The body of the function definition named @p name, or empty."""
    for match in re.finditer(rf"\b{re.escape(name)}\s*\(", code):
        after = balanced(code, match.end())
        brace = re.match(r"\s*(?:const\s*)?\{", code[after:])
        if brace is not None:
            open_index = after + brace.end()
            return code[open_index : balanced(code, open_index, "{", "}") - 1]
    return ""


def error_class_tokens(source_root: Path) -> set[str]:
    """The wire tokens ErrorClassToken spells."""
    header = (source_root / "src" / "utils" / "error_class.h").read_text(encoding="utf-8")
    body = function_body(scan_cpp(header)[0], "ErrorClassToken")
    tokens = set(re.findall(r'return "([A-Z_]+)";', body))
    if len(tokens) != 19:
        fail(f"cannot read the 19 error class tokens from src/utils/error_class.h: {sorted(tokens)}")
    return tokens


def without_class_token(message: str, tokens: set[str]) -> str:
    """A refusal text leads with its class token; the table lists the text after it."""
    word, _, rest = message.partition(" ")
    return rest if word in tokens and rest else message


def literal_or_hole(argument: str) -> str:
    """The text of a string-literal argument, or "<>" for a computed one."""
    match = re.fullmatch(r'"((?:[^"\\]|\\.)*)"', argument.strip())
    return unescape(match.group(1)) if match else "<>"


STRING_CONSTANT = re.compile(r'\bconstexpr (?:const char\*|std::string_view) (k\w+) = ("(?:[^"\\]|\\.)*");')
WORD_ARRAY = re.compile(r"\bconstexpr\b[^;{]*?\b(k\w+Words)\s*=?\s*\{(.*?)\};", re.S)


class EnumWords:
    """The words an InvalidEnumText list names: literals, string constants, a word array or a function over one."""

    def __init__(self, source_root: Path) -> None:
        self.code = "\n".join(
            scan_cpp(path.read_text(encoding="utf-8"))[0]
            for path in sorted((source_root / "src").rglob("*"))
            if path.suffix in (".h", ".cpp")
        )
        spellings: dict[str, set[str]] = defaultdict(set)
        for name, literal in STRING_CONSTANT.findall(self.code):
            spellings[name].add(literal_or_hole(literal))
        # A name declared with two spellings in different scopes resolves to neither.
        self.constants = {name: next(iter(words)) for name, words in spellings.items() if len(words) == 1}
        self.arrays: dict[str, list[str]] = {}
        for name, body in WORD_ARRAY.findall(self.code):
            if "{" in body:  # pairs: the word is the first member of each
                self.arrays[name] = [unescape(word) for word in re.findall(r'\{\s*"((?:[^"\\]|\\.)*)"', body)]
            else:
                self.arrays[name] = [self.word(element) for element in split_top_level(body, ",") if element.strip()]

    def word(self, element: str) -> str:
        literal = literal_or_hole(element)
        if literal != "<>":
            return literal
        return self.constants.get(element.strip().rsplit("::", 1)[-1], "<>")

    def words(self, argument: str) -> list[str] | None:
        """The listed words in order, or None when the list cannot be read from the source."""
        argument = argument.strip()
        listed = re.fullmatch(r"\{(.*)\}", argument, re.S)
        if listed:
            words = [self.word(element) for element in split_top_level(listed.group(1), ",")]
            return None if "<>" in words else words
        ranged = re.search(r"\(\s*([\w:]+)\.begin\(\)\s*,\s*\1\.end\(\)\s*\)", argument)
        if ranged:
            return self.arrays.get(ranged.group(1).rsplit("::", 1)[-1])
        called = re.fullmatch(r"[\w:]*?(\w+)\(\)", argument)
        if called:
            definition = re.search(rf"\b{called.group(1)}\(\)\s*\{{", self.code)
            if definition:
                body = self.code[definition.end() : balanced(self.code, definition.end(), "{", "}")]
                arrays = set(re.findall(r"\bk\w+Words\b", body)) & set(self.arrays)
                if len(arrays) == 1:
                    return self.arrays[arrays.pop()]
        return None


def text_helper_templates(code: str, enum_words: EnumWords) -> list[str]:
    """Messages built by the range, enum and boolean text helpers of src/config/config.h."""
    templates = []
    for call in re.finditer(r"\b(InvalidRangeText|InvalidEnumText|InvalidBooleanText)\(", code):
        arguments = split_top_level(code[call.end() : balanced(code, call.end()) - 1], ",")
        name = literal_or_hole(arguments[0])
        if call.group(1) == "InvalidRangeText":
            low = literal_or_hole(arguments[2])
            high = arguments[3].strip() if len(arguments) > 3 else ""
            # An absent or empty upper bound reads "or greater"; a conditional one can give either.
            if high in ("", "{}", '""', "std::string()") or "?" in high:
                templates.append(f"Invalid {name}: <> (must be {low} or greater)")
            if high not in ("", "{}", '""', "std::string()"):
                templates.append(f"Invalid {name}: <> (must be {low} to {literal_or_hole(high)})")
        elif call.group(1) == "InvalidEnumText":
            words = enum_words.words(arguments[2])
            if not words:
                fail(f"cannot read the words of InvalidEnumText({name}, ..., {arguments[2].strip()[:60]})")
                continue
            allowed = ", ".join(words[:-1]) + " or " + words[-1] if len(words) > 1 else words[0]
            templates.append(f"Invalid {name} value: <> (must be {allowed})")
        else:
            templates.append(f"Invalid {name} value: <> (must be true, false, on, off, yes, no, 1 or 0)")
    return templates


def wire_error_templates(source_root: Path) -> dict[str, str]:
    """Every TCP error message template in WIRE_ERROR_SOURCES, with its file.

    A template is the text after the class token, as the error table lists it.
    """
    tokens = error_class_tokens(source_root)
    enum_words = EnumWords(source_root)
    templates: dict[str, str] = {}
    for relative, function in WIRE_ERROR_SOURCES:
        code, _ = scan_cpp((source_root / relative).read_text(encoding="utf-8"))
        if function is not None:
            code = function_body(code, function)
            if not code:
                fail(f"WIRE_ERROR_SOURCES names a function {relative} does not define: {function}")
                continue
        expressions: list[str] = []
        for call in re.finditer(
            r"\b(MakeError|refuse|Refuse|FormatErrorReply|Invalid|no_effect|QuotedValueError"
            r"|SyntaxError|ParseConditions)\(",
            code,
        ):
            arguments = split_top_level(code[call.end() : balanced(code, call.end()) - 1], ",")
            # MakeError takes the message second; the refusal and syntax helpers take it last.
            if call.group(1) != "MakeError":
                expressions.append(arguments[-1])
            elif len(arguments) > 1:
                expressions.append(arguments[1])
        expressions += re.findall(
            r'(?:\*message|\berror_msg)\s*=\s*((?:"(?:[^"\\]|\\.)*"|[^;"])+);', code
        )
        # A message held in a named constant is spelled where it is declared.
        constants = dict(
            re.findall(
                r'constexpr (?:const char\*|std::string_view) (k\w+) = ("(?:[^"\\]|\\.)*");', code
            )
        )
        for expression in expressions:
            expression = re.sub(
                r"\bk\w+\b", lambda m: constants.get(m.group(0), m.group(0)), expression
            )
            for template in message_templates(expression):
                templates.setdefault(without_class_token(template, tokens), relative)
        for template in text_helper_templates(code, enum_words):
            templates.setdefault(template, relative)
    return templates


def template_pattern(template: str) -> re.Pattern:
    """Match documented text against a template whose "<>" parts vary."""
    return re.compile(".+".join(re.escape(part) for part in template.split("<>")))


def documented_error_messages(text: str) -> list[str]:
    """Messages in the first column of the protocol page's error table."""
    for block in re.findall(r"(?:^\|.*\n)+", strip_code(text), re.M):
        if "`Empty command`" not in block:
            continue
        messages = []
        for row in block.splitlines()[2:]:
            cell = re.split(r"(?<!\\)\|", row)[1]
            messages += [m.replace("\\|", "|") for m in re.findall(r"`([^`]+)`", cell)]
        return messages
    return []


def headings(text: str) -> list[int]:
    """Return the nesting level of every heading, in document order."""
    return [len(m.group(1)) for m in re.finditer(r"^(#{1,6}) ", strip_code(text), re.M)]


def schema_leaves(schema: dict) -> dict:
    """Return every leaf key of the configuration schema by dotted path."""
    leaves = {}

    def visit(node: dict, dotted: str):
        properties = node.get("properties")
        if properties is None:
            leaves[dotted] = node
            return
        for name, child in properties.items():
            visit(child, f"{dotted}.{name}" if dotted else name)

    visit(schema, "")
    return leaves


def config_tree_leaves(display_source: str) -> set:
    """Dotted leaf paths ConfigToJson builds, read from its initializer lists."""
    start = display_source.index("nlohmann::json ConfigToJson(")
    end = display_source.index("\n}\n", start)
    body = re.sub(r"//[^\n]*", "", display_source[start:end])

    def skip_expression(pos: int) -> int:
        """Index of the '}' closing the element whose expression starts at pos."""
        depth = 0
        while pos < len(body):
            char = body[pos]
            if char == '"':
                pos = body.index('"', pos + 1)
            elif char in "({[":
                depth += 1
            elif char in ")]":
                depth -= 1
            elif char == "}":
                if depth == 0:
                    return pos
                depth -= 1
            pos += 1
        raise ValueError("unterminated initializer in ConfigToJson")

    def parse_object(pos: int, prefix: str, leaves: set) -> int:
        """Collect the leaves of the object whose '{' is at pos; return the index after its '}'."""
        pos += 1
        while True:
            while body[pos] in " \n\t,":
                pos += 1
            if body[pos] == "}":
                return pos + 1
            key = re.compile(r'\{\s*"(\w+)"\s*,\s*').match(body, pos)
            if key is None:
                raise ValueError(f"unexpected initializer in ConfigToJson near: {body[pos:pos + 40]!r}")
            dotted = f"{prefix}.{key.group(1)}" if prefix else key.group(1)
            pos = key.end()
            if body[pos] == "{":
                pos = parse_object(pos, dotted, leaves)
            else:
                leaves.add(dotted)
                pos = skip_expression(pos)
            while body[pos] != "}":
                pos += 1
            pos += 1

    leaves: set = set()
    for assignment in re.finditer(r'json((?:\["\w+"\])+)\s*=\s*', body):
        dotted = ".".join(re.findall(r'"(\w+)"', assignment.group(1)))
        if body[assignment.end()] == "{":
            parse_object(assignment.end(), dotted, leaves)
        else:
            leaves.add(dotted)
    return leaves


def check_generated_docs(source_root: Path) -> None:
    """The configuration reference and example config are current."""
    result = subprocess.run(
        [
            sys.executable,
            str(source_root / "support" / "generate_config_docs.py"),
            "--check",
            "--source-root",
            str(source_root),
        ],
        check=False,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
    )
    if result.returncode != 0:
        fail(f"generated configuration docs are stale:\n{result.stdout.strip()}")


def check_schema_wiring(source_root: Path) -> None:
    """Every schema key is parsed, introspectable and read by the server."""
    config_dir = source_root / "src" / "config"
    schema = json.loads((config_dir / "config-schema.json").read_text(encoding="utf-8"))
    leaves = schema_leaves(schema)

    manager = (config_dir / "runtime_variable_manager.cpp").read_text(encoding="utf-8")
    declared = set(re.findall(r'\{"([\w.]+)",\s*(?:true|false)\}', manager))
    display = (config_dir / "config_help.cpp").read_text(encoding="utf-8")
    tree_leaves = config_tree_leaves(display)

    for name in sorted(set(leaves) - declared):
        fail(f"schema key is not declared in kVariableMutability: {name}")
    for name in sorted(declared - set(leaves)):
        fail(f"kVariableMutability declares a key the schema does not define: {name}")
    for name in sorted(declared - tree_leaves):
        fail(f"SHOW VARIABLES cannot resolve a value for (not a ConfigToJson leaf): {name}")

    parser = (config_dir / "config.cpp").read_text(encoding="utf-8")
    for dotted in sorted(leaves):
        key = dotted.rsplit(".", 1)[-1]
        if f'"{key}"' not in parser:
            fail(f"schema key has no parse site in config.cpp: {dotted}")
        if f'"{key}"' not in display:
            fail(f"schema key is absent from the CONFIG SHOW output: {dotted}")

    # A key the server never reads configures nothing, however carefully it is
    # parsed and documented. The struct field is named after the schema key
    # except where the parser converts units.
    field_names = {
        "cache.max_memory_mb": "max_memory_bytes",
    }
    consumers = "\n".join(
        path.read_text(encoding="utf-8", errors="ignore")
        for path in sorted((source_root / "src").rglob("*"))
        if path.is_file()
        and path.suffix in (".cpp", ".h", ".c")
        and "config" not in path.parts[-2:]
    )
    for dotted in sorted(leaves):
        if dotted in UNREAD_SCHEMA_KEYS:
            continue
        field = field_names.get(dotted, dotted.rsplit(".", 1)[-1])
        if not re.search(r"(?:\.|->)" + re.escape(field) + r"\b", consumers):
            fail(f"no code outside src/config reads the schema key: {dotted}")
    for dotted in UNREAD_SCHEMA_KEYS:
        if dotted not in leaves:
            fail(f"UNREAD_SCHEMA_KEYS names a key the schema dropped: {dotted}")

    # An integer key that accepts 0 almost always gives 0 a second meaning --
    # "disabled", "unlimited", "auto" -- and the value is useless, or actively
    # misleading, until the schema says which. `wal.sync_interval_ms` is the
    # cautionary case: 0 read as "no periodic fsync" but means "fsync always".
    # Continuous quantities are exempt: for a weight or a threshold, 0 is just
    # the bottom of the range.
    for dotted, node in sorted(leaves.items()):
        if node.get("type") != "integer" or node.get("minimum") != 0:
            continue
        for field in ("description", "description_ja"):
            if "0 =" not in node.get(field, ""):
                fail(f"schema key accepts 0 without saying what it means: {dotted}")

    check_documented_yaml_keys(source_root, schema, leaves)


def check_documented_yaml_keys(source_root: Path, schema: dict, leaves: dict) -> None:
    """Every key in a documented config sample is a key the schema defines."""
    sections = {dotted.rsplit(".", 1)[-1] for dotted, _ in walk_schema_sections(schema)}
    known = sections | {dotted.rsplit(".", 1)[-1] for dotted in leaves}
    top_level = "|".join(schema["properties"])

    pages = sorted((source_root / "docs").rglob("*.md"))
    pages += [source_root / "README.md", source_root / "README_ja.md"]
    for page in pages:
        text = page.read_text(encoding="utf-8")
        for language, block in FENCED_BLOCK.findall(text):
            if language != "yaml":
                continue
            lines = block.split("\n")
            # Only inspect blocks that are nvecd configuration rather than, say,
            # a Kubernetes manifest.
            if not any(re.match(rf"^({top_level}):\s*$", line) for line in lines):
                continue
            for line in lines:
                match = re.match(r"^\s*([a-z_][a-z0-9_]*):", line)
                if match and match.group(1) not in known:
                    fail(
                        f"{page.name} documents a config key the schema does not "
                        f"define: {match.group(1)}"
                    )


def walk_schema_sections(schema: dict):
    """Yield (dotted path, node) for every node that owns child properties."""

    def visit(node: dict, dotted: str):
        properties = node.get("properties", {})
        if dotted:
            yield dotted, node
        for name, child in properties.items():
            if "properties" in child:
                yield from visit(child, f"{dotted}.{name}" if dotted else name)

    yield from visit(schema, "")


def multi_line_reply_words(source_root: Path) -> list[str]:
    """The words of kMultiLineReplyWords, in table order."""
    text = (source_root / RESPONSE_WORDS).read_text(encoding="utf-8")
    constants = dict(re.findall(r'constexpr std::string_view (k\w+) = "([^"]*)";', text))
    table = re.search(r"kMultiLineReplyWords = \{(.*?)\};", text, re.DOTALL)
    if table is None:
        fail(f"{RESPONSE_WORDS} has no kMultiLineReplyWords table")
        return []
    words = []
    for name in re.findall(r"k\w+", table.group(1)):
        if name not in constants:
            fail(f"kMultiLineReplyWords names an undefined constant: {name}")
            continue
        words.append(constants[name])
    if not words:
        fail("kMultiLineReplyWords is empty")
    return words


def markdown_tables(text: str) -> list[list[str]]:
    """The first cell of every row of each table, outside fenced blocks."""
    tables: list[list[str]] = []
    current: list[str] = []
    for line in strip_code(text).split("\n"):
        if line.startswith("|"):
            cell = line.split("|")[1].strip()
            if not re.fullmatch(r"-+", cell):
                current.append(cell)
        elif current:
            tables.append(current)
            current = []
    if current:
        tables.append(current)
    return tables


def check_reply_words(source_root: Path) -> None:
    """One table of multi-line reply words, mirrored by the docs and the e2e client."""
    words = multi_line_reply_words(source_root)
    if not words:
        return
    if len(set(words)) != len(words):
        fail(f"kMultiLineReplyWords repeats a word: {words}")

    for language in ("en", "ja"):
        text = (source_root / "docs" / language / "protocol.md").read_text(encoding="utf-8")
        framing = [table for table in markdown_tables(text) if "`+OK`" in table]
        if len(framing) != 1:
            fail(f"{language}/protocol.md needs exactly one framing table with a `+OK` row")
            continue
        documented = []
        for cell in framing[0]:
            match = re.fullmatch(r"`OK ([A-Z_]+)[^`]*`", cell)
            if match:
                documented.append(match.group(1))
        if sorted(documented) != sorted(words):
            fail(
                f"{language}/protocol.md framing table lists {sorted(documented)}, "
                f"{RESPONSE_WORDS} lists {sorted(words)}"
            )

    client = (source_root / E2E_CLIENT).read_text(encoding="utf-8")
    match = re.search(r"^MULTI_LINE_REPLY_WORDS = \((.*?)\)", client, re.MULTILINE | re.DOTALL)
    if match is None:
        fail(f"{E2E_CLIENT} has no MULTI_LINE_REPLY_WORDS tuple")
        return
    mirrored = re.findall(r'"([^"]*)"', match.group(1))
    if mirrored != words:
        fail(f"{E2E_CLIENT} MULTI_LINE_REPLY_WORDS is {mirrored}, {RESPONSE_WORDS} lists {words}")


def check_wire_vocabulary(source_root: Path) -> None:
    """Every documented field, status word and JSON key exists in the source."""
    code_parts = []
    literal_words: set[str] = set()
    for path in sorted((source_root / "src").rglob("*")):
        if not (path.is_file() and path.suffix in (".cpp", ".h", ".c")):
            continue
        code, literals = scan_cpp(path.read_text(encoding="utf-8", errors="ignore"))
        code_parts.append(code)
        for literal in literals:
            literal_words.update(re.findall(r"[A-Za-z_][A-Za-z0-9_]*", literal))
    sources = "\n".join(code_parts)
    reply_words = set(multi_line_reply_words(source_root))
    without_literals = re.sub(r'"(?:[^"\\\n]|\\.)*"', "", sources)
    identifiers = set(re.findall(r"[A-Za-z_][A-Za-z0-9_]*", without_literals))
    # A status sent through a response_words.h constant: defined there and used elsewhere.
    reply_constants = re.findall(
        r'constexpr std::string_view (kReply\w+) = "([^"]*)";',
        (source_root / RESPONSE_WORDS).read_text(encoding="utf-8"),
    )
    constant_words = {
        value
        for name, value in reply_constants
        if len(re.findall(rf"\b{name}\b", without_literals)) > 1
    }
    magics = {
        bytes.fromhex(value)[::-1].decode("latin-1")
        for value in re.findall(r"constexpr uint32_t k\w*Magic = 0x([0-9A-Fa-f]{8})", sources)
    }

    def produced(token: str, name: str) -> bool:
        # A whole word of a string literal: text in a comment, or a longer word
        # that merely contains the token, is not output.
        if token in literal_words:
            return True
        return name in FORMAT_DOCS and (token in identifiers or token in magics)

    for language in ("en", "ja"):
        for name in WIRE_DOCS:
            path = source_root / "docs" / language / name
            text = path.read_text(encoding="utf-8")

            for token in sorted(backticked(text)):
                if not (FIELD_NAME.match(token) or STATUS_WORD.match(token)):
                    continue
                if not produced(token, name):
                    fail(
                        f"{language}/{name} documents a token no source produces: "
                        f"{token}"
                    )

            # Keys under "metadata" are the caller's own, not the server's.
            keys = set()
            for _language, block in FENCED_BLOCK.findall(text):
                block = re.sub(r'"metadata"\s*:\s*\{[^{}]*\}', '"metadata": {}', block)
                keys |= set(re.findall(r'"([a-z][a-z0-9_]*)"\s*:', block))
            for key in sorted(keys):
                if not produced(key, name):
                    fail(
                        f"{language}/{name} documents a response field no source "
                        f"produces: {key}"
                    )

            # A transcript in a fenced block is the most literal promise the
            # docs make, and the easiest to invent. Every success line must
            # name a status the dispatcher can actually format.
            for _language, block in FENCED_BLOCK.findall(text):
                for line in block.split("\n"):
                    match = RESPONSE_LINE.match(line.strip())
                    if match is None:
                        continue
                    status = match.group("status")
                    # A bare word only. Placeholders such as "[data]" and
                    # "<path>" stand for a value rather than naming a status.
                    if status is None or not RESPONSE_STATUS.match(status):
                        continue
                    if status in reply_words or status in constant_words:
                        continue
                    fail(
                        f"{language}/{name} shows a response the server cannot "
                        f"send: {line.strip()[:60]}"
                    )


def check_source_scanner() -> None:
    """Comment text never counts as output; literal text always does."""
    code, literals = scan_cpp(
        '// "comment_only"\n/* "block_only" */ x = "emitted_word: " + y; c = \'"\'; n = 1\'000;'
        ' s = R"(raw_word)"; t = "ERROR Tail\\r\\n";'
    )
    words = {w for literal in literals for w in re.findall(r"[A-Za-z_]\w*", literal)}
    if "comment_only" in code or {"comment_only", "block_only"} & words:
        fail("the source scanner reads comments as source")
    if not {"emitted_word", "raw_word", "Tail"} <= words:
        fail(f"the source scanner misses string literals: {sorted(words)}")
    if message_templates('flag ? "A " + name : std::string("B")') != ["A <>", "B"]:
        fail("message templates mishandle a conditional message")


def check_protocol_error_table(source_root: Path) -> None:
    """The protocol error table lists exactly the messages a TCP client can get.

    A documented row must be text some template in WIRE_ERROR_SOURCES produces,
    and every such template outside UNLISTED_ERROR_MESSAGES must have a row.
    """
    templates = wire_error_templates(source_root)
    patterns = {template: template_pattern(template) for template in templates}
    for template in UNLISTED_ERROR_MESSAGES:
        if template not in templates:
            fail(f"UNLISTED_ERROR_MESSAGES names a message no source sends: {template}")

    tokens = error_class_tokens(source_root)
    for language in ("en", "ja"):
        text = (source_root / "docs" / language / "protocol.md").read_text(encoding="utf-8")
        documented = [without_class_token(m, tokens) for m in documented_error_messages(text)]
        if not documented:
            fail(f"{language}/protocol.md has no error table")
            continue
        for message in documented:
            if not any(pattern.fullmatch(message) for pattern in patterns.values()):
                fail(f"{language}/protocol.md lists an error no source sends: {message}")
        for template, pattern in sorted(patterns.items()):
            listed = any(pattern.fullmatch(message) for message in documented)
            if template in UNLISTED_ERROR_MESSAGES:
                if listed and "<>" not in template:
                    fail(f"UNLISTED_ERROR_MESSAGES names a documented message: {template}")
                continue
            if not listed:
                fail(
                    f"{language}/protocol.md error table is missing "
                    f"{template!r} ({templates[template]})"
                )


def source_code(source_root: Path, relative: str) -> str:
    """Comment-free text of one source file."""
    return scan_cpp((source_root / relative).read_text(encoding="utf-8"))[0]


STRING_LITERAL = r'"(?:[^"\\]|\\.)*"'
LITERAL_OR_CODE = re.compile("(" + STRING_LITERAL + r")|([^\"]+|\")")


def join_adjacent_literals(code: str) -> str:
    """Merge string literals the compiler concatenates into one literal.

    Literals are tokenised left to right, so the closing quote of one literal
    never opens the next (an empty literal stays empty).
    """
    out: list[str] = []
    pending: str | None = None
    gap = ""
    for match in LITERAL_OR_CODE.finditer(code):
        literal, other = match.groups()
        if literal is not None:
            pending = literal if pending is None else pending[:-1] + literal[1:]
            gap = ""
        elif pending is not None and other.strip() == "":
            gap = other
        else:
            if pending is not None:
                out.append(pending + gap)
                pending, gap = None, ""
            out.append(other)
    if pending is not None:
        out.append(pending + gap)
    return "".join(out)


INFO_FIELDS = "src/server/handlers/info_fields.h"
INFO_FIELD_ROW = re.compile(
    r"\{\s*InfoSection::k(\w+),\s*\"(\w+)\",\s*InfoKind::k(\w+),\s*([^,]+),\s*TextFormat::k(\w+),"
    r"\s*\"(\w*)\",\s*MetricValue::k(\w+),\s*\"((?:[^\"\\]|\\.)*)\""
)
BANNED_SWITCH_SPELLINGS = re.compile(r"^enable$|enable_|_enable$")
BANNED_TIME_SUFFIXES = ("_seconds", "_secs", "_millis")
BYTES_UNIT = re.compile(r"\bbytes\b", re.I)


def schema_key_naming_problems(schema: dict) -> list[str]:
    """Schema leaves whose names break the switch, time-unit or byte-unit spelling."""
    problems = []
    for dotted, node in sorted(schema_leaves(schema).items()):
        key = dotted.rsplit(".", 1)[-1]
        if BANNED_SWITCH_SPELLINGS.search(key):
            problems.append(f"{dotted}: a switch is spelled `enabled` or `*_enabled`")
        if key.endswith(BANNED_TIME_SUFFIXES):
            problems.append(f"{dotted}: time suffixes are `_sec` and `_ms`")
        if BYTES_UNIT.search(node.get("description", "")) and not key.endswith(("_bytes", "_mb")):
            problems.append(f"{dotted}: a size in bytes is named `*_bytes` or `*_mb`")
    return problems


def check_schema_key_naming(source_root: Path) -> None:
    """Configuration keys spell switches, time units and byte units one way."""
    schema = json.loads((source_root / "src" / "config" / "config-schema.json").read_text(encoding="utf-8"))
    for problem in schema_key_naming_problems(schema):
        fail(f"schema key naming: {problem}")


# Each enum-valued configuration key and where its words are declared: a constant prefix in config.h,
# or None for the kLogLevelWords pairs of log_level.h.
SCHEMA_ENUM_OWNERS = {
    "vectors.distance_metric": ("src/config/config.h", r"kVectorsDistanceMetric\w+"),
    "similarity.index_type": ("src/config/config.h", r"kSimilarityIndexType\w+"),
    "snapshot.mode": ("src/config/config.h", r"kSnapshotMode\w+"),
    "replication.initial_role": ("src/config/config.h", r"kReplicationRole\w+"),
    "logging.level": ("src/utils/log_level.h", None),
}
CONFIG_ENUM_CALL = re.compile(r"\b(?:EnumError|InvalidEnumText)\((?:[^{};]*?),\s*\{([^}]*)\}")


def schema_enums(node: dict, prefix: str = "") -> dict[str, set[str]]:
    found: dict[str, set[str]] = {}
    for key, child in node.get("properties", {}).items():
        dotted = f"{prefix}{key}"
        if "enum" in child:
            found[dotted] = set(child["enum"])
        found.update(schema_enums(child, f"{dotted}."))
    return found


def enum_owner_words(source_root: Path, owner: str, constant: str | None) -> set[str]:
    code = source_code(source_root, owner)
    if constant is None:
        body = re.search(r"\bkLogLevelWords\b[^{]*\{\{(.*?)\}\};", code, re.S)
        return set(re.findall(r'\{"([a-z]+)",', body.group(1))) if body else set()
    return set(re.findall(rf'\b{constant}\s*=\s*"([^"]*)"', code))


def check_schema_enum_owners(source_root: Path) -> None:
    """Each schema enum equals its owner's words, and config code builds enum errors from them."""
    schema = json.loads((source_root / "src" / "config" / "config-schema.json").read_text(encoding="utf-8"))
    enums = schema_enums(schema)
    for key in sorted(set(enums) - set(SCHEMA_ENUM_OWNERS)):
        fail(f"config-schema.json enum {key} has no owner in SCHEMA_ENUM_OWNERS")
    for key, (owner, constant) in sorted(SCHEMA_ENUM_OWNERS.items()):
        if key not in enums:
            fail(f"SCHEMA_ENUM_OWNERS lists {key}, which config-schema.json does not declare as an enum")
            continue
        words = enum_owner_words(source_root, owner, constant)
        if words != enums[key]:
            fail(f"{key}: schema allows {sorted(enums[key])}, {owner} declares {sorted(words)}")
    for path in sorted((source_root / "src" / "config").glob("*.cpp")):
        relative = str(path.relative_to(source_root))
        code = source_code(source_root, relative)
        for match in CONFIG_ENUM_CALL.finditer(code):
            if '"' in match.group(1):
                line = code.count("\n", 0, match.start()) + 1
                fail(f"{relative}:{line}: enum error lists literal words; build it from the owner")


INFO_SURFACES = {"kOnInfo": (True, False), "kOnCacheStats": (False, True), "kOnInfo | kOnCacheStats": (True, True)}
COMMAND_FAMILIES = ("nvecd_commands_total", "nvecd_commands_failed_total")
METRIC_TABLE_HEADER = "| Metric | Type | INFO key | Meaning |"
LOG_WORDS = Path("src/utils/log_words.h")
LOG_WORD_DECLARATION = re.compile(r'\binline constexpr (LogEvent|LogType) \w+\{"([a-z0-9_]+)"\};')
LOG_UMBRELLA_EVENTS = ("server_warning", "server_error")
LOG_EVENTS_PAGE = "configuration.md"
LOG_EVENTS_HEADING = "### Log events"
LOG_EVENTS_TABLE_HEADER = "| Word | Level | Event | Meaning |"
LOG_EVENTS_TABLE_SEPARATOR = "|---|---|---|---|"
LOG_NO_UMBRELLA = "—"
LOG_CONSTANT_DECLARATION = re.compile(r'\binline constexpr (?:LogEvent|LogType) (\w+)\{"([a-z0-9_]+)"\};')
# A chain naming its event or type, the level call that ends a statement, and a helper taking the word as a parameter.
LOG_WORD_USE = r"\.(?:Event|Type)\(\s*(?:[\w:]*::)?({names})\s*\)"
LOG_LEVEL_CALL = re.compile(r"\.(Info|Warn|Error|Debug)\(\)\s*;$")
LOG_WORD_HELPER = re.compile(
    r"\b(\w+)\s*\(([^()]*?\b(?:utils::)?Log(?:Event|Type)\s+(\w+)\b[^()]*)\)\s*(?:const\s*)?\{"
)
LOG_EVENTS_TABLE_ROW = re.compile(r"^\| `([a-z0-9_]+)` \| (\w+) \| (?:`(\w+)`|(—)) \|")
METRIC_TABLE_ROW = re.compile(r"^\| `(nvecd_\w+)` \| (\w+) \| (?:`(\w+)`|(—)) \|")

# Keys whose metric is not the derived name; each entry must stay true.
METRIC_NAME_EXCEPTIONS = {
    "used_memory_bytes": "nvecd_memory_bytes",
    "total_queries": "nvecd_cache_queries_total",
    "cache_hit_rate": "nvecd_cache_hit_ratio",
    "uptime_seconds": "nvecd_start_time_seconds",
    "role": "nvecd_replication_role",
    "replication_link_state": "nvecd_replication_link_up",
    "replication_handover_state": "nvecd_replication_handover_unresolved",
}
# INFO Memory rows a sample may leave out, but only all together.
OPTIONAL_MEMORY_ROW = re.compile(r"process_\w+|\w*system_memory\w*")
INFO_SECTION_ORDER = ("Server", "Stats", "Commandstats", "Memory", "Cache", "Data", "Maintenance", "Replication")


def parse_info_field_rows(code: str) -> list[dict]:
    """Rows of the kInfoFields initializer in @p code; failures are recorded."""
    table = re.search(r"kInfoFields\[\]\s*=\s*\{", code)
    if table is None:
        fail(f"{INFO_FIELDS} has no kInfoFields table")
        return []
    body = join_adjacent_literals(code[table.end() : balanced(code, table.end(), "{", "}") - 1])
    expected = body.count("{InfoSection::k")
    rows = []
    for match in INFO_FIELD_ROW.finditer(body):
        section, key, kind, surfaces, text, metric, metric_value, help_text = match.groups()
        surfaces = surfaces.strip()
        if surfaces not in INFO_SURFACES:
            fail(f"{INFO_FIELDS} row {key} has an unrecognised surfaces value: {surfaces}")
            continue
        on_info, on_cache_stats = INFO_SURFACES[surfaces]
        rows.append(
            {
                "section": section,
                "key": key,
                "kind": kind,
                "on_info": on_info,
                "on_cache_stats": on_cache_stats,
                "text": text,
                "metric": metric,
                "metric_value": metric_value,
                "help": unescape(help_text),
            }
        )
    if not rows:
        fail(f"{INFO_FIELDS} has no parsable kInfoFields rows")
    elif len(rows) != expected and not any(INFO_FIELDS in f for f in failures):
        fail(f"{INFO_FIELDS} has {expected} rows but {len(rows)} parsed; a row departs from the positional layout")
    return rows


def info_field_rows(source_root: Path) -> list[dict]:
    """The rows of kInfoFields in table order."""
    return parse_info_field_rows(source_code(source_root, INFO_FIELDS))


def check_info_field_parser() -> None:
    """The row parser reads comment-separated, clang-format-off style rows."""
    sample = (
        "inline constexpr InfoField kInfoFields[] = {\n// c\n"
        '    {InfoSection::kServer, "a_b", InfoKind::kCounter, kOnInfo | kOnCacheStats, TextFormat::kPlain,\n'
        '     "nvecd_a", MetricValue::kSame, "It\'s " "joined",\n     [](const X& in) -> R { return {1}; }},\n};\n'
    )
    kept = len(failures)
    rows = parse_info_field_rows(scan_cpp(sample)[0])
    ok = (
        len(rows) == 1
        and rows[0]["key"] == "a_b"
        and rows[0]["on_info"]
        and rows[0]["on_cache_stats"]
        and rows[0]["help"] == "It's joined"
    )
    del failures[kept:]
    if not ok:
        fail(f"the INFO field row parser misreads a sample table: {rows}")


def hand_written_metrics(source_root: Path) -> tuple[dict[str, str], dict[str, str]]:
    """TYPE and HELP of the metric families HandleMetrics writes itself."""
    code = source_code(source_root, "src/server/http_server.cpp")
    body = join_adjacent_literals(function_body(code, "HandleMetrics"))
    types = dict(re.findall(r'"# TYPE (nvecd_\w+) (\w+)\\n"', body))
    helps = dict(re.findall(r'"# HELP (nvecd_\w+) ([^"\\]+)\\n"', body))
    for name in COMMAND_FAMILIES:
        if name not in types or name not in helps:
            fail(f"HandleMetrics no longer emits the HELP and TYPE of {name}")
    return {n: types[n] for n in COMMAND_FAMILIES if n in types}, {n: helps[n] for n in COMMAND_FAMILIES if n in helps}


def check_metrics_exposition(source_root: Path) -> None:
    """Documented metric names, types, help text and INFO keys match /metrics."""
    rows = info_field_rows(source_root)
    if not rows:
        return
    if join_adjacent_literals('"a \\" " "b", "", "c" "d" ;') != '"a \\" b", "", "cd" ;':
        fail("adjacent string literals are joined wrongly")
    types, helps = hand_written_metrics(source_root)
    keys: dict[str, str] = {}
    for row in rows:
        if row["metric"]:
            types[row["metric"]] = "counter" if row["kind"] == "Counter" else "gauge"
            helps[row["metric"]] = row["help"]
            keys[row["metric"]] = row["key"]

    for language in ("en", "ja"):
        text = (source_root / "docs" / language / "http-api.md").read_text(encoding="utf-8")
        for _language, block in FENCED_BLOCK.findall(text):
            for name, kind in re.findall(r"^# TYPE (nvecd_\w+) (\w+)$", block, re.M):
                if types.get(name) != kind:
                    fail(f"{language}/http-api.md shows '# TYPE {name} {kind}'; code: {types.get(name)}")
            for name, help_text in re.findall(r"^# HELP (nvecd_\w+) (.+)$", block, re.M):
                if helps.get(name) != help_text:
                    fail(f"{language}/http-api.md shows '# HELP {name} {help_text}'; code: {helps.get(name)}")

        table_lines: list[str] = []
        lines = strip_code(text).split("\n")
        if METRIC_TABLE_HEADER in lines:
            for line in lines[lines.index(METRIC_TABLE_HEADER) + 2 :]:
                if not line.startswith("|"):
                    break
                table_lines.append(line)
        if not table_lines:
            fail(f"{language}/http-api.md has no metrics table headed '{METRIC_TABLE_HEADER}'")
            continue
        documented: dict[str, tuple[str, str | None]] = {}
        for line in table_lines:
            match = METRIC_TABLE_ROW.match(line)
            if match is None:
                fail(f"{language}/http-api.md metrics table row does not parse: {line[:70]}")
                continue
            name, kind, key, dash = match.groups()
            documented[name] = (kind, key if dash is None else None)
        for name, (kind, key) in sorted(documented.items()):
            if types.get(name) != kind:
                fail(f"{language}/http-api.md types {name} as {kind}; code: {types.get(name)}")
            if name in COMMAND_FAMILIES:
                if key is not None:
                    fail(f"{language}/http-api.md gives {name} an INFO key; it has none")
            elif key != keys.get(name):
                fail(f"{language}/http-api.md names INFO key {key} for {name}; code: {keys.get(name)}")
        for name in sorted(set(types) - set(documented)):
            fail(f"{language}/http-api.md metric table is missing {name}")


def check_metric_naming(source_root: Path) -> None:
    """Every metric name follows from its INFO key, apart from named exceptions."""
    rows = info_field_rows(source_root)
    if not rows:
        return
    by_key = {row["key"]: row for row in rows}
    seen: dict[str, str] = {}
    for row in rows:
        key, kind, metric = row["key"], row["kind"], row["metric"]
        if metric_value_problem := {
            "MsToSeconds": None if key.endswith("_ms") else "a key ending _ms",
            "StartTime": None if key == "uptime_seconds" else "the key uptime_seconds",
            "IsPrimary": None if kind == "Text" else "a text row",
            "IsStreaming": None if kind == "Text" else "a text row",
            "IsHandoverUnresolved": None if kind == "Text" else "a text row",
        }.get(row["metric_value"]):
            fail(f"{INFO_FIELDS} row {key} uses MetricValue::k{row['metric_value']}, which needs {metric_value_problem}")
        if not metric:
            continue
        if metric in seen:
            fail(f"metric {metric} is named by both {seen[metric]} and {key}")
        seen[metric] = key
        if kind == "Counter" and not metric.endswith("_total"):
            fail(f"counter metric {metric} must end _total")
        if kind != "Counter" and metric.endswith("_total"):
            fail(f"non-counter metric {metric} must not end _total")
        if key.endswith(("_ms", "_seconds", "_timestamp")) and not metric.endswith("_seconds"):
            if key not in METRIC_NAME_EXCEPTIONS:
                fail(f"metric {metric} for {key} must end _seconds")
        if key.endswith("_bytes") and not metric.endswith("_bytes"):
            fail(f"metric {metric} for {key} must end _bytes")
        if (key.endswith("_ratio") or key == "cache_hit_rate") and not metric.endswith("_ratio"):
            fail(f"metric {metric} for {key} must end _ratio")

        expected = "nvecd_" + key
        if kind == "Counter":
            expected = "nvecd_" + (key[6:] if key.startswith("total_") else key) + "_total"
        if key.endswith("_ms"):
            expected = expected[: -len("_ms")] + "_seconds"
        elif key.endswith("_timestamp"):
            expected += "_seconds"
        if key in METRIC_NAME_EXCEPTIONS:
            if metric != METRIC_NAME_EXCEPTIONS[key]:
                fail(f"metric exception for {key} expects {METRIC_NAME_EXCEPTIONS[key]}; code: {metric}")
        elif metric != expected:
            fail(f"metric {metric} for {key} should be {expected}")

    for key, metric in sorted(METRIC_NAME_EXCEPTIONS.items()):
        if key not in by_key:
            fail(f"METRIC_NAME_EXCEPTIONS names a key with no row: {key}")
        elif by_key[key]["metric"] != metric:
            fail(f"METRIC_NAME_EXCEPTIONS expects {metric} for {key}; code: {by_key[key]['metric']}")


def check_cache_stats_fields(source_root: Path) -> None:
    """CACHE STATS samples and the /cache/stats body match the table rows."""
    rows = info_field_rows(source_root)
    http_code = source_code(source_root, "src/server/http_admin_routes.cpp")
    extra = re.findall(r'response\["(\w+)"\]', function_body(http_code, "HandleCacheStats"))
    if not rows or not extra:
        fail("cannot locate the fields the CACHE STATS surfaces emit")
        return
    tcp = [row["key"] for row in rows if row["on_cache_stats"]]
    http = tcp + extra

    for path in sorted((source_root / "docs").rglob("*.md")):
        for _language, block in FENCED_BLOCK.findall(path.read_text(encoding="utf-8")):
            lines = [line for line in block.split("\n") if line.strip()]
            if "OK CACHE_STATS" not in lines[:3]:
                continue
            start = lines.index("OK CACHE_STATS") + 1
            shown = [line.split(":", 1)[0] for line in lines[start:] if line != "END"]
            if shown != tcp or lines[-1] != "END":
                fail(f"{path.relative_to(source_root)} CACHE STATS sample differs from the table: {shown}")

    for language in ("en", "ja"):
        text = (source_root / "docs" / language / "http-api.md").read_text(encoding="utf-8")
        section = re.search(r"^### `GET /cache/stats`\n(.*?)^#", text, re.M | re.S)
        if section is None:
            fail(f"{language}/http-api.md has no GET /cache/stats section")
            continue
        for _language, block in FENCED_BLOCK.findall(section.group(1)):
            shown = re.findall(r'^\s*"(\w+)"\s*:', block, re.M)
            if shown and sorted(shown) != sorted(http):
                fail(f"{language}/http-api.md /cache/stats sample differs from the handler: {shown}")


CACHE_STATS_SETTING_ROWS = (
    "min_query_cost_ms",
    "ttl_sec",
    "compression_enabled",
    "eviction_batch_size",
    "max_memory_mb",
)


def check_cache_stats_settings(source_root: Path) -> None:
    """The CACHE STATS rows that echo settings are cache.* schema keys."""
    schema = json.loads((source_root / "src" / "config" / "config-schema.json").read_text(encoding="utf-8"))
    leaves = schema_leaves(schema)
    rows = {row["key"] for row in info_field_rows(source_root) if row["on_cache_stats"]}
    for key in CACHE_STATS_SETTING_ROWS:
        if key not in rows:
            fail(f"CACHE STATS has no row named {key}")
        if f"cache.{key}" not in leaves:
            fail(f"CACHE STATS row {key} is not a cache.* schema key")


def check_info_samples(source_root: Path) -> None:
    """Each INFO sample lists, per section, the rows INFO shows in table order."""
    rows = info_field_rows(source_root)
    if not rows:
        return
    expected: dict[str, list[str]] = {}
    for row in rows:
        if row["on_info"]:
            expected.setdefault(row["section"], []).append(row["key"])

    for path in sorted((source_root / "docs").rglob("*.md")):
        name = str(path.relative_to(source_root))
        for _language, block in FENCED_BLOCK.findall(path.read_text(encoding="utf-8")):
            lines = [line.rstrip() for line in block.split("\n") if line.strip()]
            if "OK INFO" not in [line.lstrip("> ").strip() for line in lines[:3]] or "..." in lines:
                continue
            sections: dict[str, list[str]] = {}
            order: list[str] = []
            current = None
            for line in lines:
                heading = re.fullmatch(r"# (\w+)", line)
                if heading:
                    current = heading.group(1)
                    order.append(current)
                    sections[current] = []
                elif current is not None and line != "END" and not re.match(r"replica\d+:", line):
                    sections[current].append(line.split(":", 1)[0])
            if order != [s for s in INFO_SECTION_ORDER if s in order] or set(order) != set(INFO_SECTION_ORDER):
                fail(f"{name} INFO sample has sections {order}; expected {list(INFO_SECTION_ORDER)}")
            for section, shown in sections.items():
                if section == "Commandstats":
                    if not shown or not all(key.startswith("cmdstat_") for key in shown):
                        fail(f"{name} INFO sample Commandstats holds a non-cmdstat line: {shown}")
                    continue
                want = expected.get(section, [])
                optional = [k for k in want if section == "Memory" and OPTIONAL_MEMORY_ROW.fullmatch(k)]
                if shown not in (want, [k for k in want if k not in optional]):
                    fail(f"{name} INFO sample section {section} lists {shown}; table: {want}")


def check_ivf_numbers(source_root: Path) -> None:
    """Every number in the IVF section is a schema default or an IvfIndex constant."""
    schema_path = source_root / "src" / "config" / "config-schema.json"
    schema = json.loads(schema_path.read_text(encoding="utf-8"))
    similarity = schema["properties"]["similarity"]["properties"]
    allowed = {"0"} | {
        str(node["default"]) for key, node in similarity.items() if key.startswith("ivf_")
    }
    header = (source_root / "src" / "vectors" / "ivf_index.h").read_text(encoding="utf-8")
    allowed |= set(re.findall(r"static constexpr \w+ k\w+ = (\d+);", header))
    for language in ("en", "ja"):
        text = (source_root / "docs" / language / "vector-search.md").read_text(encoding="utf-8")
        section = re.search(r"^### ivf\n(.*?)^#", strip_code(text), re.M | re.S)
        if section is None:
            fail(f"{language}/vector-search.md has no ivf section")
            continue
        for number in re.findall(r"(?<![\w.])\d[\d,]*(?![\w.])", section.group(1)):
            if number.replace(",", "") not in allowed:
                fail(
                    f"{language}/vector-search.md ivf section states {number}, "
                    "which no IVF constant holds"
                )


def constant_value(source: str, name: str) -> int | None:
    """Evaluate the integer initializer of constant `name`; other constants it names are resolved too."""
    match = re.search(rf"\b{name}\s*=\s*([^;]+);", source)
    if match is None:
        return None
    expression = re.sub(r"(?<=\d)(?:[uU][lL]{0,2}|[lL]{1,2}[uU]?)\b", "", match.group(1))
    for bits in ("8", "16", "32"):
        expression = expression.replace(f"std::numeric_limits<uint{bits}_t>::max()", str(2 ** int(bits) - 1))
    for other in set(re.findall(r"\bk\w+", expression)):
        value = constant_value(source, other)
        if value is None:
            return None
        expression = re.sub(rf"\b{other}\b", str(value), expression)
    if not re.fullmatch(r"[\d\s*+()-]+", expression):
        return None
    return int(eval(expression, {"__builtins__": {}}))  # digits and operators only, checked above


def check_documented_limits(source_root: Path) -> None:
    """Each restated limit equals the constant that sets it, in every place that restates it."""
    for name, header, unit, places in DOCUMENTED_LIMITS:
        value = constant_value((source_root / header).read_text(encoding="utf-8"), name)
        if value is None:
            fail(f"{header}: cannot evaluate {name}")
            continue
        if unit == "MiB":
            if value % (1024 * 1024) != 0:
                fail(f"{header}: {name} = {value} is not a whole number of MiB")
                continue
            value //= 1024 * 1024
        for path, phrase in places:
            text = (source_root / path).read_text(encoding="utf-8")
            pattern = re.escape(phrase).replace(re.escape("{n}"), r"(\d+)")
            stated = re.findall(pattern, text)
            if not stated:
                fail(f"{path} no longer says {phrase!r}, which restates {name}")
            for number in stated:
                if int(number) != value:
                    fail(f"{path} says {phrase.replace('{n}', number)!r}, but {name} is {value}{(' ' + unit) if unit else ''}")


def json_samples(text: str) -> list[tuple[int, str, str, bool]]:
    """Every ```json block as (line, nearest heading, body, first block under that heading)."""
    samples = []
    heading = ""
    first = True
    lines = text.split("\n")
    index = 0
    while index < len(lines):
        line = lines[index]
        if line.startswith("```"):
            end = index + 1
            while end < len(lines) and not lines[end].startswith("```"):
                end += 1
            if line.strip() == "```json":
                samples.append((index + 1, heading, "\n".join(lines[index + 1 : end]), first))
                first = False
            index = end + 1
            continue
        if line.startswith("#"):
            heading = line
            first = True
        index += 1
    return samples


def unsorted_object(value, path: str = "$") -> str | None:
    """Path of the first object, depth first, whose keys are not in sorted order."""
    if isinstance(value, list):
        for position, item in enumerate(value):
            found = unsorted_object(item, f"{path}[{position}]")
            if found:
                return found
        return None
    if not isinstance(value, dict):
        return None
    keys = list(value)
    if keys != sorted(keys):
        return path
    for key, item in value.items():
        found = unsorted_object(item, f"{path}.{key}")
        if found:
            return found
    return None


def prose_json_samples(text: str) -> list[tuple[int, str]]:
    """Every `{...}` inline code span outside fences, and every `{` line of a ```text block, as (line, body)."""
    samples = []
    in_fence = False
    fence_kind = ""
    for number, line in enumerate(text.split("\n"), start=1):
        if line.startswith("```"):
            in_fence = not in_fence
            fence_kind = line[3:].strip() if in_fence else ""
            continue
        if in_fence:
            if fence_kind == "text" and line.strip().startswith("{"):
                samples.append((number, line.strip()))
            continue
        samples.extend((number, span) for span in re.findall(r"`(\{[^`]*\})`", line))
    return samples


def check_json_sample_order(source_root: Path) -> None:
    """A JSON reply sample -- a ```json block, an inline object or a ```text line -- lists keys sorted, as nlohmann::json emits them."""
    for language in ("en", "ja"):
        for page in sorted((source_root / "docs" / language).glob("*.md")):
            relative = f"{language}/{page.name}"
            for line, heading, body, first in json_samples(page.read_text(encoding="utf-8")):
                try:
                    sample = json.loads(body, object_pairs_hook=dict)
                except json.JSONDecodeError as error:
                    fail(f"{relative}:{line}: json sample does not parse ({error})")
                    continue
                root = sample if isinstance(sample, dict) else {}
                named_request = any(
                    page.name == request_page and key in root and "status" not in root
                    for request_page, key in JSON_REQUEST_SAMPLES
                )
                response = "status" in root or "error" in root or heading.startswith("### `GET")
                if not response and ((first and heading.startswith("### `POST")) or named_request):
                    continue
                if not response:
                    fail(
                        f"{relative}:{line}: json sample is neither a request (first block under a "
                        "### `POST heading) nor a response (status or error key, or under a ### `GET heading)"
                    )
                    continue
                found = unsorted_object(sample)
                if found:
                    fail(f"{relative}:{line}: response sample keys at {found} are not sorted, unlike the server's output")
            # Prose and text-block objects are replies when the root has status, error or code; a log line
            # (time and level first, by design) and a listed non-reply are not. A bare key list such as
            # {"code","error"} names a reply's keys and is held to the same order.
            for line, body in prose_json_samples(page.read_text(encoding="utf-8")):
                if any(page.name == skip_page and body.startswith(prefix) for skip_page, prefix in PROSE_JSON_NON_REPLIES):
                    continue
                key_list = re.fullmatch(r'\{"(\w+)"(?:,\s*"\w+")*\}', body)
                if key_list:
                    keys = re.findall(r'"(\w+)"', body)
                    if {"status", "error", "code"} & set(keys) and keys != sorted(keys):
                        fail(f"{relative}:{line}: reply keys {body} are not in the server's sorted order")
                    continue
                try:
                    sample = json.loads(body, object_pairs_hook=dict)
                except json.JSONDecodeError:
                    continue
                root = sample if isinstance(sample, dict) else {}
                if not ({"status", "error", "code"} & set(root)) or {"time", "level"} <= set(root):
                    continue
                found = unsorted_object(sample)
                if found:
                    fail(f"{relative}:{line}: reply sample keys at {found} are not sorted, unlike the server's output")


def check_client_api_signatures(source_root: Path) -> None:
    """Signatures in the client guide match the shipped public headers.

    A public header doc comment outranks the guide, so when they disagree the
    guide is what moves. Nothing detected the disagreement until this check:
    `Save()` changed its return type in the header while both guides went on
    promising the old one.
    """
    client_dir = source_root / "src" / "client"
    cpp_header = (client_dir / "nvecdclient.h").read_text(encoding="utf-8")
    c_header = (client_dir / "nvecdclient_c.h").read_text(encoding="utf-8")

    for language in ("en", "ja"):
        guide = (
            source_root / "docs" / language / "client-library.md"
        ).read_text(encoding="utf-8")
        tokens = re.findall(r"`([^`\n]{1,90})`", guide)

        for token in tokens:
            match = CPP_SIGNATURE.match(token)
            if match is None:
                continue
            returns, name = match.group("returns"), match.group("name")
            if not re.search(rf"\b{re.escape(name)}\s*\(", cpp_header):
                fail(
                    f"{language} client guide documents a method that "
                    f"nvecdclient.h does not declare: {token}"
                )
                continue
            if returns is None:
                continue
            declared = re.search(
                r"Expected<\s*([\w:<>, ]+?)(?:\s*,\s*[\w:]*Error)?\s*>\s+"
                rf"{re.escape(name)}\s*\(",
                cpp_header,
            )
            if declared is None:
                fail(
                    f"{language} client guide gives {name}() an Expected return "
                    f"that nvecdclient.h does not declare: {token}"
                )
            elif declared.group(1).split("::")[-1] != returns.split("::")[-1]:
                fail(
                    f"{language} client guide says {name}() returns "
                    f"'{returns}' but nvecdclient.h declares "
                    f"'{declared.group(1)}'"
                )

        for token in sorted({t for t in tokens if C_FUNCTION.match(t)}):
            name = token[:-2]
            if name.endswith("_"):
                continue
            if not re.search(rf"\b{re.escape(name)}\s*\(", c_header):
                fail(
                    f"{language} client guide documents a C function that "
                    f"nvecdclient_c.h does not declare: {token}"
                )


def heading_slugs(text: str) -> set[str]:
    """The fragment ids a page offers: its heading slugs as the renderer derives them, and `<a id>` targets."""
    slugs: set[str] = set()
    seen: dict[str, int] = {}
    fence = False
    for line in text.split("\n"):
        if line.startswith("```"):
            fence = not fence
            continue
        if fence or not line.startswith("#"):
            continue
        slug = re.sub(r"[^\w\- ]", "", line.lstrip("#").strip().replace("`", "").lower()).replace(" ", "-")
        count = seen.get(slug, 0)
        seen[slug] = count + 1
        slugs.add(slug if count == 0 else f"{slug}-{count}")
    return slugs | set(re.findall(r'<a id="([^"]+)"', text))


def check_link_fragments(source_root: Path, docs: list[Path]) -> None:
    """Every `#fragment` in a relative link names a heading or anchor on the page it points to."""
    for page in docs:
        name = page.relative_to(source_root).as_posix()
        text = page.read_text(encoding="utf-8")
        for match in re.finditer(r"\]\((\./[^)#]*)?#([^)]+)\)", text):
            target = (page.parent / match.group(1)).resolve() if match.group(1) else page
            line = text.count("\n", 0, match.start()) + 1
            if not target.exists():
                fail(f"{name}:{line}: link to missing page {match.group(1)}")
            elif match.group(2) not in heading_slugs(target.read_text(encoding="utf-8")):
                fail(f"{name}:{line}: #{match.group(2)} names no heading in {target.name}")


def check_inline_code_pairing(docs: list[Path]) -> None:
    """No line outside a fenced block has an odd backtick count, the one state in which backticked() mis-pairs."""
    for path in docs:
        for line in strip_code(path.read_text(encoding="utf-8")).split("\n"):
            if line.count("`") % 2:
                fail(f"{path.parent.name}/{path.name}: inline code is not closed on its line: {line[:70]}")


def event_and_type_words(source_root: Path) -> tuple[set[str], set[str]]:
    """The event words and the type words of log_words.h, selected by their declared type."""
    words: dict[str, set[str]] = {"LogEvent": set(), "LogType": set()}
    for type_name, word in LOG_WORD_DECLARATION.findall((source_root / LOG_WORDS).read_text(encoding="utf-8")):
        words[type_name].add(word)
    for type_name, found in words.items():
        if not found:
            fail(f"{LOG_WORDS} declares no {type_name}")
    return words["LogEvent"], words["LogType"]


def read_log_events_table(source_root: Path, language: str) -> list[tuple[str, str, str]] | None:
    """The (word, level, umbrella) rows of one language's log events table; None when the table is malformed."""
    page = f"{language}/{LOG_EVENTS_PAGE}"
    lines = strip_code((source_root / "docs" / language / LOG_EVENTS_PAGE).read_text(encoding="utf-8")).split("\n")
    if lines.count(LOG_EVENTS_TABLE_HEADER) != 1:
        fail(f"{page} needs exactly one log events table headed '{LOG_EVENTS_TABLE_HEADER}'")
        return None
    header = lines.index(LOG_EVENTS_TABLE_HEADER)
    heading = next((line for line in reversed(lines[:header]) if line.startswith("#")), None)
    if heading != LOG_EVENTS_HEADING:
        fail(f"{page} log events table sits under {heading!r}, not under '{LOG_EVENTS_HEADING}'")
    if header + 1 >= len(lines) or lines[header + 1] != LOG_EVENTS_TABLE_SEPARATOR:
        fail(f"{page} log events table header is not followed by '{LOG_EVENTS_TABLE_SEPARATOR}'")
        return None
    rows: list[tuple[str, str, str]] = []
    for line in lines[header + 2 :]:
        if not line.startswith("|"):
            break
        match = LOG_EVENTS_TABLE_ROW.match(line)
        if match is None:
            fail(f"{page} log events table row does not parse: {line[:70]}")
            continue
        word, level, umbrella, dash = match.groups()
        rows.append((word, level, umbrella or dash))
    if not rows:
        fail(f"{page} log events table has no rows")
        return None
    return rows


def check_log_events(source_root: Path) -> None:
    """The log events table lists every documented log word with a real level and umbrella, the same in en and ja."""
    events, types = event_and_type_words(source_root)
    if not events or not types:
        return
    schema = json.loads((source_root / "src" / "config" / "config-schema.json").read_text(encoding="utf-8"))
    levels = set(schema["properties"]["logging"]["properties"]["level"]["enum"])

    page = f"en/{LOG_EVENTS_PAGE}"
    rows = read_log_events_table(source_root, "en")
    if rows is None:
        return
    table: set[str] = set()
    for word, level, umbrella in rows:
        if word in table:
            fail(f"{page} log events table lists {word} twice")
        table.add(word)
        # (1) A row names an event word or a type word.
        if word not in events and word not in types:
            fail(f"{page} log events table lists {word}, which is not an event or type word of {LOG_WORDS}")
        # (2) Level is a value of logging.level.
        if level not in levels:
            fail(f"{page} gives {word} the level {level}; logging.level takes {sorted(levels)}")
        # (4) A type word sits under an umbrella event; an event word under none.
        if word in types and umbrella not in LOG_UMBRELLA_EVENTS:
            fail(f"{page} puts the type word {word} under {umbrella}, not under {LOG_UMBRELLA_EVENTS}")
        if word in events and umbrella != LOG_NO_UMBRELLA:
            fail(f"{page} puts the event word {word} under {umbrella}; an event word's Event is {LOG_NO_UMBRELLA}")

    # (5) The ja table carries the same rows, in the same order.
    japanese = read_log_events_table(source_root, "ja")
    if japanese is not None and japanese != rows:
        differing = [f"{en} vs {ja}" for en, ja in zip(rows, japanese) if en != ja]
        if len(japanese) != len(rows):
            differing.append(f"{len(rows)} rows vs {len(japanese)}")
        fail(f"ja/{LOG_EVENTS_PAGE} log events table differs from en: {'; '.join(differing)[:200]}")

    # (3) Every event or type word in inline code anywhere in docs/en has a row.
    english = source_root / "docs" / "en"
    for path in sorted(english.rglob("*.md")):
        for word in sorted((backticked(path.read_text(encoding="utf-8")) & (events | types)) - table):
            fail(f"en/{path.relative_to(english)} names the log word {word}, which the table in {page} does not list")



LOG_REASONS_HEADING = "### Log reasons"
LOG_REASONS_TABLE_HEADER = "| Word | Event | Meaning |"
LOG_REASONS_TABLE_SEPARATOR = "|---|---|---|"
LOG_REASONS_TABLE_ROW = re.compile(r"^\| `([a-z0-9_]+)` \| ((?:`[a-z0-9_]+`(?:, )?)+) \|")
LOG_REASON_DECLARATION = re.compile(r'\binline constexpr LogReason \w+\{"([a-z0-9_]+)"\};')


def read_log_reasons_table(source_root: Path, language: str) -> list[tuple[str, tuple[str, ...]]] | None:
    """The (word, events) rows of one language's log reasons table; None when malformed."""
    page = f"{language}/{LOG_EVENTS_PAGE}"
    lines = strip_code((source_root / "docs" / language / LOG_EVENTS_PAGE).read_text(encoding="utf-8")).split("\n")
    if lines.count(LOG_REASONS_TABLE_HEADER) != 1:
        fail(f"{page} needs exactly one log reasons table headed '{LOG_REASONS_TABLE_HEADER}'")
        return None
    header = lines.index(LOG_REASONS_TABLE_HEADER)
    heading = next((line for line in reversed(lines[:header]) if line.startswith("#")), None)
    if heading != LOG_REASONS_HEADING:
        fail(f"{page} log reasons table sits under {heading!r}, not under '{LOG_REASONS_HEADING}'")
    if header + 1 >= len(lines) or lines[header + 1] != LOG_REASONS_TABLE_SEPARATOR:
        fail(f"{page} log reasons table header is not followed by '{LOG_REASONS_TABLE_SEPARATOR}'")
        return None
    rows = []
    for line in lines[header + 2 :]:
        if not line.startswith("|"):
            break
        match = LOG_REASONS_TABLE_ROW.match(line)
        if match is None:
            fail(f"{page} log reasons table row does not parse: {line[:70]}")
            continue
        rows.append((match.group(1), tuple(re.findall(r"`([a-z0-9_]+)`", match.group(2)))))
    return rows


def closing_index(code: str, start: int, open_char: str, close_char: str) -> int:
    """Index of the bracket closing the one at @p start, or len(code) when unbalanced."""
    depth = 0
    for index in range(start, len(code)):
        if code[index] == open_char:
            depth += 1
        elif code[index] == close_char:
            depth -= 1
            if depth == 0:
                return index
    return len(code)


def chain_level(code: str, position: int) -> str | None:
    """The level ending the log statement around @p position, following a named StructuredLog to its level call."""
    start = max(code.rfind(";", 0, position), code.rfind("{", 0, position), code.rfind("}", 0, position)) + 1
    end = code.find(";", position)
    if end < 0:
        return None
    level = LOG_LEVEL_CALL.search(code[start : end + 1])
    if level is not None:
        return level.group(1).lower()
    receiver = re.match(r"\s*(\w+)\s*\.", code[start:end])
    if receiver is None:
        return None
    later = re.search(rf"\b{receiver.group(1)}\b[^;{{}}]*\.(Info|Warn|Error|Debug)\(\)\s*;", code[end:])
    return later.group(1).lower() if later is not None else None


def log_word_levels(source_root: Path) -> dict[str, list[tuple[str | None, str]]]:
    """Every (level, file:line) at which src writes each event and type word; level None where unresolved."""
    constants = dict(LOG_CONSTANT_DECLARATION.findall((source_root / LOG_WORDS).read_text(encoding="utf-8")))
    direct = re.compile(LOG_WORD_USE.format(names="|".join(sorted(constants))))
    codes = {}
    for path in sorted((source_root / "src").rglob("*")):
        if path.suffix in (".h", ".cpp"):
            relative = str(path.relative_to(source_root))
            codes[relative] = re.sub(STRING_LITERAL, '""', source_code(source_root, relative))
    found: dict[str, list[tuple[str | None, str]]] = defaultdict(list)
    helpers: dict[str, set[str | None]] = defaultdict(set)
    for relative, code in codes.items():
        for match in direct.finditer(code):
            line = code.count("\n", 0, match.start()) + 1
            found[constants[match.group(1)]].append((chain_level(code, match.start()), f"{relative}:{line}"))
        for helper in LOG_WORD_HELPER.finditer(code):
            body_end = closing_index(code, helper.end() - 1, "{", "}")
            body = code[helper.end() - 1 : body_end + 1]
            for use in re.finditer(LOG_WORD_USE.format(names=re.escape(helper.group(3))), body):
                helpers[helper.group(1)].add(chain_level(body, use.start()))
    for relative, code in codes.items():
        for name, levels in helpers.items():
            for call in re.finditer(rf"\b{name}\(", code):
                arguments = code[call.end() : closing_index(code, call.end() - 1, "(", ")")]
                level = next(iter(levels)) if len(levels) == 1 else None
                line = code.count("\n", 0, call.start()) + 1
                for constant in re.findall(r"\b(k\w+)\b", arguments):
                    if constant in constants:
                        found[constants[constant]].append((level, f"{relative}:{line} via {name}"))
    return found


def check_log_event_levels(source_root: Path) -> None:
    """Each documented row's Level is the level of every src chain writing its word, directly or through a helper."""
    rows = read_log_events_table(source_root, "en")
    if rows is None:
        return
    written = log_word_levels(source_root)
    page = f"en/{LOG_EVENTS_PAGE}"
    for word, level, _ in rows:
        uses = written.get(word, [])
        if not uses:
            fail(f"{page} lists {word}, which no src log chain writes through its constant")
        for used_level, where in uses:
            if used_level is None:
                fail(f"{where}: the level writing {word} cannot be read from its chain")
            elif used_level != level:
                fail(f"{where}: writes {word} at {used_level}; {page} gives it {level}")


def check_log_reasons(source_root: Path) -> None:
    """The log reasons table has one row per reason word, under real events, the same in en and ja."""
    declared = LOG_REASON_DECLARATION.findall((source_root / LOG_WORDS).read_text(encoding="utf-8"))
    if not declared:
        fail(f"{LOG_WORDS} declares no LogReason")
        return
    events, types = event_and_type_words(source_root)
    page = f"en/{LOG_EVENTS_PAGE}"
    rows = read_log_reasons_table(source_root, "en")
    if rows is None:
        return
    listed: set[str] = set()
    for word, row_events in rows:
        if word in listed:
            fail(f"{page} log reasons table lists {word} twice")
        listed.add(word)
        if word not in declared:
            fail(f"{page} log reasons table lists {word}, which is not a reason word of {LOG_WORDS}")
        for event in row_events:
            if event not in events and event not in types:
                fail(f"{page} says {word} is written by {event}, which is not an event or type word")
    for word in sorted(set(declared) - listed):
        fail(f"{page} log reasons table does not list the reason word {word}")
    in_table = [word for word, _ in rows if word in declared]
    in_owner = [word for word in declared if word in listed]
    if in_table != in_owner:
        fail(f"{page} log reasons table rows are not in {LOG_WORDS} order")
    japanese = read_log_reasons_table(source_root, "ja")
    if japanese is not None and japanese != rows:
        fail(f"ja/{LOG_EVENTS_PAGE} log reasons table differs from en")


def parsed_or_text(body: str):
    """A json block's value, or its stripped text when it does not parse (a sample abridged with ...)."""
    try:
        return json.loads(body)
    except ValueError:
        return body.strip()


def check_language_parity(source_root: Path) -> None:
    """The English and Japanese guides state the same set of facts."""
    english_dir = source_root / "docs" / "en"
    for path in sorted(english_dir.rglob("*.md")):
        relative = path.relative_to(english_dir)
        counterpart = source_root / "docs" / "ja" / relative
        if not counterpart.exists():
            fail(f"docs/ja is missing a counterpart for {relative}")
            continue
        english = path.read_text(encoding="utf-8")
        japanese = counterpart.read_text(encoding="utf-8")

        if headings(english) != headings(japanese):
            fail(
                f"{relative}: heading structure differs between en and ja "
                f"({len(headings(english))} vs {len(headings(japanese))} headings)"
            )

        # Samples are not translated: each ```json block equals the ja block at its position.
        english_samples = [(line, body) for line, _, body, _ in json_samples(english)]
        japanese_samples = [(line, body) for line, _, body, _ in json_samples(japanese)]
        if len(english_samples) != len(japanese_samples):
            fail(f"{relative}: {len(english_samples)} json blocks in en, {len(japanese_samples)} in ja")
        for (en_line, en_body), (ja_line, ja_body) in zip(english_samples, japanese_samples):
            if parsed_or_text(en_body) != parsed_or_text(ja_body):
                fail(f"{relative}: json block at en:{en_line} differs from the one at ja:{ja_line}")
                # With a block missing on one side every later pair differs; the first is the one to fix.
                if len(english_samples) != len(japanese_samples):
                    break

        english_tokens = {t for t in backticked(english) if IDENTIFIER.match(t)}
        japanese_tokens = {t for t in backticked(japanese) if IDENTIFIER.match(t)}
        for token in sorted(english_tokens - japanese_tokens):
            fail(f"{relative}: documented in en but not in ja: {token}")
        for token in sorted(japanese_tokens - english_tokens):
            fail(f"{relative}: documented in ja but not in en: {token}")


def make_error_arguments(sources: str) -> list[str]:
    """Argument text of every MakeError call, with nested parentheses balanced.

    The code is not always the first token: a call site may select between two
    of them with a conditional operator. Reading only the first argument would
    report a code that is constructed as unreachable, so the whole argument
    list is returned and searched.
    """
    arguments = []
    for call in re.finditer(r"\bMakeError\(", sources):
        depth = 1
        index = call.end()
        while index < len(sources) and depth > 0:
            if sources[index] == "(":
                depth += 1
            elif sources[index] == ")":
                depth -= 1
            index += 1
        arguments.append(sources[call.end() : index - 1])
    return arguments


def check_error_code_reachability(source_root: Path) -> None:
    """Every error code is constructed by at least one MakeError call site."""
    header = (source_root / "src" / "utils" / "error.h").read_text(encoding="utf-8")
    block = re.search(
        r"enum class ErrorCode : std::uint16_t \{(.*?)\n\};", header, re.DOTALL
    )
    if block is None:
        fail("cannot locate the ErrorCode enumeration in src/utils/error.h")
        return
    enumerators = [
        m.group(1)
        for m in re.finditer(r"^\s*(k\w+)\s*=", block.group(1), re.M)
        if m.group(1) != "kSuccess"
    ]

    listed = re.search(
        r"std::array<ErrorCode, (\d+)> kAllErrorCodes = \{(.*?)\};", header, re.DOTALL
    )
    if listed is None:
        fail("cannot locate kAllErrorCodes in src/utils/error.h")
    else:
        declared = re.findall(r"^\s*(k\w+)\s*=", block.group(1), re.M)
        entries = re.findall(r"ErrorCode::(k\w+)", listed.group(2))
        if int(listed.group(1)) != len(declared) or entries != declared:
            fail("kAllErrorCodes does not list every ErrorCode enumerator once, in declaration order")

    sources = "\n".join(
        path.read_text(encoding="utf-8", errors="ignore")
        for path in sorted((source_root / "src").rglob("*"))
        if path.is_file() and path.suffix in (".cpp", ".h", ".c") and path.name != "error.h"
    )
    constructed = {
        name
        for arguments in make_error_arguments(sources)
        for name in re.findall(r"ErrorCode::(k\w+)", arguments)
    }

    recorded = set(ERROR_CODES_WITHOUT_CONSTRUCTOR)
    for name in sorted(set(enumerators) - constructed - recorded):
        fail(f"error code has no MakeError call site: {name}")
    for name in sorted(recorded - set(enumerators)):
        fail(f"ERROR_CODES_WITHOUT_CONSTRUCTOR names a code that no longer exists: {name}")
    # The tuple only shrinks, so an entry that has since been wired up has to
    # leave it. Without this the tuple silently accumulates codes that are in
    # fact reachable, and each one is a hole: should the code later lose its
    # last call site, nothing here would say so.
    for name in sorted(recorded & constructed):
        fail(f"ERROR_CODES_WITHOUT_CONSTRUCTOR names a code that is constructed: {name}")


def check_stale_text(all_docs: str) -> None:
    """Text describing an interface the project no longer ships."""
    for stale in (
        "libnvecdclient.a",
        "--log-level",
        "nvecd-test",
        "result->ids",
        "result->scores",
        "err->message",
        "VECSET item1 3 0.1 0.5 0.8",
        "--target uninstall",
        # The dispatcher formats every failure as "ERROR <message>"; the
        # Redis-style spelling was never on the wire. "(error) " is checked
        # separately, because nvecd-cli really does render a failure that way.
        "-ERR ",
        # The client headers state that a handle is shareable across threads
        # and serializes commands internally. Telling readers otherwise pushes
        # them into a connection-per-thread workaround they do not need.
        "not thread-safe",
        "one client instance per thread",
        "スレッドセーフではありません",
        # Closed reply values are lower snake_case; these are the spellings they replaced.
        "in-progress",
        "not-primary",
        "unknown-history",
        "not-following",
        "position-mismatch",
        "durability-failed",
        "window-exceeded",
        "failed:durability",
        "failed:snapshot",
    ):
        if stale in all_docs:
            fail(f"stale text remains: {stale}")
    # "follow refused: <code>" is still a reply; the old link state had no space after the colon.
    if re.search(r"refused:[a-z<]", all_docs):
        fail("stale text remains: refused:<code> link state")
    # The C enumerator NVECDCLIENT_MEMORY_HEALTHY keeps its name; the memory_health value is healthy.
    if re.search(r"(?<![A-Z_])HEALTHY", all_docs):
        fail("stale text remains: HEALTHY memory_health value")
    # A JSON log line is one object led by time and level; no prefix sits before it.
    if re.search(r'\] \{"event"', all_docs):
        fail('stale text remains: a JSON log line quoted after a "[time] [level]" prefix')
    if "[warning]" in all_docs:
        fail("stale text remains: [warning] level word in a text log line")

    for pattern, description in (
        (r"DUMP\s+(?:SAVE|LOAD)\s+/backup(?:\s|$)", "snapshot directory used as a file"),
        (
            r'nvecdclient_event\(\s*client,\s*"[^"]+",\s*"[^"]+",\s*\d+\s*\)',
            "four-argument C EVENT call",
        ),
        (
            r'client\.Event\(\s*"[^"]+",\s*"[^"]+",\s*\d+\s*\)',
            "three-argument C++ EVENT call",
        ),
        (r"if\s*\(\s*auto\s+err\s*=\s*client\.", "inverted Expected example"),
    ):
        if re.search(pattern, all_docs):
            fail(description)


def check_error_spelling(source_root: Path, docs: list[Path]) -> None:
    """"(error) " belongs to nvecd-cli output, never to a wire transcript.

    The CLI prints a failed command as "(error) <message>" (src/cli), so a
    transcript of it legitimately carries that spelling. The server itself only
    ever writes "ERROR <message>", so the same text under a raw socket or an
    HTTP example is a promise it cannot keep. A doc alternates command blocks
    and output blocks, so the transport is whatever the nearest preceding
    command block used.
    """
    for path in docs:
        transport_is_cli = False
        for _language, block in FENCED_BLOCK.findall(path.read_text(encoding="utf-8")):
            if "nvecd-cli" in block or "nvecd>" in block:
                transport_is_cli = True
            elif re.search(r"\b(?:nc|telnet|curl|socat)\b", block):
                transport_is_cli = False
            if "(error) " in block and not transport_is_cli:
                fail(
                    f"{path.relative_to(source_root)} spells a failure "
                    '"(error) " outside nvecd-cli output; the wire sends '
                    '"ERROR <message>"'
                )


def check_required_text(source_root: Path) -> None:
    """Interfaces each guide must document because operators depend on them."""
    for language in ("en", "ja"):
        client_doc = (
            source_root / "docs" / language / "client-library.md"
        ).read_text(encoding="utf-8")
        for required in (
            "nvecd::client",
            "result.error().message()",
            "total_commands_processed",
            "ctypes.c_uint16",
            "ctypes.c_size_t",
            # Indexing into the C response array and reading an item, whatever
            # the example names the handle. The contract is the access pattern,
            # not the local variable.
            "results[i].id",
        ):
            if required not in client_doc:
                fail(f"{language} client guide is missing: {required}")

        installation_doc = (
            source_root / "docs" / language / "installation.md"
        ).read_text(encoding="utf-8")
        for required in ("--password-file", "--password-env"):
            if required not in installation_doc:
                fail(f"{language} installation guide is missing: {required}")

        # The ranking options: the formula behind each one, the cache key
        # field that keeps normalized results fresh, and the wire block.
        impression_caveat = {
            "en": "not an impression count",
            "ja": "表示回数ではない",
        }
        ranking_text = {
            "events-and-co-occurrence.md": ("events_norm=popularity", "max(P, 1)"),
            "fusion.md": ("fusion_method=rrf", "61 / (60 +"),
            "use-cases/real-time-feed.md": (
                "explore=",
                "max_popularity",
                impression_caveat[language],
            ),
            "caching.md": (":p<",),
            "protocol.md": ("# EXPLORE",),
            "http-api.md": ('"explored"',),
        }
        for page, phrases in ranking_text.items():
            text = (source_root / "docs" / language / page).read_text(encoding="utf-8")
            for required in phrases:
                if required not in text:
                    fail(f"{language} {page} is missing: {required}")


def check_systemd_unit(source_root: Path) -> None:
    """Each installation guide shows the shipped service unit verbatim."""
    unit_path = source_root / "support" / "systemd" / "nvecd.service"
    if not unit_path.is_file():
        fail("support/systemd/nvecd.service is missing")
        return
    unit = unit_path.read_text(encoding="utf-8")
    for language in ("en", "ja"):
        guide = (source_root / "docs" / language / "installation.md").read_text(
            encoding="utf-8"
        )
        section = re.search(
            r"^## [^\n]*systemd[^\n]*\n(.*?)(?=^## |\Z)", guide, re.M | re.S
        )
        if section is None:
            fail(f"{language} installation guide has no systemd section")
            continue
        block = FENCED_BLOCK.search(section.group(1))
        if block is None or block.group(2) != unit:
            fail(
                f"{language} installation guide's systemd unit differs from "
                "support/systemd/nvecd.service"
            )


def release_asset_names(source_root: Path, version: str) -> set[str] | None:
    """The package names release.yml publishes for @p version, from its build matrices."""
    workflow = (source_root / ".github" / "workflows" / "release.yml").read_text(
        encoding="utf-8"
    )
    matrices = {}
    for job in ("build-rpm", "build-deb"):
        body = re.search(rf"^  {job}:\n(.*?)(?=^  \S|\Z)", workflow, re.M | re.S)
        if body is None:
            return None
        matrices[job] = {
            key: re.findall(r"[\w.]+", values.replace("'", ""))
            for key, values in re.findall(
                r"^        (\w+): \[([^\]]*)\]", body.group(1), re.M
            )
        }
    rpm, deb = matrices["build-rpm"], matrices["build-deb"]
    if not all(rpm.get(k) for k in ("el", "arch")) or not all(
        deb.get(k) for k in ("codename", "arch")
    ):
        return None
    # The publish step renames the DEB's '~' to '.', as a release asset name cannot hold '~'.
    return {
        f"nvecd-{version}-1.el{el}.{arch}.rpm" for el in rpm["el"] for arch in rpm["arch"]
    } | {
        f"nvecd_{version}-1.{codename}_{arch}.deb"
        for codename in deb["codename"]
        for arch in deb["arch"]
    }


def check_install_sample_version(source_root: Path) -> None:
    """Install samples name the tree's version and only assets the release workflow publishes."""
    export = (source_root / "src" / "client" / "export.h").read_text(encoding="utf-8")
    declared = re.search(r'#define NVECDCLIENT_VERSION_STRING "([^"]+)"', export)
    if declared is None:
        fail("src/client/export.h declares no NVECDCLIENT_VERSION_STRING")
        return
    version = declared.group(1)
    assets = release_asset_names(source_root, version)
    if assets is None:
        fail(".github/workflows/release.yml: build-rpm/build-deb matrices not found")
        return
    url = re.compile(
        r"https://github\.com/libraz/nvecd/releases/download/([^/\s`)]+)/([^\s`)]+)"
    )
    package = re.compile(r"nvecd[-_]\d[^\s/`)<>]*\.(?:rpm|deb)\b")
    for name in ("README.md", "README_ja.md", "docs/en/installation.md", "docs/ja/installation.md"):
        text = (source_root / name).read_text(encoding="utf-8")
        for tag, asset in url.findall(text):
            if "<" in tag:
                continue
            if tag != f"v{version}":
                fail(f"{name}: release URL names {tag}, the tree declares v{version}")
            if "<" not in asset and asset not in assets | {"SHA256SUMS"}:
                fail(f"{name}: release URL names {asset}, which release.yml does not publish")
        for found in sorted(set(package.findall(text))):
            if found not in assets:
                fail(
                    f"{name}: package name {found} is not one release.yml publishes for {version}"
                )


def check_cli_help(cli_path: Path) -> None:
    """The CLI advertises the options the installation guide tells people to use."""
    result = subprocess.run(
        [str(cli_path), "--help"],
        check=False,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
    )
    if result.returncode != 0:
        fail(f"nvecd-cli --help returned {result.returncode}")
        return
    for required in ("--password-file FILE", "--password-env NAME", "--wait-ready"):
        if required not in result.stdout:
            fail(f"CLI help is missing: {required}")


def main() -> int:
    if len(sys.argv) != 3:
        print(
            "documentation contract failure: expected <source-root> <nvecd-cli>",
            file=sys.stderr,
        )
        return 1

    source_root = Path(sys.argv[1])
    cli_path = Path(sys.argv[2])
    docs = sorted((source_root / "docs").glob("**/*.md"))
    all_docs = "\n".join(path.read_text(encoding="utf-8") for path in docs)

    check_inline_code_pairing(docs)
    check_link_fragments(source_root, docs)
    check_stale_text(all_docs)
    check_error_spelling(source_root, docs)
    check_required_text(source_root)
    check_generated_docs(source_root)
    check_schema_wiring(source_root)
    check_schema_key_naming(source_root)
    check_schema_enum_owners(source_root)
    check_source_scanner()
    check_wire_vocabulary(source_root)
    check_reply_words(source_root)
    check_protocol_error_table(source_root)
    check_info_field_parser()
    check_metrics_exposition(source_root)
    check_log_events(source_root)
    check_log_reasons(source_root)
    check_log_event_levels(source_root)
    check_metric_naming(source_root)
    check_cache_stats_fields(source_root)
    check_cache_stats_settings(source_root)
    check_info_samples(source_root)
    check_ivf_numbers(source_root)
    check_documented_limits(source_root)
    check_json_sample_order(source_root)
    check_client_api_signatures(source_root)
    check_language_parity(source_root)
    check_error_code_reachability(source_root)
    check_systemd_unit(source_root)
    check_install_sample_version(source_root)
    check_cli_help(cli_path)

    if failures:
        print(
            f"documentation contract failures ({len(failures)}):", file=sys.stderr
        )
        for message in failures:
            print(f"  {message}", file=sys.stderr)
        return 1

    print(f"documentation contracts verified across {len(docs)} files")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
