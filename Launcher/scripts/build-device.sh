#!/bin/sh
# 把 Launcher 同步到 TypixDeck 并**板子上增量编译**。
#
# 和 pjournal 选板载编译的理由一样(见 pjournal-lvgl-typix/scripts/typix-build-device.sh):
# 设备自己有 gcc/cmake,原生编最省事也最稳,而且 LVGL/FreeType/lv_conf.h 整棵共用,
# 不用操心工具链对不上。
#
# **本工程会自带编一份 LVGL + FreeType**:pjournal 那份编好的对象在它自己的 build
# 目录里,CMake 不跨工程共享,所以第一次 configure 之后头一遍编译在 CM0 上要
# 20~40 分钟(-j2)。之后改启动器自己的文件就是增量,几秒钟。
#
# 认证:本脚本直接调 rsync/ssh。用密码认证时在外面套一层:
#   SSHPW=... SSH_ASKPASS=/tmp/askpass.sh SSH_ASKPASS_REQUIRE=force setsid -w \
#     scripts/build-device.sh
set -eu

PJ_HOST="${PJ_HOST:-ywz@192.168.50.130}"
PJ_SRC="${PJ_SRC:-$(cd "$(dirname "$0")/.." && pwd)}"
PJ_REMOTE="${PJ_REMOTE:-/home/ywz/build/typix-launcher}"
PJ_BUILD="${PJ_BUILD:-/home/ywz/build/typix-launcher-build}"
# pjournal 的**源码树**(要它的 third_party/lvgl、third_party/freetype、lv_conf.h 和
# 那 8 个公用 .cpp)。这份由 pjournal 自己的构建脚本同步过去,这里只读不写。
PJ_PJOURNAL_REMOTE="${PJ_PJOURNAL_REMOTE:-/home/ywz/build/pjournal-lvgl-typix}"
PJ_JOBS="${PJ_JOBS:-2}"
: "${PJ_SSH_OPTS:=-o PreferredAuthentications=password -o PubkeyAuthentication=no -o StrictHostKeyChecking=no}"

echo ">>> 同步源码 -> $PJ_HOST:$PJ_REMOTE"
ssh $PJ_SSH_OPTS "$PJ_HOST" "mkdir -p '$PJ_REMOTE'"
# --no-times 是必须的:默认(-a 里的 -t)会把主机的 mtime 原样带过去,而 make 只看
# mtime —— 改完文件但主机 mtime 比设备上已有的 .o 还老(比如改完隔了一会儿才同步),
# make 就认为不用重编,静默地编出旧代码。--checksum 用内容而不是 mtime 判断"要不要传"。
#
# 但光靠这个还不够:内容已经一致的文件 rsync 会跳过,它的 mtime 停在某个旧值上,而那个
# 旧值可能比 .o 还老(make 照样跳过)。所以同步完把本工程自己的源文件 touch 一遍——
# 代价只是重编这 3 个文件(几秒),换来的是"同步过的一定被编进去"。
rsync -az --no-times --checksum --exclude=build-host --exclude=.git \
    -e "ssh $PJ_SSH_OPTS" "$PJ_SRC/" "$PJ_HOST:$PJ_REMOTE/"
ssh $PJ_SSH_OPTS "$PJ_HOST" \
    "find '$PJ_REMOTE/src' '$PJ_REMOTE/include' -type f \\( -name '*.cpp' -o -name '*.h' \\) -exec touch {} +"

echo ">>> 板载编译(-j$PJ_JOBS)"
# 板子只有 400MB 内存,编 LVGL/FreeType 时被 OOM 杀掉就把 PJ_JOBS 降到 1。
ssh $PJ_SSH_OPTS "$PJ_HOST" "
    set -e
    [ -f '$PJ_PJOURNAL_REMOTE/third_party/lvgl/lvgl.h' ] || {
        echo '缺少 pjournal 源码树:$PJ_PJOURNAL_REMOTE' >&2
        echo '先在 pjournal-lvgl-typix 里跑一次 scripts/typix-build-device.sh' >&2
        exit 1
    }
    [ -f '$PJ_BUILD/CMakeCache.txt' ] || cmake -S '$PJ_REMOTE' -B '$PJ_BUILD' \
        -DCMAKE_BUILD_TYPE=Release \
        -DPJOURNAL_SRC='$PJ_PJOURNAL_REMOTE'
    cmake --build '$PJ_BUILD' -j$PJ_JOBS
"

echo ">>> 完成:$PJ_HOST:$PJ_BUILD/typix-launcher"
echo "    部署前必须先停掉正在跑的服务(服务名是 launcher,里面跑的就是启动器),"
echo "    否则覆盖可执行文件报 ETXTBSY:"
echo "      ssh $PJ_HOST 'echo ywz | sudo -S -p \"\" sv stop launcher'"
echo "      ssh $PJ_HOST 'install -m 755 $PJ_BUILD/typix-launcher /home/ywz/Apps/launcher'"
echo "      ssh $PJ_HOST 'echo ywz | sudo -S -p \"\" sv start launcher'"
