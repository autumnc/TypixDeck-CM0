cmake_minimum_required(VERSION 3.20)
project(pjournal_lvgl VERSION 1.2.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE OFF)

option(PJOURNAL_STATIC "Build a static executable" ON)
option(PJOURNAL_TARGET_ARM "Tune for target ARMv7 device" OFF)
option(PJOURNAL_TARGET_TYPIX "Use TypixDeck defaults" ON)
option(PJOURNAL_FCITX5 "Build the typix-imed input method daemon (the only glib holder)" ON)
option(PJOURNAL_YONG "Enable the yong input method backend" ON)
option(PJOURNAL_RIME "Enable the direct librime input method backend" ON)
# yong 的源码树直接引用本地一份,不做 submodule、不 vendor。引擎(mb/*.c + llib/*.c)
# 静态链进主程序,不走 dlopen 设备上那个 libmb.so。
set(PJOURNAL_YONG_DIR "/home/ywz/yong" CACHE PATH "yong source tree")
# 设备上的 yong 数据目录(词库/表);x86 本机试的时候用同名环境变量顶掉。
# yong 数据目录(码表/词库)的**预置**路径。留空即运行期用 $HOME/yong;
# 想钉死一个位置再填这里,运行时还能被同名环境变量 PJOURNAL_YONG_DATA 顶掉。
set(PJOURNAL_YONG_DATA "" CACHE STRING "yong data dir on the target (empty = $HOME/yong)")

# 输入法:app 侧只编纯 POSIX 的 socket 客户端(typix_ime.cpp + channel + proto),
# **不链 glib**;那份 glib/gio 全闭包只背在常驻进程 typix-imed 一个可执行文件里(见下面
# 那个 target,glib 的 pkg-config/交叉 sysroot 设置也在那儿)。运行期要有 typix-imed 在
# 跑,它不在就退化成「没有输入法」,不崩。

# TypixDeck 的 CPU 是 Cortex-A53 (ARMv8-A, 带 CRC32/ASIMD)。aarch64 构建按这颗
# CPU 调优,让编译器生成 CRC32/TSO 等更合适的指令。zig 的 clang 包装器不认这组
# GCC 参数,静态备用构建跳过。
if(PJOURNAL_TARGET_TYPIX AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64)$"
   AND CMAKE_C_COMPILER_ID STREQUAL "GNU")
    add_compile_options(-march=armv8-a+crc -mtune=cortex-a53)
endif()

if(PJOURNAL_TARGET_TYPIX)
    set(PJOURNAL_DEFAULT_WIDTH 1024 CACHE STRING "Default framebuffer width")
    set(PJOURNAL_DEFAULT_HEIGHT 768 CACHE STRING "Default framebuffer height")
    set(PJOURNAL_DEFAULT_INPUT "/dev/input/by-id/usb-TypixDeck_KeebDeck_6R11C_190038000D4330414639382000000000-event-kbd" CACHE STRING "Default keyboard input device")
    set(PJOURNAL_DEFAULT_EXTRA_INPUTS "/dev/input/by-id/usb-TypixDeck_KeebDeck_6R11C_190038000D4330414639382000000000-if01-event-joystick,/dev/input/by-id/usb-TypixDeck_KeebDeck_6R11C_190038000D4330414639382000000000-event-if01" CACHE STRING "Comma-separated extra evdev keyboard/control devices")
    set(PJOURNAL_DEFAULT_TOUCH "/dev/input/by-path/platform-i2c@0-event" CACHE STRING "Default pointer/touch input device")
else()
    set(PJOURNAL_DEFAULT_WIDTH 1024 CACHE STRING "Default framebuffer width")
    set(PJOURNAL_DEFAULT_HEIGHT 600 CACHE STRING "Default framebuffer height")
    set(PJOURNAL_DEFAULT_INPUT "/dev/input/event0" CACHE STRING "Default keyboard input device")
    set(PJOURNAL_DEFAULT_EXTRA_INPUTS "/dev/input/event1" CACHE STRING "Comma-separated extra evdev keyboard/control devices")
    set(PJOURNAL_DEFAULT_TOUCH "" CACHE STRING "Default pointer/touch input device")
