#include "input.h"

#include "keymap.h"

#include <cerrno>
#include <deque>
#include <fcntl.h>
#include <linux/input.h>
#include <mutex>
#include <poll.h>
#include <sstream>
#include <string>
#include <thread>
#include <time.h>
#include <unistd.h>

using term::hold_symbol;
using term::kAppKeyImSwitch;
using term::kAppKeyLShiftTap;
using term::kKeyHoldBase;
using term::translate;

namespace {

// 长按判定用的毫秒时钟。CLOCK_MONOTONIC:墙上时间被 ntp 拨一下不该影响按了多久。
uint32_t now_ms() {
    timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000ULL + ts.tv_nsec / 1000000ULL);
}

// △ 按住多久算「长按」。字母长按转符号的阈值其实是**内核的自动重复延迟**(约 250ms,
// 第一个 value==2 就是它),这里取同一个数,手感才对得上。自动重复没开时按这个数
// 兜底判抬起。
constexpr uint32_t kSettingsHoldMs = 250;

struct InputState {
    bool shift = false;
    bool ctrl = false;
    bool alt = false;
    // 单独轻点左 Shift = 确认 / 中英切换。用过(按住期间按了别的键)就不算轻点。
    bool left_shift_down = false;
    bool left_shift_used = false;
};

// 输入线程 → 主循环的键队列。顺序必须原样保住(见 input.h)。
std::mutex g_key_mutex;
std::deque<int> g_key_queue;

void dispatch_key(int key) {
    if(!key) return;
    std::lock_guard<std::mutex> lk(g_key_mutex);
    g_key_queue.push_back(key);
}

