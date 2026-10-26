cmake_minimum_required(VERSION 3.20)
project(file_manager VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE OFF)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

# pjournal 的源码树:LVGL/FreeType/lv_conf.h 和一批零依赖的 .cpp 都从那儿来。和
# Launcher/flomo/neteasemusic 用的是同一份。这么做的理由是 lv_conf.h 必须全局只有一份。
set(PJOURNAL_SRC "${CMAKE_CURRENT_SOURCE_DIR}/../pjournal-lvgl-typix" CACHE PATH
    "pjournal-lvgl-typix 源码树(LVGL/FreeType/lv_conf.h/公用源码)")
if(NOT EXISTS "${PJOURNAL_SRC}/third_party/lvgl/lvgl.h")
    message(FATAL_ERROR "PJOURNAL_SRC 里没有 third_party/lvgl:${PJOURNAL_SRC}")
endif()

# ---- TypixDeck 的默认值 ----------------------------------------------------
# 与 pjournal-lvgl-typix/CMakeLists.txt 的 PJOURNAL_TARGET_TYPIX 分支逐字一致。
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
# 原来是 pkg-config gio-2.0 + start-group 那一整套。输入法搬进常驻进程 typix-imed
# 之后,本工程只编一个纯 POSIX 的 socket 客户端(typix_ime.cpp + channel + proto),
# **从此不链 glib**,设备上也不再需要 gio-dev。运行期要有 typix-imed 在跑;它不在就
# 退化成没有输入法,不崩。

# ---- 从 pjournal 树里直接编进来的公用源码 -----------------------------------
# linux_input.cpp 只向上要 5 个 extern "C" 符号(app_ui_handle_key / app_ui_request_quit /
# app_ui_is_main_screen / app_ui_voice_hold_begin / app_ui_voice_hold_end),由 fm_ui.cpp
# 提供,所以一行不改。wifi_manager.cpp 靠起 wpa_cli/dhcpcd 子进程问状态,所以要带
# process_utils.cpp。输入法只要 fcitx5 前端(用户指定),不编 linux_ime.cpp/IME.cpp ——
# 那是一条「内置拼音 + yong」的完整栈,我们不用。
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
    ${PJOURNAL_SRC}/src/text_utils.cpp
    ${PJOURNAL_SRC}/src/typix_ime.cpp
    ${PJOURNAL_SRC}/src/typix_ime_channel.cpp
    ${PJOURNAL_SRC}/src/typix_frame.cpp
    ${PJOURNAL_SRC}/src/typix_ime_proto.cpp
    # 听写:录音 + 百度识别都在常驻的 typix-voice-agent 里,app 侧只有一条 unix
    # socket 的瘦客户端(typix_voice)和一层 LVGL 胶水(voice_hold)。
    ${PJOURNAL_SRC}/src/typix_voice.cpp
    ${PJOURNAL_SRC}/src/voice_hold.cpp)

add_executable(file-manager
    src/main.cpp
    src/fm_fs.cpp
    src/fm_text.cpp
    src/fm_image.cpp
    src/fm_video.cpp
    src/fm_ui.cpp
    ${PJOURNAL_SHARED_SRC})

target_include_directories(file-manager PRIVATE
    include
    ${PJOURNAL_SRC}/include
    ${PJOURNAL_SRC}/third_party/freetype/include)
target_compile_options(file-manager PRIVATE
    -Wall -Wextra -Wno-unused-parameter)
target_compile_definitions(file-manager PRIVATE
    PJOURNAL_DEFAULT_WIDTH=${PJOURNAL_DEFAULT_WIDTH}
    PJOURNAL_DEFAULT_HEIGHT=${PJOURNAL_DEFAULT_HEIGHT}
    PJOURNAL_DEFAULT_INPUT="${PJOURNAL_DEFAULT_INPUT}"
    PJOURNAL_DEFAULT_EXTRA_INPUTS="${PJOURNAL_DEFAULT_EXTRA_INPUTS}"
    PJOURNAL_DEFAULT_TOUCH="${PJOURNAL_DEFAULT_TOUCH}")

# ---- 静态链接 --------------------------------------------------------------
# 产物是单个静态 ELF。没有 glib 之后只剩 libc/libstdc++/pthread + 图片解码库。
# 链接期会报 dlopen/getaddrinfo/getpwuid 的「在静态链接的程序里使用」警告 —— 不影响。
#
# 图片解码:-ljpeg -lpng -lgif 是从设备 sysroot 里静态拉的(libpng 还要 -lz)。
target_link_options(file-manager PRIVATE -static -static-libgcc -static-libstdc++)
target_link_libraries(file-manager PRIVATE
    lvgl freetype m pthread
    -ljpeg -lpng -lgif -lz)

install(TARGETS file-manager RUNTIME DESTINATION bin)
