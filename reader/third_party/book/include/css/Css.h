#pragma once

// FreeInk SDK — CSS subset for FreeInkBook (Phase 4).
//
// Implements the slice of CSS that reflowable books actually use, resolved
// per element during the streaming parse — there is no style tree. The
// tokenizer is tolerant by design: unknown properties, selectors, at-rules,
// and units are skipped, never fatal.
//
// Supported selectors: element, .class, element.class (the last simple
// selector of a descendant chain is matched; combinators are treated as
// "match the rightmost"). Specificity: element < class < element.class <
// inline style.
//
// Supported properties: font-size (em/%/px/pt/rem + keywords), font-weight,
// font-style, font-family (first name of the list, matched against @font-face),
// text-align, text-indent (em/px), margin-left/margin-top/margin-bottom
// (em/px, also via the margin shorthand), display:none.
//
// @font-face blocks are recognised too -- not for their own sake, but so that
// font-family can be told apart into "the book ships this face" (the reader
// renders with it) and "the book asked for something we do not have" (the
// reader falls back to the user's font). The block itself is stripped of
// everything the renderer does not need; see CssFontFace.

#include <stdint.h>

#include "BookArena.h"
#include "BookStorage.h"
#include "BookTypes.h"
#include "epub/ZipCatalog.h"

namespace freeink {
namespace book {

enum class TextAlign : uint8_t { Inherit = 0, Left, Right, Center, Justify };

// One declaration block with per-property "set" sentinels so later rules
// override only what they declare.
struct CssDecl {
  uint16_t sizePct = 0;        // 0 = unset; % of the parent font size
  bool sizeRootRelative = false;  // true = % of reader root size, for rem
  int8_t weightBold = -1;      // -1 unset, 0 normal, 1 bold
  int8_t styleItalic = -1;     // -1 unset, 0 normal, 1 italic
  TextAlign align = TextAlign::Inherit;
  int16_t textIndentPct = -1;  // -1 unset; % of em
  int16_t marginLeftPct = -1;   // -1 unset; % of em, applied as inline/block start margin
  int16_t marginTopPct = -1;   // -1 unset; % of em
  int16_t marginBottomPct = -1;
  int8_t displayNone = -1;     // -1 unset, 1 = display:none
  int8_t underline = -1;       // -1 unset, 0 none, 1 underline
  int8_t vertAlign = -1;       // -1 unset, 0 baseline, 1 super, 2 sub
  // Which family this declaration draws in: 1..n picks the n-th family the
  // sheet's @font-face blocks declare, 0 means unset (inherit it) or "named a
  // face the book never declared" -- both render in the reader's own font.
  // This fills the byte the struct used to leave as tail padding, so CssDecl
  // stays 18 bytes and CssRule stays 28: the layout arena sizes its rule table
  // off that, and every chapter pays for it whether or not it has any CSS.
  uint8_t familyId = 0;

  // Applies every property `over` declares on top of this one.
  void applyOver(const CssDecl& over);
};

// One @font-face block, reduced to what a font loader needs. This only carries
// what the CSS text said; BookCatalog pairs it with a resolved container entry
// and, for obfuscated books, the XOR key.
struct CssFontFace {
  uint32_t familyHash = 0;
  uint8_t weightBold = 0;   // font-weight on the block: 0 normal, 1 bold
  uint8_t styleItalic = 0;  // font-style on the block: 0 normal, 1 italic
  // The block's src url. addSheet leaves the container path here (resolved
  // against the sheet's own directory); addText without a sheet leaves the href
  // exactly as written. Empty = the block was dropped (no usable src).
  char path[200] = {0};
};

struct CssRule {
  uint32_t elemHash;   // 0 = any element
  uint32_t classHash;  // 0 = no class requirement
  CssDecl decl;
  // 1 = this rule came from a descendant chain, of which only the rightmost
  // simple selector was kept (see addText). Ancestry cannot be tested here, so
  // such a rule is a guess: cascadeFor applies it before an exact rule of the
  // same specificity, so it never overrides one. Without that, a later
  // `.notes p { text-indent: 0 }` flattens every paragraph in the book.
  // Fills what was tail padding -- CssRule stays 28 bytes.
  uint8_t descendant = 0;
};

struct CssStylesheet {
  const CssRule* rules = nullptr;
  uint16_t ruleCount = 0;
  uint32_t contentHash = 0;  // folds into the layout generation hash
  // Families declared by @font-face, in order of first declaration. A family
  // hash maps to index+1 in here; anything else (unset, or named but never
  // declared) maps to 0, which means "use the reader's own font". Both the
  // layout engine and the loader index by that id, so the order must be
  // reproducible across builds -- it is document order, which it is.
  const uint32_t* familyHashes = nullptr;
  uint16_t familyCount = 0;
  // The raw family-name hash of each rule's font-family, parallel to `rules`
  // (0 where the rule sets none). Only a sheet built in memory has this: the
  // catalog resolves every rule's family while it builds and stores the id, so
  // a sheet read back from there leaves this null and its rules already carry
  // the id. Keeping the hashes here is what lets one sheet's rule be resolved
  // against another sheet's family table -- a chapter's <style> naming a face
  // the book declared in a linked stylesheet, whose ids it does not know.
  const uint32_t* ruleFamilyHashes = nullptr;
};

// Id of a font family: 1..familyCount for a declared family, 0 otherwise.
uint8_t cssFamilyIdFor(const CssStylesheet& sheet, uint32_t familyHash);

// Accumulates rules from one or more CSS files into a single stylesheet.
// Rules and the builder's working copy live in `arena`.
class CssStylesheetBuilder {
 public:
  bool begin(Arena& arena);

