// 宿主机上的 PTY 冒烟测试。
//
//   cmake -S . -B build-host -DLVGLTERM_BUILD_TESTS=ON && cmake --build build-host
//   ./build-host/pty_test
//
// 它真起 /bin/sh,所以验证的是真东西:控制终端有没有认领成功(TIOCSCTTY)、
// IUTF8 有没有置上、窗口尺寸有没有传下去、非阻塞读和退场有没有卡住。

#include "pty.h"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <unistd.h>

using term::Pty;

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond)                                                        \
    do {                                                                   \
        if(cond) {                                                         \
            ++g_pass;                                                      \
        } else {                                                           \
            ++g_fail;                                                      \
            std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);    \
        }                                                                  \
    } while(0)

// 非阻塞读,攒到 needle 出现或者超时。返回攒到的全部内容。
static std::string read_until(Pty &p, const std::string &needle, int timeout_ms) {
    std::string acc;
    const int step = 10;
    for(int waited = 0; waited < timeout_ms; waited += step) {
        std::string chunk;
        if(!p.read(chunk)) break;  // 对端没了
        acc += chunk;
        if(acc.find(needle) != std::string::npos) break;
        usleep(step * 1000);
    }
    return acc;
}

static bool contains(const std::string &hay, const std::string &needle) {
    return hay.find(needle) != std::string::npos;
}

static const char *kShell = "/bin/sh";

// 交互式 shell 会先打一串提示符/警告,没关系 —— 我们只找标记串。
static void test_echo_and_env() {
    Pty p;
    CHECK(p.spawn(kShell, 80, 24, "/tmp", "xterm-256color", "C.utf8"));
    CHECK(p.valid());
    CHECK(!p.shell_missing());
    CHECK(p.master() >= 0);
    CHECK(p.pid() > 0);
    if(!p.valid()) return;

    p.write("echo TERM=$TERM\n");
    const std::string out = read_until(p, "TERM=xterm-256color", 3000);
    CHECK(contains(out, "TERM=xterm-256color"));

    p.write("echo LANG=$LANG\n");
    CHECK(contains(read_until(p, "LANG=C.utf8", 3000), "LANG=C.utf8"));

    // 提示符应该已经被打出来过 —— 说明 shell 真的跑起来了
    CHECK(!out.empty());

    p.close();
    CHECK(!p.valid());
}

static void test_winsize() {
    Pty p;
    CHECK(p.spawn(kShell, 80, 24, "/tmp", "xterm-256color", "C.utf8"));
    if(!p.valid()) return;

    p.write("stty size\n");
    const std::string out = read_until(p, "24 80", 3000);
    CHECK(contains(out, "24 80"));

    // 改尺寸要真的传到内核去
    p.set_winsize(100, 30);
    p.write("stty size\n");
    CHECK(contains(read_until(p, "30 100", 3000), "30 100"));

    p.close();
}

static void test_iutf8() {
    Pty p;
    CHECK(p.spawn(kShell, 80, 24, "/tmp", "xterm-256color", "C.utf8"));
    if(!p.valid()) return;

    // IUTF8 不置上,canonical 模式里退格只删一个字节,汉字会剩半个残码
    p.write("stty -a | tr ' ' '\\n' | grep -c iutf8\n");
    const std::string out = read_until(p, "\n1\n", 3000);
    CHECK(contains(out, "1"));

    p.close();
}

// 控制终端认领成功 = 前台进程组收得到 tty 发出的信号。
// 这是 posix_spawn 做不了、必须 fork+setsid+TIOCSCTTY 的那件事。
static void test_controlling_terminal() {
    Pty p;
    CHECK(p.spawn(kShell, 80, 24, "/tmp", "xterm-256color", "C.utf8"));
    if(!p.valid()) return;

    p.write("trap 'echo GOTINT' INT; echo READY\n");
    CHECK(contains(read_until(p, "READY", 3000), "READY"));

    usleep(100 * 1000);
    p.write(std::string(1, '\x03'));  // Ctrl+C
    CHECK(contains(read_until(p, "GOTINT", 3000), "GOTINT"));

    p.close();
}

static void test_child_exit() {
    Pty p;
    CHECK(p.spawn(kShell, 80, 24, "/tmp", "xterm-256color", "C.utf8"));
    if(!p.valid()) return;

    p.write("echo BYE; exit\n");
    (void)read_until(p, "BYE", 3000);

    // 对端没了之后 read() 要返回 false,主循环才能收摊
    bool died = false;
    for(int i = 0; i < 300; ++i) {
        std::string chunk;
        if(!p.read(chunk)) {
            died = true;
            break;
        }
        usleep(10 * 1000);
    }
    CHECK(died);
    CHECK(p.child_exited());

    p.close();
}

// execv 失败(handler 不存在)必须能报出来,而不是留个僵尸静默假装成功。
static void test_missing_shell() {
    Pty p;
    CHECK(!p.spawn("/nonexistent/definitely-not-a-shell", 80, 24, "/tmp", "xterm", "C.utf8"));
    CHECK(p.shell_missing());
    CHECK(!p.valid());
    CHECK(p.pid() == -1);
    // 失败之后对象要还能用(析构不能崩)
    p.close();
}

static void test_double_close() {
    Pty p;
    CHECK(p.spawn(kShell, 80, 24, "/tmp", "xterm-256color", "C.utf8"));
    if(!p.valid()) return;
    p.close();
    p.close();  // 幂等
    std::string chunk;
    CHECK(!p.read(chunk));
    p.write("nope");  // 关了之后写要静默丢弃
    p.flush();
    p.set_winsize(80, 24);
    CHECK(!p.valid());
}

// 对端不读了也不能让待发队列无限涨(pty 缓冲满了之后 write 会 EAGAIN)。
static void test_write_queues() {
    Pty p;
    CHECK(p.spawn("/bin/cat", 80, 24, "/tmp", "xterm-256color", "C.utf8"));
    if(!p.valid()) return;

    const std::string blob(4096 * 8, 'x');
    for(int i = 0; i < 8; ++i) {
        p.write(blob);
        p.flush();
    }
    // cat 会把东西打回来;读一读别让它在另一端也堵死
    std::string chunk;
    p.read(chunk);
    CHECK(true);  // 走到这里没崩没死锁就算过

    p.close();
}

int main() {
    test_echo_and_env();
    test_winsize();
    test_iutf8();
    test_controlling_terminal();
    test_child_exit();
    test_missing_shell();
    test_double_close();
    test_write_queues();

    std::printf("%d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
