#pragma once

#include <string>

namespace va {

// 配置和状态都是「一键一文件」—— 和 ~/.pjournal-lvgl/settings/ 同一套约定。分成两份
// 是有意的:
//
//   ~/.typix-voice/config/<key>   配置,launcher 的「小智」界面写、daemon 读
//   ~/.typix-voice/state/<key>    运行状态,daemon 写、launcher 读
//
// 走文件而不是 socket/管道,是因为这台机器上 launcher 不常驻、也活不到 daemon 之后:
// 它 exec 成 app 就没了,任何常驻连接都会在切换 app 时断掉。文件没有这个生命周期问题。
std::string voice_dir();

std::string config_get(const std::string &key, const std::string &fallback = "");
void config_set(const std::string &key, const std::string &value);

std::string state_get(const std::string &key);
void state_set(const std::string &key, const std::string &value);
void state_clear(const std::string &key);

// state/ 下的公开路径,给需要直接读写的调用方(launcher 侧同一份约定)。
std::string state_path(const std::string &key);

}  // namespace va
