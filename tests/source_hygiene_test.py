#!/usr/bin/env python3
"""Reject repetition that has been removed from the tree once and must not return.

* No porting-provenance notes: a line naming how much of a file is reusable or
  which sibling-repository path it was copied from describes history, not code.
* HTTP status constants have one owner, src/server/http_status.h.
* Bytes-per-megabyte has one owner, src/config/config.h.
* No free function is defined twice, with the same name and parameter types,
  in anonymous namespaces of two src/server translation units; a helper needed
  by both belongs in a shared header.
* A TCP error line is spelled in one place, src/server/error_reply.h: no other
  string literal in src/ starts with "ERROR ", except the client transport's
  parser of that prefix.
* Client response framing never reads a search option: no string literal in
  src/client/protocol_transport.h is a search option name from the command
  table's option list, alone or followed by "=".
* A reply word is spelled in one place, src/utils/response_words.h: no other
  string literal in src/ is the "OK " prefix or starts with it and an
  upper-case word, and OkLine() is never handed a literal word.
* A log line is written through StructuredLog: no spdlog::<level>( or
  spdlog::log( call, SPDLOG_<LEVEL> macro or logger-><level>( call outside
  src/utils/structured_log.h, and no Field("operation"), "component"
  or "listener" outside it. LogEvent, LogType, LogOperation, LogComponent
  and LogListener are constructed only in src/utils/log_words.h; each writer
  takes its own type, so the compiler keeps a word in its block.
* The peer-address placeholders "<unknown>" and "unix" are spelled only at
  their constants, in src/utils/network_utils.h and src/server/server_types.h.
* An HTTP command route is named after its command: "/" plus the command type
  in lower case, one path segment per word; reads are GET, the rest POST.
* A word of a closed reply set has one owner: every word read from an owner's
  array (role, handover state, memory health, snapshot status) is spelled as
  a literal only in that owner, in the client's parsing table, and in the
  files listed for that word with their other use. A listed file that no
  longer spells the word fails, so the list stays exact.
* Every closed reply value is lower snake_case: the words of those arrays,
  every link state constant, and every refuse and reject code name.
* A refusal type word is logged only through src/server/refusal_log.h: a
  LogType constant that file uses is named in no other src/ file but its
  declaration in src/utils/log_words.h.
* The C client header keeps one shape: every struct is tagged, every options
  or config struct begins with struct_size and has an _init function, every
  function is exported with NVECDCLIENT_API, and none is an _ex variant.
"""

from collections import defaultdict
from pathlib import Path
import json
import re
import sys

failures: list[str] = []

# Directories that hold no hand-written project source.
SKIPPED_DIRS = {".git", "third_party", "node_modules", "backup", ".cache"}

# Text files rule 1 reads under tests/ and examples/; fixtures in other formats are data.
TEXT_SUFFIXES = {".h", ".hpp", ".cpp", ".cc", ".py", ".cmake", ".in", ".txt", ".yaml", ".yml", ".sh", ".md"}

# Built by concatenation so this file does not match its own patterns.
PROVENANCE = re.compile("Reusability" + ":" + "|" + "Reference" + r": *\.\./")
HTTP_STATUS = re.compile(r"\bconstexpr\s+int\s+kHttp[A-Z]\w*\s*=\s*\d{3}\s*;")
MEGABYTE_NAME = re.compile(r"\bkBytesPerMegabyte\b\s*=")
MEGABYTE_LITERAL = re.compile(r"1024\.0\s*\*\s*1024\.0")

HTTP_STATUS_OWNER = Path("src/server/http_status.h")
MEGABYTE_OWNER = Path("src/config/config.h")
# Built by concatenation so this file does not match its own pattern.
ERROR_LINE_LITERAL = re.compile(r'(?<![\\\w])"' + "ERROR" + " ")
ERROR_LINE_OWNERS = {Path("src/server/error_reply.h"), Path("src/client/protocol_transport.h")}

COMMAND_TABLE = Path("src/server/command_table.h")
CLIENT_TRANSPORT = Path("src/client/protocol_transport.h")
# One {"<name>", kOpt..., ...} row of the search option table.
OPTION_ROW = re.compile(r'\{"(\w+)",\s*kOpt\w+\b')
STRING_LITERAL = re.compile(r'"((?:\\.|[^"\\\n])*)"')

REPLY_WORD_OWNER = Path("src/utils/response_words.h")
# Built by concatenation so this file does not match its own patterns.
REPLY_WORD_LITERAL = re.compile(r'(?<![\\\w])"' + "OK" + r' (?:[A-Z]|")')
OK_LINE_LITERAL = re.compile(r"\bOk" + r'Line\(\s*"')

