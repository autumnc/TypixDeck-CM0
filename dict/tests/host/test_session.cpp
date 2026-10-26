// dict::Session 的主机侧验收器 —— 这个类就是 app 里词条视图真正走的那条路:
// 打开词典 → 查一个词 → 排版 → 一屏一屏地画 → 换字号重排。不碰 lvgl,所以能
// 在主机上把整条路跑穿,把「设备上会不会掉豆腐/多久出第一屏」先量出来。
//
//   ./dict_session "/media/sf_share/万象指掌" 一
//   ./dict_session "/media/sf_share/万象指掌" 一 --out /tmp/s.png --font 30
//   ./dict_session "/media/sf_share/万象指掌" 一 --sweep        # 从头卷到尾,报每一屏的耗时
//
// 和 dict_render 的分工:那边是「把一页画出来看版式对不对」的显微镜(PNG 为准),
// 这边是「app 那条路走得通吗」的冒烟测试(耗时和计数为准)。

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

#include "dict/dict_font_set.h"
#include "dict/dict_session.h"
#include "dict/dictionary.h"
#include "util.h"

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

namespace {

std::vector<uint8_t> to_rgba(const dict::Canvas &c) {
    std::vector<uint8_t> out((size_t)c.width * (size_t)c.height * 4);
    for(int y = 0; y < c.height; ++y) {
        const uint8_t *src = c.pixels + (size_t)y * c.stride;
        uint8_t *dst = out.data() + (size_t)y * c.width * 4;
        for(int x = 0; x < c.width; ++x, src += 4, dst += 4) {
            dst[0] = src[2];  // 画布是 B,G,R,A,PNG 要 R,G,B,A
            dst[1] = src[1];
            dst[2] = src[0];
            dst[3] = src[3];
        }
    }
    return out;
}

struct Shot {
    int scroll = 0;
    dict::Canvas canvas;
    std::vector<uint8_t> buf;
};

void usage() {
    std::fprintf(stderr,
                 "用法: dict_session <词典目录> [词条] [选项]\n"
                 "  --out FILE    PNG 输出(默认 /tmp/dict-session.png)\n"
                 "  --width N     视口宽(默认 1024,默认值同时是正文排版宽度)\n"
                 "  --height N    视口高(默认 768)\n"
                 "  --font N      正文字号 px(默认 24,和设置里的默认值一致)\n"
                 "  --scroll N    画这一屏时的卷动像素(默认 0)\n"
                 "  --sweep       从头卷到尾每屏都画一遍,报耗时\n"
                 "  --zoom N      再按这个字号重排一次,报新的版面高度\n"
                 "  --prefix N    打 N 条以词条首字开头的候选(验搜索那条路)\n");
}

}  // namespace

