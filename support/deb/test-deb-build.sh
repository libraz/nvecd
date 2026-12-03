#!/bin/bash
# Build the nvecd DEB in a container.
# Usage: test-deb-build.sh [--ubuntu-version 22.04|24.04] [--all] [x86_64|aarch64]
set -euo pipefail

RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[1;33m'
BLUE='\033[0;34m'
NC='\033[0m'

ARCH=""
BUILD_ALL=false
UBUNTU_VERSION="22.04"

while [[ $# -gt 0 ]]; do
    case "$1" in
        --ubuntu-version)
            UBUNTU_VERSION="$2"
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

# macOS reports arm64; the script takes the uname names x86_64 and aarch64.
DETECTED_ARCH="$(uname -m)"
if [ "$DETECTED_ARCH" = "arm64" ]; then
    DETECTED_ARCH="aarch64"
fi
ARCH="${ARCH:-$DETECTED_ARCH}"

case "$UBUNTU_VERSION" in
    22.04) CODENAME="jammy" ;;
    24.04) CODENAME="noble" ;;
    *)
        echo -e "${RED}Unsupported Ubuntu version: ${UBUNTU_VERSION} (supported: 22.04, 24.04)${NC}"
        exit 1
        ;;
esac

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(git -C "$SCRIPT_DIR" rev-parse --show-toplevel)"

VERSION="${NVECD_VERSION:-$(git -C "$ROOT_DIR" describe --tags --abbrev=0 2>/dev/null | sed 's/^v//' || true)}"
VERSION="${VERSION:-0.0.0}"
BUILD_JOBS="${BUILD_JOBS:-4}"
TARBALL="nvecd-${VERSION}.tar.gz"

echo -e "${BLUE}nvecd DEB build: version ${VERSION}, Ubuntu ${UBUNTU_VERSION} (${CODENAME}), ${BUILD_JOBS} jobs${NC}\n"

if ! command -v docker >/dev/null 2>&1; then
    echo -e "${RED}Docker is not installed${NC}"
    exit 1
fi

build_for_arch() {
    local target_arch="$1"
    local platform deb_arch

    case "$target_arch" in
        x86_64)
            platform="linux/amd64"
            deb_arch="amd64"
            ;;
        aarch64)
            platform="linux/arm64"
            deb_arch="arm64"
            ;;
        *)
            echo -e "${RED}Unsupported architecture: ${target_arch} (supported: x86_64, aarch64)${NC}"
            return 1
            ;;
    esac

    local image="nvecd-debbuild:${CODENAME}-${target_arch}"

    echo -e "${YELLOW}Building builder image ${image} (${platform})...${NC}"
    if ! docker buildx build \
        --platform "$platform" \
        --build-arg UBUNTU_VERSION="$UBUNTU_VERSION" \
        --load \
        -f "${SCRIPT_DIR}/Dockerfile.debbuild" \
        -t "$image" \
        "$ROOT_DIR"; then
        echo -e "${RED}Failed to build ${image}${NC}"
        return 1
    fi

    echo -e "${YELLOW}Creating source tarball ${TARBALL} from HEAD...${NC}"
    mkdir -p "$ROOT_DIR/dist/sources" "$ROOT_DIR/dist/deb" || return 1
    if ! git -C "$ROOT_DIR" archive --format=tar.gz --prefix="nvecd-${VERSION}/" HEAD \
        > "$ROOT_DIR/dist/sources/${TARBALL}"; then
        echo -e "${RED}git archive failed${NC}"
        return 1
    fi

    echo -e "${YELLOW}Running the DEB build for ${target_arch}...${NC}"
    if ! docker run --rm \
        --platform "$platform" \
        -e NVECD_VERSION="$VERSION" \
        -e BUILD_JOBS="$BUILD_JOBS" \
        -v "$ROOT_DIR/dist/sources:/sources:ro" \
        -v "$ROOT_DIR/dist:/workspace/dist" \
        "$image"; then
        echo -e "${RED}DEB build failed for ${target_arch} (${CODENAME})${NC}"
        return 1
    fi

    echo -e "${GREEN}DEB build complete for ${target_arch} (${CODENAME})${NC}"
    ls -lh "$ROOT_DIR/dist/deb/nvecd_${VERSION}-1~${CODENAME}_${deb_arch}.deb"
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
    ls -lh "$ROOT_DIR/dist/deb/"
else
    build_for_arch "$ARCH"
fi
