cmake_minimum_required(VERSION 3.20)
project(flomo_notes VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE OFF)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

# pjournal 的源码树:LVGL/FreeType/lv_conf.h 和一批零依赖的 .cpp 都从那儿来。和
# Launcher/neteasemusic 用的是同一份,设备上同步在 /home/ywz/build/pjournal-lvgl-typix。
# 这么做的理由是 lv_conf.h 必须全局只有一份,而且设备只有板载编译这条可行的路。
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

# ---- 从 pjournal 树里直接编进来的公用源码 -----------------------------------
# linux_input.cpp 只依赖下面 flomo_ui.cpp 提供的 5 个 extern "C" 符号,所以一行不改。
# wifi_manager.cpp 自己不走网络,靠起 wpa_cli/dhcpcd 子进程问状态,所以要带
# process_utils.cpp(我们自己的 HTTP 层不用它 —— 那份在 flomo_http.cpp 里另写)。
# port/esp32_main 那几个是 Flomo API/本地库用的 JSON 解析(它自带一份 safe_file,
# 函数名是 safeWriteFile 这种驼峰,和 src/safe_file.cpp 的下划线版不冲突)。
#
# 输入法走的是共享层:常驻进程 typix-imed 独占 fcitx5 那条 glib/GDBus 连接,这边只编
# 一个纯 POSIX 的 socket 客户端(typix_ime.cpp + channel + proto)。**本工程从此不链
# glib** —— 产物里那 2~3MB 的 glib/gio/gobject 静态闭包没有了,也不需要 gio-dev。
# 代价是运行期要有 typix-imed 在跑(runit 服务);它不在的话输入法自动降级成没有
# (handle_key 恒 false),不崩。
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
    # 听写:录音 + 百度识别都在常驻的 typix-voice-agent 里,app 侧只有一条 unix
    # socket 的瘦客户端(typix_voice)和一层 LVGL 胶水(voice_hold)。
    ${PJOURNAL_SRC}/src/typix_voice.cpp
    ${PJOURNAL_SRC}/src/voice_hold.cpp
    ${PJOURNAL_SRC}/src/hash_utils.cpp
    ${PJOURNAL_SRC}/port/esp32_main/json_parser.cpp
    ${PJOURNAL_SRC}/port/esp32_main/json_utils.cpp
    ${PJOURNAL_SRC}/port/esp32_main/safe_file.cpp)

add_executable(flomo-notes
    src/main.cpp
    src/flomo_http.cpp
    src/flomo_api.cpp
    src/flomo_db.cpp
    src/flomo_sync.cpp
    src/flomo_ui.cpp
    ${PJOURNAL_SHARED_SRC})

target_include_directories(flomo-notes PRIVATE
    include
    ${PJOURNAL_SRC}/include
    ${PJOURNAL_SRC}/port/esp32_main
    ${PJOURNAL_SRC}/third_party/freetype/include)
target_compile_options(flomo-notes PRIVATE
    -Wall -Wextra -Wno-unused-parameter)
target_compile_definitions(flomo-notes PRIVATE
    PJOURNAL_DEFAULT_WIDTH=${PJOURNAL_DEFAULT_WIDTH}
    PJOURNAL_DEFAULT_HEIGHT=${PJOURNAL_DEFAULT_HEIGHT}
    PJOURNAL_DEFAULT_INPUT="${PJOURNAL_DEFAULT_INPUT}"
    PJOURNAL_DEFAULT_EXTRA_INPUTS="${PJOURNAL_DEFAULT_EXTRA_INPUTS}"
    PJOURNAL_DEFAULT_TOUCH="${PJOURNAL_DEFAULT_TOUCH}")

# ---- 输入法:进程内 librime(「rime直连」)-----------------------------------
include(${PJOURNAL_SRC}/cmake/typix_rime.cmake)
typix_enable_direct_rime(flomo-notes)

# ---- 链接 ------------------------------------------------------------------
# 直连 librime 只能链设备上的共享库,所以产物改成动态链接(不再 -static)。
target_link_libraries(flomo-notes PRIVATE lvgl freetype m pthread)

install(TARGETS flomo-notes RUNTIME DESTINATION bin)
