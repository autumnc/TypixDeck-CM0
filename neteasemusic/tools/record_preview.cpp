// 唱片机的主机预览。不进 app 的构建(src/*.cpp 那个 glob 才收),只在开发机上
// 单独编:
//
//   g++ -std=c++17 -O2 -DLV_CONF_INCLUDE_SIMPLE -I. -Iinclude -Ithird_party/lvgl
//       -o /tmp/record-preview tools/record_preview.cpp src/record.cpp
//   /tmp/record-preview --out /tmp/rest.ppm --rest
//   magick /tmp/rest.ppm /tmp/rest.png
//
// 板上那块屏看不到就不能调程序化画出来的东西,所以这里把 1024×768 假屏幕铺出来,
// 唱片机摆在 draw_home 会摆的位置上,再把标题/副标题/进度条的位置用框标出来 ——
// 主要是看盘面、唱臂、封面圆片的观感,和整体版式站不站得住。

#include "record.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

// 和 ui.cpp 同一套规矩:界面那几个色是从系统主题推出来的,这里照抄一份同样的表,
// 好让预览能按主题出图 —— 这工具本来就不进 app 的构建,抄一份比拖进半边工程省事。
struct PreviewTheme {
    const char *id;
    const char *label;
    uint32_t bg, fg, muted, accent, heading;
};

const PreviewTheme kThemes[] = {
    {"dark", "黑底白字", 0x000000, 0xffffff, 0xaaaaaa, 0xffffff, 0x7fb4ff},
    {"light", "白底黑字", 0xffffff, 0x000000, 0x555555, 0x111111, 0x1f4e79},
    {"contrast", "高对比", 0x000000, 0xffffff, 0xc8c8c8, 0xffffff, 0xffffff},
    {"sepia", "纸质 Sepia", 0xf4ecd8, 0x4a3f35, 0x9c8b70, 0x8a6b3f, 0x6b4a24},
    {"solarized_dark", "Solarized 暗", 0x002b36, 0x839496, 0x586e75, 0x268bd2, 0x2aa198},
    {"solarized_light", "Solarized 亮", 0xfdf6e3, 0x657b83, 0x93a1a1, 0x268bd2, 0x268bd2},
    {"gruvbox_dark", "Gruvbox 暗", 0x282828, 0xebdbb2, 0x928374, 0xfe8019, 0x83a598},
    {"gruvbox_light", "Gruvbox 亮", 0xfbf1c7, 0x3c3836, 0x928374, 0xaf3a03, 0x076678},
    {"nord", "Nord", 0x2e3440, 0xd8dee9, 0x6c7a96, 0x88c0d0, 0x81a1c1},
    {"dracula", "Dracula", 0x282a36, 0xf8f8f2, 0x6272a4, 0xbd93f9, 0xff79c6},
};

uint32_t kBg = 0x101216;
uint32_t kText = 0xe6e8ea;
uint32_t kDim = 0x94a0b0;
uint32_t kRule = 0x39404e;
uint32_t kBarBg = 0x1b1f26;
uint32_t kAccent = 0x7fd4a0;

uint32_t mix(uint32_t a, uint32_t b, float t) {
    auto lerp = [t](uint32_t ca, uint32_t cb) {
        return (uint32_t)((int)(ca & 0xff) + ((int)(cb & 0xff) - (int)(ca & 0xff)) * t + 0.5f);
    };
    return (lerp(a >> 16, b >> 16) << 16) | (lerp((a >> 8) & 0xff, (b >> 8) & 0xff) << 8) |
           lerp(a, b);
}

void apply_theme(const char *id) {
    const PreviewTheme *t = &kThemes[0];
    for(const PreviewTheme &candidate : kThemes)
        if(strcmp(id, candidate.id) == 0) t = &candidate;
    kBg = t->bg;
    kText = t->fg;
    kDim = t->muted;
    kAccent = t->accent;
    kRule = mix(t->bg, t->fg, 0.22f);
    kBarBg = mix(t->bg, t->fg, 0.06f);
    record_set_palette(t->bg, t->accent);
}

