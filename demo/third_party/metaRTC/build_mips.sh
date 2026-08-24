#!/bin/bash
# =============================================================================
# build_mips.sh
#
# 为 Ingenic T32/T33（MIPS32r2 XBurst，glibc 2.22）交叉编译：
#   1. libsrtp2（SRTP 加密，WebRTC 必需）
#   2. libmetartccore8（metaRTC 核心，ICE/DTLS/RTP）
#
# 前置条件：
#   - 工具链已在 TOOLCHAIN_DIR 指定路径
#   - 已有 openssl-mips-glibc（lib64/libssl.a + lib64/libcrypto.a）
#   - cmake >= 3.8，make，wget/curl
#
# 输出：
#   libs/metaRTC/thirdparty/lib/mips/libsrtp2.a
#   （libmetartccore8 由 CMakeLists.txt 直接从源码编译，无需额外步骤）
# =============================================================================
set -e

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJ_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"

TOOLCHAIN_DIR="/home/chunlin/sdk220/pc/toolchain/mips-gcc540-glibc222-r3.3.7.mxu2.cve2"
CC="${TOOLCHAIN_DIR}/bin/mips-linux-gnu-gcc"
AR="${TOOLCHAIN_DIR}/bin/mips-linux-gnu-ar"
RANLIB="${TOOLCHAIN_DIR}/bin/mips-linux-gnu-ranlib"
STRIP="${TOOLCHAIN_DIR}/bin/mips-linux-gnu-strip"

OPENSSL_DIR="/home/chunlin/sdk220/board/Ingenic-SDK-T32╱T33/resource/opensource_tools/wpa_and_hostpad/openssl/openssl-mips-glibc"
OUTPUT_DIR="${SCRIPT_DIR}/thirdparty/lib/mips"

MIPS_CFLAGS="-march=mips32r2 -O2 -ffunction-sections -fdata-sections"
SRTP2_VERSION="2.5.0"
SRTP2_URL="https://github.com/cisco/libsrtp/archive/v${SRTP2_VERSION}.tar.gz"
SRTP2_TAR="/tmp/libsrtp-${SRTP2_VERSION}.tar.gz"
SRTP2_SRC="/tmp/libsrtp-${SRTP2_VERSION}"
SRTP2_BUILD="/tmp/libsrtp-build-mips"

# ---- 检查工具链 ----
if [[ ! -x "${CC}" ]]; then
    echo "[ERROR] Cross compiler not found: ${CC}"
    exit 1
fi
echo "[INFO] Toolchain: ${CC}"
echo "[INFO] OpenSSL:   ${OPENSSL_DIR}"
echo "[INFO] Output:    ${OUTPUT_DIR}"
mkdir -p "${OUTPUT_DIR}"

# ============================================================
# 1. 下载并交叉编译 libsrtp2
# ============================================================
if [[ -f "${OUTPUT_DIR}/libsrtp2.a" ]]; then
    echo "[INFO] libsrtp2.a already built, skipping."
else
    echo "[INFO] === Building libsrtp2 ${SRTP2_VERSION} for MIPS32 ==="

    # 下载源码
    if [[ ! -f "${SRTP2_TAR}" ]]; then
        echo "[INFO] Downloading libsrtp ${SRTP2_VERSION}..."
        wget -q -O "${SRTP2_TAR}" "${SRTP2_URL}" || \
        curl -L -o "${SRTP2_TAR}" "${SRTP2_URL}"
    fi

    # 解压
    if [[ ! -d "${SRTP2_SRC}" ]]; then
        tar -xf "${SRTP2_TAR}" -C /tmp
        mv "/tmp/libsrtp-${SRTP2_VERSION}" "${SRTP2_SRC}" 2>/dev/null || true
    fi

    # autotools 交叉编译（跳过 CMake 版本限制）
    rm -rf "${SRTP2_BUILD}"
    mkdir -p "${SRTP2_BUILD}"
    cd "${SRTP2_BUILD}"

    # libsrtp2 需要先运行 autoconf/autoreconf
    cd "${SRTP2_SRC}"
    if [[ ! -f configure ]]; then
        autoreconf -fi 2>/dev/null || true
    fi

    CFLAGS="${MIPS_CFLAGS}" \
    CC="${CC}" AR="${AR}" RANLIB="${RANLIB}" \
    ./configure \
        --host=mips-linux-gnu \
        --build=x86_64-linux-gnu \
        --disable-pcap \
        --prefix="${SRTP2_BUILD}/install"

    make -j$(nproc) ARFLAGS=cr
    make install

    cp "${SRTP2_BUILD}/install/lib/libsrtp2.a" "${OUTPUT_DIR}/libsrtp2.a"
    echo "[OK] libsrtp2.a -> ${OUTPUT_DIR}/libsrtp2.a"
fi

# ============================================================
# 2. 说明：libmetartccore8 由 CMakeLists.txt 直接从源码编译
# ============================================================
echo ""
echo "[INFO] === libmetartccore8 build instructions ==="
echo ""
echo "  libmetartccore8 直接在 CMakeLists.txt 中从源码编译，无需额外步骤。"
echo "  运行 cmake + make 会自动编译："
echo ""
echo "  cd ${PROJ_ROOT}/build-mips"
echo "  cmake .. -DCMAKE_TOOLCHAIN_FILE=../toolchain-mips.cmake"
echo "  make -j\$(nproc)"
echo ""

# ============================================================
# 3. 验证输出
# ============================================================
echo "[INFO] === Build artifacts ==="
ls -lh "${OUTPUT_DIR}/"
echo ""
echo "[OK] MIPS dependencies ready."
echo "     Next: cd build-mips && cmake .. -DCMAKE_TOOLCHAIN_FILE=../toolchain-mips.cmake && make"
