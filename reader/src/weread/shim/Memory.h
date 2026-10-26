#pragma once

// 上游 Memory.h 是 ESP32 那套:heap_caps_calloc(MALLOC_CAP_SPIRAM…)、PSRAM 余量
// 判断、还有 C++20 的 concept 约束。我们这边只有普通堆,把这个库真正用到的部分
// 按 C++17 重写 —— 实际只用到数组版的 makeUniqueNoThrow(见各调用点)。

#include <cstddef>
#include <memory>
#include <new>
#include <type_traits>

// 分配失败不抛异常、返回空指针,调用点自己判空。
template <typename T>
std::unique_ptr<T> makeUniqueNoThrow(size_t count) {
    using Elem = std::remove_extent_t<T>;
    return std::unique_ptr<T>(new (std::nothrow) Elem[count]());
}