struct Canvas {
    int w = 0, h = 0;
    std::vector<uint8_t> px;  // RGB888,内存序 B,G,R —— 和 LVGL 一致
    Canvas(int width, int height) : w(width), h(height), px((size_t)width * height * 3, 0) {}
    uint8_t *at(int x, int y) { return px.data() + ((size_t)y * w + x) * 3; }
    void put(int x, int y, uint32_t col) {
        if(x < 0 || y < 0 || x >= w || y >= h) return;
        uint8_t *p = at(x, y);
        p[0] = col & 0xff;
        p[1] = (col >> 8) & 0xff;
        p[2] = (col >> 16) & 0xff;
    }
    void fill(int x, int y, int rw, int rh, uint32_t col) {
        for(int j = y; j < y + rh; j++)
            for(int i = x; i < x + rw; i++) put(i, j, col);
    }
    void outline(int x, int y, int rw, int rh, uint32_t col) {
        for(int i = x; i < x + rw; i++) {
            put(i, y, col);
            put(i, y + rh - 1, col);
        }
        for(int j = y; j < y + rh; j++) {
            put(x, j, col);
            put(x + rw - 1, j, col);
        }
    }
};

int arg_int(int argc, char **argv, const char *name, int fallback) {
    for(int i = 1; i + 1 < argc; i++)
        if(strcmp(argv[i], name) == 0) return atoi(argv[i + 1]);
    return fallback;
}

const char *arg_str(int argc, char **argv, const char *name) {
    for(int i = 1; i + 1 < argc; i++)
        if(strcmp(argv[i], name) == 0) return argv[i + 1];
    return nullptr;
}

bool flag(int argc, char **argv, const char *name) {
    for(int i = 1; i < argc; i++)
        if(strcmp(argv[i], name) == 0) return true;
    return false;
}

// 读一张 P6 PPM。封面在主机上只有这一个来源(板上那份是 cover.cpp 解出来的),
// 想拿真图试就先用 convert 转一下:
//   convert cover.jpg -resize 768x768^ -gravity center -extent 768x768 cover.ppm
bool load_ppm(const char *path, std::vector<uint8_t> &out, int &side) {
    FILE *f = fopen(path, "rb");
    if(f == nullptr) return false;
    char magic[3] = {0};
    int w = 0, h = 0, maxval = 0;
    if(fscanf(f, "%2s", magic) != 1 || strcmp(magic, "P6") != 0) {
        fclose(f);
        return false;
    }
    // 跳过注释和空白,读到三个数。
    auto next_int = [&f](int &value) {
        int c = 0;
        for(;;) {
            c = fgetc(f);
            if(c == '#') {
                while(c != '\n' && c != EOF) c = fgetc(f);
                continue;
            }
            if(c == EOF) return false;
            if(c != ' ' && c != '\t' && c != '\n' && c != '\r') break;
        }
        ungetc(c, f);
        return fscanf(f, "%d", &value) == 1;
    };
    if(!next_int(w) || !next_int(h) || !next_int(maxval) || w <= 0 || h <= 0) {
        fclose(f);
        return false;
    }
    fgetc(f);  // 头部最后一个空白
    std::vector<uint8_t> rgb((size_t)w * h * 3);
    if(fread(rgb.data(), 1, rgb.size(), f) != rgb.size()) {
        fclose(f);
        return false;
    }
    fclose(f);
    // PPM 是 R,G,B,LVGL 这块缓冲是 B,G,R。
    out.assign(rgb.size(), 0);
    for(size_t i = 0; i < rgb.size(); i += 3) {
        out[i + 0] = rgb[i + 2];
        out[i + 1] = rgb[i + 1];
        out[i + 2] = rgb[i + 0];
    }
    side = w == h ? w : 0;
    return side > 0;
}

// 没有真图时自己造一张:八个色扇 + 一圈刻度 + 外环 —— 专门用来验「圆遮罩对不对」
// 和「转起来有没有重影」,比一张真实封面看得清楚。
std::vector<uint8_t> synthetic_cover(int side) {    std::vector<uint8_t> px((size_t)side * side * 3, 0);
    const float c = side * 0.5f;
    for(int y = 0; y < side; y++) {
        for(int x = 0; x < side; x++) {
            const float dx = x + 0.5f - c, dy = y + 0.5f - c;
            const float d = sqrtf(dx * dx + dy * dy) / c;
            float ang = atan2f(dy, dx) + 3.14159265f;
            const int wedge = (int)(ang / (2 * 3.14159265f) * 8) % 8;
            const uint32_t palette[8] = {0xd94f4f, 0xd98a4f, 0xd9cf4f, 0x66b34f,
                                         0x4fa8b3, 0x4f63b3, 0x8e4fb3, 0xb34f88};
            uint32_t col = palette[wedge];
            if(d > 0.86f) col = 0xf0f2f5;
            if(d > 0.93f) col = 0x1a1d22;
            const int tick = (int)(ang / (2 * 3.14159265f) * 24 + 0.5f);
            if(d > 0.55f && d < 0.72f && tick % 3 == 0 && fabsf(d - 0.635f) < 0.02f)
                col = 0x15181c;
            if(d < 0.22f) col = 0xf0f2f5;
            uint8_t *p = &px[((size_t)y * side + x) * 3];
            p[0] = col & 0xff;
            p[1] = (col >> 8) & 0xff;
            p[2] = (col >> 16) & 0xff;
        }
    }
    return px;
}

