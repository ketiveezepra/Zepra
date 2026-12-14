#!/usr/bin/env bash
# ZepraBrowser build script (CMake + Ninja)
#
# Usage: ./build.sh [debug|release|clean|rebuild] [--jobs N] [--test]
#   debug     Debug build into build_ninja/ (default)
#   release   Release build into build_ninja/
#   clean     delete build_ninja/ and stop
#   rebuild   delete build_ninja/, then build (Debug unless "release" is also given)
#   --jobs N  parallel compile jobs (default: half the CPU cores)
#   --test    run the test suite (ctest) after the build
#
# Works from any folder: it always builds the checkout it lives in.

set -euo pipefail

RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[1;33m'
NC='\033[0m'

die() { echo -e "${RED}error: $*${NC}" >&2; exit 1; }

# Always work from the checkout that holds this script, wherever it is run from
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$ROOT"
BUILD_DIR="build_ninja"

CMAKE_BUILD_TYPE="Debug"
DO_CLEAN=0
CLEAN_ONLY=0
RUN_TESTS=0
NPROC=$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 2)
JOBS=$((NPROC / 2))
[ "$JOBS" -lt 1 ] && JOBS=1

while [ $# -gt 0 ]; do
    case "$1" in
        debug)    CMAKE_BUILD_TYPE="Debug" ;;
        release)  CMAKE_BUILD_TYPE="Release" ;;
        clean)    CLEAN_ONLY=1 ;;
        rebuild)  DO_CLEAN=1 ;;
        --test)   RUN_TESTS=1 ;;
        --jobs|-j)
            [ $# -ge 2 ] || die "--jobs needs a number"
            JOBS="$2"; shift ;;
        -h|--help)
            sed -n '2,12p' "$0" | sed 's/^# \{0,1\}//'
            exit 0 ;;
        *) die "unknown argument '$1' (try ./build.sh --help)" ;;
    esac
    shift
done

echo -e "${GREEN}=== ZepraBrowser Build (Ninja) ===${NC}"

if [ "$CLEAN_ONLY" = 1 ]; then
    echo -e "${YELLOW}Removing ${BUILD_DIR}/...${NC}"
    rm -rf "$BUILD_DIR"
    echo -e "${GREEN}Clean complete.${NC}"
    exit 0
fi

# Tools: report everything missing at once instead of installing with sudo
missing=()
for tool in cmake ninja pkg-config c++; do
    command -v "$tool" >/dev/null 2>&1 || missing+=("$tool")
done
if [ ${#missing[@]} -gt 0 ]; then
    echo -e "${RED}Missing build tools: ${missing[*]}${NC}" >&2
    echo "Install them first, for example on Ubuntu/Debian:" >&2
    echo "  sudo apt install build-essential cmake ninja-build pkg-config" >&2
    exit 1
fi

# NXNet is a git submodule: a clone without --recursive leaves it empty
if [ ! -f source/NXNet/CMakeLists.txt ]; then
    if [ -e .git ] && command -v git >/dev/null 2>&1; then
        echo -e "${YELLOW}source/NXNet is empty: fetching git submodules...${NC}"
        git submodule update --init --recursive || die "could not fetch the NXNet submodule (git submodule update --init --recursive)"
    else
        die "source/NXNet is empty. Clone with --recursive or run: git submodule update --init --recursive"
    fi
fi

if [ "$DO_CLEAN" = 1 ]; then
    echo -e "${YELLOW}Removing ${BUILD_DIR}/ for a clean build...${NC}"
    rm -rf "$BUILD_DIR"
fi

# A build folder configured at another path (the checkout was moved or mounted
# elsewhere) cannot be reused: CMake refuses a cache made for a different source folder
if [ -f "$BUILD_DIR/CMakeCache.txt" ]; then
    cached_src="$(sed -n 's/^CMAKE_HOME_DIRECTORY:INTERNAL=//p' "$BUILD_DIR/CMakeCache.txt")"
    # -ef: same folder even through a symlink; false when the old path is gone
    if [ -n "$cached_src" ] && ! [ "$cached_src" -ef "$ROOT" ]; then
        echo -e "${YELLOW}${BUILD_DIR}/ was configured for ${cached_src}: starting it again${NC}"
        rm -rf "$BUILD_DIR"
    fi
fi

# A build folder made by another generator (e.g. Unix Makefiles) cannot be reused
if [ -f "$BUILD_DIR/CMakeCache.txt" ] && ! grep -q '^CMAKE_GENERATOR:INTERNAL=Ninja$' "$BUILD_DIR/CMakeCache.txt"; then
    echo -e "${YELLOW}${BUILD_DIR}/ was configured with another generator: starting it again${NC}"
    rm -rf "$BUILD_DIR"
fi

echo -e "${GREEN}Configuring (${CMAKE_BUILD_TYPE})...${NC}"
cmake -S . -B "$BUILD_DIR" -G Ninja \
    -DCMAKE_BUILD_TYPE="$CMAKE_BUILD_TYPE" \
    -DUSE_NXRENDER=ON

echo -e "${GREEN}Building with ${JOBS} parallel jobs (of ${NPROC} cores)...${NC}"
cmake --build "$BUILD_DIR" --parallel "$JOBS"

BIN="$BUILD_DIR/bin/zepra_browser"
[ -x "$BIN" ] || die "build finished but $BIN is missing"

if [ "$RUN_TESTS" = 1 ]; then
    echo -e "${GREEN}Running tests...${NC}"
    ctest --test-dir "$BUILD_DIR" --output-on-failure -j "$JOBS" --timeout 300
fi

echo -e "${GREEN}=== Build Complete ===${NC}"
echo "Binary: $ROOT/$BIN"