LOG_WORD_OWNER = Path("src/utils/log_words.h")
LOG_FIELD_OWNER = Path("src/utils/structured_log.h")
# The eight log word types are built only in their owner; no writer takes a literal or braced word.
LOG_WORD_TYPE = r"\bLog(?:Event|Type|Operation|Component|Listener|Field|Reason|Status)"
LOG_WORD_OUTSIDE_OWNER = [
    re.compile(LOG_WORD_TYPE + r"\s*[{(]"),
    re.compile(LOG_WORD_TYPE + r"\s+\w+\s*[={;]"),
    re.compile(r'\.(?:Event|Type|Operation|Component|Listener|Reason|Status)\(\s*[{"]'),
    # The peer address keys are spelled only as their LogField constants.
    re.compile(r'"client_ip"'),
    re.compile(r'"remote_addr"'),
]
# Every field key is a LogField constant; the keys that have their own writer are written only through it.
LOG_FIELD_OUTSIDE_OWNER = [
    re.compile(r'\bField\(\s*"'),
    re.compile(
        r"\bField\(\s*(?:utils::)?kLogField"
        r"(?:Type|ClientIp|Operation|Component|Listener|Reason|Status|Time|Level|Event|Message)\b"
    ),
    # A literal value is free text; a closed value is a word from its owner.
    re.compile(r'\bField\(\s*(?:utils::)?kLogField(?!(?:Option|Hint|Action|Error)\b)\w+\s*,\s*"'),
]
# Field keys follow the reply naming rules: plural counts with no _count, sequence and context spelled out.
LOG_FIELD_KEY_SPELLING = re.compile(r'\bLogField\s+\w+\{"(?:\w*_count|\w*_seq|(?:\w+_)?ctx(?:_\w+)?|co_\w*)"')
# A count is a plural noun, not a _size; the _size keys left are configuration or INFO keys.
LOG_FIELD_SIZE_KEYS = {"context_buffer_size", "queue_size", "thread_pool_size"}
LOG_FIELD_SIZE_KEY = re.compile(r'\bLogField\s+\w+\{"(\w*_size)"')
# Every replication_last_handover_result value leads with a word from replication/control.h.
HANDOVER_RECORDER = Path("src/server/replication/manager.cpp")
HANDOVER_RECORD = re.compile(r"\brecord\(\s*(?!(?:std::string\()?kHandover(?:Result\w+|Unresolved)\b)")
# A peer address is logged only as client_ip; a bound or local address is not one.
PEER_ADDRESS_KEY = re.compile(
    r'\bLogField\s+\w+\{"(?!client_ip")(?!bind_|listen_|local_)(?:\w+_)?(?:ip|addr|address|peer|remote)(?:_\w+)?"'
)
# The `status` of an HTTP body is read from http_status.h or, on /health, from http_surface.h.
HTTP_STATUS_WORD_OWNERS = {Path("src/server/http_status.h"), Path("src/server/http_surface.h")}
HTTP_STATUS_LITERAL = re.compile(r'\["status"\]\s*=\s*"|\{\s*"status"\s*,\s*"')
# A line is written only through StructuredLog, whose emitters are the one plain call site. A logger
# object counts when it is named as one, so Expected's ->error() is not a log call.
LOG_LEVELS = "trace|debug|info|warn|error|critical"
PLAIN_LOG_CALL = re.compile(
    rf"\bspdlog::(?:log|{LOG_LEVELS})\s*\("
    rf"|\bSPDLOG_(?:{LOG_LEVELS.upper()})\b"
    rf"|(?:\b\w*logger\w*|\bspdlog::default_logger(?:_raw)?\(\)|\bspdlog::get\([^)]*\))\s*->\s*(?:{LOG_LEVELS})\s*\("
)
# Peer-address placeholders are spelled once, at their constants.
PEER_PLACEHOLDER_OWNERS = {
    '"<unknown>"': Path("src/utils/network_utils.h"),
    '"unix"': Path("src/server/server_types.h"),
}

