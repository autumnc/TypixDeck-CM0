#pragma once

#include <lvgl.h>

#include <map>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

struct FontInfo {
    std::string path;
    std::string name;
};

enum class FontStyle { Normal, Bold, Italic };

class FontManager {
public:
    // 扫哪个目录由调用方给($HOME/.fonts、/usr/share/fonts,或 PJOURNAL_FONT_DIR)。
    // 以前这里默认写死 /root/.fonts,非 root 跑的时候那个目录进不去。
    void scan(const std::string &dir);
    const std::vector<FontInfo> &fonts() const { return fonts_; }
    std::string default_font_path() const;
    bool supports_cjk(const std::string &path) const;
    bool supports_symbols(const std::string &path) const;
    lv_font_t *load(const std::string &path, int size, FontStyle style = FontStyle::Normal);
    // 同 create()+挂回退链,但**不碰 current_/current_path_** —— 给粗体/斜体那两份用。
    // 它们不是「当前字体」,叫 load() 会把 current_path_ 带偏,后面 reload 就取错了。
    lv_font_t *load_styled(const std::string &path, int size, FontStyle style);

    // 删掉所有已加载的字体、清缓存。**回退链留着**(是一串路径,不含字体对象),
    // 所以只是换字号时不用把 ~/.fonts 里每个文件重新探测一遍。
    // 调用方要用新的字体对象把界面上的指针全换掉之后才能再绘制 —— 调用前那批
    // lv_font_t* 就悬空了。
    void clear();
    // 主字体**路径**变了才调:下次 create() 重挑一遍回退链(生僻字按平面挑、符号挑一个)。
    void reset_fallbacks();

    lv_font_t *current() const { return current_; }
    int current_size() const { return current_size_; }
    std::string current_path() const { return current_path_; }
    ~FontManager();

private:
    lv_font_t *create(const std::string &path, int size, FontStyle style);
    lv_font_t *create_one(const std::string &path, int size, FontStyle style);
    std::vector<std::string> pick_fallbacks(const std::string &primary) const;
    std::vector<std::string> pick_wide(const std::string &primary) const;
    std::string pick_symbol(const std::string &primary) const;
    std::string pick_emoji(const std::string &primary, bool want_color, const std::string &exclude) const;
    std::vector<FontInfo> fonts_;
    std::map<std::tuple<std::string, int, int>, lv_font_t *> loaded_;
    lv_font_t *current_ = nullptr;
    int current_size_ = 0;
    std::string current_path_;
    std::vector<std::string> fallback_chain_;
    bool fallback_resolved_ = false;
};

extern FontManager g_fonts;
