# Swipe speed research (16.11.2026, after 0.5.0-rc6)

Owner: "swipe anim is still kinda jaggy" ... "I want it sped up in terms of animation as best as possible or made as some
other way which is ui/ux good but with no expensive anim". Research only: nothing here is built or flashed yet. Three
read-only research passes (web sources, the display pipeline in this tree, a SIMD port attempt) plus the lead's checks.

Tags: **[M]** measured (by us or a cited source), **[S]** read in this tree's source, **[I]** inference/estimate, unmeasured.

## The measurement

rc6 on the desk, HEAP line 16.11.2026 18:42, swipe frames only:
`fr=28/36/38ms iv=33/49/49ms n=32` [M]. Render (fr) p50 28 / p95 36 / max 38 ms; present interval (iv) p50 33 / p95 49.
The panel scans out every 16.575 ms (16 MHz pclk, 520 x 510). A frame is shown at the first scanout end after it is
rendered, so fr <= ~31-32 ms shows at 33 ms (30 fps) and anything slower at 50 ms (20 fps). The frames straddle that
line, so a swipe alternates 30/20 fps: that is the judder. rc5's cuts lowered p50 but not p95.

## What happens per swipe frame [S]

- LVGL task on core 1, prio 4 (`main.c:207`); the port loop does `vTaskDelay(1)` per pass (`esp_lvgl_port.c:253`). The
  indev timer (15 ms) reads the GT911 over I2C on the LVGL task (~0.5-1 ms [I]) before the refresh timer runs.
- A scroll invalidates the whole tileview: one 480x480 area per frame. `refr_sync_areas` copies nothing mid-swipe (the
  full-screen area cancels the sync list, `lv_refr.c:677-790`); one full PSRAM->PSRAM sync copy runs on the first
  partial frame after a swipe.
- `tile_cnt` = draw units = 2 (`lv_display.c:30,99`, `lv_refr.c:928-975`): two 240-row layers. The LVGL task walks the
  object tree once per layer (6 events per visible object). Draw threads "swdraw" x2, prio 3, not pinned
  (`lv_freertos.c:95-101`). fr ends at FLUSH_START after all tasks drain (`lv_refr.c:1404-1459`).
- The flush only sets `cur_fb_index` (no copy, no msync in bounce mode, `esp_lcd_panel_rgb.c:700-711`) and blocks on
  `trans_sem` (`esp_lvgl_port_disp.c:749-755`) until scanout finishes the old buffer: the vsync wait is in iv, not fr.
- Bounce buffers: 2 x 4800 px (9.6 KB) in internal RAM (`main.c:105`). The bounce ISR (core 0, LOWMED, not IRAM-safe)
  fires 48x per frame and memcpys from the PSRAM framebuffer through the D-cache (`esp_lcd_panel_rgb.c:908-953`):
  27.8 MB/s of scanout reads on the CPU, ~1-2 ms per scanout [I].
- Link task: core 0, prio 5 (above the draw threads, `link.c:910`); parses the 1 Hz S line (cJSON) and applies it under
  the LVGL lock (`link.c:675-677`): can delay a frame start and preempt the core-0 draw thread.

## Time budget (densest pair, stats->weather) [I unless noted]

From a scratch copy of the sim with an instrumented LVGL and a 64 KB / 8-way / 64 B-line write-allocate cache model:
- PSRAM traffic 1.22-1.40 MB per swipe frame (floor for any cached full-frame render 0.90 MB: 7200 line fills +
  7200 write-backs; overdraw is now only +35-55 % over the floor). Plus scanout 27.8 MB/s: the bus carries ~74 MB/s at
  fr 28 ms.
- Per frame: 176 draw tasks, 192 visible object draws (2 passes), 13-17 circle-mask recomputes (circle cache 4),
  104 K px masked corner rows, ~55 K px glyph boxes, 33 K px arcs. 0 ARGB layers, 0 shadows, cover art 9.2 K px.
- CPU (host -O1 time x 60-80 for the LX7): LVGL core (traversal, events, task alloc, dispatch) ~9-12 ms serial on
  core 1; drawing ~10-14 ms over 2 threads; bounce ISR 1-2 ms per scanout on core 0.