# Closed reply sets: owner file and the array of its words. An element is a literal or a constant of the owner.
CLOSED_SET_ARRAYS = [
    (Path("src/server/replication/control.h"), "kRoleWords"),
    (Path("src/server/replication/control.h"), "kHandoverWords"),
    (Path("src/utils/memory_utils.h"), "kMemoryHealthWords"),
    (Path("src/storage/snapshot_fork.h"), "kSnapshotStatusWords"),
    (Path("src/server/http_surface.h"), "kHealthWords"),
]
# Every /health word constant is an element of the /health closed set.
HEALTH_SURFACE = Path("src/server/http_surface.h")
HEALTH_WORD_CONSTANT = re.compile(r"\binline constexpr std::string_view (kHealth\w+)\s*=")
# The EVENT type words are spelled at events::kEventTypeWords; the other files that spell one, with the use.
EVENT_TYPE_OWNER = Path("src/events/event_store.h")
EVENT_TYPE_WORD = re.compile(r'"(ADD|SET|DEL)"')
EVENT_TYPE_LIST = re.compile(r'"[^"\n]*\bADD(?:\||, )SET\b[^"\n]*"')
EVENT_TYPE_SPELLERS = {
    Path("src/client/nvecdclient.cpp"): "the client's own EventType word table",
    # SET is also a command name.
    Path("src/server/command_types.h"): "SET command name",
    Path("src/server/command_table.h"): "SET command name",
    Path("src/server/command_parser.cpp"): "SET command name",
    Path("src/utils/response_words.h"): "SET command reply word",
}
EVENT_TYPE_LIST_SPELLERS = {
    Path("src/server/command_table.h"): "EVENT usage string",
    Path("src/client/nvecdclient_c.cpp"): "C client error for an EventType outside the enum",
}
# The client reads every closed set through one table of the same words.
CLOSED_SET_CLIENT_TABLE = Path("src/client/closed_set_words.h")
# The other files that spell a closed-set word, each with its use there; a word in two owner arrays needs no entry.
CLOSED_SET_SHARED_WORDS = {
    "none": {
        Path("src/cache/cache_key_generator.h"): "events_norm default of a cache key",
        Path("src/client/nvecdclient.cpp"): "events_norm word the client sends",
        Path("src/server/argument_validation.h"): "events normalization kEventsNormNone",
        Path("src/server/replication/replica_link.h"): "link state kLinkStateNone",
    },
    "loading": {
        Path("src/server/replication/protocol.cpp"): "refuse and reject code name",
        Path("src/server/http_server.cpp"): "/health/ready and /health/detail key loading",
    },
    "not_primary": {
        Path("src/server/replication/protocol.cpp"): "refuse and reject code name",
    },
    "durability_failed": {
        Path("src/server/replication/protocol.cpp"): "refuse and reject code name",
    },
    "unknown": {
        Path("src/server/replication/protocol.cpp"): "refuse and reject code name fallback",
    },
    "completed": {
        Path("src/server/http_admin_routes.cpp"): "/dump/status reply key",
    },
    "failed": {
        Path("src/server/http_admin_routes.cpp"): "commandstats reply key",
        Path("src/server/replication/control.h"): "replication_last_handover_result word kHandoverResultFailed",
    },
    "primary": {
        Path("src/config/config.h"): "replication.initial_role word, pinned by control.h",
    },
    "replica": {
        Path("src/config/config.h"): "replication.initial_role word, pinned by control.h",
        Path("src/server/handlers/replication_handler.h"): "replica row prefix kReplicaRowPrefix",
    },
    "server": {
        Path("src/server/http_admin_routes.cpp"): "/info section key",
    },
    "event_store": {
        Path("src/utils/log_words.h"): "log component kLogComponentEventStore",
    },
    "vector_store": {
        Path("src/utils/log_words.h"): "log component kLogComponentVectorStore",
    },
    "cooccurrence_index": {
        Path("src/utils/log_words.h"): "log component kLogComponentCooccurrenceIndex",
    },
    "metadata_store": {
        Path("src/utils/log_words.h"): "log component kLogComponentMetadataStore",
    },
}
# Closed reply values outside the arrays: link states and the names of refuse and reject codes.
REPLICA_LINK = Path("src/server/replication/replica_link.h")
LINK_STATE = re.compile(r'\bkLinkState\w+\s*=\s*"([^"]*)"')
REPLICATION_PROTOCOL = Path("src/server/replication/protocol.cpp")
CODE_NAME_FUNCTIONS = ("RefuseCodeName", "RejectCodeName")
CLOSED_VALUE = re.compile(r"[a-z][a-z0-9_]*")

REFUSAL_LOG = Path("src/server/refusal_log.h")
# A refusal type word says what was refused and why; any type named this way goes through RefusalLog.
REFUSAL_TYPE_WORD = re.compile(r"_rejected_|_refused$|_limit_reached$|_rate_limited$")
LOG_TYPE_WORD = re.compile(r'\bLogType\s+(kLog\w+)\s*\{"([a-z0-9_]+)"\}')
LOG_FIELD_WORD = re.compile(r'\bLogField\s+(kLogField\w+)\s*\{"([a-z0-9_]+)"\}')
LOG_WORD_NAME = re.compile(r"\binline constexpr Log\w+\s+(kLog\w+)\s*\{")
# A log field fed from a configured value takes the schema key; these members reach the log under the
# name the rulebook sets: a directory is `directory`, a listener's host holds `bind`, a byte count is in MB.
CONFIG_FIELD = re.compile(r"\.Field\(\s*(?:nvecd::)?(?:utils::)?(kLogField\w+)\s*,\s*([^;]*?)\)\s*(?=[.;\n])", re.S)
CONFIG_MEMBER = re.compile(r"\bconfig_?\w*(?:\.|->)(?:\w+\.)*(\w+)\b(?!\s*\()")
CONFIG_MEMBER_LOG_NAMES = {"dir": "directory", "host": "bind", "max_memory_bytes": "max_memory_mb"}

HTTP_SERVER = Path("src/server/http_server.cpp")
ROUTE = re.compile(r'Register(Batch)?Route\(\s*RouteMethod::k(\w+),\s*"([^"]+)",\s*CommandType::k(\w+)')
# CONFIG SHOW is the only form of CONFIG that HTTP carries, so it takes the bare name.
ROUTE_PATH_EXCEPTIONS = {"ConfigShow": "/config"}
# Commands that change nothing; a new GET route is added here deliberately.
READ_COMMANDS = {
    "Ctxget",
    "Info",
    "ConfigShow",
    "CacheStats",
    "DumpVerify",
    "DumpInfo",
    "DumpStatus",
    "ReplicationStatus",
}

