cmake_minimum_required(VERSION 3.20)
project(typix_gtd VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE OFF)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

# pjournal 的源码树:LVGL/FreeType/lv_conf.h、状态栏与字体那几个公用 .cpp、JSON 解析、
# fcitx5 输入法后端都从那儿来。设备上源码同步到 /home/ywz/build/pjournal-lvgl-typix,
# 所以构建脚本会把这个变量指过去。理由和 Launcher 那边一样:LVGL 是同一份,lv_conf.h
# 也必须只有一份,fcitx5 后端又只能在设备上原生编(要设备的 glib)。
set(PJOURNAL_SRC "${CMAKE_CURRENT_SOURCE_DIR}/../pjournal-lvgl-typix" CACHE PATH
    "pjournal-lvgl-typix 源码树(LVGL/FreeType/lv_conf.h/公用源码)")
if(NOT EXISTS "${PJOURNAL_SRC}/third_party/lvgl/lvgl.h")
    message(FATAL_ERROR "PJOURNAL_SRC 里没有 third_party/lvgl:${PJOURNAL_SRC}")
endif()

# ---- TypixDeck 的默认值 ----------------------------------------------------
# 和 pjournal-lvgl-typix/CMakeLists.txt 的 PJOURNAL_TARGET_TYPIX 分支逐字一致,那份是
# 唯一权威。换设备时两边都要改。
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

# ---- 输入法 ----------------------------------------------------------------
# 原来是 pkg-config gio-2.0 + start-group 那一整套。输入法搬进常驻进程 typix-imed
# 之后,本工程只编一个纯 POSIX 的 socket 客户端(typix_ime.cpp + channel + proto),
# **从此不链 glib** —— 也不需要 gio-dev 了。运行期要有 typix-imed 在跑;它不在就退化成
# 没有输入法,不崩。
#
# 静态分支由 cmake/aarch64-typix.cmake(交叉编给板子)置位。
option(GTD_STATIC "静态链接(交叉编给 TypixDeck 时由工具链置位)" OFF)

# ---- LVGL + FreeType -------------------------------------------------------
# 和 pjournal 一样:让 lv_conf.h 走 include 路径找(lv_conf.h 在 pjournal 树根),
# 并且在构建目录里编一份自己的 liblvgl/libtf。CM0 上这一份首次要编 20~40 分钟。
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

# ---- 从 pjournal 树里直接编进来的公用源码 -----------------------------------
set(PJOURNAL_SHARED_SRC
    ${PJOURNAL_SRC}/src/linux_input.cpp
    ${PJOURNAL_SRC}/src/linux_console.cpp
    ${PJOURNAL_SRC}/src/linux_volume.cpp
    ${PJOURNAL_SRC}/src/backlight.cpp
    ${PJOURNAL_SRC}/src/settings.cpp
    ${PJOURNAL_SRC}/src/safe_file.cpp
    # json_parser.cpp(JsonValue)在 Linux 上落盘走的是 esp32_compat 里那几个
    # safeWriteFile/readWholeFile 别名,不带上它链不过。
    ${PJOURNAL_SRC}/src/esp32_compat.cpp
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
    ${PJOURNAL_SRC}/src/voice_hold.cpp
    ${PJOURNAL_SRC}/port/esp32_main/json_parser.cpp)

add_executable(typix-gtd
    src/main.cpp
    src/gtd_ui.cpp
    ${PJOURNAL_SHARED_SRC})

target_include_directories(typix-gtd PRIVATE
    include
    ${PJOURNAL_SRC}/include
    ${PJOURNAL_SRC}/port/esp32_main
    ${PJOURNAL_SRC}/third_party/freetype/include)
target_compile_definitions(typix-gtd PRIVATE
    PJOURNAL_DEFAULT_WIDTH=${PJOURNAL_DEFAULT_WIDTH}
    PJOURNAL_DEFAULT_HEIGHT=${PJOURNAL_DEFAULT_HEIGHT}
    PJOURNAL_DEFAULT_INPUT="${PJOURNAL_DEFAULT_INPUT}"
    PJOURNAL_DEFAULT_EXTRA_INPUTS="${PJOURNAL_DEFAULT_EXTRA_INPUTS}"
    PJOURNAL_DEFAULT_TOUCH="${PJOURNAL_DEFAULT_TOUCH}")
target_compile_options(typix-gtd PRIVATE
    -Wall -Wextra -Wno-unused-parameter)

# 产物是单个静态 ELF,设备上直接跑,不依赖任何 .so。没有 glib 之后只剩
# libc/libstdc++/pthread。链接期会报 dlopen/getaddrinfo/getpwuid 的「在静态链接的
# 程序里使用」警告 —— 不影响。
if(GTD_STATIC)
    target_link_options(typix-gtd PRIVATE -static -static-libgcc -static-libstdc++)
endif()
target_link_libraries(typix-gtd PRIVATE lvgl freetype m pthread)

install(TARGETS typix-gtd RUNTIME DESTINATION bin)
