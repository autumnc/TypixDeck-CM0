#include "media.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>

namespace fs = std::filesystem;

namespace {

std::string lower_ascii(std::string text) {
    for(char &c : text) c = (char)std::tolower((unsigned char)c);
    return text;
}

std::string extension_of(const std::string &name) {
    const size_t dot = name.rfind('.');
    if(dot == std::string::npos) return "";
    return lower_ascii(name.substr(dot));
}

bool valid_name_sidecar(const std::string &text) {
    if(text.empty() || text.size() > 4096) return false;
    if(text.find('\n') != std::string::npos) return false;
    if(text.find('\r') != std::string::npos) return false;
    if(text.find('\0') != std::string::npos) return false;
    for(size_t i = 0; i < text.size(); i++) {
        const unsigned char c = (unsigned char)text[i];
        // 只要有一点像截断过的 UTF-8,就当这个 sidecar 坏了,回去用文件名。
        if(c >= 0x80) {
            size_t need = 0;
            if((c & 0xE0) == 0xC0) need = 2;
            else if((c & 0xF0) == 0xE0) need = 3;
            else if((c & 0xF8) == 0xF0) need = 4;
            else return false;
            if(i + need > text.size()) return false;
            for(size_t k = 1; k < need; k++)
                if(((unsigned char)text[i + k] & 0xC0) != 0x80) return false;
            i += need - 1;
        }
    }
    return true;
}

std::string trim(const std::string &text) {
    size_t begin = 0;
    size_t end = text.size();
    while(begin < end && (text[begin] == ' ' || text[begin] == '\t' || text[begin] == '\n' ||
                          text[begin] == '\r'))
        begin++;
    while(end > begin && (text[end - 1] == ' ' || text[end - 1] == '\t' || text[end - 1] == '\n' ||
                          text[end - 1] == '\r'))
        end--;
    return text.substr(begin, end - begin);
}

}  // namespace

bool is_supported_music_file(const std::string &name) {
    const std::string ext = extension_of(name);
    return ext == ".mp3" || ext == ".flac";
}

std::string local_song_title(const std::string &path, const std::string &fallback) {
    std::string name = fallback;
    std::ifstream sidecar(path + ".name", std::ios::binary);
    if(sidecar) {
        std::string data((std::istreambuf_iterator<char>(sidecar)),
                         std::istreambuf_iterator<char>());
        if(valid_name_sidecar(data)) {
            const std::string candidate = trim(data);
            if(!candidate.empty()) name = candidate;
        }
    }
    const std::string ext = extension_of(name);
    if(!ext.empty() && name.size() >= ext.size()) name.resize(name.size() - ext.size());
    return name;
}

std::vector<Song> scan_local_music(const std::string &root) {
    std::vector<Song> songs;
    std::error_code ec;
    if(!fs::exists(root, ec)) return songs;
    fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec);
    const fs::recursive_directory_iterator end;
    while(it != end) {
        const fs::directory_entry entry = *it;
        it.increment(ec);
        if(ec) break;
        if(!entry.is_regular_file(ec)) continue;
        const std::string name = entry.path().filename().string();
        if(!is_supported_music_file(name)) continue;
        Song song;
        song.name = local_song_title(entry.path().string(), name);
        song.path = entry.path().string();
        song.local = true;
        songs.push_back(std::move(song));
    }
    std::stable_sort(songs.begin(), songs.end(), [](const Song &left, const Song &right) {
        const std::string a = lower_ascii(left.path);
        const std::string b = lower_ascii(right.path);
        if(a == b) return left.path < right.path;
        return a < b;
    });
    return songs;
}

int clear_download_cache(const std::string &directory) {
    std::vector<std::string> subdirectories;
    int removed = 0;
    std::error_code ec;
    if(!fs::exists(directory, ec)) return 0;
    fs::recursive_directory_iterator it(directory, fs::directory_options::skip_permission_denied,
                                        ec);
    const fs::recursive_directory_iterator end;
    while(it != end) {
        const fs::directory_entry entry = *it;
        it.increment(ec);
        if(ec) break;
        const std::string path = entry.path().string();
        if(entry.is_directory(ec)) {
            if(entry.path() != fs::path(directory)) subdirectories.push_back(path);
            continue;
        }
        const std::string name = entry.path().filename().string();
        const bool tmp = name.rfind(".netease-", 0) == 0 &&
                         name.size() > 4 && name.compare(name.size() - 4, 4, ".tmp") == 0;
        if(!is_supported_music_file(name) && !tmp) continue;
        if(fs::remove(entry.path(), ec)) removed++;
        ec.clear();
    }
    // 迭代是先父后子,所以倒着删:最深的空目录先走。非空目录删不掉,忽略即可。
    for(auto it2 = subdirectories.rbegin(); it2 != subdirectories.rend(); ++it2)
        fs::remove(*it2, ec);
    return removed;
}

std::string safe_file_name(const std::string &text) {
    std::string out = trim(text);
    for(char &c : out) {
        switch(c) {
        case '/':
        case '\\':
        case ':':
        case '*':
        case '?':
        case '"':
        case '<':
        case '>':
        case '|': c = '_'; break;
        default: break;
        }
    }
    // 按字符(不是字节)截到 80 个。utf8_truncate 会补省略号,文件名里不要那个。
    size_t count = 0;
    size_t i = 0;
    while(i < out.size() && count < 80) {
        const unsigned char c = (unsigned char)out[i];
        size_t len = 1;
        if((c & 0xE0) == 0xC0) len = 2;
        else if((c & 0xF0) == 0xE0) len = 3;
        else if((c & 0xF8) == 0xF0) len = 4;
        if(i + len > out.size()) break;
        i += len;
        count++;
    }
    out.resize(i);
    return trim(out);
}

std::string download_target_path(const std::string &directory, const Song &song) {
    std::string name = safe_file_name(song.name);
    if(!song.artists.empty()) {
        const std::string combined = safe_file_name(song.artists + " - " + song.name);
        if(!combined.empty()) name = combined;
    }
    if(name.empty()) name = std::to_string(song.id);
    std::string album = safe_file_name(song.album);
    if(album.empty()) album = "未知专辑";
    return (fs::path(directory) / album / (name + ".mp3")).string();
}
