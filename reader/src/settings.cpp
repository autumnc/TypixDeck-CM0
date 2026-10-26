#include "settings.h"

#include "file_util.h"
#include "util.h"

#include <cstdlib>
#include <map>
#include <mutex>

Settings g_settings;

namespace {

std::mutex g_mutex;
std::map<std::string, std::string> g_shared_cache;
std::map<std::string, std::string> g_own_cache;

// 共用键和自有键放两个 map,免得同名键(cache_dir 之类)互相污染。
std::string read_key(const std::string &dir, const std::string &key,
                     std::map<std::string, std::string> &cache) {
    auto it = cache.find(key);
    if(it != cache.end()) return it->second;
    std::string value = read_whole_file(path_join(dir, key));
    while(!value.empty() && (value.back() == '\n' || value.back() == '\r')) value.pop_back();
    cache[key] = value;
    return value;
}

void write_key(const std::string &dir, const std::string &key, const std::string &value,
               std::map<std::string, std::string> &cache) {
    ensure_dir_path(dir);
    if(safe_write_file(path_join(dir, key), value)) cache[key] = value;
}

std::string pick(const std::string &value, const std::string &fallback) {
    return value.empty() ? fallback : value;
}

int clamp_int(const std::string &value, const char *fallback, int lo, int hi) {
    int n = atoi(pick(value, fallback).c_str());
    if(n < lo) n = lo;
    if(n > hi) n = hi;
    return n;
}

}  // namespace

std::string Settings::shared_dir() const { return home_dir() + "/.pjournal-lvgl/settings"; }
std::string Settings::own_dir() const { return home_dir() + "/.typix-reader/settings"; }

bool Settings::begin() {
    ensure_dirs();
    ensure_dir_path(shared_dir());
    ensure_dir_path(own_dir());
    return true;
}

std::string Settings::shared(const std::string &key, const std::string &fallback) const {
    std::lock_guard<std::mutex> lock(g_mutex);
    return pick(read_key(shared_dir(), key, g_shared_cache), fallback);
}

void Settings::set_shared(const std::string &key, const std::string &value) {
    std::lock_guard<std::mutex> lock(g_mutex);
    write_key(shared_dir(), key, value, g_shared_cache);
}

std::string Settings::own(const std::string &key, const std::string &fallback) const {
    std::lock_guard<std::mutex> lock(g_mutex);
    return pick(read_key(own_dir(), key, g_own_cache), fallback);
}

void Settings::set_own(const std::string &key, const std::string &value) {
    std::lock_guard<std::mutex> lock(g_mutex);
    write_key(own_dir(), key, value, g_own_cache);
}

std::string Settings::theme() const { return shared("theme", "dark"); }

int Settings::ui_font_size() const {
    std::lock_guard<std::mutex> lock(g_mutex);
    return clamp_int(read_key(shared_dir(), "ui_font_size", g_shared_cache), "34", 24, 60);
}

std::string Settings::ui_font_file() const { return shared("font_file", ""); }
std::string Settings::ui_font_bold_file() const { return shared("font_bold_file", ""); }

std::string Settings::library_dir() const { return own("library_dir", home_dir() + "/Books"); }
// 最近在读不放在书库里:书库可能是只读挂载,也不该被一个隐藏文件弄乱。
std::string Settings::recent_books_path() const { return data_dir() + "/recent.txt"; }
std::string Settings::bookmarks_dir() const { return data_dir() + "/bookmarks"; }
std::string Settings::annotations_dir() const { return data_dir() + "/annotations"; }

std::string Settings::reading_font_file() const { return own("reading_font", ""); }
std::string Settings::reading_font_bold_file() const { return own("reading_font_bold", ""); }
bool Settings::embedded_fonts() const { return own("embedded_fonts", "1") != "0"; }

int Settings::reading_font_size() const {
    std::lock_guard<std::mutex> lock(g_mutex);
    return clamp_int(read_key(own_dir(), "reading_font_size", g_own_cache), "32", 16, 72);
}

int Settings::line_spacing_pct() const {
    std::lock_guard<std::mutex> lock(g_mutex);
    return clamp_int(read_key(own_dir(), "line_spacing", g_own_cache), "140", 100, 250);
}

int Settings::paragraph_spacing_pct() const {
    std::lock_guard<std::mutex> lock(g_mutex);
    return clamp_int(read_key(own_dir(), "para_spacing", g_own_cache), "100", 0, 250);
}

int Settings::margin_px() const {
    std::lock_guard<std::mutex> lock(g_mutex);
    return clamp_int(read_key(own_dir(), "margin", g_own_cache), "16", 0, 160);
}

int Settings::margin_v_px() const {
    std::lock_guard<std::mutex> lock(g_mutex);
    return clamp_int(read_key(own_dir(), "margin_v", g_own_cache), "36", 0, 160);
}

std::string Settings::text_align() const {
    std::string v = own("text_align", "justify");
    if(v != "left" && v != "center" && v != "justify") return "justify";
    return v;
}

bool Settings::hyphenate() const { return own("hyphenate", "0") == "1"; }
bool Settings::show_status_bar() const { return own("status_bar", "1") != "0"; }
bool Settings::keep_screen_on() const { return own("keep_screen_on", "1") != "0"; }

int Settings::daily_goal_minutes() const {
    std::lock_guard<std::mutex> lock(g_mutex);
    return clamp_int(read_key(own_dir(), "daily_goal_min", g_own_cache), "30", 5, 600);
}

bool Settings::achievement_popup() const { return own("ach_popup", "1") != "0"; }

std::string Settings::data_dir() const { return home_dir() + "/.typix-reader"; }
std::string Settings::cache_dir() const { return data_dir() + "/cache"; }
std::string Settings::weread_dir() const { return data_dir() + "/weread"; }
std::string Settings::stats_path() const { return data_dir() + "/reading_stats.txt"; }
std::string Settings::achievements_path() const { return data_dir() + "/achievements.txt"; }
std::string Settings::state_path() const { return data_dir() + "/state.json"; }

void Settings::ensure_dirs() const {
    ensure_dir_path(library_dir());
    ensure_dir_path(data_dir());
    ensure_dir_path(cache_dir());
    ensure_dir_path(weread_dir());
    ensure_dir_path(bookmarks_dir());
    ensure_dir_path(annotations_dir());
}
