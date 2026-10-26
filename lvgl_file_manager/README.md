# 文件 —— TypixDeck 上的 LVGL 文件管理器

给 TypixDeck（aarch64 / Void Linux / 1024×768 framebuffer，无 X11、无 Wayland）写的一个
轻量文件浏览器：浏览目录、看文本、看图片、放视频、新建/重命名/删除。

界面是 LVGL 9.2.2 的即时模式重画，形态和键位沿用 `Launcher`；输入法前端直接复用
`pjournal-lvgl-typix` 的 `typix_ime`（连常驻进程 `typix-imed` 的瘦客户端，本工程不再
链 glib）；界面字号、字体、主题与启动器共用同一批设置文件，
所以在哪边改都是一起变。

原工程是 ESP32-WROOM + ILI9341 + XPT2046 + SD 卡的 ESP-IDF 版本，已整体替换
（旧代码在 git 历史里）。

## 格式支持

| 类型 | 扩展名 | 后端 |
|---|---|---|
| 图片 | `jpg` `jpeg` `jpe` `png` `gif` `bmp` `webp` `tif` `tiff` `avif` | 本机静态链 `libjpeg-turbo` / `libpng` / `giflib` 直接解码；webp/tiff/avif 等本地没链库的交给 `ffmpeg` |
| 视频 | `mp4` `m4v` `mkv` `webm` `avi` `mov` `flv` `ts` `m2ts` `mpg` `mpeg` `wmv` `3gp` `ogv` | `ffmpeg` 子进程 → rawvideo(rgb565) 管道 → LVGL canvas |
| 文本 | `txt` `md` `json` `xml` `csv` `log` `ini` `conf` `cfg` `toml` `yaml` `sh` `py` `c` `h` `cpp` `java` `js` `ts` `css` `html` `go` `rs` `sql` … | 自读 + 编码判定（UTF-8 / UTF-8 BOM / UTF-16LE / UTF-16BE / GBK / Latin-1）+ 分页 |
| 目录 | — | 进入 |

大图会按整数倍盒式降采样到屏幕尺寸附近再送进 LVGL —— 4000×3000 的原图是 24MB RGB565，
不降的话内存和帧率都撑不住；libjpeg-turbo 还会先用它自己的 1/2…1/8 缩放省掉一整轮反 DCT。

TIFF/PDF/音频本期不做（设备仓库里没有 `libtiff`，PDF 要 poppler，音频另有「音乐」app）。

## 键位

| 键 | 浏览页 | 查看器 | 输入浮层 |
|---|---|---|---|
| ↑ ↓ / `k` `j` | 移动选中 | 文本滚动 / 图片平移 | — |
| PgUp PgDn | 翻页 | 文本翻页 | — |
| Home End | 首 / 尾 | 文本首 / 尾 | 行首 / 行尾 |
| Enter / → | 进目录、开文件 | — | 确认 |
| ← / `h` / Esc | 上级目录 | 返回浏览 | 取消 |
| `a` / `A` | 新建文件 / 新建文件夹 | — | 输入字符 |
| `r` | 重命名 | — | — |
| `d` | 删除（两级确认） | — | — |
| `/` | 过滤搜索 | — | — |
| `.` | 切换隐藏文件 | — | — |
| `s` | 设置页 | — | — |
| 空格 | — | 视频暂停 / 继续 | — |
| ← → ↑ ↓ | — | 视频 −10s / +10s / −60s / +60s | — |
| `+` `-` | — | 图片放大 / 缩小 | — |
| `f` | — | 图片适应窗口 | — |
| Ctrl+Space | — | — | 切输入法 |
| ✕ / Ctrl+Q | 退出回启动器 | 同 | 同 |
| △ 长按 | 电源菜单 | 同 | 同 |
| ◯ / ⬠ | 背光调节 | 同 | 同 |

## 设置页（`s`）

界面字号 / 界面字体 / 主题 / 隐藏文件开关。字号和主题写共享的
`~/.pjournal-lvgl/settings/`，字体写 `~/.typix-launcher/ui_font_file` —— 和启动器设置页
改的是同一批键，改完启动器也跟着变。选项浮层里 ↑↓ 边看边生效，Enter 定稿，Esc 还原。

## 构建

本机交叉静态编译，产物是单文件静态 ELF（neteasemusic 那条路）。

前置：clang（含 lld）、cmake、ninja、rsync，以及一份从设备拉下来的 sysroot。

```sh
# 1. 设备上装解码库的开发包（需要 root）
sudo xbps-install -S libjpeg-turbo-devel libwebp-devel giflib-devel ffmpeg6

# 2. 把 /usr/include + /usr/lib/*.a 拉到本机
./scripts/sysroot-pull.sh          # 默认 -> ~/build/typix-aarch64-sysroot

# 3. 编译
cmake -S . -B build-aarch64 -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE=cmake/aarch64-typix.cmake \
    -DFM_SYSROOT=$HOME/build/typix-aarch64-sysroot \
    -DCMAKE_BUILD_TYPE=Release
ninja -C build-aarch64
```

`file build-aarch64/file-manager` 应当报
`ELF 64-bit LSB executable, ARM aarch64, statically linked`。

LVGL / FreeType / 一批零依赖公用源码（`linux_input` `backlight` `settings`
`safe_file` `font_manager` `wifi_manager` `process_utils` `typix_ime` …）来自
`../pjournal-lvgl-typix`（`PJOURNAL_SRC` 可覆盖）。那棵树里的 `lv_conf.h` 是四个工程共用
的唯一一份，**不要改**。

## 部署

```sh
./scripts/deploy.sh              # 编 + 装到设备 ~/Apps/文件
./scripts/deploy.sh build        # 只编
```

`strip` 在设备上做 —— 宿主的是 x86_64 的，不认 aarch64 目标文件，为此多传几 MB 比多装一套
工具链划算。设备地址、sysroot、安装目录都能用环境变量覆盖，见脚本头部注释。

## 目录

```
include/fm_fs.h      fm_text.h  fm_image.h  fm_video.h  fm_ui.h
src/main.cpp         LVGL 初始化 + fbdev + 输入接线
src/fm_fs.cpp        目录列举/排序、路径工具、新建/重命名/递归删除
src/fm_text.cpp      文本读取 + 编码判定
src/fm_image.cpp     jpeg/png/gif/bmp 原生解码 + 行式盒式降采样 + ffmpeg 兜底
src/fm_video.cpp     ffmpeg 子进程 + 读帧线程 + seek/暂停
src/fm_ui.cpp        三个页面 + 浮层 + 输入法 + 键位 + 设置，兼 `app_ui_*` 符号
cmake/aarch64-typix.cmake   clang 交叉工具链
scripts/sysroot-pull.sh     拉设备 sysroot 到本机
scripts/deploy.sh           编译 + 部署
```

子进程（`ffmpeg`）在退出和切文件两条路上都会 `SIGKILL` + `waitpid` 收尸，不会留僵尸。