endif()

# 词库/字表这些二进制资源直接嵌进可执行文件。以前走 objcopy -I binary,但 zig 的
# objcopy 不支持 binary 输入、主机的 objcopy 又编不出 aarch64 目标,交叉编译时这条路
# 走不通。改成生成一段 .incbin 汇编:任何 C 编译器都能过,符号名和 objcopy 的约定
# (_binary_<文件名>_start/_end)保持一致,源码里的 extern 声明一个字都不用动。
function(pjournal_embed_binary src name)
    set(sfile "${CMAKE_CURRENT_BINARY_DIR}/${name}.S")
    file(WRITE "${sfile}"
        "    .section .rodata\n"
        "    .global _binary_${name}_start\n"
        "    .global _binary_${name}_end\n"
        "    .balign 16\n"
        "_binary_${name}_start:\n"
        "    .incbin \"${src}\"\n"
        "_binary_${name}_end:\n"
        "    .balign 1\n")
    add_custom_command(
        OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/${name}.o"
        COMMAND ${CMAKE_C_COMPILER} -c "${sfile}" -o "${CMAKE_CURRENT_BINARY_DIR}/${name}.o"
        DEPENDS "${src}" "${sfile}"
        VERBATIM
    )
    set(PJOURNAL_EMBED_OBJS ${PJOURNAL_EMBED_OBJS} "${CMAKE_CURRENT_BINARY_DIR}/${name}.o" PARENT_SCOPE)
endfunction()

set(PJOURNAL_EMBED_OBJS)
pjournal_embed_binary(${CMAKE_CURRENT_SOURCE_DIR}/port/esp32_main/ime/ime_table_pinyin.bin ime_table_pinyin_bin)
pjournal_embed_binary(${CMAKE_CURRENT_SOURCE_DIR}/port/esp32_main/ime/liangfen.bin liangfen_bin)
pjournal_embed_binary(${CMAKE_CURRENT_SOURCE_DIR}/port/esp32_main/ime/english_words.txt english_words_txt)
# 内置默认模板:首次启动 ~/Templates 不存在时播种(journal_template.cpp 引用)
pjournal_embed_binary(${CMAKE_CURRENT_SOURCE_DIR}/Templates/子弹笔记日记.md pj_tpl0)
pjournal_embed_binary(${CMAKE_CURRENT_SOURCE_DIR}/Templates/晨间日记.md pj_tpl1)
pjournal_embed_binary(${CMAKE_CURRENT_SOURCE_DIR}/Templates/极简日记模板.md pj_tpl2)
pjournal_embed_binary(${CMAKE_CURRENT_SOURCE_DIR}/Templates/项目学习日记.md pj_tpl3)
pjournal_embed_binary(${CMAKE_CURRENT_SOURCE_DIR}/Templates/马伯庸日记模板.md pj_tpl4)
pjournal_embed_binary(${CMAKE_CURRENT_SOURCE_DIR}/Templates/马伯庸日记模板-紧凑.md pj_tpl5)

add_compile_definitions(LV_CONF_INCLUDE_SIMPLE)
include_directories(${CMAKE_CURRENT_SOURCE_DIR})

set(FT_DISABLE_ZLIB TRUE CACHE BOOL "" FORCE)
set(FT_DISABLE_BZIP2 TRUE CACHE BOOL "" FORCE)
# CBDT/CBLC 彩色 emoji(NotoColorEmoji)的位图是 PNG 压缩的,关掉 PNG 就解不出来。
set(FT_DISABLE_PNG FALSE CACHE BOOL "" FORCE)
set(FT_DISABLE_HARFBUZZ TRUE CACHE BOOL "" FORCE)
set(FT_DISABLE_BROTLI TRUE CACHE BOOL "" FORCE)
add_subdirectory(third_party/freetype EXCLUDE_FROM_ALL)

add_subdirectory(third_party/lvgl EXCLUDE_FROM_ALL)
target_include_directories(lvgl PUBLIC third_party/freetype/include)

