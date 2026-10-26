#!/usr/bin/env python3
"""用 uinput 造一台虚拟键盘,按顺序点几下,把界面导航到要看的那一页。

和 uinput_key.py 同一套路(裸 /dev/uinput ioctl + struct input_event),只是把「按住空格」
换成「敲一串按键」。

要说一句:这条路的文档里常见「/dev/uinput 是 666,不用 root」,在 TypixDeck 上不成立 ——
设备上它是 crw------- root root,不 sudo 直接 open 就是 Permission denied。所以得这么跑:

    echo ywz | sudo -S -p "" python3 uinput_seq.py ENTER DOWN

按键能到启动器,是因为内核的 VT 键盘处理器会认任何带键盘能力的 input 设备 —— 包括
uinput 新造出来的这台。启动器的主输入走的就是 VT 控制台那条路。

用法:
    uinput_seq.py ENTER RIGHT DOWN DOWN ...
    uinput_seq.py --delay 0.25 ENTER DOWN
"""
import fcntl
import struct
import sys
import time

UI_DEV_CREATE = 0x5501
UI_DEV_DESTROY = 0x5502
UI_DEV_SETUP = 0x405C5503
UI_SET_EVBIT = 0x40045564
UI_SET_KEYBIT = 0x40045565

EV_SYN, EV_KEY = 0x00, 0x01
UI_DEVICE_NAME = "va-seq-kbd"

INPUT_EVENT = struct.Struct("<qqHHi")

KEYS = {
    "ENTER": 28, "ESC": 1, "SPACE": 57, "TAB": 15,
    "LEFT": 105, "RIGHT": 106, "UP": 103, "DOWN": 108,
    "BRIGHT_UP": 225, "BRIGHT_DOWN": 224,   # 顶排 ◯/⬠ 的 Consumer 码
    "BACK": 115, "POWER": 114,              # 顶排 ✕ / △
}

# 单字符也认。界面里方向键还有 h/j/k/l 这套别名,而字母是普通字节,走 VT 那条路比
# 方向键的 ESC 序列稳 —— 方向键得靠 console 线程把 ESC [ C 拼起来,注入的键不一定
# 会让内核吐出那个序列(实测 RIGHT 纹丝不动,ENTER 却好好的)。字母的 input 码分
# 三段排,不能按字母顺序等差推,照抄键盘表的原值。
KEYS.update({
    'q': 16, 'w': 17, 'e': 18, 'r': 19, 't': 20, 'y': 21, 'u': 22, 'i': 23, 'o': 24, 'p': 25,
    'a': 30, 's': 31, 'd': 32, 'f': 33, 'g': 34, 'h': 35, 'j': 36, 'k': 37, 'l': 38,
    'z': 44, 'x': 45, 'c': 46, 'v': 47, 'b': 48, 'n': 49, 'm': 50,
})

# 除了要按的键,还得把一批「键盘该有的」keybit 打开 —— 少太多的话内核可能不把这台
# 设备当键盘接给 VT。注意内核是按 keybit 过滤的:没开的 keybit,注进去的码会被丢掉、
# 界面那边纹丝不动。ESC(1)因此也得列进来,不然 Esc 永远按不出去。
EXTRA_BITS = [1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20,
              21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36, 37,
              38, 39, 40, 41, 42, 43, 44, 45, 46, 47, 48, 49, 50, 51, 52, 53, 54,
              55, 56, 57, 103, 105, 106, 108, 114, 115, 224, 225]


def emit(fd, ev_type, code, value):
    fd.write(INPUT_EVENT.pack(0, 0, ev_type, code, value))


def create():
    fd = open("/dev/uinput", "wb", buffering=0)
    fcntl.ioctl(fd, UI_SET_EVBIT, EV_KEY)
    for code in EXTRA_BITS:
        fcntl.ioctl(fd, UI_SET_KEYBIT, code)
    setup = struct.pack("<HHHH80sI", 0x03, 0x1234, 0x5678, 0x0001,
                        UI_DEVICE_NAME.encode(), 0)
    fcntl.ioctl(fd, UI_DEV_SETUP, setup)
    fcntl.ioctl(fd, UI_DEV_CREATE)
    return fd


def main():
    args = sys.argv[1:]
    delay = 0.25
    if len(args) >= 2 and args[0] == "--delay":
        delay = float(args[1])
        args = args[2:]
    if not args:
        print("用法: uinput_seq.py [--delay S] KEY [KEY ...]", file=sys.stderr)
        print("可用: " + " ".join(sorted(KEYS)), file=sys.stderr)
        return 2
    def resolve(name):
        if name in KEYS:          # 单字符走原样小写
            return name
        if name.upper() in KEYS:  # 具名键不分大小写
            return name.upper()
        return None

    for name in args:
        if resolve(name) is None:
            print("不认识的键: " + name, file=sys.stderr)
            return 2

    fd = create()
    time.sleep(0.4)   # 等内核把设备挂上 VT 处理器
    try:
        for name in args:
            code = KEYS[resolve(name)]
            emit(fd, EV_KEY, code, 1)
            emit(fd, EV_SYN, 0, 0)
            time.sleep(0.08)
            emit(fd, EV_KEY, code, 0)
            emit(fd, EV_SYN, 0, 0)
            print("按了 " + name, flush=True)
            time.sleep(delay)
    finally:
        time.sleep(0.2)
        fcntl.ioctl(fd, UI_DEV_DESTROY)
        fd.close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
