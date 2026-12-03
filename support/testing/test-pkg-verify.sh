#!/bin/bash
# Install a built nvecd package into a clean distribution container and check it.
# Usage: test-pkg-verify.sh --type rpm|deb --distro el9|el10|jammy|noble [--arch x86_64|aarch64]
set -uo pipefail

RED='\033[0;31m'
GREEN='\033[0;32m'
BLUE='\033[0;34m'
NC='\033[0m'

PKG_TYPE=""
DISTRO=""
ARCH="$(uname -m)"

usage() {
    echo "Usage: $0 --type rpm|deb --distro el9|el10|jammy|noble [--arch x86_64|aarch64]" >&2
    exit 1
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --type) PKG_TYPE="${2:-}"; shift 2 ;;
        --distro) DISTRO="${2:-}"; shift 2 ;;
        --arch) ARCH="${2:-}"; shift 2 ;;
        *) usage ;;
    esac
done

case "$ARCH" in
    x86_64 | amd64) ARCH="x86_64"; PLATFORM="linux/amd64"; DEB_ARCH="amd64" ;;
    aarch64 | arm64) ARCH="aarch64"; PLATFORM="linux/arm64"; DEB_ARCH="arm64" ;;
    *) echo "Unsupported architecture: $ARCH" >&2; exit 1 ;;
esac

case "$PKG_TYPE:$DISTRO" in
    rpm:el9) BASE_IMAGE="almalinux:9" ;;
    rpm:el10) BASE_IMAGE="almalinux:10" ;;
    deb:jammy) BASE_IMAGE="ubuntu:22.04" ;;
    deb:noble) BASE_IMAGE="ubuntu:24.04" ;;
    *) usage ;;
esac

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(git -C "$SCRIPT_DIR" rev-parse --show-toplevel)"

VERSION="${NVECD_VERSION:-$(git -C "$ROOT_DIR" describe --tags --abbrev=0 2>/dev/null | sed 's/^v//' || true)}"
VERSION="${VERSION:-0.0.0}"

if [ "$PKG_TYPE" = "rpm" ]; then
    PKG_NAME="nvecd-${VERSION}-1.${DISTRO}.${ARCH}.rpm"
    INSTALL_CMD="dnf install -y /pkg/${PKG_NAME}"
    REMOVE_CMD="dnf remove -y nvecd"
    LIST_CMD="rpm -ql nvecd"
else
    PKG_NAME="nvecd_${VERSION}-1~${DISTRO}_${DEB_ARCH}.deb"
    INSTALL_CMD="apt-get update -qq && DEBIAN_FRONTEND=noninteractive apt-get install -y /pkg/${PKG_NAME}"
    REMOVE_CMD="DEBIAN_FRONTEND=noninteractive apt-get remove -y nvecd"
    LIST_CMD="dpkg -L nvecd"
fi
PKG_DIR="${ROOT_DIR}/dist/${PKG_TYPE}"

if [ ! -f "${PKG_DIR}/${PKG_NAME}" ]; then
    echo -e "${RED}Package not found: ${PKG_DIR}/${PKG_NAME}${NC}" >&2
    exit 1
fi

CONTAINER="nvecd-pkg-verify-${DISTRO}-${ARCH}-$$"
SNAPSHOT="/var/lib/nvecd/snapshots/nvecd.nvec"
FAILED=0

trap 'docker rm -f "$CONTAINER" >/dev/null 2>&1 || true' EXIT

pass() { echo -e "${GREEN}PASS${NC} $1"; }
fail() { echo -e "${RED}FAIL${NC} $1"; FAILED=1; }

# Runs a bash script inside the test container.
in_container() {
    docker exec "$CONTAINER" bash -c "$1"
}

check() {
    local name="$1" script="$2"
    if in_container "$script" >/dev/null 2>&1; then
        pass "$name"
    else
        fail "$name"
    fi
}

echo -e "${BLUE}Verifying ${PKG_NAME} on ${BASE_IMAGE} (${PLATFORM}), expected version ${VERSION}${NC}"

if ! docker run -d --name "$CONTAINER" --platform "$PLATFORM" \
    -v "${PKG_DIR}:/pkg:ro" "$BASE_IMAGE" sleep infinity >/dev/null; then
    echo -e "${RED}Could not start ${BASE_IMAGE}${NC}" >&2
    exit 1
fi

# 1. Installation
if install_log="$(in_container "$INSTALL_CMD" 2>&1)"; then
    pass "1 package installs"
else
    fail "1 package installs"
    tail -n 30 <<<"$install_log"
    echo -e "${RED}VERIFICATION FAILED${NC}"
    exit 1
fi

# setpriv starts the server as nvecd without a login shell.
if [ "$PKG_TYPE" = "rpm" ]; then
    in_container "command -v setpriv >/dev/null || dnf install -y util-linux" >/dev/null 2>&1
fi

# 2. Binaries
check "2 /usr/bin/nvecd and /usr/bin/nvecd-cli are executable" \
    "test -x /usr/bin/nvecd && test -x /usr/bin/nvecd-cli"

# 3. Versions
check "3 nvecd --version and nvecd-cli --version report ${VERSION}" \
    "/usr/bin/nvecd --version | head -n 1 | grep -qx 'nvecd version ${VERSION}' &&
     /usr/bin/nvecd-cli --version | head -n 1 | grep -qx 'nvecd-cli ${VERSION}'"

