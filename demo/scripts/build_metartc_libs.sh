#!/usr/bin/env sh
set -eu

APP_ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
METARTC_ROOT=${METARTC_ROOT:-"$APP_ROOT/third_party/metaRTC"}
TOOLCHAIN_FILE=${TOOLCHAIN_FILE:-"$APP_ROOT/toolchain-mips.cmake"}
DEPS_ROOT=${DEPS_ROOT:-"$APP_ROOT/third_party/metartc-deps/install"}
CMAKE=${CMAKE:-cmake}
MAKE=${MAKE:-make}
JOBS=${JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 2)}
BUILD_ROOT=${BUILD_ROOT:-"$METARTC_ROOT/build-mips"}
LIB_OUT=${LIB_OUT:-"$METARTC_ROOT/bin/lib_mips"}
MBEDTLS_USER_CONFIG="$APP_ROOT/cmake/mbedtls_user_config.h"
COMMON_CFLAGS="-I$DEPS_ROOT/include -DMBEDTLS_USER_CONFIG_FILE=\\\"$MBEDTLS_USER_CONFIG\\\""

if [ ! -f "$METARTC_ROOT/include/yangrtc/YangPeerConnection.h" ]; then
    echo "metaRTC source is missing: $METARTC_ROOT" >&2
    exit 1
fi

if [ ! -f "$DEPS_ROOT/lib/libmbedtls.a" ] || [ ! -f "$DEPS_ROOT/lib/libsrtp2.a" ]; then
    echo "metaRTC deps are missing; run scripts/build_metartc_deps.sh first" >&2
    exit 1
fi

if [ -f "$METARTC_ROOT/include/yang_config.h" ]; then
    sed -i 's/^#define Yang_Enable_Datachannel .*/#define Yang_Enable_Datachannel 0/' "$METARTC_ROOT/include/yang_config.h"
    sed -i 's/^#define Yang_Enable_Openssl .*/#define Yang_Enable_Openssl 0/' "$METARTC_ROOT/include/yang_config.h"
fi

build_one() {
    name=$1
    src=$2
    build_dir="$BUILD_ROOT/$name"
    rm -rf "$build_dir"
    mkdir -p "$build_dir"
    (cd "$build_dir" && "$CMAKE" "$src" \
        -DCMAKE_TOOLCHAIN_FILE="$TOOLCHAIN_FILE" \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_C_FLAGS="$COMMON_CFLAGS")
    "$MAKE" -C "$build_dir" -j"$JOBS"
}

build_one yangutil8 "$METARTC_ROOT/libyangutil8"
build_one metartccore8 "$METARTC_ROOT/libmetartccore8"

mkdir -p "$LIB_OUT"
cp -f "$BUILD_ROOT/yangutil8/libyangutil8.a" "$LIB_OUT/"
cp -f "$BUILD_ROOT/metartccore8/libmetartccore8.a" "$LIB_OUT/"

printf 'metaRTC core libs installed to %s\n' "$LIB_OUT"
