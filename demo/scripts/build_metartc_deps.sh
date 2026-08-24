#!/usr/bin/env sh
set -eu

APP_ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
TOOLCHAIN_FILE=${TOOLCHAIN_FILE:-"$APP_ROOT/toolchain-mips.cmake"}
TOOLCHAIN_DIR=${TOOLCHAIN_DIR:-$(sed -n 's/^set(TOOLCHAIN_DIR "\(.*\)")$/\1/p' "$TOOLCHAIN_FILE")}
CROSS_PREFIX=${CROSS_PREFIX:-"$TOOLCHAIN_DIR/bin/mips-linux-gnu-"}
DEPS_ROOT=${DEPS_ROOT:-"$APP_ROOT/third_party/metartc-deps"}
SRC_ROOT="$DEPS_ROOT/src"
BUILD_ROOT="$DEPS_ROOT/build-mips"
INSTALL_ROOT="$DEPS_ROOT/install"
METARTC_ROOT=${METARTC_ROOT:-"$APP_ROOT/third_party/metaRTC"}
CMAKE=${CMAKE:-cmake}
MAKE=${MAKE:-make}
JOBS=${JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 2)}
MBEDTLS_REF=${MBEDTLS_REF:-v3.6.2}
LIBSRTP_REF=${LIBSRTP_REF:-v2.6.0}

mkdir -p "$SRC_ROOT" "$BUILD_ROOT" "$INSTALL_ROOT"

clone_source() {
    name=$1
    url=$2
    ref=$3
    dst="$SRC_ROOT/$name"
    if [ -d "$dst/.git" ]; then
        git -C "$dst" fetch --depth=1 origin "$ref"
        git -C "$dst" checkout -q FETCH_HEAD
    else
        git clone --depth=1 --branch "$ref" "$url" "$dst"
    fi
}

configure_cmake() {
    source_dir=$1
    build_dir=$2
    shift 2
    mkdir -p "$build_dir"
    (cd "$build_dir" && "$CMAKE" "$source_dir" "$@")
}

clone_source mbedtls https://github.com/Mbed-TLS/mbedtls.git "$MBEDTLS_REF"
git -C "$SRC_ROOT/mbedtls" submodule update --init --depth=1
MBEDTLS_CFLAGS="-DMBEDTLS_USER_CONFIG_FILE=\\\"$APP_ROOT/cmake/mbedtls_user_config.h\\\""
configure_cmake "$SRC_ROOT/mbedtls" "$BUILD_ROOT/mbedtls" \
    -DCMAKE_TOOLCHAIN_FILE="$TOOLCHAIN_FILE" \
    -DCMAKE_INSTALL_PREFIX="$INSTALL_ROOT" \
    -DCMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY \
    -DCMAKE_THREAD_LIBS_INIT=-lpthread \
    -DCMAKE_HAVE_THREADS_LIBRARY=1 \
    -DCMAKE_USE_PTHREADS_INIT=1 \
    -DTHREADS_PTHREAD_ARG=0 \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_C_FLAGS="$MBEDTLS_CFLAGS" \
    -DENABLE_TESTING=OFF \
    -DENABLE_PROGRAMS=OFF \
    -DUSE_SHARED_MBEDTLS_LIBRARY=OFF \
    -DUSE_STATIC_MBEDTLS_LIBRARY=ON
"$CMAKE" --build "$BUILD_ROOT/mbedtls" --target install -- -j"$JOBS"

clone_source libsrtp https://github.com/cisco/libsrtp.git "$LIBSRTP_REF"
LIBSRTP_BUILD="$BUILD_ROOT/libsrtp-autotools"
rm -rf "$LIBSRTP_BUILD"
mkdir -p "$LIBSRTP_BUILD"
(
    cd "$LIBSRTP_BUILD"
    CC="${CROSS_PREFIX}gcc" \
    AR="${CROSS_PREFIX}ar" \
    RANLIB="${CROSS_PREFIX}ranlib" \
    CFLAGS="-Os" \
    "$SRC_ROOT/libsrtp/configure" \
        --host=mips-linux-gnu \
        --prefix="$INSTALL_ROOT" \
        --disable-pcap
    "$MAKE" libsrtp2.a -j"$JOBS"
    "$MAKE" install
)

if [ -f "$METARTC_ROOT/include/yang_config.h" ]; then
    sed -i 's/^#define Yang_Enable_Datachannel .*/#define Yang_Enable_Datachannel 0/' "$METARTC_ROOT/include/yang_config.h"
    sed -i 's/^#define Yang_Enable_Openssl .*/#define Yang_Enable_Openssl 0/' "$METARTC_ROOT/include/yang_config.h"
fi

mkdir -p "$METARTC_ROOT/thirdparty/lib/mips"
cp -f "$INSTALL_ROOT/lib/libmbedtls.a" "$METARTC_ROOT/thirdparty/lib/mips/"
cp -f "$INSTALL_ROOT/lib/libmbedx509.a" "$METARTC_ROOT/thirdparty/lib/mips/"
cp -f "$INSTALL_ROOT/lib/libmbedcrypto.a" "$METARTC_ROOT/thirdparty/lib/mips/"
cp -f "$INSTALL_ROOT/lib/libsrtp2.a" "$METARTC_ROOT/thirdparty/lib/mips/libsrtp2_mbed.a"
cp -f "$INSTALL_ROOT/lib/libsrtp2.a" "$METARTC_ROOT/thirdparty/lib/mips/"

printf 'metaRTC deps installed to %s\n' "$INSTALL_ROOT"
printf 'metaRTC local config set to mbedTLS + libsrtp\n'
