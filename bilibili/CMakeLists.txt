cmake_minimum_required(VERSION 3.20)
project(typix_bilibili VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE OFF)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

# pjournal 的源码树:LVGL/FreeType/lv_conf.h、共用输入层、fcitx5 输入法后端都从那儿来。
# lv_conf.h 必须全局只有一份,所以不能自己带。
set(PJOURNAL_SRC "${CMAKE_CURRENT_SOURCE_DIR}/../pjournal-lvgl-typix" CACHE PATH
    "pjournal-lvgl-typix 源码树(LVGL/FreeType/lv_conf.h/公用源码)")
if(NOT EXISTS "${PJOURNAL_SRC}/third_party/lvgl/lvgl.h")
    message(FATAL_ERROR "PJOURNAL_SRC 里没有 third_party/lvgl:${PJOURNAL_SRC}")
endif()

# ---- TypixDeck 的默认值(与 pjournal/Launcher/GTD/weather 逐字一致)---------
set(BILI_DEFAULT_WIDTH 1024 CACHE STRING "Default framebuffer width")
set(BILI_DEFAULT_HEIGHT 768 CACHE STRING "Default framebuffer height")
set(BILI_DEFAULT_INPUT
    "/dev/input/by-id/usb-TypixDeck_KeebDeck_6R11C_190038000D4330414639382000000000-event-kbd"
    CACHE STRING "Default keyboard input device")
set(BILI_DEFAULT_EXTRA_INPUTS
    "/dev/input/by-id/usb-TypixDeck_KeebDeck_6R11C_190038000D4330414639382000000000-if01-event-joystick,/dev/input/by-id/usb-TypixDeck_KeebDeck_6R11C_190038000D4330414639382000000000-event-if01"
    CACHE STRING "Comma-separated extra evdev keyboard/control devices")
set(BILI_DEFAULT_TOUCH "/dev/input/by-path/platform-i2c@0-event" CACHE STRING
    "Default pointer/touch input device")

# ---- 输入法 ----------------------------------------------------------------
# B 站搜索以中文关键词为主,所以输入法不是可选项。从前这里是一整套 pkg-config gio-2.0
# + start-group 的样板;输入法搬进常驻进程 typix-imed 之后本工程只编一个纯 POSIX 的
# socket 客户端(typix_ime.cpp + channel + proto),**从此不链 glib** —— 产物里那 2~3MB
# 的 glib/gio/gobject 闭包没有了,设备上也不再需要 gio-dev。运行期要有 typix-imed 在跑;
# 它不在就退化成没有输入法,不崩。
option(BILI_STATIC "静态链接(交叉编给 TypixDeck 时由工具链置位)" OFF)

# ---- OpenSSL libcrypto(WBI 签名的 MD5)--------------------------------------
# 用 pkg-config 而不是 find_package(OpenSSL):交叉模式下 sysroot 里只有 .a,
# find_package 会去找设备上没装的 CMake config。
find_package(PkgConfig REQUIRED)
# 和 weather 同一条路(它用 libcrypto 做 JWT 的 Ed25519)。不用 find_package(OpenSSL):
# 交叉模式下 sysroot 里只有 .a,find_package 会去找设备上没装的 CMake config。
pkg_check_modules(CRYPTO REQUIRED libcrypto)
execute_process(
    COMMAND ${PKG_CONFIG_EXECUTABLE} --static --libs libcrypto
    OUTPUT_VARIABLE CRYPTO_STATIC_LDFLAGS
    OUTPUT_STRIP_TRAILING_WHITESPACE)
if(NOT CRYPTO_STATIC_LDFLAGS)
    message(FATAL_ERROR "pkg-config --static --libs libcrypto 没有输出")
endif()

