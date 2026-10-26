#!/bin/sh
# 本机交叉编译 TypixDeck(aarch64/Void)的静态产物,再装到设备的 ~/Apps 下。
#
#   ./scripts/deploy.sh              # 编 + 装到 ~/Apps/天气
#   ./scripts/deploy.sh build        # 只编
#   WEATHER_APP_NAME=天气测试 ./scripts/deploy.sh
#
# 板上编一次要八分钟(A53 + 400MB 内存),本机 clang 交叉编一分钟。
#
# 认证:本脚本直接调 ssh/scp。用密码认证时在外面套一层:
#   SSHPW=... SSH_ASKPASS=/tmp/askpass.sh SSH_ASKPASS_REQUIRE=force setsid -w \
#     scripts/deploy.sh
# 注意 SSH_ASKPASS_REQUIRE=force 是必须的 —— 否则 ssh 会去找 tty。
set -eu

HOST=${WEATHER_HOST:-ywz@192.168.50.130}
SYS=${WEATHER_SYSROOT:-/home/ywz/build/typix-aarch64-sysroot}
BUILD=${WEATHER_BUILD:-/tmp/weather-aarch64}
APPS=${WEATHER_APPS:-/home/ywz/Apps}
APP_NAME=${WEATHER_APP_NAME:-天气}
SSH_CMD=${WEATHER_SSH:-ssh}

here=$(cd "$(dirname "$0")/.." && pwd)

[ -d "$SYS/usr/lib" ] || { echo "缺 sysroot:$SYS" >&2; exit 1; }

cmake -S "$here" -B "$BUILD" -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE="$here/cmake/aarch64-typix.cmake" \
    -DWEATHER_SYSROOT="$SYS" \
    -DCMAKE_BUILD_TYPE=Release
ninja -C "$BUILD"

[ "${1:-}" = build ] && exit 0

# 启动器是「选中 app 就 execv」,正常状态下跑着的是启动器而不是本 app —— 直接覆盖
# 没问题。真在 app 里的时候覆盖会 ETXTBSY,得先退出来(按 ✕ 回启动器)。
#
# 宿主的 strip 认不出 aarch64(也没装 llvm-strip),所以这一步放到设备上做。
scp -q -S "$SSH_CMD" "$BUILD/typix-weather" "$HOST:/tmp/typix-weather.new"
$SSH_CMD "$HOST" "strip -o /tmp/typix-weather.new.s /tmp/typix-weather.new && \
    install -m 755 /tmp/typix-weather.new.s '$APPS/$APP_NAME' && \
    rm -f /tmp/typix-weather.new /tmp/typix-weather.new.s && \
    ls -l '$APPS/$APP_NAME'"
