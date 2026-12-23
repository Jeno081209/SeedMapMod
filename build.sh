#!/usr/bin/env bash
# Build the SeedMap native mod (preloader / arm64-v8a).
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
WS="$(cd "$ROOT/../.." && pwd)"
OUT="$ROOT/build"
DIST="$ROOT/dist"
SO_NAME="libSeedMap.so"
MODULE="SeedMap"

# shellcheck disable=SC1091
source "$WS/.tools/env.sh" >/dev/null

API="${ANDROID_API:-26}"
SYSROOT_INC="$NDK_SYSROOT/usr/include"
SYSROOT_LIB="$NDK_SYSROOT/usr/lib/aarch64-linux-android/$API"
SYSROOT_LIB_TOP="$NDK_SYSROOT/usr/lib/aarch64-linux-android"
LIBCXX_INC="$SYSROOT_INC/c++/v1"
ARCH_INC="$SYSROOT_INC/aarch64-linux-android"
RT_LIB="$NDK_SYSROOT/libclang_rt.builtins-aarch64-android.a"
UNWIND_LIB="$NDK_SYSROOT/libunwind.a"
PRELOADER_STUB="$(ls "$WS"/.tools/preloader/lib/libpreloader-*.so | head -1)"
TARGET="aarch64-linux-android${API}"

[[ -x "$CXX" ]] || { echo "error: CXX=$CXX missing (source .tools/env.sh)" >&2; exit 1; }
[[ -f "$PRELOADER_STUB" ]] || { echo "error: missing preloader stub" >&2; exit 1; }

CFLAGS=(
    --target="$TARGET" --sysroot="$NDK_SYSROOT"
    -std=c11 -O2 -fPIC -fvisibility=hidden -fno-stack-protector
    -fno-asynchronous-unwind-tables -fno-unwind-tables
    -ffunction-sections -fdata-sections -w
    -I"$ROOT/src" -I"$ROOT/third_party/cubiomes_bedrock"
    -include "$ROOT/src/bedrock_symbols.h"
)

CXXFLAGS=(
    --target="$TARGET" --sysroot="$NDK_SYSROOT"
    -I"$WS/.tools/inc" -std=c++20 -fPIC -Os
    -fvisibility=hidden -fvisibility-inlines-hidden
    -fno-rtti -fno-unwind-tables -fno-asynchronous-unwind-tables
    -fno-stack-protector -fno-exceptions
    -fmerge-all-constants -ffunction-sections -fdata-sections
    -Wall -Wextra -Wno-unused-parameter -Wno-unused-variable
    -isystem"$LIBCXX_INC" -isystem"$ARCH_INC" -isystem"$SYSROOT_INC"
    -I"$WS/.tools/preloader/include"
    -I"$WS/.tools/preloader/third_party/fmt"
    -I"$WS/.tools/preloader/third_party"
    -DFMT_HEADER_ONLY
    -I"$ROOT/src"
)

LDFLAGS=(
    --target="$TARGET" -shared -nostdlib
    -Wl,-z,max-page-size=16384
    -Wl,--hash-style=gnu
    -Wl,--gc-sections
    -Wl,--icf=all
    -Wl,--exclude-libs,ALL
    -L"$SYSROOT_LIB" -L"$SYSROOT_LIB_TOP"
    -Wl,--no-as-needed "$PRELOADER_STUB" -Wl,--as-needed
    "$UNWIND_LIB"
)

mkdir -p "$OUT" "$DIST"
rm -f "$OUT"/*.o

GAME_LIB="${GAME_LIB:-}"
if [ "${SKIP_GAME_VERIFY:-0}" = "1" ]; then
    echo "==> skip game-library signature verification (cloud CI)"
else
    if [ -z "$GAME_LIB" ]; then
        for c in "$ROOT/lib/libminecraftpe.so" "$WS/lib/26.66/libminecraftpe.so" "$WS/lib/26.52/libminecraftpe.so"; do
            [ -f "$c" ] && GAME_LIB="$c" && break
        done
    fi
    [[ -f "$GAME_LIB" ]] || { echo "error: libminecraftpe.so not found (set GAME_LIB=...)" >&2; exit 1; }
    echo "==> signatures (must be unique on 1.26.66.1)"
    python3 "$ROOT/tools/verify.py" "$GAME_LIB"
fi

echo "==> compile C"
for src in "$ROOT"/third_party/cubiomes_bedrock/*.c "$ROOT"/src/*.c; do
    base="$(basename "${src%.c}")"
    [[ "$base" == "tests" ]] && continue
    obj="$OUT/c_${base}.o"
    "$CC" "${CFLAGS[@]}" -c "$src" -o "$obj"
done

echo "==> compile C++"
"$CXX" "${CXXFLAGS[@]}" -c "$ROOT/src/main.cpp" -o "$OUT/main.o"

echo "==> link"
"$CXX" "${LDFLAGS[@]}" \
    "$SYSROOT_LIB/crtbegin_so.o" \
    "$OUT"/*.o \
    -lc++_static -lc++abi -ldl -llog -lm -lc \
    "${RT_LIB}" \
    "$SYSROOT_LIB/crtend_so.o" \
    -o "$OUT/$SO_NAME"

cp "$OUT/$SO_NAME" "$OUT/$SO_NAME.unstripped"
"$STRIP" --strip-all "$OUT/$SO_NAME"

echo "==> self-check"
EXPORTED="$(readelf --dyn-syms -W "$OUT/$SO_NAME" | awk 'NR>3 && $7 != "UND" {print $8}' | sort -u | tr '\n' ' ')"
if [ "$EXPORTED" != "PLGetModRegistration " ]; then
    echo "error: exported surface: [$EXPORTED]" >&2; exit 1
fi
readelf -dW "$OUT/$SO_NAME" | grep -q 'Shared library: \[libpreloader.so\]' \
    || { echo "error: NEEDED lacks libpreloader.so" >&2; exit 1; }
UNDEF_OWN="$(readelf --dyn-syms -W "$OUT/$SO_NAME" | awk '$7 == "UND" {print $8}' | grep -c '^_ZN2lm' || true)"
[ "${UNDEF_OWN:-0}" = "0" ] || { echo "error: $UNDEF_OWN unresolved own symbols" >&2; exit 1; }

cp "$OUT/$SO_NAME" "$DIST/$SO_NAME"
cp manifest.json "$DIST/manifest.json"
[ -f icon.png ] && cp icon.png "$DIST/icon.png" || true
SIZE="$(stat -c%s "$DIST/$SO_NAME")"
SHA="$(sha256sum "$DIST/$SO_NAME" | cut -d' ' -f1)"
echo "    exports OK | NEEDED OK | size $SIZE | sha256 $SHA"
printf '%s  %s\n' "$SHA" "$SO_NAME" > "$DIST/$SO_NAME.sha256"

if [ "${1:-}" = "--package" ]; then
    python3 "$ROOT/tools/make_levipack.py"
fi