- Bytes vary ~10 % between tiles but task count 3x (56 to 176), and fr varies 28-38: the CPU side matters on dense
  tiles; the 1 Hz link work probably feeds p95/max.
- PSRAM copy rates (esp32.com search snippets only, the site blocks automated readers; unverified): PSRAM->PSRAM memcpy
  22.4-26.8 MB/s, SRAM->PSRAM 56.7 MB/s, large reads <= 84 MB/s, theory 160 MB/s. No figure with a scanout running.
  **This one number decides the snapshot options: bench it.**

## Options, ranked

### A. App-only trims (no settings/driver change)
1. **Hold data updates during a swipe:** while the tileview scrolls, store parsed S/M/N/W lines and apply them at
   SCROLL_END (`ui.c:498-499`); link task prio 5 -> 2 (the 16 KB RX buffer absorbs it). Removes 1-4 ms hits on ~1
   frame/s: trims p95/max. Low risk.
2. **`lv_tick_set_cb(esp_timer)`**: ticks move in 5 ms steps now, so even at a perfect 33 ms cadence the settle
   animation's steps alternate 30/35 ms. Even steps, fr unchanged. Low risk.
3. **Touch read off the LVGL task** (core-0 poll task, read_cb returns the cached sample): -0.5-1 ms per frame.
4. **Fewer objects on stats (98 labels) and weather (65)**, pixel-identical in the sim: ~1.5-3 ms on core 1.
Together maybe -3-6 ms on the slow frames [I]: could get p95 under ~31 ms (steady 30 fps), not guaranteed.

