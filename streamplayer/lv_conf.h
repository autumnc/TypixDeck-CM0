#ifndef LV_CONF_H
#define LV_CONF_H

// 本工程自己的一份 lv_conf.h(照 pjournal-lvgl-typix 那份抄,再按「视频」这边的需要补)。
//
// 为什么要自己带一份:媒体库的封面是 PNG(lodepng),还得让 lv_image 自己去读文件
// (FS 驱动),这两项在共用那份里没开。LVGL 的功能是在**编译 lvgl 库时**由 lv_conf.h
// 定死的 —— 只在 app 侧开是没用的,库那边根本没编进去。所以 CMakeLists 把这个目录
// 放在 include 路径的**最前面**,lvgl 的 .c 和本工程的 .cpp 都取到这一份 ——
// 全工程仍然只有一份配置。bilibili/neteasemusic 两个带封面的 app 也是这个办法。
#define LV_COLOR_DEPTH 32
#define LV_USE_STDLIB_MALLOC LV_STDLIB_BUILTIN
#define LV_USE_STDLIB_STRING LV_STDLIB_BUILTIN
#define LV_USE_STDLIB_SPRINTF LV_STDLIB_BUILTIN
// LVGL 的堆是 .bss 里的静态数组(没碰过的页不占内存),所以放宽一点没代价。
// 比 pjournal 那份的 16MB 大是因为解码后的封面位图也走这个堆。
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

// 封面:lv_image + FS 驱动(路径写 "A:/…" 让 LVGL 自己去读文件再解码)。
#define LV_USE_IMAGE 1
#define LV_USE_CANVAS 1
#define LV_CACHE_DEF_SIZE (4U * 1024U * 1024U)

// emby_client.cpp 取封面时写的是 Format=png,正常回来就是 PNG。有些服务端不认这个
// 参数、照样发 JPEG(netease 那边踩到过:扩展名是 .jpg、Content-Type 也是 jpg,内容
// 却可能是 PNG,反过来也一样),所以两种解码器都留着。
#define LV_USE_LODEPNG 1
#define LV_USE_TJPGD 1

#define LV_USE_FS_STDIO 1
#define LV_FS_STDIO_LETTER 'A'
#define LV_FS_STDIO_PATH ""
#define LV_FS_STDIO_CACHE_SIZE 0

#define LV_USE_FREETYPE 1
#define LV_FREETYPE_CACHE_FT_GLYPH_CNT 512
#define LV_FREETYPE_USE_LVGL_PORT 0

#define LV_USE_LINUX_FBDEV 1
#define LV_LINUX_FBDEV_BSD 0
// PARTIAL 而不是 FULL。FULL 模式下屏幕上一有改动(光标闪一下、列表挪一格)就要整屏
// 重绘再往扫描输出的那块内存里拷 1.5MB;这台机子的屏挂在 DPI 上,拷这么大的块会看见
// 闪。PARTIAL 只画、只拷真正失效的那块,缓冲给满一屏,所以整屏切换时还是一次拷完。
#define LV_LINUX_FBDEV_RENDER_MODE LV_DISPLAY_RENDER_MODE_PARTIAL
#define LV_LINUX_FBDEV_BUFFER_COUNT 0
#define LV_LINUX_FBDEV_BUFFER_SIZE 768
#define LV_USE_EVDEV 1

#define LV_USE_DEMO_WIDGETS 0
#define LV_USE_DEMO_BENCHMARK 0
#define LV_USE_DEMO_MUSIC 0

#endif
