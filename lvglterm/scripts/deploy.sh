#!/bin/sh
# 本机交叉编译 TypixDeck(aarch64/Void)的静态产物,再装到设备的 ~/Apps 下。
#
#   ./scripts/deploy.sh              # 编 + 装到 ~/Apps/终端
#   ./scripts/deploy.sh build        # 只编
#   LVGLTERM_APP_NAME=终端测试 ./scripts/deploy.sh
#
# 板子上编一次要八分钟(A53 + 400MB 内存),本机 clang 交叉编一分钟。板载那条路
# 留着当 fallback:直接在设备上
#   cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DLVGLTERM_STATIC=ON
# 就行(板载 gcc 静态链它自己的 glibc,不需要 sysroot)。
#
#   LVGLTERM_HOST=ywz@192.168.50.130
#   LVGLTERM_SYSROOT=/home/ywz/build/typix-aarch64-sysroot   # 见 scripts/sysroot-pull.sh
#   LVGLTERM_BUILD=/home/ywz/build/lvglterm-aarch64
#   LVGLTERM_APPS=/home/ywz/Apps
#   LVGLTERM_SSH="ssh ..."    # 想加 ssh 参数时用。要走密码就:
#                             #   SSHPW=... SSH_ASKPASS=/tmp/askpass.sh \
#                             #   SSH_ASKPASS_REQUIRE=force setsid ./scripts/deploy.sh
set -e

HOST=${LVGLTERM_HOST:-ywz@192.168.50.130}
SYS=${LVGLTERM_SYSROOT:-/home/ywz/build/typix-aarch64-sysroot}
BUILD=${LVGLTERM_BUILD:-/home/ywz/build/lvglterm-aarch64}
APPS=${LVGLTERM_APPS:-/home/ywz/Apps}
APP_NAME=${LVGLTERM_APP_NAME:-终端}
SSH_CMD=${LVGLTERM_SSH:-ssh}
SCP_CMD=${LVGLTERM_SCP:-scp}

here=$(cd "$(dirname "$0")/.." && pwd)

[ -d "$SYS/usr/lib" ] || { echo "缺 sysroot:$SYS(先跑 scripts/sysroot-pull.sh)" >&2; exit 1; }

cmake -S "$here" -B "$BUILD" -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE="$here/cmake/aarch64-typix.cmake" \
    -DLVGLTERM_SYSROOT="$SYS" \
    -DCMAKE_BUILD_TYPE=Release
ninja -C "$BUILD"

[ "$1" = build ] && exit 0

# 带 debug_info 有十几 MB,strip 完小一半。宿主的 strip 是 x86_64 的、不认 aarch64
# (也没装 llvm-strip),所以这一步放到设备上做 —— 多传几 MB,换来不依赖额外工具。
#
# 落地用「先写成 ~/Apps 里的隐藏名,再 mv 覆盖」而不是直接 install:install 往一个
# 正在运行的二进制上写会 ETXTBSY(`text file busy`),而 rename 只是换目录项,正在
# 跑的那个进程照旧用着老 inode。别用 pkill 绕 —— 用户在终端里敲东西的时候不该被
# 一脚踢回启动器,让老进程自然退出就行(下次启动才是新版本)。
scp -q "$BUILD/lvglterm" "$HOST:/tmp/lvglterm.new"
$SSH_CMD "$HOST" "strip -o /tmp/lvglterm.stripped /tmp/lvglterm.new && \
    install -m 755 /tmp/lvglterm.stripped '$APPS/.lvglterm.new' && \
    mv -f '$APPS/.lvglterm.new' '$APPS/$APP_NAME' && \
    rm -f /tmp/lvglterm.new /tmp/lvglterm.stripped && ls -l '$APPS/$APP_NAME'"

echo "装好了:$APPS/$APP_NAME(已经在跑的那个还是老版本,退一次再进就是新的)"
