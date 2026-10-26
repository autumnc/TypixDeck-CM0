// 从上游 streamplayer/tests/subtitle_test.cpp 移植。**删掉了原文件里那块
// VideoLayout 合成断言** —— 那是 C1Max 的 340x800 自有 fb 合成层,本工程整条丢掉,
// 换成了 video_layer(1024x768 + LVGL 叠层),它的放置断言在 video_layer_test 里测。
#include "subtitles.h"

#include <cassert>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <vector>

static void word(std::string &s, unsigned n) { s += char(n >> 8); s += char(n); }
static void dword(std::string &s, unsigned n) { word(s, n >> 16); word(s, n); }
static std::string packet(unsigned type, unsigned pts, const std::string &data) {
    std::string s = "PG";
    dword(s, pts);
    dword(s, pts);
    s += char(type);
    word(s, data.size());
    return s + data;
}
static std::string pcs(unsigned pts, bool visible) {
    std::string d;
    word(d, 1920);
    word(d, 1080);
    d += char(0x10);
    word(d, 1);
    d += char(0x80);
    d += char(0);
    d += char(0);
    d += char(visible);
    if (visible) {
        word(d, 0);
        d += char(0);
        d += char(0);
        word(d, 300);
        word(d, 900);
    }
    return packet(0x16, pts, d);
}

int main(int argc, char **argv) {
    auto t = subtitles::vtt(
        "WEBVTT\n\n1\n00:01:51.000 --> 00:01:53.250 align:middle\n<b>中文</b> &amp; "
        "text\nsecond line\n\n00:01:52.000 --> 00:01:54.000\noverlap\n",
        1000000000, 1200000000);
    assert(t.cues.size() == 2);
    assert(subtitles::text_at(t, 1110000000) == "中文 & text\nsecond line");
    assert(subtitles::text_at(t, 1120000000) == "中文 & text\nsecond line\noverlap");
    assert(subtitles::text_at(t, 1140000000).empty());
    bool failed = false;
    try {
        subtitles::vtt("00:01:59.000 --> 00:01:61.000\nx\n", 0, 2000000000);
    } catch (...) {
        failed = true;
    }
    assert(failed);

    // SRT 不转换就能直接喂同一个解析器,理由有两处都在 subtitles.cpp 里:timestamp() 头一
    // 件事就是把 ',' 换成 '.'(SRT 用逗号),而序号行出现在 active=false 的时候,会走那条
    // else 分支被丢掉。这里连 CRLF 一起测 —— 野生 SRT 大多是 Windows 换行。
    auto srt = subtitles::vtt("1\r\n00:00:01,000 --> 00:00:03,500\r\n第一行\r\n第二行\r\n\r\n"
                              "2\r\n00:00:05,000 --> 00:00:07,000\r\n第二条\r\n",
                              0, 2000000000);
    assert(srt.cues.size() == 2);
    assert(subtitles::text_at(srt, 20000000) == "第一行\n第二行");  // 2.0s,在第一条里
    assert(subtitles::text_at(srt, 40000000).empty());              // 4.0s,两条之间
    assert(subtitles::text_at(srt, 60000000) == "第二条");          // 6.0s,在第二条里

    std::string palette;
    palette += char(0);
    palette += char(0);
    palette += char(1);
    palette += char(235);
    palette += char(128);
    palette += char(128);
    palette += char(255);
    std::string rle;
    for (int y = 0; y < 2; ++y) { rle += char(1); rle += char(1); rle += char(0); rle += char(0); }
    std::string object;
    word(object, 0);
    object += char(0);
    object += char(0xc0);
    object += char(0);
    word(object, rle.size() + 4);
    word(object, 2);
    word(object, 2);
    object += rle;
    auto sup = pcs(90000, true) + packet(0x14, 90000, palette) + packet(0x15, 90000, object) +
               packet(0x80, 90000, "") + pcs(270000, false) + packet(0x80, 270000, "");
    auto p = subtitles::pgs(sup, 0, 600000000);
    assert(p.cues.size() == 1);
    assert(p.cues[0].start == 10000000 && p.cues[0].end == 30000000);
    assert(!subtitles::bitmap_at(p, 9999999));
    assert(subtitles::bitmap_at(p, 10000000));
    assert(!subtitles::bitmap_at(p, 30000000));
    auto im = subtitles::bitmap(p.cues[0], 32);
    assert(im.width == 36 && im.height == 36);
    for (auto pixel : im.pixels) assert(pixel == 0xffffffff);
    auto small = subtitles::bitmap(p.cues[0], 24);
    assert(small.height == 28);
    // 新的采集不能改到之前保留的 cue 对象。
    auto original = p.cues[0].objects[0].object->rle;
    assert(original == std::vector<uint8_t>(rle.begin(), rle.end()));
    failed = false;
    try {
        subtitles::pgs(sup.substr(0, sup.size() - 1), 0, 600000000);
    } catch (...) {
        failed = true;
    }
    assert(failed);
    auto broken = p.cues[0];
    auto o = std::make_shared<subtitles::Object>(*broken.objects[0].object);
    o->rle = {0, 0x83, 1, 0, 0};
    o->expected = o->rle.size();
    broken.objects[0].object = o;
    failed = false;
    try {
        subtitles::bitmap(broken);
    } catch (...) {
        failed = true;
    }
    assert(failed);  // 行溢出
    for (size_t n = 0; n < sup.size(); ++n) {
        try {
            auto truncated = subtitles::pgs(sup.substr(0, n), 0, 600000000);
            for (const auto &c : truncated.cues) subtitles::bitmap(c);
        } catch (const std::exception &) {
        }
    }
    for (size_t n = 0; n < sup.size(); ++n) {
        auto damaged = sup;
        damaged[n] = char(255);
        try {
            auto parsed = subtitles::pgs(damaged, 0, 600000000);
            for (const auto &c : parsed.cues) subtitles::bitmap(c);
        } catch (const std::exception &) {
        }
    }
    // 可选的真实 SUP 样本:调色板、分片、RLE 边界的实战检验。
    if (argc > 1) {
        std::ifstream f(argv[1], std::ios::binary);
        std::string bytes((std::istreambuf_iterator<char>(f)), {});
        auto real = subtitles::pgs(bytes, 30000000000, 33000000000);
        size_t count = 0;
        for (const auto &c : real.cues) {
            auto image = subtitles::bitmap(c);
            assert(image.width <= 960 && image.height <= 176);
            if (!image.pixels.empty()) ++count;
        }
        assert(count > 0);
        std::cout << "Real PGS cues decoded: " << count << '\n';
    }
    std::cout << "subtitles: VTT timing/overlap/markup, PGS palettes/RLE/clear/bounds PASS\n";
    return 0;
}
