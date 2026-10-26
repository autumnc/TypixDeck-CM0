# TypixNode ESP32-S3 Firmware

ESP32-S3 coprocessor firmware for the TypixNode / TypixDeck handheld
(Raspberry Pi CM4/CM5 based cyberdeck). This is the main production firmware
running on the on-board ESP32-S3-PICO-1.

## Features

- **USB UAC audio**: full-speed USB sound card (48 kHz, ES8389 codec,
  speaker / headphone with HP detect, dual microphones)
- **USB CDC console**: debug commands and remote maintenance
  (`EGGFLY_REBOOT_TO_BOOT_MODE` reboot-to-download magic string,
  `EGGFLY_SCREENSHOT` framebuffer dump, `EGGFLY_AW_DUMP` IO-expander
  forensics, theme / tab / screen-toggle commands, `RTC_GET` / `RTC_SET`)
- **LCD GUI**: 1024x768 RGB (DPI) panel dashboard with four themes,
  Chinese/English UI (FreeType + font partition), battery / power monitoring
- **Touch**: GT911 reset handling behind the CM/ESP display MUX
- **System management**: AW9523B IO expander (power sequencing, safe
  shutdown chain to the CM), INA219 / STC3117 / CW2015 gauges, RX8130 RTC,
  QMI8658 IMU

## Build

ESP-IDF v5.4.x, target `esp32s3`:

```bash
. $IDF_PATH/export.sh
idf.py set-target esp32s3
idf.py build
```

Note: flash size must be set manually to 8 MB
(`CONFIG_ESPTOOLPY_FLASHSIZE="8MB"`); auto-detection misreads it as 2 MB.

## Flash

- Normal (firmware alive): write `EGGFLY_REBOOT_TO_BOOT_MODE\n` to the CDC
  port, then flash with esptool (auto hard-reset applies).
- Bricked firmware: hold the side ESP32 BOOT button (SW3), tap RESET (SW1),
  flash, then press RESET again to leave download mode.

Prebuilt images are under `release/`.

## RTC over CDC

The RX8130 (U59, I2C 0x32) sits on the **ESP32-S3's own I2C bus**, not behind the
AW9523 MUX. The CM's Linux side therefore cannot reach it at all (its buses see
only the MUX'd GT911 + STC3117); the CDC link is the only path. Time is stored as
**UTC** — the chip is a bare BCD wall clock with no notion of timezone, and UTC
makes the CM side `date -u -s @<epoch>` correct regardless of whether its TZ
database has come up yet.

```
RTC_GET
RTC_SET <epoch>          # epoch = UTC seconds
```

Replies are single machine-greppable lines (`^RTC_`); the 1 Hz stats line never
collides with them. `RTC_SET` reads the chip back, so what it reports is what is
actually stored:

```
RTC_TIME 1787354263 utc=2026-09-23T15:17:43Z vlf=0 stop=0
RTC_SET OK 1787354263 utc=2026-09-23T15:17:43Z vlf=0 stop=0
RTC_SET ERR
```

`vlf` is the chip's "voltage was too low, timekeeping may have been lost" latch
and `stop` its "counting halted" bit — both zero means the value is trustworthy.
`RTC_SET` clears `vlf` and `stop`; a read that returns a reset-looking register
set (all zeroes) reports `RTC_GET ERR` rather than a bogus 2000-01-01.

At boot the firmware also sets two bits in the chip's **Control1** (0x1F), which
is required and separate from the time itself:

- **INIEN** — after power-on reset this is 0, which per the datasheet leaves the
  power source fixed to VDD, so the RTC would lose time the moment the deck
  powers off and reading it back would be no better than `fake-hwclock`.
- **CHGEN** — enables charging of the backup cell on VBAT. The board's cell is
  U61, an **ML621-TZ1** (rechargeable), per the schematic netlist
  (`TypixDeck-schematics`, `'RTC_VCC' ; … U59.10 U61.1`; U59.10 is VBAT and
  U61.2 lands on GND). ML-series is rechargeable, so it must be topped up from
  VDD or it eventually drains and the retention stops working. With a
  non-rechargeable cell this bit must stay 0.

Both bits are idempotent once set, and neither touches the time registers. A
cold boot after a long power-off should still come back with `vlf=0`; `vlf=1`
means the backup cell is missing or flat.

## License

MIT — see [LICENSE](LICENSE). Third-party components under `components/` and
`managed_components/` keep their own licenses.

## Building from a fresh clone

`managed_components/espressif__esp_codec_dev/` only tracks our patched ES8389
driver files, so the component manager sees a partial directory and refuses to
run (`File .component_hash or CHECKSUMS.json ... does not exist`). Once:

```bash
cp -r managed_components/espressif__esp_codec_dev/device /tmp/es8389_patch
rm -rf managed_components/espressif__esp_codec_dev build
idf.py set-target esp32s3          # downloads esp_codec_dev 1.6.2 + .component_hash
cp -r /tmp/es8389_patch/* managed_components/espressif__esp_codec_dev/device/
idf.py build
```

Full flash image (bootloader + partition table + app + font partition):

```bash
python -m esptool --chip esp32s3 merge_bin -o release/typixdeck_esp32s3_full_$(date +%Y%m%d).bin \
  --flash_mode dio --flash_size 8MB --flash_freq 80m \
  0x0 build/bootloader/bootloader.bin 0x8000 build/partition_table/partition-table.bin \
  0x10000 build/typixdeck_esp32s3_lcd_init_touch_gui_uac_cdc.bin 0x210000 fonts/puhui_subset.ttf
```

`tools/gen_charset.py` regenerates `fonts/charset.txt` from the UI strings
(EN / 简体 / 繁體 / 日本語) before re-subsetting Alibaba PuHuiTi 3.0.
