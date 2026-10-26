#ifndef LV_CONF_H
#define LV_CONF_H

// TypixDeck 词典用的 LVGL 配置。和 reader 那份同一套路子(reader 引 pjournal、
// 这里引 reader),差别只有两处:
//   * LV_MEM_SIZE 收到 16MB —— 正文是 litehtml 自己 malloc 的,不占 LVGL 堆,
//     LVGL 这边只剩界面控件和画布。
//   * 控件只留真正用得到的(标签 / 图片 / 画布),别的全关。

#define LV_COLOR_DEPTH 32
#define LV_USE_STDLIB_MALLOC LV_STDLIB_BUILTIN
#define LV_USE_STDLIB_STRING LV_STDLIB_BUILTIN
#define LV_USE_STDLIB_SPRINTF LV_STDLIB_BUILTIN
#define LV_MEM_SIZE (16U * 1024U * 1024U)
// FreeType 那条绘制线程的栈。默认的 8KB 不够 freetype 自己用,编译期就会警告。
#define LV_DRAW_THREAD_STACK_SIZE (64 * 1024)
#define LV_DEF_REFR_PERIOD 16
#define LV_DPI_DEF 130
#define LV_USE_OS LV_OS_PTHREAD
#define LV_USE_LOG 1
#define LV_LOG_LEVEL LV_LOG_LEVEL_WARN
#define LV_USE_ASSERT_NULL 0
#define LV_USE_ASSERT_MALLOC 0

// 界面上写死的拉丁字。正文一律走 FreeType,不用这些。
#define LV_FONT_MONTSERRAT_12 1
#define LV_FONT_MONTSERRAT_14 1
#define LV_FONT_MONTSERRAT_16 1
#define LV_FONT_MONTSERRAT_20 1
#define LV_FONT_MONTSERRAT_24 1
#define LV_FONT_DEFAULT &lv_font_montserrat_20

#define LV_USE_LABEL 1
#define LV_USE_IMAGE 1
#define LV_USE_CANVAS 1

#define LV_USE_FREETYPE 1
#define LV_FREETYPE_CACHE_FT_GLYPH_CNT 512
#define LV_FREETYPE_USE_LVGL_PORT 0

// 词条里的图片:PNG 走 lodepng、JPEG 走 tjpgd,都是 LVGL 自带的。
#define LV_USE_LODEPNG 1
#define LV_USE_TJPGD 1
#define LV_CACHE_DEF_SIZE (4U * 1024U * 1024U)

// 从内存取图片字节解出来用,不落盘、不走文件系统。
#define LV_USE_FS_STDIO 0

#define LV_USE_LINUX_FBDEV 1
#define LV_LINUX_FBDEV_BSD 0
// PARTIAL:整屏重绘会往扫描输出那块内存拷一大块,这台机子的屏挂在 DPI 上,看得见闪。
#define LV_LINUX_FBDEV_RENDER_MODE LV_DISPLAY_RENDER_MODE_PARTIAL
#define LV_LINUX_FBDEV_BUFFER_COUNT 0
#define LV_LINUX_FBDEV_BUFFER_SIZE 768
#define LV_USE_EVDEV 1

#define LV_USE_DEMO_WIDGETS 0
#define LV_USE_DEMO_BENCHMARK 0
#define LV_USE_DEMO_MUSIC 0

#endif