### B. Retime the panel to ~50 Hz (timing change: owner approval + bedside bench)
A ~20 ms scanout (VFP 10 -> ~113 lines at 16 MHz, `main.c:98`, or pclk ~13.3 MHz): 2 scanouts = 40 ms covers every
28-38 ms render, so swipes run at a **steady 25 fps**; scanout traffic -17 % (27.8 -> ~23 MB/s), fr -1-3 ms [I].
Evidence: ESPHome runs this exact board at pclk 12 MHz, ~45.6 Hz (https://devices.esphome.io/devices/guition-esp32-s3-4848s040);
ST7701S VBP 2-254, VFP min 2 [C]; Espressif FAQ pclk ceiling ~22 MHz with octal PSRAM 80 MHz
(https://docs.espressif.com/projects/esp-faq/en/latest/software-framework/peripherals/lcd.html). Risk: flicker below
~45 Hz (none reported at 45.6). The surest consistency fix; caps swipes at 25 fps.

### C. Snapshot swipe (app code; LV_USE_SNAPSHOT is a Kconfig switch, or hand-roll the layer render)
At SCROLL_BEGIN render the destination tile into a PSRAM RGB565 buffer (2 x 460,800 B allocated at boot; PSRAM free
5.99 MB), hide the tiles' top-level children (not the tiles: hidden tiles leave the scroll range, `ui.c:187-208`), show
one lv_image per tile; `screen_draw` returns early meanwhile; dots (children of scr) draw on top; the clock's sticky
badge is inside the clock tile, so it is in its snapshot. At SCROLL_END unhide and render once (deferred updates show).
- An opaque RGB565 image draws as one memcpy per row (`lv_draw_sw_blend_to_rgb565.c:899-907`), zero-copy decode
  (`lv_bin_decoder.c:726`). Per frame ~1.38 MB: **the same bytes as today; the gain is CPU only.**
- PSRAM->PSRAM >= ~25 MB/s with scanout on: frames ~17-20 ms (steady 30 fps). ~16 MB/s: ~29 ms, no gain.
- First frame +25-35 ms (a 3-4 scanout hitch) unless the snapshot is rendered ahead (on PRESSED or when idle).
- Cited: an LVGL forum experiment (Cortex-M33, QSPI PSRAM) went 132 -> 60 ms/frame, jitter 96 -> 5 ms
  (https://forum.lvgl.io/t/animating-complex-widget-trees-on-mcu-a-raster-buffer-caching-experiment/24180) [M].

### D. Pan in the scanout path: the best-possible animation (driver-level: approval + bedside bench)
esp_lcd with `num_fbs=0` and an IRAM `on_bounce_empty` callback that builds each bounce chunk from the front framebuffer
plus the destination tile's snapshot at the current scroll offset; LVGL invalidation off during the pan (as
`ui_set_dark` does, `ui.c:521`). Same ISR copy volume as today, **no rendering per swipe frame: 60 fps swipes**.
Replaces esp_lcd's framebuffer handling and the port's flush; high risk; needs the snapshot (C) for the incoming tile.

### F. Even cadence without a timing change (app only)
Today a switch is ~10-20 full renders: the drag, then the snap / auto-switch / Back-to-clock slide, whose duration is
`lv_anim_speed_clamped(240, 200, 400)` (up to 400 ms for a full tile, `lv_obj_scroll.c`). Every full-screen frame is
followed by a ~455 KB front->back sync copy on the next small frame (~15-29 ms [I]).
- **Pace to every 3rd scanout:** in `frame_ev`'s FLUSH_START (`ui.c:274`) wait until the previous present
  + 2 x 16.575 ms + 1 ms; the port's flush then lands on the next boundary (`esp_lvgl_port_disp.c:754-755`), so every
  frame presents at 49.7 ms: an **even 20 fps** for any frame rendered in < ~47 ms. `fr` is stamped before the wait.
  (This corrects the rc5 note above: the cap needs no change in the port.)
- **Short fixed slide:** SCROLL_BEGIN is sent before the scroll animation starts, so `scroll_ev` (`ui.c:250`) can set
  its duration/easing in one place for the release snap, `ui_auto_gaming`, Back to clock and `ui_gaming_show`:
  5 x 49.7 ms ~ 250 ms. Per switch: 5 renders + the drag frames (also even 20 fps) + 1 sync copy.
- With B (50 Hz) the same slide runs at 25 fps without the wait; at 30 fps only once `fr` stays < ~31 ms.

### E. No expensive animation: peek + instant cut (app only)
**Recommended variant (d1): the dots follow the finger.** LV_EVENT_PRESSING moves/stretches the page-dot pill toward the
neighbour's dot (~0.03 MB per frame: 60 fps); release past the threshold cuts, a short drag springs back. Per switch
1 render + 1 sync copy; the content never moves, so nothing can judder.
Hooks [S]: every tile's scroll dir LV_DIR_NONE (as `ui.c:207` does for one); LV_EVENT_GESTURE on the screen (children
bubble gestures by default, `lv_obj.c:1503-1507`; fires mid-press after 50 px); on RELEASED
`lv_tileview_set_tile_by_index(..., LV_ANIM_OFF)` (VALUE_CHANGED then fires, so `tile_changed`/`dots_update`/`auto_from`/
`hide_pending` work; a cut while still pressed skips VALUE_CHANGED); `ui.c:197,225,231,448` to LV_ANIM_OFF; respect
`gaming_shown` and the end tiles. Input fixes, since no scroll steals the press: the brightness slider
(`ui_settings.c:70`) drops LV_OBJ_FLAG_GESTURE_BUBBLE; controls cards/chips (`ui_controls.c:60,221`) and media buttons
(`ui_clock.c:129`) get the `press_moved` guard `ui_settings.c:116`/`ui_gaming.c:140` already have. Start the dot
animation before the cut, or its first step pays the sync copy.
Tileview scrolling off; during the drag only a 24-40 px edge strip (next page's title/arrow) follows the finger
(~5-10 % of the screen: 60 fps tracking); past a threshold on release `lv_tileview_set_tile_by_index(..., LV_ANIM_OFF)`,
else the strip springs back; the page dots animate (~150 ms, tiny areas). **1 full redraw per switch, zero judder**;
cancellable. Precedent: Garmin Connect IQ `SLIDE_IMMEDIATE`, Kindle page turns, Wear OS ambient. Cons: the page does
not follow the finger; needs custom press/pressing code (LV_EVENT_GESTURE does not reach an object scrolling in that
direction, `lv_indev.c:1847`). The auto-switch and "Back to clock" become instant cuts too (they call
`lv_tileview_set_tile_by_index`; `tile_changed` still fires).
Variants: a 4-frame fixed-cadence slide (4 full redraws, steppy, any late frame shows; fine at 50 Hz with B);
`lv_screen_load_anim` OVER_* (~half screen per frame, no finger tracking); FADE (full-screen opacity layer: the most
expensive, Espressif's S3 benchmark 6 vs 14 fps).

### Dropped (and why)
- **SIMD blend port** (esp_lvgl_port's S3 asm is gated to LVGL 9.1: 9.2 renamed the blend dsc types, lvgl#6688, and 9.6
  includes the custom header before `<stdint.h>`, `lv_conf_internal.h:5164`; Espressif's fix esp-bsp#505 is unmerged
  since 02.2025 and also fails on 9.6). A working adapter was built in scratch (IRAM unchanged, flash +1196 B), but
  9.6's own fill loop is already ~0.56 cycles/px and PSRAM costs ~9 cycles/px: <= ~1 ms per frame [I]. Revisit only if
  a bedside bench shows >= 10 % on PSRAM fills.
- **`lv_display_set_tile_cnt(8/16)`**: traffic -0.2/-0.42 MB but LVGL time +41/+90 % per frame: likely a net loss.
- **Render bands in SRAM + GDMA to PSRAM** (esp_lvgl_adapter TRIPLE_PARTIAL style): writes fall to 0.46 MB, but band
  passes cost +11-20 ms CPU, 40-60 KB internal RAM, msync against the bounce ISR. Not now.
- **PSRAM 120 MHz**: experimental (`IDF_EXPERIMENTAL_FEATURES`, flash 120 MHz SDR, temperature drift > ~20 C fails),
  no LVGL fps gain published. **No bounce buffers (EDMA)**: drift risk with flash writes/Wi-Fi. **More IRAM**: IRAM
  text 185.9 KB already (LVGL 111.6 KB), each KB comes out of ~130 KB internal free.
- **Circle cache 4 -> 16** (sdkconfig): only 0.3-0.6 ms.

## Bench plan (bedside unit only, one session)
Time a 460.8 KB PSRAM->PSRAM memcpy and a memset with a scanout running; fr with 1 vs 2 draw units; fr at 16 MHz vs a
~20 ms frame; optionally HEAP split timers (tree walk per layer, drain to FLUSH_START). Decides C vs D and confirms B.
Scratch material (session scratchpad, may be gone): the SIMD adapter and Espressif's built SIMD test app; the
instrumented sim and cache model.

## Open decision (owner)
Which path: A + B (steady 25 fps, timing change), A + F (an even 20 fps 250 ms slide, app only), C (snapshot, ~30 fps
if the bench allows), D (60 fps, driver work), or E/d1 (no slide: dots follow the finger, instant cut).
The pipeline pass ranks d1, then F (both app only), then C/d2 after the bench, then D.

## Decision (16.11.2026)
Owner: "I like D". Built as 0.5.0-rc7: the RGB panel with `no_fb` and an IRAM `on_bounce_empty` that composed every
10-line chunk from our own two PSRAM framebuffers plus a PSRAM snapshot of the incoming tile at the latched scroll
offset (one 32-bit display word latched at pos 0, so no frame mixes two states; the flush released at that latch, as
avoid_tearing); LVGL invalidation off during the pan, one full render at its end; a timer paced the LVGL task to the
frame starts; `lv_tick_set_cb(esp_timer)`; `CONFIG_LV_USE_SNAPSHOT=y`. Off-device every composed frame matched LVGL's
own render pixel for pixel.
**Shelved the same day:** on the bedside unit rc7 brought back the 0.3.2 artifacts (horizontal flickering lines,
jumping text) that rc6 on the same unit does not show, at the same render speed (bedside rc6 `fr=27/37/40`, desk
`28/36/39`). Our own per-chunk fill in the bounce ISR is the cause; the stock esp_lcd bounce path stays. rc8 reverts it
all and goes to option E's family instead (owner: "click 1 button then select appears and we select what we want"): a
page picker plus instant swipe cuts, no navigation animation.
