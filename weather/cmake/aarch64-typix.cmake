# TypixDeck(aarch64 / Void / glibc)的交叉编译工具链。
#
#   cmake -S . -B build-aarch64 -G Ninja \
#         -DCMAKE_TOOLCHAIN_FILE=cmake/aarch64-typix.cmake \
#         -DWEATHER_SYSROOT=/home/ywz/build/typix-aarch64-sysroot \
#         -DCMAKE_BUILD_TYPE=Release
#
# 为什么用 clang 而不是 zig:cpp 侧要静态链 glibc,而 zig 的
# `-target aarch64-linux-gnu -static` 直接拒绝 —— "libc of the specified target
# requires dynamic linking"。clang 没这个限制,只要 --sysroot 指到一份带 .a 的
# 目标 rootfs,就能像本地编一样出静态产物。
#
# sysroot 从设备上拉(scripts/sysroot-pull.sh 在 reader 仓库里,别的项目照抄):
# /usr/include 全量、/usr/lib/*.a、crt*.o、pkgconfig,以及 /usr/lib/gcc/<triple>/<ver>
# 里的 .a/.o/头。**设备升级 glibc/glib/openssl 之后必须重拉**。
#
# **-nostdinc++ 和那两条 -isystem 不能删**:宿主是 GCC 15,目标是 GCC 14.2.1 的
# libstdc++.a。让 clang 摸到宿主的 C++ 头就是「头/库版本错配」——编译过得去,
# 跑起来是内存损坏(见 armhf-sysroot-isystem-issue,同一个坑)。

# 工具链文件会被 try_compile 的子工程再 include 一遍,而那一份拿不到命令行上的
# -DWEATHER_SYSROOT —— 所以既要落成 cache,又要声明成 try_compile 的平台变量。
set(WEATHER_SYSROOT "${WEATHER_SYSROOT}" CACHE PATH "aarch64 sysroot 路径")
if(NOT WEATHER_SYSROOT)
    message(FATAL_ERROR "需要 -DWEATHER_SYSROOT=<aarch64 sysroot 路径>")
endif()
set(CMAKE_TRY_COMPILE_PLATFORM_VARIABLES WEATHER_SYSROOT)

set(_triple aarch64-linux-gnu)
set(_cxxver 14.2.1)

set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR aarch64)

set(CMAKE_C_COMPILER clang)
set(CMAKE_CXX_COMPILER clang++)

set(CMAKE_SYSROOT ${WEATHER_SYSROOT})
set(CMAKE_FIND_ROOT_PATH ${WEATHER_SYSROOT})
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)

# pkg-config 得在 sysroot 里找 .pc,并且把 -I/-L 都加上 sysroot 前缀。
set(ENV{PKG_CONFIG_SYSROOT_DIR} ${WEATHER_SYSROOT})
set(ENV{PKG_CONFIG_LIBDIR} "${WEATHER_SYSROOT}/usr/lib/pkgconfig:${WEATHER_SYSROOT}/usr/share/pkgconfig")
set(ENV{PKG_CONFIG_PATH} "")

set(_common "--target=${_triple} --gcc-toolchain=${WEATHER_SYSROOT}/usr")
set(CMAKE_C_FLAGS_INIT "${_common}")
# LVGL 里有几个 .S(NEON/helium 混合),它们走 CMAKE_ASM_*。不给 ASM 也加 --target
# 的话汇编器按宿主 x86_64 出 .o,链接时报 "incompatible with aarch64linux"。
set(CMAKE_ASM_FLAGS_INIT "${_common}")
set(CMAKE_CXX_FLAGS_INIT "${_common} -nostdinc++ \
-isystem ${WEATHER_SYSROOT}/usr/include/c++/${_cxxver} \
-isystem ${WEATHER_SYSROOT}/usr/include/c++/${_cxxver}/${_triple}")

# lld 认 --sysroot,链接脚本(libm.a 就是一条 GROUP(/usr/lib64/libm-2.41.a ...))
# 里的绝对路径也能落到 sysroot 里。
#
# -static 放在这里而不是只靠 WEATHER_STATIC:CMake 探编译器 ABI 时那几次
# try_compile 不经过我们的 target,而 sysroot 里只有 .a,不静态就会
# "unable to find library -lstdc++ / -lgcc_s"。
set(WEATHER_STATIC ON CACHE BOOL "" FORCE)
set(CMAKE_EXE_LINKER_FLAGS_INIT "-fuse-ld=lld -static -static-libgcc -static-libstdc++")
