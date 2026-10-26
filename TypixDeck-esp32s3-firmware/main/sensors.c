#include "sensors.h"

#include <string.h>

#include "esp_check.h"
#include "esp_log.h"

static const char *TAG = "SENSORS";

// ---------------------------------------------------------------------------
// INA219（寄存器级，POR 默认配置 0x399F：32V 量程 / 12bit 连续采样）
// bus voltage LSB=4mV（寄存器右移 3 位），shunt voltage LSB=10µV，I=Vshunt/10mΩ
// ---------------------------------------------------------------------------
#define INA219_REG_SHUNT_V 0x01
#define INA219_REG_BUS_V   0x02
#define INA219_SHUNT_OHM   0.010f

static esp_err_t reg8_read(i2c_master_dev_handle_t dev, uint8_t reg,
                           uint8_t *buf, size_t len)
{
    return i2c_master_transmit_receive(dev, &reg, 1, buf, len, 100);
}

static esp_err_t ina219_read16(i2c_master_dev_handle_t dev, uint8_t reg, uint16_t *val)
{
    uint8_t b[2];
    ESP_RETURN_ON_ERROR(reg8_read(dev, reg, b, 2), TAG, "ina219 rd");
    *val = ((uint16_t)b[0] << 8) | b[1];
    return ESP_OK;
}

esp_err_t ina219_read(i2c_master_dev_handle_t dev, float *bus_v, float *cur_a)
{
    uint16_t raw;
    ESP_RETURN_ON_ERROR(ina219_read16(dev, INA219_REG_BUS_V, &raw), TAG, "bus_v");
    *bus_v = (float)(raw >> 3) * 0.004f;
    ESP_RETURN_ON_ERROR(ina219_read16(dev, INA219_REG_SHUNT_V, &raw), TAG, "shunt_v");
    *cur_a = (int16_t)raw * 0.00001f / INA219_SHUNT_OHM;
    return ESP_OK;
}

// CW2015：VCELL 14bit LSB 305µV，SOC 整数 %
esp_err_t cw2015_read(i2c_master_dev_handle_t dev, float *v, int *soc)
{
    uint8_t b[2];
    ESP_RETURN_ON_ERROR(reg8_read(dev, 0x02, b, 2), TAG, "cw vcell");
    *v = (float)((((uint16_t)b[0] & 0x3F) << 8) | b[1]) * 305e-6f;
    ESP_RETURN_ON_ERROR(reg8_read(dev, 0x04, b, 2), TAG, "cw soc");
    *soc = b[0];
    return ESP_OK;
}

// CW2015 POR 后可能在 sleep，写 MODE(0x0A)=0x00 唤醒
esp_err_t cw2015_wake(i2c_master_dev_handle_t dev)
{
    uint8_t wake[2] = { 0x0A, 0x00 };
    return i2c_master_transmit(dev, wake, 2, 100);
}

