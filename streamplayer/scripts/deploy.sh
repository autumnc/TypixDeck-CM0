#!/bin/sh
# 本机交叉编译 TypixDeck(aarch64/Void)的静态产物,再装到设备的 ~/Apps 下。
#
#   ./scripts/deploy.sh              # 编 + 装到 ~/Apps/视频
#   ./scripts/deploy.sh build        # 只编
#   STREAMPLAYER_APP_NAME=视频测试 ./scripts/deploy.sh
#
# 与 GTD/scripts/deploy.sh 同源。板上编译那条路(scripts/build-device.sh)留着当 fallback。
#
#   STREAMPLAYER_HOST=ywz@192.168.50.130
#   STREAMPLAYER_SYSROOT=/home/ywz/build/typix-aarch64-sysroot   # 见 sysroot-pull.sh
#   STREAMPLAYER_BUILD=/home/ywz/build/typix-streamplayer-aarch64
#   STREAMPLAYER_PJOURNAL_SRC=/home/ywz/typix/pjournal-lvgl-typix
#   STREAMPLAYER_APPS=/home/ywz/Apps
#   STREAMPLAYER_SSH="ssh ..."    # 想加 ssh 参数(或套 SSH_ASKPASS)时用
set -e

HOST=${STREAMPLAYER_HOST:-ywz@192.168.50.130}
SYS=${STREAMPLAYER_SYSROOT:-/home/ywz/build/typix-aarch64-sysroot}
BUILD=${STREAMPLAYER_BUILD:-/home/ywz/build/typix-streamplayer-aarch64}
APPS=${STREAMPLAYER_APPS:-/home/ywz/Apps}
APP_NAME=${STREAMPLAYER_APP_NAME:-视频}
SSH_CMD=${STREAMPLAYER_SSH:-ssh}

here=$(cd "$(dirname "$0")/.." && pwd)
PJSRC=${STREAMPLAYER_PJOURNAL_SRC:-$(cd "$here/../pjournal-lvgl-typix" && pwd)}

[ -d "$SYS/usr/lib" ] || { echo "缺 sysroot:$SYS(先跑 scripts/sysroot-pull.sh)" >&2; exit 1; }
[ -f "$PJSRC/third_party/lvgl/lvgl.h" ] || { echo "缺 pjournal 源码树:$PJSRC" >&2; exit 1; }

cmake -S "$here" -B "$BUILD" -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE="$here/cmake/aarch64-typix.cmake" \
    -DSTREAMPLAYER_SYSROOT="$SYS" \
    -DPJOURNAL_SRC="$PJSRC" \
    -DCMAKE_BUILD_TYPE=Release
ninja -C "$BUILD"

[ "$1" = build ] && exit 0

# 启动器是「选中 app 就 execv」,没有后台进程守着,所以正常状态下跑着的是启动器而不是
# 本 app —— 直接覆盖没问题。真在本 app 里的时候覆盖会 ETXTBSY,先按 ✕ 退回启动器。
#
# 宿主的 strip 是 x86_64 的、不认 aarch64(也没装 llvm-strip),所以这一步放到设备上做。
scp -q -S "$SSH_CMD" "$BUILD/typix-streamplayer" "$HOST:/tmp/typix-streamplayer.new"
$SSH_CMD "$HOST" "strip -o /tmp/typix-streamplayer.new.stripped /tmp/typix-streamplayer.new && \
    install -m 755 /tmp/typix-streamplayer.new.stripped '$APPS/$APP_NAME' && \
    rm -f /tmp/typix-streamplayer.new /tmp/typix-streamplayer.new.stripped && ls -l '$APPS/$APP_NAME'"
