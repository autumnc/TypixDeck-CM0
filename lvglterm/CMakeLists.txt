cmake_minimum_required(VERSION 3.20)
project(lvglterm VERSION 0.2.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE OFF)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

option(LVGLTERM_STATIC "静态链接成单个可执行文件" OFF)
option(LVGLTERM_BUILD_TESTS "编宿主机上的单元测试(不碰 LVGL)" OFF)

# pjournal 的源码树:LVGL/FreeType/lv_conf.h 和一批零依赖的 .cpp 都从那儿来。和
# Launcher/flomo/neteasemusic 用的是同一份。这么做的理由是 lv_conf.h 必须全局只有
# 一份,共享输入法瘦客户端(typix_ime.*)也只有那边一份。
set(PJOURNAL_SRC "${CMAKE_CURRENT_SOURCE_DIR}/../pjournal-lvgl-typix" CACHE PATH
    "pjournal-lvgl-typix 源码树(LVGL/FreeType/lv_conf.h/公用源码)")
if(NOT EXISTS "${PJOURNAL_SRC}/third_party/lvgl/lvgl.h")
    message(FATAL_ERROR "PJOURNAL_SRC 里没有 third_party/lvgl:${PJOURNAL_SRC}")
endif()

# ---- TypixDeck 的默认值 ----------------------------------------------------
# 与 flomo/neteasemusic 的 PJOURNAL_DEFAULT_* 逐字一致。
set(LVGLTERM_DEFAULT_WIDTH 1024 CACHE STRING "默认 framebuffer 宽")
set(LVGLTERM_DEFAULT_HEIGHT 768 CACHE STRING "默认 framebuffer 高")
set(LVGLTERM_DEFAULT_INPUT
    "/dev/input/by-id/usb-TypixDeck_KeebDeck_6R11C_190038000D4330414639382000000000-event-kbd"
    CACHE STRING "默认键盘 evdev 设备")
# 顶排那四颗 Consumer 键(✕/△/◯/⬠)在另一个接口上,漏了它退出和背光就没反应。
set(LVGLTERM_DEFAULT_EXTRA_INPUTS
    "/dev/input/by-id/usb-TypixDeck_KeebDeck_6R11C_190038000D4330414639382000000000-if01-event-joystick,/dev/input/by-id/usb-TypixDeck_KeebDeck_6R11C_190038000D4330414639382000000000-event-if01"
    CACHE STRING "逗号分隔的额外 evdev 设备")

# ---- 宿主机单元测试 --------------------------------------------------------
# 只链要测的那一个 .cpp,不碰 LVGL / framebuffer —— 解析器和键表的行为能在
# 交叉编译之前就定下来。
if(LVGLTERM_BUILD_TESTS)
    enable_testing()
    foreach(_t vt keymap pty sixel)
        add_executable(${_t}_test tests/${_t}_test.cpp src/${_t}.cpp)
        target_include_directories(${_t}_test PRIVATE include)
        target_compile_options(${_t}_test PRIVATE -Wall -Wextra)
        add_test(NAME ${_t} COMMAND ${_t}_test)
    endforeach()

    # vt.cpp 现在依赖 sixel_decode(sixel.cpp),所以 vt_test 也得把 sixel.cpp 链进来。
    target_sources(vt_test PRIVATE src/sixel.cpp)

    # 这两个的源码名带前缀,套不进上面那个 foreach。设置那份还要拉 pjournal 的
    # safe_file.cpp(落盘走它),所以得带上那边的 include 目录。
    add_executable(settings_test tests/settings_test.cpp src/term_settings.cpp
                   ${PJOURNAL_SRC}/src/safe_file.cpp ${PJOURNAL_SRC}/src/settings.cpp)
    add_executable(theme_test tests/theme_test.cpp src/term_theme.cpp)
    foreach(_t settings theme)
        target_include_directories(${_t}_test PRIVATE include ${PJOURNAL_SRC}/include)
        target_compile_options(${_t}_test PRIVATE -Wall -Wextra)
        add_test(NAME ${_t} COMMAND ${_t}_test)
    endforeach()
endif()

