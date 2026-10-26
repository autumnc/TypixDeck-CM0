#pragma once

#include <string>

// weapi 的加密。流程和 Go 版逐字一致:payload 先拿固定 key 做一次 AES-128-CBC,
// 结果(的 base64 字符串)再拿秘钥做一次,秘钥本身用 RSA-1024 公钥加密成 encSecKey。
//
// 失败(OpenSSL 起不来)返回 false —— 调用方要么放弃这次请求,要么明确报错,别用
// 半截数据去发。
bool weapi_encrypt(const std::string &payload, std::string &params, std::string &enc_sec_key);