# yong 引擎 + 桥接层。单独一个静态库,是因为那 42 个老 C 文件要一整套自己的编译选项和
# include 路径(-fms-extensions / -include stdint.h / 一堆 yong 目录),蹭到主程序上会
# 污染其它文件。库不存在时 linux_ime.cpp 走「没有 yong 后端」那条分支。
if(PJOURNAL_YONG AND EXISTS "${PJOURNAL_YONG_DIR}/include/yong.h")
    file(GLOB PJOURNAL_YONG_LLIB "${PJOURNAL_YONG_DIR}/llib/*.c")
    set(PJOURNAL_YONG_MB
        mb/mb.c mb/face.c mb/learn.c mb/assoc.c mb/pyzip.c mb/fuzzy.c
        mb/cset.c mb/sentence.c mb/tools.c mb/correct.c
        common/pinyin.c common/trie.c
        # 拆字(笔画)辅助引擎。它 include 了 common/common.h,靠下面的 CFG_NO_GLIB 绕开 glib
        common/bihua.c)
    foreach(f ${PJOURNAL_YONG_MB})
        list(APPEND PJOURNAL_YONG_ENGINE "${PJOURNAL_YONG_DIR}/${f}")
    endforeach()
    add_library(pjournal_yong STATIC
        ${PJOURNAL_YONG_LLIB}
        ${PJOURNAL_YONG_ENGINE}
        src/yong_bridge.c
        src/yong_bihua_compat.c
        src/yong_s2t.c
        src/yong_ime.cpp)
    # 这两个文件 include 的是 yong 的 common/common.h(glib 只在没定义 CFG_NO_GLIB 时拉进来),
    # 顺带它们要的 y_im_* / YongGetPunc 就是 yong_bihua_compat.c 里那份
    set_source_files_properties(
        "${PJOURNAL_YONG_DIR}/common/bihua.c" src/yong_bihua_compat.c
        PROPERTIES COMPILE_OPTIONS "-DCFG_NO_GLIB")
    target_include_directories(pjournal_yong PUBLIC include)
    target_include_directories(pjournal_yong PRIVATE
        "${PJOURNAL_YONG_DIR}"
        "${PJOURNAL_YONG_DIR}/include"
        "${PJOURNAL_YONG_DIR}/common"
        "${PJOURNAL_YONG_DIR}/llib"
        "${PJOURNAL_YONG_DIR}/mb"
        # src/yong_ime.cpp 的英文代理要调内置输入法(IME.h)
        "${CMAKE_CURRENT_SOURCE_DIR}/port/esp32_main"
        "${CMAKE_CURRENT_SOURCE_DIR}/port/esp32_main/ime")
    target_compile_options(pjournal_yong PRIVATE
        -fms-extensions -fno-strict-aliasing -D_GNU_SOURCE -w
        # 一个 SHELL: 元素,不然 CMake 会把两个 -include 去重拼成 "-include a b"
        "SHELL:-include stdint.h -include stdbool.h")
    target_compile_definitions(pjournal_yong PUBLIC
        PJOURNAL_HAS_YONG PJOURNAL_YONG_DATA="${PJOURNAL_YONG_DATA}")
    # yong 用了 static_assert。glibc 的 assert.h 靠 _GNU_SOURCE(工程里已经全局加了)
    # 就把它定义出来,musl 的则卡在 __STDC_VERSION__ >= 201112L 上——gnu99 编不过。
    # 老实地按 C11 编,别指望某个 libc 的宽容。
    set_target_properties(pjournal_yong PROPERTIES C_STANDARD 11)
else()
    message(STATUS "yong 后端关闭(${PJOURNAL_YONG_DIR}/include/yong.h 不存在)")
endif()

# 直连 librime:走设备上那份动态库(静态 .a 缺一堆依赖)。动态链接后主程序
# 也不再能 -static,下面会强制关掉 PJOURNAL_STATIC。
if(CMAKE_CROSSCOMPILING)
    set(PJOURNAL_SYSROOT "/home/ywz/void/rootfs" CACHE PATH
        "Target rootfs providing dynamic libraries (glib/gio, librime)")
    set(_PJOURNAL_RIME_INCLUDE_DEFAULT "/home/ywz/rime-build/librime-1.17.0/src")
    set(_PJOURNAL_RIME_LIB_DEFAULT "${PJOURNAL_SYSROOT}/usr/lib/librime.so.1.17.0")
