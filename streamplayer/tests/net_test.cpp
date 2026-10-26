// c1:: 的两条纯函数:URL 编码与 origin 解析。origin() 是跨服务器拒绝的依据
// (emby_client 的 fetch() 拿它比对),所以拒绝矩阵要盯死。
#include "net.h"

#include <iostream>
#include <string>

namespace {
int failures = 0;

void expect(bool cond, const std::string &name) {
    if (!cond) {
        std::cerr << "FAIL: " << name << '\n';
        ++failures;
    }
}

void expect_eq(const std::string &got, const std::string &want, const std::string &name) {
    if (got != want) {
        std::cerr << "FAIL: " << name << ": got \"" << got << "\", want \"" << want << "\"\n";
        ++failures;
    }
}

void expect_throw(const std::string &url, const std::string &name) {
    bool threw = false;
    try {
        c1::origin(url);
    } catch (const std::exception &) {
        threw = true;
    }
    expect(threw, name);
}
}  // namespace

int main() {
    // ---- encode ----
    expect_eq(c1::encode("abcXYZ019-_.~"), "abcXYZ019-_.~", "unreserved passes through");
    expect_eq(c1::encode(" "), "%20", "space");
    expect_eq(c1::encode("/"), "%2F", "slash");
    expect_eq(c1::encode("a&b=c"), "a%26b%3Dc", "query metacharacters");
    expect_eq(c1::encode("+"), "%2B", "plus is not a space");
    expect_eq(c1::encode("中"), "%E4%B8%AD", "UTF-8 bytes are percent-encoded");
    expect_eq(c1::encode(std::string("\x01\xff", 2)), "%01%FF", "hex is uppercase");

    // ---- origin: 接受 ----
    expect_eq(c1::origin("http://host:8096"), "http://host:8096", "host with port");
    expect_eq(c1::origin("http://host/"), "http://host", "trailing slash dropped");
    expect_eq(c1::origin("https://host:8920/emby/x?y=1"), "https://host:8920", "path and query dropped");
    expect_eq(c1::origin("http://192.168.50.9:8096"), "http://192.168.50.9:8096", "bare ipv4");

    // ---- origin: 拒绝 ----
    expect_throw("ftp://host", "non-http scheme");
    expect_throw("host:8096", "missing scheme");
    expect_throw("http://", "empty host");
    expect_throw("http://user@host", "userinfo refused");
    expect_throw("http://host?a=1", "query in origin refused");
    expect_throw("http://host#frag", "fragment in origin refused");
    expect_throw("http://ho st", "space in address refused");
    expect_throw("http://host\r\nX: 1", "CRLF injection refused");

    // 跨服务器比对正是靠 origin() 的返回值:同 origin 的路径全等,不同 origin 不等。
    expect(c1::origin("http://a:1/x") == c1::origin("http://a:1/y"), "same origin from different paths");
    expect(c1::origin("http://a:1") != c1::origin("http://a:2"), "port distinguishes origin");

    if (failures) return 1;
    std::cout << "c1:: encode/origin: unreserved set, percent-encoding and origin rejection matrix passed\n";
    return 0;
}
