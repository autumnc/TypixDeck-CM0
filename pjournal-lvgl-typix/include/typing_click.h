#pragma once

// 打字机模式下每次上屏配一声「嗒」。
//
// 音色是 18 种机械/静电容轴体，素材来自 Mechvibes 的内置音色包，切好后内嵌在
// src/click_samples_data.inc。每次敲击随机挑一个 take，再做变调/变音量/左右微差，
// 所以连着敲不会是一串一模一样的波形。
//
// PCM 写到 TypixDeck 那块 UAC 声卡上，由 ESP32 固件转给 ES8389 解码器 + 功放。
//
// 播放走一个后台线程：play() 只入队就返回，UI 线程绝不会被 USB 写阻塞。
void typing_click_play(int count = 1);

// 立刻停掉放音并丢掉排队的声(关掉打字音效、离开打字机模式时调用)。
void typing_click_release();
