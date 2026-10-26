#include "pty.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

namespace term {

Pty::~Pty() {
    close();
}

bool Pty::spawn(const std::string &shell, int cols, int rows, const std::string &home,
                const std::string &term_env, const std::string &locale) {
    close();

    const int master = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC);
    if(master < 0) return false;
    if(grantpt(master) != 0 || unlockpt(master) != 0) {
        ::close(master);
        return false;
    }

    char slave_path[256];
    if(ptsname_r(master, slave_path, sizeof(slave_path)) != 0) {
        ::close(master);
        return false;
    }

    // 窗口尺寸要在 fork 之前设好:子进程 exec 出来的 shell 一启动就要读 TIOCGWINSZ
    // 算 COLUMNS/LINES,晚一步第一个提示符的折行位置就是错的。
    struct winsize ws {};
    ws.ws_col = (unsigned short)(cols > 0 ? cols : 80);
    ws.ws_row = (unsigned short)(rows > 0 ? rows : 24);
    ioctl(master, TIOCSWINSZ, &ws);

    // IUTF8:没有它 canonical 模式下的退格只删一个**字节**,汉字会剩下半个残码。
    // 终端里打中文这是必须的。
    struct termios tio {};
    if(tcgetattr(master, &tio) == 0) {
        tio.c_iflag |= IUTF8;
        tcsetattr(master, TCSANOW, &tio);
    }

    // exec 失败要能报出来。O_CLOEXEC 让管道的写端在 exec 成功时自动关闭,父进程那边
    // read 立刻拿到 EOF;失败时子进程往里写一个 errno,父进程读到就知道是哪个错了。
    int errpipe[2] = {-1, -1};
    if(pipe2(errpipe, O_CLOEXEC) != 0) {
        ::close(master);
        return false;
    }

    const pid_t pid = fork();
    if(pid < 0) {
        ::close(master);
        ::close(errpipe[0]);
        ::close(errpipe[1]);
        return false;
    }

    if(pid == 0) {
        // ---- 子进程 ----
        // 这一段只用系统调用,不碰分配器。现在其实还没有别的线程(见 pty.h 的说明),
        // 但保持这个约束,以后有人在 spawn 之前起了线程也不会踩到 malloc 的锁。
        ::close(errpipe[0]);
        setsid();

        const int slave = open(slave_path, O_RDWR);
        if(slave < 0) {
            const int e = errno;
            (void)!::write(errpipe[1], &e, sizeof(e));
            _exit(127);
        }
        // 抢在 open 之后立刻认领控制终端:中间任何一次 open tty 都可能被别人抢先。
        ioctl(slave, TIOCSCTTY, 0);

        dup2(slave, 0);
        dup2(slave, 1);
        dup2(slave, 2);
        if(slave > 2) ::close(slave);
        ::close(master);

        setenv("TERM", term_env.c_str(), 1);
        setenv("HOME", home.c_str(), 1);
        setenv("LANG", locale.c_str(), 1);
        setenv("LC_ALL", locale.c_str(), 1);
        // 真彩应用(以及我们自己)靠这个判断能不能用 38;2;r;g;b
        setenv("COLORTERM", "truecolor", 1);
        if(!home.empty()) chdir(home.c_str());

        char *argv[2];
        argv[0] = const_cast<char *>(shell.c_str());
        argv[1] = nullptr;
        execv(shell.c_str(), argv);

        const int e = errno;
        (void)!::write(errpipe[1], &e, sizeof(e));
        _exit(127);
    }

    // ---- 父进程 ----
    ::close(errpipe[1]);
    _pid = pid;
    _master = master;
    _child_exited = false;
    _pending.clear();

    int child_errno = 0;
    const ssize_t got = ::read(errpipe[0], &child_errno, sizeof(child_errno));
    ::close(errpipe[0]);
    if(got == (ssize_t)sizeof(child_errno)) {
        // execv 没成功。把子进程收掉,免得留个僵尸。
        int st = 0;
        (void)waitpid(_pid, &st, 0);
        _pid = -1;
        _child_exited = true;
        _exec_failed = true;
        ::close(_master);
        _master = -1;
        errno = child_errno;
        return false;
    }

    const int fl = fcntl(_master, F_GETFL, 0);
    if(fl >= 0) fcntl(_master, F_SETFL, fl | O_NONBLOCK);
    return true;
}

void Pty::close() {
    if(_master < 0) {
        _pending.clear();
        return;
    }
    _pending.clear();

    if(_pid > 0 && !_child_exited) {
        // 关终端 = 挂断。进程组整个一起收(setsid 之后 pgrp == pid,前台任务也在里面)。
        kill(-_pid, SIGHUP);
        for(int i = 0; i < 20; ++i) {
            int st = 0;
            if(waitpid(_pid, &st, WNOHANG) == _pid) {
                _child_exited = true;
                break;
            }
            usleep(10000);  // 最多等 200ms
        }
        if(!_child_exited) kill(-_pid, SIGKILL);
    }

    ::close(_master);
    _master = -1;
    _pid = -1;
}

bool Pty::read(std::string &out) {
    if(_master < 0) return false;

    char buf[8192];
    for(;;) {
        const ssize_t n = ::read(_master, buf, sizeof(buf));
        if(n > 0) {
            out.append(buf, (size_t)n);
            continue;
        }
        if(n == 0) {
            _child_exited = true;
            return false;
        }
        if(errno == EINTR) continue;
        if(errno == EAGAIN || errno == EWOULDBLOCK) {
            // 顺手收一下僵尸,主循环就不用单独管 waitpid
            int st = 0;
            if(_pid > 0 && waitpid(_pid, &st, WNOHANG) == _pid) _child_exited = true;
            return true;
        }
        // EIO 是 pty 的「对端全关了」,和 EOF 一个意思
        _child_exited = true;
        return false;
    }
}

void Pty::write(const std::string &data) {
    if(_master < 0 || data.empty()) return;
    _pending += data;
    flush();
}

void Pty::flush() {
    if(_master < 0 || _pending.empty()) return;

    size_t off = 0;
    while(off < _pending.size()) {
        const ssize_t n = ::write(_master, _pending.data() + off, _pending.size() - off);
        if(n > 0) {
            off += (size_t)n;
            continue;
        }
        if(n < 0 && errno == EINTR) continue;
        break;  // EAGAIN / 出错:剩下的留给下一圈
    }
    if(off > 0) _pending.erase(0, off);
    if(_pending.size() > kMaxPending) _pending.erase(0, _pending.size() - kMaxPending);
}

void Pty::set_winsize(int cols, int rows) {
    if(_master < 0) return;
    struct winsize ws {};
    ws.ws_col = (unsigned short)(cols > 0 ? cols : 80);
    ws.ws_row = (unsigned short)(rows > 0 ? rows : 24);
    ioctl(_master, TIOCSWINSZ, &ws);
    // TIOCSWINSZ 只改内核里的记录,不会替我们发信号(那是 pty 主设备驱动给从设备
    // 前台组发的,方向反了),所以得自己补一发。
    if(_pid > 0 && !_child_exited) kill(-_pid, SIGWINCH);
}

}  // namespace term
