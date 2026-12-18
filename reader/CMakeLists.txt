cmake_minimum_required(VERSION 3.20)
project(typix_reader VERSION 1.0.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE OFF)

option(READER_STATIC "Build a static executable" OFF)
option(READER_TARGET_TYPIX "Use TypixDeck defaults" ON)

if(READER_TARGET_TYPIX)
    set(READER_DEFAULT_INPUT "/dev/input/by-id/usb-TypixDeck_KeebDeck_6R11C_190038000D4330414639382000000000-event-kbd" CACHE STRING "Default keyboard input device")
    set(READER_DEFAULT_EXTRA_INPUTS "/dev/input/by-id/usb-TypixDeck_KeebDeck_6R11C_190038000D4330414639382000000000-if01-event-joystick,/dev/input/by-id/usb-TypixDeck_KeebDeck_6R11C_190038000D4330414639382000000000-event-if01" CACHE STRING "Comma-separated extra evdev devices")
    set(READER_DEFAULT_TOUCH "/dev/input/by-path/platform-i2c@0-event" CACHE STRING "Default pointer/touch device")
else()
    set(READER_DEFAULT_INPUT "/dev/input/event0" CACHE STRING "Default keyboard input device")
    set(READER_DEFAULT_EXTRA_INPUTS "/dev/input/event1" CACHE STRING "Comma-separated extra evdev devices")
    set(READER_DEFAULT_TOUCH "" CACHE STRING "Default pointer/touch device")
endif()
set(READER_DEFAULT_WIDTH 1024 CACHE STRING "Default framebuffer width")
set(READER_DEFAULT_HEIGHT 768 CACHE STRING "Default framebuffer height")

add_compile_definitions(LV_CONF_INCLUDE_SIMPLE)

# --- third party ------------------------------------------------------------

set(FT_DISABLE_ZLIB TRUE CACHE BOOL "" FORCE)
set(FT_DISABLE_BZIP2 TRUE CACHE BOOL "" FORCE)
set(FT_DISABLE_PNG TRUE CACHE BOOL "" FORCE)
set(FT_DISABLE_HARFBUZZ TRUE CACHE BOOL "" FORCE)
set(FT_DISABLE_BROTLI TRUE CACHE BOOL "" FORCE)
add_subdirectory(third_party/freetype EXCLUDE_FROM_ALL)

# demos/tests/docs 已经从这份裁剪过的 lvgl 里删掉了,不关掉这两个开关
# custom.cmake 会拿空的源列表去 add_library,cmake 直接报错。
set(LV_CONF_BUILD_DISABLE_EXAMPLES ON CACHE BOOL "" FORCE)
set(LV_CONF_BUILD_DISABLE_DEMOS ON CACHE BOOL "" FORCE)
set(LV_CONF_BUILD_DISABLE_TESTS ON CACHE BOOL "" FORCE)
# 明说 lv_conf.h 在哪:不设的话 custom.cmake 退到 ${CMAKE_SOURCE_DIR}/lv_conf.h,
# 那要求这个工程是顶层工程 —— 而且它是用文件路径去 add_library 的,不会把这个
# 目录加进头文件搜索路径,lvgl 自己 #include "lv_conf.h" 就找不到。
set(LV_CONF_PATH ${CMAKE_CURRENT_SOURCE_DIR}/lv_conf.h CACHE STRING "" FORCE)
add_subdirectory(third_party/lvgl EXCLUDE_FROM_ALL)
target_include_directories(lvgl PUBLIC third_party/freetype/include)

# --- 输入法:借 pjournal 的共享层(thin socket 客户端) ------------------------
#
# 从前这里单独编一个 reader_ime 库,只为把 pjournal 那份 key_codes.h 和本工程同名的
# 那份隔开(fcitx5_ime.cpp 要前者,两份的取值**不一样**)。输入法搬进常驻进程
# typix-imed 之后,客户端这边只剩纯 POSIX 的 socket 收发,不再 include key_codes.h,
# 那层隔离也就不需要了。这也把 glib/gio 整个闭包从产物里拿掉:那份 glib 现在只背在
# typix-imed 一个常驻进程里。运行期要有 typix-imed 在跑,它不在就退化成没有输入法,
# 不崩。LVGL/FreeType 仍用本工程自己那份 —— lv_conf.h 全机只能有一份。
set(PJOURNAL_SRC "${CMAKE_CURRENT_SOURCE_DIR}/../pjournal-lvgl-typix" CACHE PATH
    "pjournal-lvgl-typix 源码树(共享输入法瘦客户端)")
option(READER_FCITX5 "接上输入法(写笔记、书架改名要打中文)" ON)

# --- FreeInkBook(原样 vendor,别改) -----------------------------------------
#
# src/ 和 include/ 与上游逐字一致 —— 排版引擎有 bug 时先 `diff -r` 比一遍,
# 确认不是我们改出来的再往上游报。平台适配全部写在 src/engine/ 里。
#
# 只有一条例外:TtfFont.cpp 我们不用(stb_truetype 那套),但 FontChain 的
# 实现在它里面,而 PageRenderer 要 FontChain —— 所以还是得编进来。

