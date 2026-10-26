cmake_minimum_required(VERSION 3.20)
project(typix_weather VERSION 1.0.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE OFF)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

# pjournal 的源码树:LVGL/FreeType/lv_conf.h 和一批零依赖的 .cpp 都从那儿来。
# 和 Launcher/flomo/reader 用的是同一份。理由是 lv_conf.h 必须全局只有一份。
set(PJOURNAL_SRC "${CMAKE_CURRENT_SOURCE_DIR}/../pjournal-lvgl-typix" CACHE PATH
    "pjournal-lvgl-typix 源码树(LVGL/FreeType/lv_conf.h/公用源码)")
if(NOT EXISTS "${PJOURNAL_SRC}/third_party/lvgl/lvgl.h")
    message(FATAL_ERROR "PJOURNAL_SRC 里没有 third_party/lvgl:${PJOURNAL_SRC}")
endif()

# ---- TypixDeck 的默认值(与 pjournal/Launcher/flomo 逐字一致)----------------
set(WEATHER_DEFAULT_WIDTH 1024 CACHE STRING "Default framebuffer width")
set(WEATHER_DEFAULT_HEIGHT 768 CACHE STRING "Default framebuffer height")
set(WEATHER_DEFAULT_INPUT
    "/dev/input/by-id/usb-TypixDeck_KeebDeck_6R11C_190038000D4330414639382000000000-event-kbd"
    CACHE STRING "Default keyboard input device")
set(WEATHER_DEFAULT_EXTRA_INPUTS
    "/dev/input/by-id/usb-TypixDeck_KeebDeck_6R11C_190038000D4330414639382000000000-if01-event-joystick,/dev/input/by-id/usb-TypixDeck_KeebDeck_6R11C_190038000D4330414639382000000000-event-if01"
    CACHE STRING "Comma-separated extra evdev keyboard/control devices")
set(WEATHER_DEFAULT_TOUCH "/dev/input/by-path/platform-i2c@0-event" CACHE STRING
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

# ---- OpenSSL libcrypto(JWT 的 Ed25519 签名)--------------------------------
# 走 pkg-config 而不是 find_package(OpenSSL):交叉模式下 sysroot 里只有 .a,
# find_package 会去找 CMake config(设备上没装),pkg-config 那条路已经验证过。
find_package(PkgConfig REQUIRED)
pkg_check_modules(CRYPTO REQUIRED libcrypto)
execute_process(
    COMMAND ${PKG_CONFIG_EXECUTABLE} --static --libs libcrypto
    OUTPUT_VARIABLE CRYPTO_STATIC_LDFLAGS
    OUTPUT_STRIP_TRAILING_WHITESPACE)
if(NOT CRYPTO_STATIC_LDFLAGS)
    message(FATAL_ERROR "pkg-config --static --libs libcrypto 没有输出")
endif()

# ---- 从 pjournal 树里直接编进来的公用源码 -----------------------------------
# linux_input.cpp 只依赖下面 ui.cpp 提供的 5 个 extern "C" 符号(app_ui_*),
# 所以一行不改。它自带 TypixDeck 的整套键位约定:✕→回启动器、△→返回/电源菜单、
# ◯⬠→背光、Ctrl+Space→输入法;volume/console 是它的直接依赖。
# port/esp32_main 那几个是和风天气响应用的 JSON 解析(自带一份驼峰 safe_file,
# 和 src/safe_file.cpp 的下划线版函数名不冲突)。
set(PJOURNAL_SHARED_SRC
    ${PJOURNAL_SRC}/src/linux_input.cpp
    ${PJOURNAL_SRC}/src/linux_console.cpp
    ${PJOURNAL_SRC}/src/linux_volume.cpp
    ${PJOURNAL_SRC}/src/backlight.cpp
    ${PJOURNAL_SRC}/src/settings.cpp
    ${PJOURNAL_SRC}/src/safe_file.cpp
    ${PJOURNAL_SRC}/src/voice_overlay.cpp
    ${PJOURNAL_SRC}/src/font_manager.cpp
    ${PJOURNAL_SRC}/port/esp32_main/json_parser.cpp
    ${PJOURNAL_SRC}/port/esp32_main/json_utils.cpp
    ${PJOURNAL_SRC}/port/esp32_main/safe_file.cpp)

add_executable(typix-weather
    src/main.cpp
    src/app.cpp
    src/config.cpp
    src/cities.cpp
    src/http.cpp
    src/jwt.cpp
    src/qweather.cpp
    src/cache.cpp
    src/icons.cpp
    src/theme.cpp
    src/ui.cpp
    ${PJOURNAL_SHARED_SRC})

target_include_directories(typix-weather PRIVATE
    include
    ${PJOURNAL_SRC}/include
    ${PJOURNAL_SRC}/port/esp32_main
    ${PJOURNAL_SRC}/third_party/freetype/include
    ${CRYPTO_INCLUDE_DIRS})
target_compile_options(typix-weather PRIVATE
    -Wall -Wextra -Wno-unused-parameter ${CRYPTO_CFLAGS_OTHER})
target_compile_definitions(typix-weather PRIVATE
    WEATHER_DEFAULT_WIDTH=${WEATHER_DEFAULT_WIDTH}
    WEATHER_DEFAULT_HEIGHT=${WEATHER_DEFAULT_HEIGHT}
    WEATHER_DEFAULT_INPUT="${WEATHER_DEFAULT_INPUT}"
    WEATHER_DEFAULT_EXTRA_INPUTS="${WEATHER_DEFAULT_EXTRA_INPUTS}"
    WEATHER_DEFAULT_TOUCH="${WEATHER_DEFAULT_TOUCH}")

# ---- 静态链接 --------------------------------------------------------------
# 单个静态 ELF,和 Launcher/flomo/reader 一致。libcrypto 静态链会把 JWT 的
# Ed25519 签名路径全包进来(不依赖设备上装没装 openssl 命令)。
option(WEATHER_STATIC "静态链接(设备上跑要开)" ON)
if(WEATHER_STATIC)
    target_link_options(typix-weather PRIVATE -static -static-libgcc -static-libstdc++)
endif()
target_link_libraries(typix-weather PRIVATE
    lvgl freetype m pthread
    -Wl,--start-group ${CRYPTO_STATIC_LDFLAGS} -Wl,--end-group)

install(TARGETS typix-weather RUNTIME DESTINATION bin)
