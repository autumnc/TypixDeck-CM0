#include "engine/reader_font_set.h"

#include <cstring>

namespace reader {

namespace {

// 内嵌字体的总字节预算。设备上几百 MB 可用,一本塞了整套明朝体的书能到几十 MB ——
// 全装会把内存吃干,所以超了直接跳过那一族(渲染时退回阅读字体)。
constexpr size_t kMaxEmbeddedFontBytes = 8u * 1024u * 1024u;

// 混淆只盖住文件最前面一段:IDPF 1040 字节(密钥 20 字节的 SHA-1 循环),Adobe
// 1024 字节(密钥 16 字节的 UUID 循环)。后面的是原样。
constexpr size_t kIdpfObfuscatedBytes = 1040;
constexpr size_t kAdobeObfuscatedBytes = 1024;

void deobfuscate(std::vector<uint8_t> &blob, uint8_t obfuscation, uint8_t keyLen,
                 const uint8_t *key) {
    size_t span = 0;
    if(obfuscation == 1) span = kIdpfObfuscatedBytes;
    else if(obfuscation == 2) span = kAdobeObfuscatedBytes;
    if(span == 0 || keyLen == 0) return;
    const size_t n = span < blob.size() ? span : blob.size();
    for(size_t i = 0; i < n; ++i) blob[i] ^= key[i % keyLen];
}

}  // namespace

bool ReaderFontSet::load_default(const std::string &regular, const std::string &bold,
                                 const std::string &fallback) {
    // 族链的尾巴借的是默认字体的 face,换默认字体之前必须先把族撤掉,否则重装
    // 之后那些指针指的就是已经销毁的 face 了。重开一本书(settings 改了字体)会
    // 走这条路。
    chains_ = freeink::book::FontChainSet{};
    family_chains_.clear();
    families_.clear();
    embedded_faces_ = 0;
    embedded_families_ = 0;

    const bool ok = fonts_.load(regular, bold, fallback);
    // 默认链在这里就挂上:绝大多数书没有 @font-face,load_embedded 会提前返回,
    // 而 forId(0) 是无条件解引用 def 的 —— 留空就是开书即崩。
    chains_.def = &fonts_.chain();
    return ok;
}

void ReaderFontSet::clear() {
    // 顺序:先松掉指向 family_chains_ / fonts_ 内部的指针,再拆族(族链尾借用
    // 默认字体的 face),最后撤默认字体。
    chains_ = freeink::book::FontChainSet{};
    family_chains_.clear();
    families_.clear();
    fonts_.clear();
    embedded_faces_ = 0;
    embedded_families_ = 0;
    // 别留个空的 def:forId 无条件解引用它。指向空的默认链只是量不出字,不会崩。
    chains_.def = &fonts_.chain();
}

uint32_t ReaderFontSet::fingerprint() const {
    uint32_t hash = fonts_.fingerprint();
    for(const std::unique_ptr<ReadingFont> &family : families_) {
        hash = hash * 16777619u ^ (family ? family->fingerprint() : 0u);
    }
    return hash;
}

void ReaderFontSet::load_embedded(freeink::book::BookSource &source,
                                  const freeink::book::BookCatalog &catalog,
                                  freeink::book::Arena &scratch) {
    // 后面几条提前返回的路都不能把 def 留空 —— load_default 也设了,这里再兜一次
    // (本方法不该假设调用顺序)。同一批族重装一遍也不会叠:先撤干净。
    chains_ = freeink::book::FontChainSet{};
    family_chains_.clear();
    families_.clear();
    embedded_faces_ = 0;
    embedded_families_ = 0;
    chains_.def = &fonts_.chain();
    const size_t recordCount = catalog.fontFaceCount();
    if(recordCount == 0) return;

    // 目录里那几条记录先读出来(一条一次小 IO),后面按族分组用。
    struct Face {
        uint8_t familyId;
        uint8_t weightBold;
        uint8_t styleItalic;
        uint8_t obfuscation;
        uint8_t keyLen;
        uint8_t key[20];
        freeink::book::ZipEntry entry;
    };
    std::vector<Face> faces;
    faces.reserve(recordCount);
    uint8_t maxFamily = 0;
    for(size_t i = 0; i < recordCount; ++i) {
        freeink::book::BookCatalog::FontFace rec;
        if(!catalog.fontFace(i, &rec)) continue;   // 条目读不出来就当没这支
        if(rec.familyId == 0) continue;            // 族数超了上限:按「没指定」处理
        Face face;
        face.familyId = rec.familyId;
        face.weightBold = rec.weightBold;
        face.styleItalic = rec.styleItalic;
        face.obfuscation = rec.obfuscation;
        face.keyLen = rec.keyLen;
        std::memcpy(face.key, rec.key, sizeof(face.key));
        face.entry = rec.entry;
        faces.push_back(face);
        if(rec.familyId > maxFamily) maxFamily = rec.familyId;
    }
    if(faces.empty()) return;

    // 族 id 是 1..kMaxFontFamilies,family_chains_[i] 必须对着 id = i+1,所以这
    // 两个容器先按上限 reserve:它们的元素地址就是链里存着的那些。
    const uint16_t cap = freeink::book::CssStylesheetBuilder::kMaxFontFamilies;
    if(maxFamily > cap) maxFamily = static_cast<uint8_t>(cap);
    families_.reserve(cap);
    family_chains_.reserve(cap);

    size_t budget = kMaxEmbeddedFontBytes;
    freeink::book::RenderFont *fallbackFace = fonts_.primary_face();
    const uint8_t fallbackStyle = fonts_.primary_style();

    for(uint8_t id = 1; id <= maxFamily; ++id) {
        std::unique_ptr<ReadingFont> family;
        // 两趟:先正体后粗体。顺序即优先级 —— FontChain 挑 face 同分取先挂的,
        // 正体必须先挂。斜体不区分优先级,谁先声明谁先。
        for(int pass = 0; pass < 2; ++pass) {
            const bool wantBold = pass == 1;
            for(const Face &face : faces) {
                if(face.familyId != id) continue;
                if((face.weightBold != 0) != wantBold) continue;
                const size_t bytes = face.entry.uncompressedSize;
                if(bytes == 0 || bytes > budget) continue;

                std::vector<uint8_t> blob;
                blob.resize(bytes);
                const size_t mark = scratch.mark();
                freeink::book::ZipEntryReader reader;
                if(reader.open(source, face.entry, scratch) != freeink::book::BookStatus::Ok) {
                    scratch.release(mark);
                    continue;
                }
                uint32_t got = 0;
                bool ok = true;
                while(got < blob.size()) {
                    const int32_t n =
                        reader.read(blob.data() + got, static_cast<uint32_t>(blob.size() - got));
                    if(n <= 0) {
                        ok = false;
                        break;
                    }
                    got += static_cast<uint32_t>(n);
                }
                scratch.release(mark);
                if(!ok) continue;

                deobfuscate(blob, face.obfuscation, face.keyLen, face.key);
                if(!family) family.reset(new ReadingFont());
                uint8_t style = face.styleItalic ? freeink::book::StyleItalic
                                                 : freeink::book::StyleNone;
                if(face.weightBold) style |= freeink::book::StyleBold;
                if(!family->add_face_memory(std::move(blob), style)) continue;
                budget -= bytes;
                ++embedded_faces_;
            }
        }
        if(family) {
            // 族里没认到的码点落回阅读字体 —— 和内嵌一支西文字体、正文是中文的
            // 情况正对得上。
            if(fallbackFace != nullptr) family->add_borrowed_face(fallbackFace, fallbackStyle);
            ++embedded_families_;
        }
        family_chains_.push_back(family ? &family->chain() : nullptr);
        families_.push_back(std::move(family));
    }

    chains_.def = &fonts_.chain();
    chains_.families = family_chains_.data();
    chains_.count = static_cast<uint16_t>(family_chains_.size());
}

}  // namespace reader