# ---- LVGL + FreeType -------------------------------------------------------
add_compile_definitions(LV_CONF_INCLUDE_SIMPLE)
include_directories(${PJOURNAL_SRC})

set(FT_DISABLE_ZLIB TRUE CACHE BOOL "" FORCE)
set(FT_DISABLE_BZIP2 TRUE CACHE BOOL "" FORCE)
# CBDT/CBLC 彩色 emoji(NotoColorEmoji)的位图是 PNG 压缩的,关掉 PNG 就解不出来。
set(FT_DISABLE_PNG FALSE CACHE BOOL "" FORCE)
set(FT_DISABLE_HARFBUZZ TRUE CACHE BOOL "" FORCE)
set(FT_DISABLE_BROTLI TRUE CACHE BOOL "" FORCE)
add_subdirectory(${PJOURNAL_SRC}/third_party/freetype third_party/freetype EXCLUDE_FROM_ALL)
add_subdirectory(${PJOURNAL_SRC}/third_party/lvgl third_party/lvgl EXCLUDE_FROM_ALL)
target_include_directories(lvgl PUBLIC ${PJOURNAL_SRC}/third_party/freetype/include)

# ---- 输入法 ----------------------------------------------------------------
# 从前这里找 pkg-config gio-2.0、把 glib 家族整个静态闭包 start-group 进来。输入法搬进
# 常驻进程 typix-imed 之后,本工程只编一个纯 POSIX 的 socket 客户端(typix_ime.cpp +
# channel + proto),**不再链 glib**。运行期要有 typix-imed 在跑,它不在就退化成没有
# 输入法,不崩。

# ---- 从 pjournal 树里直接编进来的公用源码 -----------------------------------
# 不牵 linux_ime.cpp(那层还挂着内置输入法和 yong),只编共享的瘦客户端。settings.cpp
# 是给 safe_file.cpp 用的:safe_file.cpp 收尾时要写
# ~/.typix-voice/state/edit_pid,那行走 home_dir(),定义在 settings.cpp 里。
add_executable(lvglterm
    src/main.cpp
    src/vt.cpp
    src/sixel.cpp
    src/pty.cpp
    src/keymap.cpp
    src/input.cpp
    src/term_ui.cpp
    src/term_settings.cpp
    src/term_theme.cpp
    src/settings_ui.cpp
    ${PJOURNAL_SRC}/src/linux_console.cpp
    ${PJOURNAL_SRC}/src/backlight.cpp
    ${PJOURNAL_SRC}/src/font_manager.cpp
    ${PJOURNAL_SRC}/src/safe_file.cpp
    ${PJOURNAL_SRC}/src/voice_overlay.cpp
    ${PJOURNAL_SRC}/src/settings.cpp
    ${PJOURNAL_SRC}/src/typix_ime.cpp
    ${PJOURNAL_SRC}/src/typix_ime_channel.cpp
    ${PJOURNAL_SRC}/src/typix_frame.cpp
    ${PJOURNAL_SRC}/src/typix_ime_proto.cpp)

target_include_directories(lvglterm PRIVATE
    include
    ${PJOURNAL_SRC}/include
    ${PJOURNAL_SRC}/third_party/freetype/include)
target_compile_options(lvglterm PRIVATE
    -Wall -Wextra -Wno-unused-parameter)
target_compile_definitions(lvglterm PRIVATE
    LVGLTERM_DEFAULT_WIDTH=${LVGLTERM_DEFAULT_WIDTH}
    LVGLTERM_DEFAULT_HEIGHT=${LVGLTERM_DEFAULT_HEIGHT}
    LVGLTERM_DEFAULT_INPUT="${LVGLTERM_DEFAULT_INPUT}"
    LVGLTERM_DEFAULT_EXTRA_INPUTS="${LVGLTERM_DEFAULT_EXTRA_INPUTS}")

# ---- 链接 ------------------------------------------------------------------
# 进程内 librime(「rime直连」)。直连只能链设备上的共享库,所以产物改成动态链接。
include(${PJOURNAL_SRC}/cmake/typix_rime.cmake)
typix_enable_direct_rime(lvglterm)
target_link_libraries(lvglterm PRIVATE lvgl freetype m pthread)

install(TARGETS lvglterm RUNTIME DESTINATION bin)
