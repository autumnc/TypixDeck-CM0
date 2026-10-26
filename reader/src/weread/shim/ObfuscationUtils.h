#pragma once

// 上游 ObfuscationUtils 拿 ESP32 的 MAC 当密钥做 XOR,再把结果 base64 一下存进
// session.bin(防的是「凭据明文躺在存储卡上被顺手读走」,不是密码学强度)。
//
// 这边没有 eFuse MAC,改用 /etc/machine-id 派生出 6 字节密钥 —— 同样是本机稳定、
// 换台机器解不开。取值只做一层 hash,不涉及随机数。

#include <Arduino.h>

#include <cstddef>
#include <cstdint>
#include <string>

namespace obfuscation {

void xorTransform(std::string &data);
void xorTransform(std::string &data, const uint8_t *key, size_t keyLen);

String obfuscateToBase64(const std::string &plaintext);

std::string deobfuscateFromBase64(const char *encoded, bool *ok = nullptr);
std::string deobfuscateFromBase64(const char *encoded, size_t maxDecodedLength, bool *ok, bool *tooLong);

void selfTest();

}  // namespace obfuscation
