#!/bin/sh
# 本机单元测试:用系统 g++ + ASan/UBSan 编,不碰设备、不碰交叉工具链。
# 用法:./tests/run.sh [测试名...](默认全跑;源码还没移植的自动跳过)
#
# 与上游 tests/run.sh 思路一致(干净、带 sanitizer),差别只在本工程的头文件在
# include/,上游在 src/,所以每个测试要额外编进来的 .cpp 写在对面的表里。
set -eu

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
root=$(cd "$here/.." && pwd)
CXX=${CXX:-c++}
# 公用层(evdev/控制台/声卡/字体)和 CMakeLists 用的是同一棵树。
pjournal=${PJOURNAL_SRC:-$root/../pjournal-lvgl-typix}
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT

sources_for() {
    case $1 in
        net) echo "$root/src/net.cpp" ;;
        subtitle) echo "$root/src/subtitles.cpp" ;;
        subtitle_stream) echo "$root/src/subtitles.cpp $root/src/subtitle_stream.cpp" ;;
        smb_options) echo "$root/src/net.cpp $root/src/smb.cpp" ;;
        player) echo "$root/src/player.cpp $pjournal/src/linux_audio.cpp" ;;
    esac
}

includes_for() {
    case $1 in
        player) echo "-I $pjournal/include" ;;
    esac
}

libs_for() {
    case $1 in
        net | smb_options) echo "-lssl -lcrypto -lz -lpthread" ;;
        player) echo "-lpthread" ;;
    esac
}

# httplib 会把 libstdc++ 的 <regex> 拉进来,GCC 15 在 -O1 + -Werror 下对它报
# maybe-uninitialized 误报(是系统头里的内联路径,不是我们的代码)。只对吃 httplib
# 的那几个测试关掉这一条,别的测试仍受 -Werror 全量约束。
#
# subtitles.cpp 是从上游逐字搬的紧凑写法(一行多语句),GCC 的
# -Wmisleading-indentation 会对它报几十条。这里只关这一条、只对带它的测试关 ——
# 本工程自己新写的代码仍然全量受约束。
cxxflags_for() {
    case $1 in
        net | smb_options) echo "-Wno-maybe-uninitialized" ;;
        subtitle | subtitle_stream) echo "-Wno-misleading-indentation" ;;
    esac
}

run_one() {
    name=$1
    echo "== $name"
    # shellcheck disable=SC2086
    $CXX -std=c++17 -Wall -Wextra -Werror -pedantic -O1 -g \
        $(cxxflags_for "$name") \
        -fsanitize=address,undefined,float-cast-overflow -fno-omit-frame-pointer \
        $(includes_for "$name") \
        -I "$root/include" -isystem "$root/third_party" \
        -DCPPHTTPLIB_OPENSSL_SUPPORT -DCPPHTTPLIB_ZLIB_SUPPORT \
        "$here/${name}_test.cpp" $(sources_for "$name") -o "$out/$name" $(libs_for "$name")
    ASAN_OPTIONS=detect_leaks=1 \
        UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
        "$out/$name"
}

if [ $# -gt 0 ]; then
    names=$*
else
    names="timeline y4m net subtitle subtitle_stream smb_options player"
fi

# player 冒烟要真起 ffmpeg,还得有共用层的 AlsaPcm(linux_audio.cpp)—— 本机少哪样就跳过。
can_run() {
    case $1 in
        player)
            [ -f "$pjournal/src/linux_audio.cpp" ] || return 1
            command -v ffmpeg >/dev/null 2>&1 || return 1
            command -v ffprobe >/dev/null 2>&1 || return 1
            ;;
    esac
    return 0
}

for name in $names; do
    if [ ! -f "$here/${name}_test.cpp" ]; then
        echo "-- skip $name(尚未移植)"
        continue
    fi
    if ! can_run "$name"; then
        echo "-- skip $name(本机缺 ffmpeg/ffprobe 或共用层源码)"
        continue
    fi
    run_one "$name"
done
