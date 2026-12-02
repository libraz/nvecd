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
  src/client/protocol_transport.h is a search option name from the parser's
  option table, alone or followed by "=".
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

COMMAND_PARSER = Path("src/server/command_parser.cpp")
CLIENT_TRANSPORT = Path("src/client/protocol_transport.h")
# One {"<name>", kOpt...} row of the parser's search option table.
OPTION_ROW = re.compile(r'\{"(\w+)",\s*kOpt\w+\}')
STRING_LITERAL = re.compile(r'"((?:\\.|[^"\\\n])*)"')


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
    options = set(OPTION_ROW.findall((root / COMMAND_PARSER).read_text(encoding="utf-8")))
    if not options:
        fail(f"{COMMAND_PARSER}: search option table not found")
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

    if failures:
        print(f"source hygiene failures ({len(failures)}):", file=sys.stderr)
        for message in failures:
            print(f"  {message}", file=sys.stderr)
        return 1

    print("source hygiene verified")
    return 0


if __name__ == "__main__":
    sys.exit(main())
