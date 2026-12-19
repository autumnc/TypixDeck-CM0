cmake_minimum_required(VERSION 3.20)
project(typix_dict VERSION 1.0.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE OFF)

option(DICT_STATIC "Build a static executable" OFF)
option(DICT_TARGET_TYPIX "Use TypixDeck defaults" ON)
option(DICT_BUILD_TESTS "Build the host-side tests" OFF)
option(DICT_FCITX5 "接上 fcitx5 输入法(搜索框要打中文)" ON)

if(DICT_TARGET_TYPIX)
    set(DICT_DEFAULT_INPUT "/dev/input/by-id/usb-TypixDeck_KeebDeck_6R11C_190038000D4330414639382000000000-event-kbd" CACHE STRING "Default keyboard input device")
    set(DICT_DEFAULT_EXTRA_INPUTS "/dev/input/by-id/usb-TypixDeck_KeebDeck_6R11C_190038000D4330414639382000000000-if01-event-joystick,/dev/input/by-id/usb-TypixDeck_KeebDeck_6R11C_190038000D4330414639382000000000-event-if01" CACHE STRING "Comma-separated extra evdev devices")
    set(DICT_DEFAULT_TOUCH "/dev/input/by-path/platform-i2c@0-event" CACHE STRING "Default pointer/touch device")
else()
    set(DICT_DEFAULT_INPUT "/dev/input/event0" CACHE STRING "Default keyboard input device")
    set(DICT_DEFAULT_EXTRA_INPUTS "/dev/input/event1" CACHE STRING "Comma-separated extra evdev devices")
    set(DICT_DEFAULT_TOUCH "" CACHE STRING "Default pointer/touch device")
endif()
set(DICT_DEFAULT_WIDTH 1024 CACHE STRING "Default framebuffer width")
set(DICT_DEFAULT_HEIGHT 768 CACHE STRING "Default framebuffer height")

add_compile_definitions(LV_CONF_INCLUDE_SIMPLE)

# --- 共享的第三方:直接用 reader 那份 -----------------------------------------
#
# lvgl / freetype 在 ../reader/third_party 下已经有一份裁剪好的。各自再 vendor 一份
# 就是两处版本要手动同步,所以这里用变量指过去 —— reader 引 pjournal 也是这个路子。
# lv_conf.h 当然是本工程自己那份(LV_CONF_PATH 是 cache 变量,一个构建目录只能有
# 一份,所以两边各编各的构建目录,互不干扰)。

set(DICT_READER_TP "${CMAKE_CURRENT_SOURCE_DIR}/../reader/third_party" CACHE PATH
    "reader 的第三方源码树(共享其中的 lvgl 与 freetype)")
if(NOT EXISTS "${DICT_READER_TP}/lvgl/CMakeLists.txt")
    message(FATAL_ERROR "DICT_READER_TP 里没有 lvgl/CMakeLists.txt:${DICT_READER_TP}")
endif()

# FreeType 要开 zlib 与 brotli:词典的内嵌字体是 woff/woff2(万象指掌的 16 支里
# 15 支 woff、1 支 woff2),不开这两个开关 FreeType 就认不出这两类容器 —— 扩展平面
# 那几支字体全在 woff 里,掉了它们整片增补区汉字就是豆腐。两样依赖 sysroot 里都有
# (libz.a / libbrotlidec.a)。
set(FT_DISABLE_ZLIB FALSE CACHE BOOL "" FORCE)
set(FT_DISABLE_BZIP2 TRUE CACHE BOOL "" FORCE)
set(FT_DISABLE_PNG TRUE CACHE BOOL "" FORCE)
set(FT_DISABLE_HARFBUZZ TRUE CACHE BOOL "" FORCE)
set(FT_DISABLE_BROTLI FALSE CACHE BOOL "" FORCE)
add_subdirectory(${DICT_READER_TP}/freetype freetype-build EXCLUDE_FROM_ALL)

# FreeType 的 find_package(BrotliDec) 只给出 libbrotlidec,而解码器自己还要
# libbrotlicommon 那几个符号(BrotliSharedDictionaryCreateInstance /
# _kBrotliContextLookupTable …)。动态链时它们是靠 .so 的 DT_NEEDED 带进来的,
# 静态链没人替我们猜 —— sysroot 里两个 .a 都在,补一句点名即可。
if(NOT FT_DISABLE_BROTLI)
    find_library(DICT_BROTLICOMMON_LIB NAMES brotlicommon)
    if(NOT DICT_BROTLICOMMON_LIB)
        message(FATAL_ERROR "找不到 libbrotlicommon(woff2 解码要它)")
    endif()
    target_link_libraries(freetype PRIVATE ${DICT_BROTLICOMMON_LIB})
