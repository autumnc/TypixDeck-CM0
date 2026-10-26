# 用主机上的 zig 交叉编译 TypixDeck(CM0/aarch64),出**不带 fcitx5 后端**的静态可执行文件。
# zig 自带 libc/libc++/链接器,主机不用另外装 aarch64 交叉工具链。
#
#   cmake -S . -B build-typix -DCMAKE_TOOLCHAIN_FILE=toolchain-aarch64-zig.cmake \
#         -DPJOURNAL_TARGET_TYPIX=ON -DPJOURNAL_STATIC=ON \
#         -DPJOURNAL_FCITX5=OFF -DCMAKE_BUILD_TYPE=Release
#
# 注意:出给 TypixDeck 平时用的那份**不走这条路**。fcitx5 后端要链设备上的 glib,
# 而这里是 zig + musl 静态链接:zig 连 glibc 目标都不能静态链(直接报
# "libc of the specified target requires dynamic linking"),更链不了设备上那份由
# glibc 编出来的 glib。带 fcitx5 的产物是在板子上用设备自己的 gcc/cmake 原生编的
# (见 README「Build natively on the TypixDeck」)。这个工具链留着当
# 「不带 fcitx5 的静态备用版」——内置拼音和 yong 引擎自带数据,不受影响。
set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR aarch64)

set(_pj_zig_wrappers "${CMAKE_CURRENT_LIST_DIR}/toolchain")
set(CMAKE_C_COMPILER   "${_pj_zig_wrappers}/zig-aarch64-cc")
set(CMAKE_CXX_COMPILER "${_pj_zig_wrappers}/zig-aarch64-cxx")
set(CMAKE_AR           "${_pj_zig_wrappers}/zig-ar")
set(CMAKE_RANLIB       "${_pj_zig_wrappers}/zig-ranlib")

set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)

# CMake 3.27 起会用 -Wl,--dependency-file 记录链接依赖,zig 的 lld 看到直接把参数
# 拦下来报 "unsupported linker arg"。这只是影响增量重链的精度,关掉即可。
set(CMAKE_C_LINKER_DEPFILE_SUPPORTED FALSE)
set(CMAKE_CXX_LINKER_DEPFILE_SUPPORTED FALSE)

# 带完整调试信息的静态产物有 27MB,-s 让链接器直接出 5.6MB 的 stripped 版本。
set(CMAKE_EXE_LINKER_FLAGS_INIT "-s")
