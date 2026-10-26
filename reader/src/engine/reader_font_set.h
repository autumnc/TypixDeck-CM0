#pragma once

// 一本书打开期间用到的全部字体:用户设置的阅读字体(默认链)+ 书里 @font-face
// 自带的那几族。
//
// 为什么不是一个 ReadingFont 就够:FreeInkBook 现在按 run 上的 fontId 选链 ——
// fontId 0 是默认链,1..n 对应书里声明的族。排版量宽度和渲染画字形必须走**同一
// 批 face**(各建一套就会量出两套度量,整页文字错位),所以族链和默认链都在这里
// 一起持有、一起销毁。
//
// 族的链尾挂着默认链的正体当兜底:书只带了一支西文字体时,汉字照样落回阅读字体。

#include "BookCatalog.h"
#include "BookTypes.h"
#include "engine/reading_font.h"
#include "render/TtfFont.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace reader {

class ReaderFontSet {
public:
    // 用户字体(与原先 ReadingFont::load 的语义一致)。
    bool load_default(const std::string &regular, const std::string &bold = "",
                      const std::string &fallback = "");

    // 把书里 @font-face 的字体读出来挂上。按字节预算贪心装,装不下的族不注册 ——
    // 渲染时自动退回默认链,掉字总比整本书打不开强。scratch 用完即还。
    void load_embedded(freeink::book::BookSource &source,
                       const freeink::book::BookCatalog &catalog,
                       freeink::book::Arena &scratch);

    // 放手所有字体。默认链必须还在的时候调,或者干脆让它一起没。
    void clear();

    freeink::book::FontChain &default_chain() { return fonts_.chain(); }
    freeink::book::FontChainSet &chains() { return chains_; }
    // 排版缓存的键:默认字体 + 每族内嵌字体一起算(内嵌字体换了,排版也就变了)。
    uint32_t fingerprint() const;

    // 真正挂上的内嵌 face 数 / 起来的族数(排错与日志用)。
    uint32_t embedded_faces() const { return embedded_faces_; }
    uint32_t embedded_families() const { return embedded_families_; }

private:
    ReadingFont fonts_;
    // families_[id-1]。用 unique_ptr:元素地址不因扩容而挪动,而族链里存的是
    // 它们的地址。没起来的族留 nullptr,forId 就退回默认链。
    std::vector<std::unique_ptr<ReadingFont>> families_;
    std::vector<freeink::book::FontChain *> family_chains_;
    freeink::book::FontChainSet chains_{};
    uint32_t embedded_faces_ = 0;
    uint32_t embedded_families_ = 0;
};

}  // namespace reader
