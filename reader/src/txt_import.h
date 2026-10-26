#pragma once

#include <string>

// 把 .txt 包成一本最小 EPUB 再交给引擎 —— FreeInkBook 只认 EPUB,不认裸文本。
//
// 产物按源文件的 (大小, mtime) 命名放进 out_dir,内容没变就白拿现成的。原子写:
// 先写 .tmp 再 rename,掉电最多留个 .tmp,不会留下一本半截的"书"被当成好的打开。
//
// 编码:本来就是 UTF-8 的原样用;不是的话按 GB18030 转(glibc 的 gconv 模块在
// 设备上,静态链接下也能用)。两条都不成就报错,不去猜。
//
// 返回 EPUB 的绝对路径;失败给空串并把原因写进 *err。
std::string txt_to_epub(const std::string &txt_path, const std::string &out_dir,
                        std::string *err);
