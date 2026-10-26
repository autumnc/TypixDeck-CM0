cmake_minimum_required(VERSION 3.20)
project(typix_voice_agent VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE OFF)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

# pjournal 的源码树。这个 daemon 和别的 app 有个根本区别:**它不开屏幕** —— 没有 LVGL、
# 没有 FreeType、不碰 /dev/fb0,所以它只从这棵树里取零依赖的那几份:linux_audio.cpp
# (裸 ALSA,设备上没装 alsa-lib,全靠 ioctl)和 json_parser/json_utils(小智那条
# WebSocket 的协议、还有 MCP 的 JSON-RPC 都要解析 JSON)。取源码而不复制,是为了这些
# 东西只有一份 —— json_parser 已经被 Launcher/flomo/GTD 那几家共用了。
set(PJOURNAL_SRC "${CMAKE_CURRENT_SOURCE_DIR}/../pjournal-lvgl-typix" CACHE PATH
    "pjournal-lvgl-typix 源码树(只取零依赖的公用源码)")
if(NOT EXISTS "${PJOURNAL_SRC}/include/linux_audio.h")
    message(FATAL_ERROR "PJOURNAL_SRC 里没有 include/linux_audio.h:${PJOURNAL_SRC}")
endif()
if(NOT EXISTS "${PJOURNAL_SRC}/port/esp32_main/json_parser.cpp")
    message(FATAL_ERROR "PJOURNAL_SRC 里没有 port/esp32_main/json_parser.cpp:${PJOURNAL_SRC}")
endif()

# 主键盘的 evdev 节点(裸的,不是 VT 控制台那条)。和 Launcher/pjournal 用的是同一台设备。
# 运行时若打不开会退回扫描 /dev/input/event*,见 keywatch.cpp。
set(TYPIX_KEYBOARD
    "/dev/input/by-id/usb-TypixDeck_KeebDeck_6R11C_190038000D4330414639382000000000-event-kbd"
    CACHE STRING "Default keyboard evdev device")

# OpenSSL:小智和 MCP 那两条都是 wss://,得自己握 TLS。动态链 —— 设备上
# /usr/lib/libssl.so.3 本来就在,而静态把 libcrypto.a(11MB)吃进产物里没必要。
find_package(PkgConfig REQUIRED)
pkg_check_modules(OPENSSL REQUIRED libssl libcrypto)

add_executable(typix-voice-agent
    src/main.cpp
    src/log.cpp
    src/store.cpp
    src/foreground.cpp
    src/edit_mode.cpp
    src/keywatch.cpp
    src/audio_pipe.cpp
    src/dictation.cpp
    src/ws.cpp
    src/xiaozhi.cpp
    src/mcp.cpp
    src/mcp_tools.cpp
    ${PJOURNAL_SRC}/src/linux_audio.cpp
    ${PJOURNAL_SRC}/port/esp32_main/json_parser.cpp
    ${PJOURNAL_SRC}/port/esp32_main/json_utils.cpp
    # json_parser.cpp 里的 saveToFile() 引了 safeWriteFile();我们不调它,但它在同一个
    # 编译单元里,链接期照样要这个符号,所以得把定义带上。这个文件在 Linux 上编得过
    # (esp_log.h 那份 shim 在 ${PJOURNAL_SRC}/include 里,aichat 也是这么接的)。
    ${PJOURNAL_SRC}/port/esp32_main/safe_file.cpp
    # 听写这条路的公共件:线格式的通用帧、app 侧的瘦客户端(VoiceChannel —— daemon 直接
    # 像 typix-imed 复用 ImeChannel 那样,拿它包住一条 accept 来的 fd)、以及百度那几步
    # 要的 run_capture。都是零依赖的纯 POSIX,和这个 daemon 的其余部分一样不碰 LVGL。
    ${PJOURNAL_SRC}/src/typix_frame.cpp
    ${PJOURNAL_SRC}/src/typix_voice.cpp
    ${PJOURNAL_SRC}/src/process_utils.cpp)

target_include_directories(typix-voice-agent PRIVATE
    include
    ${PJOURNAL_SRC}/include
    ${PJOURNAL_SRC}/port/esp32_main
    ${OPENSSL_INCLUDE_DIRS})
# opus 要写全 soname:设备上只有 libopus.so.0(没装 opus-devel,没有 libopus.so
# 那个开发用软链),-lopus 会直接找不到。这个写法两头都能过。
target_link_libraries(typix-voice-agent PRIVATE
    m pthread -l:libopus.so.0 ${OPENSSL_LIBRARIES})
target_compile_definitions(typix-voice-agent PRIVATE
    TYPIX_KEYBOARD="${TYPIX_KEYBOARD}")
target_compile_options(typix-voice-agent PRIVATE -Wall -Wextra -Wno-unused-parameter)

install(TARGETS typix-voice-agent RUNTIME DESTINATION bin)
