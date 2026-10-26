#!/bin/sh
# 把改动同步到 TypixDeck 并在**板子上增量编译**。
#
# 为什么是板载编译而不是交叉编译:fcitx5 那个输入法后端要链设备上的 glib
# (libgio-2.0.so.0 / libglib-2.0.so.0),而 toolchain-aarch64-zig.cmake 用的是
# zig + musl 静态链接 —— zig 不能静态链 glibc(`-target aarch64-linux-gnu -static`
# 直接报 "libc of the specified target requires dynamic linking"),更链不了设备上
# 那份 glibc 编出来的 glib。设备自己有 gcc/cmake/pkg-config,原生编最省事也最稳。
#
# 第一次跑要把源码树传过去(约 250MB),之后 rsync 靠 size+mtime 快速跳过没变的文件,
# 增量编译通常只重编改过的 src/*.cpp。
#
# 认证:本脚本直接调 rsync/ssh,靠 ssh 自己的机制。用密码认证时在外面套一层:
#   SSHPW=... SSH_ASKPASS=/tmp/askpass.sh SSH_ASKPASS_REQUIRE=force setsid -w \
#     scripts/typix-build-device.sh
set -eu

PJ_HOST="${PJ_HOST:-ywz@192.168.50.130}"
PJ_SRC="${PJ_SRC:-$(cd "$(dirname "$0")/.." && pwd)}"
PJ_REMOTE="${PJ_REMOTE:-/home/ywz/build/pjournal-lvgl-typix}"
PJ_BUILD="${PJ_BUILD:-/home/ywz/build/pjournal-build}"
PJ_YONG_SRC="${PJ_YONG_SRC:-/home/ywz/yong}"
PJ_YONG_REMOTE="${PJ_YONG_REMOTE:-/home/ywz/yong-src}"
PJ_JOBS="${PJ_JOBS:-2}"
: "${PJ_SSH_OPTS:=-o PreferredAuthentications=password -o PubkeyAuthentication=no -o StrictHostKeyChecking=no}"

echo ">>> 同步源码 -> $PJ_HOST:$PJ_REMOTE"
ssh $PJ_SSH_OPTS "$PJ_HOST" "mkdir -p '$PJ_REMOTE' '$PJ_YONG_REMOTE'"
rsync -az --exclude=build-host --exclude=build-aarch64 --exclude=.git \
    -e "ssh $PJ_SSH_OPTS" "$PJ_SRC/" "$PJ_HOST:$PJ_REMOTE/"

# yong 的**源码**树。注意设备上的 /home/ywz/yong 是运行期的数据目录
# (mb/ normal.txt yong.ini bihua.bin),千万别往那传 —— 目标是 /home/ywz/yong-src。
# 传过一次之后基本不变;不想每次都扫就把 PJ_SYNC_YONG 设成 0。
if [ "${PJ_SYNC_YONG:-1}" = "1" ]; then
    echo ">>> 同步 yong 源码 -> $PJ_HOST:$PJ_YONG_REMOTE"
    rsync -az -e "ssh $PJ_SSH_OPTS" "$PJ_YONG_SRC/" "$PJ_HOST:$PJ_YONG_REMOTE/"
fi

echo ">>> 板载编译(-j$PJ_JOBS)"
# PJOURNAL_STATIC=OFF:动态链设备上的 libgio/libglib。走静态那支会套
# -Wl,--start-group + -static,在 glibc 目标上静态链 glib 会牵扯 dlopen/NSS,
# 没必要。板子只有 400MB 内存,app_ui.cpp 是 9k 行的 -O3,所以默认 -j2;
# 被 OOM 杀了就把 PJ_JOBS 降到 1。
ssh $PJ_SSH_OPTS "$PJ_HOST" "
    set -e
    [ -f '$PJ_BUILD/CMakeCache.txt' ] || cmake -S '$PJ_REMOTE' -B '$PJ_BUILD' \
        -DCMAKE_BUILD_TYPE=Release \
        -DPJOURNAL_TARGET_TYPIX=ON \
        -DPJOURNAL_STATIC=OFF \
        -DPJOURNAL_FCITX5=ON \
        -DPJOURNAL_YONG=ON \
        -DPJOURNAL_YONG_DIR='$PJ_YONG_REMOTE'
    cmake --build '$PJ_BUILD' -j$PJ_JOBS
"

echo ">>> 完成:$PJ_HOST:$PJ_BUILD/pjournal-lvgl"
echo "    部署前必须先停掉正在跑的 app(服务名是 launcher,里面跑的就是启动器/app),"
echo "    否则覆盖可执行文件报 ETXTBSY:"
echo "      ssh $PJ_HOST 'echo ywz | sudo -S -p \"\" sv stop launcher'"
echo "      ssh $PJ_HOST 'install -m 755 $PJ_BUILD/pjournal-lvgl /home/ywz/Apps/日记'"
echo "      ssh $PJ_HOST 'echo ywz | sudo -S -p \"\" sv start launcher'"
