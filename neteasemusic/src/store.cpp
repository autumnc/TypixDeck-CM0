#include "store.h"

#include "json_parser.h"
#include "safe_file.h"

#include <cstdio>

const AudioQuality kQualityOptions[] = {
    {"标准 128k", 128000},
    {"较高 192k", 192000},
    {"极高 320k", 320000},
    {"无损 999k", 999000},
};
const int kQualityCount = (int)(sizeof(kQualityOptions) / sizeof(kQualityOptions[0]));

const EQPreset kEqOptions[] = {
    {"关闭", ""},
    {"低音增强", "equalizer=f=80:t=q:w=1:g=5,equalizer=f=160:t=q:w=1:g=3"},
    {"人声", "equalizer=f=1000:t=q:w=1:g=3,equalizer=f=3000:t=q:w=1:g=3"},
    {"高音增强", "equalizer=f=6000:t=q:w=1:g=4,equalizer=f=10000:t=q:w=1:g=3"},
    {"流行",
     "equalizer=f=80:t=q:w=1:g=2,equalizer=f=250:t=q:w=1:g=-1,equalizer=f=1000:t=q:w=1:g=2,"
     "equalizer=f=4000:t=q:w=1:g=3,equalizer=f=10000:t=q:w=1:g=2"},
    {"摇滚",
     "equalizer=f=80:t=q:w=1:g=4,equalizer=f=250:t=q:w=1:g=2,equalizer=f=1000:t=q:w=1:g=-2,"
     "equalizer=f=4000:t=q:w=1:g=3,equalizer=f=8000:t=q:w=1:g=2"},
    {"电子",
     "equalizer=f=60:t=q:w=1:g=5,equalizer=f=120:t=q:w=1:g=3,equalizer=f=1000:t=q:w=1:g=-2,"
     "equalizer=f=6000:t=q:w=1:g=3,equalizer=f=12000:t=q:w=1:g=4"},
    {"爵士",
     "equalizer=f=120:t=q:w=1:g=2,equalizer=f=500:t=q:w=1:g=2,equalizer=f=2000:t=q:w=1:g=1,"
     "equalizer=f=6000:t=q:w=1:g=3"},
    {"古典",
     "equalizer=f=80:t=q:w=1:g=1,equalizer=f=500:t=q:w=1:g=-1,equalizer=f=2000:t=q:w=1:g=2,"
     "equalizer=f=8000:t=q:w=1:g=3,equalizer=f=12000:t=q:w=1:g=2"},
    {"轻柔",
     "equalizer=f=80:t=q:w=1:g=-2,equalizer=f=250:t=q:w=1:g=-1,equalizer=f=1000:t=q:w=1:g=1,"
     "equalizer=f=4000:t=q:w=1:g=1,equalizer=f=10000:t=q:w=1:g=-1"},
    {"夜间",
     "equalizer=f=80:t=q:w=1:g=-4,equalizer=f=160:t=q:w=1:g=-3,equalizer=f=1000:t=q:w=1:g=1,"
     "equalizer=f=4000:t=q:w=1:g=-1,equalizer=f=8000:t=q:w=1:g=-2"},
    {"清晰",
     "equalizer=f=250:t=q:w=1:g=-2,equalizer=f=1000:t=q:w=1:g=1,equalizer=f=3000:t=q:w=1:g=3,"
     "equalizer=f=6000:t=q:w=1:g=2,equalizer=f=10000:t=q:w=1:g=1"},
};
const int kEqCount = (int)(sizeof(kEqOptions) / sizeof(kEqOptions[0]));

int default_quality_index() { return 2; }

int quality_index_for_br(int br) {
    for(int i = 0; i < kQualityCount; i++)
        if(kQualityOptions[i].br == br) return i;
    return default_quality_index();
}

int eq_index_for_filter(const std::string &filter) {
    for(int i = 0; i < kEqCount; i++)
        if(filter == kEqOptions[i].filter) return i;
    return 0;
}

namespace {

// 走 read_whole_file 而不是 JsonValue::loadFromFile:前者会把上次写盘中断留下的
// .tmp/.bak 收拾干净再读,设置和存档正好是最容易被断电打断的那两个文件。
JsonValue read_json(const std::string &path) {
    return JsonValue::parse(read_whole_file(path));
}

JsonValue song_to_json(const Song &song) {
    JsonValue obj = JsonValue::object();
    // 键名和 Go 版 Song 的结构体字段一一对应,别改成 snake_case —— 这样存档能被
    // 原版读,原版的存档这边也读得回来。
    obj.set("ID", JsonValue((double)song.id));
    obj.set("Name", JsonValue(song.name));
    obj.set("Artists", JsonValue(song.artists));
    obj.set("Album", JsonValue(song.album));
    // Go 的 time.Duration 落盘就是纳秒整数。
    obj.set("Duration", JsonValue((double)song.duration_ms * 1000000.0));
    obj.set("URL", JsonValue(song.url));
    obj.set("Path", JsonValue(song.path));
    obj.set("CoverURL", JsonValue(song.cover_url));
    obj.set("Local", JsonValue(song.local));
    return obj;
}

Song song_from_json(const JsonValue &obj) {
    Song song;
    if(!obj.isObject()) return song;
    song.id = (int64_t)obj["ID"].asNumber();
    song.name = obj["Name"].asString();
    song.artists = obj["Artists"].asString();
    song.album = obj["Album"].asString();
    song.duration_ms = (int)(obj["Duration"].asNumber() / 1000000.0);
    song.url = obj["URL"].asString();
    song.path = obj["Path"].asString();
    song.cover_url = obj["CoverURL"].asString();
    song.local = obj["Local"].asBool();
    return song;
}

JsonValue download_to_json(const DownloadTask &task) {
    JsonValue obj = JsonValue::object();
    obj.set("id", JsonValue((double)task.id));
    obj.set("song", song_to_json(task.song));
    obj.set("state", JsonValue((double)(int)task.state));
    obj.set("path", JsonValue(task.path));
    obj.set("error", JsonValue(task.error));
    return obj;
}

DownloadTask download_from_json(const JsonValue &obj) {
    DownloadTask task;
    if(!obj.isObject()) return task;
    task.song = song_from_json(obj["song"]);
    task.id = (int64_t)obj["id"].asNumber();
    if(task.id == 0) task.id = task.song.id;
    const int state = obj["state"].asInt();
    if(state < 0 || state > (int)DownloadState::Failed) task.state = DownloadState::Pending;
    else task.state = (DownloadState)state;
    task.path = obj["path"].asString();
    task.error = obj["error"].asString();
    return task;
}

}  // namespace

