#!/bin/sh
# 本机交叉编译 TypixDeck(aarch64/Void)的静态产物,再装到设备的 ~/Apps 下。
#
#   ./scripts/deploy.sh              # 编 + 装到 ~/Apps/词典
#   ./scripts/deploy.sh build        # 只编
#   DICT_APP_NAME=词典测试 ./scripts/deploy.sh
#
# 板上编一次要八分钟(A53 + 400MB 内存),本机 clang 交叉编一分钟。
#
#   DICT_HOST=ywz@192.168.50.130
#   DICT_SYSROOT=/home/ywz/build/typix-aarch64-sysroot   # 见 reader 的 sysroot-pull.sh
#   DICT_BUILD=/home/ywz/build/typix-dict-aarch64
#   DICT_READER_TP=/home/ywz/typix/reader/third_party    # lvgl + freetype 从这儿拿
#   DICT_PJOURNAL_SRC=/home/ywz/typix/pjournal-lvgl-typix
#   DICT_APPS=/home/ywz/Apps
#   DICT_SSH="ssh ..."    # 想加 ssh 参数(或套 SSH_ASKPASS)时用
set -e

HOST=${DICT_HOST:-ywz@192.168.50.130}
SYS=${DICT_SYSROOT:-/home/ywz/build/typix-aarch64-sysroot}
# 默认编到 /tmp:源码盘不宽裕,带 debug_info 的产物有十几 MB。
BUILD=${DICT_BUILD:-/tmp/dict-aarch64}
APPS=${DICT_APPS:-/home/ywz/Apps}
APP_NAME=${DICT_APP_NAME:-词典}
SSH_CMD=${DICT_SSH:-ssh}

here=$(cd "$(dirname "$0")/.." && pwd)
RTP=${DICT_READER_TP:-$(cd "$here/../reader/third_party" && pwd)}
PJSRC=${DICT_PJOURNAL_SRC:-$(cd "$here/../pjournal-lvgl-typix" && pwd)}

[ -d "$SYS/usr/lib" ] || { echo "缺 sysroot:$SYS" >&2; exit 1; }
[ -f "$RTP/lvgl/lvgl.h" ] || { echo "reader 的第三方树里没有 lvgl:$RTP" >&2; exit 1; }
[ -f "$PJSRC/src/typix_ime.cpp" ] || { echo "缺 pjournal 源码树:$PJSRC" >&2; exit 1; }

cmake -S "$here" -B "$BUILD" -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE="$here/cmake/aarch64-typix.cmake" \
    -DDICT_SYSROOT="$SYS" \
    -DDICT_READER_TP="$RTP" \
    -DPJOURNAL_SRC="$PJSRC" \
    -DCMAKE_BUILD_TYPE=Release
ninja -C "$BUILD"

[ "$1" = build ] && exit 0

# 启动器是「选中 app 就 execv」,没有后台进程守着,所以正常状态下跑着的是启动器
# 而不是本 app —— 直接覆盖没问题。真在本 app 里的时候覆盖会 ETXTBSY,先按 ✕ 退出来。
#
# 带 debug_info 的产物十几 MB,strip 完小一半。宿主的 strip 是 x86_64 的、不认
# aarch64(也没装 llvm-strip),所以这一步放到设备上做。
scp -q -O -S "$SSH_CMD" "$BUILD/typix-dict" "$HOST:/tmp/typix-dict.new"
$SSH_CMD "$HOST" "strip -o /tmp/typix-dict.new.stripped /tmp/typix-dict.new && \
    install -m 755 /tmp/typix-dict.new.stripped '$APPS/$APP_NAME' && \
    rm -f /tmp/typix-dict.new /tmp/typix-dict.new.stripped && ls -l '$APPS/$APP_NAME'"