// ---------------------------------------------------------------------------
// STC3117：V LSB 2.20mV，SOC LSB 1/512%
// ⚠️ POR 默认 MODE = VMODE=1（纯电压模式）+ GG_RUN=0（standby，读数冻结）。
// 手册 §6.1.4："Current sensing is available only in mixed mode (VMODE=0)"、
// "The Coulomb counter is inactive if the VMODE bit is set, this is the default
// state at POR"。旧固件只置 GG_RUN 没清 VMODE → 电流寄存器恒 ≈0、SOC 只靠 OCV
// 表且未标定（2026-09-10 实机：放电 1.5A 时 STC 电流读 -2mA、SOC 66%/79% 乱跳）。
// 正确姿势：先写 CC_CNF/VM_CNF（按 10mΩ + 标称容量），再 MODE=GG_RUN（VMODE=0）。
//
// ⚠️ SOC 必须由主机初始化（2026-09-15，用户反馈别人的板子 STC3117 恒显 0%）：
// 手册 §6.2："Writing to the REG_SOC or REG_OCV initializes the two VM and CC
// algorithms to the corresponding SOC value"。POR 后芯片只自动测一次开路电压存进
// REG_OCV，不会自己把它换算成 SOC。旧版只写 CNF + GG_RUN、从不写 REG_OCV →
// 库仑计从 0 起算，显示 0% 很久；Pi 驱动见 GG_RUN 已置位走只读接管，也不会纠正。
// 做法同 ST 参考驱动 / Pi 驱动：读出 POR 测得的 OCV，配好参数后原样写回。
// 已经卡在 0% 的芯片（运行中、SOC<1% 但估算 OCV>3.70V，不可能的组合）按端电压
// 估算 OCV 重新初始化——此时 REG_OCV 是按错误 SOC 反推的，不能用。
// ---------------------------------------------------------------------------
#include "board_pins.h"
#define STC3117_REG_MODE   0x00
#define STC3117_REG_CTRL   0x01
#define STC3117_REG_OCV    0x0D   // 16bit LE，0.55mV/LSB：POR 实测开路电压 / 运行中的 OCV 估计
#define STC3117_REG_RAM    0x20   // 16 字节电池供电 RAM（布局同 Linux 驱动）
#define STC3117_REG_OCVTAB 0x30   // 16 点 × 16bit LE，0.55mV/LSB
#define STC3117_REG_SOCTAB 0x50   // 16 点 × 8bit，0.5%/LSB
#define STC3117_REG_CC_CNF 0x0F   // 16bit LE：Rsense[mΩ]×Cnom[mAh]/49.556
#define STC3117_REG_VM_CNF 0x11   // 16bit LE：Ri[mΩ]×Cnom[mAh]/977.78（Ri 取 200mΩ）
#define STC3117_VMODE      (1 << 0)   // 1=纯电压模式（POR 默认），0=混合模式（库仑计）
#define STC3117_GG_RUN     (1 << 4)   // 1=运行
#define STC3117_CTRL_BATFAIL (1 << 3) // 电池拔出（BATD 高）
#define STC3117_CTRL_PORDET  (1 << 4) // 上电/软复位后置 1，写 0 清除
#define STC3117_SENSE_MOHM 10
#define STC3117_SENSE_OHM  0.010f     // U37 10mΩ（BAT_N → GND）
// 2026-09-17 实测（0720 CM5，充电中做 CPU 负载阶跃）：dV/dI = 155mΩ（下降沿）/
// 119mΩ（上升沿），取 140mΩ。这是电量计看到的整包内阻——电芯 + 保护板 + 线材，
// 正是 IR 补偿需要的量。原来抄的 200mΩ 高估 ~45%，播种会偏低十几个点。
#define STC3117_BATT_RI_MOHM 140
#define STC3117_OCV_LSB_V  0.55e-3f
#define STC3117_RAM_SIZE      16
#define STC3117_RAM_TESTWORD  0x53A9
#define STC3117_SEED_MARK     0x5D    // RAM byte 10：已有人按电压播过种

// 604070 4.2V 电芯的静置 OCV 曲线，配下面这张 SOC 断点表（ST 手册默认断点）。
// 与 Pi 驱动 linux/stc3117-fuel-gauge/stc3117_fuel_gauge.c 里的两张表逐值一致，
// 两边必须同源：谁播种谁负责把两张表一起写进去，否则曲线和断点对不上。
static const uint16_t k_ocv_mv[16] = {
    3300, 3450, 3568, 3640, 3680, 3700, 3730, 3750,
    3790, 3820, 3870, 3900, 3940, 4020, 4100, 4200
};
static const uint8_t k_soc_tab[16] = {   // 0.5%/LSB: 0,3,6,10,15...90,100%
    0x00, 0x06, 0x0c, 0x14, 0x1e, 0x28, 0x32, 0x3c,
    0x50, 0x64, 0x78, 0x82, 0x8c, 0xa0, 0xb4, 0xc8
};

static esp_err_t stc3117_write16(i2c_master_dev_handle_t dev, uint8_t reg, uint16_t v)
{
    uint8_t cmd[3] = { reg, (uint8_t)v, (uint8_t)(v >> 8) };
    return i2c_master_transmit(dev, cmd, 3, 100);
}

// CRC-8 poly 0x07 / init 0x00（= Linux crc8_populate_msb），覆盖 RAM 前 15 字节。
// 实机核对过：RAM a9 53 68 4e e4 01 58 01 27 00 5d 00 00 00 00 → 0xbf。
static uint8_t stc3117_crc8(const uint8_t *d, size_t n)
{
    uint8_t crc = 0;
    for (size_t i = 0; i < n; i++) {
        crc ^= d[i];
        for (int b = 0; b < 8; b++)
            crc = (crc & 0x80) ? (uint8_t)((crc << 1) ^ 0x07) : (uint8_t)(crc << 1);
    }
    return crc;
}

