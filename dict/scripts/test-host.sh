#!/bin/sh
# 主机侧验词典内核 —— 不用交叉编、不用上板。改解析代码时的快速反馈。
#
#   ./scripts/test-host.sh                     # 扫 ~/Dicts
#   ./scripts/test-host.sh /media/sf_share     # 扫指定目录(共享目录里的真词典)
set -e
here=$(cd "$(dirname "$0")/.." && pwd)
BUILD=${DICT_TEST_BUILD:-/tmp/dict-host-test}

cmake -S "$here" -B "$BUILD" -G Ninja -DDICT_BUILD_TESTS=ON -DCMAKE_BUILD_TYPE=Debug >/dev/null
cmake --build "$BUILD" --target dict_test
exec "$BUILD/dict_test" "$@"
