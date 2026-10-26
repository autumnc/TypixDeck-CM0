#pragma once

#include <string>

// 电量百分比。读不到、或读数不在 0..100 之间都返回 false —— 顶栏宁可少一格,也别
// 显示一个编出来的数。路径优先用参数给的,取不到再顺着常见节点找一遍。
bool battery_level(const std::string &path, int &out_percent);
