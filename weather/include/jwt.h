#pragma once

#include <string>

// 和风天气的 JWT 认证(Ed25519)。三段的拼法:
//
//   header  = {"alg":"EdDSA","kid":"<凭据 ID>"}
//   payload = {"iss":"<开发者 ID>","sub":"<项目 ID>","iat":<now-30>,"exp":<iat+life>}
//   token   = base64url(header) "." base64url(payload) "." base64url(sig)
//
// 签名是 Ed25519 对 "base64url(header).base64url(payload)" 这段 ASCII 做的。
// iat 往前挪 30 秒是官方建议,防两端时钟对不齐;exp 官方上限 24 小时。
// header/payload 是明文传输,里面不能放任何秘密 —— 私钥只在本地签名时用。

// 读 PEM 私钥文件(openssl genpkey -algorithm ED25519 生成的那种)。
bool jwt_load_key(const std::string &path, std::string *pem, std::string *err);

// 用私钥签一个 token。失败返回空串并把原因写进 err。
std::string jwt_sign(const std::string &private_key_pem, const std::string &kid,
                     const std::string &developer_id, const std::string &project_id,
                     long long now_unix, int lifetime_seconds, std::string *err);

// 无填充的 base64url(标准 base64 的 +/ 换成 -_,去掉 '=')。
std::string base64url(const unsigned char *data, size_t len);
std::string base64url(const std::string &data);

// 当前 UNIX 时间戳。
long long now_unix();
