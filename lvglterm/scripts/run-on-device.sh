#!/bin/sh
# 在设备上手工起一次 lvglterm、抓一帧截图看效果,完了把启动器收回来。
#
#   SSHPW=... ./scripts/run-on-device.sh        # 停启动器 → 起终端 → 截图
#   SSHPW=... ./scripts/run-on-device.sh stop   # 收工:杀掉终端,把启动器拉回来
#
# 停/起 runsv 服务要 root(`sv` 改的是 /run/runit/runsvdir/current/launcher,root
# 所有),所以 sudo 的密码从 LVGLTERM_ROOTPW 来;没给就退到 SSHPW(这台机器上两把
# 是同一个)。都没有就试 `sudo -n`,多半会失败并提示。
#
# 环境变量同 deploy.sh(host / apps / app 名 / ssh 命令)。
set -e

HOST=${LVGLTERM_HOST:-ywz@192.168.50.130}
APPS=${LVGLTERM_APPS:-/home/ywz/Apps}
APP_NAME=${LVGLTERM_APP_NAME:-终端}
SSH_CMD=${LVGLTERM_SSH:-ssh}
SCP_CMD=${LVGLTERM_SCP:-scp}
ROOTPW=${LVGLTERM_ROOTPW:-${SSHPW:-}}
WAIT=${LVGLTERM_WAIT:-3}
FB_W=${LVGLTERM_WIDTH:-1024}
FB_H=${LVGLTERM_HEIGHT:-768}
SHOT=${LVGLTERM_SHOT:-/tmp/lvglterm-frame.png}

run_root() {
    if [ -n "$ROOTPW" ]; then
        printf '%s\n' "$ROOTPW" | $SSH_CMD "$HOST" "sudo -S -p '' $1"
    else
        $SSH_CMD "$HOST" "sudo -n $1"
    fi
}

if [ "$1" = stop ]; then
    $SSH_CMD "$HOST" "p=\$(pidof '$APP_NAME' 2>/dev/null || true); [ -n \"\$p\" ] && kill \$p; true"
    sleep 1
    run_root "sv up launcher"
    echo "终端已退出,启动器已拉起"
    exit 0
fi

# fb0 和 VT7 同一时刻只能有一个进程用,所以先把启动器停掉(launcher 服务跑的就是它)。
run_root "sv down launcher"

# 必须脱离 ssh 的会话:ssh 一退,通道收到 SIGHUP 会把 app 一起带走。stdout/stderr
# 重定向到文件,顺带留个日志能看。
$SSH_CMD "$HOST" "setsid nohup '$APPS/$APP_NAME' >/tmp/lvglterm.log 2>&1 </dev/null & \
    sleep 0.3; echo 起来了"

sleep "$WAIT"

# 抓一帧:fb0 是 1024x768 RGB565(每像素 2 字节,所以一整屏 1572864 字节)。
$SSH_CMD "$HOST" "dd if=/dev/fb0 of=/tmp/frame.raw bs=1572864 count=1 2>/dev/null && ls -l /tmp/frame.raw"
$SCP_CMD -q "$HOST:/tmp/frame.raw" /tmp/frame.raw

if command -v ffmpeg >/dev/null 2>&1; then
    ffmpeg -y -loglevel error -f rawvideo -pix_fmt rgb565le -s "${FB_W}x${FB_H}" \
        -i /tmp/frame.raw "$SHOT"
    echo "截图:$SHOT"
else
    echo "没有 ffmpeg,原始帧留在 /tmp/frame.raw($FB_W x $FB_H, rgb565le)"
fi

echo "--- 设备上的日志 ---"
$SSH_CMD "$HOST" "cat /tmp/lvglterm.log 2>/dev/null || true"
echo "看完记得:SSHPW=... ./scripts/run-on-device.sh stop"