C_CLIENT_HEADER = Path("src/client/nvecdclient_c.h")
C_STRUCT = re.compile(r"typedef\s+struct\s+(\w+)\s*\{(.*?)\}\s*(\w+)\s*;", re.S)
C_FUNCTION = re.compile(r"^([^\n#{}]*?)\b(nvecdclient_\w+)\s*\(", re.M)


def fail(message: str) -> None:
    failures.append(message)


def is_skipped(relative: Path) -> bool:
    return any(part in SKIPPED_DIRS or part.startswith("build") for part in relative.parts[:-1])


def source_files(root: Path) -> list[Path]:
    return sorted(p for p in (root / "src").rglob("*") if p.suffix in {".h", ".cpp"} and p.is_file())


def check_provenance_notes(root: Path) -> None:
    paths = set(source_files(root))
    for top in ("tests", "examples"):
        paths.update(p for p in (root / top).rglob("*") if p.suffix in TEXT_SUFFIXES and p.is_file())
    paths.update(p for p in root.rglob("CMakeLists.txt") if not is_skipped(p.relative_to(root)))
    for path in sorted(paths):
        relative = path.relative_to(root)
        if is_skipped(relative):
            continue
        for number, line in enumerate(path.read_text(encoding="utf-8", errors="replace").splitlines(), 1):
            if PROVENANCE.search(line):
                fail(f"{relative}:{number}: porting-provenance note: {line.strip()}")


def check_single_owners(root: Path) -> None:
    for path in source_files(root):
        relative = path.relative_to(root)
        for number, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
            if relative != HTTP_STATUS_OWNER and HTTP_STATUS.search(line):
                fail(f"{relative}:{number}: HTTP status constant outside {HTTP_STATUS_OWNER}: {line.strip()}")
            if MEGABYTE_NAME.search(line):
                fail(f"{relative}:{number}: kBytesPerMegabyte defined; use the constant in {MEGABYTE_OWNER}")
            if relative != MEGABYTE_OWNER and MEGABYTE_LITERAL.search(line):
                fail(f"{relative}:{number}: bytes-per-megabyte literal outside {MEGABYTE_OWNER}: {line.strip()}")


def strip_comments(text: str) -> str:
    """Blank out comments, keeping string literals, offsets and newlines."""

    def blank(match: re.Match[str]) -> str:
        if match.group(0).startswith(("//", "/*")):
            return re.sub(r"[^\n]", " ", match.group(0))
        return match.group(0)

    pattern = re.compile(r'//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\\n])*"', re.S)
    return pattern.sub(blank, text)


def check_error_line_owner(root: Path) -> None:
    for path in source_files(root):
        relative = path.relative_to(root)
        if relative in ERROR_LINE_OWNERS:
            continue
        code = strip_comments(path.read_text(encoding="utf-8"))
        for match in ERROR_LINE_LITERAL.finditer(code):
            line = code.count("\n", 0, match.start()) + 1
            fail(f"{relative}:{line}: error line spelled outside src/server/error_reply.h")


def check_transport_reads_no_option(root: Path) -> None:
    options = set(OPTION_ROW.findall((root / COMMAND_TABLE).read_text(encoding="utf-8")))
    if not options:
        fail(f"{COMMAND_TABLE}: search option table not found")
        return
    code = strip_comments((root / CLIENT_TRANSPORT).read_text(encoding="utf-8"))
    for match in STRING_LITERAL.finditer(code):
        if match.group(1).partition("=")[0] in options:
            line = code.count("\n", 0, match.start()) + 1
            fail(f"{CLIENT_TRANSPORT}:{line}: search option literal {match.group(0)} in response framing")


def strip_comments_and_strings(text: str) -> str:
    """Blank out comments and string/char literals, keeping offsets and newlines."""

    def blank(match: re.Match[str]) -> str:
        return re.sub(r"[^\n]", " ", match.group(0))

    pattern = re.compile(r'//[^\n]*|/\*.*?\*/|R"(\w*)\(.*?\)\1"|"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])*\'', re.S)
    return pattern.sub(blank, text)


def anonymous_top_level(code: str) -> list[bool]:
    """For each offset, whether it sits directly inside an anonymous namespace (not in a nested block)."""
    flags = [False] * (len(code) + 1)
    stack: list[bool] = []  # True for an anonymous-namespace brace
    opener = re.compile(r"\bnamespace\s*\{")
    anonymous_braces = {m.end() - 1 for m in opener.finditer(code)}
    for offset, char in enumerate(code):
        flags[offset] = bool(stack) and stack[-1]
        if char == "{":
            stack.append(offset in anonymous_braces)
        elif char == "}" and stack:
            stack.pop()
    return flags


