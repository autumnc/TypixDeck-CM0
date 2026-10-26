#pragma once

// 送到 app_handle_key() 的键值。低 7 位留给真正的 ASCII(可打印字符、Esc=27、
// Backspace=8、Enter=10、Tab=9),0x80 往上才是这台机器特有的功能键 —— 和
// linux/input.h 的 KEY_* 宏撞不上。
enum AppKey {
    KEY_NONE = 0,

    // 方向键区
    KEY_UP = 0x80,
    KEY_DOWN = 0x81,
    KEY_LEFT = 0x82,
    KEY_RIGHT = 0x83,

    // 组合键
    KEY_IME_TOGGLE = 0x84,   // Ctrl+Space
    KEY_CTRL_ENTER = 0x85,   // Ctrl+Enter
    KEY_LSHIFT_TAP = 0x8D,   // 单独轻点左 Shift = 确认
    KEY_HOME = 0x8E,         // Home / Ctrl+Home
    KEY_END = 0x8F,          // End / Ctrl+End

    // Shift + 方向键。阅读页的左右键是翻页,带了 Shift 才是「扩选一个字」,所以
    // 得是两组不同的键码,不能到了界面层再问「刚才按没按 Shift」。
    KEY_SHIFT_UP = 0x90,
    KEY_SHIFT_DOWN = 0x91,
    KEY_SHIFT_LEFT = 0x92,
    KEY_SHIFT_RIGHT = 0x93,

    // 翻页
    KEY_PAGE_UP = 0xA0,
    KEY_PAGE_DOWN = 0xA1,
    KEY_SEARCH = 0xA2,

    // 顶排方块键(走 Consumer Control 接口,固件里是 QMK 的 KC_VOLD/VOLU/BRIU/BRID)
    KEY_POWER = 0xA6,        // ✕ 长按 → 吞掉(电源菜单只在启动器里)
    KEY_QUIT = 0xA7,         // △ → 存进度并回启动器
    KEY_BRI_UP = 0xA8,       // ◯ → 背光 +。四个键就是背光,不再兼翻页
    KEY_BRI_DOWN = 0xA9,     // ⬠ → 背光 -
};
