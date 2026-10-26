// sbmmount —— TypixDeck 上「把 CIFS 共享挂进自己目录」的专用 root 助手。
//
// 设备上刻意没装 cifs-utils(它会拖进 samba-libs / mit-krb5-libs / talloc /
// libkeyutils)。内核侧已经完全够用:CONFIG_CIFS=m 且 SHA256/SHA512/AES/GCM 内建,
// `fs-cifs` modalias 使 mount(2) 自己触发 cifs.ko 加载。所以这里直接调系统调用,
// 不依赖任何库。
//
// 它不是 setuid,而是被 /etc/sudoers.d/30-typix-smb 授了 NOPASSWD 的普通程序:
//   ywz ALL=(root) NOPASSWD: /usr/local/libexec/sbmmount
// 因此**必须假定参数是敌意的**,自己把能做的事收紧:
//   * 子命令只有 mount/umount;
//   * 挂载点必须落在**调用者**(SUDO_UID)家目录下的 .typix-streamplayer/mnt/ 里,
//     且 realpath 之后仍在那儿(挡 ../ 与符号链接绕行);
//   * fstype 写死 cifs,flags 写死 MS_NOSUID|MS_NODEV|MS_NOEXEC;
//   * host/share/user/domain/vers 一律过字符白名单,不进 shell(全程无 exec)。
//
// 密码从 **stdin** 读,不进 argv —— 否则 ps 里能看见。它最终必须作为 mount 数据
// 的一部分交给内核(cifs 就是这么工作的),但 mount 数据不经 /proc/*/cmdline。
//
//   sbmmount mount <host> <share> <mntpoint> <user> <domain> <vers>
//       <domain> 可为空串;密码从 stdin 读到 EOF 或第一个换行。
//   sbmmount umount <mntpoint>
//
// 退出码:0 成功;1 用法错;2 参数不合法;3 系统调用失败(错误在 stderr)。

#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <limits.h>
#include <netdb.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

// 参数白名单 / 密码转义 / 选项串拼装都在这儿:那几个函数是「靠字符串正确性吃饭」的
// 部分,和 app 侧共用一份,由 tests/smb_options_test.cpp 单独验。
#include "../include/smb_options.h"

static void fail_usage(void) {
    fprintf(stderr,
            "usage: sbmmount mount <host> <share> <mntpoint> <user> <domain> <vers>\n"
            "       sbmmount umount <mntpoint>\n"
            "  (mount 的密码从 stdin 读,<domain> 可为空串)\n");
}

// 调用者(经 sudo)的 uid/gid;拿不到就说明没通过 sudo 跑,直接拒绝 —— 这个程序
// 本来也只为 sudo 而生。
static int caller_ids(uid_t *uid, gid_t *gid) {
    const char *u = getenv("SUDO_UID");
    const char *g = getenv("SUDO_GID");
    if(!u || !*u || !g || !*g) return 0;
    char *end = NULL;
    unsigned long uv = strtoul(u, &end, 10);
    if(end == u || *end) return 0;
    unsigned long gv = strtoul(g, &end, 10);
    if(end == g || *end) return 0;
    *uid = (uid_t)uv;
    *gid = (gid_t)gv;
    return 1;
}

// mountpoint 的 realpath 是否落在 <caller_home>/.typix-streamplayer/mnt/ 之下。
static int mountpoint_allowed(const char *mntpoint, const struct passwd *pw) {
    char resolved[PATH_MAX];
    if(realpath(mntpoint, resolved) == NULL) {
        fprintf(stderr, "sbmmount: 挂载点不存在或无法解析: %s\n", mntpoint);
        return 0;
    }
    char prefix[PATH_MAX];
    int n = snprintf(prefix, sizeof prefix, "%s%s", pw->pw_dir, SMB_MNT_SUBDIR);
    if(n < 0 || (size_t)n >= sizeof prefix) return 0;
    size_t plen = (size_t)n;
    if(strncmp(resolved, prefix, plen) != 0) {
        fprintf(stderr, "sbmmount: 挂载点必须在 %s/ 之下: %s\n", prefix, resolved);
        return 0;
    }
    // 前缀之后要么是结束(不该发生),要么是 '/',挡掉 "mnt" 与 "mntfoo" 这种前缀混淆。
    if(resolved[plen] != '/') {
        fprintf(stderr, "sbmmount: 挂载点必须在 %s/ 之下: %s\n", prefix, resolved);
        return 0;
    }
    return 1;
}