int main(int argc, char **argv) {
    if(argc < 2) {
        usage();
        return 2;
    }
    std::string dir = argv[1];
    std::string key = "一";
    std::string out = "/tmp/dict-session.png";
    int width = 1024, height = 768, font_px = 24, scroll = 0, zoom = 0, prefix_n = 0;
    bool sweep = false;

    for(int i = 2; i < argc; ++i) {
        const char *a = argv[i];
        auto next = [&]() -> const char * { return i + 1 < argc ? argv[++i] : ""; };
        if(std::strcmp(a, "--out") == 0) out = next();
        else if(std::strcmp(a, "--width") == 0) width = std::atoi(next());
        else if(std::strcmp(a, "--height") == 0) height = std::atoi(next());
        else if(std::strcmp(a, "--font") == 0) font_px = std::atoi(next());
        else if(std::strcmp(a, "--scroll") == 0) scroll = std::atoi(next());
        else if(std::strcmp(a, "--zoom") == 0) zoom = std::atoi(next());
        else if(std::strcmp(a, "--prefix") == 0) prefix_n = std::atoi(next());
        else if(std::strcmp(a, "--sweep") == 0) sweep = true;
        else if(a[0] != '-') key = a;
        else {
            std::fprintf(stderr, "不认识的选项:%s\n", a);
            usage();
            return 2;
        }
    }

    dict::Dictionary d = dict::load_dictionary(dir);
    if(!d.ok()) {
        const std::vector<dict::Dictionary> all = dict::scan_dictionaries(dir);
        if(all.empty()) {
            std::fprintf(stderr, "这不是一个词典目录:%s\n", dir.c_str());
            return 1;
        }
        d = all.front();
    }

    // app 上只有 ~/.fonts,主机再多扫几个系统目录才找得到能兜底的中文字体。
    const std::vector<std::string> font_dirs = {
        home_dir() + "/.fonts",
        "/usr/share/fonts/noto-cjk",
        "/usr/share/fonts/opentype/noto",
        "/usr/share/fonts/truetype/noto",
        "/usr/share/fonts/truetype/dejavu",
        "/usr/share/fonts/TTF",
        "/usr/share/fonts/OTF",
    };
    const std::string fallback = dict::find_fallback_font(font_dirs);
    const std::string extension = dict::find_extension_font(font_dirs);
    std::printf("兜底 %s;扩展区尾 %s\n", fallback.empty() ? "(没有)" : fallback.c_str(),
                extension.empty() ? "(没有)" : extension.c_str());

    dict::Session session;
    const bool ok = session.open(d, fallback, extension, width, height, font_px,
                                 [](const std::string &stage) { std::printf("  … %s\n", stage.c_str()); });
    if(!ok) {
        std::fprintf(stderr, "打不开:%s\n", session.error().c_str());
        return 1;
    }
    std::printf("打开「%s」索引 %.0f ms,内嵌字体 %.0f ms;%zu 条\n", d.name.c_str(),
                session.open_ms(), session.font_ms(), session.entry_count());
    std::printf("  内嵌字体 %zu 支 %.1f MB;默认链 %s\n", session.font_faces(),
                (double)session.font_bytes() / (1024.0 * 1024.0), session.default_family().c_str());

    if(!session.lookup(key)) {
        std::fprintf(stderr, "查不到「%s」。前缀提示:\n", key.c_str());
        for(const std::string &k : session.prefix(key.substr(0, key.size() > 3 ? 3 : key.size()), 10))
            std::fprintf(stderr, "  %s\n", k.c_str());
        return 1;
    }
    std::printf("词条「%s」排版 %.0f ms;版面 %d×%d(视口 %dx%d,字号 %d)\n", session.key().c_str(),
                session.layout_ms(), width, session.doc_height(), width, height, session.font_px());
    std::printf("可卷 %d px\n", session.max_scroll());

    if(prefix_n > 0) {
        std::string head = key.substr(0, key.size() > 3 ? 3 : key.size());
        std::printf("前缀「%s」的前 %d 条:\n", head.c_str(), prefix_n);
        for(const std::string &k : session.prefix(head, (size_t)prefix_n))
            std::printf("  %s\n", k.c_str());
    }

    Shot shot;
    shot.canvas.width = width;
    shot.canvas.height = height;
    shot.canvas.stride = width * 4;
    shot.buf.resize((size_t)shot.canvas.stride * (size_t)height);
    shot.canvas.pixels = shot.buf.data();

    // 一屏一屏地画。滚动最容易出的问题是「画到后面越画越慢」和「卷到底掉东西」,
    // 所以每屏都报一次计数和耗时。
    std::vector<int> offsets;
    if(sweep) {
        const int step = height;
        for(int y = 0; y <= session.max_scroll(); y += step) offsets.push_back(y);
        if(offsets.empty()) offsets.push_back(0);
    } else {
        offsets.push_back(scroll);
    }

    int worst = 0;
    for(size_t i = 0; i < offsets.size(); ++i) {
        dict::canvas_fill(shot.canvas, dict::rgba(255, 255, 255), dict::clip_viewport(shot.canvas));
        const double t0 = (double)clock() / CLOCKS_PER_SEC * 1000.0;
        session.draw(shot.canvas, offsets[i]);
        const double ms = (double)clock() / CLOCKS_PER_SEC * 1000.0 - t0;
        if(ms > worst) worst = (int)ms;
        std::printf("  卷到 %6d:画 %.0f ms,掉字 %zu,缺图 %zu\n", offsets[i], ms,
                    session.missing_glyphs(), session.missing_images());
        if(i + 1 == offsets.size()) {
            const std::vector<uint8_t> rgba = to_rgba(shot.canvas);
            if(stbi_write_png(out.c_str(), width, height, 4, rgba.data(), width * 4) == 0) {
                std::fprintf(stderr, "写不出 PNG:%s\n", out.c_str());
                return 1;
            }
        }
    }
    std::printf("最慢一屏 %d ms → %s\n", worst, out.c_str());

    if(zoom > 0) {
        session.relayout(width, height, zoom);
        std::printf("字号 %d 重排 %.0f ms;版面 %d×(可卷 %d)\n", zoom, session.layout_ms(),
                    session.doc_height(), session.max_scroll());
    }
    return 0;
}
