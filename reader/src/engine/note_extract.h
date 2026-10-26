#pragma once

// 同一章里「某个 id 锚点所在那个块元素」的原文 —— 阅读页弹脚注/校注用的。
//
// 走引擎公开的流式解析器(XmlSax::parseEntry),和排版用的是同一条路,所以空白
// 折叠、HTML 实体处理天然一致:抄出来的字和正文里排出来的对得上。只在 reader 侧
// 消费,引擎一个字节都不动 —— 也就没有缓存结构变化、不牵扯任何版本号。
//
// 书的实际长相(样本里 1917/2102 个锚点如此):
//
//   正文: …頗爲複雜<a class="zhuhao" id="3" href="#4"><sup>〔一〕</sup></a>。
//   注文: <p><a class="zhuhao" id="4" href="#3">〔一〕</a>詳參…。</p>
//
// 所以「注文」= 承载 id 的那个块元素,marker 是锚元素自己的字(〔一〕),body 是
// 块里剩下的原文,back_fragment 是注文回指正文的那条链。

#include <string>

#include "BookArena.h"
#include "BookStorage.h"
#include "epub/ZipCatalog.h"

namespace reader {

struct NoteBlock {
    std::string marker;         // 锚元素自己的字,如 "〔一〕";锚点直接开在块元素上时为空
    std::string body;           // 块里剩下的原文
    std::string back_fragment;  // 块内第一条 href="#x" 的 x;没有回指就是空
    bool found = false;         // 这一章里有没有 id == fragment
};

// 把 entry(一章的 XHTML)扫一遍,取 id == fragment 的元素所在块元素的文本。
// 块一关上就停止解析,不扫完这一章。找不到、或这一章解析不了,found 为 false。
NoteBlock anchor_note_run(freeink::book::BookSource &source,
                          const freeink::book::ZipEntry &entry,
                          freeink::book::Arena &scratch, const char *fragment);

}  // namespace reader
