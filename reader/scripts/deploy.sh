#!/bin/sh
# 本机交叉编译 TypixDeck(aarch64/Void)的静态产物,再装到设备的 ~/Apps 下。
#
#   ./scripts/deploy.sh              # 编 + 装到 ~/Apps/阅读
#   ./scripts/deploy.sh build        # 只编
#   READER_APP_NAME=阅读测试 ./scripts/deploy.sh
#
# 板上编一次要八分钟(A53 + 400MB 内存),本机 clang 交叉编一分钟。板上那条路留着
# 当 fallback:直接在那台机器上
#   cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DREADER_STATIC=ON
# 就行(板载 gcc 静态链它自己的 glibc,不需要 sysroot)。
#
#   READER_HOST=ywz@192.168.50.130
#   READER_SYSROOT=/home/ywz/build/typix-aarch64-sysroot
#   READER_BUILD=/tmp/reader-aarch64
#   READER_APPS=/home/ywz/Apps
#   READER_SSH="ssh ..."    # 想加 ssh 参数(或套 SSH_ASKPASS)时用
set -e

HOST=${READER_HOST:-ywz@192.168.50.130}
SYS=${READER_SYSROOT:-/home/ywz/build/typix-aarch64-sysroot}
# 默认编到 /tmp:源码盘快满了,产物 (含 debug_info 有十几 MB) 不该再往里压。
BUILD=${READER_BUILD:-/tmp/reader-aarch64}
APPS=${READER_APPS:-/home/ywz/Apps}
APP_NAME=${READER_APP_NAME:-阅读}
SSH_CMD=${READER_SSH:-ssh}

here=$(cd "$(dirname "$0")/.." && pwd)

[ -d "$SYS/usr/lib" ] || { echo "缺 sysroot:$SYS" >&2; exit 1; }

cmake -S "$here" -B "$BUILD" -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE="$here/cmake/aarch64-typix.cmake" \
    -DREADER_SYSROOT="$SYS" \
    -DCMAKE_BUILD_TYPE=Release
ninja -C "$BUILD"

[ "$1" = build ] && exit 0

# 启动器是「选中 app 就 execv」,没有后台进程守着,所以正常状态下跑着的是启动器
# 而不是本 app —— 直接覆盖没问题。真在 app 里的时候覆盖会 ETXTBSY,先退出来。
#
# 带 debug_info 的产物十几 MB,strip 完小一半。宿主的 strip 是 x86_64 的、不认
# aarch64(也没装 llvm-strip),所以这一步放到设备上做。
scp -q -S "$SSH_CMD" "$BUILD/typix-reader" "$HOST:/tmp/typix-reader.new"
$SSH_CMD "$HOST" "strip -o /tmp/typix-reader.new.stripped /tmp/typix-reader.new && \
    install -m 755 /tmp/typix-reader.new.stripped '$APPS/$APP_NAME' && \
    rm -f /tmp/typix-reader.new /tmp/typix-reader.new.stripped && ls -l '$APPS/$APP_NAME'"
