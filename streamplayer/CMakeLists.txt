cmake_minimum_required(VERSION 3.20)
project(typix_streamplayer VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE OFF)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

# pjournal 的源码树:LVGL/FreeType、evdev 输入、背光、ALSA、字体那几个公用 .cpp 都从那儿
# 来。设备上源码同步到 /home/ywz/build/pjournal-lvgl-typix,构建脚本会把这个变量指过去。
# 理由和 GTD/Launcher 一样:LVGL 是同一份。
#
# **本工程没接输入法**:登录框/共享编辑框绝大多数时候是 ASCII。当初不接是因为
# fcitx5_ime.cpp 一链就要拖进整个 glib/gio,那个理由如今不成立了 —— 输入法搬进了常驻
# 进程 typix-imed,客户端只剩纯 POSIX 的 typix_ime.cpp(不碰 glib),想接随时能接
# (还差候选条和键路那部分)。现状是没接,所以本工程对 glib 家族零依赖。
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

# 静态分支由 cmake/aarch64-typix.cmake(交叉编给板子)置位。
option(STREAMPLAYER_STATIC "静态链接(交叉编给 TypixDeck 时由工具链置位)" OFF)

# ---- LVGL + FreeType -------------------------------------------------------
# lv_conf.h 走 include 路径找,并在构建目录里编一份自己的 liblvgl/libtf。
# 本工程目录排在 PJOURNAL_SRC **前面**:封面要 lodepng/FS 驱动,共用那份没开,而 LVGL
# 的功能是编 liblvgl 时定死的 —— 所以得让 lvgl 自己的 .c 也取到本工程根目录这份。
# 谁在路径前头谁就是「全工程唯一那份配置」,全工程仍然只有一份。bilibili/neteasemusic
# 两个带封面的 app 同此办法。
add_compile_definitions(LV_CONF_INCLUDE_SIMPLE)
include_directories(${CMAKE_CURRENT_SOURCE_DIR} ${PJOURNAL_SRC})

set(FT_DISABLE_ZLIB TRUE CACHE BOOL "" FORCE)
set(FT_DISABLE_BZIP2 TRUE CACHE BOOL "" FORCE)
set(FT_DISABLE_PNG TRUE CACHE BOOL "" FORCE)
set(FT_DISABLE_HARFBUZZ TRUE CACHE BOOL "" FORCE)
set(FT_DISABLE_BROTLI TRUE CACHE BOOL "" FORCE)
add_subdirectory(${PJOURNAL_SRC}/third_party/freetype third_party/freetype EXCLUDE_FROM_ALL)
add_subdirectory(${PJOURNAL_SRC}/third_party/lvgl third_party/lvgl EXCLUDE_FROM_ALL)
target_include_directories(lvgl PUBLIC ${PJOURNAL_SRC}/third_party/freetype/include)

# ---- 从 pjournal 树里直接编进来的公用源码 -----------------------------------
# 没接输入法(见上),也没有 wifi_manager.cpp(本 app 不显示网络状态)。
set(PJOURNAL_SHARED_SRC
    ${PJOURNAL_SRC}/src/linux_input.cpp
    ${PJOURNAL_SRC}/src/linux_console.cpp
    ${PJOURNAL_SRC}/src/linux_volume.cpp
    # 播放器的 PCM 出口:裸 ALSA AlsaPcm。设备那块 UAC 声卡只吃 48k/S16_LE/立体声。
    ${PJOURNAL_SRC}/src/linux_audio.cpp
    ${PJOURNAL_SRC}/src/backlight.cpp
    ${PJOURNAL_SRC}/src/settings.cpp
    ${PJOURNAL_SRC}/src/safe_file.cpp
    # json_parser.cpp(JsonValue)在 Linux 上落盘走的是 esp32_compat 里那几个
    # safeWriteFile/readWholeFile 别名,不带上它链不过。
    ${PJOURNAL_SRC}/src/esp32_compat.cpp
    ${PJOURNAL_SRC}/src/font_manager.cpp
    ${PJOURNAL_SRC}/src/process_utils.cpp
    ${PJOURNAL_SRC}/src/text_utils.cpp
    # 听写:录音 + 百度识别都在常驻的 typix-voice-agent 里,app 侧只有一条 unix
    # socket 的瘦客户端(typix_voice + 共用帧编解码)和一层 LVGL 胶水(voice_hold)。
    ${PJOURNAL_SRC}/src/typix_frame.cpp
    ${PJOURNAL_SRC}/src/typix_voice.cpp
    ${PJOURNAL_SRC}/src/voice_hold.cpp
    # 小智语音浮层。
    ${PJOURNAL_SRC}/src/voice_overlay.cpp
    ${PJOURNAL_SRC}/port/esp32_main/json_parser.cpp)

# ---- app -------------------------------------------------------------------
set(STREAMPLAYER_SOURCES
    src/main.cpp
    src/app.cpp
    src/net.cpp
    src/emby_client.cpp
    src/player.cpp
    src/subtitles.cpp
    src/subtitle_stream.cpp
    src/video_layer.cpp
    src/ui_player.cpp
    src/ui_browse.cpp
    src/smb.cpp)

add_executable(typix-streamplayer ${STREAMPLAYER_SOURCES} ${PJOURNAL_SHARED_SRC})

target_include_directories(typix-streamplayer PRIVATE
    include
    third_party
    ${PJOURNAL_SRC}/include
    ${PJOURNAL_SRC}/port/esp32_main
    ${PJOURNAL_SRC}/third_party/freetype/include)
target_compile_definitions(typix-streamplayer PRIVATE
    CPPHTTPLIB_OPENSSL_SUPPORT
    CPPHTTPLIB_ZLIB_SUPPORT
    PJOURNAL_DEFAULT_WIDTH=${PJOURNAL_DEFAULT_WIDTH}
    PJOURNAL_DEFAULT_HEIGHT=${PJOURNAL_DEFAULT_HEIGHT}
    PJOURNAL_DEFAULT_INPUT="${PJOURNAL_DEFAULT_INPUT}"
    PJOURNAL_DEFAULT_EXTRA_INPUTS="${PJOURNAL_DEFAULT_EXTRA_INPUTS}"
    PJOURNAL_DEFAULT_TOUCH="${PJOURNAL_DEFAULT_TOUCH}")
target_compile_options(typix-streamplayer PRIVATE
    -Wall -Wextra -Wno-unused-parameter)

# ssl/crypto 给 httplib 的 HTTPS;z 给它的 Content-Encoding 解压;m 给音频通路的数学;
# pthread 给播放/字幕的后台线程。
target_link_libraries(typix-streamplayer PRIVATE
    lvgl freetype ssl crypto z pthread m)

if(STREAMPLAYER_STATIC)
    # 产物是单个静态 ELF,设备上直接跑,不依赖任何 .so。
    target_link_options(typix-streamplayer PRIVATE -static -static-libgcc -static-libstdc++)
endif()

# ---- root 挂载助手(SMB)-----------------------------------------------------
# 一个独立的小静态程序,不链 LVGL/OpenSSL/httplib —— 它只调 mount(2)/umount2(2)。
# 交叉编后由 scripts/install-smb-root.sh(root)装到 /usr/local/libexec/sbmmount。
add_executable(sbmmount tools/sbmmount.c)
target_compile_options(sbmmount PRIVATE -Wall -Wextra)
if(STREAMPLAYER_STATIC)
    target_link_options(sbmmount PRIVATE -static)
endif()

install(TARGETS typix-streamplayer RUNTIME DESTINATION bin)
