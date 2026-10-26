#!/bin/sh
# 改排版或存储时的快速反馈(不用交叉编、不用上板):
#
#   1. 跑 FreeInkBook 自带的那套测试 —— fixtures 会现打成 epub;
#   2. 用同一批 fixtures 跑我们自己的引擎适配层测试。
#
#   ./scripts/test-host.sh
set -e
here=$(cd "$(dirname "$0")/.." && pwd)
cd "$here"

echo "== FreeInkBook 上游测试 =="
sh third_party/book/test/host/run.sh

BUILD=${READER_TEST_BUILD:-/tmp/reader-host-test}
FIXTURES=${TMPDIR:-/tmp}/freeinkbook-tests/fixtures

echo
echo "== 引擎适配层测试 =="
cmake -S "$here" -B "$BUILD" -G Ninja -DREADER_BUILD_TESTS=ON \
    -DCMAKE_BUILD_TYPE=Debug >/dev/null
cmake --build "$BUILD" --target engine_test
"$BUILD/engine_test" "$FIXTURES"
