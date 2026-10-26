#pragma once

#include <string>

// 离线时所有需要网络的动作都拒绝执行,提示语统一是这个。
extern const char *const kErrOffline;

// 设备当前有没有可用网络。只读内核的接口表:一个非 loopback、已 Up 的接口上挂着
// 全局单播 IPv4 才算在线 —— 只有认证和 DHCP 都过了才会拿到这种地址,所以不发探测包
// 也能反映真实连通性。C1_NETEASE_OFFLINE 非 0 时强制当作离线,给测试用。
bool network_available();

// 传输层失败(连不上/DNS/超时)→ "网络无连接";其它错误保留原文。
std::string play_failure_text(const std::string &err);