// 电量计只有一份状态：两边都播种，每次 MUX 切换就互相把对方的库仑计清掉。握手放在
// 芯片自己的电池供电 RAM 里（布局同 Linux 驱动 union stc3117_internal_ram）：
//   byte 0-1 testword 0x53A9   byte 4-5 CC_CNF   byte 6-7 VM_CNF
//   byte 10  seed_mark 0x5D    byte 15  CRC-8
// 谁先拿到总线谁播种并打标记，另一方见到标记就只读。不用约定主从，也没有竞态；
// 拔电池 RAM 掉电，下次自动重播——正是换电池该有的行为。
static bool stc3117_ram_seeded(i2c_master_dev_handle_t dev)
{
    uint8_t ram[STC3117_RAM_SIZE];
    if (reg8_read(dev, STC3117_REG_RAM, ram, sizeof(ram)) != ESP_OK) return false;
    if ((ram[0] | (ram[1] << 8)) != STC3117_RAM_TESTWORD) return false;
    if (stc3117_crc8(ram, STC3117_RAM_SIZE) != 0) return false;   // CRC 覆盖自身 → 0
    return ram[10] == STC3117_SEED_MARK;
}

// 端电压估算开路电压：OCV ≈ V − I×Ri（I 正=充电，充电时端电压被抬高）
static float stc3117_estimate_ocv(float v, float i_a)
{
    float ocv = v - i_a * (STC3117_BATT_RI_MOHM / 1000.0f);
    return ocv < 3.0f ? 3.0f : (ocv > 4.3f ? 4.3f : ocv);
}

