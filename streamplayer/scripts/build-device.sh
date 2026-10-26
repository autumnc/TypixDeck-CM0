#!/bin/sh
# 把 视频(streamplayer)同步到 TypixDeck 并**板子上增量编译**。
#
# 主路是主机交叉编(scripts/deploy.sh,~1 分钟)。这条板载路是 fallback:交叉工具链
# 或 sysroot 出问题时用,设备自带 gcc/cmake,原生编最省事也最稳,LVGL/FreeType/
# lv_conf.h 整棵共用,不用操心工具链对不上。
#
# **第一次 configure 之后头一遍编译很慢**:本工程会自带编一份 LVGL + FreeType
# (pjournal 那份编好的对象在它自己的 build 目录里,CMake 不跨工程共享),CM0 上
# -j2 要 20~40 分钟。之后改本工程自己的文件就是增量,几秒钟。
#
# 认证:本脚本直接调 rsync/ssh。用密码认证时在外面套一层:
#   SSHPW=... SSH_ASKPASS=/tmp/askpass.sh SSH_ASKPASS_REQUIRE=force setsid -w \
#     scripts/build-device.sh
set -eu

PJ_HOST="${PJ_HOST:-ywz@192.168.50.130}"
PJ_SRC="${PJ_SRC:-$(cd "$(dirname "$0")/.." && pwd)}"
PJ_REMOTE="${PJ_REMOTE:-/home/ywz/build/typix-streamplayer}"
PJ_BUILD="${PJ_BUILD:-/home/ywz/build/typix-streamplayer-device-build}"
# pjournal 的**源码树**(要它的 third_party/lvgl、third_party/freetype、lv_conf.h 和
# 那些公用 .cpp)。这份由 pjournal 自己的构建脚本同步过去,这里只读不写。
PJ_PJOURNAL_REMOTE="${PJ_PJOURNAL_REMOTE:-/home/ywz/build/pjournal-lvgl-typix}"
PJ_JOBS="${PJ_JOBS:-2}"
PJ_APP_NAME="${PJ_APP_NAME:-视频}"
: "${PJ_SSH_OPTS:=-o PreferredAuthentications=password -o PubkeyAuthentication=no -o StrictHostKeyChecking=no}"

echo ">>> 同步源码 -> $PJ_HOST:$PJ_REMOTE"
ssh $PJ_SSH_OPTS "$PJ_HOST" "mkdir -p '$PJ_REMOTE'"
# --no-times 是必须的:默认(-a 里的 -t)会把主机的 mtime 原样带过去,而 make 只看
# mtime —— 改完文件但主机 mtime 比设备上已有的 .o 还老,make 就认为不用重编,
# 静默地编出旧代码。--checksum 用内容而不是 mtime 判断"要不要传"。
#
# 但光靠这个还不够:内容已经一致的文件 rsync 会跳过,它的 mtime 停在某个旧值上,而那个
# 旧值可能比 .o 还老(make 照样跳过)。所以同步完把本工程自己的源文件 touch 一遍 ——
# 代价只是重编这几个文件(几秒),换来的是"同步过的一定被编进去"。
rsync -az --no-times --checksum --exclude=build-host --exclude=.git \
    -e "ssh $PJ_SSH_OPTS" "$PJ_SRC/" "$PJ_HOST:$PJ_REMOTE/"
ssh $PJ_SSH_OPTS "$PJ_HOST" \
    "find '$PJ_REMOTE/src' '$PJ_REMOTE/include' '$PJ_REMOTE/tools' -type f \
        \\( -name '*.cpp' -o -name '*.c' -o -name '*.h' \\) -exec touch {} +"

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

echo ">>> 完成:$PJ_HOST:$PJ_BUILD/typix-streamplayer"
echo "    部署(叶子 app,不是常驻服务,直接装即可;若它正在跑要先退到启动器):"
echo "      ssh $PJ_HOST 'install -m 755 $PJ_BUILD/typix-streamplayer \"/home/ywz/Apps/$PJ_APP_NAME\"'"
echo "    SMB 助手是另一个产物,要 root 单独装(只需要装一次):"
echo "      sudo ./scripts/install-smb-root.sh <sbmmount 的路径>(见文件头)"