else()
    set(_PJOURNAL_RIME_INCLUDE_DEFAULT "/usr/include")
    set(_PJOURNAL_RIME_LIB_DEFAULT "/usr/lib/librime.so")
endif()
set(PJOURNAL_RIME_INCLUDE_DIR "${_PJOURNAL_RIME_INCLUDE_DEFAULT}" CACHE PATH
    "librime public headers (rime_api.h)")
set(PJOURNAL_RIME_LIBRARY "${_PJOURNAL_RIME_LIB_DEFAULT}" CACHE FILEPATH
    "librime shared library")
if(PJOURNAL_RIME)
    if(NOT EXISTS "${PJOURNAL_RIME_INCLUDE_DIR}/rime_api.h")
        message(STATUS "rime 直连后端关闭(${PJOURNAL_RIME_INCLUDE_DIR}/rime_api.h 不存在)")
        set(PJOURNAL_RIME OFF)
    elseif(NOT EXISTS "${PJOURNAL_RIME_LIBRARY}")
        message(STATUS "rime 直连后端关闭(${PJOURNAL_RIME_LIBRARY} 不存在)")
        set(PJOURNAL_RIME OFF)
    endif()
endif()
# 动态链接 librime 后,主程序和 glibc/libstdc++ 也变成运行时解析。主机自带交叉
# 工具链的 glibc(2.43)比设备(2.41)新,直接链会生成设备跑不起来的二进制。
# 要求交叉构建显式给 -DCMAKE_SYSROOT=<目标 rootfs>,否则宁可不启用 rime,
# 让老的纯静态 build-arm 流程保持原样。
if(CMAKE_CROSSCOMPILING AND PJOURNAL_RIME AND NOT CMAKE_SYSROOT)
    message(STATUS "rime 直连后端关闭(交叉编译需 -DCMAKE_SYSROOT=${PJOURNAL_SYSROOT})")
    set(PJOURNAL_RIME OFF)
endif()
# 设备上只有动态 librime,要链它就不能再 -static。
if(PJOURNAL_RIME AND PJOURNAL_STATIC)
    message(STATUS "rime 直连后端使用动态 librime:本次构建关闭 PJOURNAL_STATIC")
    set(PJOURNAL_STATIC OFF)
endif()

add_executable(pjournal-lvgl
    src/main.cpp
    src/safe_file.cpp
    src/process_utils.cpp
    src/hash_utils.cpp
    src/esp32_compat.cpp
    src/settings.cpp
    src/backlight.cpp
    src/journal_storage.cpp
    src/journal_template.cpp
    src/weather_client.cpp
    src/clip_history.cpp
    src/clip_web.cpp
    src/markdown.cpp
    src/vertical_layout.cpp
    src/outline_model.cpp
    src/font_manager.cpp
    src/wifi_manager.cpp
    src/webdav_sync.cpp
    src/file_manager_server.cpp
    src/app_ui.cpp
    src/text_utils.cpp
    src/linux_ime.cpp
    src/typix_ime.cpp
    src/typix_ime_channel.cpp
    src/typix_ime_proto.cpp
    src/typix_frame.cpp
    src/linux_input.cpp
    src/linux_console.cpp
    src/linux_audio.cpp
    src/linux_volume.cpp
    src/typing_click.cpp
    src/click_samples.cpp
    # 由切分脚本烘出来的波形数据,列进来只是为了让 CMake 跟踪它的改动
    src/click_samples_data.inc
    # 听写:录音 + 百度识别都搬到常驻的 typix-voice-agent 里了,app 侧只剩一个
    # 纯 POSIX 的 socket 瘦客户端(typix_voice + 公用帧编解码)和一层 LVGL 胶水
    # (voice_hold)。原先那份 app 内录音的 voice_input.cpp 已删;头文件留着,ESP32
    # 那份移植还在引它。linux_audio.cpp 留着 —— 打字音效 typing_click 在用。
    src/typix_voice.cpp
    src/voice_hold.cpp
    # 小智浮层:13 个 app 共用一份,只读 ~/.typix-voice/state/ 画那块提示。
    src/voice_overlay.cpp
    port/esp32_main/json_utils.cpp
    port/esp32_main/json_parser.cpp
    port/esp32_main/ime/IME.cpp
    port/esp32_main/ime/yong_pinyin.cpp
    port/esp32_main/ime/yong_dict.cpp
    ${PJOURNAL_EMBED_OBJS}
)

