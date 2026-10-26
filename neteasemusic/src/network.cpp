#include "network.h"

#include <arpa/inet.h>
#include <cstdlib>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/socket.h>

const char *const kErrOffline = "网络无连接";

namespace {

// 只认可路由的 IPv4:不要回环、不要 169.254/16 那类链路本地地址。
bool usable_ipv4(const struct sockaddr_in *addr) {
    const uint32_t host = ntohl(addr->sin_addr.s_addr);
    if(host == 0) return false;
    if((host & 0xff000000u) == 0x7f000000u) return false;  // 127/8
    if((host & 0xffff0000u) == 0xa9fe0000u) return false;  // 169.254/16
    return true;
}

}  // namespace

bool network_available() {
    if(const char *forced = getenv("NETEASE_OFFLINE")) {
        if(*forced && *forced != '0') return false;
    }
    struct ifaddrs *head = nullptr;
    if(getifaddrs(&head) != 0) return false;
    bool online = false;
    for(struct ifaddrs *it = head; it != nullptr && !online; it = it->ifa_next) {
        if(it->ifa_addr == nullptr || it->ifa_addr->sa_family != AF_INET) continue;
        if((it->ifa_flags & IFF_UP) == 0) continue;
        if((it->ifa_flags & IFF_LOOPBACK) != 0) continue;
        online = usable_ipv4((const struct sockaddr_in *)it->ifa_addr);
    }
    freeifaddrs(head);
    return online;
}

std::string play_failure_text(const std::string &err) {
    // 只在传输层问题上换成「网络无连接」。httplib 把连不上、DNS 失败、超时都归到
    // 这几类;走到这里说明请求根本没落地,原文对用户没意义。
    static const char *const kTransport[] = {
        "Connection", "connection", "resolve", "Resolve", "timed out", "timeout", "SSL",
    };
    for(const char *needle : kTransport)
        if(err.find(needle) != std::string::npos) return kErrOffline;
    return err;
}