// 首页那颗心。方程和超采样跟 cover.cpp 的 cover_heart 一模一样,搬过来只是为了让
// 预览里看得见「歌名一条杠 + 右端一颗心」的配重有没有站住。
void draw_heart(Canvas &canvas, int x0, int y0, int size, uint32_t color) {
    constexpr int kSub = 4;
    for(int y = 0; y < size; y++) {
        for(int x = 0; x < size; x++) {
            int hits = 0;
            for(int sy = 0; sy < kSub; sy++) {
                const float v = (y + (sy + 0.5f) / kSub) / size;
                const float fy = 1.27f - v * 2.29f;
                for(int sx = 0; sx < kSub; sx++) {
                    const float u = (x + (sx + 0.5f) / kSub) / size;
                    const float fx = (u - 0.5f) * 2.28f;
                    const float a = fx * fx + fy * fy - 1.0f;
                    if(a * a * a - fx * fx * fy * fy * fy <= 0) hits++;
                }
            }
            const float cov = (float)hits / (kSub * kSub);
            const uint32_t r = (uint32_t)(((color >> 16) & 0xff) * cov + ((kBg >> 16) & 0xff) * (1 - cov));
            const uint32_t g = (uint32_t)(((color >> 8) & 0xff) * cov + ((kBg >> 8) & 0xff) * (1 - cov));
            const uint32_t b = (uint32_t)((color & 0xff) * cov + (kBg & 0xff) * (1 - cov));
            canvas.put(x0 + x, y0 + y, (r << 16) | (g << 8) | b);
        }
    }
}

}  // namespace

