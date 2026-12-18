# pjournal-lvgl TypixDeck port

Linux framebuffer/LVGL port of `pjournal-esp32`, adapted for TypixDeck.

Target checked on `192.168.50.130`:

- Hostname: `typixdeck`
- OS: Void Linux (glibc, runit)
- Kernel: `6.12.95_1`
- CPU: `aarch64`, Cortex-A53, 4 cores
- Framebuffer: `/dev/fb0`, `1024x768`, 16bpp
- Keyboard: TypixDeck KeebDeck at `/dev/input/by-id/...-event-kbd`
- Extra controls: TypixDeck joystick/system interface at `/dev/input/by-id/...if01-event-joystick`
- Touchscreen: Goodix at `/dev/input/by-path/platform-i2c@0-event`

Implemented target changes:

- LVGL framebuffer UI (`/dev/fb0` by default), evdev keyboard input.
- TypixDeck defaults are selected by `PJOURNAL_TARGET_TYPIX=ON`: 1024x768 screen, stable input symlinks, and Goodix touch input.
- TTF/OTF vector fonts through FreeType, scanned from `$HOME/.fonts` (falling back to `/usr/share/fonts`).
- Bluetooth management is intentionally absent.
- Typing sound is absent because the target exposes no usable `/dev/snd` playback device.
- WiFi is managed through `wpa_supplicant`/`wpa_cli` on `wlan0`.
- Markdown themes are configurable: dark is default, light is available.
- Font size is user-adjustable rather than fixed bitmap slots.
- Journal save location is configurable.
- Static ARMv7 and AArch64 (zig) toolchain files are provided for cross builds.

Build natively on the TypixDeck — this is the shipping path, and the only one that can
include the fcitx5 input-method backend:

```sh
cmake -S /home/ywz/build/pjournal-lvgl-typix -B /home/ywz/build/pjournal-build \
      -DCMAKE_BUILD_TYPE=Release \
      -DPJOURNAL_TARGET_TYPIX=ON \
      -DPJOURNAL_STATIC=OFF \
      -DPJOURNAL_FCITX5=ON \
      -DPJOURNAL_YONG=ON \
      -DPJOURNAL_YONG_DIR=/home/ywz/yong-src
cmake --build /home/ywz/build/pjournal-build -j2
```

`scripts/typix-build-device.sh` runs that whole loop from the host (rsync the tree over,
then configure/build on the device); the device source trees live under
`/home/ywz/build/`.

The fcitx5 backend is no longer linked into this binary. It lives in the separate
**`typix-imed`** daemon, which is the only glib holder in the whole source tree; pjournal
itself compiles just the thin POSIX socket client (`src/typix_ime*.cpp`) and links **no
glib at all**. `PJOURNAL_FCITX5=ON` now means "also build the `typix-imed` target" — the
app-side client is always built and degrades to "no input method" when the daemon isn't
running. The device build still passes `PJOURNAL_STATIC=OFF`, but nothing forces that any
more. `toolchain-aarch64-zig.cmake` produces a *static musl* binary and hence forces
`PJOURNAL_FCITX5=OFF` (no daemon target) — that cross build stays available as a fallback.

`PJOURNAL_YONG_DIR` must point at the yong **source** tree (it supplies
`include/yong.h`, `llib/*.c`, …). On the device that is `/home/ywz/yong-src`;
`/home/ywz/yong` is the runtime **data** directory and must not be used here.

`PJOURNAL_RIME` (default `ON`) enables the direct librime backend (`src/rime_ime.cpp`),
which calls `RimeApi` in-process instead of going through fcitx5. It links the dynamic
`librime.so` into the app (librime itself does not pull in glib), so enabling it forces
`PJOURNAL_STATIC=OFF`. If `rime_api.h` or the library is missing the backend is silently
disabled and the setting falls back to the built-in IME. Cross builds default to
`/home/ywz/rime-build/librime-1.17.0/src` and
`${PJOURNAL_SYSROOT}/usr/lib/librime.so.1.17.0`, and stay disabled unless
`-DCMAKE_SYSROOT=<rootfs>` is given; native builds use `/usr/include` and
`/usr/lib/librime.so` (override with `PJOURNAL_RIME_INCLUDE_DIR` /
`PJOURNAL_RIME_LIBRARY`).

Voice dictation (hold space, speak, release) follows the same daemon pattern. **All**
recording and Baidu ASR live in the resident **`typix-voice-agent`**; an app only links
the thin POSIX socket client (`src/typix_voice.cpp` + the shared `src/typix_frame.cpp`)
and a small LVGL glue layer (`src/voice_hold.cpp`). No app opens ALSA or shells out to
`curl` for speech any more — that whole path is in `voice-agent/src/dictation.cpp`. If
the daemon isn't running, `voice_active()` stays false and long-press space just does
nothing.

Who gets the long-press is decided inside the daemon (`voice-agent/src/main.cpp`,
`session_loop()`):

| foreground app | in a focused text field | not in a field |
| --- | --- | --- |
| `launcher` | — | 小智 (Xiaozhi) |
| anything else | Baidu dictation into the field | nothing |