DEFINITION = re.compile(
    r"^(?!(?:namespace|class|struct|enum|union|using|typedef|template|static_assert|return|if|for|while|switch)\b)"
    r"[A-Za-z_][\w:<>,*&\s]*?(?<![\w:])(?P<name>[A-Za-z_]\w*)\s*\((?P<params>[^;{}()]*(?:\([^()]*\)[^;{}()]*)*)\)"
    r"\s*(?:const\s*)?(?:noexcept\s*)?(?:->\s*[^{;]+?)?\{",
    re.M,
)


def split_parameters(params: str) -> list[str]:
    parts, depth, current = [], 0, ""
    for char in params:
        if char in "<(":
            depth += 1
        elif char in ">)":
            depth -= 1
        if char == "," and depth == 0:
            parts.append(current)
            current = ""
        else:
            current += char
    parts.append(current)
    return [p for p in (part.strip() for part in parts) if p]


def parameter_types(params: str) -> str:
    """Parameter list with defaults and names dropped, whitespace collapsed."""
    types = []
    for param in split_parameters(params):
        param = param.split("=", 1)[0].strip()
        named = re.match(r"^(?P<type>.*?[\w>*&\]])\s*\b(?P<name>[A-Za-z_]\w*)$", param)
        if named and named.group("type").strip() not in {"const", "unsigned", "signed", "long", "short"}:
            param = named.group("type")
        types.append(re.sub(r"\s+", " ", param).replace(" &", "&").replace(" *", "*").strip())
    return ", ".join(types)


def check_duplicate_anonymous_helpers(root: Path) -> None:
    owners: dict[tuple[str, str], list[str]] = defaultdict(list)
    for path in sorted((root / "src" / "server").rglob("*.cpp")):
        code = strip_comments_and_strings(path.read_text(encoding="utf-8"))
        inside = anonymous_top_level(code)
        for match in DEFINITION.finditer(code):
            if not inside[match.start()]:
                continue
            key = (match.group("name"), parameter_types(match.group("params")))
            line = code.count("\n", 0, match.start()) + 1
            owners[key].append(f"{path.relative_to(root)}:{line}")
    for (name, params), places in sorted(owners.items()):
        files = {place.rsplit(":", 1)[0] for place in places}
        if len(files) > 1:
            fail(f"{name}({params}) defined in anonymous namespaces of {len(files)} files: {', '.join(places)}")


def check_reply_word_owner(root: Path) -> None:
    for path in source_files(root):
        relative = path.relative_to(root)
        if relative == REPLY_WORD_OWNER:
            continue
        code = strip_comments(path.read_text(encoding="utf-8"))
        for pattern in (REPLY_WORD_LITERAL, OK_LINE_LITERAL):
            for match in pattern.finditer(code):
                line = code.count("\n", 0, match.start()) + 1
                fail(f"{relative}:{line}: reply word spelled outside {REPLY_WORD_OWNER}")


def check_log_word_owner(root: Path) -> None:
    for path in source_files(root):
        relative = path.relative_to(root)
        code = strip_comments(path.read_text(encoding="utf-8"))
        patterns = []
        if relative != LOG_WORD_OWNER:
            patterns += LOG_WORD_OUTSIDE_OWNER
        if relative != LOG_FIELD_OWNER:
            patterns += LOG_FIELD_OUTSIDE_OWNER
        for pattern in patterns:
            for match in pattern.finditer(code):
                line = code.count("\n", 0, match.start()) + 1
                fail(f"{relative}:{line}: log word or field spelled outside its owner: {match.group(0)}")
        if relative == LOG_WORD_OWNER:
            for match in PEER_ADDRESS_KEY.finditer(code):
                line = code.count("\n", 0, match.start()) + 1
                fail(f"{relative}:{line}: peer address field other than client_ip: {match.group(0)}")
            for match in LOG_FIELD_KEY_SPELLING.finditer(code):
                line = code.count("\n", 0, match.start()) + 1
                fail(f"{relative}:{line}: field key breaks the naming rules: {match.group(0)}")
            for match in LOG_FIELD_SIZE_KEY.finditer(code):
                if match.group(1) not in LOG_FIELD_SIZE_KEYS:
                    line = code.count("\n", 0, match.start()) + 1
                    fail(f"{relative}:{line}: a count field is a plural noun, not a _size: {match.group(0)}")
        if relative == HANDOVER_RECORDER:
            for match in HANDOVER_RECORD.finditer(code):
                line = code.count("\n", 0, match.start()) + 1
                fail(f"{relative}:{line}: handover result not led by a kHandoverResult word: {match.group(0)}")
        if relative != LOG_FIELD_OWNER:
            for match in PLAIN_LOG_CALL.finditer(code):
                line = code.count("\n", 0, match.start()) + 1
                fail(f"{relative}:{line}: plain log call; write the line through StructuredLog: {match.group(0)}")


