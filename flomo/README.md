# 浮墨

Flomo 笔记的 TypixDeck 客户端。LVGL 界面、fcitx5+rime(万象拼音)输入、整份静态 ELF,
按 `Launcher/APPS.md` 装进 `~/Apps/浮墨`(文件名即启动器里显示的名字)。

原始工程在 `~/C1ancher/Flomo` —— 那是给 C1-Slim 小屏设备写的 MIPS32 客户端,
296×152 黑白电子纸、自带一套码表拼音。**协议层(`flomo_api.cpp`)是从它逐字搬过来的**,
界面层和输入法完全重写:屏幕、字体、输入后端没有一样是共通的。

## 比原工程多了什么

| 原工程 | 这里 |
|---|---|
| 自带码表拼音(`src/ime/`) | **删掉**,改用 `pjournal-lvgl-typix` 的 fcitx5+rime 后端 |
| ESP-IDF `esp_http_client` 桩 | `curl` 子进程(`flomo_http.cpp`),不链 OpenSSL |
| 296×152 单色 | LVGL 1024×768,卡片式列表 |
| 主线程阻塞同步 | `std::thread` 后台同步,结果经 mutex 回投 |
| 专有存储 | `~/.flomo-typix/memos.json`,JSON 原子写 |

## 布局

```
src/
  main.cpp        LVGL 初始化 + 输入接线(与 Launcher/src/main.cpp 逐字一致)
  flomo_model.h   Memo / Store / View / AppState
  flomo_http.cpp  curl 子进程 runner(JSON body 走 stdin,不进 argv)
  flomo_api.cpp   Flomo 协议:sign / htmlToText / textToHtml / memoFromJson
  flomo_db.cpp    ~/.flomo-typix/memos.json 读写
  flomo_sync.cpp  后台同步线程
  flomo_ui.cpp    整个界面层 + 5 个 extern "C" 入口
```

LVGL / FreeType / `lv_conf.h` / 那批公用 `.cpp`(`linux_input`、`settings`、
`font_manager`、`typix_ime`(共享输入法瘦客户端)、`safe_file`、`hash_utils`、json…)
**不 vendor**,靠 `PJOURNAL_SRC` 直接编 `pjournal-lvgl-typix` 那棵树 —— 和 Launcher
一个套路,这样 `lv_conf.h` 只有一份。

## 构建

```sh
SSHPW=... SSH_ASKPASS=/tmp/askpass.sh SSH_ASKPASS_REQUIRE=force setsid -w \
    scripts/build-device.sh
```

**板子上编,不交叉**。理由和 pjournal 一样:设备自带 gcc/cmake,原生编最省事,
工具链不会和 glibc/头文件对不上。代价是**第一次要 20~40 分钟** ——
CMake 不跨工程共享对象,flomo 得自己编一份 LVGL + FreeType(CM0 上 `-j2`)。
那之后改 flomo 自己的文件都是增量,几秒钟。

内存只有 400MB,LVGL 编译被 OOM 杀掉就把 `FL_JOBS` 降到 1。

## 部署

服务名是 `launcher`(里面跑的就是启动器),**覆盖可执行文件前必须先停掉它**,
否则报 `ETXTBSY`:

```sh
ssh $HOST 'echo ywz | sudo -S -p "" sv stop launcher'
ssh $HOST 'install -m 755 /home/ywz/build/flomo-typix-build/flomo-notes "$HOME/Apps/浮墨"'
ssh $HOST 'echo ywz | sudo -S -p "" sv start launcher'
```

**这三条必须分开成三次 ssh。** 停服务时 `/etc/sv/launcher/finish` 会跑
`pkill -f '[/]home/ywz/Apps/'`;只要同一条远程命令行里还出现了 `/home/ywz/Apps/浮墨`
的字面路径(比如把 install 和 `sv stop` 拼在一起),那条 ssh 自己就会被它杀掉,
连接直接 255、后面的命令一条都不会跑。

启动器图标按**文件名关键字**认(`Launcher/src/apps.cpp` 的 `kIconHints`),名字里带
`浮墨` 或 `flomo` 就用 `U+F1AF1` 那个图标(用户补进 `Go-LavaPropo-NF-R.ttf` 的,
粗体字体里没有 —— 启动器图标画在正文字体上,不受影响)。app 自己的标题栏也是
这个图标 + 空格 + `浮墨`,那里走的是粗体,靠 `g_bold_font->fallback` 逐字形回退到
正文字体才画得出来。

## 键位

同一个键盘同时驱动列表 / 详情 / 编辑器,所以键位按当前界面分派。

| 键 | 动作 |
|---|---|
| ↑↓ / `j` `k` / PgUp / PgDn / Home / End | 移动、滚动 |
| Enter | 列表→详情;详情→列表;编辑器里**插入换行** |
| Esc | 返回上一级。**列表上不退出**(防误触 △ 杀掉 app);列表上有筛选时清筛选 |
| **△**(`KEY_BACK_TO_LAUNCHER`) | 保存后退出进程,回到启动器 —— 唯一退出路径 |
| Ctrl+Q | 同上 |
| `n` / `e` / `d` | 新建 / 编辑 / 删除(弹确认框) |
| `r` | 手动同步 |
| `/` | 搜索 |
| `t` | 标签过滤 |
| `s` | 设置 |
| `l` / `h` | 登录 / 帮助 |
| Ctrl+S | 编辑器保存 |
| Ctrl+Space | 切换输入法 |
| ✕ / △ 长按 | 无(这两个长按码只有启动器认) |
| ◯ / ⬠ | 背光浮层(写回共享设置 `backlight`) |