static int do_mount(char **argv, const struct passwd *pw, uid_t uid, gid_t gid) {
    const char *host = argv[0], *share = argv[1], *mntpoint = argv[2];
    const char *user = argv[3], *domain = argv[4], *vers = argv[5];

    if(!smb_sane_host(host)) { fprintf(stderr, "sbmmount: host 不合法\n"); return 2; }
    if(!smb_sane(share, 255)) { fprintf(stderr, "sbmmount: share 不合法\n"); return 2; }
    if(!smb_sane(user, 255)) { fprintf(stderr, "sbmmount: user 不合法\n"); return 2; }
    if(domain[0] && !smb_sane(domain, 255)) { fprintf(stderr, "sbmmount: domain 不合法\n"); return 2; }
    if(!smb_version_ok(vers)) {
        fprintf(stderr, "sbmmount: vers 不合法(可用空,1.0,2.0,2.1,3.0,3.02,3.1.1)\n");
        return 2;
    }

    if(!mountpoint_allowed(mntpoint, pw)) return 2;
    struct stat st;
    if(stat(mntpoint, &st) != 0 || !S_ISDIR(st.st_mode)) {
        fprintf(stderr, "sbmmount: 挂载点不是目录: %s\n", mntpoint);
        return 2;
    }

    char password[SMB_MAX_PASSWORD * 2 + 1];
    size_t plen = 0;
    for(;;) {
        char buf[256];
        ssize_t n = read(STDIN_FILENO, buf, sizeof buf);
        if(n < 0) {
            if(errno == EINTR) continue;
            fprintf(stderr, "sbmmount: 读取密码失败: %s\n", strerror(errno));
            return 3;
        }
        if(n == 0) break;
        for(ssize_t i = 0; i < n; ++i) {
            if(buf[i] == '\n') { n = i; goto done_reading; }
            if(plen >= SMB_MAX_PASSWORD) {
                fprintf(stderr, "sbmmount: 密码过长\n");
                return 2;
            }
            password[plen++] = buf[i];
        }
    }
done_reading:
    password[plen] = '\0';

    // 主机名先在这里解析成 ip=,免得内核去走 dns_resolver upcall(设备上那条路没配)。
    char ip[INET6_ADDRSTRLEN];
    {
        struct addrinfo hints, *res = NULL;
        memset(&hints, 0, sizeof hints);
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        int rc = getaddrinfo(host, NULL, &hints, &res);
        if(rc != 0 || res == NULL) {
            fprintf(stderr, "sbmmount: 无法解析主机 %s: %s\n", host, gai_strerror(rc));
            if(res) freeaddrinfo(res);
            return 3;
        }
        ip[0] = '\0';
        for(struct addrinfo *it = res; it; it = it->ai_next) {
            void *addr = it->ai_family == AF_INET
                             ? (void *)&((struct sockaddr_in *)it->ai_addr)->sin_addr
                             : (void *)&((struct sockaddr_in6 *)it->ai_addr)->sin6_addr;
            if(inet_ntop(it->ai_family, addr, ip, sizeof ip) != NULL) break;
        }
        freeaddrinfo(res);
        if(ip[0] == '\0') {
            fprintf(stderr, "sbmmount: 主机 %s 没有可用的 IP\n", host);
            return 3;
        }
    }

    char escaped[SMB_MAX_PASSWORD * 2 + 1];
    if(!smb_escape_password(escaped, sizeof escaped, password)) {
        fprintf(stderr, "sbmmount: 密码含控制字符,无法编码;请改用一个不含控制字符的密码\n");
        return 2;
    }
    memset(password, 0, sizeof password);

    char source[512];
    snprintf(source, sizeof source, "//%s/%s", ip, share);

    char options[4096];
    if(!smb_build_options(options, sizeof options, user, escaped, ip, (unsigned)uid, (unsigned)gid,
                          domain, vers)) {
        fprintf(stderr, "sbmmount: 挂载选项过长\n");
        return 2;
    }
    memset(escaped, 0, sizeof escaped);

    if(mount(source, mntpoint, "cifs", MS_NOSUID | MS_NODEV | MS_NOEXEC, options) != 0) {
        int e = errno;
        fprintf(stderr, "sbmmount: 挂载 %s 到 %s 失败: %s\n", source, mntpoint, strerror(e));
        if(e == ENODEV)
            fprintf(stderr, "  (内核没有 cifs 支持?试试 sudo modprobe cifs)\n");
        else if(e == EPERM || e == EACCES)
            fprintf(stderr, "  (认证被拒:用户名/密码/域,或服务器要求的方言;"
                            "若没通过 root 运行也会是它)\n");
        else if(e == EHOSTUNREACH || e == ETIMEDOUT || e == ECONNREFUSED)
            fprintf(stderr, "  (连不上服务器:检查地址、端口 445 是否可达)\n");
        else if(e == EBUSY)
            fprintf(stderr, "  (该挂载点已被占用)\n");
        return 3;
    }
    return 0;
}

