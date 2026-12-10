#!/bin/bash
#
# Run clang-tidy on the .cpp files in src/ with the repository's .clang-tidy.
# Warnings are informational; an error in a project file (including a file that
# fails to compile under clang-tidy) makes the script exit 1.
#
# Usage:
#   ./run-clang-tidy.sh               # Check all files
#   ./run-clang-tidy.sh --diff        # Check files with uncommitted changes
#   ./run-clang-tidy.sh --diff main   # Check files changed since main
#
# Environment:
#   JOBS   Parallel clang-tidy processes in full mode (default: 4)
#
# Exit status: 0 clean or warnings only, 1 errors or setup failure, 2 unresolvable diff base.

set -euo pipefail

DIFF_MODE=false
DIFF_BASE=""

while [[ $# -gt 0 ]]; do
  case $1 in
    --diff)
      DIFF_MODE=true
      if [[ -n ${2:-} && $2 != --* ]]; then
        DIFF_BASE="$2"
        shift
      fi
      shift
      ;;
    *)
      echo "Unknown option: $1" >&2
      echo "Usage: $0 [--diff [base]]" >&2
      exit 1
      ;;
  esac
done

RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[1;33m'
NC='\033[0m'

PROJECT_DIR=$(git rev-parse --show-toplevel 2>/dev/null || pwd)

JOBS="${JOBS:-4}"
if ! [[ $JOBS =~ ^[1-9][0-9]*$ ]]; then
  echo -e "${RED}JOBS must be a positive integer, got '${JOBS}'${NC}" >&2
  exit 1
fi

# One lookup rule for every LLVM tool: LLVM_BIN alone when set, else PATH, Homebrew llvm@18, Homebrew llvm.
find_llvm_tool() {
  local name="$1" dir
  if [ -n "${LLVM_BIN:-}" ]; then
    [ -x "$LLVM_BIN/$name" ] && echo "$LLVM_BIN/$name"
    return
  fi
  if command -v "$name" >/dev/null 2>&1; then
    command -v "$name"
    return 0
  fi
  for dir in /opt/homebrew/opt/llvm@18/bin /usr/local/opt/llvm@18/bin /opt/homebrew/opt/llvm/bin /usr/local/opt/llvm/bin; do
    if [ -x "$dir/$name" ]; then
      echo "$dir/$name"
      return 0
    fi
  done
  return 1
}

# Lists the changed src/*.cpp files as absolute paths.
get_changed_files() {
  local base="$1" files
  if [ -n "$base" ]; then
    files=$(git -C "$PROJECT_DIR" diff --name-only --diff-filter=d "$base"...HEAD)
  else
    files=$(printf '%s\n%s\n' "$(git -C "$PROJECT_DIR" diff --name-only --diff-filter=d HEAD)" \
      "$(git -C "$PROJECT_DIR" diff --cached --name-only --diff-filter=d)" | sort -u)
  fi
  echo "$files" | grep -E '^src/.*\.cpp$' | sed "s|^|$PROJECT_DIR/|" || true
}

if [ "$DIFF_MODE" = true ]; then
  # An unresolvable base is a broken invocation, not an empty diff: reporting
  # "nothing changed" would pass a check that never ran.
  if [ -n "$DIFF_BASE" ] && ! git -C "$PROJECT_DIR" rev-parse --verify -q "${DIFF_BASE}^{commit}" >/dev/null; then
    echo -e "${RED}Cannot resolve the diff base '${DIFF_BASE}'${NC}" >&2
    echo "The commit is missing from this clone; fetch the history it needs." >&2
    exit 2
  fi

  FILES_TO_CHECK=$(get_changed_files "$DIFF_BASE")
  if [ -z "$FILES_TO_CHECK" ]; then
    echo -e "${GREEN}No .cpp files changed in src/${NC}"
    exit 0
  fi
  FILE_COUNT=$(echo "$FILES_TO_CHECK" | wc -l | tr -d ' ')
  echo "Diff mode: checking $FILE_COUNT changed file(s) against ${DIFF_BASE:-uncommitted changes}"
else
  FILES_TO_CHECK=$(find "$PROJECT_DIR/src" -name "*.cpp" | sort)
  FILE_COUNT=$(echo "$FILES_TO_CHECK" | wc -l | tr -d ' ')
  echo "Full mode: checking all $FILE_COUNT file(s) in src/"
fi

if ! CLANG_TIDY=$(find_llvm_tool clang-tidy); then
  echo -e "${RED}Error: clang-tidy not found${NC}" >&2
  echo "  macOS:         brew install llvm@18" >&2
  echo "  Ubuntu/Debian: sudo apt-get install clang-tidy-18 && export PATH=/usr/lib/llvm-18/bin:\$PATH" >&2
  exit 1
fi
echo "Using $CLANG_TIDY ($("$CLANG_TIDY" --version | grep -m1 -o 'version [0-9][0-9.]*'))"

if [ ! -f "$PROJECT_DIR/build/compile_commands.json" ]; then
  echo -e "${RED}Error: build/compile_commands.json not found${NC}" >&2
  echo "Run 'make' first to generate it." >&2
  exit 1
fi

TEMP_DIR=$(mktemp -d)
trap 'rm -rf "$TEMP_DIR"' EXIT
LOG_FILE="$TEMP_DIR/clang-tidy.log"

TIDY_ARGS=(-p "$PROJECT_DIR/build" "-header-filter=^$PROJECT_DIR/src/.*" "-config-file=$PROJECT_DIR/.clang-tidy")

# The log is what gets judged; a failing tool with nothing from src/ in the log is reported below.
TOOL_STATUS=0
if [ "$DIFF_MODE" = false ] && RUN_CLANG_TIDY=$(find_llvm_tool run-clang-tidy); then
  echo "Using $RUN_CLANG_TIDY with $JOBS jobs"
  "$RUN_CLANG_TIDY" -clang-tidy-binary "$CLANG_TIDY" "${TIDY_ARGS[@]}" -j "$JOBS" "$PROJECT_DIR/src" \
    >"$LOG_FILE" 2>&1 || TOOL_STATUS=$?
else
  [ "$DIFF_MODE" = false ] && echo "run-clang-tidy not found, checking files one at a time"
  while IFS= read -r file; do
    [ -z "$file" ] && continue
    echo "Checking ${file#"$PROJECT_DIR"/}"
    "$CLANG_TIDY" "${TIDY_ARGS[@]}" "$file" >>"$LOG_FILE" 2>&1 || TOOL_STATUS=$?
  done <<<"$FILES_TO_CHECK"
fi

PROJECT_RE="^$PROJECT_DIR/src/[^:]*:[0-9]+:[0-9]+:"
WARNINGS=$(grep -E "${PROJECT_RE} warning:" "$LOG_FILE" | sort -u || true)
ERRORS=$(grep -E "${PROJECT_RE} error:|^Error while processing $PROJECT_DIR/src/" "$LOG_FILE" | sort -u || true)
WARNING_COUNT=$(grep -c . <<<"$WARNINGS" || true)
ERROR_COUNT=$(grep -c . <<<"$ERRORS" || true)

# A tool that failed without a diagnostic from src/ did not check anything.
if [ "$TOOL_STATUS" -ne 0 ] && [ "$WARNING_COUNT" -eq 0 ] && [ "$ERROR_COUNT" -eq 0 ]; then
  echo "clang-tidy failed (status $TOOL_STATUS) without a diagnostic from src/:" >&2
  tail -n 20 "$LOG_FILE" >&2
  exit 1
fi

echo ""
echo "=================================================="
echo "Files checked: $FILE_COUNT"
echo "Warnings: $WARNING_COUNT"
echo "Errors: $ERROR_COUNT"

if [ "$WARNING_COUNT" -gt 0 ]; then
  echo ""
  echo -e "${YELLOW}Warnings (informational):${NC}"
  echo "$WARNINGS"
fi

if [ "$ERROR_COUNT" -gt 0 ]; then
  echo ""
  echo -e "${RED}Errors:${NC}"
  echo "$ERRORS"
  exit 1
fi

echo ""
echo -e "${GREEN}No errors${NC}"
