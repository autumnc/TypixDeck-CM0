#include "engine/font_chain.h"

namespace reader {

using freeink::book::RenderFont;
using freeink::book::StyleBold;
using freeink::book::StyleItalic;
using freeink::book::StyleNone;

namespace {
constexpr uint8_t kStyleMask = StyleBold | StyleItalic;
}

bool FontChain::add(RenderFont *font, uint8_t styleFlags) {
    if(font == nullptr || count_ >= kMaxFaces) return false;
    entries_[count_].font = font;
    entries_[count_].flags = static_cast<uint8_t>(styleFlags & kStyleMask);
    ++count_;
    return true;
}

void FontChain::clear() {
    for(uint8_t i = 0; i < count_; ++i) entries_[i] = Entry{};
    count_ = 0;
}

RenderFont *FontChain::fontFor(uint32_t codepoint, uint8_t styleFlags, uint8_t *faceFlagsOut) {
    const uint8_t want = static_cast<uint8_t>(styleFlags & kStyleMask);
    RenderFont *best = nullptr;
    uint8_t bestFlags = 0;
    int bestScore = -1;
    for(uint8_t i = 0; i < count_; ++i) {
        if(!entries_[i].font->hasGlyph(codepoint)) continue;
        const uint8_t have = entries_[i].flags;
        int score;
        if(have == want) score = 3;                              // 样式正对
        else if(have != 0 && (have & want) == have) score = 2;   // 是所要求样式的子集
        else if(have == 0) score = 1;                            // 退到常规
        else score = 0;                                          // 字形有、样式不对
        if(score > bestScore) {
            bestScore = score;
            best = entries_[i].font;
            bestFlags = have;
        }
    }
    // 一支都不认这个码点时退回第一支:让它画 .notdef(豆腐),总好过什么都不画。
    // 「有没有缺字」由 covers() 严格回答,调用方按那个提示。
    if(best == nullptr && count_ > 0) {
        best = entries_[0].font;
        bestFlags = entries_[0].flags;
    }
    if(faceFlagsOut != nullptr) *faceFlagsOut = bestFlags;
    return best;
}

int16_t FontChain::advance(uint32_t codepoint, uint16_t sizePx, uint8_t styleFlags) {
    RenderFont *font = fontFor(codepoint, styleFlags);
    return font != nullptr ? font->advance(codepoint, sizePx, styleFlags) : 0;
}

int16_t FontChain::lineHeight(uint16_t sizePx) {
    return count_ > 0 ? entries_[0].font->lineHeight(sizePx) : static_cast<int16_t>(sizePx);
}

int16_t FontChain::ascent(uint16_t sizePx) {
    return count_ > 0 ? entries_[0].font->ascent(sizePx) : static_cast<int16_t>(sizePx);
}

uint32_t FontChain::ligature(uint32_t left, uint32_t right, uint8_t styleFlags) {
    RenderFont *a = fontFor(left, styleFlags);
    RenderFont *b = fontFor(right, styleFlags);
    if(a == nullptr || a != b) return 0;
    const uint32_t lig = a->ligature(left, right, styleFlags);
    // 连字字形必须来自同一支 face,否则前后两次量的宽度对不上。
    return lig != 0 && fontFor(lig, styleFlags) == a ? lig : 0;
}

bool FontChain::covers(uint32_t codepoint) {
    // fontFor() 会退回第一支,covers 问的却是严格问题,所以直接逐支探。
    for(uint8_t i = 0; i < count_; ++i) {
        if(entries_[i].font->hasGlyph(codepoint)) return true;
    }
    return false;
}

int16_t FontChain::kerning(uint32_t left, uint32_t right, uint16_t sizePx, uint8_t styleFlags) {
    RenderFont *a = fontFor(left, styleFlags);
    RenderFont *b = fontFor(right, styleFlags);
    if(a == nullptr || a != b) return 0;
    return a->kerning(left, right, sizePx, styleFlags);
}

}  // namespace reader
