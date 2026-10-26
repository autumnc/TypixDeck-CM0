#include "controls.h"

#include "key_codes.h"

KeyAction action_for_key(int key) {
    switch(key) {
    case KEY_UP: return {Action::Up, 0};
    case KEY_DOWN: return {Action::Down, 0};
    case KEY_LEFT: return {Action::Left, 0};
    case KEY_RIGHT: return {Action::Right, 0};
    // 轻点左 Shift 当确认键用 —— 拇指不用离开方向键区去够 Enter。
    case '\n':
    case KEY_LSHIFT_TAP: return {Action::OK, 0};
    case 27: return {Action::Back, 0};
    case KEY_SEARCH:
    case '/': return {Action::Search, 0};
    case KEY_HELP:
    case '?': return {Action::Help, 0};
    case KEY_PAGE_DOWN: return {Action::VolumeDown, 0};
    case KEY_PAGE_UP: return {Action::VolumeUp, 0};
    default: break;
    }
    if(key >= 0x20 && key <= 0x7e) {
        switch(key) {
        case 'a':
        case 'A': return {Action::Add, key};
        case 'p':
        case 'P': return {Action::Play, key};
        case 'd':
        case 'D': return {Action::Download, key};
        case 'c':
        case 'C': return {Action::Clear, key};
        default: return {Action::Rune, key};
        }
    }
    return {Action::None, 0};
}

int move_selection(int current, int count, int delta) {
    if(count <= 0) return -1;
    if(current < 0 || current >= count) current = 0;
    const int next = current + delta;
    if(next < 0) return count - 1;
    if(next >= count) return 0;
    return next;
}

int clamp_selection(int selected, int count) {
    if(count == 0) return -1;
    if(selected >= count) return count - 1;
    if(selected < 0) return 0;
    return selected;
}
