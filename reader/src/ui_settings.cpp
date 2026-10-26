#include "ui_settings.h"

#include "app.h"
#include "file_util.h"
#include "font_manager.h"
#include "key_codes.h"
#include "reader_page.h"
#include "settings.h"
#include "theme.h"
#include "ui.h"
#include "ui_kit.h"
#include "ui_list.h"
#include "util.h"

#include <string>
#include <vector>

namespace ui_settings {

namespace {

enum RowId {
    kFont = 0,
    kEmbeddedFont,
    kFontSize,
    kLineSpacing,
    kMargin,
    kMarginV,
    kAlign,
    kTheme,
    kStatusBar,
    kKeepOn,
    kLibrary,
    kGoal,
    kAchPopup,
    kRowCount,
};

// 数值项的调整范围。和 settings.cpp 里 clamp 的区间必须一致,不然界面能调到一个
// 存进去就被夹掉的值。
constexpr int kFontSizeMin = 16, kFontSizeMax = 72, kFontSizeStep = 2;
constexpr int kSpacingMin = 100, kSpacingMax = 250, kSpacingStep = 10;
constexpr int kMarginMin = 0, kMarginMax = 160, kMarginStep = 8;
// 目标按 5 分钟一档走。想精确到分钟的直接改 ~/.typix-reader/settings/daily_goal_min。
constexpr int kGoalMin = 5, kGoalMax = 600, kGoalStep = 5;

const char *const kAligns[] = {"left", "justify", "center"};
const char *const kAlignLabels[] = {"左对齐", "两端对齐", "居中"};
constexpr int kAlignCount = 3;

bool g_overlay = false;
bool g_font_picker = false;
ui_list::Model g_model;
ui_list::Model g_font_model;
std::vector<std::string> g_font_paths;  // 和 g_font_model.rows 对齐;空串 = 用默认

std::string font_label(const std::string &path) {
    if(path.empty()) return "（默认）";
    std::string name = path_basename(path);
    const std::string ext = path_ext(name);
    if(!ext.empty()) name.resize(name.size() - ext.size());
    return name;
}

int clamped(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }

int align_index(const std::string &v) {
    for(int i = 0; i < kAlignCount; ++i)
        if(v == kAligns[i]) return i;
    return 1;  // justify
}

int theme_index(const std::string &id) {
    const std::vector<ThemeDef> &table = theme_table();
    for(size_t i = 0; i < table.size(); ++i)
        if(id == table[i].id) return (int)i;
    return 0;
}

void build_rows() {
    ui_list::Row row;
    g_model.rows.clear();
    g_model.title = "设置";

    row = {};
    row.label = "阅读字体";
    row.value = font_label(g_settings.reading_font_file());
    g_model.rows.push_back(row);

    row = {};
    row.label = "内嵌字体";
    row.value = g_settings.embedded_fonts() ? "优先用书里的" : "一律用阅读字体";
    g_model.rows.push_back(row);

    row = {};
    row.label = "正文字号";
    row.value = std::to_string(g_settings.reading_font_size()) + " px";
    g_model.rows.push_back(row);

    row = {};
    row.label = "行距";
    row.value = std::to_string(g_settings.line_spacing_pct()) + "%";
    g_model.rows.push_back(row);

    row = {};
    row.label = "左右页边距";
    row.value = std::to_string(g_settings.margin_px()) + " px";
    g_model.rows.push_back(row);

    row = {};
    row.label = "上下页边距";
    row.value = std::to_string(g_settings.margin_v_px()) + " px";
    g_model.rows.push_back(row);

    row = {};
    row.label = "对齐";
    row.value = kAlignLabels[align_index(g_settings.text_align())];
    g_model.rows.push_back(row);

    row = {};
    row.label = "主题";
    const ThemeDef &def = theme_current();
    row.value = def.label ? def.label : def.id;
    g_model.rows.push_back(row);

    row = {};
    row.label = "阅读页状态栏";
    row.value = g_settings.show_status_bar() ? "显示" : "隐藏";
    g_model.rows.push_back(row);

    row = {};
    row.label = "阅读时不息屏";
    row.value = g_settings.keep_screen_on() ? "是" : "否";
    g_model.rows.push_back(row);

    row = {};
    row.label = "书库目录";
    row.value = g_settings.library_dir();
    g_model.rows.push_back(row);

    row = {};
    row.label = "每日阅读目标";
    row.value = std::to_string(g_settings.daily_goal_minutes()) + " 分钟";
    g_model.rows.push_back(row);

    row = {};
    row.label = "成就解锁提示";
    row.value = g_settings.achievement_popup() ? "弹提示" : "不打扰";
    g_model.rows.push_back(row);

    g_model.clamp(kRowCount);
}

void build_font_rows() {
    g_font_model.rows.clear();
    g_font_model.title = "阅读字体";
    g_font_paths.clear();

    g_font_model.rows.push_back({"（默认）", "认中文的一支", true});
    g_font_paths.push_back("");

    // 正文里混着中文的居多,认不下汉字的字体挑不了 —— 列出来只会让人选完发现
    // 满屏豆腐。只收认中文的。
    const std::string current = g_settings.reading_font_file();
    for(const FontInfo &info : g_fonts.fonts()) {
        if(!g_fonts.supports_cjk(info.path)) continue;
        ui_list::Row row;
        row.label = info.name.empty() ? path_basename(info.path) : info.name;
        row.value = info.path == current ? "当前" : "";
        g_font_model.rows.push_back(row);
        g_font_paths.push_back(info.path);
    }
    g_font_model.sel = 0;
    g_font_model.scroll = 0;
    for(size_t i = 0; i < g_font_paths.size(); ++i) {
        if(g_font_paths[i] == current && !current.empty()) {
            g_font_model.sel = (int)i;
            break;
        }
    }
    g_font_model.clamp(kRowCount);
}

// 阅读参数改动都要走这里:存设置 → 重排当前章(字号/边距变了页码全变,位置靠
// 章内字符偏移找回来)。没开着书就是纯存设置。
void after_reading_change() {
    if(!reader_page::apply_settings() && reader_page::is_open()) {
        const std::string &err = reader_page::error();
        ui_notice(err.empty() ? std::string("重排失败了") : err);
    }
}

void adjust(int row, int delta) {
    switch(row) {
    case kEmbeddedFont:
        g_settings.set_own("embedded_fonts", g_settings.embedded_fonts() ? "0" : "1");
        // 换掉整套字体,页码跟着变,得重排一遍。
        after_reading_change();
        break;
    case kFontSize: {
        const int v = clamped(g_settings.reading_font_size() + delta * kFontSizeStep, kFontSizeMin,
                              kFontSizeMax);
        g_settings.set_own("reading_font_size", std::to_string(v));
        after_reading_change();
        break;
    }
    case kLineSpacing: {
        const int v = clamped(g_settings.line_spacing_pct() + delta * kSpacingStep, kSpacingMin,
                              kSpacingMax);
        g_settings.set_own("line_spacing", std::to_string(v));
        after_reading_change();
        break;
    }
    case kMargin: {
        const int v = clamped(g_settings.margin_px() + delta * kMarginStep, kMarginMin, kMarginMax);
        g_settings.set_own("margin", std::to_string(v));
        after_reading_change();
        break;
    }
    case kMarginV: {
        const int v =
            clamped(g_settings.margin_v_px() + delta * kMarginStep, kMarginMin, kMarginMax);
        g_settings.set_own("margin_v", std::to_string(v));
        after_reading_change();
        break;
    }
    case kAlign: {
        const int next = (align_index(g_settings.text_align()) + kAlignCount + delta) % kAlignCount;
        g_settings.set_own("text_align", kAligns[next]);
        after_reading_change();
        break;
    }
    case kTheme: {
        const std::vector<ThemeDef> &table = theme_table();
        if(table.empty()) break;
        const int next =
            ((theme_index(g_settings.theme()) + (int)table.size() + delta) % (int)table.size());
        g_settings.set_shared("theme", table[next].id);
        theme_reload();
        // 主题同时管着界面配色和正文的纸/墨,两边都要重画。排版参数没变,
        // apply_settings() 会认出来只标一次脏。
        after_reading_change();
        break;
    }
    case kStatusBar: {
        const bool on = g_settings.show_status_bar();
        g_settings.set_own("status_bar", on ? "0" : "1");
        // 状态栏高度变了,canvas 直接铺到顶 or 让开一条,得整个重排一遍。
        reader_page::apply_settings();
        break;
    }
    case kKeepOn:
        g_settings.set_own("keep_screen_on", g_settings.keep_screen_on() ? "0" : "1");
        break;
    case kGoal: {
        const int v = clamped(g_settings.daily_goal_minutes() + delta * kGoalStep, kGoalMin,
                              kGoalMax);
        g_settings.set_own("daily_goal_min", std::to_string(v));
        break;
    }
    case kAchPopup:
        g_settings.set_own("ach_popup", g_settings.achievement_popup() ? "0" : "1");
        break;
    default:
        break;
    }
}

void activate(int row) {
    switch(row) {
    case kFont:
        build_font_rows();
        g_font_picker = true;
        break;
    case kEmbeddedFont:
    case kFontSize:
    case kLineSpacing:
    case kMargin:
    case kMarginV:
    case kAlign:
    case kTheme:
    case kStatusBar:
    case kKeepOn:
    case kGoal:
    case kAchPopup:
        // 触屏上只有「点」这一个动作,那就让点等于「加大一档」。要调小的用键盘
        // 左方向键。
        adjust(row, +1);
        break;
    default:
        break;
    }
    build_rows();
    app_invalidate();
}

struct Rect {
    int top, bottom;
};

Rect panel() {
    if(g_overlay) {
        const int h = lv_display_get_vertical_resolution(nullptr) * 3 / 5;
        const int top = (lv_display_get_vertical_resolution(nullptr) - h) / 2;
        return {top, top + h};
    }
    return {ui_home_top(), ui_home_bottom()};
}

void draw_impl(lv_obj_t *layer) {
    if(g_font_picker) {
        const Rect r = panel();
        const int visible = ui_list::visible_rows(r.top, r.bottom);
        g_font_model.clamp(visible);
        ui_list::draw(layer, g_font_model, r.top, r.bottom, [](int index) {
            if(index < 0 || index >= (int)g_font_paths.size()) return;
            g_settings.set_own("reading_font", g_font_paths[index]);
            g_font_picker = false;
            after_reading_change();
            build_rows();
            app_invalidate();
        });
        return;
    }
    if(!g_model.usable()) build_rows();
    const Rect r = panel();
    const int visible = ui_list::visible_rows(r.top, r.bottom);
    g_model.clamp(visible);
    ui_list::draw(layer, g_model, r.top, r.bottom, [](int index) {
        activate(index);
    });
}

}  // namespace

void draw(lv_obj_t *layer) {
    g_overlay = false;
    draw_impl(layer);
}

void draw_overlay(lv_obj_t *layer) { draw_impl(layer); }

bool overlay_open() { return g_overlay; }

void open_overlay() {
    g_overlay = true;
    g_font_picker = false;
    // 浮层是从阅读页叫出来的,和设置页那份光标不是一回事,从第一行重新开始。
    g_model.sel = 0;
    g_model.scroll = 0;
    build_rows();
    app_invalidate();
}

void close_overlay() {
    g_overlay = false;
    g_font_picker = false;
}

bool key(int key) {
    if(g_overlay && key == 27) {
        close_overlay();
        app_invalidate();
        return true;
    }
    const Rect r = panel();
    const int visible = ui_list::visible_rows(r.top, r.bottom);

    if(g_font_picker) {
        const int chosen = ui_list::key(g_font_model, key, visible);
        if(chosen == -2) return false;
        if(chosen < 0) {
            g_font_picker = false;
        } else if(chosen < (int)g_font_paths.size()) {
            g_settings.set_own("reading_font", g_font_paths[chosen]);
            g_font_picker = false;
            after_reading_change();
        }
        build_rows();
        app_invalidate();
        return true;
    }

    if(key == KEY_LEFT || key == KEY_RIGHT) {
        adjust(g_model.sel, key == KEY_RIGHT ? +1 : -1);
        build_rows();
        app_invalidate();
        return true;
    }
    const int chosen = ui_list::key(g_model, key, visible);
    if(chosen == -2) return false;
    if(chosen < 0) return false;  // 浮层的 Esc 上面已经处理过;tab 模式交给上层
    activate(chosen);
    return true;
}

}  // namespace ui_settings
