#pragma once

// TypixDeck 的全局音量。
//
// 不是软件增益 —— 软件增益只有改到的那个 app 生效。这里写的是 UAC 声卡 Feature Unit 上的
// "PCM Playback Volume",内核把这条 SET_CUR 转成 USB 控制传输发给 ESP32,固件
// (usb_device_uac.c 的 uac_set_volume_cb)把它换算成 0-100 再写 ES8389 的 DAC 音量寄存器,
// 也就是对主机送过去的所有 PCM 统一生效。改一次,所有 app、所有声音(打字音、外放音乐)
// 一起变,这是这台机器上唯一真正「全局」的音量。
//
// 两边单位不一样:ALSA 这个控件是 0..50,ESP 内部是 0..100,实测 1 个 ALSA 单位 = 2%。
// 对外一律用百分比 0..100,内部除 2 再写。

// 当前音量百分比(0..100)。读不到(控件不在、卡号变了)返回 -1。
int volume_percent_get();

// 写音量百分比,超范围会夹到 0..100。成功返回 0,失败返回 -1。
int volume_percent_set(int percent);

// 按 dir 的方向走一格(±10%),自动夹在 0..100。返回落定后的百分比,硬件不通返回 -1。
int volume_step(int dir);

// 把存下来的音量重新写进硬件(没存过就写 60)。每次 app 起来调一次 ——
// ESP32 一重启,UAC 控件会回到「满格」而固件自己实际用的是 60,两边对不上;不重写的话
// 第一次调音量是从满格那个假值往下跳,而且用户上次设的音量也丢了。
void volume_apply_saved();
