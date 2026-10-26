#include "record.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace {

// ── 配色 ─────────────────────────────────────────────────────────────────────

// 唱盘这套颜色是**固定**的,不跟主题:换成亮色主题也还是同一块黑胶盘,主题只改
// 画布底色(唱盘就落在那块底色上)和针尖那一点 accent。
//
// 代价是亮底上唱臂会有点糊 —— 臂是浅灰的,停止/暂停时甩到盘外落到浅色底上就快
// 看不见了。这是用户拍板要的取舍(见 2026-09-25 那次改动),别顺手又改回「浅色
// 主题配银白盘」那套。
constexpr uint32_t kPlatter = 0x07080b;   // 唱盘外沿
constexpr uint32_t kVinyl = 0x15181e;     // 盘面
constexpr uint32_t kGroove = 0x3d4756;    // 纹路(靠很低的强度混,只是隐约一层)
constexpr uint32_t kSheen = 0x93a1b8;     // 盘面那道弧光
constexpr uint32_t kLabelRing = 0x4a5261;  // 盘心圆标外面那圈边
constexpr uint32_t kLabelBg = 0x171b21;
constexpr uint32_t kLabelInk = 0x2f3743;

constexpr uint32_t kArm = 0xc2cad6;
constexpr uint32_t kArmEdge = 0x555d69;
constexpr uint32_t kHead = 0x99a2b0;
constexpr uint32_t kHub = 0xd9dfe8;
constexpr uint32_t kWeight = 0x646c79;

uint32_t g_bg = 0x101216;      // 画布底色 = 当前主题的 bg
uint32_t g_stylus = 0x7fd4a0;  // 针尖 = 当前主题的 accent:一眼看得出落在哪

// ── 几何(归一化,唱盘半径 = 1,y 向下)────────────────────────────────────

constexpr float kLabelR = 0.62f;      // 圆标半径 —— 封面就画在这个圆里
constexpr float kLabelRim = 0.016f;   // 圆标外那圈边的宽度
// 弧光的方位角:光从左上来,和顶栏那条分隔线的方向一致。
constexpr float kSheenDir = -2.356f;  // -135°

// 唱臂支点在盘的右上方,臂朝左下伸出去够到盘面。
constexpr float kHubX = 1.28f;
constexpr float kHubY = -0.72f;
constexpr float kHubR = 0.085f;
constexpr float kArmLen = 1.30f;      // 支点 → 针尖
constexpr float kArmHalfW = 0.035f;
constexpr float kHeadLen = 0.20f;     // 唱头(靠针尖那段加宽的部分)
constexpr float kHeadHalfW = 0.062f;
constexpr float kWeightOff = 0.13f;   // 配重挂在支点另一侧
constexpr float kWeightR = 0.092f;
constexpr float kStylusR = 0.022f;

// 针尖的三个落位,都是屏幕系里量的(atan2(dy,dx),y 向下)。往外一收(角度趋近
// 90°,也就是正下方),针尖就沿着盘面往外荡:播放时到半径 0.72(盘面上),暂停时
// 到 1.12(刚出盘沿),停下时到 1.30(收回歇位)。盘沿在 1.035,所以「在盘上」和
// 「在盘外」一眼就分得出来,不用画什么提示;暂停那一档只探出盘沿一点点,和歇位
// 也拉得开。
constexpr float kAnglePlay = 121.4f;
constexpr float kAngleCue = 103.4f;
constexpr float kAngleRest = 95.0f;

// ── 动画 ─────────────────────────────────────────────────────────────────────

constexpr float kSpinDegPerSec = 24.0f;   // 15 秒一圈。别按真唱机那个 33⅓ 转来
                                          // —— 3 秒不到就一圈,在这块屏上是糊的
constexpr float kArmDegPerSec = 40.0f;    // 26° 的行程走 0.65 秒左右
constexpr uint32_t kFrameMs = 66;         // ≈15fps,再快这块板子只是白烧电
constexpr float kDeg = 3.14159265358979f / 180.0f;

// ── 状态 ─────────────────────────────────────────────────────────────────────

float g_r = 0;                        // 唱盘半径占多少像素
float g_nx0 = 0;                      // 画布左上角在归一化坐标里的位置
float g_ny0 = 0;
int g_canvas_w = 0;
int g_canvas_h = 0;
int g_pos_x = 0;
int g_pos_y = 0;