void input_thread(std::string device) {
    const int fd = open(device.c_str(), O_RDONLY | O_CLOEXEC);
    if(fd < 0) return;

    InputState st;
    // 长按转符号:hold_code 是正在被盯着的键,hold_fired 记它已经合成过符号了。
    int hold_code = 0;
    bool hold_fired = false;
    // △ 长短按:armed 是「这次按下还没定性」,down_at 是按下时刻。
    bool vol_down_armed = false;
    uint32_t vol_down_at = 0;

    input_event ev {};
    for(;;) {
        pollfd pf {};
        pf.fd = fd;
        pf.events = POLLIN;
        const int pr = poll(&pf, 1, 1000);
        if(pr < 0) {
            if(errno == EINTR) continue;
            break;
        }
        if(pr == 0) continue;
        if(pf.revents & (POLLERR | POLLHUP | POLLNVAL)) break;
        // 读失败就直接收摊,别 continue:非 event 设备的 fd 读一下就走,继续转圈会
        // 变成 poll 一直报可读的空转烧 CPU。
        const ssize_t n = read(fd, &ev, sizeof(ev));
        if(n != (ssize_t)sizeof(ev)) {
            if(n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
            break;
        }
        if(ev.type != EV_KEY) continue;
        const bool down = ev.value != 0;

        // ---- △(KEY_VOLUMEDOWN):短按 Esc,长按进设置 ----
        // 短按必须**按下就发**:vim 里 Esc 得随手就有,等到抬起才发就晚了。所以长按
        // 不能靠「等一会儿看抬不抬」判,只能挂在「还按着」这件事上 —— 内核自动重复的
        // 第一下(value==2)就是按满了,和上面字母长按转符号用的是同一个信号。
        // 代价是长按进设置时 shell 已经先收到一个 Esc,无所谓(vim 里 Esc 无害,
        // bash readline 等不到后续字节会把它丢掉)。
        //
        // 个别设备不给消费键发自动重复,那就退到「抬起时已按满 kSettingsHoldMs」
        // 这条兜底;两条都走不到就永远只是短按。
        if(ev.code == KEY_VOLUMEDOWN) {
            if(ev.value == 1) {
                vol_down_at = now_ms();
                vol_down_armed = true;
                dispatch_key(27);
            } else if(ev.value == 2 && vol_down_armed) {
                vol_down_armed = false;  // 定成长按了,后面那些重复事件一律丢掉
                dispatch_key(term::kKeySettings);
            } else if(ev.value == 0) {
                if(vol_down_armed && now_ms() - vol_down_at >= kSettingsHoldMs)
                    dispatch_key(term::kKeySettings);
                vol_down_armed = false;
            }
            continue;
        }

        // ---- 长按转符号 ----
        // 键盘固件的 [_SYM] 层:按住一个字母不放 = 那个符号。主机这边看不到物理键位,
        // 只能照抄一份同样的表(hold_symbol)。判据是内核的自动重复 —— 按住约 250ms
        // 之后开始发 value==2,所以**第一个 value==2 就是「这是长按」**。
        //
        // 按下时那个字母已经打出去了(tty 那边收不到「抬起」,没法事后追认),所以
        // 判定成立后要补一个退格把它抹掉,再补符号 —— 两件事都由 main 那边看着
        // kKeyHoldBase 这一段做。合成过之后这个键剩下的重复事件一律丢掉,不然终端里
        // 会被一串「退格+符号」刷屏。
        const int sym = hold_symbol(ev.code);
        if(sym) {
            if(ev.value == 1) {
                // Ctrl 按住时不合成:那是 Ctrl+字母 的组合,不是想打符号。
                hold_code = st.ctrl ? 0 : ev.code;
                hold_fired = false;
            } else if(ev.value == 2 && hold_code == ev.code) {
                if(hold_fired) continue;
                hold_fired = true;
                dispatch_key(kKeyHoldBase + sym);
                continue;
            } else if(ev.value == 0 && hold_code == ev.code) {
                hold_code = 0;
                hold_fired = false;
            }
        }

        // ---- 修饰键 ----
        if(ev.code == KEY_LEFTSHIFT) {
            if(down) {
                st.left_shift_down = true;
                st.left_shift_used = false;
                st.shift = true;
            } else {
                // 单独轻点左 Shift,按住期间没碰过别的键:IME 开着时切中英,
                // 没开时是个哑键(由 main 决定)。和 Ctrl 一起点 = 切 rime 方案。
                if(st.left_shift_down && !st.left_shift_used)
                    dispatch_key(st.ctrl ? kAppKeyImSwitch : kAppKeyLShiftTap);
                st.left_shift_down = false;
                st.shift = false;
            }
            continue;
        }
        if(ev.code == KEY_RIGHTSHIFT) {
            st.shift = down;
            continue;
        }
        if(ev.code == KEY_LEFTCTRL || ev.code == KEY_RIGHTCTRL) {
            st.ctrl = down;
            continue;
        }
        if(ev.code == KEY_LEFTALT || ev.code == KEY_RIGHTALT) {
            st.alt = down;
            continue;
        }

        if(!down) continue;
        if(st.left_shift_down) st.left_shift_used = true;
        dispatch_key(translate(ev.code, st.shift, st.ctrl, st.alt));
    }
    close(fd);
}

}  // namespace

bool input_start(const std::string &device) {
    if(device.empty()) return false;
    if(access(device.c_str(), R_OK) != 0) return false;
    std::thread(input_thread, device).detach();
    return true;
}

void input_start_list(const std::string &list) {
    if(list.empty()) return;
    std::stringstream ss(list);
    std::string device;
    while(std::getline(ss, device, ',')) {
        const size_t first = device.find_first_not_of(" \t");
        const size_t last = device.find_last_not_of(" \t");
        if(first == std::string::npos) continue;
        input_start(device.substr(first, last - first + 1));
    }
}

bool input_pop_key(int &key) {
    std::lock_guard<std::mutex> lk(g_key_mutex);
    if(g_key_queue.empty()) return false;
    key = g_key_queue.front();
    g_key_queue.pop_front();
    return true;
}