def check_http_status_word_owner(root: Path) -> None:
    for path in source_files(root):
        relative = path.relative_to(root)
        if relative.parts[:2] != ("src", "server") or relative in HTTP_STATUS_WORD_OWNERS:
            continue
        code = strip_comments(path.read_text(encoding="utf-8"))
        for match in HTTP_STATUS_LITERAL.finditer(code):
            line = code.count("\n", 0, match.start()) + 1
            fail(f"{relative}:{line}: HTTP status word spelled outside its owner: {match.group(0)}")


def check_peer_placeholder_owners(root: Path) -> None:
    for path in source_files(root):
        relative = path.relative_to(root)
        code = strip_comments(path.read_text(encoding="utf-8"))
        for literal, owner in PEER_PLACEHOLDER_OWNERS.items():
            if relative == owner:
                continue
            for match in re.finditer(re.escape(literal), code):
                line = code.count("\n", 0, match.start()) + 1
                fail(f"{relative}:{line}: peer placeholder {literal} spelled outside {owner}")


def closed_set_words(root: Path, owner: Path, array: str) -> list[str]:
    code = strip_comments((root / owner).read_text(encoding="utf-8"))
    body = re.search(rf"\b{array}\s*=\s*\{{(.*?)\}};", code, re.S)
    if body is None:
        return []
    words = []
    for element in (e.strip() for e in body.group(1).split(",")):
        literal = re.fullmatch(r'"([^"]*)"', element)
        if literal:
            words.append(literal.group(1))
            continue
        constant = re.search(rf"\b{re.escape(element)}\s*=\s*\"([^\"]*)\"", code) if element else None
        if constant:
            words.append(constant.group(1))
        elif element:
            fail(f"{owner}: {array} element {element} does not resolve to a word in that file")
    return words


def check_closed_set_word_owners(root: Path) -> None:
    owners: dict[str, set[Path]] = defaultdict(set)
    for owner, array in CLOSED_SET_ARRAYS:
        words = closed_set_words(root, owner, array)
        if not words:
            fail(f"{owner}: no word read from {array}")
        for word in words:
            owners[word].add(owner)
    for word in CLOSED_SET_SHARED_WORDS:
        if word not in owners:
            fail(f"CLOSED_SET_SHARED_WORDS lists \"{word}\", which no closed-set array holds")
    spelled: dict[str, set[Path]] = defaultdict(set)
    for path in source_files(root):
        relative = path.relative_to(root)
        if relative == CLOSED_SET_CLIENT_TABLE:
            continue
        code = strip_comments(path.read_text(encoding="utf-8"))
        for word, word_owners in owners.items():
            if relative in word_owners:
                continue
            matches = list(re.finditer(rf'"{re.escape(word)}"', code))
            if matches and relative in CLOSED_SET_SHARED_WORDS.get(word, {}):
                spelled[word].add(relative)
                continue
            for match in matches:
                line = code.count("\n", 0, match.start()) + 1
                where = " or ".join(sorted(str(owner) for owner in word_owners))
                fail(f"{relative}:{line}: closed-set word \"{word}\" spelled outside {where}; use its constant")
    for word, paths in CLOSED_SET_SHARED_WORDS.items():
        for path in paths:
            if path not in spelled[word]:
                fail(f"{path}: listed as spelling closed-set word \"{word}\" but no longer does; drop the entry")


def check_health_words_complete(root: Path) -> None:
    code = strip_comments((root / HEALTH_SURFACE).read_text(encoding="utf-8"))
    constants = HEALTH_WORD_CONSTANT.findall(code)
    body = re.search(r"\bkHealthWords\s*=\s*\{(.*?)\};", code, re.S)
    if not constants or body is None:
        fail(f"{HEALTH_SURFACE}: no kHealth constant or kHealthWords read")
        return
    listed = {element.strip() for element in body.group(1).split(",")}
    for constant in constants:
        if constant not in listed:
            fail(f"{HEALTH_SURFACE}: {constant} is not an element of kHealthWords")


def check_event_type_words(root: Path) -> None:
    spelled: dict[Path, set[str]] = defaultdict(set)
    for path in source_files(root):
        relative = path.relative_to(root)
        if relative == EVENT_TYPE_OWNER:
            continue
        code = strip_comments(path.read_text(encoding="utf-8"))
        for pattern, allowed, kind in ((EVENT_TYPE_WORD, EVENT_TYPE_SPELLERS, "word"),
                                       (EVENT_TYPE_LIST, EVENT_TYPE_LIST_SPELLERS, "list")):
            for match in pattern.finditer(code):
                if relative in allowed:
                    spelled[relative].add(kind)
                    continue
                line = code.count("\n", 0, match.start()) + 1
                fail(f"{relative}:{line}: EVENT type {kind} {match.group(0)} spelled outside {EVENT_TYPE_OWNER}; "
                     "use events::kEventTypeWords")
    for allowed, kind in ((EVENT_TYPE_SPELLERS, "word"), (EVENT_TYPE_LIST_SPELLERS, "list")):
        for path in allowed:
            if kind not in spelled[path]:
                fail(f"{path}: listed as spelling an EVENT type {kind} but no longer does; drop the entry")


