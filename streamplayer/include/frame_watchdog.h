#pragma once
#include <cstdint>

// 「画面卡住了」的判据。上游(C1 Max)源码逐字搬过来,只把注释翻成中文。
//
// 时钟是 32 位毫秒计数,会回绕(49 天);用半个量程来比较,顺带把回绕也算对。
class FrameWatchdog {
    uint32_t last_ = 0;

public:
    void reset(uint32_t now) { last_ = now; }
    void frame(uint32_t now) { last_ = now; }
    void resume(uint32_t now) { last_ = now; }
    bool stalled(uint32_t now, bool paused) const {
        uint32_t elapsed = now - last_;
        // 比最新一帧还早的快照不算「卡了很久」。半量程比较同时容纳 49 天的回绕。
        return !paused && elapsed > 15000 && elapsed < 0x80000000u;
    }
};