An app claims a long-press by returning true from its own `app_ui_voice_hold_begin()`,
and only when it has a focused input box; the daemon then records, transcribes, and
pushes the text back over the socket. The shared `src/voice_hold.cpp` does the common
part; each app keeps its own "is a field focused / is the IME on" guard.

The Baidu Api/Secret keys are **not** in any app's settings page — they live in
`~/.typix-voice/config/baidu_asr_api_key` and `.../baidu_asr_secret_key` (one file per
key, the `config_get`/`config_set` convention in `voice-agent/src/store.cpp`), written
from the launcher's 小智 page.

Cross-build for TypixDeck after installing an AArch64 cross toolchain and target dependencies:

```sh
cmake -S . -B build-aarch64 -DCMAKE_TOOLCHAIN_FILE=toolchain-aarch64.cmake -DPJOURNAL_TARGET_TYPIX=ON -DPJOURNAL_STATIC=ON -DCMAKE_BUILD_TYPE=Release
cmake --build build-aarch64 -j
```

Build for the older ARMv7 target:

```sh
cmake -S . -B build-arm -DCMAKE_TOOLCHAIN_FILE=toolchain-armv7.cmake -DPJOURNAL_TARGET_TYPIX=OFF -DPJOURNAL_TARGET_ARM=ON -DPJOURNAL_STATIC=ON -DCMAKE_BUILD_TYPE=Release
cmake --build build-arm -j
```

Deploy to TypixDeck (the binary is built on the device, so this is a local copy). Every
app — pjournal included — is just an executable file under `~/Apps`, and the filename is
its display name in the launcher grid (`日记` here):

```sh
ssh ywz@192.168.50.130 'echo ywz | sudo -S -p "" sv stop launcher'
ssh ywz@192.168.50.130 'install -m 755 /home/ywz/build/pjournal-build/pjournal-lvgl /home/ywz/Apps/日记'
ssh ywz@192.168.50.130 'echo ywz | sudo -S -p "" sv start launcher'
```

Stop the launcher first, otherwise overwriting the executable fails with `ETXTBSY` (the
launcher is a resident supervisor that `execv`s the selected app in place, so the app you
are replacing may be the running process). You never launch the app by hand — pick it from
the grid, and the supervisor hands it the VT.

The power menu (top-row ✕ key → 重启 / 关机) shells out to `sudo -n /usr/bin/reboot` and
`sudo -n /usr/bin/poweroff` — a plain user has no `CAP_SYS_BOOT`. Install this once on the
device, otherwise the menu opens but nothing happens:

```sh
# /etc/sudoers.d/20-pjournal-power, mode 0440
ywz ALL=(ALL) NOPASSWD: /usr/bin/reboot, /usr/bin/poweroff
```

Backlight adjustment (top-row ◯/⬠ keys) writes `/sys/class/backlight/*/brightness`, which
the kernel exports `root:root 0644`. The app runs as `ywz`, so without the rule below the
OSD moves but the panel does not. Grant the `video` group (which `ywz` is in) write access
once:

```sh
# /etc/udev/rules.d/80-backlight.rules, mode 0644
SUBSYSTEM=="backlight", ACTION=="add", RUN+="/bin/chgrp video /sys/class/backlight/%k/brightness", RUN+="/bin/chmod g+w /sys/class/backlight/%k/brightness"
```

```sh
udevadm control --reload-rules && udevadm trigger --subsystem-match=backlight --action=add
```

(A reboot does the same thing.)

The fcitx5 backend reaches `fcitx5` over the D-Bus session bus and finds the bus address
by reading `/proc/<fcitx5-pid>/environ`, so `fcitx5` (and a session bus) must already be
running *before* the app starts. On a console login `~ywz/.bash_profile` sets up
`XDG_RUNTIME_DIR`, starts a session `dbus-daemon`, and runs `fcitx5 -d`; launch scripts
that bypass the login shell should do the same (e.g. `runuser -l ywz -c 'true'`).

Useful runtime environment variables:

- `PJOURNAL_FB=/dev/fb0`
- `PJOURNAL_WIDTH=1024`
- `PJOURNAL_HEIGHT=768`
- `PJOURNAL_INPUT=/dev/input/by-id/usb-TypixDeck_KeebDeck_6R11C_190038000D4330414639382000000000-event-kbd`
- `PJOURNAL_INPUTS=/dev/input/by-id/usb-TypixDeck_KeebDeck_6R11C_190038000D4330414639382000000000-if01-event-joystick`
- `PJOURNAL_TOUCH=/dev/input/by-path/platform-i2c@0-event`
- `PJOURNAL_FONT_DIR=/home/ywz/.fonts`
- `PJOURNAL_WLAN=wlan0`
- `PJOURNAL_RIME_USER_DIR=$HOME/.local/share/rime` (direct rime user data dir)
- `PJOURNAL_RIME_SHARED_DIR=/usr/share/rime-data` (direct rime shared data dir)
