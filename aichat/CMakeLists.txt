cmake_minimum_required(VERSION 3.20)
project(aichat_typix VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE OFF)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

# pjournal 的源码树:LVGL/FreeType/lv_conf.h 和一批零依赖的 .cpp 都从那儿来。和
# Launcher / flomo / neteasemusic 用的是同一份,设备上同步在
# /home/ywz/build/pjournal-lvgl-typix。这么做是因为 lv_conf.h 必须全局只有一份,
# 而且设备只有板载编译这条可行的路。
set(PJOURNAL_SRC "${CMAKE_CURRENT_SOURCE_DIR}/../pjournal-lvgl-typix" CACHE PATH
    "pjournal-lvgl-typix 源码树(LVGL/FreeType/lv_conf.h/公用源码)")
if(NOT EXISTS "${PJOURNAL_SRC}/third_party/lvgl/lvgl.h")
    message(FATAL_ERROR "PJOURNAL_SRC 里没有 third_party/lvgl:${PJOURNAL_SRC}")
endif()

# ---- TypixDeck 的默认值 ----------------------------------------------------
set(PJOURNAL_DEFAULT_WIDTH 1024 CACHE STRING "Default framebuffer width")
set(PJOURNAL_DEFAULT_HEIGHT 768 CACHE STRING "Default framebuffer height")
set(PJOURNAL_DEFAULT_INPUT
    "/dev/input/by-id/usb-TypixDeck_KeebDeck_6R11C_190038000D4330414639382000000000-event-kbd"
    CACHE STRING "Default keyboard input device")
set(PJOURNAL_DEFAULT_EXTRA_INPUTS
    "/dev/input/by-id/usb-TypixDeck_KeebDeck_6R11C_190038000D4330414639382000000000-if01-event-joystick,/dev/input/by-id/usb-TypixDeck_KeebDeck_6R11C_190038000D4330414639382000000000-event-if01"
    CACHE STRING "Comma-separated extra evdev keyboard/control devices")
set(PJOURNAL_DEFAULT_TOUCH "/dev/input/by-path/platform-i2c@0-event" CACHE STRING
    "Default pointer/touch input device")

# ---- LVGL + FreeType -------------------------------------------------------
add_compile_definitions(LV_CONF_INCLUDE_SIMPLE)
include_directories(${PJOURNAL_SRC})

set(FT_DISABLE_ZLIB TRUE CACHE BOOL "" FORCE)
set(FT_DISABLE_BZIP2 TRUE CACHE BOOL "" FORCE)
set(FT_DISABLE_PNG TRUE CACHE BOOL "" FORCE)
set(FT_DISABLE_HARFBUZZ TRUE CACHE BOOL "" FORCE)
set(FT_DISABLE_BROTLI TRUE CACHE BOOL "" FORCE)
add_subdirectory(${PJOURNAL_SRC}/third_party/freetype third_party/freetype EXCLUDE_FROM_ALL)
add_subdirectory(${PJOURNAL_SRC}/third_party/lvgl third_party/lvgl EXCLUDE_FROM_ALL)
target_include_directories(lvgl PUBLIC ${PJOURNAL_SRC}/third_party/freetype/include)

# ---- 输入法 ----------------------------------------------------------------
# 曾经这里是一整套 pkg-config gio-2.0 + start-group 的样板。输入法搬进常驻进程
# typix-imed 之后,本工程只编一个纯 POSIX 的 socket 客户端(typix_ime.cpp + channel
# + proto),**从此不链 glib** —— 产物里那 2~3MB 的 glib/gio/gobject 闭包没有了,设备
# 上也不再需要 gio-dev。运行期要有 typix-imed 在跑;它不在就退化成没有输入法,不崩。

# ---- OpenSSL(小智那条 WebSocket-over-TLS 用)-------------------------------
find_package(PkgConfig REQUIRED)
# 设备上装的是静态库(/usr/lib/libssl.a、libcrypto.a)。用它而不是起 openssl s_client
# 子进程:常驻连接是长跑,子进程的 stdin/stdout 管道管理起来麻烦得多。
pkg_check_modules(OPENSSL REQUIRED libssl libcrypto)
execute_process(
    COMMAND ${PKG_CONFIG_EXECUTABLE} --static --libs libssl libcrypto
    OUTPUT_VARIABLE OPENSSL_STATIC_LDFLAGS
    OUTPUT_STRIP_TRAILING_WHITESPACE)
