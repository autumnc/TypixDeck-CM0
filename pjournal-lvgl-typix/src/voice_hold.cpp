#include "voice_hold.h"

#include "typix_voice.h"

// app_ui_handle_key 没有公共头 —— linux_input.cpp 也是就地声明的,这里照做。
extern "C" void app_ui_handle_key(int key);

namespace {

// 键盘挂在好几个 evdev 节点上,长按那一趟每个节点都会各派一次 begin/end,所以要
// 自己记着这一轮开没开过:退格只许发生一次,不然会连删好几格。
bool g_hold_active = false;

}  // namespace

bool voice_hold_begin() {
    if(g_hold_active) return true;
    // 上一轮还在识别/上传:这时候既不该退格,也不该抢录音 —— 抢了指纹对不上,
    // 松手还会把上一轮的 voice_end 白叫一次。
    if(voice_active()) return false;
    g_hold_active = true;
    // 按下时 tty 已经把那个空格打进输入框了,先退格抹掉(和长按转符号同一手法)。
    app_ui_handle_key(8);
    voice_begin();
    return true;
}

void voice_hold_end() {
    if(!g_hold_active) return;
    g_hold_active = false;
    voice_end();
}

bool voice_hold_poll(lv_obj_t *target, std::string &err) {
    bool inserted = false;
    std::string text;
    while(voice_pop_text(text)) {
        if(!target) continue;
        lv_textarea_add_text(target, text.c_str());
        inserted = true;
    }
    voice_pop_error(err);
    return inserted;
}