bool load_settings(const std::string &path, StoredSettings &out, std::string &err) {
    if(!file_exists(path)) return true;
    const JsonValue root = read_json(path);
    if(!root.isObject()) {
        err = "设置文件解析失败";
        return false;
    }
    if(root.has("quality_br")) out.quality_br = kQualityOptions[quality_index_for_br(
        root["quality_br"].asInt())].br;
    if(root.has("eq")) out.eq = root["eq"].asInt();
    if(out.eq < 0 || out.eq >= kEqCount) out.eq = 0;
    if(root.has("font_size")) out.font_size = root["font_size"].asInt();
    return true;
}

bool save_settings(const std::string &path, const StoredSettings &settings, std::string &err) {
    JsonValue root = JsonValue::object();
    root.set("quality_br", JsonValue(settings.quality_br));
    root.set("eq", JsonValue(settings.eq));
    root.set("font_size", JsonValue(settings.font_size));
    if(!JsonValue::saveToFile(path, root)) {
        err = "设置写入失败";
        return false;
    }
    return true;
}

bool load_queue(const std::string &path, StoredQueue &out, std::string &err) {
    out.songs.clear();
    out.current = -1;
    if(!file_exists(path)) return true;
    const JsonValue root = read_json(path);
    if(!root.isObject() || !root["queue"].isArray()) {
        err = "播放列表解析失败";
        return false;
    }
    const JsonValue &list = root["queue"];
    out.songs.reserve(list.size());
    for(size_t i = 0; i < list.size(); i++) out.songs.push_back(song_from_json(list[i]));
    if(out.songs.empty()) return true;
    out.current = root["current"].asInt(0);
    if(out.current < 0 || out.current >= (int)out.songs.size()) out.current = 0;
    return true;
}

bool save_queue(const std::string &path, const std::vector<Song> &songs, int current,
                std::string &err) {
    if(songs.empty()) {
        remove_file_if_exists(path);
        return true;
    }
    if(current < 0 || current >= (int)songs.size()) current = 0;
    JsonValue list = JsonValue::array();
    for(const Song &song : songs) list.pushBack(song_to_json(song));
    JsonValue root = JsonValue::object();
    root.set("queue", list);
    root.set("current", JsonValue(current));
    if(!JsonValue::saveToFile(path, root)) {
        err = "播放列表写入失败";
        return false;
    }
    return true;
}

int load_volume(const std::string &path, int fallback) {
    if(!file_exists(path)) return fallback;
    const JsonValue root = read_json(path);
    if(!root.isObject() || !root.has("volume")) return fallback;
    const int volume = root["volume"].asInt(fallback);
    if(volume < 0) return 0;
    if(volume > 100) return 100;
    return volume;
}

bool save_volume(const std::string &path, int volume) {
    if(volume < 0) volume = 0;
    if(volume > 100) volume = 100;
    JsonValue root = JsonValue::object();
    root.set("volume", JsonValue(volume));
    return JsonValue::saveToFile(path, root);
}

bool load_downloads(const std::string &path, std::vector<DownloadTask> &out, std::string &err) {
    out.clear();
    if(!file_exists(path)) return true;
    const JsonValue root = read_json(path);
    if(!root.isObject() || !root["tasks"].isArray()) {
        err = "下载队列解析失败";
        return false;
    }
    const JsonValue &list = root["tasks"];
    for(size_t i = 0; i < list.size(); i++) {
        DownloadTask task = download_from_json(list[i]);
        if(task.id == 0 || task.state == DownloadState::Done) continue;
        // 上次没跑完的(active)算没开始,重新排队;失败状态保留,等用户点重试。
        if(task.state != DownloadState::Failed) {
            task.state = DownloadState::Pending;
            task.error.clear();
        }
        out.push_back(std::move(task));
    }
    return true;
}

bool save_downloads(const std::string &path, const std::vector<DownloadTask> &tasks,
                    std::string &err) {
    JsonValue list = JsonValue::array();
    for(const DownloadTask &task : tasks) {
        if(task.state == DownloadState::Done) continue;
        list.pushBack(download_to_json(task));
    }
    if(list.size() == 0) {
        remove_file_if_exists(path);
        return true;
    }
    JsonValue root = JsonValue::object();
    root.set("tasks", list);
    if(!JsonValue::saveToFile(path, root)) {
        err = "下载队列写入失败";
        return false;
    }
    return true;
}
