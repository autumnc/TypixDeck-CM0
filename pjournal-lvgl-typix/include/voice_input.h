#pragma once

#include <string>

// 按住空格说话、松手识别(ESP32 版 voice_input 的移植,先只做百度一路)。
// 录音、上传都在后台线程上跑;主循环只用 voice_pop_text/voice_pop_error 取结果、
// 用 voice_active/voice_status_text 显示状态。
void voice_begin();  // 空格长按成立:开录
void voice_end();    // 松手:停录并送去识别
bool voice_active(); // 录音中或者识别中

std::string voice_status_text();       // 占用状态栏时该显示的文案
bool voice_pop_text(std::string &out); // 取一条识别结果
bool voice_pop_error(std::string &out);// 取一条错误文案