def check_closed_value_spelling(root: Path) -> None:
    values = [(owner, word) for owner, array in CLOSED_SET_ARRAYS for word in closed_set_words(root, owner, array)]
    states = LINK_STATE.findall(strip_comments((root / REPLICA_LINK).read_text(encoding="utf-8")))
    if not states:
        fail(f"{REPLICA_LINK}: no link state read")
    values += [(REPLICA_LINK, state) for state in states]
    protocol = strip_comments((root / REPLICATION_PROTOCOL).read_text(encoding="utf-8"))
    for function in CODE_NAME_FUNCTIONS:
        body = re.search(rf"\b{function}\([^)]*\)\s*\{{(.*?)\n\}}", protocol, re.S)
        names = re.findall(r'return\s+"([^"]*)"', body.group(1)) if body else []
        if not names:
            fail(f"{REPLICATION_PROTOCOL}: no name read from {function}")
        values += [(REPLICATION_PROTOCOL, name) for name in names]
    for owner, value in values:
        if not CLOSED_VALUE.fullmatch(value):
            fail(f"{owner}: closed reply value \"{value}\" is not lower snake_case")


def check_refusal_types_logged_once(root: Path) -> None:
    declared = dict(LOG_TYPE_WORD.findall((root / LOG_WORD_OWNER).read_text(encoding="utf-8")))
    refusal_code = strip_comments((root / REFUSAL_LOG).read_text(encoding="utf-8"))
    written = {name for name in re.findall(r"\bkLog\w+", refusal_code) if name in declared}
    if not written:
        fail(f"{REFUSAL_LOG}: no refusal type word read")
        return
    shaped = {name for name, word in declared.items() if REFUSAL_TYPE_WORD.search(word)}
    for name in sorted(shaped - written):
        fail(f"{LOG_WORD_OWNER}: {name} (\"{declared[name]}\") is named as a refusal type but {REFUSAL_LOG} never writes it")
    for name in sorted(written - shaped):
        fail(f"{REFUSAL_LOG}: refusal type {name} (\"{declared[name]}\") is not named <subject>_rejected_<why>, "
             "_refused, _limit_reached or _rate_limited")
    pattern = re.compile(r"\b(?:" + "|".join(sorted(written | shaped)) + r")\b")
    for path in source_files(root):
        relative = path.relative_to(root)
        if relative in (REFUSAL_LOG, LOG_WORD_OWNER):
            continue
        code = strip_comments(path.read_text(encoding="utf-8"))
        for match in pattern.finditer(code):
            line = code.count("\n", 0, match.start()) + 1
            fail(f"{relative}:{line}: refusal type {match.group(0)} used outside {REFUSAL_LOG}")


def schema_leaf_keys(node: dict) -> set[str]:
    keys: set[str] = set()
    for key, child in node.get("properties", {}).items():
        if isinstance(child, dict) and "properties" in child:
            keys |= schema_leaf_keys(child)
        else:
            keys.add(key)
    return keys


def check_config_log_field_names(root: Path) -> None:
    fields = dict(LOG_FIELD_WORD.findall((root / LOG_WORD_OWNER).read_text(encoding="utf-8")))
    keys = schema_leaf_keys(json.loads((root / CONFIG_SCHEMA).read_text(encoding="utf-8")))
    seen = 0
    for path in source_files(root):
        relative = path.relative_to(root)
        code = strip_comments(path.read_text(encoding="utf-8"))
        for match in CONFIG_FIELD.finditer(code):
            member = CONFIG_MEMBER.search(match.group(2))
            if member is None or (member.group(1) not in keys and member.group(1) not in CONFIG_MEMBER_LOG_NAMES):
                continue
            seen += 1
            expected = CONFIG_MEMBER_LOG_NAMES.get(member.group(1), member.group(1))
            word = fields.get(match.group(1))
            if word != expected:
                line = code.count("\n", 0, match.start()) + 1
                fail(f"{relative}:{line}: log field {word} carries config value {member.group(1)}; name it {expected}")
    if seen == 0:
        fail("no log field fed from a configured value found; the pattern no longer matches the call shape")


def check_log_words_used(root: Path) -> None:
    names = LOG_WORD_NAME.findall((root / LOG_WORD_OWNER).read_text(encoding="utf-8"))
    used: set[str] = set()
    for path in source_files(root):
        if path.relative_to(root) != LOG_WORD_OWNER:
            used.update(re.findall(r"\bkLog\w+", strip_comments(path.read_text(encoding="utf-8"))))
    for name in names:
        if name not in used:
            fail(f"{LOG_WORD_OWNER}: {name} is declared but no other file under src/ uses it")


# The schema enums whose words only config.h and the parser that mirrors them under a static_assert spell.
# replication.initial_role is a closed set checked by check_closed_set_word_owners; the logging.level
# words are also JSON keys and log levels, so a literal check on them could not tell the uses apart.
CONFIG_SCHEMA = Path("src/config/config-schema.json")
CONFIG_ENUM_LITERAL_OWNERS = {
    "vectors.distance_metric": (Path("src/config/config.h"), Path("src/vectors/distance.h")),
    "similarity.index_type": (Path("src/config/config.h"), Path("src/vectors/ann_index_factory.h")),
    "snapshot.mode": (Path("src/config/config.h"),),
}


