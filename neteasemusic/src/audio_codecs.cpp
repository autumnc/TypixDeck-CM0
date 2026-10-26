// 两个单头文件解码库的「实现」编译单元。minimp3 和 dr_flac 的函数体都关在
// #ifdef XXX_IMPLEMENTATION 里,整个工程只能有一个 TU 打开这些宏 —— 放在这里,
// 别的文件只包含声明(见 player.cpp)。
//
// 单独开一个文件而不是塞进 player.cpp:dr_flac 的实现有一万多行,编译它是最慢的
// 一步,分开以后 ninja 能并行,改 player.cpp 时也不用重编它。

#define MINIMP3_IMPLEMENTATION
#include "minimp3/minimp3_ex.h"

#define DR_FLAC_IMPLEMENTATION
#include "dr_libs/dr_flac.h"
