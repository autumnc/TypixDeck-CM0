#include "engine/note_extract.h"

#include <string.h>

#include "epub/XmlSax.h"

namespace reader {
namespace {

namespace fb = freeink::book;

// 引擎里那两张表是文件内静态的,不公开(third_party/book/src/layout/ChapterLayout.cpp
// 的 isBlockElement / isSuppressedElement),这里照样抄一份。两边必须一致 ——
// 「块元素到哪结束」就是排版时分段的依据,不一致的话注文会多截一段或少截一段。
bool isBlockName(const char *local) {
    static const char *const kBlocks[] = {"p",       "h1",      "h2",     "h3",    "h4",
                                          "h5",      "h6",      "blockquote", "li", "div",
                                          "section", "article", "figure", "aside", "figcaption",
                                          "ul",      "ol",      "table",  "tr",    "td",
                                          "th",      "dt",      "dd"};
    for(const char *b : kBlocks) {
        if(strcmp(local, b) == 0) return true;
    }
    return false;
}

bool isSuppressedName(const char *local) {
    return strcmp(local, "head") == 0 || strcmp(local, "style") == 0 ||
           strcmp(local, "script") == 0 || strcmp(local, "title") == 0;
}

// EPUB 里前缀绑得很随意("dc:title" / 无前缀都见得到),一律按本地名比。
const char *localName(const char *qname) {
    const char *colon = strrchr(qname, ':');
    return colon != nullptr ? colon + 1 : qname;
}

const char *attrLocal(const char **atts, const char *local) {
    for(int i = 0; atts != nullptr && atts[i] != nullptr; i += 2) {
        if(strcmp(localName(atts[i]), local) == 0) return atts[i + 1];
    }
    return nullptr;
}

// 弹注面板放不下更多,采到这里就截断。
constexpr size_t kMaxTextBytes = 4096;
constexpr int kMaxDepth = 64;

// 和排版引擎同款的空白折叠(ChapterLayout.cpp 的 onText):一串空白折成一个空格,
// 采集缓冲开头的空白丢掉。
class BlockTextHandler : public fb::XmlHandler {
public:
    explicit BlockTextHandler(const char *fragment) : target_(fragment) {}

    void onStartElement(const char *name, const char **atts) override {
        const char *local = localName(name);
        const bool block = isBlockName(local);
        if(top_ < kMaxDepth) blockAt_[top_] = block ? uint8_t{1} : uint8_t{0};
        ++top_;
        if(isSuppressedName(local)) {
            ++suppress_;
            return;
        }
        // 和排版一样只认 <body> 里的东西:head 里的 id 排版根本看不到,
        // 真匹配上了会一路采到块尾(整章),所以这道门必须有。
        if(strcmp(local, "body") == 0 && bodyDepth_ == 0) bodyDepth_ = top_;
        // 换了一块,「这一块前面出过字没有」从头数。
        if(block) blockHasText_ = false;

        if(!capturing_) {
            const char *id = attrLocal(atts, "id");
            if(id != nullptr && bodyDepth_ != 0 && strcmp(id, target_.c_str()) == 0) {
                capturing_ = true;
                found_ = true;
                idDepth_ = top_;
                // 锚元素自己的字(marker)进 marker_,它合上之后才是注文正文。
                // 用「是不是在锚元素里面」这个开关而不是比深度 —— 锚元素后面跟的
                // 兄弟 span 深度一样深,比深度会把它们也当成锚元素里的字。
                inIdElement_ = !block;
                // 采集到「最近的块级祖先(含自己)」闭合为止 —— 那就是这一块。
                stopDepth_ = block ? top_ : nearestBlockDepth(top_);
                // 锚点前面这一块里已经有字 = 它是正文里的标记,不是注文自己的开头
                // (见 noteLike());顺手记下锚点自己的 href,判错了要靠它找对头。
                noteLike_ = !blockHasText_;
                const char *href = attrLocal(atts, "href");
                if(href != nullptr && href[0] == '#') selfLink_ = href + 1;
            }
            if(!capturing_) return;
        }

        if(back_.empty()) {
            const char *href = attrLocal(atts, "href");
            if(href != nullptr && href[0] == '#') back_ = href + 1;
        }
        if(strcmp(local, "br") == 0) append('\n');
    }

    void onEndElement(const char *name) override {
        if(isSuppressedName(localName(name)) && suppress_ > 0) --suppress_;
        if(capturing_) {
            if(top_ == stopDepth_) {
                // 注文这一块关上了 —— 剩下的章节不必再扫。
                capturing_ = false;
                stopParse = true;
            } else if(top_ == idDepth_) {
                // 锚元素收尾:后面就是注文正文了,别把它的前导空白带过去。
                inIdElement_ = false;
                pendingSpace_ = false;
            }
        }
        if(top_ > 0) --top_;
    }

