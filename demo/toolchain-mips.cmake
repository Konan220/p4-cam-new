set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR mips)

set(TOOLCHAIN_DIR "/home/chunlin/sdk220/pc/toolchain/mips-gcc540-glibc222-r3.3.7.mxu2.cve2")

set(CMAKE_C_COMPILER "${TOOLCHAIN_DIR}/bin/mips-linux-gnu-gcc")
set(CMAKE_CXX_COMPILER "${TOOLCHAIN_DIR}/bin/mips-linux-gnu-g++")

set(CMAKE_FIND_ROOT_PATH "${TOOLCHAIN_DIR}/mips-linux-gnu/libc")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
