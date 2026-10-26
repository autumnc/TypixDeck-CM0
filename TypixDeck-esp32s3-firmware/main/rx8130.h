// Epson RX8130CE RTC（U59，7 位地址 0x32）。
//
// 这颗芯片挂在 **ESP32-S3 自己的 I2C 总线**（GPIO6/7）上，不在 AW9523 P0_0 那个
// MUX 后面 —— 也就是说 Pi 侧的 Linux I2C 总线物理上够不着它（Pi 全总线扫过，
// 0x32 一个都没有；见 ui.c 的传感器在位表里 RX8130 标 behind_mux=false）。
// 所以时间的唯一出口是：本固件读出来，经 USB CDC 转给 Pi。
//
// 走时按 **UTC** 存：芯片本身只是个 BCD 墙钟，不认时区；存 UTC 的话 Pi 侧
// `date -u -s @<epoch>` 直接就对了，不用管 TZ 库/配置有没有起来。
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <time.h>

#include "driver/i2c_master.h"
#include "esp_err.h"

#define RX8130_I2C_ADDR 0x32

typedef struct {
    time_t epoch;   // UTC 秒
    bool   vlf;     // 电压过低标志：置位说明掉电期间走时可能已丢，epoch 不可信
    bool   stop;    // STOP 位：置位说明计数已停
} rx8130_time_t;

// 上电时调用一次：置 Control1 的 INIEN（VDD/VBAT 掉电切换）和 CHGEN（后备电池充电）。
// 不清时间、不清 VLF。芯片 POR 后 INIEN=0 时供电被钉死在 VDD，断电即丢时间；
// 置 1 之后掉电才由 VBAT 上的 ML621 可充扣电兜底（此位一旦置 1 就一直生效）。
// CHGEN 只对可充电池置 1；本板 VBAT 是可充的 ML621，见 rx8130.c 里的网表依据。
esp_err_t rx8130_init(i2c_master_dev_handle_t dev);

// 读当前时间（BCD 寄存器 → UTC 秒）。读不到或寄存器明显不对返回错误；
// vlf/stop 置位时依然返回 ESP_OK，由调用方决定要不要信这个值。
esp_err_t rx8130_read(i2c_master_dev_handle_t dev, rx8130_time_t *out);

// 写时间（UTC 秒 → BCD），顺带清 STOP（否则计数不跑）和 VLF 标志。
// 年份超出芯片能表示的 2000-2099 返回 ESP_ERR_INVALID_ARG。
esp_err_t rx8130_write(i2c_master_dev_handle_t dev, time_t epoch);