def schema_enum_words(root: Path, dotted: str) -> list[str]:
    node = json.loads((root / CONFIG_SCHEMA).read_text(encoding="utf-8"))
    for part in dotted.split("."):
        node = node.get("properties", {}).get(part, {})
    return list(node.get("enum", []))


def check_config_enum_literals(root: Path) -> None:
    owners_of: dict[str, tuple[str, tuple[Path, ...]]] = {}
    for key, owners in CONFIG_ENUM_LITERAL_OWNERS.items():
        words = schema_enum_words(root, key)
        if not words:
            fail(f"{CONFIG_SCHEMA}: {key} declares no enum")
        for word in words:
            owners_of[word] = (key, owners)
    if not owners_of:
        return
    literal = re.compile(r'"(' + "|".join(re.escape(word) for word in sorted(owners_of)) + r')"')
    for path in source_files(root):
        relative = path.relative_to(root)
        code = strip_comments(path.read_text(encoding="utf-8"))
        for match in literal.finditer(code):
            key, owners = owners_of[match.group(1)]
            if relative not in owners:
                line = code.count("\n", 0, match.start()) + 1
                fail(f"{relative}:{line}: {key} word \"{match.group(1)}\" spelled outside {owners[0]}; use its constant")


def check_http_route_names(root: Path) -> None:
    routes = ROUTE.findall(strip_comments((root / HTTP_SERVER).read_text(encoding="utf-8")))
    if not routes:
        fail(f"{HTTP_SERVER}: no command route registration found")
    for batch, method, path, command in routes:
        words = re.findall(r"[A-Z][a-z0-9]*", command)
        expected = ROUTE_PATH_EXCEPTIONS.get(command, "/" + "/".join(word.lower() for word in words))
        if batch:
            expected += "s"
        if path != expected:
            fail(f"{HTTP_SERVER}: route {path} for {command} should be {expected}")
        expected_method = "Get" if command in READ_COMMANDS else "Post"
        if method != expected_method:
            fail(f"{HTTP_SERVER}: route {path} is {method.upper()}, should be {expected_method.upper()}")


def check_c_api_shape(root: Path) -> None:
    header = strip_comments((root / C_CLIENT_HEADER).read_text(encoding="utf-8"))
    if re.search(r"typedef\s+struct\s*\{", header):
        fail(f"{C_CLIENT_HEADER}: struct without a tag")
    functions = C_FUNCTION.findall(header)
    names = {name for _, name in functions}
    for prefix, name in functions:
        if not prefix.lstrip().startswith("NVECDCLIENT_API"):
            fail(f"{C_CLIENT_HEADER}: {name} is not declared with NVECDCLIENT_API")
        if name.endswith("_ex"):
            fail(f"{C_CLIENT_HEADER}: {name} is an _ex variant; extend the options struct")
    for tag, body, name in C_STRUCT.findall(header):
        if tag != name:
            fail(f"{C_CLIENT_HEADER}: struct tag {tag} differs from its typedef {name}")
        members = [member.strip() for member in body.split(";") if member.strip()]
        sized = [bool(re.search(r"\bstruct_size$", member)) for member in members]
        caller_filled = name.endswith(("Options_C", "Config_C"))
        if (caller_filled or any(sized)) and not (sized and sized[0]):
            fail(f"{C_CLIENT_HEADER}: {name} does not begin with struct_size")
        if caller_filled:
            stem = re.sub(r"(?<!^)(?=[A-Z])", "_", name[len("Nvecd") : -len("_C")]).lower()
            init = f"nvecdclient_{stem.replace('client_config', 'config')}_init"
            if init not in names:
                fail(f"{C_CLIENT_HEADER}: {name} has no {init}()")


def main() -> int:
    if len(sys.argv) != 2:
        print("source hygiene failure: expected <source-root>", file=sys.stderr)
        return 1

    root = Path(sys.argv[1])
    check_provenance_notes(root)
    check_single_owners(root)
    check_duplicate_anonymous_helpers(root)
    check_error_line_owner(root)
    check_transport_reads_no_option(root)
    check_reply_word_owner(root)
    check_log_word_owner(root)
    check_http_status_word_owner(root)
    check_peer_placeholder_owners(root)
    check_closed_set_word_owners(root)
    check_health_words_complete(root)
    check_event_type_words(root)
    check_closed_value_spelling(root)
    check_refusal_types_logged_once(root)
    check_config_log_field_names(root)
    check_log_words_used(root)
    check_config_enum_literals(root)
    check_http_route_names(root)
    check_c_api_shape(root)

    if failures:
        print(f"source hygiene failures ({len(failures)}):", file=sys.stderr)
        for message in failures:
            print(f"  {message}", file=sys.stderr)
        return 1

    print("source hygiene verified")
    return 0


if __name__ == "__main__":
    sys.exit(main())
