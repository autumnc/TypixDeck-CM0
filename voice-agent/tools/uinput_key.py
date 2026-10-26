#!/usr/bin/env python3
"""用 uinput 造一台虚拟键盘,注一次「按住空格」,用来脱手验证整条录音链路。

设备上没有 python-uinput,所以这里直接走 /dev/uinput 的 ioctl 和
struct input_event 的裸布局。常见说法是「/dev/uinput 是 666,不需要 root」,
但 TypixDeck 上它是 crw------- root root,不 sudo 直接 open 就是 Permission denied。
所以得这么跑:

    echo ywz | sudo -S -p "" python3 uinput_key.py press 2000

用法:
    uinput_key.py press <hold_ms> [pre_delay_s]
        # 建虚拟键盘 → 打印它的 event 节点 → 等 pre_delay_s 秒 → 按住空格
        # hold_ms → 松开 → 销毁

pre_delay_s(默认 1.5s)是给调用方留的窗口:节点名一打出来就得把
TYPIX_VOICE_DEVICE 指过去把 daemon 起好,晚了这一下就没人接。

    uinput_key.py watch
        # 只建设备并打印节点名,一直挂着不注键,直到 Ctrl-C

注意 press 是**自建自用**的:uinput 只能往自己那个 fd 写事件,没法往别人
建好的设备里注。所以别指望「watch 挂着 + 另起一个 press」能注到同一个
节点上 —— 那是两台不同的键盘,daemon 盯哪个都不对。
"""
import fcntl
import os
import struct
import sys
import time

UI_DEV_CREATE = 0x5501
UI_DEV_DESTROY = 0x5502
UI_DEV_SETUP = 0x405C5503
UI_SET_EVBIT = 0x40045564
UI_SET_KEYBIT = 0x40045565

EV_SYN, EV_KEY, EV_REP = 0x00, 0x01, 0x14
KEY_A, KEY_SPACE = 30, 57
UI_DEVICE_NAME = "va-test-kbd"

# struct input_event(64 位):tv_sec, tv_usec, type, code, value
INPUT_EVENT = struct.Struct("<qqHHi")


def emit(fd, ev_type, code, value):
    fd.write(INPUT_EVENT.pack(0, 0, ev_type, code, value))


def find_node():
    """按名字找刚建出来的 /dev/input/eventN。"""
    for _ in range(50):
        for name in os.listdir("/sys/class/input"):
            if not name.startswith("event"):
                continue
            try:
                with open(f"/sys/class/input/{name}/device/name") as f:
                    if f.read().strip() == UI_DEVICE_NAME:
                        return "/dev/input/" + name
            except OSError:
                continue
        time.sleep(0.1)
    return None


def create():
    fd = open("/dev/uinput", "wb", buffering=0)
    fcntl.ioctl(fd, UI_SET_EVBIT, EV_KEY)
    # EV_REP 也要用 UI_SET_EVBIT 开 —— uinput 没有单独的 UI_SET_REPBIT(102 那个是
    # UI_SET_RELBIT,给 EV_REL 轴用的,拿它开重复率只会换回一个 EINVAL)。
    # 就算内核不给自动重复,daemon 那边还有 poll 超时兜底,测得出结果。
    fcntl.ioctl(fd, UI_SET_EVBIT, EV_REP)
    # keywatch 认一台键盘要 KEY_SPACE + KEY_A 都在,少一个它就把这个节点跳过去
    for code in (KEY_A, KEY_SPACE):
        fcntl.ioctl(fd, UI_SET_KEYBIT, code)
    setup = struct.pack("<HHHH80sI", 0x03, 0x1234, 0x5678, 0x0001, UI_DEVICE_NAME.encode(), 0)
    fcntl.ioctl(fd, UI_DEV_SETUP, setup)
    fcntl.ioctl(fd, UI_DEV_CREATE)
    return fd


def main():
    mode = sys.argv[1] if len(sys.argv) > 1 else "press"
    hold_ms = int(sys.argv[2]) if len(sys.argv) > 2 else 2000
    pre_delay = float(sys.argv[3]) if len(sys.argv) > 3 else 1.5

    fd = create()
    node = find_node()
    if not node:
        print("设备建出来了但找不到 event 节点", file=sys.stderr)
        return 1
    print(node, flush=True)

    if mode == "watch":
        print("按住 Ctrl-C 结束(uinput 设备会一起销毁)", flush=True)
        try:
            while True:
                time.sleep(1)
        except KeyboardInterrupt:
            pass
    else:
        time.sleep(pre_delay)  # 给调用方把 daemon 指着这个节点起来的窗口
        emit(fd, EV_KEY, KEY_SPACE, 1)
        emit(fd, EV_SYN, 0, 0)
        time.sleep(hold_ms / 1000.0)
        emit(fd, EV_KEY, KEY_SPACE, 0)
        emit(fd, EV_SYN, 0, 0)
        time.sleep(0.5)

    fcntl.ioctl(fd, UI_DEV_DESTROY)
    fd.close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
