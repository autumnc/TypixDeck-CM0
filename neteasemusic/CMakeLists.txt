cmake_minimum_required(VERSION 3.20)
project(netease_music VERSION 1.0.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE OFF)

option(NETEASE_STATIC "Build a static executable" OFF)
option(NETEASE_TARGET_TYPIX "Use TypixDeck defaults" ON)

if(NETEASE_TARGET_TYPIX)
    set(NETEASE_DEFAULT_WIDTH 1024 CACHE STRING "Default framebuffer width")
    set(NETEASE_DEFAULT_HEIGHT 768 CACHE STRING "Default framebuffer height")
    set(NETEASE_DEFAULT_INPUT "/dev/input/by-id/usb-TypixDeck_KeebDeck_6R11C_190038000D4330414639382000000000-event-kbd" CACHE STRING "Default keyboard input device")
    set(NETEASE_DEFAULT_EXTRA_INPUTS "/dev/input/by-id/usb-TypixDeck_KeebDeck_6R11C_190038000D4330414639382000000000-if01-event-joystick,/dev/input/by-id/usb-TypixDeck_KeebDeck_6R11C_190038000D4330414639382000000000-event-if01" CACHE STRING "Comma-separated extra evdev devices")
    set(NETEASE_DEFAULT_TOUCH "/dev/input/by-path/platform-i2c@0-event" CACHE STRING "Default pointer/touch device")
else()
    set(NETEASE_DEFAULT_WIDTH 1024 CACHE STRING "Default framebuffer width")
    set(NETEASE_DEFAULT_HEIGHT 768 CACHE STRING "Default framebuffer height")
    set(NETEASE_DEFAULT_INPUT "/dev/input/event0" CACHE STRING "Default keyboard input device")
    set(NETEASE_DEFAULT_EXTRA_INPUTS "/dev/input/event1" CACHE STRING "Comma-separated extra evdev devices")
    set(NETEASE_DEFAULT_TOUCH "" CACHE STRING "Default pointer/touch device")
endif()

add_compile_definitions(LV_CONF_INCLUDE_SIMPLE)
# third_party 加进来是为了 httplib:<httplib/httplib.h>。
# tjpgd 那条是给 src/cover.cpp 直接调 jd_prepare/jd_decomp 用的 —— 用的是 LVGL
# 自己编译出来的那份实现,只是把它的头文件路径引出来。
include_directories(${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/include
                    ${CMAKE_CURRENT_SOURCE_DIR}/third_party
                    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/lvgl/src/libs/tjpgd
                    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/lvgl/src/libs/lodepng)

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
add_subdirectory(third_party/lvgl EXCLUDE_FROM_ALL)
target_include_directories(lvgl PUBLIC third_party/freetype/include)

# --- 输入法:借 pjournal 的共享层(thin socket 客户端) ------------------------
#
# 从前本工程自带一份 fcitx5_ime.{h,cpp}(和 pjournal 那份是分叉的),链的是
# glib/gio/gobject 整个静态闭包。输入法搬进常驻进程 typix-imed 之后,本工程只编一个
# 纯 POSIX 的 socket 客户端(typix_ime.cpp + channel + proto),**不再链 glib** ——
# 产物里那 2~3MB 的闭包没有了,设备上也不再需要 gio-dev。运行期要有 typix-imed 在跑,
# 它不在就退化成没有输入法,不崩。LVGL/FreeType 仍用本工程自己那份 —— lv_conf.h
# 全机只能有一份。
set(PJOURNAL_SRC "${CMAKE_CURRENT_SOURCE_DIR}/../pjournal-lvgl-typix" CACHE PATH
    "pjournal-lvgl-typix 源码树(共享输入法瘦客户端)")

# --- app --------------------------------------------------------------------

file(GLOB NETEASE_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp)

add_executable(netease-music
    ${NETEASE_SOURCES}
    ${PJOURNAL_SRC}/src/typix_ime.cpp
    ${PJOURNAL_SRC}/src/typix_ime_channel.cpp
    ${PJOURNAL_SRC}/src/typix_frame.cpp
    ${PJOURNAL_SRC}/src/typix_ime_proto.cpp
    # 小智语音浮层。它只用 read_whole_file,本工程 src/safe_file.cpp 里已经有一份,
    # 所以不带 pjournal 那份 —— 带了就是重复定义。
    ${PJOURNAL_SRC}/src/voice_overlay.cpp)

target_compile_definitions(netease-music PRIVATE
    CPPHTTPLIB_OPENSSL_SUPPORT
    CPPHTTPLIB_ZLIB_SUPPORT
    NETEASE_DEFAULT_WIDTH=${NETEASE_DEFAULT_WIDTH}
    NETEASE_DEFAULT_HEIGHT=${NETEASE_DEFAULT_HEIGHT}
    NETEASE_DEFAULT_INPUT="${NETEASE_DEFAULT_INPUT}"
    NETEASE_DEFAULT_EXTRA_INPUTS="${NETEASE_DEFAULT_EXTRA_INPUTS}"
    NETEASE_DEFAULT_TOUCH="${NETEASE_DEFAULT_TOUCH}")

# m 是给播放通路要的:EQ 的 RBJ 系数靠 pow/sin/cos,重采样靠 lrint。
target_link_libraries(netease-music PRIVATE
    lvgl freetype ssl crypto z pthread m)
# 共享输入法瘦客户端要的头(typix_ime.h)。本工程自己的 include/ 是目录级挂的,
# 排在前面,所以同名头(含 key_codes.h)仍以本工程那份为准。
target_include_directories(netease-music PRIVATE ${PJOURNAL_SRC}/include)

# 进程内 librime(「rime直连」)。直连只能链设备上的共享库,所以产物改成动态链接。
include(${PJOURNAL_SRC}/cmake/typix_rime.cmake)
typix_enable_direct_rime(netease-music)
