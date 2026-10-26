#!/bin/sh
# 本机交叉编译 TypixDeck(aarch64/Void)的静态产物,再装到设备的 ~/Apps 下。
#
#   ./scripts/deploy.sh              # 编 + 装到 ~/Apps/文件
#   ./scripts/deploy.sh build        # 只编
#   FM_APP_NAME=文件测试 ./scripts/deploy.sh
#
#   FM_HOST=ywz@192.168.50.130
#   FM_SYSROOT=/home/ywz/build/typix-aarch64-sysroot   # 见 scripts/sysroot-pull.sh
#   FM_BUILD=/home/ywz/build/file-manager-aarch64
#   FM_APPS=/home/ywz/Apps
#   FM_SSH="ssh ..."    # 想加 ssh 参数(或套 SSH_ASKPASS)时用
set -e

HOST=${FM_HOST:-ywz@192.168.50.130}
SYS=${FM_SYSROOT:-/home/ywz/build/typix-aarch64-sysroot}
BUILD=${FM_BUILD:-/home/ywz/build/file-manager-aarch64}
APPS=${FM_APPS:-/home/ywz/Apps}
APP_NAME=${FM_APP_NAME:-文件}
SSH_CMD=${FM_SSH:-ssh}

here=$(cd "$(dirname "$0")/.." && pwd)

[ -d "$SYS/usr/lib" ] || { echo "缺 sysroot:$SYS(先跑 scripts/sysroot-pull.sh)" >&2; exit 1; }

cmake -S "$here" -B "$BUILD" -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE="$here/cmake/aarch64-typix.cmake" \
    -DFM_SYSROOT="$SYS" \
    -DCMAKE_BUILD_TYPE=Release
ninja -C "$BUILD"

[ "$1" = build ] && exit 0

# 启动器是「选中 app 就 execv」,没有后台进程守着,所以正常状态下跑着的是启动器
# 而不是本 app —— 直接覆盖没问题。真在 app 里的时候覆盖会 ETXTBSY,先退出来。
#
# 带 debug_info 的产物比 strip 后大好几 MB。宿主的 strip 是 x86_64 的、不认 aarch64
# (也没装 llvm-strip),所以这一步放到设备上做 —— 多传几 MB,换来不依赖额外工具。
scp -q -S "$SSH_CMD" "$BUILD/file-manager" "$HOST:/tmp/file-manager.new"
$SSH_CMD "$HOST" "strip -o /tmp/file-manager.new.stripped /tmp/file-manager.new && \
    install -m 755 /tmp/file-manager.new.stripped '$APPS/$APP_NAME' && \
    rm -f /tmp/file-manager.new /tmp/file-manager.new.stripped && ls -l '$APPS/$APP_NAME'"
