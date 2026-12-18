#pragma once

enum AppKey {
    KEY_NONE = 0,
    KEY_UP = 0x80,
    KEY_DOWN = 0x81,
    KEY_LEFT = 0x82,
    KEY_RIGHT = 0x83,
    KEY_IME_TOGGLE = 0x84,
    KEY_CTRL_ENTER = 0x85,
    KEY_SHIFT_UP = 0x86,
    KEY_SHIFT_DOWN = 0x87,
    KEY_SHIFT_LEFT = 0x88,
    KEY_SHIFT_RIGHT = 0x89,
    KEY_CTRL_I = 0x8A,
    KEY_FULLWIDTH_TOGGLE = 0x8B,
    KEY_TRAD_TOGGLE = 0x8C,
    KEY_LSHIFT_TAP = 0x8D,
    KEY_HOME = 0x8E,
    KEY_END = 0x8F,
    KEY_FILE_BASE = 0x90,
    KEY_UNORDERED_LIST = 0x9A, // Ctrl+-:下一行插入无序列表
    KEY_ORDERED_LIST = 0x9B,   // Ctrl+0:插入有序列表
    KEY_PAGE_UP = 0xA0,
    KEY_PAGE_DOWN = 0xA1,
    KEY_SEARCH = 0xA2,
    KEY_HELP = 0xA3,
    KEY_REDO = 0xA4,
    KEY_IM_SWITCH = 0xA5,
    KEY_POWER = 0xA6,
    KEY_BACKLIGHT_UP = 0xA7,
    KEY_BACKLIGHT_DOWN = 0xA8,
    KEY_BACK_TO_LAUNCHER = 0xA9,
    KEY_VOLUME_UP = 0xAA,
    KEY_VOLUME_DOWN = 0xAB,
    // 只有启动器认:顶排 △ 长按,重扫 ~/Apps
    KEY_REFRESH = 0xAC,
    // 修饰键"单击"(按下后没按别的键就抬起)。输入法用它触发字母选字。
    KEY_MOD_TAP_LCTRL = 0xB0,
    KEY_MOD_TAP_LGUI = 0xB1,
    KEY_MOD_TAP_LALT = 0xB2,
    KEY_MOD_TAP_RALT = 0xB3,
    KEY_MOD_TAP_RGUI = 0xB4,
    KEY_MOD_TAP_RCTRL = 0xB5,
    // 从 pjournal-lvgl 移植的功能键。源项目用 0xA6-0xAD,这里已被电源/音量/返回启动器
    // 占用,改用 0xAD-0xAF、0xB6+ 这些空闲段。本机没有 Win 键,KEY_WIN_V 由 Alt+V 触发。
    KEY_WIN_V = 0xAD,      // Alt+V:打开剪贴板历史
    KEY_CTRL_J = 0xAE,     // Ctrl+J:AI 聊天新建会话
    KEY_CTRL_H = 0xAF,     // Ctrl+H:显示/隐藏 AI 会话列表
    KEY_ALT_W = 0xB6,      // Alt+W:模板日记里获取天气
    KEY_MD_TOGGLE = 0xB7,  // Ctrl+M:开关 Markdown 实时渲染
    KEY_TOC = 0xB8,        // Alt+O:大纲目录(TOC)
    // 再往下也只在这个空闲段里排:上游 078a2e1 的键码同样撞了本机已占用的 0xA6-0xAD。
    KEY_F11 = 0xB9,           // F11:WiFi 电源快捷开关
    KEY_ALT_I = 0xBA,         // Alt+I:打开灵感面板
    KEY_ALT_Z = 0xBB,         // Alt+Z:折叠/展开当前标题
    KEY_INLINE_CODE = 0xBC,   // Ctrl+@:选中文字代码化
    KEY_STRIKE = 0xBD,        // Ctrl+^:选中文字加删除线
    KEY_HEADING_BASE = 0xC0,  // Ctrl+1..6:当前行设为 1..6 级标题
};
