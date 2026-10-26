#pragma once
// sbmmount 与 app 侧共用的**纯逻辑**:参数白名单、密码转义、挂载选项串拼装。
//
// 为什么抽出来:密码里的 ',' 和 '\' 会被内核的 cifs_parse_mount_options 当分隔符 /
// 转义符,不转义就等于让密码把 mount 数据拆开(能塞进 uid=0 之类的键)。这是整条 SMB
// 通路里唯一靠字符串正确性吃饭的地方,必须能脱开 root、脱开内核单独验 ——
// tests/smb_options_test.cpp 直接把这几个函数编进去测。
//
// 函数都是 static inline:tools/sbmmount.c(C99)和 app 侧(C++17)各编一份,互不冲突,
// 也不会因为「某个 TU 里没用上」而报 -Wunused-function。
//
// 注意 `SMB_` 前缀在本工程内没有别人用,但这里仍然不用命名空间 —— 这份头文件要给 C 编。
#include <stddef.h>
#include <stdio.h>
#include <string.h>

// 密码最长多少字节。防止有人往 sbmmount 的 stdin 里灌几个 G。
#define SMB_MAX_PASSWORD 1024

// 挂载点必须落在调用者家目录下的这个子路径里。
#define SMB_MNT_SUBDIR "/.typix-streamplayer/mnt"

// 允许的 SMB 方言。空串 = 交给内核默认(6.12 上是 SMB3.1.1)。
// 老 NAS 只给 SMB1 时要显式选 "1.0"(内核 CONFIG_CIFS_ALLOW_INSECURE_LEGACY 已开)。
static inline int smb_version_ok(const char *vers) {
    static const char *const versions[] = {"", "1.0", "2.0", "2.1", "3.0", "3.02", "3.1.1", NULL};
    for(size_t i = 0; versions[i]; ++i)
        if(strcmp(vers, versions[i]) == 0) return 1;
    return 0;
}

// 允许出现在 share/user/domain 里的字节。故意保守:这些值最终会拼进逗号分隔的
// mount 数据,所以逗号、反斜杠、斜杠一律不允许出现。
static inline int smb_sane(const char *s, size_t maxlen) {
    size_t n = strlen(s);
    if(n == 0 || n > maxlen) return 0;
    for(size_t i = 0; i < n; ++i) {
        unsigned char c = (unsigned char)s[i];
        if(c < 0x20 || c == 0x7f || c == ',' || c == '\\' || c == '/' || c == '\'') return 0;
    }
    return 1;
}

// host 另允许 '.'(域名)和 [] / ':'(IPv6 字面量)。
static inline int smb_sane_host(const char *s) {
    size_t n = strlen(s);
    if(n == 0 || n > 255) return 0;
    for(size_t i = 0; i < n; ++i) {
        unsigned char c = (unsigned char)s[i];
        int ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                 c == '.' || c == '-' || c == '_' || c == ':' || c == '[' || c == ']';
        if(!ok) return 0;
    }
    return 1;
}

// 把密码里的 ',' 和 '\' 按 cifs 约定转义后写进 out。返回 0 表示遇到了没法编码的
// 控制字符 —— 调用方必须**拒绝**这次挂载,而不是瞎编一个密码出来试。
static inline int smb_escape_password(char *out, size_t cap, const char *password) {
    size_t o = 0;
    for(size_t i = 0; password[i]; ++i) {
        unsigned char c = (unsigned char)password[i];
        const char *enc = NULL;
        char buf[3];
        if(c == ',' || c == '\\') {
            buf[0] = '\\';
            buf[1] = (char)c;
            buf[2] = '\0';
            enc = buf;
        } else if(c < 0x20 || c == 0x7f) {
            return 0;
        } else {
            buf[0] = (char)c;
            buf[1] = '\0';
            enc = buf;
        }
        size_t len = strlen(enc);
        if(o + len + 1 > cap) return 0;
        memcpy(out + o, enc, len);
        o += len;
    }
    out[o] = '\0';
    return 1;
}

static inline int smb_append(char *out, size_t cap, const char *s) {
    size_t o = strlen(out), n = strlen(s);
    if(o + n + 1 > cap) return 0;
    memcpy(out + o, s, n + 1);
    return 1;
}

// 拼 mount(2) 的数据串。escaped_password 必须是 smb_escape_password 的输出。
// 返回 0 = 长度不够(调用方用够大的缓冲就永远不会发生,但别忍着截断)。
static inline int smb_build_options(char *out, size_t cap, const char *user,
                                    const char *escaped_password, const char *ip, unsigned uid,
                                    unsigned gid, const char *domain, const char *vers) {
    char head[2048];
    int n = snprintf(head, sizeof head,
                     "username=%s,password=%s,ip=%s,uid=%u,gid=%u,"
                     "file_mode=0644,dir_mode=0755,iocharset=utf8,noserverino",
                     user, escaped_password, ip, uid, gid);
    if(n < 0 || (size_t)n >= sizeof head) return 0;
    out[0] = '\0';
    if(!smb_append(out, cap, head)) return 0;
    if(domain[0]) {
        char tail[300];
        int m = snprintf(tail, sizeof tail, ",domain=%s", domain);
        if(m < 0 || (size_t)m >= sizeof tail) return 0;
        if(!smb_append(out, cap, tail)) return 0;
    }
    if(vers[0]) {
        char tail[32];
        int m = snprintf(tail, sizeof tail, ",vers=%s", vers);
        if(m < 0 || (size_t)m >= sizeof tail) return 0;
        if(!smb_append(out, cap, tail)) return 0;
    }
    return 1;
}