# 4. Shared libraries: all resolved and only the expected ones. Expands inside the container.
# shellcheck disable=SC2016
check "4 ldd resolves every library and lists only the expected ones" '
    for bin in /usr/bin/nvecd /usr/bin/nvecd-cli; do
        out="$(ldd "$bin")" || exit 1
        if grep -q "not found" <<<"$out"; then exit 1; fi
        while read -r lib _; do
            case "${lib##*/}" in
                linux-vdso.so.* | linux-gate.so.* | ld-linux*.so.* | libc.so.* | libm.so.* | \
                    libgcc_s.so.* | libstdc++.so.* | libz.so.* | libreadline.so.* | libtinfo.so.*) ;;
                *) echo "unexpected library: $lib" >&2; exit 1 ;;
            esac
        done <<<"$out"
    done'

# 5. Configuration files
check "5 example and schema are installed and config.yaml is not" \
    "test -f /etc/nvecd/config.yaml.example && test -f /etc/nvecd/config-schema.json && test ! -e /etc/nvecd/config.yaml"

# 6. The example passes the configuration check.
check "6 nvecd -t accepts the example" \
    "/usr/bin/nvecd -t -c /etc/nvecd/config.yaml.example"

# 7. Service account
check "7 user and group nvecd exist with home /var/lib/nvecd" \
    "getent group nvecd >/dev/null && test \"\$(getent passwd nvecd | cut -d: -f6)\" = /var/lib/nvecd"

# 8. Data directories
check "8 /var/lib/nvecd is nvecd:nvecd 0750, snapshots and wal 0700" \
    "test \"\$(stat -c '%U:%G %a' /var/lib/nvecd)\" = 'nvecd:nvecd 750' &&
     test \"\$(stat -c '%U:%G %a' /var/lib/nvecd/snapshots)\" = 'nvecd:nvecd 700' &&
     test \"\$(stat -c '%U:%G %a' /var/lib/nvecd/wal)\" = 'nvecd:nvecd 700'"

# 9. Unit file
UNIT="$(in_container "$LIST_CMD" 2>/dev/null | grep '/nvecd\.service$' | head -n 1)"
UNIT_CHECK="test -n '${UNIT}' && grep -Fxq 'ExecStart=/usr/bin/nvecd -c /etc/nvecd/config.yaml' '${UNIT}' && ! grep -q '/usr/local' '${UNIT}'"
if [ "$PKG_TYPE" = "rpm" ]; then
    UNIT_CHECK="${UNIT_CHECK} && { command -v systemd-analyze >/dev/null || dnf install -y systemd >/dev/null; } && systemd-analyze verify '${UNIT}'"
fi
check "9 unit ${UNIT:-<missing>} runs /usr/bin/nvecd and never /usr/local" "$UNIT_CHECK"

# 10. No client library or development files
check "10 package holds no client library, headers, CMake or pkg-config files" \
    "${LIST_CMD} >/dev/null && ! ${LIST_CMD} | grep -E '/include/|libnvecdclient|\\.pc\$|\\.cmake\$'"

# 11. Start as nvecd, answer INFO, write a snapshot, stop on SIGTERM.
# The detached shell records the server's pid and, once it exits, its exit code.
START_SCRIPT='setpriv --reuid=nvecd --regid=nvecd --init-groups /usr/bin/nvecd -c /etc/nvecd/config.yaml >/tmp/nvecd.log 2>&1 &
    echo $! >/tmp/nvecd.pid; wait $!; echo $? >/tmp/nvecd.rc'
RUN_SCRIPT="nvecd-cli --wait-ready -p 11017 INFO | tr -d '\\r' | grep -qx 'version: ${VERSION}' &&
    nvecd-cli -p 11017 DUMP SAVE &&
    for _ in \$(seq 1 60); do
        status=\"\$(nvecd-cli -p 11017 DUMP STATUS | tr -d '\\r')\"
        if grep -qx 'status: completed' <<<\"\$status\"; then break; fi
        if grep -qx 'status: failed' <<<\"\$status\"; then exit 1; fi
        sleep 0.5
    done &&
    test -f ${SNAPSHOT} && test \"\$(stat -c '%U' ${SNAPSHOT})\" = nvecd &&
    kill -TERM \"\$(cat /tmp/nvecd.pid)\" &&
    for _ in \$(seq 1 60); do test -f /tmp/nvecd.rc && break; sleep 0.5; done &&
    test \"\$(cat /tmp/nvecd.rc)\" = 0"
if in_container "cp /etc/nvecd/config.yaml.example /etc/nvecd/config.yaml" >/dev/null 2>&1 &&
    docker exec -d "$CONTAINER" sh -c "$START_SCRIPT" &&
    in_container "$RUN_SCRIPT" >/dev/null 2>&1; then
    pass "11 server runs as nvecd, INFO reports ${VERSION}, DUMP SAVE writes an nvecd-owned snapshot, SIGTERM exits 0"
else
    fail "11 server runs as nvecd, INFO reports ${VERSION}, DUMP SAVE writes an nvecd-owned snapshot, SIGTERM exits 0"
    in_container "tail -n 30 /tmp/nvecd.log" 2>/dev/null || true
fi

# 12. Removal keeps data and the user.
check "12 removal deletes binaries and unit, keeps the snapshot and the user" \
    "${REMOVE_CMD} >/dev/null &&
     test ! -e /usr/bin/nvecd && test ! -e /usr/bin/nvecd-cli && test ! -e '${UNIT:-/nonexistent/nvecd.service}' &&
     test -f ${SNAPSHOT} && getent passwd nvecd >/dev/null"

if [ "$FAILED" -eq 0 ]; then
    echo -e "${GREEN}VERIFICATION PASSED${NC}"
    exit 0
fi
echo -e "${RED}VERIFICATION FAILED${NC}"
exit 1
