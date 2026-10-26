#!/bin/sh
# 本机交叉编译 TypixDeck(aarch64/Void)的静态产物,再装到设备的 ~/Apps 下。
#
#   ./scripts/deploy.sh              # 编 + 装到 ~/Apps/音乐
#   ./scripts/deploy.sh build        # 只编
#   NETEASE_APP_NAME=音乐测试 ./scripts/deploy.sh
#
# 之前是 rsync 源码过去在板上编 —— 板子上编一次要八分钟(A53 + 400MB 内存),
# 本机 clang 交叉编一分钟。板上那条路留着当 fallback:直接在那台机器上
#   cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DNETEASE_STATIC=ON
# 就行(板载 gcc 静态链它自己的 glibc,不需要 sysroot)。
#
#   NETEASE_HOST=ywz@192.168.50.130
#   NETEASE_SYSROOT=/home/ywz/build/typix-aarch64-sysroot   # 见 scripts/sysroot-pull.sh
#   NETEASE_BUILD=/home/ywz/build/netease-music-aarch64
#   NETEASE_APPS=/home/ywz/Apps
#   NETEASE_SSH="ssh ..."    # 想加 ssh 参数(或套 SSH_ASKPASS)时用
set -e

HOST=${NETEASE_HOST:-ywz@192.168.50.130}
SYS=${NETEASE_SYSROOT:-/home/ywz/build/typix-aarch64-sysroot}
BUILD=${NETEASE_BUILD:-/home/ywz/build/netease-music-aarch64}
APPS=${NETEASE_APPS:-/home/ywz/Apps}
APP_NAME=${NETEASE_APP_NAME:-音乐}
SSH_CMD=${NETEASE_SSH:-ssh}

here=$(cd "$(dirname "$0")/.." && pwd)

[ -d "$SYS/usr/lib" ] || { echo "缺 sysroot:$SYS(先跑 scripts/sysroot-pull.sh)" >&2; exit 1; }

cmake -S "$here" -B "$BUILD" -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE="$here/cmake/aarch64-typix.cmake" \
    -DNETEASE_SYSROOT="$SYS" \
    -DCMAKE_BUILD_TYPE=Release
ninja -C "$BUILD"

[ "$1" = build ] && exit 0

# 启动器是「选中 app 就 execv」,没有后台进程守着,所以正常状态下跑着的是启动器
# 而不是本 app —— 直接覆盖没问题。真在 app 里的时候覆盖会 ETXTBSY,先退出来。
#
# 带 debug_info 有 17MB,strip 完 14MB。宿主的 strip 是 x86_64 的、不认 aarch64
# (也没装 llvm-strip),所以这一步放到设备上做 —— 多传 3MB,换来不依赖额外工具。
scp -q -S "$SSH_CMD" "$BUILD/netease-music" "$HOST:/tmp/netease-music.new"
$SSH_CMD "$HOST" "strip -o /tmp/netease-music.new.stripped /tmp/netease-music.new && \
    install -m 755 /tmp/netease-music.new.stripped '$APPS/$APP_NAME' && \
    rm -f /tmp/netease-music.new /tmp/netease-music.new.stripped && ls -l '$APPS/$APP_NAME'"
