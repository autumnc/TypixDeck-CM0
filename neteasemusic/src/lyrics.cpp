#include "api.h"

#include <cctype>
#include <cstdlib>

namespace {

// 对应 Go 版的 strings.TrimSpace。ASCII 空白就够了 —— 歌词里不会有全角空格。
std::string trim(const std::string &text) {
    size_t begin = 0;
    size_t end = text.size();
    while(begin < end) {
        const unsigned char c = (unsigned char)text[begin];
        if(c != ' ' && c != '\t' && c != '\n' && c != '\r' && c != '\v' && c != '\f') break;
        begin++;
    }
    while(end > begin) {
        const unsigned char c = (unsigned char)text[end - 1];
        if(c != ' ' && c != '\t' && c != '\n' && c != '\r' && c != '\v' && c != '\f') break;
        end--;
    }
    return text.substr(begin, end - begin);
}

int parse_uint(const std::string &text) {
    if(text.empty()) return 0;
    return (int)strtol(text.c_str(), nullptr, 10);
}

// raw[pos] 必须是 '['。成功时把 pos 推到 ']' 后面,并填好这一处时间戳。
bool match_stamp(const std::string &raw, size_t &pos, int &time_ms) {
    if(pos >= raw.size() || raw[pos] != '[') return false;

    size_t i = pos + 1;
    const size_t minute_start = i;
    while(i < raw.size() && isdigit((unsigned char)raw[i])) i++;
    const size_t minute_len = i - minute_start;
    if(minute_len < 1 || minute_len > 2) return false;   // \d{1,2}
    if(i >= raw.size() || raw[i] != ':') return false;
    i++;

    const size_t second_start = i;
    while(i < raw.size() && isdigit((unsigned char)raw[i])) i++;
    if(i - second_start != 2) return false;              // \d{2}
    if(i >= raw.size() || raw[i] != ']') {
        if(!(i < raw.size() && raw[i] == '.')) return false;
        i++;
        const size_t frac_start = i;
        while(i < raw.size() && isdigit((unsigned char)raw[i])) i++;
        const size_t frac_len = i - frac_start;
        if(frac_len < 1 || frac_len > 3) return false;   // (?:\.\d{1,3})?
        if(i >= raw.size() || raw[i] != ']') return false;
        std::string frac = raw.substr(frac_start, frac_len);
        while(frac.size() < 3) frac += '0';
        time_ms = parse_uint(frac.substr(0, 3));
    } else {
        time_ms = 0;
    }

    const int minute = parse_uint(raw.substr(minute_start, minute_len));
    const int second = parse_uint(raw.substr(second_start, 2));
    time_ms += (minute * 60 + second) * 1000;
    pos = i + 1;
    return true;
}

}  // namespace

std::vector<LyricLine> parse_lyrics(const std::string &text) {
    std::vector<LyricLine> lines;
    size_t pos = 0;
    while(pos <= text.size()) {
        const size_t nl = text.find('\n', pos);
        const std::string raw =
            trim(text.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos));
        if(nl == std::string::npos) pos = text.size() + 1;
        else pos = nl + 1;

        // 大括号开头的是网易云的元信息行(作词/作曲那类),不当歌词。
        if(raw.empty() || raw[0] == '{') continue;

        // 先扫一遍时间戳,顺便记下正文 —— 正文是整行去掉所有时间戳再 trim。
        // 一行挂多个时间戳时它们共用同一段正文。
        std::vector<int> stamps;
        std::string body;
        size_t cursor = 0;
        while(cursor < raw.size()) {
            if(raw[cursor] == '[') {
                size_t stamp_end = cursor;
                int time_ms = 0;
                if(match_stamp(raw, stamp_end, time_ms)) {
                    stamps.push_back(time_ms);
                    cursor = stamp_end;
                    continue;
                }
            }
            body += raw[cursor];
            cursor++;
        }
        body = trim(body);
        if(stamps.empty() || body.empty()) continue;

        for(int time_ms : stamps) lines.push_back(LyricLine{time_ms, body});
    }
    return lines;
}

int active_lyric_index(const std::vector<LyricLine> &lines, int position_ms) {
    if(lines.empty()) return -1;
    int index = 0;
    for(size_t i = 0; i < lines.size(); i++) {
        if(lines[i].time_ms > position_ms) break;
        index = (int)i;
    }
    return index;
}