std::vector<uint8_t> g_base;   // 静态底图:底色 + 唱盘 + 纹路 + 弧光 + 圆标
std::vector<uint8_t> g_frame;  // 每帧发出去的那块 = 底图 + 封面圆片 + 唱臂
lv_image_dsc_t g_dsc;

// 封面。src 是 cover.cpp 解好的原尺寸,small 是「圆标直径」那么大的一份缓存 ——
// 每帧要从它上面带旋转地采样,不先缩一次的话是拿几十个源像素去凑一个目标像素,
// 转起来会闪。缩放在 layout / set_cover 之后懒做一次。
std::vector<uint8_t> g_cover_src;
int g_cover_src_side = 0;
std::vector<uint8_t> g_cover_small;
int g_cover_d = 0;
bool g_cover_ready = false;

float g_arm_deg = kAngleRest;
float g_spin_deg = 0;
uint32_t g_last_ms = 0;
uint32_t g_frame_ms = 0;
bool g_pose_dirty = true;  // 底图或封面变过 → 至少得重画一帧

// ── 小工具 ───────────────────────────────────────────────────────────────────

inline float to_px_x(float nx) { return (nx - g_nx0) * g_r; }
inline float to_px_y(float ny) { return (ny - g_ny0) * g_r; }
inline float to_norm_x(int px) { return g_nx0 + (px + 0.5f) / g_r; }
inline float to_norm_y(int py) { return g_ny0 + (py + 0.5f) / g_r; }

inline float clamp01(float v) { return v < 0 ? 0 : (v > 1 ? 1 : v); }
inline uint8_t to_u8(float v) { return (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v)); }

// 圆内覆盖率。半径 r、像素中心到圆心 d,边缘按 1 个像素抗锯齿 —— 距离一律用
// 像素量,所以别忘了乘 R。
inline float disc_cov(float d, float r) { return clamp01((r - d) * g_r + 0.5f); }

inline uint8_t *at(int x, int y) {
    return g_frame.data() + ((size_t)y * g_canvas_w + x) * 3;
}

// col 是 0xRRGGBB,缓冲里是 B,G,R。
inline void blend(uint8_t *p, uint32_t col, float cov) {
    if(cov <= 0) return;
    const float r = (col >> 16) & 0xff, g = (col >> 8) & 0xff, b = col & 0xff;
    p[0] = to_u8(p[0] + (b - p[0]) * cov);
    p[1] = to_u8(p[1] + (g - p[1]) * cov);
    p[2] = to_u8(p[2] + (r - p[2]) * cov);
}

inline void blend_at(int x, int y, uint32_t col, float cov) { blend(at(x, y), col, cov); }

// 取一点边界的裁剪,所有画图的地方都用它兜住越界。
inline int clamp_int(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }

void fill_circle(float cx, float cy, float radius, uint32_t col) {
    const int x0 = std::max(0, (int)floorf(cx - radius - 1));
    const int x1 = std::min(g_canvas_w - 1, (int)ceilf(cx + radius + 1));
    const int y0 = std::max(0, (int)floorf(cy - radius - 1));
    const int y1 = std::min(g_canvas_h - 1, (int)ceilf(cy + radius + 1));
    for(int y = y0; y <= y1; y++) {
        for(int x = x0; x <= x1; x++) {
            const float dx = x + 0.5f - cx, dy = y + 0.5f - cy;
            const float cov = clamp01(radius - sqrtf(dx * dx + dy * dy) + 0.5f);
            if(cov > 0) blend_at(x, y, col, cov);
        }
    }
}

// 点到线段的距离。唱臂是一段有厚度的杆,按「到中轴线的距离 < 半宽」填。
float seg_dist(float px, float py, float ax, float ay, float bx, float by) {
    const float vx = bx - ax, vy = by - ay;
    const float len2 = vx * vx + vy * vy;
    float t = len2 > 0 ? ((px - ax) * vx + (py - ay) * vy) / len2 : 0;
    t = t < 0 ? 0 : (t > 1 ? 1 : t);
    const float dx = px - (ax + t * vx), dy = py - (ay + t * vy);
    return sqrtf(dx * dx + dy * dy);
}