set(BOOK_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/book)
set(BOOK_SRCS
    ${BOOK_DIR}/src/FreeInkBook.cpp
    ${BOOK_DIR}/src/BookCatalog.cpp
    ${BOOK_DIR}/src/epub/ZipCatalog.cpp
    ${BOOK_DIR}/src/epub/XmlSax.cpp
    ${BOOK_DIR}/src/epub/PackageParsers.cpp
    ${BOOK_DIR}/src/epub/ImageProbe.cpp
    ${BOOK_DIR}/src/epub/Sha1.cpp
    ${BOOK_DIR}/src/text/EntityFilter.cpp
    ${BOOK_DIR}/src/text/Hyphenator.cpp
    ${BOOK_DIR}/src/css/Css.cpp
    ${BOOK_DIR}/src/layout/ChapterLayout.cpp
    ${BOOK_DIR}/src/cache/PageCache.cpp
    ${BOOK_DIR}/src/render/ImageRenderer.cpp
    ${BOOK_DIR}/src/render/TtfFont.cpp
    ${BOOK_DIR}/src/render/PageRenderer.cpp)
# expat / miniz / pngle / tjpgd / libunibreak 都是 .c,单独列出来 —— 它们要按
# C99 编,混进 C++ 源列表会被当成 C++ 编出成片的链接错。
set(BOOK_VENDOR_SRCS
    ${BOOK_DIR}/src/vendor/miniz_impl.c
    ${BOOK_DIR}/src/vendor/expat_xmlparse.c
    ${BOOK_DIR}/src/vendor/expat_xmlrole.c
    ${BOOK_DIR}/src/vendor/expat_xmltok.c
    ${BOOK_DIR}/src/vendor/unibreak_impl.c
    ${BOOK_DIR}/src/vendor/pngle_impl.c
    ${BOOK_DIR}/src/vendor/tjpgd_impl.c)

add_library(freeink_book STATIC ${BOOK_SRCS} ${BOOK_VENDOR_SRCS})
# LARGE profile:整套固定工作集按「RAM 宽裕」那档来(Linux/主机),页容量与字体
# 缓存都放大,少一些重复栅格化。这是编译期旋钮,头文件里按 FREEINK_BOOK_PROFILE
# 分档,所以必须 PUBLIC —— 库和调用方看到的布局得是同一档。
target_compile_definitions(freeink_book PUBLIC FREEINK_BOOK_LARGE=1)
target_include_directories(freeink_book PUBLIC
    ${BOOK_DIR}/include
    ${BOOK_DIR}/third_party/expat
    ${BOOK_DIR}/third_party/miniz
    ${BOOK_DIR}/third_party/libunibreak
    ${BOOK_DIR}/third_party/pngle
    ${BOOK_DIR}/third_party/tjpgd
    ${BOOK_DIR}/third_party/stb)
# 上游是 -Wall -Wextra -Werror 编的,我们不做那么严:vendor 代码不改,警告也
# 不该由我们这边决定要不要放过。
target_compile_options(freeink_book PRIVATE -w)

# LVGL 自带一份 tjpgd(lv_conf.h 里 LV_USE_TJPGD=1,JD_FORMAT=0 输出 RGB888,供
# lv_image 解 JPEG),FreeInkBook 也 vendor 了一份,但配成灰度(JD_FORMAT=2,给
# 书页里的图片用)。两份都导出 jd_prepare / jd_decomp,链接时报 duplicate symbol。
# 它们不是同一份实现,不能二选一(LVGL 那份给不出灰度、book 那份给不出彩色),
# 也不能共用一个 —— 所以只给 book 这边加 -D 把符号改名。源码一个字不动。
foreach(_src ${BOOK_DIR}/src/vendor/tjpgd_impl.c ${BOOK_DIR}/src/render/ImageRenderer.cpp)
    set_property(SOURCE ${_src} APPEND PROPERTY COMPILE_DEFINITIONS
        "jd_prepare=freeink_jd_prepare" "jd_decomp=freeink_jd_decomp")
endforeach()

# --- 微信读书(原样 vendor + 我们写的 shim) ----------------------------------
#
# lib/WeReadWebApi/src 逐字搬过来的那五个 .cpp 组一个静态库。它 #include 的
# Arduino / HalStorage / Logging / mbedtls 之类全部由 src/weread/shim 顶上,所以
# shim 目录必须排在搜索路径最前面(source 里的 BEFORE,以及比任何 -isystem 都早)——
# 不然 mbedtls/sha256.h 会撞上系统里真有的那一份。
#
# ENABLE_CHINESE_VERSION:WeReadClient.cpp / WeReadXhtmlCodec.cpp 整个文件都包在这个
# 宏里(中文版才编),不定义的话这两条是空的,链接期全找不到。
#
# WeReadHttpClient 是个例外:上游那份(esp_http_client / wolfSSL 直连)留成
# WeReadHttpClient.h.upstream 存档,实际编的是 src/weread/WeReadHttpClient.cpp
# (cpp-httplib 版),接口一字未改。