endif()

# demos/tests/docs 已经从 reader 那份 lvgl 里删掉了,不关掉这两个开关 custom.cmake
# 会拿空的源列表去 add_library,cmake 直接报错。
set(LV_CONF_BUILD_DISABLE_EXAMPLES ON CACHE BOOL "" FORCE)
set(LV_CONF_BUILD_DISABLE_DEMOS ON CACHE BOOL "" FORCE)
set(LV_CONF_BUILD_DISABLE_TESTS ON CACHE BOOL "" FORCE)
# 明说 lv_conf.h 在哪:不设的话 custom.cmake 退到 ${CMAKE_SOURCE_DIR}/lv_conf.h,
# 而它是用文件路径 add_library 的,不会把这个目录加进头文件搜索路径,lvgl 自己
# #include "lv_conf.h" 就找不到。
set(LV_CONF_PATH ${CMAKE_CURRENT_SOURCE_DIR}/lv_conf.h CACHE STRING "" FORCE)
add_subdirectory(${DICT_READER_TP}/lvgl lvgl-build EXCLUDE_FROM_ALL)
# lvgl 开着 LV_USE_FREETYPE,src/libs/freetype/lv_freetype_image.c 直接调 FT_Get_Glyph
# 这些 —— 但它的 CMakeLists 里一个 freetype 都没提(上游是靠用户自己在链接行上排好
# 次序)。不在这里声明的话,链接次序全看各 target 的依赖图怎么排,某个改动把 freetype
# 排到 lvgl 前面就是一片 undefined reference。声明成依赖,次序就由 CMake 保证。
target_include_directories(lvgl PUBLIC ${DICT_READER_TP}/freetype/include)
target_link_libraries(lvgl PUBLIC freetype)

# --- 自持的第三方:litehtml / mdict-cpp ---------------------------------------
#
# 这两份原样 vendor 在 third_party/ 下(只删了用不着的子目录)。构建脚本不用它们
# 自带的 CMakeLists:
#   * litehtml 的那份会拉 clang-tidy 并 -warnings-as-errors,还会 install(EXPORT)
#     一个没进导出集的 gumbo —— 我们只要它的库,所以自己列源文件。
#   * mdict-cpp 的那份会 ExternalProject 拉 gtest / minilzo,并把 GPL-3 的
#     turbobase64 当依赖(base64.h 本地已换成自带的实现,见该文件里的说明)。

