![LVGL Terminal for PinePhone on Apache NuttX RTOS](https://lupyuen.github.io/images/lvgl2-terminal3.jpg)

# LVGL Terminal for PinePhone on Apache NuttX RTOS

> 本目录现在的主线是 **TypixDeck 上的终端**（aarch64 / Void Linux / 实物键盘 + fcitx5），
> 见文末「TypixDeck 移植」。下面这些是上游 NuttX / PinePhone 的原版说明，`lvglterm.c`、
> `Kconfig`、`Make.defs`、`Makefile` 也原样留着，没再动过。

LVGL Terminal `lvglterm` is a Touchscreen App for PinePhone that lets us run commands in the NuttX NSH Shell. Read the article...

-   ["NuttX RTOS for PinePhone: LVGL Terminal for NSH Shell"](https://lupyuen.github.io/articles/terminal)

-   [Watch the Demo on YouTube](https://www.youtube.com/watch?v=WdiXaMK8cNw)

![Flow of LVGL Terminal for PinePhone on Apache NuttX RTOS](https://lupyuen.github.io/images/terminal-flow.jpg)

LVGL Terminal is now in Mainline NuttX. To build LVGL Terminal...

1.  Configure our NuttX Project...

    ```bash
    pushd nuttx/nuttx
    make distclean
    tools/configure.sh pinephone:lvgl
    make menuconfig
    ```

1.  In "RTOS Features > Tasks and Scheduling"

    Set "Application entry point" to `lvglterm_main`

    Set "Application entry name" to `lvglterm_main`

1.  In "Device Drivers"

    Enable "FIFO and named pipe drivers"

1.  In "Library Routines > Program Execution Options"

    Enable "exec[l|v] / posix_spawn() Support"

1.  In "Application Configuration > Examples"

    Enable "LVGL Terminal"

1.  In "Application Configuration > NSH Library"

    Disable "Have architecture-specific initialization"

1.  In "Application Configuration > Graphics Support > Light and Versatile Graphic Library (LVGL) > LVGL configuration > Font usage > Enable built-in fonts"

    Enable "UNSCII 16"

1.  Save configuration and exit `menuconfig`

1.  Build NuttX...

    ```bash
    make
    ```

1.  If the NuttX Build fails with undefined reference to `lv_font_unscii_16`...

    ```text
    LD: nuttx
    aarch64-none-elf-ld: /private/tmp/nuttx/nuttx/staging/libapps.a(lvglterm.c.private.tmp.nuttx.apps.examples.lvglterm.o): in function `create_widgets':
    /private/tmp/nuttx/apps/examples/lvglterm/lvglterm.c:254: undefined reference to `lv_font_unscii_16'
    aarch64-none-elf-ld: /private/tmp/nuttx/apps/examples/lvglterm/lvglterm.c:254: undefined reference to `lv_font_unscii_16'
    make[1]: *** [Makefile:173: nuttx] Error 1
    make: *** [tools/Unix.mk:537: nuttx] Error 2
    ```

    Clear the NuttX Build Configuration...

    ```text
    make distclean
    tools/configure.sh pinephone:lvgl
    make menuconfig
    ```

    And redo the `menuconfig` steps from above, then rebuild.

    This happens because NuttX builds LVGL with the Makefile that's bundled with LVGL. And the Makefile Integration is a little wonky :-)

    FYI the font file is at...

    ```text
    nuttx/apps/graphics/lvgl/lvgl/src/font/lv_font_unscii_16.c
    ```

    Which gets compiled to...

    ```text
    nuttx/apps/graphics/lvgl/lv_font_unscii_16.c.*.apps.graphics.lvgl.o
    ```

    Which should define `lv_font_unscii_16`...

    ```bash
    $ aarch64-none-elf-objdump -t -S nuttx/apps/graphics/lvgl/lv_font_unscii_16.c.*.apps.graphics.lvgl.o
    ...
    0000000000000000 g     O .rodata.lv_font_unscii_16	0000000000000030 lv_font_unscii_16
    ```

---

# TypixDeck 移植

TypixDeck（aarch64 / Void / 1024×768 fb0）上的日常终端：实物键盘打字、fcitx5+rime 打中文、
vim/top/less 这类全屏程序能跑。按 `Launcher/APPS.md` 的 exec 链约定装成 `~/Apps/终端`。

跟上面那套 NuttX 版没有任何共用代码：这里起的是真正的 `$SHELL`（`fork` + pty），
屏幕上是自绘的网格 + 一个完整的 VT 仿真器，输入走 `/dev/input` 的 evdev 事件而不是
`lv_keyboard`。LVGL、`lv_conf.h`、fcitx5 那几个公共 `.cpp` 都直接引用
`../pjournal-lvgl-typix` 那一份（同 `Launcher` 的做法，`PJOURNAL_SRC` 指过去）。

## 构建与部署

本机 clang + aarch64 sysroot 交叉编译（板上 4 核 A53 / 400MB 内存，编一次
要八分钟，所以不在板上编）：

```sh
export SSHPW=... SSH_ASKPASS=/tmp/askpass.sh SSH_ASKPASS_REQUIRE=force

./scripts/sysroot-pull.sh      # 只在设备升级了 glibc/freetype 之后重跑
./scripts/deploy.sh            # 交叉编 → scp → 设备上 strip → install 到 ~/Apps/终端
./scripts/deploy.sh build      # 只编
```

产物是动态链接的 aarch64 可执行文件，直接链接设备上的 `librime.so.1`（`PJOURNAL_TYPIX_IME_DIRECT_RIME`）。
从前静态链接那套是为了规避 musl/glib 问题；现在改走 rime 直连，和 pjournal 等其他 app 保持一致。

`scripts/run-on-device.sh` 是手工验证用的：停掉启动器（`sv down launcher`）、起终端、
从 `/dev/fb0` 抓一帧转 PNG 看效果；`run-on-device.sh stop` 收工把启动器拉回来。

宿主机单元测试不碰 LVGL，只链要测的那个 `.cpp`：

```sh
cmake -S . -B build-host -DLVGLTERM_BUILD_TESTS=ON && ninja -C build-host && ctest --test-dir build-host
```

## 设置

屏内的设置界面,**长按 △** 进（短按还是 `Esc`,见「键位」）。`▲▼` 选行、`◀▶` 改值,
`Esc` / 长按 △ / `✕` 返回（`✕` 在设置里只当返回,再按一次才真的退终端）。改动**立即
生效**（实时预览）,离开时落盘。

能改的:

| 行 | 取值 |
| --- | --- |
| 字体 | 字体目录里扫到的那些（`LVGLTERM_FONT_DIR`,默认 `$HOME/.fonts`）+「默认」 |
| 字号 | 12 – 80,步进 2 |
| 粗体 / 斜体 | 「合成」或某个字体文件。**设了文件就用文件,没设就拿正文那份让 FreeType 合成** |
| 主题 | Typix / 白底黑字 / 高对比 / Solarized 暗 / Gruvbox 暗 / Nord / Dracula |
| 光标 | 块 / 下划线 / 竖线 |
| 光标闪烁 | 开 / 关 |
| 回看行数 | 200 / 500 / 1000 / 2000 / 5000 |
| 界面字号 | 自动（正文的 3/5）/ 12 – 60 |

**换主题是整屏立刻变色**,不用等 shell 重画——格子里存的是调色板索引,把索引变成像素
的只有 `palette_rgb()` 一处（`term_ui.cpp`）。256 色立方和灰阶（`idx >= 16`）是按公式
算的,不随主题变。

设置存在 `$LVGLTERM_CONFIG`（默认 `$HOME/.lvglterm/settings`）,`key=value` 一行一条、
`#` 注释,**能直接编辑**:

```sh
font=                       # 空 = $HOME/.fonts/Go-LavaPropo-NF-R.ttf
font_bold=                  # 空 = 用正文那份合成
font_italic=
font_size=40
ui_font_size=0              # 0 = 自动
theme=typix
cursor_style=bar            # block / underline / bar,也认 0/1/2
cursor_blink=0
scrollback=1000
```

写出去走的是 pjournal 的 `safe_file.cpp`（`.tmp`/`.bak` 原子替换）,设备是闪存,断电
不会写坏。文件不存在、缺键、值越界、键名打错都能容忍:缺的取默认值、越界夹到范围内、
不认识的键忽略,不会整份作废。

## 环境变量

**优先级:默认值 < 配置文件 < 环境变量** —— 环境变量压在最上面,所以原来那套
`LVGLTERM_FONT*` 照旧好使,脚本/调试 `export` 一下就能盖掉文件里的值。

| 变量 | 默认 | 说明 |
| --- | --- | --- |
| `LVGLTERM_CONFIG` | `$HOME/.lvglterm/settings` | 设置文件的路径 |
| `LVGLTERM_FONT` | `$HOME/.fonts/Go-LavaPropo-NF-R.ttf` | 正文字体；加载失败退到 FontManager 的默认字体 |
| `LVGLTERM_FONT_SIZE` | `40` | 正文字号 |
| `LVGLTERM_UI_FONT_SIZE` | 正文的 3/5 | 候选条 / 角标 / OSD / 设置界面的字号 |
| `LVGLTERM_FONT_DIR` | `$HOME/.fonts` | 字体目录 |
| `LVGLTERM_FB` | `/dev/fb0` | framebuffer |
| `LVGLTERM_WIDTH` / `LVGLTERM_HEIGHT` | 1024 / 768 | 屏幕尺寸（算行列数用） |
| `LVGLTERM_FB_FORCE_REFRESH` | 关 | 设了就每帧整屏刷（治花屏，费 CPU） |
| `LVGLTERM_INPUT` | 键盘的 `by-id/…-event-kbd` | 主键盘 evdev 节点 |
| `LVGLTERM_INPUTS` | 顶排 Consumer + `…-event-if01` | 逗号分隔的额外节点 |
| `LVGLTERM_LOCALE` | `en_US.utf8` | 也决定子进程的 `LANG`；`wcwidth` 靠它，必须能表示 UTF-8 |
| `LVGLTERM_SHELL` | `passwd` 里的登录 shell | 退到 `/bin/bash`、`/bin/sh` |

**换等宽**：设置界面里挑一个,或者 `LVGLTERM_FONT=$HOME/.fonts/NF-Mono.ttf`。比例字体
也能对齐——每格按 ASCII 最大 `adv_w` 定了格宽、字居中画,但比例字体下字距看着更松。

彩色 emoji 走 `~/.fonts/NotoColorEmoji.ttf`(CBDT/PNG 位图),由共享的 FontManager
回退链自动挂上;FreeType 必须以 `FT_DISABLE_PNG=FALSE` 编译并链接 libpng/zlib,否则
字形解不出来,会被回退链里更靠后的单色字体顶替或者变成豆腐。

## 键位

键盘本身是台面上那套，另外顶上四颗 Consumer 键：

| 键 | 作用 |
| --- | --- |
| ✕ `KEY_VOLUMEUP` | 退出终端，runsv 把启动器拉回来 |
| △ `KEY_VOLUMEDOWN` | **短按** `Esc`（按下就发，vim 里零延迟）；**长按**（约 250ms）进设置 |
| ◯ / ⬠ `KEY_BRIGHTNESSUP/DOWN` | 背光 ±10%，屏幕中间浮一个「亮度 N%」 |

终端里的：

- `F10` 打开终端菜单（返回启动器(关闭会话) / 设置 / 清屏 / 快捷键说明），**不再发给 shell**
- `Ctrl+Shift+/` 打开快捷键说明浮层，任意键关闭
- `Shift+PgUp/PgDn` 翻回看、`Shift+Up/Down` 一行一行翻、`Shift+Home/End` 到顶/到底
  （行数在设置里调，默认 1000）
- `Ctrl+Space` 开关输入法、`Shift+Space` 全角、`Ctrl+Shift+F` 简繁、轻点左 `Shift` 切中英、
  `Ctrl` + 轻点左 `Shift` 切 rime 方案
- `Ctrl+3..6` 按 tty 原本字节转发；`Ctrl+/` 发 `0x1f`（readline undo）；`F1`–`F9`、`F11`、`F12` 发 VT 序列
- `Alt+字符` → `ESC` 前缀
- 按住字母不放 → 键盘固件 `[_SYM]` 层那个符号（和 pjournal / neteasemusic 同一张表）

输入法开着的时候方向键先给 rime 翻候选，它不要才当 `\033[A` 发下去；关掉就是全键直通。
设置界面/终端菜单/快捷键说明开着的时候**所有键都归它**,不会漏进 shell；这时小智语音浮层也会收起来。
输入法候选条采用紧凑双行布局（编码一行、候选一行、候选间单空格、4px 内边距与零行距），按内容收缩宽高并跟随光标（放不下时翻到光标上方），终端画布底部始终留出候选条高度。

长按 △ 的判据是内核自动重复的第一下（`value==2`,约 250ms）——和字母长按转符号用的是
同一个信号,手感才对得上。代价是长按进设置时 shell 会先收到一个多余 `Esc`（短按那一下
是按下就发的,这是为了让 vim 里的 Esc 零延迟）。那个 `Esc` 也正好当成「关闭设置」,
所以再长按一次 △ 就能出来;同一个长按送来的两个事件靠一个 600ms 的窗口区分开
（`kSettingsReopenGuardMs`）,不然关掉之后会被紧跟的 `kKeySettings` 立刻弹回来。
个别设备不给消费键发自动重复的话,退到「松手时已按满 250ms」这条兜底。

## 三处值得记一笔的坑

**fork 之前不能有线程。** 起 shell 用的是 `fork` 而不是 `posix_spawn`
（`posix_spawn` 做不了 `setsid` + `TIOCSCTTY` 把 pty 设成控制终端），所以顺序卡得很死：
`lv_init()` / 字体 / 建界面 → `Pty::spawn()` → **然后**才是 `input_start*` 和
`typix_ime().begin()`（后者会建 lv_timer、开 socket 连 `typix-imed`）。

**按键不能借 `lv_async_call` 转交。** 那个是 `lv_timer_create`（往链表头插）+
`lv_timer_handler`（从链表头走），同一批里连着到的两个键会**倒序**执行。打字时「回车」
和下一个字母常落在同一批，于是回车被排到字母后面——命令行少一个前导字符、上一条命令
多一个尾字母。现在输入线程往一把互斥锁保护的 `std::deque` 里塞、主循环每圈抽干
（`input_pop_key`），顺序就是按下顺序。

**换字体的那一下要一气跑完。** `reload_fonts()`（`main.cpp`）里 `FontManager::clear()`
一调，界面上那批 `lv_font_t*` 立刻悬空，所以重载必须在**同一轮主循环内、下一次
`lv_timer_handler()` 之前**跑完，中间不能有任何绘制。也因此它只从按键处理里同步调，
不走 `lv_async_call` 之类的延迟机制。动旧的之前还会先确认新字体真能载入
（`font_loadable()`）——`access()` 只说明读得动，垃圾文件改名成 `.ttf` 也过得了它，
而清空之后一个字体都没有的话屏就是一片空白。回退链（生僻字按平面挑、符号字体挑一个）
是**按主字体路径定死的**，所以只有换主字体才 `reset_fallbacks()`；只改字号不用重新
把 `~/.fonts` 里每个文件探测一遍。

