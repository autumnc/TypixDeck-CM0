# 哔哩哔哩(TypixDeck 客户端)

给 TypixDeck(Raspberry Pi CM0 / aarch64 / Void glibc / 1024×768 屏)写的 B 站客户端,
LVGL 界面 + ffmpeg 子进程播放 360p。移植自
[C1Max-Apps](https://github.com/zhuzhe1983/C1Max-Apps) 的 `bilibili/`(那份是给
MIPS 快易典 C1 Max 的 340×800 屏写的),B 站接口逻辑照搬,底下的显示/输入/播放
整条换成 typix 的公共层。

装机名 **哔哩哔哩**,装到 `~/Apps/哔哩哔哩`。

## 功能

- **热门 / 搜索 / 本机收藏 / 观看记录** 四栏,每页 8 张卡(4 列 × 2 行)。
- **搜索**支持中文关键词(接系统 fcitx5)和直接贴 BV 号(走详情,不发检索请求)。
- **详情页**:封面、简介、分 P 列表、收藏、上下个视频。
- **手机扫码登录**,收藏/历史/关注用得上登录态(不登录能看能搜)。
- **播放**:360p 单文件 MP4,有声音,可暂停 / ±10s / ±1min / 进度条拖动 / 静音 /
  填满宽度 / 上下个切换。静音走的是 UAC 硬件主音量(这台机器没有 per-app 增益)。

## 工程结构

```
bilibili/
├── CMakeLists.txt              主工程(+ 主机端 API 回归目标)
├── cmake/aarch64-typix.cmake   交叉编译工具链(主机 clang + 设备 sysroot → 静态 ELF)
├── lv_conf.h                   LVGL 配置。**全工程唯一一份**,必须排在前面的 include 里
├── scripts/deploy.sh           编 + strip + 装到 ~/Apps/哔哩哔哩
├── scripts/sysroot-pull.sh     从设备拉 aarch64 sysroot(设备升级 glibc/glib/openssl 后要重拉)
├── third_party/nlohmann/       api.cpp 通篇是 nlohmann 惯用法,直接 vendor 单头文件
├── tests/api_test.cpp          接口层回归(主机上跑,不装设备)
├── include/  src/
│   ├── main.cpp      入口:LVGL/fbdev/freetype/输入接线 + --probe
│   ├── app.cpp/h     状态机、工作线程、按键分发、落盘、5 个 app_ui_* 契约符号
│   ├── ui.cpp/h      LVGL 版面(1024×768 横向)
│   ├── ime_bar.cpp/h fcitx5 候选条
│   ├── api.cpp/h     B 站接口(WBI 签名 + popular/search/detail/playurl/account/qr)
│   ├── http.cpp/h    curl 子进程 HTTP(cookie 交给 curl 自己的 jar)
│   ├── video.cpp/h   ffmpeg 子进程 + 读管道 + 环形节流 + 暂停/跳转
│   ├── y4m.hpp       yuv4mpegpipe 流式解码(YUV420 → RGB565)
│   └── theme.cpp/h   共用主题表(与 launcher/pjournal/reader 各存一份,读同一个文件)
└── 复用 pjournal 源码树(../pjournal-lvgl-typix,一行不改直接编进来):
    linux_input / linux_console / linux_volume / backlight / settings /
    safe_file / font_manager / text_utils / typix_ime(共享输入法瘦客户端)
```

## 构建与部署

主机交叉编(aarch64),产物是单个静态 ELF:

```sh
SSHPW=ywz SSH_ASKPASS=/tmp/askpass.sh SSH_ASKPASS_REQUIRE=force setsid -w \
    ./scripts/deploy.sh                 # 编 + strip + 装到 ~/Apps/哔哩哔哩
./scripts/deploy.sh build               # 只编,不装
```

- `SSH_ASKPASS_REQUIRE=force` 必须有,否则 ssh 会去找 tty。
- 部署用 **ywz** 用户(不是 root),否则产物属主不对。
- 宿主 strip 认不出 aarch64,所以 strip 在设备上做,deploy.sh 里已经这样了。
- 板上直接编一次要八分钟(A53 + 400MB 内存),主机 clang 交叉编约一分钟 —— 别在板上编。

sysroot 在 `/home/ywz/build/typix-aarch64-sysroot`。工具链文件里 `-nostdinc++`
和那两条 `-isystem` 不能删:宿主 GCC 与设备 GCC 版本不同,让 clang 摸到宿主的 C++
头就是「头/库错配」——编译过得去,跑起来是内存损坏。

## 按键

| 场景 | 键 |
| --- | --- |
| 分类切换 | `W`/`S` 或 ↑/↓ |
| 翻页 | `A`/`D` 或 ←/→ |
| 选择卡片 | `J`/`K` |
| 打开 / 播放 | Enter |
| 刷新 | `R` |
| 删除条目(收藏/历史) | Backspace |
| 搜索框输入 | 直接打字(Ctrl+Space 切输入法) |
| 返回 | ✕(→ Esc) |
| 回启动器 | △ |
| 背光 / 音量 | ◯ / ⬠(+ Ctrl 为音量) |

