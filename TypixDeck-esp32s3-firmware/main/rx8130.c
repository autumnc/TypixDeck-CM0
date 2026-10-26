#include "rx8130.h"

#include <string.h>

#include "esp_check.h"
#include "esp_log.h"

static const char *TAG = "RX8130";

// 寄存器地址与位定义全部取自 Epson RX8130CE 应用手册 ETM50E-10 的表 12/13。
// 时间寄存器是 0x10(秒) 0x11(分) 0x12(时) 0x13(周) 0x14(日) 0x15(月) 0x16(年)，
// 而控制/标志寄存器在 **0x1C-0x1F**，不是 0x00/0x30 —— 按 0x00 或 0x31 去当控制/标志
// 寄存器访问会打到厂商保留区和数字偏移寄存器(0x30)上。
#define REG_SEC    0x10
#define REG_FLAG   0x1D
#define REG_CTRL0  0x1E
#define REG_CTRL1  0x1F

#define CTRL0_STOP 0x40  // bit6：1 = 停止走时（注意手册 STOP 位注 4：置 1 时掉电切换失效）
#define FLAG_VLF   0x02  // bit1：掉电/电压过低导致走时数据可能已丢
#define CTRL1_INIEN 0x10 // bit4：掉电切换（POR 默认 0 = 供电钉死在 VDD）
#define CTRL1_CHGEN 0x20 // bit5：后备电池充电使能（只对可充电池置 1）

// 手册说 HOUR(0x12) 的 bit7/bit6 恒为 0、时间是 bits5-0 的 BCD（只有 24 小时制），
// WEEK(0x13) 是 bits6-0 的 one-hot（表 14 的例子：周日 = 0b0000001）。
#define HOUR_MASK 0x3F

static uint8_t bcd2bin(uint8_t v) { return (uint8_t)((v >> 4) * 10 + (v & 0x0F)); }
static uint8_t bin2bcd(uint8_t v) { return (uint8_t)(((v / 10) << 4) | (v % 10)); }

static esp_err_t rd(i2c_master_dev_handle_t dev, uint8_t reg, uint8_t *buf, size_t len)
{
    return i2c_master_transmit_receive(dev, &reg, 1, buf, len, 100);
}

static esp_err_t wr(i2c_master_dev_handle_t dev, uint8_t reg, const uint8_t *val, size_t len)
{
    uint8_t buf[8];
    ESP_RETURN_ON_FALSE(len + 1 <= sizeof(buf), ESP_ERR_INVALID_SIZE, TAG, "寄存器块过长");
    buf[0] = reg;
    memcpy(buf + 1, val, len);
    return i2c_master_transmit(dev, buf, len + 1, 100);
}

// UTC 时间戳自己算：picolibc 的 timegm() 要 __GNU_VISIBLE 才声明，不冒这个险。
// Howard Hinnant 的 days_from_civil，对 1970 前后都成立。
static int64_t days_from_civil(int y, unsigned m, unsigned d)
{
    y -= (m <= 2);
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153u * (m + (m > 2 ? -3u : 9u)) + 2u) / 5u + d - 1u;
    unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

esp_err_t rx8130_init(i2c_master_dev_handle_t dev)
{
    ESP_RETURN_ON_FALSE(dev, ESP_ERR_INVALID_ARG, TAG, "句柄为空");

    // 只置 INIEN + CHGEN，不做手册 18.3 的整套初始化：那一套是给「首次上电 / VLF 置位后」
    // 用的，里面会清时间寄存器，每次开机跑等于把走时抹掉。表 35 注 1 说 INIEN 只要
    // 置过一次，掉电切换就一直生效，所以这里是幂等的、可以每次开机都做。
    // 上电时 VDD 已在正常电压，不存在注 2 那个「VDD < VDET1 时置 1 会当场关掉 I2C」的坑。
    //
    // CHGEN 只对**可充**后备电池置 1。本板 VBAT 挂的是 U61 = ML621-TZ1（可充锂锰扣式），
    // 依据是 TypixDeck-schematics 的网表：'RTC_VCC' ; C169.2 JP12.1 U59.10 U61.1 —— U59.10
    // 正是 RX8130 的 VBAT，U61.2 落 GND。ML 系列是可充的（CR 系列才不可充），所以置 1 让
    // VDD 给它涓流充电；不置的话电池只出不进，迟早耗尽，掉电保存就失效了。
    uint8_t ctrl1 = 0;
    ESP_RETURN_ON_ERROR(rd(dev, REG_CTRL1, &ctrl1, 1), TAG, "读 CTRL1");
    if ((ctrl1 & (CTRL1_INIEN | CTRL1_CHGEN)) == (CTRL1_INIEN | CTRL1_CHGEN)) {
        return ESP_OK;   // 已经开着，不重复写
    }

    ctrl1 |= (uint8_t)(CTRL1_INIEN | CTRL1_CHGEN);
    ESP_RETURN_ON_ERROR(wr(dev, REG_CTRL1, &ctrl1, 1), TAG, "置 INIEN/CHGEN");
    ESP_LOGI(TAG, "掉电切换 + 后备电池充电已使能（INIEN=1 CHGEN=1）");
    return ESP_OK;
}