target_include_directories(pjournal-lvgl PRIVATE include third_party/freetype/include port/esp32_main port/esp32_main/ime)
target_link_libraries(pjournal-lvgl PRIVATE lvgl freetype m pthread)
target_compile_definitions(pjournal-lvgl PRIVATE
    PJOURNAL_DEFAULT_WIDTH=${PJOURNAL_DEFAULT_WIDTH}
    PJOURNAL_DEFAULT_HEIGHT=${PJOURNAL_DEFAULT_HEIGHT}
    PJOURNAL_DEFAULT_INPUT="${PJOURNAL_DEFAULT_INPUT}"
    PJOURNAL_DEFAULT_EXTRA_INPUTS="${PJOURNAL_DEFAULT_EXTRA_INPUTS}"
    PJOURNAL_DEFAULT_TOUCH="${PJOURNAL_DEFAULT_TOUCH}")

# 直连 librime:走设备上那份动态库(静态 .a 缺一堆依赖)。动态链接后主程序
# 也不再能 -static,上面已经强制关掉 PJOURNAL_STATIC。
if(PJOURNAL_RIME)
    target_sources(pjournal-lvgl PRIVATE src/rime_ime.cpp)
    target_compile_definitions(pjournal-lvgl PRIVATE PJOURNAL_HAS_RIME)
    target_include_directories(pjournal-lvgl PRIVATE ${PJOURNAL_RIME_INCLUDE_DIR})
    target_link_libraries(pjournal-lvgl PRIVATE ${PJOURNAL_RIME_LIBRARY})
    if(CMAKE_CROSSCOMPILING)
        # librime 自己还带 yaml-cpp/leveldb/marisa/opencc/glog 等依赖,链接器和
        # 运行时都得从目标 rootfs 里找,别落到主机的同名库上。
        target_link_directories(pjournal-lvgl PRIVATE
            ${PJOURNAL_SYSROOT}/usr/lib ${PJOURNAL_SYSROOT}/lib)
        target_link_options(pjournal-lvgl PRIVATE
            "-Wl,-rpath-link,${PJOURNAL_SYSROOT}/usr/lib"
            "-Wl,-rpath-link,${PJOURNAL_SYSROOT}/lib")
    endif()
endif()

if(TARGET pjournal_yong)
    target_link_libraries(pjournal-lvgl PRIVATE pjournal_yong)
endif()

# typix-imed:常驻输入法服务。整个源码树里 glib 只背在这一份可执行文件里 —— app 侧连一条
# unix socket 就行,不用再各自静态链一遍 glib/gio/gobject。它不碰 LVGL,所以除了 gio 和
# pthread 什么都不链。
if(PJOURNAL_FCITX5)
    # 交叉编译时 glib/gio 用目标 rootfs 里那套(包含 .a),不能用主机的 pkg-config。
    # rootfs 里的 usr/lib32 就是 usr/lib,所以 pc 文件里的 -L/usr/lib32 也指得对。
    find_package(PkgConfig REQUIRED)
    if(CMAKE_CROSSCOMPILING)
        if(NOT EXISTS "${PJOURNAL_SYSROOT}/usr/lib/pkgconfig/gio-2.0.pc")
            message(FATAL_ERROR "PJOURNAL_SYSROOT=${PJOURNAL_SYSROOT} 里没有 gio-2.0.pc")
        endif()
        set(ENV{PKG_CONFIG_SYSROOT_DIR} "${PJOURNAL_SYSROOT}")
        set(ENV{PKG_CONFIG_LIBDIR}
            "${PJOURNAL_SYSROOT}/usr/lib/pkgconfig:${PJOURNAL_SYSROOT}/usr/share/pkgconfig")
    endif()
    pkg_check_modules(GIO2 REQUIRED IMPORTED_TARGET gio-2.0)

    add_executable(typix-imed
        src/typix_imed.cpp
        src/fcitx5_ime.cpp
        src/typix_frame.cpp
        src/typix_ime_proto.cpp
        src/typix_ime_channel.cpp)
    target_include_directories(typix-imed PRIVATE include ${GIO2_INCLUDE_DIRS})
    target_compile_options(typix-imed PRIVATE -Wall -Wextra -Wno-unused-parameter)
    find_package(Threads REQUIRED)
    target_link_libraries(typix-imed PRIVATE Threads::Threads)
    if(PJOURNAL_STATIC)
        target_link_libraries(typix-imed PRIVATE
            -Wl,--start-group ${GIO2_STATIC_LDFLAGS} -Wl,--end-group)
        target_link_options(typix-imed PRIVATE -static -static-libgcc -static-libstdc++)
    else()
        target_link_libraries(typix-imed PRIVATE PkgConfig::GIO2)
    endif()
    install(TARGETS typix-imed RUNTIME DESTINATION bin)
