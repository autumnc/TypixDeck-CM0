# 给其他 app 接上进程内 librime(「rime直连」)。
#
#   include(${PJOURNAL_SRC}/cmake/typix_rime.cmake)
#   typix_enable_direct_rime(<target> [<sysroot>])
#
# 定义 PJOURNAL_TYPIX_IME_DIRECT_RIME 后 typix_ime.h 会把 TypixIme/typix_ime()
# 别名到 RimeIme/rime_ime(),所以 app 里原来的调用点不用改。
function(typix_enable_direct_rime target)
    if(ARGC GREATER 1)
        set(_sysroot "${ARGV1}")
    elseif(CMAKE_SYSROOT)
        set(_sysroot "${CMAKE_SYSROOT}")
    else()
        set(_sysroot "")
    endif()

    target_sources(${target} PRIVATE ${PJOURNAL_SRC}/src/rime_ime.cpp)
    target_compile_definitions(${target} PUBLIC PJOURNAL_TYPIX_IME_DIRECT_RIME)
    target_include_directories(${target} PUBLIC ${PJOURNAL_SRC}/include)

    if(_sysroot)
        target_include_directories(${target} PUBLIC ${_sysroot}/usr/include)
        target_link_directories(${target} PRIVATE ${_sysroot}/usr/lib)
        target_link_options(${target} PRIVATE "-Wl,-rpath-link,${_sysroot}/usr/lib")
        target_link_libraries(${target} PUBLIC ${_sysroot}/usr/lib/librime.so.1.17.0)
    else()
        target_link_libraries(${target} PUBLIC rime)
    endif()
endfunction()
