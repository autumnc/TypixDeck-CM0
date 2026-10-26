// FreeInkBook — tolerant CSS subset parser and cascade.

#include "css/Css.h"

#include <string.h>

#include "epub/PackageParsers.h"

namespace freeink {
namespace book {

namespace {

constexpr uint32_t kMaxSheetBytes = 64 * 1024;

uint32_t fnv1a(const char* s, uint32_t len) {
  uint32_t hash = 2166136261u;
  for (uint32_t i = 0; i < len; ++i) {
    hash ^= static_cast<uint8_t>(s[i]);
    hash *= 16777619u;
  }
  return hash;
}

bool isSpace(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f'; }

struct Cursor {
  const char* p;
  const char* end;

  bool done() const { return p >= end; }
  char peek() const { return p < end ? *p : '\0'; }
  void skipSpaceAndComments() {
    for (;;) {
      while (p < end && isSpace(*p)) ++p;
      if (p + 1 < end && p[0] == '/' && p[1] == '*') {
        p += 2;
        while (p + 1 < end && !(p[0] == '*' && p[1] == '/')) ++p;
        p = p + 2 <= end ? p + 2 : end;
        continue;
      }
      return;
    }
  }
};

// Parses "<number><unit>" into % of em. Returns -1 if unusable.
int32_t lengthToPct(const char* v, uint32_t len, bool* rootRelativeOut = nullptr) {
  if (rootRelativeOut != nullptr) *rootRelativeOut = false;
  // number
  uint32_t i = 0;
  bool neg = false;
  if (i < len && (v[i] == '-' || v[i] == '+')) {
    neg = v[i] == '-';
    ++i;
  }
  int32_t whole = 0;
  int32_t frac = 0;
  int32_t fracDiv = 1;
  bool any = false;
  while (i < len && v[i] >= '0' && v[i] <= '9') {
    whole = whole * 10 + (v[i] - '0');
    ++i;
    any = true;
  }
  if (i < len && v[i] == '.') {
    ++i;
    while (i < len && v[i] >= '0' && v[i] <= '9' && fracDiv < 1000) {
      frac = frac * 10 + (v[i] - '0');
      fracDiv *= 10;
      ++i;
      any = true;
    }
  }
  if (!any) return -1;
  const char* unit = v + i;
  const uint32_t unitLen = len - i;
  int32_t pct;
  if (unitLen == 0 && whole == 0 && frac == 0) {
    pct = 0;  // bare 0
  } else if (unitLen == 2 && strncmp(unit, "em", 2) == 0) {
    pct = whole * 100 + frac * 100 / fracDiv;
  } else if (unitLen == 3 && strncmp(unit, "rem", 3) == 0) {
    pct = whole * 100 + frac * 100 / fracDiv;
    if (rootRelativeOut != nullptr) *rootRelativeOut = true;
  } else if (unitLen == 1 && unit[0] == '%') {
    pct = whole + (fracDiv > 1 ? frac / fracDiv : 0);
  } else if (unitLen == 2 && strncmp(unit, "px", 2) == 0) {
    pct = (whole * 100 + frac * 100 / fracDiv) / 16;  // 16 px nominal em
  } else if (unitLen == 2 && strncmp(unit, "pt", 2) == 0) {
    pct = (whole * 100 + frac * 100 / fracDiv) / 12;  // 12 pt nominal em
  } else {
    return -1;
  }
  if (neg) pct = 0;  // negative indents/margins degrade to 0
  return pct;
}

// fnv1a of the first family name in a font-family value: quotes stripped, cut at
// the first comma, trimmed, folded to lower case. 0 when there is no usable
// name. Unquoted names keep their spaces -- `Source Han Serif` is one family,
// not three.
uint32_t parseFamilyName(const char* v, uint32_t len) {
  while (len > 0 && isSpace(*v)) {
    ++v;
    --len;
  }
  if (len == 0) return 0;
  if ((v[0] == '"' || v[0] == '\'') && len >= 2) {
    const char quote = v[0];
    const char* close = static_cast<const char*>(memchr(v + 1, quote, len - 1));
    if (close == nullptr) return 0;
    ++v;
    len = static_cast<uint32_t>(close - v);
  } else {
    for (uint32_t i = 0; i < len; ++i) {
      if (v[i] == ',') {
        len = i;
        break;
      }
    }
  }
  while (len > 0 && isSpace(v[len - 1])) --len;
  if (len == 0) return 0;

  uint32_t hash = 2166136261u;
  for (uint32_t i = 0; i < len; ++i) {
    char c = v[i];
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    hash ^= static_cast<uint8_t>(c);
    hash *= 16777619u;
  }
  return hash;
}

bool endsWithNoCase(const char* s, uint32_t len, const char* suffix) {
  const uint32_t n = static_cast<uint32_t>(strlen(suffix));
  if (len < n) return false;
  for (uint32_t i = 0; i < n; ++i) {
    char c = s[len - n + i];
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    if (c != suffix[i]) return false;
  }
  return true;
}

// FreeType reads the raw sfnt tables plus WOFF; WOFF2 needs a brotli decoder we
// do not link, so a src list that offers both must not stop at the woff2.
bool srcFormatUsable(const char* url, uint32_t len) {
  if (endsWithNoCase(url, len, ".woff2")) return false;
  return !(len >= 5 && strncmp(url, "data:", 5) == 0);
}

// First usable url() anywhere in a declaration block. @font-face is the only
// block whose url() we look at, so scanning the whole body is enough.
bool firstUsableSrcUrl(const char* body, uint32_t len, char* out, size_t outCap) {
  uint32_t i = 0;
  while (i + 4 <= len) {
    if (!(body[i] == 'u' && body[i + 1] == 'r' && body[i + 2] == 'l' && body[i + 3] == '(')) {
      ++i;
      continue;
    }
    i += 4;
    while (i < len && isSpace(body[i])) ++i;
    char quote = '\0';
    if (i < len && (body[i] == '"' || body[i] == '\'')) {
      quote = body[i];
      ++i;
    }
    const uint32_t start = i;
    while (i < len) {
      const char c = body[i];
      if (quote != '\0' ? c == quote : (c == ')' || isSpace(c))) break;
      ++i;
    }
    const uint32_t n = i - start;
    if (n > 0 && n < outCap && srcFormatUsable(body + start, n)) {
      memcpy(out, body + start, n);
      out[n] = '\0';
      return true;
    }
  }
  return false;
}

void applyDeclaration(CssDecl* decl, const char* prop, uint32_t propLen, const char* value,
                      uint32_t valueLen, uint32_t* familyHashOut) {
  // Trim value.
  while (valueLen > 0 && isSpace(value[0])) {
    ++value;
    --valueLen;
  }
  while (valueLen > 0 && isSpace(value[valueLen - 1])) --valueLen;
  if (valueLen == 0) return;

  auto propIs = [&](const char* name) {
    return propLen == strlen(name) && strncmp(prop, name, propLen) == 0;
  };
  auto valueIs = [&](const char* name) {
    return valueLen == strlen(name) && strncmp(value, name, valueLen) == 0;
  };

  if (propIs("font-size")) {
    if (valueIs("xx-small")) decl->sizePct = 58;
    else if (valueIs("x-small")) decl->sizePct = 69;
    else if (valueIs("small") || valueIs("smaller")) decl->sizePct = 87;
    else if (valueIs("medium")) decl->sizePct = 100;
    else if (valueIs("large") || valueIs("larger")) decl->sizePct = 120;
    else if (valueIs("x-large")) decl->sizePct = 150;
    else if (valueIs("xx-large")) decl->sizePct = 200;
    else {
      bool rootRelative = false;
      const int32_t pct = lengthToPct(value, valueLen, &rootRelative);
      if (pct > 0) {
        decl->sizePct = static_cast<uint16_t>(pct > 400 ? 400 : pct);
        decl->sizeRootRelative = rootRelative;
      }
    }
  } else if (propIs("font-weight")) {
    if (valueIs("bold") || valueIs("bolder")) decl->weightBold = 1;
    else if (valueIs("normal") || valueIs("lighter")) decl->weightBold = 0;
    else if (value[0] >= '1' && value[0] <= '9') decl->weightBold = value[0] >= '6' ? 1 : 0;
  } else if (propIs("font-style")) {
    if (valueIs("italic") || valueIs("oblique")) decl->styleItalic = 1;
    else if (valueIs("normal")) decl->styleItalic = 0;
  } else if (propIs("font-family")) {
    // The name only -- the id it will render as is decided later, once every
    // sheet's @font-face blocks have been seen (see CssStylesheet).
    const uint32_t familyHash = parseFamilyName(value, valueLen);
    if (familyHash != 0 && familyHashOut != nullptr) *familyHashOut = familyHash;
  } else if (propIs("text-align")) {
    if (valueIs("left") || valueIs("start")) decl->align = TextAlign::Left;
    else if (valueIs("right") || valueIs("end")) decl->align = TextAlign::Right;
    else if (valueIs("center")) decl->align = TextAlign::Center;
    else if (valueIs("justify")) decl->align = TextAlign::Justify;
  } else if (propIs("text-indent")) {
    const int32_t pct = lengthToPct(value, valueLen);
    if (pct >= 0) decl->textIndentPct = static_cast<int16_t>(pct > 1000 ? 1000 : pct);
  } else if (propIs("margin-left")) {
    const int32_t pct = lengthToPct(value, valueLen);
    if (pct >= 0) decl->marginLeftPct = static_cast<int16_t>(pct > 1000 ? 1000 : pct);
  } else if (propIs("margin-top")) {
    const int32_t pct = lengthToPct(value, valueLen);
    if (pct >= 0) decl->marginTopPct = static_cast<int16_t>(pct > 1000 ? 1000 : pct);
  } else if (propIs("margin-bottom")) {
    const int32_t pct = lengthToPct(value, valueLen);
    if (pct >= 0) decl->marginBottomPct = static_cast<int16_t>(pct > 1000 ? 1000 : pct);
  } else if (propIs("margin")) {
    // Shorthand: top [right [bottom [left]]] — we take top and bottom.
    const char* parts[4] = {nullptr, nullptr, nullptr, nullptr};
    uint32_t partLens[4] = {0, 0, 0, 0};
    uint32_t count = 0;
    uint32_t i = 0;
    while (i < valueLen && count < 4) {
      while (i < valueLen && isSpace(value[i])) ++i;
      const uint32_t start = i;
      while (i < valueLen && !isSpace(value[i])) ++i;
      if (i > start) {
        parts[count] = value + start;
        partLens[count] = i - start;
        ++count;
      }
    }
    if (count > 0) {
      const int32_t top = lengthToPct(parts[0], partLens[0]);
      const uint32_t bottomIdx = count >= 3 ? 2 : 0;
      const int32_t bottom = lengthToPct(parts[bottomIdx], partLens[bottomIdx]);
      const uint32_t leftIdx = count >= 4 ? 3 : (count >= 2 ? 1 : 0);
      const int32_t left = lengthToPct(parts[leftIdx], partLens[leftIdx]);
      if (top >= 0) decl->marginTopPct = static_cast<int16_t>(top > 1000 ? 1000 : top);
      if (bottom >= 0) decl->marginBottomPct = static_cast<int16_t>(bottom > 1000 ? 1000 : bottom);
      if (left >= 0) decl->marginLeftPct = static_cast<int16_t>(left > 1000 ? 1000 : left);
    }
  } else if (propIs("display")) {
    if (valueIs("none")) decl->displayNone = 1;
  } else if (propIs("text-decoration") || propIs("text-decoration-line")) {
    if (valueIs("underline")) decl->underline = 1;
    else if (valueIs("none")) decl->underline = 0;
  } else if (propIs("vertical-align")) {
    if (valueIs("super")) decl->vertAlign = 1;
    else if (valueIs("sub")) decl->vertAlign = 2;
    else if (valueIs("baseline")) decl->vertAlign = 0;
  }
}

// Parses the inside of a declaration block into `decl`. `familyHashOut`
// (optional) receives the last font-family name the block set.
void parseDeclarations(const char* text, uint32_t len, CssDecl* decl, uint32_t* familyHashOut) {
  uint32_t i = 0;
  while (i < len) {
    // property
    while (i < len && (isSpace(text[i]) || text[i] == ';')) ++i;
    const uint32_t propStart = i;
    while (i < len && text[i] != ':' && text[i] != ';' && text[i] != '}') ++i;
    if (i >= len || text[i] != ':') {
      while (i < len && text[i] != ';') ++i;
      continue;
    }
    uint32_t propEnd = i;
    while (propEnd > propStart && isSpace(text[propEnd - 1])) --propEnd;
    ++i;  // ':'
    const uint32_t valueStart = i;
    while (i < len && text[i] != ';') ++i;
    applyDeclaration(decl, text + propStart, propEnd - propStart, text + valueStart,
                     i - valueStart, familyHashOut);
  }
}

// Parses one simple selector token ("p", ".note", "p.note"). Returns false
// if it uses anything unsupported (#id, :pseudo, [attr], *…).
bool parseSimpleSelector(const char* sel, uint32_t len, uint32_t* elemHash,
                         uint32_t* classHash) {
  *elemHash = 0;
  *classHash = 0;
  if (len == 1 && sel[0] == '*') return true;
  uint32_t i = 0;
  const uint32_t elemStart = i;
  while (i < len && sel[i] != '.' && sel[i] != '#' && sel[i] != ':' && sel[i] != '[') ++i;
  if (i > elemStart) *elemHash = fnv1a(sel + elemStart, i - elemStart);
  if (i < len && sel[i] == '.') {
    ++i;
    const uint32_t clsStart = i;
    while (i < len && sel[i] != '.' && sel[i] != '#' && sel[i] != ':' && sel[i] != '[') ++i;
    if (i == clsStart) return false;
    *classHash = fnv1a(sel + clsStart, i - clsStart);
  }
  return i == len;  // anything left over is unsupported
}

}  // namespace

void CssDecl::applyOver(const CssDecl& over) {
  if (over.sizePct != 0) {
    sizePct = over.sizePct;
    sizeRootRelative = over.sizeRootRelative;
  }
  if (over.weightBold >= 0) weightBold = over.weightBold;
  if (over.styleItalic >= 0) styleItalic = over.styleItalic;
  if (over.align != TextAlign::Inherit) align = over.align;
  if (over.textIndentPct >= 0) textIndentPct = over.textIndentPct;
  if (over.marginLeftPct >= 0) marginLeftPct = over.marginLeftPct;
  if (over.marginTopPct >= 0) marginTopPct = over.marginTopPct;
  if (over.marginBottomPct >= 0) marginBottomPct = over.marginBottomPct;
  if (over.displayNone >= 0) displayNone = over.displayNone;
  if (over.underline >= 0) underline = over.underline;
  if (over.vertAlign >= 0) vertAlign = over.vertAlign;
  if (over.familyId != 0) familyId = over.familyId;
}

uint8_t cssFamilyIdFor(const CssStylesheet& sheet, uint32_t familyHash) {
  if (familyHash == 0 || sheet.familyHashes == nullptr) return 0;
  for (uint16_t i = 0; i < sheet.familyCount; ++i) {
    if (sheet.familyHashes[i] == familyHash) return static_cast<uint8_t>(i + 1);
  }
  return 0;
}

bool CssStylesheetBuilder::begin(Arena& arena) {
  arena_ = &arena;
  // Only the rule table is reserved up front: the layout engine builds a
  // chapter's own <style> through here for every chapter, and the @font-face
  // tables (a family id each, plus a path each) are dead weight on the many
  // that never declare a face. They come up in addFontFace on first use.
  rules_ = arena.allocArray<CssRule>(kMaxRules);
  ruleFamilyHashes_ = nullptr;
  faces_ = nullptr;
  familyHashes_ = nullptr;
  ruleCount_ = 0;
  skippedSheets_ = 0;
  contentHash_ = 2166136261u;
  faceCount_ = 0;
  familyCount_ = 0;
  return rules_ != nullptr;
}

void CssStylesheetBuilder::addFontFace(const char* body, uint32_t len) {
  if (faceCount_ >= kMaxFontFaces) return;

  CssDecl decl;
  uint32_t familyHash = 0;
  parseDeclarations(body, len, &decl, &familyHash);
  if (familyHash == 0) return;

  char url[sizeof(CssFontFace::path)];
  if (!firstUsableSrcUrl(body, len, url, sizeof(url))) return;

  // allocArray is a bump allocator, not new: default member initializers do not
  // run, so CssFontFace::path would hold whatever the arena last held.
  if (faces_ == nullptr) {
    faces_ = arena_->allocArray<CssFontFace>(kMaxFontFaces);
    if (faces_ == nullptr) return;
    for (uint16_t i = 0; i < kMaxFontFaces; ++i) faces_[i] = CssFontFace();
  }
  if (familyHashes_ == nullptr) {
    familyHashes_ = arena_->allocArray<uint32_t>(kMaxFontFamilies);
    if (familyHashes_ == nullptr) return;
  }

  CssFontFace& face = faces_[faceCount_++];
  face.familyHash = familyHash;
  face.weightBold = decl.weightBold > 0 ? 1 : 0;
  face.styleItalic = decl.styleItalic > 0 ? 1 : 0;
  memcpy(face.path, url, strlen(url) + 1);

  // Ids run in order of first declaration. Past the cap the family still has a
  // hash in the rules but resolves to 0 -- the reader's own font.
  for (uint16_t i = 0; i < familyCount_; ++i) {
    if (familyHashes_[i] == familyHash) return;
  }
  if (familyCount_ < kMaxFontFamilies) familyHashes_[familyCount_++] = familyHash;
}

void CssStylesheetBuilder::addText(const char* css, uint32_t len) {
  if (rules_ == nullptr) return;  // begin() failed — stay inert
  for (uint32_t i = 0; i < len; ++i) {
    contentHash_ ^= static_cast<uint8_t>(css[i]);
    contentHash_ *= 16777619u;
  }

  Cursor cur{css, css + len};
  for (;;) {
    cur.skipSpaceAndComments();
    if (cur.done()) return;

    // At-rules. @font-face is the one we read; everything else (@media blocks,
    // and any nested braces inside them) is skipped wholesale.
    if (cur.peek() == '@') {
      const char* at = cur.p + 1;
      const char* k = at;
      while (k < cur.end &&
             ((*k >= 'a' && *k <= 'z') || (*k >= 'A' && *k <= 'Z') || *k == '-')) {
        ++k;
      }
      const bool isFontFace =
          static_cast<uint32_t>(k - at) == 9 && strncmp(at, "font-face", 9) == 0;
      cur.p = k;

      if (isFontFace) {
        while (!cur.done() && cur.peek() != '{') ++cur.p;
        if (cur.done()) return;
        ++cur.p;  // '{'
        const char* body = cur.p;
        // A @font-face block holds plain declarations, so unlike @media the
        // first '}' really is the end of it.
        while (!cur.done() && cur.peek() != '}') ++cur.p;
        const char* bodyEnd = cur.p;
        if (!cur.done()) ++cur.p;
        addFontFace(body, static_cast<uint32_t>(bodyEnd - body));
        continue;
      }

      int depth = 0;
      bool sawBrace = false;
      while (!cur.done()) {
        const char c = *cur.p++;
        if (c == '{') {
          ++depth;
          sawBrace = true;
        } else if (c == '}') {
          if (--depth <= 0) break;
        } else if (c == ';' && !sawBrace) {
          break;
        }
      }
      continue;
    }

    // Selector list up to '{'.
    const char* selStart = cur.p;
    while (!cur.done() && cur.peek() != '{') ++cur.p;
    if (cur.done()) return;
    const char* selEnd = cur.p;
    ++cur.p;  // '{'
    const char* declStart = cur.p;
    while (!cur.done() && cur.peek() != '}') ++cur.p;
    const char* declEnd = cur.p;
    if (!cur.done()) ++cur.p;  // '}'

    CssDecl decl;
    uint32_t familyHash = 0;
    parseDeclarations(declStart, static_cast<uint32_t>(declEnd - declStart), &decl, &familyHash);

    // The family a rule names is parked in a table parallel to the rules until
    // the whole sheet is in hand, because a rule almost always names its family
    // before the @font-face that declares it. The table comes up on the first
    // rule that names one; sheets that never mention font-family never pay for
    // it. If the arena cannot spare it the names are simply dropped, which
    // resolves them to the reader's font -- the same place an unknown name goes.
    if (familyHash != 0 && ruleFamilyHashes_ == nullptr) {
      ruleFamilyHashes_ = arena_->allocArray<uint32_t>(kMaxRules);
      if (ruleFamilyHashes_ != nullptr) memset(ruleFamilyHashes_, 0, kMaxRules * sizeof(uint32_t));
    }

    // One rule per selector in the comma list; the rightmost simple selector
    // of each descendant chain is what we match.
    const char* s = selStart;
    while (s < selEnd) {
      const char* comma = static_cast<const char*>(memchr(s, ',', selEnd - s));
      const char* end = comma != nullptr ? comma : selEnd;
      // Trim and take the last whitespace-separated token. Anything left in
      // front of it means this was a descendant chain, and the rule is only a
      // guess at what it should match.
      const char* tokEnd = end;
      while (tokEnd > s && isSpace(tokEnd[-1])) --tokEnd;
      const char* tokStart = tokEnd;
      while (tokStart > s && !isSpace(tokStart[-1]) && tokStart[-1] != '>' &&
             tokStart[-1] != '+' && tokStart[-1] != '~') {
        --tokStart;
      }
      bool descendant = false;
      for (const char* q = s; q < tokStart; ++q) {
        if (!isSpace(*q)) {
          descendant = true;
          break;
        }
      }
      uint32_t elemHash = 0;
      uint32_t classHash = 0;
      if (tokEnd > tokStart &&
          parseSimpleSelector(tokStart, static_cast<uint32_t>(tokEnd - tokStart), &elemHash,
                              &classHash) &&
          ruleCount_ < kMaxRules) {
        rules_[ruleCount_] = CssRule{elemHash, classHash, decl, descendant ? uint8_t{1} : uint8_t{0}};
        if (ruleFamilyHashes_ != nullptr) ruleFamilyHashes_[ruleCount_] = familyHash;
        ++ruleCount_;
      }
      s = comma != nullptr ? comma + 1 : selEnd;
    }
  }
}

BookStatus CssStylesheetBuilder::addSheet(BookSource& source, const ZipEntry& entry,
                                          const char* sheetPath, Arena& scratch) {
  if (entry.uncompressedSize > kMaxSheetBytes) {
    ++skippedSheets_;
    return BookStatus::Ok;
  }
  const size_t marked = scratch.mark();
  ZipEntryReader reader;
  BookStatus status = reader.open(source, entry, scratch);
  if (status != BookStatus::Ok) {
    scratch.release(marked);
    return status;
  }
  char* buf = static_cast<char*>(scratch.alloc(entry.uncompressedSize + 1, 1));
  if (buf == nullptr) {
    scratch.release(marked);
    return BookStatus::OutOfMemory;
  }
  uint32_t total = 0;
  while (total < entry.uncompressedSize) {
    const int32_t n = reader.read(buf + total, entry.uncompressedSize - total);
    if (n < 0) {
      scratch.release(marked);
      return BookStatus::IoError;
    }
    if (n == 0) break;
    total += static_cast<uint32_t>(n);
  }
  const uint16_t firstNewFace = faceCount_;
  addText(buf, total);

  // @font-face src urls are relative to the sheet that declared them, but the
  // loader and the catalog only ever speak container paths. Resolve here, while
  // the sheet's own name is in hand; a face whose src does not resolve is
  // dropped (path empty) rather than left to fail at load time.
  char dir[512];
  dir[0] = '\0';
  const bool haveDir =
      sheetPath != nullptr && sheetPath[0] != '\0' && dirName(sheetPath, dir, sizeof(dir));
  if (faceCount_ > firstNewFace) {
    for (uint16_t i = firstNewFace; i < faceCount_; ++i) {
      const char* resolved = haveDir ? resolveHref(scratch, dir, faces_[i].path, nullptr) : nullptr;
      const size_t len = resolved != nullptr ? strlen(resolved) : 0;
      if (resolved == nullptr || len >= sizeof(faces_[i].path)) {
        faces_[i].path[0] = '\0';
        continue;
      }
      memcpy(faces_[i].path, resolved, len + 1);
    }
  }

  scratch.release(marked);
  return BookStatus::Ok;
}

CssStylesheet CssStylesheetBuilder::finish() {
  CssStylesheet sheet;
  sheet.rules = rules_;
  sheet.ruleCount = ruleCount_;
  sheet.contentHash = contentHash_;
  sheet.familyHashes = familyCount_ > 0 ? familyHashes_ : nullptr;
  sheet.familyCount = familyCount_;
  sheet.ruleFamilyHashes = ruleFamilyHashes_;
  // Second pass: every rule that named a family now knows whether the sheet
  // declares it, so bake the id into the rule. Callers that only ever see the
  // finished rules (the catalog stores them verbatim) need nothing else.
  if (ruleFamilyHashes_ != nullptr) {
    for (uint16_t r = 0; r < ruleCount_; ++r) {
      rules_[r].decl.familyId = cssFamilyIdFor(sheet, ruleFamilyHashes_[r]);
    }
  }
  return sheet;
}

CssDecl parseInlineStyle(const char* text, uint32_t* familyHashOut) {
  CssDecl decl;
  if (text != nullptr) {
    parseDeclarations(text, static_cast<uint32_t>(strlen(text)), &decl, familyHashOut);
  }
  return decl;
}

CssDecl cascadeFor(const CssStylesheet& sheet, const char* elementLocalName,
                   const char* classAttr, const CssDecl* inlineDecl,
                   const CssStylesheet* resolveAgainst) {
  const uint32_t elemHash =
      elementLocalName != nullptr
          ? fnv1a(elementLocalName, static_cast<uint32_t>(strlen(elementLocalName)))
          : 0;

  // Hash each class token once (books rarely use more than a few).
  uint32_t classHashes[8];
  uint32_t classCount = 0;
  if (classAttr != nullptr) {
    const char* p = classAttr;
    while (*p != '\0' && classCount < 8) {
      while (*p != '\0' && isSpace(*p)) ++p;
      const char* start = p;
      while (*p != '\0' && !isSpace(*p)) ++p;
      if (p > start) classHashes[classCount++] = fnv1a(start, static_cast<uint32_t>(p - start));
    }
  }

  auto ruleMatches = [&](const CssRule& rule) {
    if (rule.elemHash != 0 && rule.elemHash != elemHash) return false;
    if (rule.classHash != 0) {
      for (uint32_t c = 0; c < classCount; ++c) {
        if (classHashes[c] == rule.classHash) return true;
      }
      return false;
    }
    return rule.elemHash != 0 || rule.classHash != 0;  // reject the empty selector
  };

  const CssStylesheet& target = resolveAgainst != nullptr ? *resolveAgainst : sheet;

  CssDecl out;
  // The last matching rule to name a family wins, exactly as applyOver would
  // have it -- but the id has to come from `target`'s family table when the two
  // sheets are not the same one (a chapter's <style> naming a face the book
  // declared in a linked stylesheet). So track the raw hash and resolve it once
  // at the end, rather than copying the rule's already-resolved id.
  uint32_t familyHash = 0;
  // Two axes, weakest first: specificity (element-only, class-only,
  // element+class) and, within it, descendant-reduced rules before exact ones.
  // A rule reduced from a descendant chain matched without ancestry, so it is a
  // guess -- and a guess must not override a rule that named the element. Doing
  // this by tier rather than by document order is what keeps `.notes p` from
  // flattening `p`'s own styling for the whole book. Inline style is last.
  for (int spec = 0; spec < 3; ++spec) {
    for (int tier = 0; tier < 2; ++tier) {
      for (uint16_t r = 0; r < sheet.ruleCount; ++r) {
        const CssRule& rule = sheet.rules[r];
        const int ruleSpec = rule.classHash != 0 ? (rule.elemHash != 0 ? 2 : 1) : 0;
        const int ruleTier = rule.descendant != 0 ? 0 : 1;
        if (ruleSpec != spec || ruleTier != tier || !ruleMatches(rule)) continue;
        out.applyOver(rule.decl);
        if (sheet.ruleFamilyHashes != nullptr && sheet.ruleFamilyHashes[r] != 0) {
          familyHash = sheet.ruleFamilyHashes[r];
        }
      }
    }
  }
  if (inlineDecl != nullptr) out.applyOver(*inlineDecl);
  if (familyHash != 0) out.familyId = cssFamilyIdFor(target, familyHash);
  return out;
}

}  // namespace book
}  // namespace freeink
