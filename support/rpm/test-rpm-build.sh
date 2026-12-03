#!/bin/bash
# Build the nvecd RPM in a container.
# Usage: test-rpm-build.sh [--el-version 9|10] [--all] [x86_64|aarch64]
set -euo pipefail

RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[1;33m'
BLUE='\033[0;34m'
NC='\033[0m'

ARCH=""
BUILD_ALL=false
EL_VERSION="9"

while [[ $# -gt 0 ]]; do
    case "$1" in
        --el-version)
            EL_VERSION="$2"
            shift 2
            ;;
        --all)
            BUILD_ALL=true
            shift
            ;;
        *)
            ARCH="$1"
            shift
            ;;
    esac
done

# macOS reports arm64; RPM calls it aarch64.
DETECTED_ARCH="$(uname -m)"
if [ "$DETECTED_ARCH" = "arm64" ]; then
    DETECTED_ARCH="aarch64"
fi
ARCH="${ARCH:-$DETECTED_ARCH}"

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(git -C "$SCRIPT_DIR" rev-parse --show-toplevel)"

VERSION="${NVECD_VERSION:-$(git -C "$ROOT_DIR" describe --tags --abbrev=0 2>/dev/null | sed 's/^v//' || true)}"
VERSION="${VERSION:-0.0.0}"
BUILD_JOBS="${BUILD_JOBS:-4}"
TARBALL="nvecd-${VERSION}.tar.gz"

echo -e "${BLUE}nvecd RPM build: version ${VERSION}, EL${EL_VERSION}, ${BUILD_JOBS} jobs${NC}\n"

if ! command -v docker >/dev/null 2>&1; then
    echo -e "${RED}Docker is not installed${NC}"
    exit 1
fi

build_for_arch() {
    local target_arch="$1"
    local platform

    case "$target_arch" in
        x86_64) platform="linux/amd64" ;;
        aarch64) platform="linux/arm64" ;;
        *)
            echo -e "${RED}Unsupported architecture: ${target_arch} (supported: x86_64, aarch64)${NC}"
            return 1
            ;;
    esac

    local image="nvecd-rpmbuild:el${EL_VERSION}-${target_arch}"

    echo -e "${YELLOW}Building builder image ${image} (${platform})...${NC}"
    if ! docker buildx build \
        --platform "$platform" \
        --build-arg EL_VERSION="$EL_VERSION" \
        --load \
        -f "${SCRIPT_DIR}/Dockerfile.rpmbuild" \
        -t "$image" \
        "$ROOT_DIR"; then
        echo -e "${RED}Failed to build ${image}${NC}"
        return 1
    fi

    echo -e "${YELLOW}Creating source tarball ${TARBALL} from HEAD...${NC}"
    mkdir -p "$ROOT_DIR/dist/sources" "$ROOT_DIR/dist/rpm" || return 1
    if ! git -C "$ROOT_DIR" archive --format=tar.gz --prefix="nvecd-${VERSION}/" HEAD \
        > "$ROOT_DIR/dist/sources/${TARBALL}"; then
        echo -e "${RED}git archive failed${NC}"
        return 1
    fi

    echo -e "${YELLOW}Running the RPM build for ${target_arch}...${NC}"
    if ! docker run --rm \
        --platform "$platform" \
        -e NVECD_VERSION="$VERSION" \
        -e BUILD_JOBS="$BUILD_JOBS" \
        -v "$ROOT_DIR/dist/sources:/rpmsources:ro" \
        -v "$ROOT_DIR/dist:/workspace/dist" \
        "$image"; then
        echo -e "${RED}RPM build failed for ${target_arch} (el${EL_VERSION})${NC}"
        return 1
    fi

    echo -e "${GREEN}RPM build complete for ${target_arch} (el${EL_VERSION})${NC}"
    ls -lh "$ROOT_DIR/dist/rpm/nvecd-${VERSION}-1.el${EL_VERSION}.${target_arch}.rpm"
}

if [ "$BUILD_ALL" = true ]; then
    failed=()
    for arch in x86_64 aarch64; do
        echo -e "\n${BLUE}=== ${arch} ===${NC}\n"
        if ! build_for_arch "$arch"; then
            failed+=("$arch")
        fi
    done
    if [ "${#failed[@]}" -ne 0 ]; then
        echo -e "${RED}Failed architectures: ${failed[*]}${NC}"
        exit 1
    fi
    echo -e "${GREEN}All builds completed${NC}"
    ls -lh "$ROOT_DIR/dist/rpm/"
else
    build_for_arch "$ARCH"
fi
