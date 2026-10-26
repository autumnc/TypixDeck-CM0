#ifndef LV_CONF_H
#define LV_CONF_H

#define LV_COLOR_DEPTH 32
#define LV_USE_STDLIB_MALLOC LV_STDLIB_BUILTIN
#define LV_USE_STDLIB_STRING LV_STDLIB_BUILTIN
#define LV_USE_STDLIB_SPRINTF LV_STDLIB_BUILTIN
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
#define LV_USE_IMAGE 1
#define LV_USE_CANVAS 1

#define LV_USE_FREETYPE 1
#define LV_FREETYPE_CACHE_FT_GLYPH_CNT 512
#define LV_FREETYPE_USE_LVGL_PORT 0

// 封面是 JPEG。tjpgd 是 LVGL 自带的那份 tinyjpeg,不引入 libjpeg。
#define LV_USE_TJPGD 1
// 网易的 CDN 会把有些封面做成 PNG 发出来 —— 而且扩展名照样是 .jpg,Content-Type
// 也照样报 image/jpg,只能靠魔数认。Go 版那边 image/jpeg 和 image/png 两个解码器
// 都注册了,这里也得跟齐,否则这类封面一律解不出来(lodepng 也是 LVGL 自带的)。
#define LV_USE_LODEPNG 1
#define LV_CACHE_DEF_SIZE (4U * 1024U * 1024U)

// 微信读书的扫码登录直接用它自带的 qrcode 控件(qrcodegen),不必再 vendor 一份。
#define LV_USE_QRCODE 1

// 封面走 LVGL 自己的解码器(上面开了 tjpgd/lodepng),路径用 stdio 驱动读 ——
// 就一个字盘符 'S',后面接真实绝对路径。lv_init() 会自己把驱动装上。
#define LV_USE_FS_STDIO 1
#define LV_FS_STDIO_LETTER 'S'
#define LV_FS_STDIO_PATH ""
#define LV_FS_STDIO_CACHE_SIZE 0

#define LV_USE_LINUX_FBDEV 1
#define LV_LINUX_FBDEV_BSD 0
// PARTIAL 而不是 FULL。FULL 模式下屏幕上一有改动就要整屏重绘再往扫描输出的那块
// 内存里拷 3MB,这台机子的屏挂在 DPI 上,拷这么大的块会看见闪。PARTIAL 只画、
// 只拷真正失效的那块,缓冲给满一屏,所以整屏切换时还是一次拷完,和原来一样。
#define LV_LINUX_FBDEV_RENDER_MODE LV_DISPLAY_RENDER_MODE_PARTIAL
#define LV_LINUX_FBDEV_BUFFER_COUNT 0
#define LV_LINUX_FBDEV_BUFFER_SIZE 768
#define LV_USE_EVDEV 1

#define LV_USE_DEMO_WIDGETS 0
#define LV_USE_DEMO_BENCHMARK 0
#define LV_USE_DEMO_MUSIC 0

#endif
