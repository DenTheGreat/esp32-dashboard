# Swipe smoothness: measurements, options and the choice

Why the default navigation is a page picker with instant cuts instead of a sliding tileview, and what was weighed.

Tags: **[M]** measured, **[S]** read in this tree's source, **[I]** estimate, not measured.

## The measurement

With sliding pages, a swipe on the panel reported `fr=28/36/38ms iv=33/49/49ms n=32` in the `HEAP` line [M] (render time
`fr` p50 / p95 / max; present interval `iv`; format in PROTOCOL.md). The panel scans out every 16.575 ms (16 MHz pixel
clock, 520 x 510 total). A rendered frame is shown at the first scanout end after it is finished, so a render up to
about 31 ms shows at 33 ms (30 fps) and a slower one at 50 ms (20 fps). The renders straddle that line, so a swipe
alternates between 30 and 20 fps, which reads as judder.

## What happens per swipe frame [S]

- LVGL runs on core 1; each pass reads the GT911 touch controller over I2C on the same task.
- A scroll invalidates the whole tileview: one 480x480 area per frame, rendered as two 240-row layers by two draw threads.
- The flush only switches the framebuffer index and blocks until the scanout has finished the old buffer, so the vsync
  wait is part of `iv`, not `fr`.
- The RGB driver's bounce buffers (2 x 4800 px, internal RAM) are refilled by an interrupt on core 0 that copies from the
  PSRAM framebuffer: about 28 MB/s of scanout reads.
- The link task (core 0, above the draw threads' priority) parses the 1 Hz `S` line and applies it under the LVGL lock,
  which can delay one frame a second.

## Cost model [I]

From an instrumented copy of the simulator with a cache model, for the densest pair of tiles (stats to weather):

- PSRAM traffic is 1.2-1.4 MB per swipe frame; the floor for any cached full-frame render is 0.9 MB. Overdraw is only
  35-55 % above that floor. Scanout adds 28 MB/s, so the bus carries about 74 MB/s at 28 ms per frame.
- Per frame: about 176 draw tasks, 192 visible object draws (two passes), 104 K pixels of masked rounded-corner rows,
  no ARGB layers, no shadows.
- CPU: LVGL's own traversal and dispatch is roughly 9-12 ms serial on core 1; drawing 10-14 ms over two threads.
- Bytes vary about 10 % between tiles but the task count 3x, and render time varies 28-38 ms, so the CPU side matters on
  dense tiles.

## Options

**A. App-only trims.** Hold data updates until the scroll ends and lower the link task's priority; tick LVGL from
`esp_timer` (the 5 ms tick makes animation steps alternate 30/35 ms); read touch off the LVGL task; fewer objects on
the stats and weather tiles. Perhaps 3-6 ms off the slow frames: it could hold 30 fps, but not guaranteed.

**B. Retime the panel to about 50 Hz** (a ~20 ms scanout: longer vertical front porch, or a ~13.3 MHz pixel clock). Two
scanouts (40 ms) cover every 28-38 ms render, so swipes run at a steady 25 fps, and scanout traffic drops 17 %. A
timing change: it needs a bench run on spare hardware first. Another firmware runs this board at 12 MHz (about 45.6 Hz).

**C. Snapshot swipe.** Render the destination tile once into a PSRAM image and slide two images. Same bytes per frame as
today, so the gain is CPU only; it works only if a PSRAM-to-PSRAM copy with scanout running reaches about 25 MB/s
(unmeasured), and the first frame costs one extra render unless it is prepared ahead.

**D. Pan in the scanout path.** Build each bounce chunk from the framebuffer plus the incoming tile's snapshot at the
current scroll offset: no rendering per swipe frame, 60 fps. Driver-level and high risk.

**E. No expensive animation: instant cut.** The page does not follow the finger; a swipe cuts to the neighbour in one
render and one sync copy, so nothing can judder. A page picker replaces the dots.

**F. Even cadence.** Wait in the frame-start handler so every frame lands on the third scanout (an even 20 fps), and
fix the slide to about 250 ms.

Dropped: a SIMD blend port (the vendor's assembly targets an older LVGL and the gain would be about 1 ms per frame),
`lv_display_set_tile_cnt` 8 or 16 (less traffic, more LVGL time), render bands in SRAM with GDMA to PSRAM (+11-20 ms
CPU, 40-60 KB internal RAM), PSRAM at 120 MHz (experimental), no bounce buffers, more IRAM (each KB comes out of the
internal heap), a larger circle-mask cache (0.3-0.6 ms).

## The choice

Option D was built and measured on a spare panel: the composed frames were pixel-identical to LVGL's own render, but the
custom per-chunk fill in the bounce interrupt brought back horizontal flickering lines and jumping text (scanout
artifacts) that the stock driver path does not show, at the same render speed. The stock `esp_lcd` bounce path stays.

The default navigation is therefore option E's family: a swipe up opens a page picker, a left/right swipe is an instant
cut, and the automatic switches (game start, Back to clock) cut too. The sliding tileview with page dots stays as a build
option (`CONFIG_DASH_NAV_SLIDE`, see README.md); its judder is the one measured above.

Open items if smooth sliding matters: A together with B or F for the slide build, and a bench measurement of a
PSRAM-to-PSRAM copy under scanout, which decides between C and D.
