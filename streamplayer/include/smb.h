#pragma once
#include <set>
#include <string>
#include <vector>

// SMB 网络共享(内核 CIFS 挂载式)。
//
// 为什么不直接让 ffmpeg 去读 smb://:设备上那个 ffmpeg 6.1.6 没编 smb 协议;而且
// 「自己拉字节喂管道」这条路也不行 —— 管道不可 seek,拖进度条就废了。挂成本地目录
// 之后一切都是本地文件,跳转用 -ss、时长用 ffprobe,app 侧几乎不写网络代码。
//
// 挂载要 root,所以走一个自写的助手 /usr/local/libexec/sbmmount,由
// /etc/sudoers.d/30-typix-smb 授 NOPASSWD(见 scripts/install-smb-root.sh)。助手能
// 干的只有一件事:把 ywz 指定的 cifs 共享挂进 ywz 自己家目录下的 mnt/ 里。
namespace smb {

struct Share {
    std::string name;    // 界面上的显示名(与连接参数无关,只用来认人)
    std::string host;    // 主机名或 IP
    std::string share;   // 共享名
    std::string user;
    std::string pass;
    std::string domain;  // 可空
    std::string vers;    // 可空 = 内核默认(6.12 上是 SMB3.1.1),老 NAS 可能要 "1.0"
};

// 共享列表存 ~/.typix-streamplayer/smb.json(0600,原子写)。文件不存在/读坏了 = 空表。
std::vector<Share> load();
// 写盘失败(比如家目录不可写)返回 false。
bool save(const std::vector<Share> &shares);

// 挂载点根目录,顺带建好:$HOME/.typix-streamplayer/mnt
std::string mount_root();
// 某个共享的挂载点。<host>-<share> 消毒后的名字 —— 同一个 (host, share) 每次都算出
// 同一个目录,所以 mounted() 判得准;不同的共享不会撞。
std::string mount_point(const Share &share);
// /proc/mounts 里有没有这个挂载点。
bool mounted(const std::string &point);

// 参数合法性(不碰网络、不碰内核),助手那套白名单在这边先过一遍是为了给出人话而不是
// 让 sudo 去报错。不合法时 *error 是给用户看的原因。
bool validate(const Share &share, std::string *error);

// 助手装好没有(scripts/install-smb-root.sh 干的事)。没装就别白起 sudo 了。
bool helper_installed();

// 真正挂/卸:起 `sudo -n /usr/local/libexec/sbmmount …` 子进程,密码走子进程 stdin
// (不进 argv,否则 ps 里能看见)。**会阻塞**(含超时),调用方放后台线程。
// 失败时 *error 是助手 stderr 的第一行,或者一句替代说明。
bool mount(const Share &share, std::string *error);
bool unmount(const std::string &point, std::string *error);

// 目录里的一项。
struct Entry {
    std::string name;
    bool directory = false;
};

// 列目录:目录在前、可播的媒体文件在后,各自按名字排序,跳过隐藏文件和别的类型。
// 打不开(共享断了、权限不够)就返回空表。
std::vector<Entry> list_dir(const std::string &path);
// 扩展名看是不是可播的媒体 / 是不是字幕。
bool is_media(const std::string &name);
bool is_subtitle(const std::string &name);

// ---- 给测试用的零件(上面那些的实现就在这几个函数上)-------------------------
std::string dir_name(const std::string &host, const std::string &share);
std::vector<std::string> mount_argv(const Share &share, const std::string &point);
std::set<std::string> parse_mounts(const std::string &text);

}  // namespace smb
