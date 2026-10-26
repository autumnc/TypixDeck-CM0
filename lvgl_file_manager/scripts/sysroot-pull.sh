#!/bin/sh
# 从 TypixDeck 拉一份 aarch64 sysroot 到本机,给 cmake/aarch64-typix.cmake 用。
#
#   FM_HOST=ywz@192.168.50.130
#   FM_SYSROOT=/home/ywz/build/typix-aarch64-sysroot
#   FM_SSH="ssh ..."   # 想加 ssh 参数(或套 SSH_ASKPASS)时用
#
# 静态归档是版本相关的:设备上升级了 glibc / glib / openssl / libjpeg 之后必须重跑一遍,
# 否则链出来的是「头文件和库对不上」的产物。
set -e

HOST=${FM_HOST:-ywz@192.168.50.130}
SYS=${FM_SYSROOT:-/home/ywz/build/typix-aarch64-sysroot}
SSH_CMD=${FM_SSH:-ssh}
GCCDIR=usr/lib/gcc/aarch64-linux-gnu/14.2.1

mkdir -p "$SYS/usr/include" "$SYS/usr/lib" "$SYS/usr/share/pkgconfig" "$SYS/$GCCDIR"

rsync -a -e "$SSH_CMD" "$HOST:/usr/include/" "$SYS/usr/include/"
rsync -a -e "$SSH_CMD" "$HOST:/usr/lib/*.a" "$SYS/usr/lib/"
rsync -a -e "$SSH_CMD" "$HOST:/usr/lib/*.o" "$SYS/usr/lib/"
rsync -a -e "$SSH_CMD" "$HOST:/usr/lib/glib-2.0/" "$SYS/usr/lib/glib-2.0/"
rsync -a -e "$SSH_CMD" "$HOST:/usr/lib/pkgconfig/" "$SYS/usr/lib/pkgconfig/"
rsync -a -e "$SSH_CMD" "$HOST:/usr/share/pkgconfig/" "$SYS/usr/share/pkgconfig/"

# gcc 目录里只要 .a/.o/头;cc1/cc1plus/collect2 这些是编译器本体(几十 MB),不拉。
rsync -a -e "$SSH_CMD" \
    --exclude=cc1 --exclude=cc1plus --exclude=collect2 --exclude=gnat1 \
    --exclude=install-tools/ --exclude=ada_target_properties --exclude=g++-mapper-server \
    --exclude=liblto_plugin.so --exclude='*.so' \
    "$HOST:/$GCCDIR/" "$SYS/$GCCDIR/"

# 设备上 /usr/lib64 就是 lib 的软链;clang 找库会翻这两个路径。
ln -sfn usr/lib "$SYS/lib"
ln -sfn lib "$SYS/usr/lib64"

# glibc 的 libm.a 是一条 GROUP(/usr/lib64/libm-2.41.a ...) 链接脚本,里面的绝对
# 路径会落到宿主(或干脆找不到)。静态链接用不到 libmvec,直接换成真归档最省事。
cp "$SYS/usr/lib/libm-2.41.a" "$SYS/usr/lib/libm.a"

# 图片解码库是否齐了要显式看一眼:libjpeg-turbo-devel / giflib-devel 没装的话
# 这里不会报错,要到链接期才炸。
for a in libjpeg.a libpng.a libgif.a; do
    [ -f "$SYS/usr/lib/$a" ] || echo "警告:$SYS/usr/lib/$a 不存在(设备上装 devel 包后重跑本脚本)" >&2
done

echo "sysroot -> $SYS"
