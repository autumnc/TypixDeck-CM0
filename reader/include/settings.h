#pragma once

#include <string>

// 两套设置,分开存:
//
//   ~/.pjournal-lvgl/settings/<key>  ← 和 typix-launcher、pjournal 共用。主题和
//                                       界面字号在这里,改完三个程序一起变
//                                       (见 Launcher/APPS.md 第 6 节)。
//   ~/.typix-reader/settings/<key>   ← 阅读器自己的。正文字体、行距、书库目录
//                                       这些只有阅读器认。
//
// 都是「一键一文件」:文件名就是键,内容就是值(末尾换行会被去掉)。这样单个键读
// 坏不会连累其它键,手工 echo 一个值进去也能立刻生效。
class Settings {
public:
    bool begin();

    // — 共用那份 —
    std::string shared(const std::string &key, const std::string &fallback = "") const;
    void set_shared(const std::string &key, const std::string &value);
    std::string theme() const;          // 认不出的主题名由界面那边退回 "dark"
    int ui_font_size() const;           // 24..60,默认 34
    // 界面字体。空串 = 让 FontManager 自己挑一支认中文的。和启动器共用同一个键,
    // 所以在哪边改都是三处一起变。
    std::string ui_font_file() const;
    std::string ui_font_bold_file() const;

    // — 阅读器自己那份 —
    std::string own(const std::string &key, const std::string &fallback = "") const;
    void set_own(const std::string &key, const std::string &value);

    // 本地书库目录。默认 ~/Books,不存在时由 ensure_dirs() 建。
    std::string library_dir() const;
    std::string recent_books_path() const;   // ~/.typix-reader/recent.txt,每行一本
    std::string bookmarks_dir() const;       // ~/.typix-reader/bookmarks,每本一个文件
    std::string annotations_dir() const;     // ~/.typix-reader/annotations,每本一个文件

    // 正文字体。空串 = 用 FontManager 挑一支默认的。
    std::string reading_font_file() const;
    std::string reading_font_bold_file() const;
    // 书里 @font-face 自带的内嵌字体。开(默认)= 书声明了族就按族渲染;关 = 无视
    // @font-face,整本一律用上面设置的阅读字体。
    bool embedded_fonts() const;
    // 正文字号(像素)。和界面字号解耦 —— 排版参数不该跟着 UI 走。
    int reading_font_size() const;      // 16..72,默认 32
    int line_spacing_pct() const;       // 100..250,默认 140
    int paragraph_spacing_pct() const;  // 0..250,默认 100
    int margin_px() const;              // 左右页边距,0..160,默认 16
    int margin_v_px() const;            // 上下页边距,0..160,默认 36
    std::string text_align() const;     // left / justify / center,默认 justify
    bool hyphenate() const;             // 英文软连字符,默认关
    bool show_status_bar() const;       // 阅读页顶部状态栏,默认开
    bool keep_screen_on() const;        // 阅读时不息屏,默认开

    // 每日阅读目标(分钟)。统计页的「达标日」「连续达标」都按它算,默认 30。
    int daily_goal_minutes() const;     // 5..600
    bool achievement_popup() const;     // 解锁成就时弹提示条,默认开

    // — 阅读数据 / 缓存的位置 —
    std::string data_dir() const;       // ~/.typix-reader
    std::string cache_dir() const;      // ~/.typix-reader/cache
    std::string weread_dir() const;     // ~/.typix-reader/weread
    std::string stats_path() const;      // ~/.typix-reader/reading_stats.txt
    std::string achievements_path() const;  // ~/.typix-reader/achievements.txt
    std::string state_path() const;     // ~/.typix-reader/state.json

    // 把上面这些目录都建出来。begin() 里调一次。
    void ensure_dirs() const;

private:
    std::string shared_dir() const;
    std::string own_dir() const;
};

extern Settings g_settings;
