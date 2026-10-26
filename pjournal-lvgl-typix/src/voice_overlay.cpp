#include "voice_overlay.h"

#include "safe_file.h"

#include <csignal>
#include <cstdlib>
#include <vector>

#include <src/misc/lv_text.h>
#include <src/misc/lv_text_private.h>

namespace voice_overlay {
namespace {

constexpr uint32_t kPollMs = 150;    // 读 state/ 的间隔
constexpr uint32_t kLingerMs = 6000; // 会话结束后那句话再留一会儿

// 方向键码位是 13 个 app 共用的约定(见 pjournal-lvgl-typix/include/key_codes.h),
// 所以浮层可以直接认这几个数,不用各家再转发一遍。
constexpr int kKeyEsc = 27;
constexpr int kKeyUp = 0x80;
constexpr int kKeyDown = 0x81;
// 会话卡在连接/思考/回话时的兜底。这几步 daemon 自己都有超时兜着(最长的是回话的
// 30s),超过这个数还挂在那儿就说明 daemon 那边出事了,把浮层收掉别一直占着屏。
constexpr uint32_t kStaleMs = 45000;

// 父对象被清掉(lv_obj_clean)时自动置空,不用各家自己记得来清。
lv_obj_t *g_box = nullptr;
uint32_t g_until = 0;
bool g_dismissed = false;

uint32_t g_next_ms = 0;
std::string g_drawn_key;
std::string g_seen_phase; // 上一次看到的 phase
uint32_t g_phase_at = 0;  // g_seen_phase 是什么时候开始的
std::string g_stale_key;  // 卡住兜底收掉时的那份内容

// 正文放不下一屏时的滚动窗口。g_scroll 只有用户自己滚过才非零 —— 没滚过就是从头看。
int g_scroll = 0;      // 窗口首行的下标
bool g_pinned = false; // 用户滚过:不再自动收,等 Esc
int g_last_total = 0;  // 上次画的时候正文一共几行
int g_last_view = 0;   // 上次画的时候一屏放得下几行

std::string trim(const std::string &s) {
    size_t a = 0, b = s.size();
    while(a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\n' || s[a] == '\r')) a++;
    while(b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\n' || s[b - 1] == '\r')) b--;
    return s.substr(a, b - a);
}

const lv_font_t *font_of(const Style &st) { return st.font ? st.font : LV_FONT_DEFAULT; }

int px_of(const Style &st, int v) { return st.px ? st.px(v) : v; }

int line_h(const Style &st) {
    int lh = lv_font_get_line_height(font_of(st));
    return lh < 12 ? 12 : lh;
}

// 只拆框,滚动/钉住状态原样留着 —— draw() 重画走这条,滚到哪还停在哪。
void delete_box() {
    g_until = 0;
    if(g_box) lv_obj_delete(g_box); // 删完 g_box 由 lv_obj_null_on_delete 置空
}

void hide() {
    delete_box();
    g_pinned = false;
    g_scroll = 0;
    g_last_total = 0;
    g_last_view = 0;
}

// 手动折行。LVGL 的标签自己会折,但折完多高得等它排一遍版才知道,而浮层要先知道自己
// 多高才能把底边钉在哪儿。所以按标签自己的字宽量一遍、插显式换行 —— 行数是确定的,
// 框高也就算得出来。整段都排(不截断),放不下的由 draw() 开滚动窗口。
void wrap_text(const Style &st, const std::string &src, int width,
               std::vector<std::string> &lines) {
    const lv_font_t *font = font_of(st);
    std::string cur;
    uint32_t i = 0;
    while(i < src.size()) {
        if(src[i] == '\n') {
            lines.push_back(cur);
            cur.clear();
            i++;
            continue;
        }
        uint32_t next = i;
        lv_text_encoded_next(src.c_str(), &next);
        const std::string ch = src.substr(i, next - i);
        if(!cur.empty() &&
           lv_text_get_width((cur + ch).c_str(), (uint32_t)(cur.size() + ch.size()), font, 0) > width) {
            lines.push_back(cur);
            cur = ch;
        } else {
            cur += ch;
        }
        i = next;
    }
    if(!cur.empty() || lines.empty()) lines.push_back(cur);
}

// 浮层自带一套画法(不借各家的 box_raw/label_raw —— 那些是各文件的 static,而且每家
// 的圆角/内边距/文字色都不一样)。这里只按 Style 给的颜色画。
lv_obj_t *make_box(const Style &st, int x, int y, int w, int h) {
    lv_obj_t *obj = lv_obj_create(st.root);
    lv_obj_set_pos(obj, x, y);
    lv_obj_set_size(obj, w, h);
    lv_obj_set_style_radius(obj, 0, 0);
    lv_obj_set_style_border_width(obj, 2, 0);
    lv_obj_set_style_border_color(obj, st.fg, 0);
    lv_obj_set_style_bg_color(obj, st.bg, 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(obj, 4, 0);
    lv_obj_remove_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
    // 登记的必须是 g_box 本身,不是这儿的局部变量 —— 界面把浮层连根对象一起清掉
    // (lv_obj_clean)时,靠它把 g_box 置空。登记成局部变量的话置空的是个已经失效的
    // 栈地址,g_box 变成野指针,下一次 hide() 就是 double free。
    g_box = obj;
    lv_obj_null_on_delete(&g_box);
    return obj;
}

lv_obj_t *make_label(const Style &st, lv_obj_t *parent, const std::string &text, int x, int y,
                     int w, int h) {
    lv_obj_t *obj = lv_label_create(parent);
    lv_label_set_text(obj, text.c_str());
    lv_label_set_long_mode(obj, LV_LABEL_LONG_WRAP);
    lv_obj_set_pos(obj, x, y);
    lv_obj_set_size(obj, w, h);
    lv_obj_set_style_text_font(obj, font_of(st), 0);
    lv_obj_set_style_text_color(obj, st.fg, 0);
    lv_obj_remove_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
    return obj;
}

void draw(const Style &st, const std::string &hint, const std::string &body) {
    delete_box();

    int w = px_of(st, 560);
    if(w > st.screen_w - px_of(st, 40)) w = st.screen_w - px_of(st, 40);
    const int pad = px_of(st, 12);
    const int lh = line_h(st);
    const int inner = w - pad * 2 - 8;

    // 一屏最多占屏高的三分之一、八行 —— 这是「窗口」不是上限:整段都排出来,超出的
    // 用 ↑↓ 滚着看。(回复本来也会念出来,浮层是给听不见、或者想确认有没有听错的时候
    // 看的。)
    int view = st.bottom / 3 / lh;
    if(view < 2) view = 2;
    if(view > 8) view = 8;

    std::vector<std::string> lines;
    wrap_text(st, body, inner, lines);
    const int total = (int)lines.size();
    if(view > total) view = total; // 本来就不够一屏,别留空
    const int max_scroll = total > view ? total - view : 0;
    if(g_scroll > max_scroll) g_scroll = max_scroll;
    if(g_scroll < 0) g_scroll = 0;
    g_last_total = total;
    g_last_view = view;

    const int title_h = lh + 2;
    const int gap = px_of(st, 8);
    const bool more = total > view;
    const int h = pad * 2 + title_h + gap + view * lh + (more ? gap + title_h : 8);

    const int x = (st.screen_w - w) / 2;
    int y = st.bottom - h - px_of(st, 20);
    if(y < px_of(st, 8)) y = px_of(st, 8);

    lv_obj_t *box = make_box(st, x, y, w, h);

    make_label(st, box, "小智", pad, pad, inner, title_h);
    lv_obj_t *hint_lbl = make_label(st, box, hint, pad, pad, inner, title_h);
    lv_obj_set_style_text_align(hint_lbl, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_style_text_color(hint_lbl, st.muted, 0);

    std::string joined;
    for(int i = 0; i < view; ++i) {
        if(i) joined += "\n";
        joined += lines[(size_t)(g_scroll + i)];
    }
    make_label(st, box, joined, pad, pad + title_h + gap, inner, view * lh);

    // 放不下才提示能滚 —— 摆得下的时候这行只是废话。
    if(more) {
        lv_obj_t *foot = make_label(st, box, "↑↓ 滚动", pad, pad + title_h + gap + view * lh + gap,
                                    inner, title_h);
        lv_obj_set_style_text_align(foot, LV_TEXT_ALIGN_RIGHT, 0);
        lv_obj_set_style_text_color(foot, st.muted, 0);
    }

    lv_obj_move_foreground(box);
    g_box = box;
}

}  // namespace

std::string state(const std::string &key) {
    const char *home = getenv("HOME");
    if(!home || !*home) return std::string();
    return trim(read_whole_file(std::string(home) + "/.typix-voice/state/" + key));
}

bool daemon_alive() {
    const std::string p = state("pid");
    if(p.empty()) return false;
    const int pid = atoi(p.c_str());
    if(pid <= 0) return false;
    return kill(pid, 0) == 0; // 信号 0 只查在不在,不真发
}

void reset() {
    hide();
    g_dismissed = false;
    g_next_ms = 0;
    g_drawn_key.clear();
    g_seen_phase.clear();
    g_phase_at = 0;
    g_stale_key.clear();
}

int height() { return g_box ? lv_obj_get_height(g_box) : 0; }

void raise() {
    if(g_box) lv_obj_move_foreground(g_box);
}

bool handle_key(int key) {
    if(!g_box) return false;
    if(key == kKeyEsc) {
        hide();
        // 会话还在走就压着别再画回来;等它结束或下一轮开始才解禁(见 tick)。
        g_dismissed = true;
        return true;
    }
    // 正文放不下一屏时 ↑↓(和 j/k)滚。滚过一下就把浮层钉住 —— 正在看的东西被 6 秒
    // 倒计时收掉很烦。到头了也把这个键吞掉,别漏给下面的 app 顺手动了它。
    const int max_scroll = g_last_total > g_last_view ? g_last_total - g_last_view : 0;
    if(max_scroll > 0) {
        int delta = 0;
        if(key == kKeyUp || key == 'k') delta = -1;
        else if(key == kKeyDown || key == 'j') delta = 1;
        if(delta) {
            int s = g_scroll + delta;
            if(s < 0) s = 0;
            if(s > max_scroll) s = max_scroll;
            if(s != g_scroll) {
                g_scroll = s;
                g_pinned = true;
                g_until = 0;
                g_drawn_key.clear(); // 逼 tick 重画一遍新窗口
                g_next_ms = 0;
            }
            return true;
        }
    }
    return false;
}

void tick(const Style &st) {
    if(!st.root) return;

    const uint32_t now = lv_tick_get();
    if(g_until && (int32_t)(now - g_until) >= 0) {
        hide();
        return;
    }
    if(g_next_ms && (int32_t)(now - g_next_ms) < 0) return;
    g_next_ms = now + kPollMs;

    // 全屏模态盖在它们上面只会显得乱。等它们关了下一轮自己就会重画出来。
    if(st.blocked && st.blocked()) {
        hide();
        return;
    }
    if(!daemon_alive()) {
        hide();
        return;
    }

    const std::string phase = state("phase");
    const std::string heard = state("heard");
    const std::string reply = state("reply");
    const std::string status = state("status");
    const bool live = phase == "connecting" || phase == "listening" ||
                      phase == "thinking" || phase == "reply";
    const std::string key = phase + "\x1f" + heard + "\x1f" + reply + "\x1f" + status;

    if(g_dismissed) {
        // 按过返回键。会话还在走就一直压着;等它结束(phase 空)或新的一轮开始
        // (phase 重新走到 connecting)才解禁 —— 否则浮层再也回不来了。
        if(live && phase != "connecting") {
            hide();
            return;
        }
        g_dismissed = false;
    }

    if(phase != g_seen_phase) {
        // 新一轮(connecting 打头)从顶看起,顺手解掉上一轮留下的「钉住」。
        if(phase == "connecting") {
            g_pinned = false;
            g_scroll = 0;
        }
        g_seen_phase = phase;
        g_phase_at = now;
    }
    // 卡住的兜底。listening 不算 —— 那是人自己按着键,把提示收了他反而不知道还在录。
    // 用户滚过也不兜:那是他自己钉在看的,别给他收掉。
    if(!g_pinned && live && phase != "listening" &&
       (int32_t)(now - g_phase_at) > (int32_t)kStaleMs) {
        g_stale_key = key;
        hide();
        return;
    }
    if(!g_stale_key.empty()) {
        if(key == g_stale_key) return; // 内容没变(卡住的就是不会变),别再画回来
        g_stale_key.clear();
    }

    if(key == g_drawn_key && g_box) return;
    if(!live && !g_box) { // 没在会话、也没画过东西:记下 key 好跳过后面的读文件
        g_drawn_key = key;
        return;
    }
    g_drawn_key = key;

    std::string hint, body;
    if(phase == "connecting") {
        hint = "连接中";
        body = "正在连接小智…";
    } else if(phase == "listening") {
        hint = "在听";
        body = "说吧,松开空格结束";
    } else if(phase == "thinking") {
        hint = "在想";
        body = heard.empty() ? std::string("在想怎么回…") : ("听到:" + heard);
    } else if(phase == "reply") {
        hint = "回话";
        body = heard.empty() ? reply : ("听到:" + heard + "\n" + reply);
    } else if(phase == "error") {
        hint = "出错";
        body = status;
    } else {
        // idle:一句刚说完。status 这时是「就绪」那种废话,有回复就把回复留着让人看完,
        // 没有(比如开机探测留下的状态)才退回 status。
        body = reply.empty() ? status
                             : (heard.empty() ? reply : ("听到:" + heard + "\n" + reply));
    }

    if(body.empty()) {
        hide();
        return;
    }
    draw(st, hint, body);
    // 会话还在走就一直挂着;走完了再留一会儿,给人看完那行字。用户自己滚过的也一直
    // 挂着 —— 正翻着的东西被倒计时收掉很烦。
    g_until = (live || g_pinned) ? 0 : now + kLingerMs;
}

void sync(const Style &st) {
    g_next_ms = 0; // 把节流让开,下面这一次 tick 一定真读文件、真画
    tick(st);
}

}  // namespace voice_overlay
