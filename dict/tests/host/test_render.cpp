// 词典渲染的主机侧验证器。P2 的验收标准就是「一条真词条能画出来」,这个程序把
// 词条 HTML 交给 litehtml 排版、落到 dict_canvas 上、再写成 PNG —— 不开图形界面就
// 能看见这一页长什么样:扩展区的字有没有掉豆腐、图出来了没、底色边框渐变对不对,
// 跟设备上的读者版式一比就知道。
//
//   ./dict_render "/media/sf_share/万象指掌" 一
//   ./dict_render "/media/sf_share/万象指掌" 一 --out /tmp/one.png --scroll 300
//   ./dict_render "/media/sf_share/万象指掌" 𠀀 --family "ZhongHuaSongPlane02-SW"
//
// 只链 dict_core,不碰 lvgl —— 排版和栅格化全在 dict_core 里了。

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

#include "dict/css_fontface.h"
#include "dict/dict_canvas.h"
#include "dict/dict_container.h"
#include "dict/dict_font_set.h"
#include "dict/dictionary.h"
#include "dict/image_cache.h"
#include "dict/mdx_dict.h"
#include "util.h"

#include "litehtml/document.h"
#include "litehtml/encodings.h"

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

namespace {

double now_ms() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

std::string read_file(const std::string &path) {
    std::string out;
    FILE *f = std::fopen(path.c_str(), "rb");
    if(f == nullptr) return out;
    char buf[8192];
    size_t n = 0;
    while((n = std::fread(buf, 1, sizeof(buf), f)) > 0) out.append(buf, n);
    std::fclose(f);
    return out;
}

struct Probe {
    const char *label;
    unsigned cp;
};

// 探针码点:基本区、扩展 B、扩展 C、扩展 G、BMP 私用区、平面 16 私用区、西文。
// 扩展 C 那个是给「扩展区尾字体」验的:内嵌那几支基本只到扩展 B,只有链尾那支
// plane02 类的字体才认它,所以它落在第几支能一眼看出尾字体挂上没有。
const Probe kProbes[] = {
    {"一 U+4E00", 0x4E00},   {"𠀀 U+20000", 0x20000}, {"𪜀 U+2A700", 0x2A700},
    {"𰀀 U+30000", 0x30000}, {"PUA U+E000", 0xE000},  {"PUA U+F0000", 0xF0000},
    {"é U+00E9", 0xE9},      {"0 U+0030", 0x30},
};

std::string cp_to_utf8(unsigned cp) {
    std::string s;
    if(cp < 0x80) {
        s += (char)cp;
    } else if(cp < 0x800) {
        s += (char)(0xC0 | (cp >> 6));
        s += (char)(0x80 | (cp & 0x3F));
    } else if(cp < 0x10000) {
        s += (char)(0xE0 | (cp >> 12));
        s += (char)(0x80 | ((cp >> 6) & 0x3F));
        s += (char)(0x80 | (cp & 0x3F));
    } else {
        s += (char)(0xF0 | (cp >> 18));
        s += (char)(0x80 | ((cp >> 12) & 0x3F));
        s += (char)(0x80 | ((cp >> 6) & 0x3F));
        s += (char)(0x80 | (cp & 0x3F));
    }
    return s;
}

bool parse_hex_color(const char *s, uint32_t &out) {
    unsigned v = 0;
    if(std::strlen(s) != 6 || std::sscanf(s, "%x", &v) != 1) return false;
    out = v;
    return true;
}

// 画布在内存里是 B,G,R,A(LVGL 9 的 ARGB8888),png 要 R,G,B,A。
std::vector<uint8_t> to_rgba_for_png(const dict::Canvas &c) {
    std::vector<uint8_t> out((size_t)c.width * (size_t)c.height * 4);
    for(int y = 0; y < c.height; ++y) {
        const uint8_t *src = c.pixels + (size_t)y * c.stride;
        uint8_t *dst = out.data() + (size_t)y * c.width * 4;
        for(int x = 0; x < c.width; ++x, src += 4, dst += 4) {
            dst[0] = src[2];  // R
            dst[1] = src[1];  // G
            dst[2] = src[0];  // B
            dst[3] = src[3];  // A
        }
    }
    return out;
}

void report_probes(dict::DictFontSet &fonts, const std::string &family, int font_px) {
    reader::FontChain &chain = fonts.chain_for(family);
    std::printf("\n— 字体链逐码点覆盖(字号 %d px)——\n", font_px);
    std::printf("  font-family: %s\n", family.c_str());
    std::printf("  链上 %u 支(内嵌 %zu 支常驻 %.1f MB)\n", chain.count(), fonts.face_count(),
                (double)fonts.bytes() / (1024.0 * 1024.0));
    for(const Probe &p : kProbes) {
        freeink::book::RenderFont *face = chain.fontFor(p.cp, 0, nullptr);
        int slot = -1;
        for(uint8_t k = 0; k < chain.count(); ++k) {
            if(chain.at(k) == face) {
                slot = k;
                break;
            }
        }
        const int adv = chain.advance(p.cp, (uint16_t)font_px, 0);
        std::printf("  %-14s %s  advance %2d px,链上第 %d 支\n", p.label,
                    slot >= 0 ? "✓" : "✗ 掉豆腐", adv, slot);
    }
}

void dump_text_of(const litehtml::document::ptr &doc) {
    std::string text;
    if(doc->root()) doc->root()->get_text(text);
    std::string shown = text;
    if(utf8_count(shown) > 1200) shown = utf8_truncate(shown, 1200);
    std::printf("\n— litehtml 排出来的文本(%zu 字节)—\n%s\n", text.size(), shown.c_str());
}

void usage() {
    std::fprintf(stderr,
                 "用法: dict_render <词典目录> [词条] [选项]\n"
                 "  --out FILE      PNG 输出路径(默认 /tmp/dict-render.png)\n"
                 "  --width N       视口宽(默认 1024)\n"
                 "  --height N      视口高(默认 768)\n"
                 "  --font N        正文字号 px(默认 22)\n"
                 "  --scroll N      向下卷 N 像素\n"
                 "  --paper RRGGBB  纸色(默认 ffffff)\n"
                 "  --fallback P    兜底字体路径(默认自动挑一支覆盖汉字的)\n"
                 "  --ext-fallback P 扩展区尾字体路径(默认自动挑一支只有扩展平面的)\n"
                 "  --family LIST   探针打这条 font-family 链的逐码点覆盖\n"
                 "  --dump-text     把 litehtml 排出来的文本打出来\n");
}

}  // namespace

