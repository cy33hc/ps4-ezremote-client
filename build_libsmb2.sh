#!/usr/bin/env bash
set -euo pipefail

# Build libsmb2 for the PS4 with the OpenOrbis toolchain and install it into
# the SDK. The source tree is copied first because the PS4 build needs two
# compatibility fixes that should not modify the upstream checkout.
#
# Usage:
#   ./build_libsmb2.sh
#   LIB_SMB2_SRC=/path/to/libsmb2 ./build_libsmb2.sh
#   INSTALL_PREFIX=/path/to/staging ./build_libsmb2.sh
#
# Environment:
#   LIB_SMB2_SRC    libsmb2 checkout (default: /home/cyee/ps4projects/libsmb2)
#   OPENORBIS       PS4 OpenOrbis SDK (default: /opt/pacbrew/ps4/openorbis)
#   INSTALL_PREFIX  install destination (default: ${OPENORBIS})

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SRC="${LIB_SMB2_SRC:-/home/cyee/ps4projects/libsmb2}"
SDK="${OPENORBIS:-/opt/pacbrew/ps4/openorbis}"
DEST="${INSTALL_PREFIX:-$SDK}"
WORK="$ROOT/.libsmb2-build"
SRC_COPY="$WORK/src"
BUILD_DIR="$WORK/build"
STAGE="$WORK/stage"

if [[ ! -f "$SRC/CMakeLists.txt" ]]; then
    echo "libsmb2 source not found: $SRC" >&2
    exit 1
fi
if [[ ! -f "$SDK/cmake/ps4.cmake" ]]; then
    echo "OpenOrbis PS4 toolchain not found: $SDK/cmake/ps4.cmake" >&2
    exit 1
fi

rm -rf "$WORK"
mkdir -p "$SRC_COPY" "$BUILD_DIR" "$STAGE"

# Copy only the source, without prior build directories or git metadata.
tar -C "$SRC" --exclude='build*' --exclude='.git' -cf - . | tar -C "$SRC_COPY" -xf -

python3 - "$SRC_COPY" <<'PY'
import sys
from pathlib import Path

root = Path(sys.argv[1])

cmake = root / "CMakeLists.txt"
text = cmake.read_text()
old = '''      set(CMAKE_C_FLAGS "-funwind-tables")
      #-fuse-init-array -emit-llvm broken...
      set(CMAKE_CXX_FLAGS "${CMAKE_C_FLAGS}")    
      add_compile_options("${CMAKE_C_FLAGS}")'''
new = '''      # Keep the PS4 toolchain's target/include flags; only add unwind tables.
      add_compile_options("-funwind-tables")
      # glibc-style byte-swap names used by libsmb2's portable-endian.h.
      add_compile_options("-D__bswap_16=__builtin_bswap16")
      add_compile_options("-D__bswap_32=__builtin_bswap32")
      add_compile_options("-D__bswap_64=__builtin_bswap64")'''
if old in text:
    text = text.replace(old, new, 1)
elif new not in text:
    raise SystemExit("unexpected PS4 compile-flags block in CMakeLists.txt")
cmake.write_text(text)

checks = root / "cmake/ConfigureChecks.cmake"
text = checks.read_text()
old = "add_definitions(-D_FILE_OFFSET_BITS=64)"
new = "if(NOT PS4)\n  add_definitions(-D_FILE_OFFSET_BITS=64)\nendif()"
if old in text:
    text = text.replace(old, new, 1)
elif new not in text:
    raise SystemExit("unexpected _FILE_OFFSET_BITS block in ConfigureChecks.cmake")
checks.write_text(text)
PY

cmake -S "$SRC_COPY" -B "$BUILD_DIR" \
    -DCMAKE_TOOLCHAIN_FILE="$SDK/cmake/ps4.cmake" \
    -DCMAKE_PREFIX_PATH="$SDK" \
    -DCMAKE_INSTALL_PREFIX="$STAGE" \
    -DCMAKE_BUILD_TYPE=Release

cmake --build "$BUILD_DIR" --parallel "$(nproc)"

# Fail early if the rebuilt archive still contains symbols the PS4 libc and
# SceRandom do not provide in this project's link.
NM="$SDK/bin/llvm-nm"
if [[ -x "$NM" ]]; then
    bad="$("$NM" -u "$BUILD_DIR/lib/libsmb2.a" 2>/dev/null | \
        grep -E '__isoc23_|fcntl64' || true)"
    if [[ -n "$bad" ]]; then
        echo "Rebuilt libsmb2 still has unsupported symbols:" >&2
        echo "$bad" >&2
        exit 1
    fi
fi

cmake --install "$BUILD_DIR"

install -d "$DEST/lib" "$DEST/include"
if [[ ! -w "$DEST/lib" || ! -w "$DEST/include" ]]; then
    echo "Cannot write to $DEST." >&2
    echo "Run with sudo, or set INSTALL_PREFIX to a writable staging directory." >&2
    exit 1
fi
install -m 644 "$STAGE/lib/libsmb2.a" "$DEST/lib/libsmb2.a"
install -d "$DEST/include/smb2"
cp -a "$STAGE/include/smb2/." "$DEST/include/smb2/"

echo "Installed libsmb2 to:"
echo "  $DEST/lib/libsmb2.a"
echo "  $DEST/include/smb2/"

rm -rf "$WORK"
