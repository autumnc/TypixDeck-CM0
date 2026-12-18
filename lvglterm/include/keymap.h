#pragma once

// evdev 键码 → 终端字节。
//
// 键值分几段流动,顺序是固定的(见 main.cpp 的按键处理):
//
//   1. 0x01-0x7f  字节。输入法(translate_app_key)看得懂这些,终端也直接写进 pty。
//   2. AppKey     pjournal 的键码(方向键、翻页、IME 开关…)。输入法认,终端翻译成
//                 VT 序列。用这套是因为 fcitx5_ime.cpp 的 translate_app_key 认的就是它。
//   3. >= 0x100   终端专用(F 键、回看、退出、背光)。**必须落在 AppKey 之外**,
//                 这样 translate_app_key 会返回 sym=0,handle_key 直接返回 false,
//                 这些键就落到终端,不会被输入法截胡。
//   4. kKeyHoldBase  长按补出来的符号(kKeyHoldBase + 符号字节)。绕开输入法直接进 pty。
//
// 换句话说:输入法先挑,它不要的才轮到终端。

#include <string>

namespace term {

// pjournal 的 AppKey(../pjournal-lvgl-typix/include/key_codes.h)里跨文件用的那几个。
// **值必须和那个头逐字一致** —— fcitx5_ime.cpp 的 translate_app_key 认的就是这些数。
// 另写一份而不是 #include:那个头里的 KEY_UP / KEY_HOME / KEY_END 会被
// <linux/input-event-codes.h> 的同名宏盖掉(宏是文本替换,`return KEY_UP` 会悄悄变成
// evdev 的 103)。pjournal 自己的 linux_input.cpp 也是这么绕的。
enum : int {
    kAppKeyUp = 0x80,
    kAppKeyDown = 0x81,
    kAppKeyLeft = 0x82,
    kAppKeyRight = 0x83,
    kAppKeyImeToggle = 0x84,       // Ctrl+Space
    kAppKeyCtrlEnter = 0x85,       // Ctrl+M / Ctrl+Enter
    kAppKeyHelp = 0xA3,            // Ctrl+Shift+/
    kAppKeyFullwidthToggle = 0x8B, // Shift+空格
    kAppKeyTradToggle = 0x8C,      // Ctrl+Shift+F
    kAppKeyLShiftTap = 0x8D,       // 单独轻点左 Shift(输入法开着时切中英)
    kAppKeyImSwitch = 0xA5,        // Ctrl + 轻点左 Shift:切 rime 方案
};

enum : int {
    kKeyF1 = 0x100,
    kKeyF2,
    kKeyF3,
    kKeyF4,
    kKeyF5,
    kKeyF6,
    kKeyF7,
    kKeyF8,
    kKeyF9,
    kKeyF10,
    kKeyF11,
    kKeyF12,
    kKeyInsert,

    // 回看。xterm 的习惯是 Shift+PgUp/PgDn,这里把 Shift+方向键也接上,
    // 因为这块键盘上翻页键是 Fn 组合,方向键更好按。
    kKeyScrollLineUp,
    kKeyScrollLineDown,
    kKeyScrollPageUp,
    kKeyScrollPageDown,
    kKeyScrollTop,     // Shift+Home
    kKeyScrollBottom,  // Shift+End

    // 顶排四颗 Consumer 键(固件里是 KC_VOLU/VOLD/BRIU/BRID)
    kKeyQuit,           // ✕
    kKeyBacklightUp,    // ◯
    kKeyBacklightDown,  // ⬠
    // △(KEY_VOLUMEDOWN)短按是 Esc(直接返回 27,不走这里);长按由 input.cpp 认出来
    // 发这个码 —— 判定要跨按下/自动重复/抬起三件事,keymap 这边的 translate() 只看得见
    // 按下,做不了。
    kKeySettings,       // △ 长按:进设置界面

    // kKeyAltBase + 一个字节 = Alt 组合(写进 pty 时前面加 ESC)。
    kKeyAltBase = 0x200,

    // kKeyHoldBase + 一个符号 = 长按补出来的符号(见 hold_symbol)。
    // 收到它的一侧要先用 0x7f 抹掉按下时已经打出去的那个字符,再补上符号。
    // 单独占一段而不是直接发那个符号字节,是为了让 main.cpp 能在输入法开着时
    // 把整条丢掉 —— 那种情况下按下的字母进了 rime 的组字串,终端里根本没有可抹的字符。
    kKeyHoldBase = 0x300,
};

// evdev 键码 + 修饰键 → 逻辑键。
//   0            这个键不管(纯修饰键、没映射的键)
//   0x01..0x7f   字节
//   AppKey       见 pjournal/include/key_codes.h
//   >= 0x100     上面的终端专用码
int translate(int code, bool shift, bool ctrl, bool alt);

// 逻辑键 → 写进 pty 的字节。空串 = 这个键不进 shell(退出/背光/回看)。
// app_cursor_keys 是 DECCKM(CSI ? 1 h):开着时方向键用 SS3 形式(\033OA)。
std::string bytes_for(int key, bool app_cursor_keys);

// 长按要变成的符号。键盘固件 [_SYM] 层的对应表(见 TypixDeck-keyboard-firmware
// 的 keymaps/default/keymap.c),这边要照抄一份才能把长按补成符号。0 = 这个键
// 长按就是普通的自动连发。
int hold_symbol(int code);

// 键按下时打出去的那个字符 —— 判定成长按之后要先用退格把它抹掉。
// 只有 hold_symbol() 非 0 的键(也就是字母)有;其余返回 0。
int base_char(int code);

// 回看键 → 要滚多少行(正值 = 往更早看)。不是回看键返回 0。
// 到头的两头用一个大数表示,set_view_offset() 自己会夹。
int scroll_lines(int key, int rows);

}  // namespace term