static int do_umount(char **argv, const struct passwd *pw) {
    const char *mntpoint = argv[0];
    if(!mountpoint_allowed(mntpoint, pw)) return 2;
    // 有进程还开着共享里的文件(播放器刚关、缩略图还在读)时 umount 会 EBUSY。
    // MNT_DETACH 是惰性的:立刻把挂载点从命名空间摘掉,等最后一个使用者放手再真正
    // 回收。这里先试正常的,EBUSY 再退到 detach。
    for(int attempt = 0; attempt < 3; ++attempt) {
        if(umount2(mntpoint, 0) == 0) return 0;
        int e = errno;
        if(e == EINVAL || e == ENOENT) {
            fprintf(stderr, "sbmmount: %s 没有挂载\n", mntpoint);
            return 3;
        }
        if(e != EBUSY) {
            fprintf(stderr, "sbmmount: 卸载 %s 失败: %s\n", mntpoint, strerror(e));
            return 3;
        }
        usleep(200000);
    }
    if(umount2(mntpoint, MNT_DETACH) != 0) {
        fprintf(stderr, "sbmmount: 卸载 %s 失败: %s\n", mntpoint, strerror(errno));
        return 3;
    }
    return 0;
}

int main(int argc, char **argv) {
    if(argc < 2) { fail_usage(); return 1; }

    uid_t uid = 0;
    gid_t gid = 0;
    if(!caller_ids(&uid, &gid)) {
        fprintf(stderr, "sbmmount: 必须通过 sudo 运行(找不到 SUDO_UID/SUDO_GID)\n");
        return 2;
    }
    struct passwd *pw = getpwuid(uid);
    if(pw == NULL) {
        fprintf(stderr, "sbmmount: 找不到 uid %u 对应的用户\n", (unsigned)uid);
        return 2;
    }

    if(strcmp(argv[1], "mount") == 0) {
        if(argc != 8) { fail_usage(); return 1; }
        return do_mount(argv + 2, pw, uid, gid);
    }
    if(strcmp(argv[1], "umount") == 0) {
        if(argc != 3) { fail_usage(); return 1; }
        return do_umount(argv + 2, pw);
    }
    fail_usage();
    return 1;
}