  // Parses one CSS entry from the container. Sheets larger than the internal
  // read cap are skipped (counted, not fatal). Scratch is released on return.
  //
  // `sheetPath` is the sheet's own container path, and is the base every
  // @font-face src is resolved against. It has to be passed rather than read
  // off `entry` because the catalog's index holds entry name hashes, not
  // names -- its ZipEntry comes back with name == "".
  BookStatus addSheet(BookSource& source, const ZipEntry& entry, const char* sheetPath,
                      Arena& scratch);

  // Parses raw CSS text (for tests or <style> blocks).
  void addText(const char* css, uint32_t len);

  CssStylesheet finish();

  uint16_t skippedSheets() const { return skippedSheets_; }

  // @font-face blocks found so far, in declaration order. The catalog resolves
  // each path into a container entry and stores a matching font record, so the
  // loader and the layout engine agree on the id space without re-parsing CSS.
  uint16_t fontFaceCount() const { return faceCount_; }
  const CssFontFace* fontFaces() const { return faces_; }
  // The family-name hash of a rule's font-family, or 0. Only meaningful for
  // rules already added; finish() turns these into ids in the rules themselves.
  uint32_t ruleFamilyHash(uint16_t ruleIndex) const {
    return ruleFamilyHashes_ != nullptr ? ruleFamilyHashes_[ruleIndex] : 0;
  }

  // Families a book may ship. Matches FontChain's face slots, and keeps a
  // fontId inside a byte.
  static constexpr uint16_t kMaxFontFamilies = 8;
  // @font-face blocks kept (across all sheets). Exposed so the catalog sizes
  // its record array to the same bound.
  static constexpr uint16_t kMaxFontFaces = 16;

 private:
  static constexpr uint16_t kMaxRules = 512;

  void addFontFace(const char* body, uint32_t len);

  Arena* arena_ = nullptr;
  CssRule* rules_ = nullptr;
  uint16_t ruleCount_ = 0;
  uint16_t skippedSheets_ = 0;
  uint32_t contentHash_ = 2166136261u;
  // One raw family hash per rule, allocated on the first font-family any rule
  // declares. A book without @font-face -- the overwhelming majority, and every
  // chapter with no CSS of its own -- never pays for either table.
  uint32_t* ruleFamilyHashes_ = nullptr;
  CssFontFace* faces_ = nullptr;
  uint16_t faceCount_ = 0;
  uint32_t* familyHashes_ = nullptr;
  uint16_t familyCount_ = 0;
};

// Parses an inline style="" attribute value. `familyHashOut` (optional)
// receives the fnv1a of a font-family it set, since an inline declaration has
// no rule slot to park the raw hash in -- the caller resolves it against the
// sheet whose ids it will render with.
CssDecl parseInlineStyle(const char* text, uint32_t* familyHashOut = nullptr);

// Resolves the cascade for one element: rules matching (element, any of the
// element's classes) are applied in specificity then document order, then
// `inline` last. `classAttr` is the raw class attribute (may be nullptr).
//
// `resolveAgainst` names the sheet whose family ids the result should carry
// (default: `sheet` itself). Pass it when the rules come from a sheet that has
// no @font-face of its own -- a chapter's <style> -- so a face the book
// declared still resolves.
CssDecl cascadeFor(const CssStylesheet& sheet, const char* elementLocalName,
                   const char* classAttr, const CssDecl* inlineDecl,
                   const CssStylesheet* resolveAgainst = nullptr);

}  // namespace book
}  // namespace freeink
