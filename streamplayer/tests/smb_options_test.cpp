// SMB 通路里「靠字符串正确性吃饭」的那部分。
//
// 密码里的 ',' 和 '\' 会被内核的 cifs_parse_mount_options 当成 mount 数据的分隔符 /
// 转义符 —— 转错了就等于让密码把选项串拆开(能塞进 uid=0 之类的东西)。而这条路
// 唯一能覆盖它的办法就是脱离 root、脱离内核单独验,所以把 sbmmount 用的那几个纯函数
// 抽到 include/smb_options.h,这里直接编进来测。
//
// 另外一并测 app 侧不碰网络/不碰内核的零件:共享名的目录名换算、助手 argv、/proc/mounts
// 解析、媒体/字幕扩展名判断,以及 validate() 的拒绝文案。
//
// 有意不测 smb::mount()/unmount():那两个会真起 `sudo -n` 子进程。宿主上万一装了助手,
// 测试就会真的去挂一台机器 —— 副作用不该藏在单元测试里。
#include "smb.h"
#include "smb_options.h"

#include <iostream>
#include <string>
#include <vector>

namespace {
int failures = 0;

void expect(bool condition, const char *name) {
    if (!condition) {
        std::cerr << "FAIL: " << name << '\n';
        ++failures;
    }
}

void expect_eq(const std::string &actual, const std::string &expected, const char *name) {
    if (actual != expected) {
        std::cerr << "FAIL: " << name << "\n  实际: " << actual << "\n  期望: " << expected
                  << '\n';
        ++failures;
    }
}

std::string escape(const std::string &password) {
    char buffer[SMB_MAX_PASSWORD * 2 + 1];
    if (!smb_escape_password(buffer, sizeof buffer, password.c_str())) return "<拒绝>";
    return buffer;
}

std::string options(const std::string &user, const std::string &password, const std::string &ip,
                    unsigned uid, unsigned gid, const std::string &domain,
                    const std::string &vers) {
    char escaped[SMB_MAX_PASSWORD * 2 + 1];
    if (!smb_escape_password(escaped, sizeof escaped, password.c_str())) return "<拒绝>";
    char out[4096];
    if (!smb_build_options(out, sizeof out, user.c_str(), escaped, ip.c_str(), uid, gid,
                           domain.c_str(), vers.c_str()))
        return "<装不下>";
    return out;
}

smb::Share share(const std::string &name, const std::string &host, const std::string &s,
                 const std::string &user, const std::string &pass,
                 const std::string &domain = std::string(),
                 const std::string &vers = std::string()) {
    smb::Share out;
    out.name = name;
    out.host = host;
    out.share = s;
    out.user = user;
    out.pass = pass;
    out.domain = domain;
    out.vers = vers;
    return out;
}

void test_password_escaping() {
    expect_eq(escape(""), "", "空密码合法且是空串");
    expect_eq(escape("hunter2"), "hunter2", "普通密码原样");
    // cifs 的约定:',' 和 '\' 前面补一个反斜杠。
    expect_eq(escape("a,b"), "a\\,b", "逗号要转义");
    expect_eq(escape("a\\b"), "a\\\\b", "反斜杠要转义");
    expect_eq(escape("a,\\b"), "a\\,\\\\b", "逗号和反斜杠混在一起");
    expect_eq(escape(","), "\\,", "只有一个逗号");
    expect_eq(escape("\\"), "\\\\", "只有一个反斜杠");
    expect_eq(escape("p@ss w!rd#$%^&*()"), "p@ss w!rd#$%^&*()", "不碰别的符号");
    // 空格是允许的:它在 mount 数据里不特殊,而密码里很常见。
    expect_eq(escape("a b"), "a b", "密码里的空格保留");
    expect_eq(escape("汉字密码"), "汉字密码", "UTF-8 密码保留");

    expect_eq(escape("a\nb"), "<拒绝>", "换行没法编码,拒绝");
    expect_eq(escape("a\tb"), "<拒绝>", "制表符没法编码,拒绝");
    expect_eq(escape(std::string("a") + char(0x7f) + "b"), "<拒绝>", "DEL 拒绝");

    // 缓冲区不够时也要拒绝,而不是截断成另一个密码。
    char tiny[6];
    expect(!smb_escape_password(tiny, sizeof tiny, "abcdefgh"), "缓冲装不下就拒绝");
    expect(smb_escape_password(tiny, sizeof tiny, "abcde"), "正好装满(含结尾 0)");
    // 转义会变长:5 个字符全转义后要 11 字节(含结尾 0),6 字节的缓冲不够。
    expect(!smb_escape_password(tiny, sizeof tiny, ",,,,,"), "转义后变长也要能拒绝");
}

void test_option_string() {
    expect_eq(options("ywz", "pw", "192.168.50.10", 1000, 1000, "", ""),
              "username=ywz,password=pw,ip=192.168.50.10,uid=1000,gid=1000,file_mode=0644,"
              "dir_mode=0755,iocharset=utf8,noserverino",
              "没有 domain/vers 时的完整选项串");
    expect_eq(options("u", "pw", "1.2.3.4", 7, 8, "WORKGROUP", "1.0"),
              "username=u,password=pw,ip=1.2.3.4,uid=7,gid=8,file_mode=0644,dir_mode=0755,"
              "iocharset=utf8,noserverino,domain=WORKGROUP,vers=1.0",
              "domain 和 vers 追加在最后");
    expect_eq(options("u", "a,b", "1.2.3.4", 7, 8, "", ""),
              "username=u,password=a\\,b,ip=1.2.3.4,uid=7,gid=8,file_mode=0644,dir_mode=0755,"
              "iocharset=utf8,noserverino",
              "密码里的逗号在选项串里是转义过的");
    // 只给 vers 不给 domain 也要对(不能少一个逗号或者多一个)。
    expect_eq(options("u", "pw", "ip", 1, 2, "", "3.1.1"),
              "username=u,password=pw,ip=ip,uid=1,gid=2,file_mode=0644,dir_mode=0755,"
              "iocharset=utf8,noserverino,vers=3.1.1",
              "只追加 vers");

    char small[64];
    expect(!smb_build_options(small, sizeof small, "user", "password", "10.0.0.1", 1, 2, "", ""),
           "选项串装不下时拒绝而不是截断");
}

void test_whitelists() {
    expect(smb_sane("media", 255), "普通共享名");
    expect(smb_sane("SMB-Public_2", 255), "大写、减号、下划线、数字");
    expect(smb_sane("a.b", 255), "点可以");
    // 空格是允许的:「My Share」这种共享名很常见,而空格在 mount 数据里不特殊,
    // 真正特殊的是逗号(cifs 的键值分隔符)和反斜杠(转义符)。
    expect(smb_sane("my share", 255), "空格可以");
    expect(smb_sane("共享名", 255), "非 ASCII 可以(只有那几个字符被点名禁掉)");
    expect(!smb_sane("", 255), "空串不行");
    expect(!smb_sane("a,b", 255), "逗号不行");
    expect(!smb_sane("a\\b", 255), "反斜杠不行");
    expect(!smb_sane("a/b", 255), "斜杠不行");
    expect(!smb_sane("a'b", 255), "单引号不行");
    expect(!smb_sane("a\tb", 255), "控制字符不行");
    expect(!smb_sane((std::string("a") + char(0x7f) + "b").c_str(), 255), "DEL 不行");
    expect(!smb_sane(std::string(256, 'a').c_str(), 255), "超长不行");
    expect(smb_sane(std::string(255, 'a').c_str(), 255), "正好 255 可以");

    expect(smb_sane_host("192.168.50.130"), "IPv4");
    expect(smb_sane_host("nas.local"), "主机名");
    expect(smb_sane_host("my_nas-1"), "下划线和减号");
    expect(smb_sane_host("fe80::1"), "IPv6 字面量");
    expect(smb_sane_host("[fe80::1]"), "带方括号的 IPv6");
    expect(!smb_sane_host(""), "空主机不行");
    expect(!smb_sane_host("nas local"), "主机名里不能有空格");
    expect(!smb_sane_host("nas/share"), "主机名里不能有斜杠");
    expect(!smb_sane_host("nas,1"), "主机名里不能有逗号");

    expect(smb_version_ok(""), "空 = 内核默认");
    expect(smb_version_ok("1.0"), "SMB1");
    expect(smb_version_ok("2.1"), "SMB2.1");
    expect(smb_version_ok("3.02"), "SMB3.02");
    expect(smb_version_ok("3.1.1"), "SMB3.1.1");
    expect(!smb_version_ok("9.9"), "不存在的方言拒绝");
    expect(!smb_version_ok("3.1.1,"), "方言后面不能带东西");
    expect(!smb_version_ok("1"), "「1」不是「1.0」");
}

void test_validate() {
    std::string error;
    expect(smb::validate(share("家里的 NAS", "192.168.50.130", "media", "ywz", "pw"), &error),
           "合法共享通过");

    expect(!smb::validate(share("", "h", "s", "u", "pw"), &error), "空名字拒绝");
    expect(error.find("名称") != std::string::npos, "空名字的文案提到名称");
    expect(!smb::validate(share("n", "bad host", "s", "u", "pw"), &error), "坏主机拒绝");
    expect(error.find("主机") != std::string::npos, "坏主机的文案提到主机");
    expect(!smb::validate(share("n", "h", "has,comma", "u", "pw"), &error), "共享名带逗号拒绝");
    expect(error.find("共享名") != std::string::npos, "共享名的文案点名共享名");
    expect(smb::validate(share("n", "h", "My Share", "u", "pw"), &error), "共享名带空格是合法的");
    expect(!smb::validate(share("n", "h", "s", "u", "pw", "", "9.9"), &error), "坏方言拒绝");
    expect(error.find("版本") != std::string::npos, "坏方言的文案提到版本");
    expect(!smb::validate(share("n", "h", "s", "u", "pw\nnext"), &error), "密码带控制字符拒绝");
    expect(error.find("控制字符") != std::string::npos, "控制字符的文案说得清楚");
    expect(smb::validate(share("n", "h", "s", "u", "a,b\\c"), &error), "密码带 , 和 \\ 是合法的");
    expect(smb::validate(share("n", "h", "s", "u", "", "", "1.0"), &error), "空密码合法(SMB 允许)");
}

void test_dir_name() {
    expect_eq(smb::dir_name("192.168.50.130", "media"), "192.168.50.130-media", "IP 加共享名");
    expect_eq(smb::dir_name("NAS.Local", "Videos"), "nas.local-videos", "统一小写");
    expect_eq(smb::dir_name("nas", "My Share"), "nas-my-share", "空格折成减号");
    expect_eq(smb::dir_name("nas", "a/b"), "nas-a-b", "斜杠折成减号");
    // 同一个 (host, share) 每次都算出同一个目录,mounted() 才判得准。
    expect_eq(smb::dir_name("nas", "media"), smb::dir_name("nas", "media"), "可重复");
    expect(smb::dir_name("nas", "media") != smb::dir_name("nas2", "media"), "不同主机会分开");
    expect(smb::dir_name("nas", "media") != smb::dir_name("nas", "media2"), "不同共享会分开");
    expect_eq(smb::dir_name("", ""), "share", "什么都消毒不出来时兜底");
    expect_eq(smb::dir_name("..", ".."), "share", "全是点的时候也不给出 . 或 ..");
    expect(smb::dir_name(std::string(200, 'a'), "s").size() <= 120, "过长的名字会截断");
}

void test_mount_argv() {
    const smb::Share s = share("n", "192.168.50.130", "media", "ywz", "pw", "WORKGROUP", "1.0");
    const std::vector<std::string> args = smb::mount_argv(s, "/home/ywz/mnt/x");
    const std::vector<std::string> expected = {"sudo",    "-n",       "/usr/local/libexec/sbmmount",
                                              "mount",   "192.168.50.130", "media",
                                              "/home/ywz/mnt/x", "ywz",   "WORKGROUP",
                                              "1.0"};
    expect(args == expected, "挂载 argv 逐字正确(密码不在里面)");
    for (const auto &arg : args) expect(arg.find("pw") == std::string::npos, "argv 里不出现密码");

    // 空 domain / vers 要以空串占位,否则 sbmmount 的 argc 校验过不去。
    const smb::Share bare = share("n", "nas", "s", "u", "pw");
    const std::vector<std::string> plain = smb::mount_argv(bare, "/p");
    expect(plain.size() == 10, "argv 长度固定为 10");
    expect(plain[8].empty() && plain[9].empty(), "空 domain/vers 用空串占位");
}

void test_parse_mounts() {
    const std::string text =
        "sysfs /sys sysfs rw,nosuid 0 0\n"
        "/dev/mmcblk0p2 / ext4 rw,relatime 0 0\n"
        "//192.168.50.130/media /home/ywz/.typix-streamplayer/mnt/192.168.50.130-media cifs "
        "rw,nosuid,nodev,noexec 0 0\n"
        "tmpfs /run/user/1000 tmpfs rw 0 0\n";
    const std::set<std::string> points = smb::parse_mounts(text);
    expect(points.size() == 4, "四行都解析出来");
    expect(points.count("/home/ywz/.typix-streamplayer/mnt/192.168.50.130-media") == 1,
           "cifs 挂载点在里面");
    expect(points.count("/") == 1, "根挂载点也在");
    expect(smb::parse_mounts("").empty(), "空输入给空集");
    expect(smb::parse_mounts("garbage\n").empty(), "字段不够的行忽略");
    expect(smb::parse_mounts("dev /mnt/with\\040space tmpfs rw 0 0\n").count("/mnt/with space") == 1,
           "\\040 还原成空格");
}

void test_extensions() {
    expect(smb::is_media("movie.mkv"), "mkv");
    expect(smb::is_media("Movie.MP4"), "大小写不敏感");
    expect(smb::is_media("show.S01E01.m2ts"), "多点取最后一段");
    expect(smb::is_media("song.flac"), "音频也算");
    expect(!smb::is_media("poster.jpg"), "图片不算");
    expect(!smb::is_media("readme"), "没有扩展名不算");
    expect(!smb::is_media("movie.mkv.part"), "半截文件名不算");
    expect(!smb::is_media(".mkv"), "只有扩展名不算");

    expect(smb::is_subtitle("movie.srt"), "srt");
    expect(smb::is_subtitle("movie.VTT"), "vtt 大小写不敏感");
    expect(!smb::is_subtitle("movie.ass"), "ass 不在这次范围里");
}

}  // namespace

int main() {
    test_password_escaping();
    test_option_string();
    test_whitelists();
    test_validate();
    test_dir_name();
    test_mount_argv();
    test_parse_mounts();
    test_extensions();

    if (failures) {
        std::cerr << failures << " 处不符\n";
        return 1;
    }
    std::cout << "SMB: 密码转义/选项串/白名单/目录名/argv/mounts 解析/扩展名 全部通过\n";
    return 0;
}
