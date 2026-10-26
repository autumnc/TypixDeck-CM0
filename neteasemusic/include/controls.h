#pragma once

// 和 Go 版 controls.go 的 action 枚举一一对应。
enum class Action {
    None = 0,
    Up,
    Down,
    Left,
    Right,
    OK,
    Back,
    Search,
    Help,
    VolumeDown,
    VolumeUp,
    Add,
    Play,
    Download,
    Clear,
    Rune,
};

// 键 → 动作。ch 只在 Rune 时有意义(已经带上 Shift 的大小写)。
struct KeyAction {
    Action action = Action::None;
    int ch = 0;
};

KeyAction action_for_key(int key);

// 上下移动选中项,到底了绕回另一头。count <= 0 返回 -1。
int move_selection(int current, int count, int delta);
// 把选中项夹进 [0, count-1];count == 0 返回 -1。
int clamp_selection(int selected, int count);
