#pragma once

// 上游 MD5Builder 是 ESP32 的 mbedtls 封装。这边用工程里已经链上的 OpenSSL。
// 只实现微信读书用到的四个方法(begin/add/calculate/toString)。

#include <Arduino.h>

#include <cstddef>
#include <cstdint>
#include <memory>

class MD5Builder {
public:
    MD5Builder();
    ~MD5Builder();
    MD5Builder(const MD5Builder &) = delete;
    MD5Builder &operator=(const MD5Builder &) = delete;

    void begin();
    void add(const uint8_t *data, size_t len);
    void add(const char *text);
    void calculate();

    // 32 个小写十六进制字符。没先调 calculate() 的话返回空串。
    String toString() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};