void stc3117_ensure_running(i2c_master_dev_handle_t dev)
{
    // MODE(0x00)..OCV_H(0x0E) 一次读完：手册要求多字节值在同一次 I2C 访问里读出
    uint8_t r[15];
    if (!dev || reg8_read(dev, STC3117_REG_MODE, r, sizeof(r)) != ESP_OK) return;
    uint8_t mode = r[0], ctrl = r[1];
    uint16_t soc = r[2] | (r[3] << 8);
    int cur = (r[6] | (r[7] << 8)) & 0x3FFF;   // 14bit 二补码
    if (cur & 0x2000) cur -= 0x4000;
    float i_a = (float)cur * 5.88e-6f / STC3117_SENSE_OHM;
    float v = (float)(int16_t)(r[8] | (r[9] << 8)) * 2.20e-3f;
    float ocv_reg = (float)(uint16_t)(r[13] | (r[14] << 8)) * STC3117_OCV_LSB_V;

    if ((ctrl & STC3117_CTRL_BATFAIL) && v < 3.0f) return;   // 没接电池，重置也没意义
    bool running = (mode & STC3117_GG_RUN) && !(mode & STC3117_VMODE) &&
                   !(ctrl & (STC3117_CTRL_PORDET | STC3117_CTRL_BATFAIL));
    float ocv;
    const char *why;
    if (!running) {
        // POR/软复位后的自动测量期间充电被 CD 脚抑制，是真开路电压；读数不像电池时退回估算
        why = "standby/POR";
        ocv = (ocv_reg >= 3.0f && ocv_reg <= 4.3f) ? ocv_reg : stc3117_estimate_ocv(v, i_a);
    } else if (!stc3117_ram_seeded(dev)) {
        // 在跑，但 RAM 里没有播种标记：库仑计是从 0 数上来的，SOC 没有意义。
        // （不能用"SOC<1%"当判据——充着电很快就数过 1%，然后就永远卡在 3~5%。）
        why = "no seed mark in the gauge's RAM";
        ocv = stc3117_estimate_ocv(v, i_a);
    } else {
        return;   // 已播种且在混合模式运行：这边只读，交给拿着总线的另一方
    }

    uint16_t cc = (uint16_t)(STC3117_SENSE_MOHM * BOARD_BATT_CAPACITY_MAH / 49.556f + 0.5f);
    uint16_t vm = (uint16_t)(STC3117_BATT_RI_MOHM * BOARD_BATT_CAPACITY_MAH / 977.78f + 0.5f);
    uint16_t ocv_code = (uint16_t)(ocv / STC3117_OCV_LSB_V + 0.5f);
    uint8_t stop[2] = { STC3117_REG_MODE, 0x00 };                     // 先停（VMODE=0,GG_RUN=0）
    esp_err_t e = i2c_master_transmit(dev, stop, 2, 100);
    // 两张表一起写：SOC 断点决定 OCV 表每个点对应多少电量，只写一张等于把曲线整体挪位
    if (e == ESP_OK) {
        uint8_t tab[1 + 32] = { STC3117_REG_OCVTAB };
        for (int n = 0; n < 16; n++) {
            uint16_t code = (uint16_t)(k_ocv_mv[n] * 100 / 55);
            tab[1 + 2 * n] = code & 0xFF;
            tab[2 + 2 * n] = code >> 8;
        }
        e = i2c_master_transmit(dev, tab, sizeof(tab), 200);
    }
    if (e == ESP_OK) {
        uint8_t tab[1 + 16] = { STC3117_REG_SOCTAB };
        memcpy(tab + 1, k_soc_tab, sizeof(k_soc_tab));
        e = i2c_master_transmit(dev, tab, sizeof(tab), 200);
    }
    if (e == ESP_OK) e = stc3117_write16(dev, STC3117_REG_CC_CNF, cc);
    if (e == ESP_OK) e = stc3117_write16(dev, STC3117_REG_VM_CNF, vm);
    // CTRL=0x03：IO0DATA=1（ALM 由告警逻辑驱动）+ GG_RST；PORDET/BATFAIL 写 0 清除
    uint8_t ctl[2] = { STC3117_REG_CTRL, 0x03 };
    if (e == ESP_OK) e = i2c_master_transmit(dev, ctl, 2, 100);
    uint8_t run[2] = { STC3117_REG_MODE, STC3117_GG_RUN };            // 混合模式 + 运行
    if (e == ESP_OK) e = i2c_master_transmit(dev, run, 2, 100);
    // 写 REG_OCV 用 OCV 表初始化 SOC（顺序同 Pi 驱动：参数、运行，再写 OCV）
    if (e == ESP_OK) e = stc3117_write16(dev, STC3117_REG_OCV, ocv_code);
    // 最后打标记，告诉 Pi 驱动（和下次开机的自己）这颗芯片已经播过种了
    if (e == ESP_OK) {
        uint8_t w[1 + STC3117_RAM_SIZE] = { STC3117_REG_RAM };
        uint8_t *ram = w + 1;
        ram[0] = STC3117_RAM_TESTWORD & 0xFF;
        ram[1] = STC3117_RAM_TESTWORD >> 8;
        ram[4] = cc & 0xFF;  ram[5] = cc >> 8;
        ram[6] = vm & 0xFF;  ram[7] = vm >> 8;
        ram[10] = STC3117_SEED_MARK;
        ram[STC3117_RAM_SIZE - 1] = stc3117_crc8(ram, STC3117_RAM_SIZE - 1);
        e = i2c_master_transmit(dev, w, sizeof(w), 200);
    }
    ESP_LOGI(TAG, "STC3117 (%s) mode 0x%02X ctrl 0x%02X SOC %.1f%% V %.3f I %+.3fA "
                  "→ 混合模式运行, OCV %.3fV, CC_CNF=%u VM_CNF=%u (%s)",
             why, mode, ctrl, soc / 512.0f, v, i_a, ocv, cc, vm, esp_err_to_name(e));
}

esp_err_t stc3117_read_current(i2c_master_dev_handle_t dev, float *cur_a)
{
    uint8_t b[2];
    ESP_RETURN_ON_ERROR(reg8_read(dev, 0x06, b, 2), TAG, "stc cur");
    int raw = b[0] | (b[1] << 8);
    raw &= 0x3FFF;                         // 14bit 二补码
    if (raw & 0x2000) raw -= 0x4000;
    *cur_a = (float)raw * 5.88e-6f / STC3117_SENSE_OHM;
    return ESP_OK;
}

esp_err_t stc3117_read(i2c_master_dev_handle_t dev, float *v, float *soc)
{
    uint8_t b[2];
    ESP_RETURN_ON_ERROR(reg8_read(dev, 0x08, b, 2), TAG, "stc v");
    *v = (float)(int16_t)(b[0] | (b[1] << 8)) * 2.20e-3f;
    ESP_RETURN_ON_ERROR(reg8_read(dev, 0x02, b, 2), TAG, "stc soc");
    *soc = (float)(uint16_t)(b[0] | (b[1] << 8)) / 512.0f;
    return ESP_OK;
}