    void onText(const char *text, int len) override {
        if(suppress_ > 0) return;
        if(!capturing_) {
            // 只关心「有没有出过字」,不看是什么字。
            for(int i = 0; i < len; ++i) {
                const char c = text[i];
                if(c != ' ' && c != '\t' && c != '\n' && c != '\r') {
                    blockHasText_ = true;
                    break;
                }
            }
            return;
        }
        for(int i = 0; i < len; ++i) {
            const char c = text[i];
            if(c == ' ' || c == '\t' || c == '\n' || c == '\r') {
                pendingSpace_ = !sink().empty();
                continue;
            }
            if(pendingSpace_) {
                append(' ');
                pendingSpace_ = false;
            }
            append(c);
            if(marker_.size() + body_.size() >= kMaxTextBytes) {
                truncated_ = true;
                capturing_ = false;
                stopParse = true;
                return;
            }
        }
    }

    NoteBlock result() const {
        NoteBlock out;
        out.marker = marker_;
        out.body = body_;
        out.back_fragment = back_;
        out.found = found_;
        if(truncated_) out.body += "…";
        return out;
    }

    // 采到的那一块像不像「注文」:锚点开在块首才算。正文里的「〔一〕」前面总还有
    // 正文,注文自己那条则开在块首(样本里 1917/2102 个锚点如此)。
    bool noteLike() const { return noteLike_; }
    // 锚点自己的 href 的 #后面的部分;锚点没带 href 就是空。这是判断「点错了头」
    // 之后唯一能顺回去的方向。
    const std::string &selfLink() const { return selfLink_; }

private:
    // 从 d-1 往下找最近的那个块级祖先;一个都没有就退到 body。
    int nearestBlockDepth(int d) const {
        for(int i = d - 1; i >= 1; --i) {
            if(blockAt_[i - 1] != 0) return i;
        }
        return bodyDepth_ > 0 ? bodyDepth_ : 1;
    }

    // 锚元素自己的字进 marker(它单独成一个可点的控件),锚元素合上之后进 body。
    // 锚点直接开在块元素上时 marker 留空,整块都算正文。
    std::string &sink() { return inIdElement_ ? marker_ : body_; }

    void append(char c) {
        if(marker_.size() + body_.size() >= kMaxTextBytes) return;
        sink().push_back(c);
    }

    const std::string target_;
    std::string marker_;
    std::string body_;
    std::string back_;
    // 锚点自己的 href(#后面的部分)。back_ 是「块里第一条 href」,锚点没带 href 时
    // 有可能是块里别的链;找对头只能靠这个。
    std::string selfLink_;
    bool found_ = false;
    bool capturing_ = false;
    bool truncated_ = false;
    bool inIdElement_ = false;
    bool pendingSpace_ = false;
    bool noteLike_ = false;
    bool blockHasText_ = false;
    int top_ = 0;
    int suppress_ = 0;
    int bodyDepth_ = 0;
    int idDepth_ = 0;
    int stopDepth_ = 0;
    uint8_t blockAt_[kMaxDepth] = {};
};

}  // namespace

NoteBlock anchor_note_run(fb::BookSource &source, const fb::ZipEntry &entry, fb::Arena &scratch,
                          const char *fragment) {
    if(fragment == nullptr || fragment[0] == '\0') return NoteBlock{};
    BlockTextHandler handler(fragment);
    // 解析半路失败(这一章本身坏了)也把已经采到的交出去,比报错空手强。
    fb::XmlSax::parseEntry(source, entry, scratch, handler, /*filterHtmlEntities=*/true);
    NoteBlock out = handler.result();
    if(!out.found) return out;

    // 一条注文有两个「〔一〕」:正文里那个和注文自己那个,两条链互相 href 指着对方
    // (样本:id=3 正文 ↔ id=4 注文)。点哪一头都该弹出注文,但「抄锚点所在块」这条
    // 规则只在点注文那一头时对 —— 点正文那一头抄到的是正文那一段的尾巴,而标记若
    // 正好在句子/标题末尾,尾巴就是空的(或只剩个「。」),看着像只弹了个序号出来。
    //
    // 所以:采到的那一块不像注文(锚点前面还有字)、或者根本没采到字,就顺着锚点
    // 自己的 href 去抄对面那一块。对面像注文(或我们本来两手空空)才换。
    if(out.body.empty() || !handler.noteLike()) {
        const std::string &other = handler.selfLink();
        if(!other.empty()) {
            BlockTextHandler back(other.c_str());
            fb::XmlSax::parseEntry(source, entry, scratch, back, /*filterHtmlEntities=*/true);
            const NoteBlock alt = back.result();
            if(!alt.body.empty() && (back.noteLike() || out.body.empty())) {
                out.body = alt.body;
                // 回指也跟着换成对面那条:卡片上点标记要跳回的是「对面」,
                // 不是我们自己这块。
                if(!alt.back_fragment.empty()) out.back_fragment = alt.back_fragment;
            }
        }
    }
    return out;
}

}  // namespace reader
