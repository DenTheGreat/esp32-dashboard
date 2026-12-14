# Hardware map

Extracted from a dump of the stock firmware (the full 16 MB flash, not in this repo) by disassembling the board init function at `0x4201ca88` and decoding its const structs. Matches the Guition ESP32-4848S040 (4", 480x480, 86-box panel).

## SoC

| Item | Value |
|---|---|
| Chip | ESP32-S3 QFN56 rev v0.2, dual core 240 MHz |
| PSRAM | 8 MB embedded, octal (AP 3.3 V) |
| Flash | 16 MB quad (Boya, ID 0x684018), stock image built as DIO 80 MHz |
| USB | CH340 USB-UART on UART0 (`/dev/ttyUSB0` on Linux), max reliable 230400 baud for reads |
| Security | No secure boot, no flash encryption, download mode enabled |

## Display: ST7701S, 480x480, RGB565 parallel

| Signal | GPIO |
|---|---|
| HSYNC | 16 |
| VSYNC | 17 |
| DE | 18 |
| PCLK | 21 |
| DISP | -1 (not used) |
| B0..B4 | 4, 5, 6, 7, 15 |
| G0..G5 | 8, 20, 3, 46, 9, 10 |
| R0..R4 | 11, 12, 13, 14, 0 |
| `data_gpio_nums[0..15]` | 4, 5, 6, 7, 15, 8, 20, 3, 46, 9, 10, 11, 12, 13, 14, 0 |

> **Colour mode (2026-11-13):** the stock-dump init table lacks **COLMOD `0x3A 0x60` (18-bit RGB666)**. Without it the panel stays in its 24-bit default and misreads the colour lines: dark greys show purple, mid greys orange, and text edges fringe. The vendor's own driver (`Arduino_GFX` `st7701_type1_init_operations` in the vendor zip) is identical to our table plus `3A 60`, with the pin order shown above. A detour that bit-reversed or rotated the pin order was wrong. Always check the vendor demo code first.

RGB timing: pclk 16 MHz, h_res 480, v_res 480, hsync pulse 10 / back porch 10 / front porch 20, vsync pulse 10 / back porch 10 / front porch 10. 16-bit data width, 16 bpp, 1 framebuffer in PSRAM, bounce buffer 4800 px (480 x 10), PSRAM align 64.

Init interface: 3-wire SPI, 500 kHz. CS 39, SCK 48, SDA 47.

Init sequence (34 commands, table at DROM `0x3c483904`):

```
[0xFF, 0x77, 0x01, 0x00, 0x00, 0x10]
[0xC0, 0x3B, 0x00]
[0xC1, 0x0D, 0x02]
[0xC2, 0x31, 0x05]
[0xCD, 0x00]
[0xB0, 0x00, 0x11, 0x18, 0x0E, 0x11, 0x06, 0x07, 0x08, 0x07, 0x22, 0x04, 0x12, 0x0F, 0xAA, 0x31, 0x18]
[0xB1, 0x00, 0x11, 0x19, 0x0E, 0x12, 0x07, 0x08, 0x08, 0x08, 0x22, 0x04, 0x11, 0x11, 0xA9, 0x32, 0x18]
[0xFF, 0x77, 0x01, 0x00, 0x00, 0x11]
[0xB0, 0x60]
[0xB1, 0x32]
[0xB2, 0x07]
[0xB3, 0x80]
[0xB5, 0x49]
[0xB7, 0x85]
[0xB8, 0x21]
[0xC1, 0x78]
[0xC2, 0x78]
[0xE0, 0x00, 0x1B, 0x02]
[0xE1, 0x08, 0xA0, 0x00, 0x00, 0x07, 0xA0, 0x00, 0x00, 0x00, 0x44, 0x44]
[0xE2, 0x11, 0x11, 0x44, 0x44, 0xED, 0xA0, 0x00, 0x00, 0xEC, 0xA0, 0x00, 0x00]
[0xE3, 0x00, 0x00, 0x11, 0x11]
[0xE4, 0x44, 0x44]
[0xE5, 0x0A, 0xE9, 0xD8, 0xA0, 0x0C, 0xEB, 0xD8, 0xA0, 0x0E, 0xED, 0xD8, 0xA0, 0x10, 0xEF, 0xD8, 0xA0]
[0xE6, 0x00, 0x00, 0x11, 0x11]
[0xE7, 0x44, 0x44]
[0xE8, 0x09, 0xE8, 0xD8, 0xA0, 0x0B, 0xEA, 0xD8, 0xA0, 0x0D, 0xEC, 0xD8, 0xA0, 0x0F, 0xEE, 0xD8, 0xA0]
[0xEB, 0x02, 0x00, 0xE4, 0xE4, 0x88, 0x00, 0x40]
[0xEC, 0x3C, 0x00]
[0xED, 0xAB, 0x89, 0x76, 0x54, 0x02, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x20, 0x45, 0x67, 0x98, 0xBA]
[0xFF, 0x77, 0x01, 0x00, 0x00, 0x13]
[0xE5, 0xE4]
[0xFF, 0x77, 0x01, 0x00, 0x00, 0x00]
[0x3A, 0x60]   COLMOD 18-bit, missing from the stock dump; the vendor driver sends it
[0x11]  delay 120 ms
[0x29]
```

The `0xCD` data byte lives in `.bss` in the stock image (zero-valued compound literal), so its value is `0x00`.

## Touch: GT911

| Item | Value |
|---|---|
| Bus | I2C port 0, 400 kHz, internal pull-ups on |
| SDA | 19 |
| SCL | 45 |
| Address | 0x5D |
| INT / RST | not wired (-1) |
| Range | x 0..480, y 0..480 |

## Backlight

GPIO 38, LEDC PWM, 10-bit duty. The stock firmware used 5 kHz, which makes the boost driver U5 (L1 + MLCCs) whine audibly, so our firmware uses 25 kHz, above hearing (`firmware/main/backlight.c`, since 0.3.2). Tested on a second unit on 13.11.2026 by ear and eye: no whine, and the low end is fine down to 5 %.

## Stock flash layout

| Name | Type | Offset | Size |
|---|---|---|---|
| nvs | data/nvs | 0x009000 | 20 KB |
| otadata | data/ota | 0x00e000 | 8 KB |
| app0 | app/factory | 0x010000 | 8064 KB |
| coredump | data/coredump | 0x7f0000 | 64 KB |

Upper 8 MB unpartitioned.

## Restore stock firmware

```sh
esptool.py -p /dev/ttyUSB0 -b 230400 write_flash 0 <your-full-flash-dump>.bin
```

## Vendor schematic (authoritative)

The vendor package `4.0inch_ESP32-4848S040.zip` (Shenzhen Jingcai / Guition, from pan.jczn1688.com) has the real two-page schematic. It's filed as "IO pin distribution" (not redistributed in this repo). Every pin decoded from the firmware dump matches it. The listing photos show "ESP32-4848S040" and the Guition logo on the PCB. The module is a WROOM-1-compatible N16R8, and this is the variant with no relays.

### Connectors

| Ref | Type | Pins | Notes |
|---|---|---|---|
| P1 | MX1.25 4-pin | 1 VIN (5 V in via P-FET Q1), 2 TXD0 = GPIO43, 3 RXD0 = GPIO44, 4 GND | UART0, **the same lines as the CH340**. Not usable for a sensor while the PC talks over USB. |
| H1 | 2x4 female header (on the back) | 1 GND, 2 GND, 3 relay1 = GPIO40, 4 U0RXD, 5 relay2 = GPIO2, 6 U0TXD, 7 relay3 = GPIO1, 8 **5 V** | Meant for the relay daughterboard. With R25/R26/R27 fitted (relay position), GPIO40/2/1 are free GPIOs on this header, e.g. for an I2C sensor. The header has no 3.3 V and S3 pins are not 5 V tolerant, so the sensor's pull-ups must go to 3.3 V. |
| P2 | 6-pin pads (inside) | 1 U0RXD, 2 U0TXD, 3 IO9, 4 RST, 5 GND, 6 3.3 V | Factory programming pads. IO9 is also the G display line. |
| P6 | JST 1.25 2-pin | BAT+ / BAT- | Single-cell LiPo. U1 is an IP5306-style power-bank chip that handles charging and boost. SW1 is the side key. |
| P7 | JST 1.25 2-pin | speaker | NS4168 I2S amplifier (U4). |
| TF1 | push-push microSD | see below | Reachable from the side of the case. |
| USB1 | USB-C | CH340C, DTR/RTS auto-reset via T1/T2 onto IO0/EN | |

### microSD (SPI mode)

| Card pin | Net | GPIO |
|---|---|---|
| CD/DAT3 | TF_CS | 42 |
| CMD | MCU_MOSI | 47 (shared with the ST7701 init SDA) |
| CLK | TF_CLK | 48 (shared with the ST7701 init SCK) |
| DAT0 | MCU_MISO | 41 |

The xlsx labels IO41 as "TF(D1)", but the schematic shows DAT0, so the schematic wins. The lines have 10 kΩ pull-ups (RN1, R15). Pins 47/48 are needed only for the one-time panel init, so the card can use them afterwards with LCD CS (39) held high.

### Audio vs relays (one 0 Ω resistor per pin)

| GPIO | Relay position | Audio position |
|---|---|---|
| 40 | R25 → relay1 (H1-3) | R21 → NS4168 DIN |
| 2 | R26 → relay2 (H1-5) | R22 → LRCLK |
| 1 | R27 → relay3 (H1-7) | R23 → BCLK |

NS4168 CTRL is pulled to VOUT-BAT through R24 (1 MΩ), so the amp is always enabled. The stock firmware toggles GPIO40/2/1 as relays, which suggested the relay position, and the vendor note says audio needs R25-R27 moved to R21-R23, so the boards most likely ship in the **relay position**. The 2.55 V DC measured on each P7 pin (16.11.2026) is only the amp's idle bias and proves nothing about I2S; on 18.11.2026 a working speaker on P7 stayed silent with the radio playing. Not yet measured: H1 pins 3/5/7 (~1.6 V DC with I2S running = relay position). **Bedside unit modded to the audio position on 21.11.2026** (sound confirmed); H1 pins 3/5/7 are no longer connected to the GPIOs on that unit.

**Where they are:** a 3x2 grid on the board side with the ESP32 module, between the CH340C (above) and the NS4168 (below), next to the module's antenna cable. Left column fitted 0 ohm R26/R27/R25 (top to bottom), right column the empty pads R22/R23/R21, same rows. Size about 0805 (2 mm long, judged against the CH340C 1.27 mm pin pitch). Annotated photo: `findings/4848s040-audio-resistors.jpg`, from michiel.vanderwulp.be/domotica/Modules/SmartDisplay-ESP32-S3-4.0inch/ (P4130057.JPG).

### Touch and LCD reset

GT911 is on IO19 (SDA) and IO45 (SCL), with 4.7 kΩ pull-ups (R3/R4) to 3.3 V. TP_INT is not routed to the ESP32. LCD reset and touch reset share an RC network (R16/C22), with no GPIO. The backlight boost (U5) is enabled from IO38 through R13.
