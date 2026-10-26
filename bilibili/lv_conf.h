#ifndef LV_CONF_H
#define LV_CONF_H

// 本工程自己的一份 lv_conf.h(照 pjournal-lvgl-typix 那份抄,再按 B 站这边的需要补)。
//
// 为什么必须自己带、而不是用 PJOURNAL_SRC 里那份:封面是 PNG(lodepng)、登录要出二维码
// (qrcode)、画面要画在 canvas / image 上,这几项在共用那份里没开。LVGL 的配置是在
// **编译 lvgl 库时**定死的 —— lvgl 的 .c 文件用哪份 lv_conf.h,功能就有哪些。所以
// 只在 app 侧换一份配置是不行的(库那边没编进去),必须让 lvgl 子目录也用这一份。
// CMakeLists 里把这个目录放在 include 路径的**最前面**,lvgl 和本工程的所有 .c/.cpp
// 就都取到这一份 —— 全工程仍然只有一份配置。

#define LV_COLOR_DEPTH 32
#define LV_USE_STDLIB_MALLOC LV_STDLIB_BUILTIN
#define LV_USE_STDLIB_STRING LV_STDLIB_BUILTIN
#define LV_USE_STDLIB_SPRINTF LV_STDLIB_BUILTIN
// 比 pjournal 那份的 16MB 大:封面解码后的位图走 LVGL 的堆,再留出余量。
#define LV_MEM_SIZE (24U * 1024U * 1024U)
#define LV_DEF_REFR_PERIOD 16
#define LV_DPI_DEF 130
#define LV_DRAW_THREAD_STACK_SIZE (64 * 1024)
#define LV_USE_OS LV_OS_PTHREAD
#define LV_USE_LOG 1
#define LV_LOG_LEVEL LV_LOG_LEVEL_WARN

#define LV_FONT_MONTSERRAT_12 1
#define LV_FONT_MONTSERRAT_14 1
#define LV_FONT_MONTSERRAT_16 1
#define LV_FONT_MONTSERRAT_20 1
#define LV_FONT_MONTSERRAT_24 1
#define LV_FONT_DEFAULT &lv_font_montserrat_20

#define LV_USE_LABEL 1
#define LV_USE_BUTTON 1
#define LV_USE_TEXTAREA 1
#define LV_USE_LIST 1
#define LV_USE_DROPDOWN 1
#define LV_USE_SLIDER 1
#define LV_USE_SWITCH 1
#define LV_USE_TABVIEW 1
#define LV_USE_MSGBOX 1
#define LV_USE_KEYBOARD 1
#define LV_USE_SPINNER 1

// 封面:lv_image + FS 驱动,路径写 "A:/…" 就让 LVGL 自己去读文件解码。
#define LV_USE_IMAGE 1
#define LV_USE_CANVAS 1
#define LV_CACHE_DEF_SIZE (4U * 1024U * 1024U)

// B 站的封面服务按 "@192w_108h_1c.png" 这套后缀出图,回来的是真 PNG。
// lodepng 是 LVGL 自带的那份,不引 libpng。
#define LV_USE_LODEPNG 1
// 扫码登录要出二维码(B 站给的是 otpauth 之外的普通 https 链接,够 qrcode 编码)。
#define LV_USE_QRCODE 1

#define LV_USE_FS_STDIO 1
#define LV_FS_STDIO_LETTER 'A'
#define LV_FS_STDIO_PATH ""
#define LV_FS_STDIO_CACHE_SIZE 0

#define LV_USE_FREETYPE 1
#define LV_FREETYPE_CACHE_FT_GLYPH_CNT 512
#define LV_FREETYPE_USE_LVGL_PORT 0

#define LV_USE_LINUX_FBDEV 1
#define LV_LINUX_FBDEV_BSD 0
// PARTIAL 而不是 FULL。FULL 模式下屏幕上一有改动就要整屏重绘再往扫描输出的那块
// 内存里拷 1.5MB;这台机子的屏挂在 DPI 上,拷这么大的块会看见闪。PARTIAL 只画、
// 只拷真正失效的那块,缓冲给满一屏,所以整屏切换时还是一次拷完,和原来一样。
#define LV_LINUX_FBDEV_RENDER_MODE LV_DISPLAY_RENDER_MODE_PARTIAL
#define LV_LINUX_FBDEV_BUFFER_COUNT 0
#define LV_LINUX_FBDEV_BUFFER_SIZE 768
#define LV_USE_EVDEV 1

#define LV_USE_DEMO_WIDGETS 0
#define LV_USE_DEMO_BENCHMARK 0
#define LV_USE_DEMO_MUSIC 0

#endif
