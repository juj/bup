#!/bin/sh
# Builds bup on macOS. Needs CMake and the Xcode command line tools
# (xcode-select --install).
#
#   tools/build_macos.sh [cmake --build arguments, e.g. --target bup]
#
# The first run downloads vcpkg into build-vcpkg/ and builds OpenSSL and
# nlohmann-json with it; set VCPKG_ROOT to use an existing vcpkg instead.
# With Homebrew, plain cmake works too: see README.md.
set -e
cd "$(dirname "$0")/.."
command -v cmake >/dev/null || { echo "CMake is required (https://cmake.org or 'brew install cmake')." >&2; exit 1; }
xcode-select -p >/dev/null 2>&1 || { echo "Run 'xcode-select --install' first." >&2; exit 1; }

: "${VCPKG_ROOT:=$PWD/build-vcpkg}"
export VCPKG_ROOT
case "$(uname -m)" in
arm64) triplet=arm64-osx ;;
*) triplet=x64-osx ;;
esac
if [ ! -f "$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake" ]; then
  git clone --depth 1 https://github.com/microsoft/vcpkg.git "$VCPKG_ROOT"
fi
[ -x "$VCPKG_ROOT/vcpkg" ] || "$VCPKG_ROOT/bootstrap-vcpkg.sh" -disableMetrics
if [ ! -f "$VCPKG_ROOT/installed/$triplet/include/openssl/ssl.h" ] ||
   [ ! -f "$VCPKG_ROOT/installed/$triplet/include/nlohmann/json.hpp" ]; then
  # vcpkg wants pkg-config only to check the .pc files it installs, which bup
  # does not use; macOS does not come with it.
  command -v pkg-config >/dev/null || export PKG_CONFIG=/usr/bin/true
  "$VCPKG_ROOT/vcpkg" install "openssl:$triplet" "nlohmann-json:$triplet" --clean-after-build
fi

if [ ! -f build/CMakeCache.txt ]; then
  cmake -S . -B build
fi
cmake --build build --parallel "$(sysctl -n hw.ncpu)" "$@"
