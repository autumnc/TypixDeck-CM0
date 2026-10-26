#!/bin/sh
# 一次性安装 SMB 挂载助手 /usr/local/libexec/sbmmount(需要 root)。**在设备上跑**。
#
#   sudo ./install-smb-root.sh /path/to/sbmmount   # 装(或升级)
#   sudo ./install-smb-root.sh uninstall           # 卸(助手 + sudoers 一起撤)
#
# 为什么要个助手:挂 cifs 要 root,而 app 是普通用户跑的。sudoers 里只放行这一个二进
# 制,助手自己也只肯干一件事 —— 把一个 cifs 共享挂进某个用户家目录下的
# .typix-streamplayer/mnt/ 里(tools/sbmmount.c 里对挂载点做 realpath 校验、fstype 固定
# 成 cifs、flags 固定 NOSUID|NODEV|NOEXEC)。密码走 stdio 不走 argv,所以 ps 里看不到。
#
# 设备上已有同类的先例:/etc/sudoers.d/20-pjournal-power(关机 / 重启)。
set -eu

HELPER=/usr/local/libexec/sbmmount
SUDOERS=/etc/sudoers.d/30-typix-smb
TARGET_USER=${SMB_USER:-ywz}

if [ "$(id -u)" != 0 ]; then
    echo "要 root:sudo $0 $*" >&2
    exit 1
fi

if [ "${1:-}" = uninstall ]; then
    rm -f "$SUDOERS" "$HELPER"
    echo "已撤掉 $SUDOERS 和 $HELPER。"
    # 已经在挂着的共享不会因为删了助手就自己下来,顺手提醒一句。
    if grep -q ' cifs ' /proc/mounts 2>/dev/null; then
        echo "注意:现在还有 cifs 挂载挂着(见 /proc/mounts),先用 app 卸载或手动 umount。"
    fi
    exit 0
fi

BIN=${1:-}
if [ -z "$BIN" ]; then
    echo "用法:$0 <sbmmount 的路径>  |  $0 uninstall" >&2
    exit 1
fi
[ -f "$BIN" ] || { echo "找不到 $BIN" >&2; exit 1; }
[ -x "$BIN" ] || { echo "$BIN 没有可执行位。换个正常编出来的产物。" >&2; exit 1; }
id "$TARGET_USER" >/dev/null 2>&1 || { echo "没有这个用户:$TARGET_USER" >&2; exit 1; }

# 别把宿主的 x86_64 产物装上去了 —— 那种失败(exec format error)在设备上很难查。
# ELF 头 offset 18 是 e_machine 的低字节,aarch64 = 0xB7 = 183。
machine=$(od -An -tu1 -j18 -N1 "$BIN" | tr -d ' ')
if [ "$machine" != 183 ]; then
    echo "$BIN 不是 aarch64 ELF(e_machine=$machine,期望 183)。" >&2
    exit 1
fi

install -d -m 755 /usr/local/libexec
# 先落 .new 再 mv:升级时不会留下一个正被别的进程执行/读取的半截文件。
install -m 755 -o root -g root "$BIN" "$HELPER.new"
mv -f "$HELPER.new" "$HELPER"

# sudoers.d 会忽略带 '.' 的文件名,所以 $SUDOERS.new 这个中间态天然是「不生效」的。
tmp=$(mktemp)
printf '%s ALL=(root) NOPASSWD: %s\n' "$TARGET_USER" "$HELPER" > "$tmp"
chmod 440 "$tmp"
# 校验的是**这一份文件本身**,不是整棵树。全树 `visudo -c` 在这台设备上会挂:
# /etc/sudoers.d/10-wheel 是 0644,而 visudo 要求 sudoers.d 里的文件必须是 0440 ——
# 但 sudo 自己只拒绝 group/other **可写**的文件,0644 它照读不误(实测 `sudo -n` 能用)。
# 那是本来就有的状态,不该由这个脚本去管;我加的这份过不了单文件校验才是要拦的。
if ! visudo -c -f "$tmp" >/dev/null; then
    echo "sudoers 语法没通过,没装(临时文件留着给你看:$tmp)" >&2
    exit 1
fi
install -m 440 -o root -g root "$tmp" "$SUDOERS.new"
mv -f "$SUDOERS.new" "$SUDOERS"
rm -f "$tmp"

echo "装好了:"
echo "  $HELPER   ($(stat -c '%A %U:%G' "$HELPER"))"
echo "  $SUDOERS  ($(stat -c '%A %U:%G' "$SUDOERS"))  -> $TARGET_USER 免密"
echo
echo "自证一下(应该直接打用法、不问密码、也不真挂):"
echo "  sudo -n $HELPER; echo \"退出码 \$?\""
echo "注意:助手只是个执行者,能不能挂成还取决于内核有没有 cifs(`modprobe cifs` 试)。"
