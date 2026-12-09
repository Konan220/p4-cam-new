#!/usr/bin/env python3
"""把 esp_libsrtp 的 SRTP 数据面换成 P4 硬件 AES / SHA。

背景：esp_libsrtp（Cisco libsrtp 3.0 fork）默认编译软件实现
      aes_icm.c（AES-ICM）+ hmac.c/sha1.c（HMAC-SHA1），
      实测 SRTP protect ≈471µs/包，是 pc_send 的主要 CPU 来源。

本脚本做的三件事（幂等，可反复执行）：
  1. 把 aes_icm_hw.c / hmac_hw.c 复制到 managed_components 的 libsrtp 源码树；
  2. 把 CMakeLists 中编译的 aes_icm.c / hmac.c 换成对应 *_hw.c；
  3. 给 idf_component_register 补 REQUIRES mbedtls（esp_aes / PSA 头与实现）。

注意：
  - managed_components/ 在 .gitignore 中，重新解析依赖（删除目录 / 改 idf_component.yml）
    会把它恢复成官方版本，届时重新执行本脚本即可。
  - IDF 组件管理器默认只校验 .component_hash 文件、不校验目录内容，
    正常 idf.py build/reconfigure 不会覆盖本补丁。

用法：
  python3 tools/srtp_hw_patch/apply_srtp_hw_patch.py [--revert]

--revert：从 managed_components 中删除 *_hw.c 并把 CMakeLists 改回软件实现。
"""
from __future__ import annotations

import argparse
import shutil
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SRC_DIR = Path(__file__).resolve().parent
COMP = ROOT / "managed_components" / "espressif__esp_libsrtp"
CIPHER_DST = COMP / "libsrtp" / "crypto" / "cipher" / "aes_icm_hw.c"
HASH_DST = COMP / "libsrtp" / "crypto" / "hash" / "hmac_hw.c"
CMAKE = COMP / "CMakeLists.txt"

HW_AES_LINE = "libsrtp/crypto/cipher/aes_icm_hw.c"
SW_AES_LINE = "libsrtp/crypto/cipher/aes_icm.c"
HW_HMAC_LINE = "libsrtp/crypto/hash/hmac_hw.c"
SW_HMAC_LINE = "libsrtp/crypto/hash/hmac.c"
REGISTER_OLD = (
    "idf_component_register(SRCS ${SRTP_SRCS} "
    "INCLUDE_DIRS ${SRTP_INCLUDE_DIRS})"
)
REGISTER_NEW = (
    "idf_component_register(SRCS ${SRTP_SRCS} "
    "INCLUDE_DIRS ${SRTP_INCLUDE_DIRS} REQUIRES mbedtls)"
)


def patch_cmake(apply: bool) -> bool:
    text = CMAKE.read_text(encoding="utf-8")
    original = text
    if apply:
        text = text.replace(SW_AES_LINE, HW_AES_LINE)
        text = text.replace(SW_HMAC_LINE, HW_HMAC_LINE)
        text = text.replace(REGISTER_OLD, REGISTER_NEW)
        # 兼容已打过补丁但 REQUIRES 缺失的情况
        if "REQUIRES mbedtls" not in text:
            text = text.replace(
                "idf_component_register(SRCS ${SRTP_SRCS} "
                "INCLUDE_DIRS ${SRTP_INCLUDE_DIRS}",
                "idf_component_register(SRCS ${SRTP_SRCS} "
                "INCLUDE_DIRS ${SRTP_INCLUDE_DIRS} REQUIRES mbedtls",
            )
    else:
        text = text.replace(HW_AES_LINE, SW_AES_LINE)
        text = text.replace(HW_HMAC_LINE, SW_HMAC_LINE)
        text = text.replace(REGISTER_NEW, REGISTER_OLD)
    if text != original:
        CMAKE.write_text(text, encoding="utf-8")
        return True
    return False


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--revert", action="store_true", help="恢复软件 SRTP 实现")
    args = parser.parse_args()

    if not COMP.is_dir():
        print(f"[srtp-hw] 找不到 {COMP}（先执行 idf.py reconfigure 拉取依赖）",
              file=sys.stderr)
        return 1
    if not CMAKE.is_file():
        print(f"[srtp-hw] 找不到 {CMAKE}", file=sys.stderr)
        return 1

    if args.revert:
        patch_cmake(apply=False)
        for p in (CIPHER_DST, HASH_DST):
            if p.exists():
                p.unlink()
        print("[srtp-hw] 已恢复软件 SRTP 实现（aes_icm.c / hmac.c）")
        print("[srtp-hw] 记得 idf.py build 重新编译")
        return 0

    shutil.copyfile(SRC_DIR / "aes_icm_hw.c", CIPHER_DST)
    shutil.copyfile(SRC_DIR / "hmac_hw.c", HASH_DST)
    changed = patch_cmake(apply=True)

    print(f"[srtp-hw] 已注入: {CIPHER_DST.relative_to(ROOT)}")
    print(f"[srtp-hw] 已注入: {HASH_DST.relative_to(ROOT)}")
    print(f"[srtp-hw] CMakeLists {'已更新' if changed else '无变化（已是硬件实现）'}")
    print("[srtp-hw] 下一步: idf.py build 并烧录，观察 TX 30s 的 srtp= µs")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