int main(int argc, char **argv) {
    const int screen_w = arg_int(argc, argv, "--screen-w", 1024);
    const int screen_h = arg_int(argc, argv, "--screen-h", 768);
    const char *out = arg_str(argc, argv, "--out");
    const bool on_disc = flag(argc, argv, "--play");
    const bool sim = !flag(argc, argv, "--bare");
    // 主题先定,后面铺底色/画信息块/烘唱盘底图都按它来。
    const char *theme = arg_str(argc, argv, "--theme");
    apply_theme(theme != nullptr ? theme : "dark");

    // 和 draw_home 同一套数:字号 34 时 FreeType 的正文行高 ≈ 44、标题行高 ≈ 54。
    const int line_h = arg_int(argc, argv, "--line", 44);
    const int title_line = arg_int(argc, argv, "--title-line", 54);
    const int mx = 16;
    const int head_y = 6;
    const int head_rule = head_y + title_line + 7;
    const int body_y = head_rule + 8;
    const int foot_y = screen_h - line_h - 14;
    const int foot_rule = foot_y - 8;

    // 下方信息块:歌名(右端一颗心)+ 歌手·专辑 + 左时间/进度条/右时间。
    const int info_h = title_line + 6 + line_h + 20 + line_h;
    const int info_bottom = foot_rule - 10;
    const int info_top = info_bottom - info_h;
    const int record_y = body_y;
    const int record_h = info_top - 14 - body_y;
    const int record_x = mx;
    const int record_w = screen_w - mx * 2;

    Canvas canvas(screen_w, screen_h);
    canvas.fill(0, 0, screen_w, screen_h, kBg);

    record_layout(record_x, record_y, record_w, record_h);

    std::vector<uint8_t> cover;
    int cover_side = 0;
    const char *cover_path = arg_str(argc, argv, "--cover");
    if(cover_path != nullptr) {
        if(!load_ppm(cover_path, cover, cover_side)) {
            fprintf(stderr, "封面读不了: %s(要是 768×768 的 P6 PPM)\n", cover_path);
            return 1;
        }
    } else {
        cover_side = 768;
        cover = synthetic_cover(cover_side);
    }
    if(!flag(argc, argv, "--nocover")) record_set_cover(cover, cover_side);

    // 把姿态推到指定位置。dt 走 120ms 一档,几十次足够让缓动收敛;播放档盘一直在
    // 转,顺便让封面转过小半圈,好看的出来圆遮罩和采样对不对。
    uint32_t now = 1000;
    const ArmPose pose = on_disc ? ArmPose::Play : ArmPose::Rest;
    for(int i = 0; i < 80; i++) {
        now += 120;
        record_advance(now, pose);
    }

    const lv_image_dsc_t *image = record_image();
    if(image == nullptr) {
        fprintf(stderr, "record_image() 是空的 —— 框给得太小?\n");
        return 1;
    }
    const int rx = record_image_x(), ry = record_image_y();
    const int rw = record_image_w(), rh = record_image_h();
    for(int y = 0; y < rh; y++) {
        for(int x = 0; x < rw; x++) {
            const int sx = rx + x, sy = ry + y;
            if(sx < 0 || sy < 0 || sx >= screen_w || sy >= screen_h) continue;
            memcpy(canvas.at(sx, sy), image->data + ((size_t)y * rw + x) * 3, 3);
        }
    }

    if(sim) {
        // 顶栏那条分隔线、底栏、以及信息块里三行的位置,都用框标出来。
        canvas.fill(mx, head_rule, screen_w - mx * 2, 2, kRule);
        canvas.fill(mx, foot_rule, screen_w - mx * 2, 2, kRule);
        canvas.outline(mx, info_top, screen_w - mx * 2 - 1, info_h - 1, 0x252b34);
        canvas.outline(mx, info_top, screen_w - mx * 2 - 1, title_line - 1, 0x252b34);
        canvas.outline(mx, info_top + title_line + 6, screen_w - mx * 2 - 1, line_h - 1,
                       0x252b34);

        // 第一行:左边一条杠代表歌名(真实宽度随歌名变,这里按 --title-w 估),
        // 右端那颗心 —— 要看的就是这两头的配重。
        const int name_w = arg_int(argc, argv, "--title-w", 300);
        canvas.fill(mx, info_top + title_line / 2 - 6, name_w, 12, kText);
        draw_heart(canvas, screen_w - mx - line_h, info_top + (title_line - line_h) / 2, line_h,
                   0xff6b81);

        // 第三行:左时间 + 进度条 + 右时间。条子两头各让出一个时间的宽度。
        const int line3_y = info_top + title_line + 6 + line_h + 20;
        const int time_px = 80;
        const int inset = 14;
        const int bar_x = mx + time_px + inset;
        const int bar_w = screen_w - mx * 2 - (time_px + inset) * 2;
        const int bar_y = line3_y + (line_h - 6) / 2;
        canvas.fill(bar_x, bar_y, bar_w, 6, kBarBg);
        canvas.fill(bar_x, bar_y, bar_w / 3, 6, kAccent);
        canvas.fill(bar_x + bar_w / 3 - 7, bar_y + 3 - 7, 14, 14, kAccent);
        canvas.fill(mx, line3_y + line_h / 2 - 6, 60, 12, kText);
        canvas.fill(screen_w - mx - 60, line3_y + line_h / 2 - 6, 60, 12, kDim);
    }

    if(out == nullptr) {
        fprintf(stderr, "用法: --out <file.ppm> [--play|--rest] [--cover x.ppm] "
                        "[--theme <id>] [--bare]\n");
        return 1;
    }
    FILE *f = fopen(out, "wb");
    if(f == nullptr) {
        perror(out);
        return 1;
    }
    fprintf(f, "P6\n%d %d\n255\n", screen_w, screen_h);
    // 缓冲里是 B,G,R,写出去要换成 R,G,B。
    std::vector<uint8_t> row((size_t)screen_w * 3);
    for(int y = 0; y < screen_h; y++) {
        const uint8_t *src = canvas.px.data() + (size_t)y * screen_w * 3;
        for(int x = 0; x < screen_w; x++) {
            row[x * 3 + 0] = src[x * 3 + 2];
            row[x * 3 + 1] = src[x * 3 + 1];
            row[x * 3 + 2] = src[x * 3 + 0];
        }
        fwrite(row.data(), 1, row.size(), f);
    }
    fclose(f);

    printf("画布 %dx%d @ (%d,%d)  唱盘半径 %.1fpx  盘心圆标半径 %.1fpx\n", rw, rh, rx, ry,
           rw * 1.0f / 2.4931f, rw * 1.0f / 2.4931f * 0.62f);
    printf("信息块 y %d..%d  唱片框 y %d..%d\n", info_top, info_bottom, record_y,
           record_y + record_h);
    return 0;
}