void draw_capsule(float ax, float ay, float bx, float by, float half_w, uint32_t col) {
    const float reach = half_w + 1;
    const int x0 = std::max(0, (int)floorf(std::min(ax, bx) - reach));
    const int x1 = std::min(g_canvas_w - 1, (int)ceilf(std::max(ax, bx) + reach));
    const int y0 = std::max(0, (int)floorf(std::min(ay, by) - reach));
    const int y1 = std::min(g_canvas_h - 1, (int)ceilf(std::max(ay, by) + reach));
    for(int y = y0; y <= y1; y++) {
        for(int x = x0; x <= x1; x++) {
            const float d = seg_dist(x + 0.5f, y + 0.5f, ax, ay, bx, by);
            const float cov = clamp01(half_w - d + 0.5f);
            if(cov > 0) blend_at(x, y, col, cov);
        }
    }
}

void bind_dsc() {
    g_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    g_dsc.header.cf = LV_COLOR_FORMAT_RGB888;
    g_dsc.header.w = (uint32_t)g_canvas_w;
    g_dsc.header.h = (uint32_t)g_canvas_h;
    g_dsc.header.stride = (uint32_t)(g_canvas_w * 3);
    g_dsc.data_size = (uint32_t)g_frame.size();
    g_dsc.data = g_frame.data();
    g_dsc.reserved = nullptr;
}

// ── 静态底图 ─────────────────────────────────────────────────────────────────

// 唱盘 + 纹路 + 弧光 + 圆标。换尺寸或换封面都不用重算这一块,所以能烘就烘。
void build_base() {
    const size_t count = (size_t)g_canvas_w * g_canvas_h;
    g_base.assign(count * 3, 0);
    const uint8_t br = (g_bg >> 16) & 0xff;
    const uint8_t bg = (g_bg >> 8) & 0xff;
    const uint8_t bb = g_bg & 0xff;
    for(size_t i = 0; i < count; i++) {
        g_base[i * 3 + 0] = bb;
        g_base[i * 3 + 1] = bg;
        g_base[i * 3 + 2] = br;
    }

    const float cx = to_px_x(0);
    const float cy = to_px_y(0);
    const int x0 = std::max(0, (int)floorf(cx - 1.05f * g_r - 2));
    const int x1 = std::min(g_canvas_w - 1, (int)ceilf(cx + 1.05f * g_r + 2));
    const int y0 = std::max(0, (int)floorf(cy - 1.05f * g_r - 2));
    const int y1 = std::min(g_canvas_h - 1, (int)ceilf(cy + 1.05f * g_r + 2));

    const float vr0 = (kVinyl >> 16) & 0xff, vg0 = (kVinyl >> 8) & 0xff, vb0 = kVinyl & 0xff;
    const float sr = (kSheen >> 16) & 0xff, sg = (kSheen >> 8) & 0xff, sb = kSheen & 0xff;
    const float gr = (kGroove >> 16) & 0xff, gg = (kGroove >> 8) & 0xff, gb = kGroove & 0xff;

    for(int y = y0; y <= y1; y++) {
        for(int x = x0; x <= x1; x++) {
            const float nx = to_norm_x(x), ny = to_norm_y(y);
            const float d = sqrtf(nx * nx + ny * ny);
            if(d > 1.045f) continue;
            uint8_t *p = g_base.data() + ((size_t)y * g_canvas_w + x) * 3;

            // 弧光:两道对称的亮瓣(光从左上来,盘面对称地反两次)。用 1.5 次方
            // 收一下,瓣的边缘才不至于硬;盘沿以内再收口,免得高光糊到边上把
            // 盘子的轮廓吃掉。
            const float ang = atan2f(ny, nx);
            const float lobe = cosf(2.0f * (ang - kSheenDir));
            const float lit = lobe > 0 ? powf(lobe, 1.5f) : 0;
            const float fade = 1.0f - powf(d, 8.0f);
            const float gain = lit * fade * 0.40f;
            float cr = vr0 + (sr - vr0) * gain;
            float cg = vg0 + (sg - vg0) * gain;
            float cb = vb0 + (sb - vb0) * gain;

            // 纹路:圆标以外一圈圈同心细线,只在有光的那半边看得见 —— 没光的地方
            // 纹路本来也照不出来。
            const float band = d - kLabelR - 0.035f;
            if(band > 0) {
                const float phase = band / 0.042f;
                const float frac = phase - floorf(phase);
                const float line = 1.0f - std::min(1.0f, fabsf(frac - 0.5f) / 0.20f);
                if(line > 0) {
                    const float amt = line * (0.22f + 0.78f * lit) * 0.30f;
                    cr += (gr - cr) * amt;
                    cg += (gg - cg) * amt;
                    cb += (gb - cb) * amt;
                }
            }

            const float vinyl_cov = disc_cov(d, 1.0f);
            blend(p, kPlatter, disc_cov(d, 1.035f));
            if(vinyl_cov > 0) {
                p[0] = to_u8(p[0] + (cb - p[0]) * vinyl_cov);
                p[1] = to_u8(p[1] + (cg - p[1]) * vinyl_cov);
                p[2] = to_u8(p[2] + (cr - p[2]) * vinyl_cov);
            }

            // 盘心圆标:一圈亮边 + 一块深底。有封面时这块会被封面圆片盖住,所以
            // 里面那点装饰只在「没封面」时看得见 —— 空着也不至于像个窟窿。
            const float rim_outer = disc_cov(d, kLabelR + kLabelRim);
            const float inner = disc_cov(d, kLabelR);
            if(rim_outer - inner > 0) blend(p, kLabelRing, rim_outer - inner);
            if(inner > 0) {
                blend(p, kLabelBg, inner);
                const float ink = clamp01((0.004f - fabsf(d - kLabelR * 0.62f)) * g_r + 0.5f);
                if(ink > 0) blend(p, kLabelInk, ink * inner);
            }
        }
    }
}

