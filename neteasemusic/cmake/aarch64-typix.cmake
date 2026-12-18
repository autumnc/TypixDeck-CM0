# TypixDeck(aarch64 / Void / glibc)的交叉编译工具链。
#
#   cmake -S . -B build-aarch64 -G Ninja \
#         -DCMAKE_TOOLCHAIN_FILE=cmake/aarch64-typix.cmake \
#         -DNETEASE_SYSROOT=/home/ywz/build/typix-aarch64-sysroot \
#         -DCMAKE_BUILD_TYPE=Release -DNETEASE_STATIC=ON
#
# 为什么用 clang 而不是 zig:cpp 侧要静态链 glibc,而 zig 的
# `-target aarch64-linux-gnu -static` 直接拒绝 —— "libc of the specified target
# requires dynamic linking"。clang 没这个限制,只要 --sysroot 指到一份带 .a 的
# 目标 rootfs,就能像本地编一样出静态产物。
#
# sysroot 是从设备上拉下来的(scripts/sysroot-pull.sh):/usr/include 全量、
# /usr/lib/*.a、crt*.o、pkgconfig,以及 /usr/lib/gcc/<triple>/<ver> 里的 .a/.o/头。
#
# **-nostdinc++ 和那两条 -isystem 不能删**:宿主是 GCC 15,目标是 GCC 14.2.1 的
# libstdc++.a。让 clang 摸到宿主的 C++ 头就是「头/库版本错配」——编译过得去,
# 跑起来是内存损坏(见 armhf-sysroot-isystem-issue,同一个坑)。

# 工具链文件会被 try_compile 的子工程再 include 一遍,而那一份拿不到命令行上的
# -DNETEASE_SYSROOT —— 所以既要落成 cache,又要声明成 try_compile 的平台变量,
# 让 CMake 把它转发进去。
set(NETEASE_SYSROOT "${NETEASE_SYSROOT}" CACHE PATH "aarch64 sysroot 路径")
if(NOT NETEASE_SYSROOT)
    message(FATAL_ERROR "需要 -DNETEASE_SYSROOT=<aarch64 sysroot 路径>")
endif()
set(CMAKE_TRY_COMPILE_PLATFORM_VARIABLES NETEASE_SYSROOT)

set(_triple aarch64-linux-gnu)
set(_cxxver 14.2.1)

set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR aarch64)

set(CMAKE_C_COMPILER clang)
set(CMAKE_CXX_COMPILER clang++)

set(CMAKE_SYSROOT ${NETEASE_SYSROOT})
set(CMAKE_FIND_ROOT_PATH ${NETEASE_SYSROOT})
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)

# pkg-config 得在 sysroot 里找 .pc,并且把 -I/-L 都加上 sysroot 前缀,
# 否则 GIO2_INCLUDE_DIRS 会是宿主的 /usr/include。
set(ENV{PKG_CONFIG_SYSROOT_DIR} ${NETEASE_SYSROOT})
set(ENV{PKG_CONFIG_LIBDIR} "${NETEASE_SYSROOT}/usr/lib/pkgconfig:${NETEASE_SYSROOT}/usr/share/pkgconfig")
set(ENV{PKG_CONFIG_PATH} "")

set(_common "--target=${_triple} --gcc-toolchain=${NETEASE_SYSROOT}/usr")
set(CMAKE_C_FLAGS_INIT "${_common}")
# LVGL 里有几个 .S(NEON/helium 混合),它们走的是 CMAKE_ASM_*。不给 ASM 也加上
# --target 的话汇编器按宿主 x86_64 出 .o,链接时就是
# "lv_blend_neon.S.o is incompatible with aarch64linux"。
set(CMAKE_ASM_FLAGS_INIT "${_common}")
set(CMAKE_CXX_FLAGS_INIT "${_common} -nostdinc++ \
-isystem ${NETEASE_SYSROOT}/usr/include/c++/${_cxxver} \
-isystem ${NETEASE_SYSROOT}/usr/include/c++/${_cxxver}/${_triple}")

# lld 认 --sysroot,链接脚本(libm.a 就是一条 GROUP(/usr/lib64/libm-2.41.a ...))
# 里的绝对路径也能落到 sysroot 里。
#
# -static 放在这里而不是只靠 NETEASE_STATIC:CMake 探编译器 ABI 时那几次
# try_compile 不经过我们的 target,而 sysroot 里只有 .a(没 rsync .so),不静态
# 就会 "unable to find library -lstdc++ / -lgcc_s"。cross 工具链本来就只为出静态
# 产物,索性把 NETEASE_STATIC 一起钉死,免得两条路各说各话。
set(NETEASE_STATIC OFF CACHE BOOL "" FORCE)
# 输入法直连 librime(共享库),产物必须动态链接 —— 不再加 -static。
set(CMAKE_EXE_LINKER_FLAGS_INIT "-fuse-ld=lld")