编辑器里 Enter 是换行不是保存 —— 这是真键盘,笔记本来就多行。Esc 退出编辑器时
有改动会弹「保存 / 放弃 / 取消」三选。

## 设置

`s` 进设置页,↑↓ 选行、Enter 开选项浮层、Esc 返回列表。**键名都带 `flomo_` 前缀**,
存在同一个 `~/.pjournal-lvgl/settings/` 目录里(一键一文件),和 pjournal / 启动器
共用的 `ui_font_size` / `font_size` / `font_file` **不互通** —— 启动器也读
`ui_font_size`,共用的话在浮墨里调一次字号会把启动器的网格一起放大。

| 键 | 含义 | 默认 | 范围 |
|---|---|---|---|
| `flomo_ui_font_size` | 界面字号(标题/列表/状态栏) | 40 | 24..60 步进 2 |
| `flomo_font_size` | 编辑字号(编辑器/输入框/详情正文) | 40 | 16..72 步进 2 |
| `flomo_font_file` | 正文字体 | 空 → `$HOME/.fonts/Go-LavaPropo-NF-R.ttf` | 空 / 字体列表 |
| `flomo_font_bold_file` | 粗体字体 | 空 → `$HOME/.fonts/Go-Lava-NF-B.ttf` | 空 / 字体列表 |

**主题是唯一的共享键** —— `theme` 是 pjournal / 启动器 / 浮墨三个 app 一起变的,
在设置里换主题会把整台设备的配色一起换掉,这是故意的。

字体列表来自 `$HOME/.fonts` 与 `/usr/share/fonts` 的扫描结果(FontManager),
设置行和选项里只显示文件名,存的是完整路径。改字号/字体/主题当场生效:
`reload_fonts()` 重挂 `g_style` + 全套字体对象,然后整片 `render()`。


## 界面约定

- 正文/界面各一套「正文 + 粗体」字体,字号读浮墨自己的设置(默认都是 40)。
  两个字体都是 19MB 的全量 CJK + Nerd Font 补丁字体(`fc-query` 查过,`4e00-9fef` 在内),
  混排不缺字;粗体照样挂 `fallback = 正文字体`,防的是以后换成纯拉丁粗体时中文变豆腐块。
- 纵向写死的像素一律过 `ui_px()`,基线字号 40。字号改了框架不会把字切掉。
- 图标用 `Go-LavaPropo-NF` 里确认过的码位,**不用** `LV_SYMBOL_*`(那套字体的
  `LV_SYMBOL_EDIT` 码位上是八角星不是铅笔)。标题栏的 flomo 图标 `U+F1AF1` 是补充
  平面的 4 字节码位(UTF-8 `F3 B1 AB B1`),LVGL 的 UTF-8 解码和 fallback 都吃得住。
- 列表卡片两行:`MM-DD HH:MM` + `#tag` + 未同步标记 `*`,第二行正文首行截断。
  选中整行反色。列表用手动窗口化,不用 LVGL 滚动容器。

## 编辑器里的标记渲染

编辑器**所见即所得**:打 `**粗体**` 屏幕上就是粗体,标记本身不显示。`lv_textarea`
仍然是唯一的数据源和输入控件(`flomo_ui.cpp` 的 `commit_editor()` 一行没改),在它正上方
盖了一个不透明的容器把原文整个遮住,里面按标记排版重画一遍。

只画**浮墨同步协议认得的**那几个(`flomo_api.cpp` 的 `apply_inline_formats` /
`text_to_html`)—— 编辑器里看到的必须和同步出去再拉回来的完全一致:

| 写法 | 显示 |
|---|---|
| `**x**` | x 用粗体字体 |
| `__x__` | x 加下划线 |
| `==x==` | x 底色是主题的 accent(字改成背景色压在上面) |
| 行首 `- ` / `* ` | 换成 `•` |
| 行首 `1. ` / `1、` | 原样显示(同步出去就是这个) |

标题 `#`、反引号、`~~` 这些协议不认的**一律不渲染** —— 渲染了就是骗人:屏幕上看着是标题,
同步回来还是普通一行。存进 `memos.json` 的永远带标记的原文,渲染只影响显示。

排版只算一遍(`md_layout`),碎片摆放、光标位置、输入法候选条锚点全从同一个结果读,
所以三者不会各算各的、对不上。光标停在某对标记**里面**时那一对不隐藏 —— 不然用户
既看不到也删不掉它。光标是叠加层自己画的 2px 竖条(500ms 闪),textarea 那个被盖住了。

叠加层是**可点击**的,点击不会穿到底下的 textarea,而是按排版反推源字节位置再挪光标;
所以点在有标记的行上也落在看到的那个字上。

## 数据与同步

协议照搬原工程:`https://flomoapp.com/api/v1`,
`sign = md5(按 key 排序的 k=v 用 & 连接 + dbbc3dd73364b4084c3a69346e0ce2b2)`。

同步跑在 `std::thread` 上,主线程只在 `flomo_ui_tick()` 里轮询 mutex + flag。
**绝不在主线程等网络** —— pjournal 的 webdav_sync 是主线程阻塞式的(70s 超时),
在 flomo 这里编辑到一半卡住不可接受。同步线程不碰任何 LVGL 对象。

同步完成时若用户正在编辑器里,只更新状态栏、不整片重绘 —— 否则会把他正在打的字
连同 textarea 一起重建掉。