set(LITEHTML_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/litehtml)
file(GLOB LITEHTML_SRCS CONFIGURE_DEPENDS ${LITEHTML_DIR}/src/*.cpp)
file(GLOB GUMBO_SRCS CONFIGURE_DEPENDS ${LITEHTML_DIR}/src/gumbo/*.c)
add_library(litehtml STATIC ${LITEHTML_SRCS} ${GUMBO_SRCS})
set_target_properties(litehtml PROPERTIES CXX_STANDARD 17 C_STANDARD 99)
# gumbo 的 .c 之间是 "attribute.h" 这种不带目录的互相引用(上游把 include/gumbo
# 当 PRIVATE 搜索路径挂着)。只给这几个 C 文件加,别加在 target 上 —— 那里面
# parser.h / util.h / error.h 全是烂大街的名字,加到 litehtml 的 C++ 源码上迟早撞。
set_source_files_properties(${GUMBO_SRCS} PROPERTIES
    INCLUDE_DIRECTORIES ${LITEHTML_DIR}/src/gumbo/include/gumbo)
# 上游是开着一长串 -Wall -Wextra -Wpedantic 编的。vendor 代码不改,警告也不该由
# 我们这边决定要不要放过。
target_compile_options(litehtml PRIVATE -w)
target_include_directories(litehtml PUBLIC
    ${LITEHTML_DIR}/include          # <litehtml/document.h> 这套公开 API
    ${LITEHTML_DIR}/include/litehtml # 内部用的是不带前缀的 "document.h"
    ${LITEHTML_DIR}/src/gumbo/include)

set(MDICT_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/mdict-cpp)
add_library(mdict STATIC
    ${MDICT_DIR}/src/mdict.cc
    ${MDICT_DIR}/src/binutils.cc
    ${MDICT_DIR}/src/adler32.cc
    ${MDICT_DIR}/src/mdict_extern.cc
    ${MDICT_DIR}/src/ripemd128.c
    ${MDICT_DIR}/deps/miniz/miniz.c
    ${MDICT_DIR}/deps/miniz/miniz_tinfl.c
    ${MDICT_DIR}/deps/miniz/miniz_tdef.c)
target_compile_options(mdict PRIVATE -w)
target_include_directories(mdict PUBLIC
    ${MDICT_DIR}/src          # <encode/api.h>、"include/mdict.h"
    ${MDICT_DIR}/src/include  # 直接 "mdict.h"
    ${MDICT_DIR}/deps)        # zlib_wrapper.h 里的 "miniz/miniz.h"

# --- 输入法:借 pjournal 的共享层(thin socket 客户端) ------------------------
#
# 从前这里单独编一个 dict_ime 库,只为把 pjournal 那份 key_codes.h 和本工程同名的
# 那份隔开(fcitx5_ime.cpp 要前者)。输入法搬进常驻进程 typix-imed 之后,客户端这边
# 只剩纯 POSIX 的 socket 收发,不再 include key_codes.h,那层隔离也就不需要了 ——
# 三个文件直接进 dict_ui。这也把 glib/gio 整个闭包从产物里拿掉了:那份 glib 现在只
# 背在 typix-imed 一个常驻进程里。运行期要有 typix-imed 在跑,它不在就退化成没有
# 输入法,不崩。
set(PJOURNAL_SRC "${CMAKE_CURRENT_SOURCE_DIR}/../pjournal-lvgl-typix" CACHE PATH
    "pjournal-lvgl-typix 源码树(共享输入法瘦客户端)")

# --- 词典内核(与界面无关,主机上也能单独编) ---------------------------------

set(DICT_CORE_SRCS
    src/dict/dictionary.cpp
    src/dict/mdx_dict.cpp
    src/dict/css_fontface.cpp
    src/dict/resource_name.cpp
    src/dict/dict_font_set.cpp
    src/dict/font_cache.cpp
    src/dict/image_cache.cpp
    src/dict/stb_image_impl.cpp
    src/dict/dict_canvas.cpp
    src/dict/dict_container.cpp
    src/dict/dict_session.cpp
    src/dict/dict_log.cpp
    src/engine/font_chain.cpp
    src/engine/free_type_font.cpp
    src/engine/reading_font.cpp
    src/util.cpp
    src/file_util.cpp)

add_library(dict_core STATIC ${DICT_CORE_SRCS})
target_include_directories(dict_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/src/engine
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/stb    # stb_image.h(单头文件解码器)
    ${DICT_READER_TP}/book/include)
target_link_libraries(dict_core PUBLIC mdict litehtml freetype)
# vendor 的解码器编译单元自带一大堆 -Wunused,别让它淹掉自家代码的警告。
set_source_files_properties(src/dict/stb_image_impl.cpp PROPERTIES COMPILE_OPTIONS "-w")

# --- 界面层 ------------------------------------------------------------------
#
# 界面自己成一个库,好让主机上的无头冒烟测试(tests/host/test_ui.cpp)也能链上它 ——
# 本机没有 SDL,整个 app 是跑不起来的,但「布局对不对、四屏切得过来吗」这些必须验。
#
# 不进这个库的:
#   * main.cpp —— 它自己起 fbdev / evdev / 控制台,测试要自己造显示;
#   * input.cpp / linux_console.cpp —— 只有 main.cpp 用,而且一碰就是真设备;
#   * src/dict/ 与 src/engine/ —— 内核在 dict_core 里,不重复编一遍。

set(DICT_UI_SRCS
    src/app.cpp
    src/backlight.cpp
    src/font_manager.cpp
    src/settings.cpp
    src/theme.cpp
    src/ui.cpp
    src/ui_dict.cpp
    src/ui_edit.cpp
    src/ui_entry.cpp
    src/ui_kit.cpp
    src/ui_library.cpp
    src/ui_search.cpp
    src/ui_settings.cpp)

# 小智语音浮层。和输入法瘦客户端一样从 pjournal 那边共享一份。它只用到
# read_whole_file,本工程 file_util.cpp 已经有一份,所以 safe_file.cpp 不用带 ——
# 带了反而重复定义。
list(APPEND DICT_UI_SRCS ${PJOURNAL_SRC}/src/voice_overlay.cpp)

if(DICT_FCITX5)
    # 共享输入法瘦客户端(纯 POSIX socket,不碰 glib)。和界面一起编,省掉一层库。
    list(APPEND DICT_UI_SRCS
        ${PJOURNAL_SRC}/src/typix_ime.cpp
        ${PJOURNAL_SRC}/src/typix_ime_channel.cpp
        ${PJOURNAL_SRC}/src/typix_frame.cpp
        ${PJOURNAL_SRC}/src/typix_ime_proto.cpp)
endif()

add_library(dict_ui STATIC ${DICT_UI_SRCS})
target_include_directories(dict_ui PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/src)
# 那个目录里还躺着一份同名不同值的 key_codes.h,所以它只能排在本工程 include 的
# **后面** —— 见下面 DICT_FCITX5 里的注释。改动这一行位置前先看一眼 build.ninja 里
# ui.cpp.o 那行的 -I 次序。
target_include_directories(dict_ui PRIVATE ${PJOURNAL_SRC}/include)
target_link_libraries(dict_ui PUBLIC dict_core lvgl z pthread m)

if(DICT_FCITX5)
    # ui_search.cpp 要 include "typix_ime.h"(在 pjournal 的 include 里,上面已经无条件
    # 挂上了)。改动顺序前先看一眼 build.ninja 里 ui_search.cpp.o 那行的 -I 次序。
    target_compile_definitions(dict_ui PRIVATE DICT_HAS_FCITX5)
    # 进程内 librime(「rime直连」)。直连只能链设备上的共享库,所以产物改成动态链接。
    include(${PJOURNAL_SRC}/cmake/typix_rime.cmake)
    typix_enable_direct_rime(dict_ui)
endif()

# --- app --------------------------------------------------------------------
#
# 可执行文件只剩启动这一段:开显示、开两条输入通路、转主循环。界面全在 dict_ui 里。

add_executable(typix-dict
    src/main.cpp
    src/input.cpp
    src/linux_console.cpp)

target_compile_definitions(typix-dict PRIVATE
    DICT_DEFAULT_WIDTH=${DICT_DEFAULT_WIDTH}
    DICT_DEFAULT_HEIGHT=${DICT_DEFAULT_HEIGHT}
    DICT_DEFAULT_INPUT="${DICT_DEFAULT_INPUT}"
    DICT_DEFAULT_EXTRA_INPUTS="${DICT_DEFAULT_EXTRA_INPUTS}"
    DICT_DEFAULT_TOUCH="${DICT_DEFAULT_TOUCH}")

target_link_libraries(typix-dict PRIVATE dict_ui)

if(DICT_STATIC)
    target_link_options(typix-dict PRIVATE -static -static-libgcc -static-libstdc++)
endif()

# --- 主机侧测试 -------------------------------------------------------------
#
# 只编词典内核 + 界面无关的那几层,不碰 lvgl/freetype 之外的显示栈 —— 用真词典
# 验解析对不对时能几秒钟拿到反馈。用法见 scripts/test-host.sh。
if(DICT_BUILD_TESTS)
    add_executable(dict_test tests/host/test_dict.cpp)
    target_include_directories(dict_test PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(dict_test PRIVATE dict_core)

    # 把一条真词条画成 PNG —— P2 的验收就靠它,不开图形界面。
    add_executable(dict_render tests/host/test_render.cpp)
    target_include_directories(dict_render PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(dict_render PRIVATE dict_core)

    # app 里词条视图真正走的那条路(打开 → 查词 → 排版 → 滚动 → 换字号)的冒烟测试。
    add_executable(dict_session tests/host/test_session.cpp)
    target_include_directories(dict_session PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(dict_session PRIVATE dict_core)

    # 把四屏都画一遍存成 PNG。本机没有 SDL(见 lv_conf.h),app 起不来,所以这里
    # 自己造一块显示接上 LVGL,再照设备上的次序推键/推闭包 —— 布局挤没挤、切屏对不对、
    # 查完词正文有没有落进画布,全在这上面先看一遍再上设备。
    add_executable(dict_ui_smoke tests/host/test_ui.cpp)
    target_link_libraries(dict_ui_smoke PRIVATE dict_ui)
endif()