// ── 封面圆片 ─────────────────────────────────────────────────────────────────

// 把 cover.cpp 给的原尺寸封面缩到「圆标直径」那么大。之后再采样就不会一帧里
// 跨十几个源像素,转起来才不闪。只在尺寸或封面变过之后做一次。
bool prepare_cover() {
    g_cover_ready = false;
    if(g_cover_src_side <= 0 || g_cover_src.empty() || g_r <= 0) return false;

    const int cd = std::max(2, (int)ceilf(kLabelR * g_r * 2.0f));
    g_cover_small.assign((size_t)cd * cd * 3, 0);
    const int side = g_cover_src_side;
    for(int y = 0; y < cd; y++) {
        const int sy0 = (int)((int64_t)y * side / cd);
        int sy1 = (int)((int64_t)(y + 1) * side / cd);
        if(sy1 <= sy0) sy1 = sy0 + 1;
        for(int x = 0; x < cd; x++) {
            const int sx0 = (int)((int64_t)x * side / cd);
            int sx1 = (int)((int64_t)(x + 1) * side / cd);
            if(sx1 <= sx0) sx1 = sx0 + 1;
            uint32_t rr = 0, gg = 0, bb = 0, n = 0;
            for(int v = sy0; v < sy1; v++) {
                const uint8_t *row = &g_cover_src[((size_t)v * side + sx0) * 3];
                for(int u = sx0; u < sx1; u++) {
                    bb += row[0];
                    gg += row[1];
                    rr += row[2];
                    row += 3;
                    n++;
                }
            }
            uint8_t *q = &g_cover_small[((size_t)y * cd + x) * 3];
            q[0] = (uint8_t)(bb / n);
            q[1] = (uint8_t)(gg / n);
            q[2] = (uint8_t)(rr / n);
        }
    }
    g_cover_d = cd;
    g_cover_ready = true;
    return true;
}

