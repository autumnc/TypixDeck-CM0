#!/bin/sh
# 把 flomo 同步到 TypixDeck 并**板子上编译**,产物是一个静态 ELF。
#
# 和 Launcher/pjournal 选板载编译的理由一样:设备自己有 gcc/cmake,原生编最省事也最稳,
# 而且 LVGL/FreeType/lv_conf.h 整棵共用,不用操心工具链对不上。
#
# **本工程会自带编一份 LVGL + FreeType**:pjournal/Launcher 那份编好的对象在它们自己的
# build 目录里,CMake 不跨工程共享,所以第一次 configure 之后头一遍编译在 CM0 上要
# 20~40 分钟(-j2~-j3)。之后改 flomo 自己的文件就是增量,几秒钟。
#
# 认证:本脚本直接调 rsync/ssh。用密码认证时在外面套一层:
#   SSHPW=... SSH_ASKPASS=/tmp/askpass.sh SSH_ASKPASS_REQUIRE=force setsid -w \
#     scripts/build-device.sh
set -eu

FL_HOST="${FL_HOST:-ywz@192.168.50.130}"
FL_SRC="${FL_SRC:-$(cd "$(dirname "$0")/.." && pwd)}"
FL_REMOTE="${FL_REMOTE:-/home/ywz/build/flomo-typix}"
FL_BUILD="${FL_BUILD:-/home/ywz/build/flomo-typix-build}"
# pjournal 的**源码树**(要它的 third_party/lvgl、third_party/freetype、lv_conf.h 和
# 那批公用 .cpp)。这份由 pjournal 自己的构建脚本同步过去,这里只读不写。
FL_PJOURNAL_REMOTE="${FL_PJOURNAL_REMOTE:-/home/ywz/build/pjournal-lvgl-typix}"
FL_JOBS="${FL_JOBS:-2}"
: "${FL_SSH_OPTS:=-o PreferredAuthentications=password -o PubkeyAuthentication=no -o StrictHostKeyChecking=no}"

echo ">>> 同步源码 -> $FL_HOST:$FL_REMOTE"
ssh $FL_SSH_OPTS "$FL_HOST" "mkdir -p '$FL_REMOTE'"
# --no-times 是必须的:默认(-a 里的 -t)会把主机的 mtime 原样带过去,而 make 只看
# mtime —— 改完文件但主机 mtime 比设备上已有的 .o 还老(比如改完隔了一会儿才同步),
# make 就认为不用重编,静默地编出旧代码。--checksum 用内容而不是 mtime 判断"要不要传"。
#
# 但光靠这个还不够:内容已经一致的文件 rsync 会跳过,它的 mtime 停在某个旧值上,而那个
# 旧值可能比 .o 还老(make 照样跳过)。所以同步完把本工程自己的源文件 touch 一遍。
rsync -az --no-times --checksum --exclude=build --exclude=.git \
    -e "ssh $FL_SSH_OPTS" "$FL_SRC/" "$FL_HOST:$FL_REMOTE/"
ssh $FL_SSH_OPTS "$FL_HOST" \
    "find '$FL_REMOTE/src' '$FL_REMOTE/include' -type f \\( -name '*.cpp' -o -name '*.h' \\) -exec touch {} +"

echo ">>> 板载编译(-j$FL_JOBS)"
# 板子只有 400MB 内存,编 LVGL/FreeType 时被 OOM 杀掉就把 FL_JOBS 降到 1。
ssh $FL_SSH_OPTS "$FL_HOST" "
    set -e
    [ -f '$FL_PJOURNAL_REMOTE/third_party/lvgl/lvgl.h' ] || {
        echo '缺少 pjournal 源码树:$FL_PJOURNAL_REMOTE' >&2
        echo '先在 pjournal-lvgl-typix 里跑一次 scripts/typix-build-device.sh' >&2
        exit 1
    }
    [ -f '$FL_BUILD/CMakeCache.txt' ] || cmake -S '$FL_REMOTE' -B '$FL_BUILD' \
        -DCMAKE_BUILD_TYPE=Release \
        -DPJOURNAL_SRC='$FL_PJOURNAL_REMOTE'
    cmake --build '$FL_BUILD' -j$FL_JOBS
"

echo ">>> 完成:$FL_HOST:$FL_BUILD/flomo-notes"
echo "    部署前必须先停掉正在跑的 app(服务名是 launcher,里面跑的就是启动器/app),"
echo "    否则覆盖可执行文件报 ETXTBSY:"
echo "      ssh $FL_HOST 'echo ywz | sudo -S -p \"\" sv stop launcher'"
echo "      ssh $FL_HOST 'install -m 755 $FL_BUILD/flomo-notes /home/ywz/Apps/浮墨'"
echo "      ssh $FL_HOST 'echo ywz | sudo -S -p \"\" sv start launcher'"
