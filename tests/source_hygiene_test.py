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
  array (role, handover state, memory health, snapshot status) that has no
  other meaning in src/ is spelled as a literal only in that owner, in the
  client's parsing table, and at the few named constants listed beside it.
  A word that also belongs to another set is listed with that set and skipped.
* A refusal type word is logged only through src/server/refusal_log.h: a
  LogType constant that file uses is named in no other src/ file but its
  declaration in src/utils/log_words.h.
* The C client header keeps one shape: every struct is tagged, every options
  or config struct begins with struct_size and has an _init function, every
  function is exported with NVECDCLIENT_API, and none is an _ex variant.
"""

from collections import defaultdict
from pathlib import Path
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
# The five log word types are built only in their owner; no writer takes a literal or braced word.
LOG_WORD_TYPE = r"\bLog(?:Event|Type|Operation|Component|Listener)"
LOG_WORD_OUTSIDE_OWNER = [
    re.compile(LOG_WORD_TYPE + r"\s*[{(]"),
    re.compile(LOG_WORD_TYPE + r"\s+\w+\s*[={;]"),
    re.compile(r'\.(?:Event|Type|Operation|Component|Listener)\(\s*[{"]'),
]
# The type field and the peer address field are written only by StructuredLog::Type and ::ClientIp.
LOG_FIELD_OUTSIDE_OWNER = [
    re.compile(r'Field\(\s*"type"'),
    re.compile(r'"client_ip"'),
    re.compile(r'"remote_addr"'),
    # Any other field named for a peer address (peer, peer_ip, remote, addr, ...); a bound or local address is not one.
    re.compile(r'Field\(\s*"(?!bind_|listen_|local_)(?:\w+_)?(?:ip|addr|address|peer|remote)(?:_\w+)?"'),
    # Operation, component and listener are written only by their StructuredLog writers.
    re.compile(r'Field\(\s*"(?:operation|component|listener)"'),
]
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
]
# The client reads every closed set through one table of the same words.
CLOSED_SET_CLIENT_TABLE = Path("src/client/closed_set_words.h")
# Words that also belong to another set; the literal is not checked, so each names that other set.
CLOSED_SET_SHARED_WORDS = {
    "none": "events normalization (server/argument_validation.h) and link state (replication/replica_link.h)",
    "in_progress": "both the handover state (control.h) and the snapshot status (snapshot_fork.h)",
    "healthy": "the /health/detail status (server/http_server.cpp)",
    "unknown": "the refuse and reject code fallback (replication/protocol.cpp)",
    "completed": "the /dump/status reply key (server/http_admin_routes.cpp)",
    "failed": "the commandstats reply key (server/http_admin_routes.cpp) and the config_validation log status",
}
# Named constants that spell a closed-set word for a related purpose; each is the one owner of that use.
CLOSED_SET_EXTRA_SPELLERS = {
    "primary": {
        Path("src/config/config.h"): "replication.initial_role words, pinned by control.h",
    },
    "replica": {
        Path("src/config/config.h"): "replication.initial_role words, pinned by control.h",
        Path("src/server/handlers/replication_handler.h"): "replica row prefix kReplicaRowPrefix",
    },
}

REFUSAL_LOG = Path("src/server/refusal_log.h")
LOG_TYPE_DECLARATION = re.compile(r"\bLogType\s+(kLog\w+)\s*\{")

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
        if relative != LOG_FIELD_OWNER:
            for match in PLAIN_LOG_CALL.finditer(code):
                line = code.count("\n", 0, match.start()) + 1
                fail(f"{relative}:{line}: plain log call; write the line through StructuredLog: {match.group(0)}")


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
    owners: dict[str, Path] = {}
    for owner, array in CLOSED_SET_ARRAYS:
        words = closed_set_words(root, owner, array)
        if not words:
            fail(f"{owner}: no word read from {array}")
        for word in words:
            owners.setdefault(word, owner)
    checked = {word: owner for word, owner in owners.items() if word not in CLOSED_SET_SHARED_WORDS}
    for path in source_files(root):
        relative = path.relative_to(root)
        if relative == CLOSED_SET_CLIENT_TABLE:
            continue
        code = strip_comments(path.read_text(encoding="utf-8"))
        for word, owner in checked.items():
            if relative == owner or relative in CLOSED_SET_EXTRA_SPELLERS.get(word, {}):
                continue
            for match in re.finditer(rf'"{re.escape(word)}"', code):
                line = code.count("\n", 0, match.start()) + 1
                fail(f"{relative}:{line}: closed-set word \"{word}\" spelled outside {owner}; use its constant")


def check_refusal_types_logged_once(root: Path) -> None:
    declared = set(LOG_TYPE_DECLARATION.findall((root / LOG_WORD_OWNER).read_text(encoding="utf-8")))
    refusal_code = strip_comments((root / REFUSAL_LOG).read_text(encoding="utf-8"))
    types = {name for name in re.findall(r"\bkLog\w+", refusal_code) if name in declared}
    if not types:
        fail(f"{REFUSAL_LOG}: no refusal type word read")
        return
    pattern = re.compile(r"\b(?:" + "|".join(sorted(types)) + r")\b")
    for path in source_files(root):
        relative = path.relative_to(root)
        if relative in (REFUSAL_LOG, LOG_WORD_OWNER):
            continue
        code = strip_comments(path.read_text(encoding="utf-8"))
        for match in pattern.finditer(code):
            line = code.count("\n", 0, match.start()) + 1
            fail(f"{relative}:{line}: refusal type {match.group(0)} used outside {REFUSAL_LOG}")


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
    check_peer_placeholder_owners(root)
    check_closed_set_word_owners(root)
    check_refusal_types_logged_once(root)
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