# ---- LVGL + FreeType -------------------------------------------------------
# 本工程目录排在 PJOURNAL_SRC **前面**:LVGL 也编进这个可执行,它的 .c 文件靠
# LV_CONF_INCLUDE_SIMPLE 找 lv_conf.h。谁在前面就决定了「全工程唯一那份 lv_conf.h」
# 是本工程根目录下那份 —— 封面 PNG(lodepng)、二维码(qrcode)、FS 驱动都在上面开着,
# pjournal 共用那份没开。两个都放进同一个编译单元树里,配置必须一致,不能分开。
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
# linux_input.cpp 自带 TypixDeck 的整套键位约定(✕→返回 / △→回启动器 / ◯⬠→背光 /
# Ctrl+Space→输入法),只依赖本工程 ui.cpp 提供的 5 个 extern "C" app_ui_* 符号。
# 这一串就是它的依赖闭包:input→{backlight, console, volume}→settings→safe_file。
set(PJOURNAL_SHARED_SRC
    ${PJOURNAL_SRC}/src/linux_input.cpp
    ${PJOURNAL_SRC}/src/linux_console.cpp
    ${PJOURNAL_SRC}/src/linux_volume.cpp
    ${PJOURNAL_SRC}/src/backlight.cpp
    ${PJOURNAL_SRC}/src/settings.cpp
    ${PJOURNAL_SRC}/src/safe_file.cpp
    ${PJOURNAL_SRC}/src/font_manager.cpp
    ${PJOURNAL_SRC}/src/text_utils.cpp
    ${PJOURNAL_SRC}/src/typix_ime.cpp
    ${PJOURNAL_SRC}/src/typix_ime_channel.cpp
    ${PJOURNAL_SRC}/src/typix_frame.cpp
    ${PJOURNAL_SRC}/src/typix_ime_proto.cpp
    # 听写:录音 + 百度识别都在常驻的 typix-voice-agent 里,app 侧只有一条 unix
    # socket 的瘦客户端(typix_voice)和一层 LVGL 胶水(voice_hold)。
    ${PJOURNAL_SRC}/src/typix_voice.cpp
    ${PJOURNAL_SRC}/src/voice_hold.cpp
    ${PJOURNAL_SRC}/src/voice_overlay.cpp)

set(BILI_SOURCES
    src/main.cpp
    src/app.cpp
    src/ui.cpp
    src/ime_bar.cpp
    src/theme.cpp
    src/http.cpp
    src/api.cpp
    src/video.cpp
    ${PJOURNAL_SHARED_SRC})

add_executable(typix-bilibili ${BILI_SOURCES})

target_include_directories(typix-bilibili PRIVATE
    include
    ${PJOURNAL_SRC}/include
    ${PJOURNAL_SRC}/third_party/freetype/include
    third_party
    ${CRYPTO_INCLUDE_DIRS})
target_compile_options(typix-bilibili PRIVATE
    -Wall -Wextra -Wno-unused-parameter ${CRYPTO_CFLAGS_OTHER})
target_compile_definitions(typix-bilibili PRIVATE
    BILI_DEFAULT_WIDTH=${BILI_DEFAULT_WIDTH}
    BILI_DEFAULT_HEIGHT=${BILI_DEFAULT_HEIGHT}
    BILI_DEFAULT_INPUT="${BILI_DEFAULT_INPUT}"
    BILI_DEFAULT_EXTRA_INPUTS="${BILI_DEFAULT_EXTRA_INPUTS}"
    BILI_DEFAULT_TOUCH="${BILI_DEFAULT_TOUCH}")

if(BILI_STATIC)
    # 单个静态 ELF,和 GTD/weather/flomo 一致。没有 glib 之后这里只剩 libc/libstdc++、
    # libcrypto。链接期会刷几条 dlopen/getaddrinfo/getpwuid 的「静态链接里用了它」警告
    # —— 不影响。
    target_link_options(typix-bilibili PRIVATE -static -static-libgcc -static-libstdc++)
endif()
target_link_libraries(typix-bilibili PRIVATE lvgl freetype m pthread
    -Wl,--start-group ${CRYPTO_STATIC_LDFLAGS} -Wl,--end-group)

# ---- 主机端 API 回归(不装到设备,只在开发机上跑真实接口)-------------------
# 和上面的 app 共用 api.cpp/http.cpp,单编一个可执行。跑法见 README.md。
# 这个目标**动态**链接:它只跑在开发机上,而开发机通常只有 libcrypto.so、没有
# libcrypto.a,照 app 那样 -static 会直接「找不到 -lcrypto」。静态只对设备产物有意义。
add_executable(bili-api-test EXCLUDE_FROM_ALL
    tests/api_test.cpp
    src/http.cpp
    src/api.cpp)
target_include_directories(bili-api-test PRIVATE
    include third_party ${CRYPTO_INCLUDE_DIRS})
target_compile_options(bili-api-test PRIVATE
    -Wall -Wextra -Wno-unused-parameter ${CRYPTO_CFLAGS_OTHER})
target_link_libraries(bili-api-test PRIVATE m pthread
    ${CRYPTO_STATIC_LDFLAGS})

install(TARGETS typix-bilibili RUNTIME DESTINATION bin)