void draw_cover_disc() {
    if(!g_cover_ready) return;
    const float radius = kLabelR * g_r;
    if(radius < 2) return;
    const float cx = to_px_x(0);
    const float cy = to_px_y(0);
    const int cd = g_cover_d;
    const float cs = cosf(g_spin_deg * kDeg);
    const float sn = sinf(g_spin_deg * kDeg);

    const int x0 = std::max(0, (int)floorf(cx - radius - 1));
    const int x1 = std::min(g_canvas_w - 1, (int)ceilf(cx + radius + 1));
    const int y0 = std::max(0, (int)floorf(cy - radius - 1));
    const int y1 = std::min(g_canvas_h - 1, (int)ceilf(cy + radius + 1));

    for(int y = y0; y <= y1; y++) {
        for(int x = x0; x <= x1; x++) {
            const float dx = x + 0.5f - cx, dy = y + 0.5f - cy;
            const float dist = sqrtf(dx * dx + dy * dy);
            if(dist > radius + 1) continue;
            const float cov = clamp01(radius - dist + 0.5f);
            if(cov <= 0) continue;

            // 反向旋转 -spin 求源点。旋转不改变到圆心的距离,所以采样点永远落在
            // 圆里 —— 源图那张方的四个角压根不会被碰到。
            const float sx = dx * cs + dy * sn;
            const float sy = -dx * sn + dy * cs;
            const float u = sx + cd * 0.5f - 0.5f;
            const float v = sy + cd * 0.5f - 0.5f;

            const int iu = (int)floorf(u), iv = (int)floorf(v);
            const float fu = u - iu, fv = v - iv;
            const int u0 = clamp_int(iu, 0, cd - 1), u1 = clamp_int(iu + 1, 0, cd - 1);
            const int v0 = clamp_int(iv, 0, cd - 1), v1 = clamp_int(iv + 1, 0, cd - 1);
            const uint8_t *p00 = &g_cover_small[((size_t)v0 * cd + u0) * 3];
            const uint8_t *p10 = &g_cover_small[((size_t)v0 * cd + u1) * 3];
            const uint8_t *p01 = &g_cover_small[((size_t)v1 * cd + u0) * 3];
            const uint8_t *p11 = &g_cover_small[((size_t)v1 * cd + u1) * 3];
            const float w00 = (1 - fu) * (1 - fv), w10 = fu * (1 - fv);
            const float w01 = (1 - fu) * fv, w11 = fu * fv;

            uint8_t *q = at(x, y);
            for(int c = 0; c < 3; c++) {
                const float s = p00[c] * w00 + p10[c] * w10 + p01[c] * w01 + p11[c] * w11;
                q[c] = to_u8(q[c] + (s - q[c]) * cov);
            }
        }
    }
}

// ── 唱臂 ─────────────────────────────────────────────────────────────────────

void draw_arm() {
    const float a = g_arm_deg * kDeg;
    const float c = cosf(a), s = sinf(a);
    const float hx = to_px_x(kHubX), hy = to_px_y(kHubY);
    const float tip_x = hx + kArmLen * c * g_r, tip_y = hy + kArmLen * s * g_r;
    const float weight_x = hx - kWeightOff * c * g_r, weight_y = hy - kWeightOff * s * g_r;
    const float head_x = tip_x - kHeadLen * c * g_r, head_y = tip_y - kHeadLen * s * g_r;

    fill_circle(weight_x, weight_y, kWeightR * g_r, kWeight);
    draw_capsule(hx, hy, tip_x, tip_y, kArmHalfW * g_r + 1.0f, kArmEdge);
    draw_capsule(hx, hy, tip_x, tip_y, kArmHalfW * g_r, kArm);
    draw_capsule(head_x, head_y, tip_x + 0.03f * c * g_r, tip_y + 0.03f * s * g_r,
                 kHeadHalfW * g_r, kHead);
    fill_circle(hx, hy, kHubR * g_r, kHub);
    fill_circle(tip_x, tip_y, kStylusR * g_r, g_stylus);
}

void composite() {
    if(g_frame.empty()) return;
    std::memcpy(g_frame.data(), g_base.data(), g_frame.size());
    draw_cover_disc();
    draw_arm();
}

// 内容(唱盘 + 唱臂在三个位姿上的所有零件)的归一化包围盒。
struct Bounds {
    float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
};

void extend(Bounds &b, float cx, float cy, float r) {
    b.x0 = std::min(b.x0, cx - r);
    b.y0 = std::min(b.y0, cy - r);
    b.x1 = std::max(b.x1, cx + r);
    b.y1 = std::max(b.y1, cy + r);
}

Bounds content_bounds() {
    Bounds b;
    extend(b, 0, 0, 1.035f);
    extend(b, kHubX, kHubY, kHubR);
    // 中间那一档(暂停)的针尖落在另外两个之间,扩不出边界,列在这里只是别漏了
    // 以后再调角度时忘了它。
    const float angles[3] = {kAnglePlay, kAngleCue, kAngleRest};
    for(float deg : angles) {
        const float c = cosf(deg * kDeg), s = sinf(deg * kDeg);
        extend(b, kHubX + kArmLen * c, kHubY + kArmLen * s, kStylusR);
        extend(b, kHubX + kArmLen * c, kHubY + kArmLen * s, kHeadHalfW);
        extend(b, kHubX - kWeightOff * c, kHubY - kWeightOff * s, kWeightR);
    }
    return b;
}

}  // namespace

