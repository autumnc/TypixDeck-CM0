#!/bin/sh
# 把 voice-agent 同步到 TypixDeck 并**板子上增量编译**。
#
# 和别的工程一样选板载编译:设备自己有 gcc/cmake,而这份还要从 pjournal 源码树里取
# linux_audio.cpp(那棵树是 pjournal 自己的构建脚本同步过去的),交叉工具链反而多一层
# 对不上的风险。这个工程不开屏幕,没有 LVGL/FreeType,所以首编是**秒级**,不是几十分钟。
#
# 认证:本脚本直接调 rsync/ssh。用密码认证时在外面套一层:
#   SSHPW=... SSH_ASKPASS=/tmp/askpass.sh SSH_ASKPASS_REQUIRE=force setsid -w \
#     scripts/build-device.sh
set -eu

VA_HOST="${VA_HOST:-ywz@192.168.50.130}"
VA_SRC="${VA_SRC:-$(cd "$(dirname "$0")/.." && pwd)}"
VA_REMOTE="${VA_REMOTE:-/home/ywz/build/voice-agent}"
VA_BUILD="${VA_BUILD:-/home/ywz/build/voice-agent-build}"
# pjournal 源码树。只读它的 include/linux_audio.h 和 src/linux_audio.cpp ——
# 由 pjournal 自己的 scripts/typix-build-device.sh 负责同步。
VA_PJOURNAL_REMOTE="${VA_PJOURNAL_REMOTE:-/home/ywz/build/pjournal-lvgl-typix}"
VA_JOBS="${VA_JOBS:-2}"
: "${VA_SSH_OPTS:=-o PreferredAuthentications=password -o PubkeyAuthentication=no -o StrictHostKeyChecking=no}"

echo ">>> 同步源码 -> $VA_HOST:$VA_REMOTE"
ssh $VA_SSH_OPTS "$VA_HOST" "mkdir -p '$VA_REMOTE'"
# --no-times + --checksum 的理由见 Launcher 的 build-device.sh:make 只看 mtime,
# 把主机 mtime 原样带过去会让它静默地编出旧代码。
rsync -az --no-times --checksum --exclude=build-host --exclude=compile_commands.json \
    --exclude=.git -e "ssh $VA_SSH_OPTS" "$VA_SRC/" "$VA_HOST:$VA_REMOTE/"
ssh $VA_SSH_OPTS "$VA_HOST" \
    "find '$VA_REMOTE/src' '$VA_REMOTE/include' -type f \\( -name '*.cpp' -o -name '*.h' \\) -exec touch {} +"

echo ">>> 板载编译(-j$VA_JOBS)"
ssh $VA_SSH_OPTS "$VA_HOST" "
    set -e
    [ -f '$VA_PJOURNAL_REMOTE/src/linux_audio.cpp' ] || {
        echo '缺少 pjournal 源码树:$VA_PJOURNAL_REMOTE' >&2
        echo '先在 pjournal-lvgl-typix 里跑一次 scripts/typix-build-device.sh' >&2
        exit 1
    }
    [ -f '$VA_BUILD/CMakeCache.txt' ] || cmake -S '$VA_REMOTE' -B '$VA_BUILD' \
        -DCMAKE_BUILD_TYPE=Release \
        -DPJOURNAL_SRC='$VA_PJOURNAL_REMOTE'
    cmake --build '$VA_BUILD' -j$VA_JOBS
"

echo ">>> 完成:$VA_HOST:$VA_BUILD/typix-voice-agent"
echo
echo "它**不是**一个 app:千万不能装进 ~/Apps,否则启动器会把它当一个图标列出来,"
echo "选中就 exec 成它、启动器就没了。装到自己的目录里:"
echo "  ssh $VA_HOST 'install -D -m 755 $VA_BUILD/typix-voice-agent ~/.typix-voice/bin/typix-voice-agent'"
