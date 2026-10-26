# TypixDeck app 存放约定

这台机器上「一个 app 就是一个可执行文件」,统一放在 `$HOME/Apps/`,由启动器
`typix-launcher` 扫描并列成图标网格。任何想被启动器收进来的项目,只要守下面这几条就行,
不需要改启动器、也不需要注册表/配置文件。

## 1. 放哪儿

```
/home/ywz/Apps/<显示名>        ← 可执行文件或指向它的软链
```

- **文件名就是显示名**,启动器不做任何美化:想显示「日记」,文件就叫 `日记`。
  没有后缀、没有连字符解析 —— 名字由你起。
- 必须有可执行位(`chmod +x`),普通文件或软链都行。
- 以 `.` 开头的文件、没有可执行位的文件(比如 `notes.txt`)会被忽略。
- 启动器自己也住在这个目录里(`~/Apps/launcher`),它按
  `readlink("/proc/self/exe")` 的 realpath 把自己排除掉。

## 2. 图标怎么来

不读配置,只按**文件名里的关键字**认,认不出就给一个通用的播放键:

| 文件名里含 | 图标 |
|---|---|
| 日记 / journal / diary / write | 铅笔 |
| 音乐 / 歌 / music / listen | 音符 |
| 书 / 读 / book / read | 书 |
| 设置 / config | 齿轮 |
| 终端 / term / shell | 终端(`>_`,U+E795) |
| 文件 / file | 文件夹 |

图标码位直接取自 `Go-LavaPropo-NF.ttf`(Nerd Font),**不要用 LVGL 的 `LV_SYMBOL_*` 常量**:
这套字体在 `LV_SYMBOL_EDIT` 的码位(U+F304)上放的是一颗八角星,不是铅笔。用之前先
`python3 -c "from fontTools.ttLib import TTFont; print(0xF040 in TTFont('nf.ttf').getBestCmap())"`
这类办法确认一下字形。

想让某个 app 换图标,改文件名(或者加个软链名)就行。

## 3. 必须能自己退出

进程模型是 **常驻监督进程 + 界面子进程**:runit 服务(`/etc/sv/launcher`)用 `openvt`
在 VT7 上起一个监督进程,它一直活着,只做一件事 —— fork 出界面子进程、回收、再 fork。
界面子进程选中 app 之后就 **`execv` 过去**(`src/main.cpp` 的 `exec_app`),那个 pid
一路继承下来,所以 app 就是监督进程的**直接子进程**。

所以:

- 启动器界面**不常驻** —— 选中 app 那一刻它就变成 app 了。但监督进程在,app 一退
  它立刻 fork 出一个新的界面,不用等 runsv 重启整条服务脚本。
- 每个 app 都必须自带一条退出路径。pjournal 的做法是顶排 △ 短按「回到启动器」
  (`g_should_quit = true` → 主循环收尾 `linux_console_restore()`,进程退出后监督进程
  把启动器拉回来)。重启/关机那个电源菜单只在启动器里有,app 里不重复做。
- 直接崩溃/`exit()` 也行:监督进程照样回收、重开界面(崩溃太快时它会歇半秒再重开,
  免得打成 fork 风暴)。
- 监督进程订阅了 `PDEATHSIG`:`sv down` / `sv restart` 杀掉 openvt 时,监督进程和它
  名下的界面/app 会一起退,不会有孤儿赖在 VT7 上。

## 4. 启动时的环境

启动器不做任何 cwd/env 特殊处理,就是 `execv($HOME/Apps/<名字>, {名字, NULL})`,
继承 VT7 的会话、ctty 和 `HOME=/home/ywz`。

**唯一的硬约束是显示**:`/dev/fb0` 是 1024×768 RGB565,控制台模式直写,没有 X11/Wayland。
要显示东西就自己 mmap fb0(LVGL 的 `lv_linux_fbdev` 或直接写都行),或者干脆做个
fbterm 里的 TUI。

## 5. 排版规则(启动器侧)

- 排列风格由设置里的「图标排列」决定,两种都是「一排装得下就是一排,装不下才往下排」:
  - **网格**:4 列,最多 2 排(8 个/页)
  - **紧凑**:6 列,最多 3 排(18 个/页)
- 网格最后一格固定是**「设置」**(齿轮),不属于 `~/Apps`,选了进设置界面而不是启动进程。
  所以第 9 个 app 会把它挤到第二页。
- 排序按文件名的字节序(`std::string` 比较,所以 xterm < 日记 < 设置 < 阅读 < 音乐)。
- 格子尺寸、图标大小、状态栏都随**界面字号**(`~/.pjournal-lvgl/settings/ui_font_size`)
  缩放,别写死像素;图标字号由格子尺寸反推(`launcher_ui.cpp` 的 `tile_icon_h`)。
- 改字号/主题的入口就是那个「设置」图标,不用再绕到 pjournal 去。

## 6. 共用同一份设置

启动器和 pjournal 读**同一份** `~/.pjournal-lvgl/settings/`(一键一文件):

| key | 用途 | 谁写 |
|---|---|---|
| `theme` | 主题名(认不出退回 `dark`) | 两边都写,改完两边一起变 |
| `ui_font_size` | 界面字号,连格子尺寸一起缩放 | 两边都写,改完两边一起变 |
| `backlight` | 背光档位(启动器和 pjournal 的背光浮层写的是同一个文件) | 两边都写 |
| `screen_off_minutes` | 无操作多久灭背光,`0` = 永不关屏(默认) | 启动器设置页 |
| `music_background` | 网易云退出后是否继续在后台按列表播放,`0` = 关(默认) | 启动器设置页 |

好处是主题/字号/背光两边一致 —— 启动器的设置界面改的就是这几个键,pjournal 那边立刻同步。
`screen_off_minutes` 的计时不在任何界面里:启动器的常驻监督进程读这个键、盯着 evdev,
到点先 `EVIOCGRAB` 再灭背光,所以启动器和所有 app 一起生效(见 `main.cpp` 的 IdleMonitor)。

启动器自己的状态放在 `~/.typix-launcher/`(不让它和 app 的设置混在一起):

| 文件 | 含义 | 谁写 |
|---|---|---|
| `last_app` | 上次启动的 app 名,开机时把光标预先放上去(只是选中,不自动启动) | 启动器 |
| `ui_font_file` | 界面字体(绝对路径,空 = 内置默认 `Go-LavaPropo-NF-R.ttf`) | 启动器的设置界面 |
| `icon_style` | 图标排列风格:`grid` / `compact`(认不出一律 `grid`) | 启动器的设置界面 |

界面字体只列**认下中文**的那些(`font_manager.h` 的 `supports_cjk`):挑一支没有汉字的字体
等于把整个界面变成豆腐,列表里干脆不给。字体的 Nerd Font 图标码位(齿轮/电池/WiFi)靠
`FontManager` 挂的回退链兜底。

## 7. 加一个新 app 的完整步骤

```sh
# 1. 编出来(on-device 编,别用交叉工具链 —— 见 pjournal 那边的理由)
# 2. 装进 ~/Apps,文件名就是你想在界面上看到的名字
install -m 755 ./myapp /home/ywz/Apps/音乐
# 3. 确保它能自己退出,然后手工起一次验证界面:
openvt -f -c 7 -s -w -- runuser -u ywz -- env HOME=/home/ywz /home/ywz/Apps/音乐
```

起之前记得先把启动器停掉(`sv down launcher`),否则两个进程抢同一块 `/dev/fb0`。
验证完 `sv up launcher` 收回来。