播放中:

| 动作 | 键 |
| --- | --- |
| 暂停 / 继续 | Enter / 空格 |
| ±10s | `A`/`D` 或 ←/→ |
| ±1min | `Q`/`E` |
| 静音 | `V` |
| 切画面(完整 / 填满宽度) | `F` |
| 显隐控制条 | `H` |
| 上个 / 下个 | `P` / `O` |
| 停止 | Esc |

## 播放怎么做的

音视频都交给**一条 ffmpeg 子进程**:

```
ffmpeg -hide_banner -loglevel error -nostdin \
       -user_agent "Mozilla/5.0" \
       -headers "Referer: https://www.bilibili.com/\r\n" \
       -reconnect 1 -reconnect_streamed 1 -reconnect_delay_max 5 \
       -readrate 1 \
       -i <cdn_url> \
       -map 0:v:0 -f yuv4mpegpipe -pix_fmt yuv420p pipe:3 \
       -map 0:a:0? -ac 2 -ar 48000 -f alsa default
```

- **音频走 `-f alsa default`**,不用自己喂 ALSA:ALSA 输出在缓冲满时阻塞,把整个
  ffmpeg 压到实时速率,视频管道也就跟着按实时速率出帧 —— A/V 同步由 ffmpeg 自己
  保证,app 侧不做 PTS 调度,也不丢帧。
- 没有音轨时 (-map 0:a:0?) 上面那条背压就没了,靠 `-readrate 1` 把输入读速钉在
  1 倍速兜底,否则无声视频会飞出 16 倍速。
- app 侧只读 `pipe:3` 的 Y4M,凑齐一帧就 YUV420 → RGB565 并按视口尺寸最近邻放大,
  写进一块 LVGL canvas,由 LVGL 和控制条一起合成到 16bpp 的 `/dev/fb0`。
- **暂停** = `SIGSTOP`/`SIGCONT` 整个进程组(ffmpeg 没有运行期暂停接口)。
- **跳转** = 带 `-ss` 重启 ffmpeg,重启有 1~2s 延迟。
- **上一个/下一个** = 换 URL 重启,保留缩放模式。

### 为什么要用 RGB565

canvas 和 `/dev/fb0` 同格式时 LVGL 一次整行拷贝就落屏;用 ARGB8888 的话 LVGL 每帧
要对 589k 个像素做 alpha 混合 + 格式转换,实测那一项就吃掉 16 个百分点的 CPU。
解码器(`y4m.hpp`)和缩放(`video.cpp`)因此都直接出 RGB565。

### 实测 CPU(TypixDeck,360p 播放中)

| | 一个核的占用 |
| --- | --- |
| app | ~76% |
| ffmpeg(软解 H.264/AAC + ALSA 输出) | ~50% |
| app 暂停时(不刷画布) | ~7% |

合计约 1.26 个核 / 4 核,播放流畅。剩下的开销主要在「每帧把 589k 像素的 canvas
渲染进 draw buffer + 1.18MB 写进非缓存的 framebuffer」,这是 fbdev 软件通路的固有
成本;想再降得上 `LV_DISPLAY_RENDER_MODE_DIRECT` 或硬解(`h264_v4l2m2m`,
`/dev/video10` 的 bcm2835-codec),都没做。

## 数据与设置

| 路径 | 内容 |
| --- | --- |
| `~/.typix-bilibili/library.json` | 收藏 + 历史(各最多 100 条,原子落盘) |
| `~/.typix-bilibili/posters/` | 封面缓存,最多 60 张 |
| `~/.typix-bilibili/cookies.txt` | 登录 cookie(curl 的 jar,0600;只有 API/Passport 请求带它,封面和 CDN 请求一律不带) |
| `~/.pjournal-lvgl/settings/` | 共用设置:主题、界面字号(和 launcher/pjournal/reader/weather 同一个文件) |

界面里所有间距/高度都过 `px()`,随 `ui_font_size` 同比例缩放(和 pjournal 同一条规矩)。

## 主机端接口回归

`tests/api_test.cpp` 和 app 共用 `api.cpp`/`http.cpp`,在开发机上单编一个可执行:

```sh
cmake -S . -B build-host -G Ninja
ninja -C build-host bili-api-test
./build-host/bili-api-test            # 纯逻辑断言:WBI 签名、BV 号解析、CDN 白名单、错误码…
./build-host/bili-api-test --live     # 打真实 B 站接口(热门/详情/playurl)
./build-host/bili-api-test --stream   # 取热门第一条,把它的 playurl 原始结果打出来
```

设备上字段一旦漂移,先在设备上跑 `~/Apps/哔哩哔哩 --probe [bvid]`(不碰屏幕和输入),
它把热门/详情/playurl 的结论和 URL 直接打到 stdout —— 比在界面上瞎猜快得多。

## 不做的边界

和上游一致:不做竖屏/旋转(这台机器只有横向)、DASH、番剧、直播、弹幕、付费和
地区限制内容。只播 360p 单文件 MP4。