int main(int argc, char **argv) {
    if(argc < 2) {
        usage();
        return 2;
    }
    const std::string dir = argv[1];
    std::string key = "一";
    std::string out_path = "/tmp/dict-render.png";
    std::string fallback, family, ext_fallback;
    bool dump_text = false;
    int width = 1024, height = 768, font_px = 22, scroll = 0;
    uint32_t paper_rgb = 0xFFFFFF;

    for(int i = 2; i < argc; ++i) {
        const char *a = argv[i];
        auto next = [&]() -> const char * { return i + 1 < argc ? argv[++i] : ""; };
        if(std::strcmp(a, "--out") == 0) out_path = next();
        else if(std::strcmp(a, "--width") == 0) width = std::atoi(next());
        else if(std::strcmp(a, "--height") == 0) height = std::atoi(next());
        else if(std::strcmp(a, "--font") == 0) font_px = std::atoi(next());
        else if(std::strcmp(a, "--scroll") == 0) scroll = std::atoi(next());
        else if(std::strcmp(a, "--fallback") == 0) fallback = next();
        else if(std::strcmp(a, "--ext-fallback") == 0) ext_fallback = next();
        else if(std::strcmp(a, "--family") == 0) family = next();
        else if(std::strcmp(a, "--paper") == 0) {
            if(!parse_hex_color(next(), paper_rgb)) {
                std::fprintf(stderr, "纸色要写成 6 位十六进制,比如 ffffff\n");
                return 2;
            }
        } else if(std::strcmp(a, "--dump-text") == 0) {
            dump_text = true;
        } else if(std::strcmp(a, "--help") == 0 || std::strcmp(a, "-h") == 0) {
            usage();
            return 0;
        } else if(a[0] != '-') {
            key = a;
        } else {
            std::fprintf(stderr, "不认识的选项:%s\n", a);
            usage();
            return 2;
        }
    }
    if(width <= 0 || height <= 0 || font_px <= 0) {
        std::fprintf(stderr, "宽高和字号得是正数\n");
        return 2;
    }

    // 给的可能是词典目录,也可能是装词典的父目录(跟 dict_test 一套规矩)。
    dict::Dictionary d = dict::load_dictionary(dir);
    if(!d.ok()) {
        const std::vector<dict::Dictionary> all = dict::scan_dictionaries(dir);
        if(all.empty()) {
            std::fprintf(stderr, "这不是一个词典目录:%s\n", dir.c_str());
            return 1;
        }
        d = all.front();
    }
    std::printf("词典:%s(mdx+mdd %s)\n", d.name.c_str(), format_size(d.total_bytes()).c_str());
    std::printf("  mdx %s\n", d.mdx_path.c_str());
    std::printf("  mdd %s\n", d.mdd_path.empty() ? "(没有)" : d.mdd_path.c_str());
    std::printf("  css %s\n", d.css_path.empty() ? "(没有)" : d.css_path.c_str());

    double t = now_ms();
    dict::MdxDict mdx;
    if(!mdx.open(d.mdx_path)) {
        std::fprintf(stderr, "打不开 mdx:%s\n", mdx.error().c_str());
        return 1;
    }
    const double t_mdx = now_ms() - t;
    std::printf("  mdx 打开 %.0f ms,%zu 条;编码 %s\n", t_mdx, mdx.entry_count(),
                mdx.header().encoding.c_str());

    dict::MdxDict mdd;
    bool has_mdd = false;
    if(!d.mdd_path.empty()) {
        t = now_ms();
        has_mdd = mdd.open(d.mdd_path);
        if(has_mdd) {
            std::printf("  mdd 打开 %.0f ms,%zu 个资源\n", now_ms() - t, mdd.entry_count());
        } else {
            std::fprintf(stderr, "  mdd 打不开:%s\n", mdd.error().c_str());
        }
    }

    // css:同一份文本喂两个地方 —— @font-face 抽出来自己装字体(并就地剥掉),
    // 剩下的文本才是 litehtml 认得的。词条正文里的 <link> 也指回同一个文件,
    // 走 container 的 import_css(那边读的是原文件,含 @font-face,但 litehtml 会
    // 把它当认不得的 at-rule 忽略掉,不影响)。
    std::string css;
    std::vector<dict::FontFaceRule> rules;
    size_t braces_fixed = 0;
    if(!d.css_path.empty()) {
        std::string css_for_lite = read_file(d.css_path);
        // 词典自带的 CSS 常有漏 '}' 的笔误。漏一个就能把后面整个文件吞进那个没关上的
        // 块里 —— 万象指掌 Style0001.css 就是这样,`img{max-width:100%}` 等约 190 行
        // 因此失效,字源图按原始 2085px 画出来被裁掉一半。先补平再往下走。
        braces_fixed = dict::repair_css_braces(css_for_lite);
        css = css_for_lite;
        rules = dict::extract_font_faces(css_for_lite);
        std::printf("  @font-face %zu 条(剥离后 css 剩 %zu 字节,补了 %zu 个 '}')\n",
                    rules.size(), css_for_lite.size(), braces_fixed);
    }

    // 设备上就只有 ~/.fonts 一个目录,主机验证器再多扫几个系统目录 —— 顺序即优先级。
    const std::vector<std::string> font_dirs = {
        home_dir() + "/.fonts",
        "/usr/share/fonts/noto-cjk",
        "/usr/share/fonts/opentype/noto",
        "/usr/share/fonts/truetype/noto",
        "/usr/share/fonts/truetype/dejavu",
        "/usr/share/fonts/TTF",
        "/usr/share/fonts/OTF",
    };
    if(fallback.empty()) fallback = dict::find_fallback_font(font_dirs);
    if(ext_fallback.empty()) ext_fallback = dict::find_extension_font(font_dirs);
    const std::string fallback_name = fallback;
    dict::DictFontSet fonts;
    t = now_ms();
    const size_t n_faces = fonts.load(mdd, rules, fallback, ext_fallback);
    std::printf("  内嵌字体 %zu 支,常驻 %.1f MB(%.0f ms);兜底 %s;扩展区尾 %s\n", n_faces,
                (double)fonts.bytes() / (1024.0 * 1024.0), now_ms() - t,
                fallback_name.empty() ? "(没有,没找到覆盖汉字的字体)" : fallback_name.c_str(),
                ext_fallback.empty() ? "(没有)" : ext_fallback.c_str());

    std::string family_list = family;
    if(family_list.empty()) family_list = dict::widest_family_list(css);
    if(family_list.empty()) family_list = "sans-serif";

    dict::ImageCache images;
    images.set_source(has_mdd ? &mdd : nullptr);

    dict::DictContainer container;
    container.set_fonts(&fonts);
    container.set_images(&images);
    container.set_resource_source(has_mdd ? &mdd : nullptr, d.dir);
    container.set_viewport(width, height);
    container.set_font_size(font_px);
    container.set_default_family(family_list);

    t = now_ms();
    std::string html;
    if(!mdx.lookup(key, html)) {
        std::fprintf(stderr, "查不到「%s」。前缀提示:\n", key.c_str());
        for(const std::string &k : mdx.prefix(key.substr(0, key.size() > 3 ? 3 : key.size()), 10)) {
            std::fprintf(stderr, "  %s\n", k.c_str());
        }
        return 1;
    }
    const double t_lookup = now_ms() - t;
    std::printf("\n词条「%s」:%zu 字节正文,查词 %.0f ms\n", key.c_str(), html.size(), t_lookup);

    t = now_ms();
    litehtml::document::ptr doc = litehtml::document::createFromString(
        litehtml::estring(html, litehtml::encoding::utf_8, litehtml::confidence::certain),
        &container);
    if(!doc) {
        std::fprintf(stderr, "litehtml 建不出文档\n");
        return 1;
    }
    doc->render(width);
    const double t_layout = now_ms() - t;
    std::printf("排版 %.0f ms,版面 %d×%.0f px(视口 %d×%d,卷 %d px)\n", t_layout, width,
                (double)doc->height(), width, height, scroll);

    dict::Canvas canvas;
    canvas.width = width;
    canvas.height = height;
    canvas.stride = width * 4;
    std::vector<uint8_t> buf((size_t)canvas.stride * (size_t)height);
    canvas.pixels = buf.data();
    const dict::Rgba paper = dict::rgba((uint8_t)(paper_rgb >> 16), (uint8_t)(paper_rgb >> 8),
                                        (uint8_t)paper_rgb);
    dict::canvas_fill(canvas, paper, dict::clip_viewport(canvas));

    container.reset_stats();
    t = now_ms();
    container.draw_document(doc, canvas, scroll);
    const double t_draw = now_ms() - t;
    std::printf("绘制 %.0f ms;掉豆腐的字 %zu,取不到的图 %zu;图缓存 %zu 张 %.1f MB\n", t_draw,
                container.missing_glyphs(), container.missing_images(), images.count(),
                (double)images.bytes() / (1024.0 * 1024.0));

    const std::vector<uint8_t> rgba = to_rgba_for_png(canvas);
    if(stbi_write_png(out_path.c_str(), width, height, 4, rgba.data(), width * 4) == 0) {
        std::fprintf(stderr, "写不出 PNG:%s\n", out_path.c_str());
        return 1;
    }
    std::printf("→ %s\n", out_path.c_str());

    if(dump_text) dump_text_of(doc);
    report_probes(fonts, family_list, font_px);
    return 0;
}