set(WEREAD_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/weread)
file(GLOB WEREAD_SRCS CONFIGURE_DEPENDS ${WEREAD_DIR}/src/*.cpp ${WEREAD_DIR}/support/*.cpp)

add_library(weread STATIC ${WEREAD_SRCS})
target_compile_definitions(weread PRIVATE ENABLE_CHINESE_VERSION)
target_include_directories(weread BEFORE PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src/weread/shim)
target_include_directories(weread PUBLIC
    ${WEREAD_DIR}/src
    ${WEREAD_DIR}/support
    ${CMAKE_CURRENT_SOURCE_DIR}/src/weread)
# vendor 代码不改,警告也不该由我们这边决定要不要放过。
target_compile_options(weread PRIVATE -w)

# --- app --------------------------------------------------------------------

# 递归 glob:平台适配层在 src/engine/ 下,和顶层那些 .cpp 一起编进来。微信读书的
# shim(src/weread/)和从上游 src/util 搬过来的几个纯逻辑文件(src/util/)也在这底下。
file(GLOB_RECURSE READER_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp)

add_executable(typix-reader ${READER_SOURCES})

target_include_directories(typix-reader PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/httplib
    ${PJOURNAL_SRC}/include)
target_include_directories(typix-reader BEFORE PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/weread/shim)

# 小智语音浮层。和输入法客户端一样从 pjournal 那边共享一份 —— 名字跟本工程的重不了
# 叠(voice_overlay.h/.cpp 这边没有),但 include 目录的顺序依旧按上面那句注释:
# pjournal 的 include 排在本工程之后,免得它那份 key_codes.h 挡住本工程的。
target_sources(typix-reader PRIVATE ${PJOURNAL_SRC}/src/voice_overlay.cpp)

target_compile_definitions(typix-reader PRIVATE
    CPPHTTPLIB_OPENSSL_SUPPORT
    CPPHTTPLIB_ZLIB_SUPPORT
    READER_DEFAULT_WIDTH=${READER_DEFAULT_WIDTH}
    READER_DEFAULT_HEIGHT=${READER_DEFAULT_HEIGHT}
    READER_DEFAULT_INPUT="${READER_DEFAULT_INPUT}"
    READER_DEFAULT_EXTRA_INPUTS="${READER_DEFAULT_EXTRA_INPUTS}"
    READER_DEFAULT_TOUCH="${READER_DEFAULT_TOUCH}")

target_link_libraries(typix-reader PRIVATE
    freeink_book weread lvgl freetype ssl crypto z pthread m)

if(READER_FCITX5)
    # 共享输入法瘦客户端(纯 POSIX socket,不碰 glib)。和 app 一起编,省掉一层库。
    target_sources(typix-reader PRIVATE
        ${PJOURNAL_SRC}/src/typix_ime.cpp
        ${PJOURNAL_SRC}/src/typix_ime_channel.cpp
        ${PJOURNAL_SRC}/src/typix_frame.cpp
        ${PJOURNAL_SRC}/src/typix_ime_proto.cpp)
    # ui_edit.cpp 要 include "typix_ime.h",那个头在 pjournal 的 include 里 —— 那个
    # 目录在加浮层源码时已经无条件挂上了(而且排在本工程 include 的**后面**,因为那
    # 里还躺着一份**同名不同值**的 key_codes.h)。改动那一处的顺序前先看一眼
    # build.ninja 里 ui_edit.cpp.o 那行的 -I 次序。
    target_compile_definitions(typix-reader PRIVATE READER_HAS_FCITX5)
    # 进程内 librime(「rime直连」)。直连只能链设备上的共享库,所以产物改成动态链接。
    include(${PJOURNAL_SRC}/cmake/typix_rime.cmake)
    typix_enable_direct_rime(typix-reader)
endif()

# --- 主机侧测试 -------------------------------------------------------------
#
# 只编引擎适配层,不碰 lvgl/freetype —— 改排版或存储时能几秒钟拿到反馈。
# 用法见 scripts/test-host.sh。
option(READER_BUILD_TESTS "Build the host-side engine tests" OFF)
if(READER_BUILD_TESTS)
    add_executable(engine_test
        tests/host/test_engine.cpp
        src/engine/posix_storage.cpp
        src/engine/book_engine.cpp
        src/engine/free_type_font.cpp
        src/engine/reading_font.cpp
        src/engine/reader_font_set.cpp
        src/engine/page_canvas.cpp
        src/file_util.cpp
        src/util.cpp
        src/settings.cpp
        src/shelf.cpp
        src/annotations.cpp
        src/stats_store.cpp
        src/achievements.cpp
        src/txt_import.cpp)
    target_include_directories(engine_test PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(engine_test PRIVATE freeink_book freetype)
endif()