esp_err_t rx8130_read(i2c_master_dev_handle_t dev, rx8130_time_t *out)
{
    ESP_RETURN_ON_FALSE(dev && out, ESP_ERR_INVALID_ARG, TAG, "参数为空");

    // 一次事务读完 7 个字节：手册 14.1 说通信开头会锁存日历计数器（进位挂起）、
    // 结尾才放开，所以这一读是原子的，不用额外做二次校验。
    uint8_t t[7];
    ESP_RETURN_ON_ERROR(rd(dev, REG_SEC, t, 7), TAG, "读 0x10-0x16");

    // 标志位读失败不致命：给不出可信度就报 0，不因此整个读失败
    uint8_t flag = 0, ctrl0 = 0;
    if (rd(dev, REG_FLAG, &flag, 1) != ESP_OK) flag = 0;
    if (rd(dev, REG_CTRL0, &ctrl0, 1) != ESP_OK) ctrl0 = 0;

    struct tm tm = { 0 };
    tm.tm_sec  = bcd2bin(t[0] & 0x7F);                    // t[] 从 REG_SEC 起连续 7 个
    tm.tm_min  = bcd2bin(t[1] & 0x7F);
    tm.tm_hour = bcd2bin(t[2] & HOUR_MASK);
    tm.tm_mday = bcd2bin(t[4] & 0x3F);
    tm.tm_mon  = bcd2bin(t[5] & 0x1F) - 1;
    tm.tm_year = bcd2bin(t[6]) + 100;                     // 芯片只有两位年 → 2000-2099

    // 月/日越界说明芯片给的是未初始化的值（POR 后时间寄存器是未定义的），别当时间用
    ESP_RETURN_ON_FALSE(tm.tm_mon >= 0 && tm.tm_mon <= 11 && tm.tm_mday >= 1 && tm.tm_mday <= 31,
                        ESP_ERR_INVALID_RESPONSE, TAG, "寄存器值像未初始化");

    out->epoch = (time_t)(days_from_civil(tm.tm_year + 1900, (unsigned)(tm.tm_mon + 1),
                                          (unsigned)tm.tm_mday) * 86400
                          + tm.tm_hour * 3600 + tm.tm_min * 60 + tm.tm_sec);
    out->vlf   = (flag & FLAG_VLF) != 0;
    out->stop  = (ctrl0 & CTRL0_STOP) != 0;
    return ESP_OK;
}

esp_err_t rx8130_write(i2c_master_dev_handle_t dev, time_t epoch)
{
    ESP_RETURN_ON_FALSE(dev, ESP_ERR_INVALID_ARG, TAG, "句柄为空");

    struct tm tm;
    ESP_RETURN_ON_FALSE(gmtime_r(&epoch, &tm) != NULL, ESP_ERR_INVALID_ARG, TAG, "epoch 越界");
    int year = tm.tm_year + 1900;
    ESP_RETURN_ON_FALSE(year >= 2000 && year <= 2099, ESP_ERR_INVALID_ARG, TAG, "年份 %d 超出 2000-2099", year);

    // 先把 STOP 清掉（置位的话走时是停的），只改这一位，别碰 UIE/TIE/AIE
    uint8_t ctrl0 = 0;
    if (rd(dev, REG_CTRL0, &ctrl0, 1) == ESP_OK && (ctrl0 & CTRL0_STOP)) {
        ctrl0 &= (uint8_t)~CTRL0_STOP;
        ESP_RETURN_ON_ERROR(wr(dev, REG_CTRL0, &ctrl0, 1), TAG, "清 STOP");
    }

    uint8_t t[7] = {
        bin2bcd((uint8_t)tm.tm_sec),
        bin2bcd((uint8_t)tm.tm_min),
        bin2bcd((uint8_t)tm.tm_hour),                    // 只有 24 小时制，没有 12/24 位
        (uint8_t)(1u << (tm.tm_wday & 0x07)),            // WEEK 是 one-hot，bit0 = 周日
        bin2bcd((uint8_t)tm.tm_mday),
        bin2bcd((uint8_t)(tm.tm_mon + 1)),
        bin2bcd((uint8_t)(year % 100)),
    };
    ESP_RETURN_ON_ERROR(wr(dev, REG_SEC, t, sizeof(t)), TAG, "写 0x10-0x16");

    // VLF 是「电压掉过、走时可能丢了」的锁存标志。这次时间是我们显式写进去的，
    // 旧的告警不再有意义，清掉（同手册 18.3 的初始化流程：Reg-1Dh 清 VLF）。
    uint8_t zero = 0;
    ESP_RETURN_ON_ERROR(wr(dev, REG_FLAG, &zero, 1), TAG, "清 FLAG");
    return ESP_OK;
}
