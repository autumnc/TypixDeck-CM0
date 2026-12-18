# TypixDeck(aarch64 / Void / glibc)的交叉编译工具链。
#
#   cmake -S . -B build-aarch64 -G Ninja \
#         -DCMAKE_TOOLCHAIN_FILE=cmake/aarch64-typix.cmake \
#         -DGTD_SYSROOT=/home/ywz/build/typix-aarch64-sysroot \
#         -DCMAKE_BUILD_TYPE=Release
#
# 与 lvgl_file_manager / neteasemusic / lvglterm 的 aarch64-typix.cmake 同源,只把前缀
# 换成 GTD。为什么用 clang 而不是 zig(zig 拒绝静态链 glibc)、sysroot 怎么拉、那几个坑
# 的来龙去脉,那几份注释里写过了,这里不重复。
#
# 只有交叉编走这条;主机自检(build-host)照旧用系统 gcc,不碰这个文件。

# 工具链文件会被 try_compile 的子工程再 include 一遍,而那一份拿不到命令行上的
# -DGTD_SYSROOT —— 所以既要落成 cache,又要声明成 try_compile 的平台变量,
# 让 CMake 把它转发进去。
set(GTD_SYSROOT "${GTD_SYSROOT}" CACHE PATH "aarch64 sysroot 路径")
if(NOT GTD_SYSROOT)
    message(FATAL_ERROR "需要 -DGTD_SYSROOT=<aarch64 sysroot 路径>")
endif()
set(CMAKE_TRY_COMPILE_PLATFORM_VARIABLES GTD_SYSROOT)

# 顺带把静态产物这条钉死(见下面 CMAKE_EXE_LINKER_FLAGS_INIT 的注释)。
set(GTD_STATIC OFF CACHE BOOL "" FORCE)

set(_triple aarch64-linux-gnu)
set(_cxxver 14.2.1)

set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR aarch64)

set(CMAKE_C_COMPILER clang)
set(CMAKE_CXX_COMPILER clang++)

set(CMAKE_SYSROOT ${GTD_SYSROOT})
set(CMAKE_FIND_ROOT_PATH ${GTD_SYSROOT})
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)

# pkg-config 得在 sysroot 里找 .pc,并且把 -I/-L 都加上 sysroot 前缀,
# 否则 GIO2_INCLUDE_DIRS 会是宿主的 /usr/include。
set(ENV{PKG_CONFIG_SYSROOT_DIR} ${GTD_SYSROOT})
set(ENV{PKG_CONFIG_LIBDIR} "${GTD_SYSROOT}/usr/lib/pkgconfig:${GTD_SYSROOT}/usr/share/pkgconfig")
set(ENV{PKG_CONFIG_PATH} "")

set(_common "--target=${_triple} --gcc-toolchain=${GTD_SYSROOT}/usr")
set(CMAKE_C_FLAGS_INIT "${_common}")
# LVGL 里有几个 .S(NEON/helium 混合),它们走的是 CMAKE_ASM_*。不给 ASM 也加上
# --target 的话汇编器按宿主 x86_64 出 .o,链接时就是
# "lv_blend_neon.S.o is incompatible with aarch64linux"。
set(CMAKE_ASM_FLAGS_INIT "${_common}")
# **-nostdinc++ 和那两条 -isystem 不能删**:宿主 GCC 15 的头 + 目标 GCC 14.2.1 的
# libstdc++.a = 编译过得去、跑起来内存损坏(见 armhf-sysroot-isystem-issue,同一个坑)。
set(CMAKE_CXX_FLAGS_INIT "${_common} -nostdinc++ \
-isystem ${GTD_SYSROOT}/usr/include/c++/${_cxxver} \
-isystem ${GTD_SYSROOT}/usr/include/c++/${_cxxver}/${_triple}")

# -static 放这儿而不是只靠 GTD_STATIC:CMake 探编译器 ABI 时那几次 try_compile 不经过
# 我们的 target,而 sysroot 里只有 .a(没 rsync .so),不静态就会
# "unable to find library -lstdc++ / -lgcc_s"。
# 输入法直连 librime(共享库),产物必须动态链接 —— 不再加 -static。
set(CMAKE_EXE_LINKER_FLAGS_INIT "-fuse-ld=lld")