endif()

target_compile_options(pjournal-lvgl PRIVATE -Wall -Wextra -Wno-unused-parameter)
# lv_blend_neon.S 没写 .note.GNU-stack,显式标记非可执行栈避免链接器告警
target_link_options(pjournal-lvgl PRIVATE -Wl,-z,noexecstack)
if(PJOURNAL_TARGET_ARM)
    target_compile_options(pjournal-lvgl PRIVATE -mcpu=arm1176jzf-s -mfpu=vfp -mfloat-abi=hard)
endif()

if(PJOURNAL_STATIC)
    target_link_options(pjournal-lvgl PRIVATE -static -static-libgcc -static-libstdc++)
endif()

install(TARGETS pjournal-lvgl RUNTIME DESTINATION bin)

include(CTest)
if(BUILD_TESTING)
    add_executable(pjournal-tests
        tests/test_utils.cpp
        src/clip_history.cpp
        src/journal_template.cpp
        src/weather_client.cpp
        src/hash_utils.cpp
        src/journal_storage.cpp
        src/outline_model.cpp
        src/process_utils.cpp
        src/safe_file.cpp
        src/esp32_compat.cpp
        src/settings.cpp
        port/esp32_main/json_parser.cpp
        ${PJOURNAL_EMBED_OBJS}
    )
    target_include_directories(pjournal-tests PRIVATE include port/esp32_main)
    target_compile_options(pjournal-tests PRIVATE -Wall -Wextra -Wno-unused-parameter)
    add_test(NAME pjournal-tests COMMAND pjournal-tests)

    # typix-imed 的线协议 + socket 通道。这份不碰 glib 也不碰 LVGL,所以宿主机直接编,
    # 和上面那份用临时目录/真文件的测试完全隔开。
    find_package(Threads REQUIRED)
    add_executable(typix-ime-tests
        tests/typix_ime_test.cpp
        src/typix_frame.cpp
        src/typix_ime_proto.cpp
        src/typix_ime_channel.cpp)
    target_include_directories(typix-ime-tests PRIVATE include)
    target_compile_options(typix-ime-tests PRIVATE -Wall -Wextra)
    target_link_libraries(typix-ime-tests PRIVATE Threads::Threads)
    add_test(NAME typix-ime-tests COMMAND typix-ime-tests)

    # typix-voice-agent 的听写协议 + app 侧瘦客户端。和上面那份一样是纯 POSIX
    # (voice_hold.cpp 那层胶水要 LVGL,所以不进这里),宿主机直接编。
    add_executable(typix-voice-tests
        tests/typix_voice_test.cpp
        src/typix_frame.cpp
        src/typix_voice.cpp)
    target_include_directories(typix-voice-tests PRIVATE include)
    target_compile_options(typix-voice-tests PRIVATE -Wall -Wextra)
    target_link_libraries(typix-voice-tests PRIVATE Threads::Threads)
    add_test(NAME typix-voice-tests COMMAND typix-voice-tests)
endif()