void record_layout(int x, int y, int w, int h) {
    const Bounds b = content_bounds();
    const float span_x = b.x1 - b.x0, span_y = b.y1 - b.y0;

    int canvas_w = 0, canvas_h = 0;
    float radius = 0;
    if(w > 8 && h > 8) {
        radius = std::min(w / span_x, h / span_y);
        canvas_w = (int)ceilf(span_x * radius) + 1;
        canvas_h = (int)ceilf(span_y * radius) + 1;
    }
    g_pos_x = x + (w - canvas_w) / 2;
    g_pos_y = y + (h - canvas_h) / 2;

    if(canvas_w == g_canvas_w && canvas_h == g_canvas_h && fabsf(radius - g_r) < 0.001f)
        return;
    g_r = radius;
    g_nx0 = b.x0;
    g_ny0 = b.y0;
    g_canvas_w = canvas_w;
    g_canvas_h = canvas_h;
    if(canvas_w <= 0 || canvas_h <= 0) {
        g_frame.clear();
        g_base.clear();
        g_cover_ready = false;
        return;
    }
    g_frame.assign((size_t)canvas_w * canvas_h * 3, 0);
    bind_dsc();
    build_base();
    g_cover_ready = false;  // 圆标跟着 R 变了,封面得按新尺寸重缩
    g_pose_dirty = true;
}

const lv_image_dsc_t *record_image() {
    if(g_frame.empty() || g_canvas_w <= 0) return nullptr;
    return &g_dsc;
}

int record_image_x() { return g_pos_x; }
int record_image_y() { return g_pos_y; }
int record_image_w() { return g_canvas_w; }
int record_image_h() { return g_canvas_h; }

void record_set_palette(uint32_t bg, uint32_t accent) {
    if(g_bg == bg && g_stylus == accent) return;
    g_bg = bg;
    g_stylus = accent;
    // 画布已经建好了就地重烘一张底图,不用等下一帧 —— 换主题是按下就看的。
    if(!g_frame.empty() && g_canvas_w > 0) {
        build_base();
        composite();
        g_pose_dirty = false;
    }
}

void record_set_cover(const std::vector<uint8_t> &rgb, int side) {
    if(side <= 0 || rgb.size() < (size_t)side * side * 3) {
        record_clear_cover();
        return;
    }
    g_cover_src = rgb;
    g_cover_src_side = side;
    g_cover_ready = false;
    g_pose_dirty = true;
}

void record_clear_cover() {
    g_cover_src.clear();
    g_cover_src_side = 0;
    g_cover_ready = false;
    g_cover_d = 0;
    g_pose_dirty = true;
}

bool record_has_cover() { return g_cover_src_side > 0; }

bool record_advance(uint32_t now_ms, ArmPose pose) {
    if(g_frame.empty()) return false;

    const float dt =
        g_last_ms == 0 ? 0 : std::min(0.25f, (now_ms - g_last_ms) / 1000.0f);
    g_last_ms = now_ms;

    bool moved = false;
    if(pose == ArmPose::Play) {
        g_spin_deg += kSpinDegPerSec * dt;
        if(g_spin_deg >= 360) g_spin_deg -= 360;
        moved = true;
    }
    const float target = pose == ArmPose::Play  ? kAnglePlay
                         : pose == ArmPose::Cue ? kAngleCue
                                                : kAngleRest;
    const float diff = target - g_arm_deg;
    if(fabsf(diff) > 0.05f) {
        // 先快后慢:离得远就按最大角速度走,快到位了收着走,免得在终点上弹一下。
        float step = kArmDegPerSec * dt;
        step *= std::max(0.18f, std::min(1.0f, fabsf(diff) / 6.0f));
        g_arm_deg += diff > 0 ? std::min(step, fabsf(diff)) : -std::min(step, fabsf(diff));
        moved = true;
    } else {
        g_arm_deg = target;
    }

    if(!g_pose_dirty && (!moved || now_ms - g_frame_ms < kFrameMs)) return false;
    if(g_pose_dirty && !g_cover_ready && record_has_cover()) prepare_cover();
    composite();
    g_frame_ms = now_ms;
    g_pose_dirty = false;
    return true;
}
