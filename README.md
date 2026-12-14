# ESP32 desk dashboard

A Guition ESP32-4848S040 (a 4" 480x480 touch panel with an ESP32-S3) as a dashboard for a Linux PC, fed over USB
serial. It shows a clock with what is playing, CPU/GPU/RAM/disk stats, weather, audio output and mic controls, and a
gaming tab: the CS2 bomb timer, or Dota 2's map timers, Roshan and match stats.

| | | |
|---|---|---|
| ![Clock](docs/img/clock.png) | ![Stats](docs/img/stats.png) | ![Weather](docs/img/weather.png) |
| Clock | CPU, GPU, RAM and disk stats | Weather |
| ![Controls](docs/img/controls.png) | ![Dota 2](docs/img/gaming-dota.png) | ![Bomb timer](docs/img/gaming-bomb.png) |
| Audio output and mic controls | Gaming tab: Dota 2 map timers | Gaming tab: CS2 bomb timer |

The pictures are simulator renders of the real firmware UI with the simulator's fixture data (see "Tests"), not photos.

- `firmware/`: the panel (ESP-IDF 5.5, LVGL 9).
- `host/esp32dash.py`: the PC side, a systemd user service.
- `PROTOCOL.md`: the serial protocol. `HARDWARE.md`: the board (pins, panel init, backlight).
- `CHANGELOG.md`: what changed between versions. `LICENSE`: MIT. Third-party fonts and their licences: see "Licence and third-party fonts" at the end.

## 1. Hardware and flashing

You need the Guition ESP32-4848S040 (ESP32-S3, 16 MB flash, 8 MB PSRAM, ST7701S panel, GT911 touch) and a USB-C
data cable to the PC. The board's USB is a CH340 serial chip; on Linux it shows up as `/dev/ttyUSB0`.

Install ESP-IDF v5.5 once:

```sh
git clone -b v5.5.6 --recursive https://github.com/espressif/esp-idf.git ~/esp/esp-idf
~/esp/esp-idf/install.sh esp32s3
```

Back up the stock firmware first (reads above 230400 baud are unreliable on this board):

```sh
. ~/esp/esp-idf/export.sh
esptool.py -p /dev/ttyUSB0 -b 230400 read_flash 0 0x1000000 stock-16MB.bin
```

Build and flash. The first time, flash everything (bootloader and partition table too); after that the app alone is
enough. Stop the daemon first, it holds the port:

```sh
cd firmware
idf.py build
systemctl --user stop esp32dash          # if it is running
idf.py -p /dev/ttyUSB0 flash             # first time
idf.py -p /dev/ttyUSB0 -b 921600 app-flash   # later
systemctl --user start esp32dash
```

Navigation is a build option. The default, **menu**, opens a page picker with a swipe up and switches pages with an
instant cut on a left/right swipe; it has no page dots and no sliding. **Slide** makes the pages follow the finger and
snap, with page dots at the bottom. To pick, either run `idf.py menuconfig` -> Dashboard -> Navigation before
`idf.py build` (this changes the tracked `firmware/sdkconfig`; `git restore firmware/sdkconfig` undoes it), or leave
the tracked file alone and build the slide variant in its own directory, with its own generated sdkconfig:

```sh
mkdir -p build-slide && echo CONFIG_DASH_NAV_SLIDE=y > build-slide/slide.defaults
idf.py -B build-slide -D SDKCONFIG=build-slide/sdkconfig \
    -D "SDKCONFIG_DEFAULTS=sdkconfig.defaults;build-slide/slide.defaults" build
idf.py -B build-slide -p /dev/ttyUSB0 -b 921600 app-flash
```

(`build-slide/` is ignored by git. Defaults files are applied in order, so the second one wins.) The same line can be
uncommented in `firmware/sdkconfig.defaults`, but that file only takes effect when there is no `sdkconfig` yet.

To go back to the stock firmware: `esptool.py -p /dev/ttyUSB0 -b 230400 write_flash 0 stock-16MB.bin`.

## 2. Install the host daemon

Requirements: Python 3.11+, pyserial, and `pactl` (from PipeWire's pipewire-pulse or PulseAudio) for the audio
controls. Optional:
- jeepney adds what is playing (MPRIS) and the shutdown check for Sleep with PC (without it, a restart of the service
  also darkens the panel until the daemon is back, a few seconds later);
- Pillow converts cover art for the now-playing bar (without it there is no cover, only the music-note icon);
- numpy and scipy enable the bomb timer's beep sync (section 7).

```sh
sudo pacman -S python-pyserial python-jeepney python-pillow        # Arch
sudo apt install python3-serial python3-jeepney python3-pil        # Debian, Ubuntu
```

Your user must be allowed to open the serial port: `ls -l /dev/ttyUSB0` shows the group, usually `uucp` (Arch) or
`dialout` (Debian, Ubuntu, Fedora). Add yourself and log in again:

```sh
sudo usermod -aG uucp "$USER"     # or dialout
```

Run it as a systemd user service. The unit's `ExecStart` expects the repo at `~/projects/esp32-dashboard`; change
the path if yours differs.

```sh
mkdir -p ~/.config/systemd/user
cp host/esp32dash.service ~/.config/systemd/user/
systemctl --user daemon-reload
systemctl --user enable --now esp32dash
```

The daemon finds the panel by itself: it tries every USB serial port with a CH340 and feeds only a board that says
`READY dash`. Other boards are opened once and left alone.

## 3. Setup: pick your hardware once

```sh
/usr/bin/python3 host/esp32dash.py --setup
```

It lists what it detected, step by step. Enter keeps the current choice, `0` means auto.

1. CPU temperature sensor, with live values.
2. CPU fan: every PWM channel with its live % and RPM. Press `w` to watch them for 10 s while you load the CPU, and
   pick the one that moves.
3. GPU, or none.
4. Audio outputs, in tap order, with labels and icons.
5. Microphone, with a label.
6. Weather: type a city; it is looked up on open-meteo, no key needed.

At the end it prints the config, writes it to `~/.config/esp32dash/config.toml` if you say yes, and tells you to run
`systemctl --user restart esp32dash`. It never opens the serial port or touches the service.

You can skip setup entirely: everything except the CPU fan and the weather is auto-detected. The file can also be
written by hand, see `host/config.example.toml`.

## 4. Sensors

The daemon reads the kernel's hwmon sensors by chip name and label. `sensors` (lm_sensors) shows the same chips;
`sudo sensors-detect` suggests the drivers to load.

**CPU temperature.** Usually works out of the box: `k10temp` or `zenpower` (AMD, Tctl) and `coretemp` (Intel,
Package id 0). Otherwise the thermal zone `x86_pkg_temp`, `cpu-thermal` (ARM boards) or `acpitz`.

**Fans.** On many desktop boards no fan shows up until the Super I/O chip's driver is loaded:
- Nuvoton NCT67xx, including the NCT6799: `nct6775`.
- ITE IT86xx/IT87xx: the out-of-tree `it87` driver (DKMS), often with `ignore_resource_conflict=1`.
- Some ASUS boards: `asus-ec-sensors` or `asus_wmi_sensors`.

Load it at boot, and set options if it needs any:

```sh
echo nct6775 | sudo tee /etc/modules-load.d/sensors.conf
echo "options it87 ignore_resource_conflict=1" | sudo tee /etc/modprobe.d/it87.conf    # it87 only
```

Which header drives the CPU cooler depends on the board, so the fan is never guessed: pick it in `--setup` (the `w`
watch step), or load the CPU and watch the PWM values change:

```sh
watch -n1 'grep . /sys/class/hwmon/hwmon*/pwm[0-9]'
```

Then set `cpu_fan = { chip = "<name>", pwm = "pwmN" }` in the config.

**GPU.**
- AMD (`amdgpu`) works out of the box: busy %, edge/junction/mem temperatures, fan, power, clocks, VRAM.
- NVIDIA needs the proprietary driver, which ships `libnvidia-ml.so.1` (NVML). The daemon reads it directly, no
  `nvidia-smi`. With nouveau the GPU card shows `--`.
- Intel `i915`/`xe` give what their hwmon has: mostly temperatures and power on discrete cards. Busy % and VRAM
  are not in sysfs.

**RAM temperatures.** DDR5 modules report through `spd5118`, DDR4 modules with a sensor through `jc42`. Both need
the board's SMBus driver (`i2c-piix4` on AMD, `i2c-i801` on Intel) and may need the module loaded at boot, the same
way as above. Some boards hide the SPD bus; then there are no DIMM temperatures.

**Disks.** NVMe temperatures work out of the box. SATA temperatures need `drivetemp`:

```sh
echo drivetemp | sudo tee /etc/modules-load.d/drivetemp.conf
```

Spinning disks are read only while they are busy anyway, so the dashboard never keeps them from spinning down.

## 5. Audio controls

The controls tile switches the default output and mutes the mic through `pactl`, on PipeWire (pipewire-pulse) or
plain PulseAudio. Without config:
- the outputs are the hardware ones present right now (USB DACs, onboard, HDMI/DisplayPort, Bluetooth), named by
  their description; virtual sinks (EasyEffects, filters) are skipped;
- the mic is the first hardware input; mute always goes to the hardware source, never a virtual default.

A tap on the card goes to the next output, a tap on a chip to that one. `--setup` or `[audio]` in the config picks,
orders and renames them.

## 6. Weather

open-meteo, no key. Pick the city in `--setup`, or write `[weather]` with `name`, `lat`, `lon` and `tz` in the
config. Without it the weather tile stays empty; there is no IP geolocation.

## 7. Gaming tab: CS2 and Dota 2

The last tile (after the weather) is there only while CS2 or Dota 2 runs; until then the page picker's Gaming button
is greyed out (with the slide build, the tab has no page dot either). With "Game auto-switch" on (the default, on the
settings tile) the panel switches there when CS2 starts, a Dota match begins or a bomb is planted; it stays at the end
of a match, and goes back to where you were when the game closes, unless you moved somewhere else in the meantime. Both games use Valve's official game state integration: the game posts its state
to the daemon on `127.0.0.1:3911`. Nothing is injected into the game.

During a match the tab shows: for CS2 the map, match clock, both sides' rounds and loss bonus, and your K/D/A, MVPs,
score and headshot %; for Dota 2 the game clock, the time to day or night, each timer in its own fixed place (runes,
lotus, stacks, neutral items, Tormentor; amber in its last 15 s), Roshan's respawn window and the Aegis, and your K/D/A,
GPM/XPM and net worth. After a match, while the game sits in its menu, it shows that match's summary (a match you leave
early shows as "Left"); the summaries are kept in `~/.local/state/esp32dash/last_match.json`.

**CS2.** When a bomb is planted, the countdown with the defuse hints takes the tab. Copy the cfg into CS2's cfg folder
and restart CS2 (it reads GSI configs at start; copy it again after an update of this repo whenever the cfg changed):

```sh
cp host/gamestate_integration_esp32dash.cfg \
   ~/.local/share/Steam/steamapps/common/"Counter-Strike Global Offensive"/game/csgo/cfg/
```

(Adjust the path if CS2 lives in another Steam library.) `journalctl --user -u esp32dash | grep cs2` shows whether
the game connects.

**Dota 2.** Dota needs two steps, then a restart of Dota:

```sh
DOTA=~/.local/share/Steam/steamapps/common/"dota 2 beta"     # adjust if Dota lives in another Steam library
mkdir -p "$DOTA/game/dota/cfg/gamestate_integration"
cp host/gamestate_integration_esp32dash_dota.cfg "$DOTA/game/dota/cfg/gamestate_integration/"
```

and in Steam: Dota 2 > Properties > General > Launch options, add `-gamestateintegration`. Valve notes that game
state integration can cost some frame rate; removing the launch option turns it off.

`journalctl --user -u esp32dash | grep dota` shows `dota connected`, and once per match which fields the game sends.
Roshan's kill and the Aegis pickup come as game events, which start the respawn window and the Aegis timer by
themselves; the "Killed" button on the Roshan row is a fallback ("Clear" undoes it).

The rune, lotus, neutral item, Tormentor, Roshan and Aegis timings are in `host/dota_timers.toml`. **The shipped file
holds Turbo values** (Roshan back after 4:00-5:30, Aegis 4:00, lotus every 1:30, ...), because the game state does not
say which mode is being played. For normal (All Pick) matches, swap in the All Pick value that each entry's comment
lists: Roshan `min = 480` and `max = 660` (the 8-11 min window), `aegis = 300` (5 min), and the lotus,
neutral item and Tormentor times as given in their comments. Check the timings after a gameplay patch too; after any
edit, `systemctl --user restart esp32dash`.

**Beep sync (optional, needs numpy and scipy).** A player's plant report arrives anywhere from 0.75 s before to
0.7 s after the fuse really starts, so on its own the timer can be off by that much. The C4's beeps follow a fixed
schedule, so while a bomb ticks the daemon runs `host/c4audio.py`, which listens to CS2's own audio stream and fits
the beeps it hears to that schedule. From the second or third beep on, the countdown is right to about 0.02 s and the
hints switch about 0.08 s early. It needs the bomb to be audible in game. With no beeps (you are far from the bomb, or
CS2 is muted), the timer works as before.

```sh
sudo pacman -S python-numpy python-scipy             # Arch
sudo apt install python3-numpy python3-scipy         # Debian, Ubuntu
```

Without them the beep sync is off, the journal says so once, and the timer works exactly as before. It also needs
`parec` and `pactl` (pipewire-pulse or PulseAudio).

The beep sync is VAC-safe for the same reason GSI is: nothing touches the game's process. The beep sound is read once
from your CS2 install (`pak01_dir.vpk`, opened read-only) into `~/.cache/esp32dash/`. The game's audio is captured
outside the game with `parec --monitor-stream`, which is what the game sends to PipeWire or PulseAudio. Nothing is
played, recorded to disk or injected, and the capture runs only while a bomb is ticking. The journal shows a
`bomb beep sync: ...` line for each sync, and an `bomb explosion heard ... vs the beep prediction` line when the
explosion is heard.

## 7a. Connection health

The top bar shows the median ping to 1.1.1.1 (or `ping_target` from the config) over the last 30 probes ("23 ms", "3% loss" under it while probes are
lost, "offline" after 5 lost in a row), amber over 80 ms or from 2 % loss, red over 150 ms, from 10 % or offline. The
daemon sends an ICMP echo every second if `net.ipv4.ping_group_range` lets your user (most distributions do), else
it times a TCP connect to port 443 of the target every 2 s. The target defaults to 1.1.1.1; set `ping_target = "<IPv4
address or name>"` in `~/.config/esp32dash/config.toml` to probe something else. The journal says when it goes offline
and back.

## 8. Sleep with PC

Many boards keep USB powered after shutdown, so the panel would stay lit all night. With "Sleep with PC" on (the
default, on the settings tile) the panel goes dark when the daemon is stopped by a shutdown or logout. It also goes
dark after 60 s without data from the PC (suspend, a crash). The next data from the PC wakes it; touch never does.

Whether USB stays powered in S5 is a BIOS setting, under names such as "ErP Ready", "Deep Sleep" or "USB power in
S5". You can turn it off there instead, if your other USB devices don't mind.

## 9. Troubleshooting

```sh
journalctl --user -u esp32dash -f
```

- `panel READY: READY dash <version> heap int=... min=... psram=... lvgl_stack_free=... rst=<reason>`: the panel
  connected. The heap fields are its memory; `rst=` says why it last restarted (`POWERON`, `BROWNOUT`, `PANIC`,
  ...).
- `panel HEAP ...`: the same fields every 5 minutes.
- `panel ERR <what> ...`: the panel rejected a line (each kind at most every 10 s, with a count of the rest).
- Nothing at all: is the service running, is your user in the serial group (`uucp`/`dialout`), and did the panel
  boot (it repeats READY every 3 s until the daemon answers)?
- The CH340 has no serial number, so two such boards can't be told apart by ID. The daemon tries each port and
  feeds only the one that says `READY dash`.
- Stop the service (`systemctl --user stop esp32dash`) before flashing or opening the port with another tool.

## 10. Tests

Everything is tested off the device: a host-side renderer of the real firmware UI, a layout sweep over every screen
(no overlapping text or icons, nothing clipped, nothing touching a gauge arc), and the host daemon against fake serial
ports, fake sysfs trees and fake `pactl`. One command runs it all, and exits non-zero on any failure:

```sh
tools/test_all.sh
```

The renders land in `tools/sim/out/` (PNG); the pictures at the top of this file come from there. The sim needs gcc,
zlib and the LVGL sources that `idf.py build` downloads into `firmware/managed_components/`; the host tests need a
Python with pyserial and jeepney (`/usr/bin/python3` by default; `PY=/path/to/python tools/test_all.sh` to use another).
The cover-art fixture for the sim (`tools/sim/art.rgb565`) is generated by the script when it is missing.
`host/test_dota.py` tests the Dota side and the routing between the two games. `host/test_net.py` tests the
connection health with fake sockets (it aborts before any packet could reach the probe target). `host/test_c4audio.py` tests the beep
sync. Its replay part also needs numpy, scipy, a CS2 install and your own
recordings of CS2's audio stream with a `rounds.json` (in `~/.local/share/esp32dash/c4rec/`, or set `C4REC=<dir>`).
Without them that part is skipped.

## Licence and third-party fonts

The code in this repository is under the MIT licence (`LICENSE`). The fonts below are not covered by it:

| Font | Where | Licence |
|---|---|---|
| Inter and Inter Display | `tools/fonts/inter/` (sources), `firmware/main/fonts/font_time150.c`, `font_inter28.c`, `font_val28.c`, `font_num40.c` | SIL Open Font License 1.1, `tools/fonts/inter/LICENSE-Inter-OFL.txt` |
| Noto Sans | `firmware/main/fonts/font_noto16.c`, `font_noto22.c` | SIL Open Font License 1.1 (Noto Sans is distributed under the OFL by its authors) |
| JetBrains Mono Nerd Font, and the Material Design Icons glyphs it carries | `firmware/main/fonts/font_icon*.c`, `font_nav48.c` (icon glyphs only) | JetBrains Mono: OFL 1.1. Nerd Fonts patches the Material Design Icons in, which are Apache-2.0 |
| Digital-7 (Mono) by Style-7 | `firmware/main/fonts/font_dig*.c` | Freeware by its author. Check its terms yourself before any commercial use; no licence text is included here |
| Montserrat | built into LVGL | SIL Open Font License 1.1, see LVGL |

The Nerd Font MDI glyphs are double-width in a monospaced font, so the `font_icon*` and `font_nav48` sources were
adjusted after generation (each glyph's `adv_w` widened to its ink; the bitmaps are unchanged, see the comment at the
top of each file). Regenerating them with `tools/fonts/ttf2lvgl.py` or `lv_font_conv` therefore needs that step again.