if(NOT OPENSSL_STATIC_LDFLAGS)
    message(FATAL_ERROR "pkg-config --static --libs libssl libcrypto 没有输出")
endif()

# ---- 从 pjournal 树里直接编进来的公用源码 -----------------------------------
# linux_input.cpp 只依赖下面 chat_ui.cpp 提供的 5 个 extern "C" 符号,所以一行不改。
# 听写(typix_voice + 公用帧编解码 + voice_hold 那层胶水)只发 unix socket,录音和
# 百度识别都在常驻的 typix-voice-agent 里 —— 所以这边不再链 linux_audio.cpp(给不了声卡
# 链一大堆 ALSA ioctl 也没用),app 里也不再有自己的录音线程。
# wifi_manager.cpp 自己不走网络,靠起 wpa_cli/dhcpcd 子进程问状态,所以要带
# process_utils.cpp(我们自己的 HTTP 层不用它 —— 那份在 chat_http.cpp 里另写)。
set(PJOURNAL_SHARED_SRC
    ${PJOURNAL_SRC}/src/linux_input.cpp
    ${PJOURNAL_SRC}/src/linux_console.cpp
    ${PJOURNAL_SRC}/src/linux_volume.cpp
    ${PJOURNAL_SRC}/src/backlight.cpp
    ${PJOURNAL_SRC}/src/settings.cpp
    ${PJOURNAL_SRC}/src/safe_file.cpp
    ${PJOURNAL_SRC}/src/font_manager.cpp
    ${PJOURNAL_SRC}/src/wifi_manager.cpp
    ${PJOURNAL_SRC}/src/process_utils.cpp
    ${PJOURNAL_SRC}/src/voice_overlay.cpp
    ${PJOURNAL_SRC}/src/typix_ime.cpp
    ${PJOURNAL_SRC}/src/typix_ime_channel.cpp
    ${PJOURNAL_SRC}/src/typix_frame.cpp
    ${PJOURNAL_SRC}/src/typix_ime_proto.cpp
    ${PJOURNAL_SRC}/src/hash_utils.cpp
    ${PJOURNAL_SRC}/src/markdown.cpp
    ${PJOURNAL_SRC}/src/typix_voice.cpp
    ${PJOURNAL_SRC}/src/voice_hold.cpp
    ${PJOURNAL_SRC}/port/esp32_main/json_parser.cpp
    ${PJOURNAL_SRC}/port/esp32_main/safe_file.cpp)

add_executable(aichat
    src/main.cpp
    src/chat_http.cpp
    src/chat_store.cpp
    src/providers.cpp
    src/md_render.cpp
    src/xiaozhi.cpp
    src/chat_ui.cpp
    ${PJOURNAL_SHARED_SRC})

target_include_directories(aichat PRIVATE
    include
    ${PJOURNAL_SRC}/include
    ${PJOURNAL_SRC}/port/esp32_main
    ${PJOURNAL_SRC}/third_party/freetype/include
    ${OPENSSL_INCLUDE_DIRS})
target_compile_options(aichat PRIVATE
    -Wall -Wextra -Wno-unused-parameter)
target_compile_definitions(aichat PRIVATE
    PJOURNAL_DEFAULT_WIDTH=${PJOURNAL_DEFAULT_WIDTH}
    PJOURNAL_DEFAULT_HEIGHT=${PJOURNAL_DEFAULT_HEIGHT}
    PJOURNAL_DEFAULT_INPUT="${PJOURNAL_DEFAULT_INPUT}"
    PJOURNAL_DEFAULT_EXTRA_INPUTS="${PJOURNAL_DEFAULT_EXTRA_INPUTS}"
    PJOURNAL_DEFAULT_TOUCH="${PJOURNAL_DEFAULT_TOUCH}")

# ---- 静态链接 --------------------------------------------------------------
# 用户要求产物是单个静态 ELF。没有 glib 之后这里只剩 libc/libstdc++/pthread 和
# OpenSSL,不再需要 glib 家族那套 start-group 的循环依赖展开。
# 链接期会报 dlopen/getaddrinfo/getpwuid 的「在静态链接的程序里使用」警告 —— 不影响。
target_link_options(aichat PRIVATE -static -static-libgcc -static-libstdc++)
target_link_libraries(aichat PRIVATE
    lvgl freetype m pthread
    -Wl,--start-group ${OPENSSL_STATIC_LDFLAGS} -Wl,--end-group)

install(TARGETS aichat RUNTIME DESTINATION bin)
