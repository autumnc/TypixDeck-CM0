cmake_minimum_required(VERSION 3.20)
project(typix_launcher VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE OFF)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

# pjournal 的源码树:LVGL/FreeType/lv_conf.h 和几个公用 .cpp 都从那儿来。设备上源码同步
# 到 /home/ywz/build/pjournal-lvgl-typix,所以构建脚本会把这个变量指过去。
# 这么做的理由和 pjournal 那边选板载编译的理由一样:fcitx5 之外的东西看着能交叉编,但
# LVGL 是同一份,lv_conf.h 也必须只有一份,索性整棵共用。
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
# 这些文件对 app_ui 零依赖(linux_input.cpp 只要下面那 5 个 extern "C" 符号,由
# launcher_ui.cpp 提供),所以一行不改。见 README/计划里的复用清单。
set(PJOURNAL_SHARED_SRC
    ${PJOURNAL_SRC}/src/linux_input.cpp
    ${PJOURNAL_SRC}/src/linux_console.cpp
    ${PJOURNAL_SRC}/src/linux_volume.cpp
    ${PJOURNAL_SRC}/src/backlight.cpp
    ${PJOURNAL_SRC}/src/settings.cpp
    ${PJOURNAL_SRC}/src/safe_file.cpp
    ${PJOURNAL_SRC}/src/font_manager.cpp
    ${PJOURNAL_SRC}/src/wifi_manager.cpp
    ${PJOURNAL_SRC}/src/voice_overlay.cpp
    ${PJOURNAL_SRC}/src/process_utils.cpp)

add_executable(typix-launcher
    src/main.cpp
    src/apps.cpp
    src/launcher_ui.cpp
    ${PJOURNAL_SHARED_SRC})

target_include_directories(typix-launcher PRIVATE
    include
    ${PJOURNAL_SRC}/include
    ${PJOURNAL_SRC}/third_party/freetype/include)
target_link_libraries(typix-launcher PRIVATE lvgl freetype m pthread)
target_compile_definitions(typix-launcher PRIVATE
    PJOURNAL_DEFAULT_WIDTH=${PJOURNAL_DEFAULT_WIDTH}
    PJOURNAL_DEFAULT_HEIGHT=${PJOURNAL_DEFAULT_HEIGHT}
    PJOURNAL_DEFAULT_INPUT="${PJOURNAL_DEFAULT_INPUT}"
    PJOURNAL_DEFAULT_EXTRA_INPUTS="${PJOURNAL_DEFAULT_EXTRA_INPUTS}"
    PJOURNAL_DEFAULT_TOUCH="${PJOURNAL_DEFAULT_TOUCH}")
target_compile_options(typix-launcher PRIVATE -Wall -Wextra -Wno-unused-parameter)

install(TARGETS typix-launcher RUNTIME DESTINATION bin)
