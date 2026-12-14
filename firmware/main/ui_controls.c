/**
 * Tile 1: two big buttons fed by `X`, centred below the top bar. Any PC's devices (0.4.0):
 *   Audio output: the current output's icon (headphones, speaker, monitor for HDMI/DP, Bluetooth) and name.
 *                 1-4 outputs: one chip each (the current one lit; names give way to icons from 3); more than 4: the
 *                 current one and "+N". A tap on the card = `CMD out` (the next one), on a chip = `CMD out <i>`
 *                 (that one), both shown at once and confirmed by the next `X`. One output: no hint, no chips;
 *                 none: "No audio output", dimmed.
 *   Mic:          live = light-grey microphone; muted = microphone-off, label and card border in T_HOT
 *                 (the one approved colour outside temperatures); tap = `CMD mic`, toggled optimistically. Its
 *                 name (chip) is the host's `micname`, "Microphone" without one; no mic: "No microphone", dimmed
 *                 ("<name> unplugged" under it when the host still names the one it expects).
 * Until the first `X` both buttons are dimmed and say "waiting for PC". The next `X` confirms or corrects.
 * The brightness slider that sat under them (0.3.2-0.3.4) is on the settings tile since 0.4.0 (ui_settings.c).
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "ui_priv.h"

#define CARD_X 8
#define CARD_W 464
#define CARD_GAP 8
#define CARD_H 164
#define CARD_Y (BAR_H + (456 - BAR_H - 2 * CARD_H - CARD_GAP) / 2) /* centred between the top bar and the dots */
#define CHIPS 4 /* output chips at most; more outputs: the current one and the "+N" chip */
#define TEXT_X 184
#define TEXT_Y ((CARD_H - 124) / 2) /* section, name, hint and chips are one 124 px block, centred */
#define TEXT_W 264
#define DISC 128

typedef struct {
    lv_obj_t *card, *disc, *icon, *section, *name, *hint, *chips;
} button_t;

static button_t out_btn, mic_btn;
static lv_obj_t *out_chip[CHIPS], *out_chip_icon[CHIPS], *out_chip_name[CHIPS], *more_chip, *more_label;
static int chip_out[CHIPS]; /* the output each chip shows */
static lv_obj_t *mic_chip, *mic_chip_name;
static audio_t audio;
static bool have_audio;

static lv_obj_t *chip_box(lv_obj_t *parent)
{
    lv_obj_t *c = ui_row(parent, 6);
    lv_obj_set_style_bg_opa(c, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(c, lv_color_hex(C_CHIP), 0);
    lv_obj_set_style_radius(c, 12, 0);
    lv_obj_set_style_pad_hor(c, 10, 0);
    lv_obj_set_style_pad_ver(c, 4, 0);
    return c;
}

static void clicked(lv_event_t *e);

static void button_build(button_t *b, lv_obj_t *tile, int y, const char *section)
{
    b->card = ui_card(tile, CARD_X, y, CARD_W, CARD_H);
    lv_obj_set_clickable(b->card, true);
    lv_obj_set_style_bg_color(b->card, lv_color_hex(C_BORDER), LV_STATE_PRESSED); /* a step lighter while held */
    lv_obj_add_event_cb(b->card, clicked, LV_EVENT_CLICKED, b);

    b->disc = ui_box(b->card, 28, (CARD_H - DISC) / 2, DISC, DISC);
    lv_obj_set_style_radius(b->disc, DISC / 2, 0);
    lv_obj_set_style_bg_opa(b->disc, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(b->disc, lv_color_hex(C_CHIP), 0);
    b->icon = ui_label(b->disc, &font_icon64, C_DIM, "");
    lv_obj_center(b->icon);

    b->section = ui_label(b->card, &lv_font_montserrat_12, C_LABEL, section);
    lv_obj_set_style_text_letter_space(b->section, 1, 0);
    lv_obj_set_pos(b->section, TEXT_X, TEXT_Y);

    b->name = ui_label(b->card, &lv_font_montserrat_28, C_DIM, "");
    lv_label_set_long_mode(b->name, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_size(b->name, TEXT_W, lv_font_get_line_height(&lv_font_montserrat_28)); /* one line, "..." */
    lv_obj_set_pos(b->name, TEXT_X, TEXT_Y + 20);

    b->hint = ui_label(b->card, &lv_font_montserrat_14, C_LABEL, "");
    lv_label_set_long_mode(b->hint, LV_LABEL_LONG_MODE_DOTS); /* a long mic name: "...", not past the card */
    lv_obj_set_size(b->hint, TEXT_W, lv_font_get_line_height(&lv_font_montserrat_14));
    lv_obj_set_pos(b->hint, TEXT_X, TEXT_Y + 60);

    b->chips = ui_row(b->card, 8);
    lv_obj_set_pos(b->chips, TEXT_X, TEXT_Y + 94);
}

static void set_label(lv_obj_t *l, const char *text, uint32_t color)
{
    ui_set_text(l, text);
    ui_set_color(l, lv_color_hex(color));
}

/* An output's icon, in the disc (big) or a chip; monitor and Bluetooth live in the small add-on fonts. */
static void set_icon(lv_obj_t *l, out_icon_t kind, bool big, uint32_t color)
{
    bool extra = kind == OUT_HDMI || kind == OUT_BLUETOOTH;
    const lv_font_t *f = big ? (extra ? &font_icon64x : &font_icon64) : (extra ? &font_icon18x : &font_icon18);
    if (lv_obj_get_style_text_font(l, 0) != f) lv_obj_set_style_text_font(l, f, 0);
    set_label(l, kind == OUT_SPEAKER ? ICON_SPEAKER : kind == OUT_HDMI ? ICON_MONITOR
                 : kind == OUT_BLUETOOTH ? ICON_BLUETOOTH : ICON_HEADPHONES, color);
}

static void out_render(void)
{
    button_t *b = &out_btn;
    int n = have_audio ? audio.outs_n : 0;
    bool known = n > 0 && audio.out >= 0;
    set_icon(b->icon, known ? audio.outs[audio.out].icon : OUT_HEADPHONES, true, known ? C_ACCENT : C_DIM);
    if (!have_audio) {
        set_label(b->name, "waiting for PC", C_DIM);
        set_label(b->hint, "", C_DIM);
    } else if (n == 0) {
        set_label(b->name, "No audio output", C_DIM);
        set_label(b->hint, "", C_DIM);
    } else {
        set_label(b->name, known ? audio.outs[audio.out].name : "Other output", known ? C_WHITE : C_DIM);
        set_label(b->hint, n > 1 ? "tap to switch" : "", C_LABEL);
    }
    lv_obj_set_hidden(b->chips, n < 2);
    /* 2-4 outputs: a chip each; more: the current one (or the first) and "+N". The chips share the text column; from
     * three on, the names give way to icons. */
    int chips = n > CHIPS ? 1 : n;
    lv_obj_set_hidden(more_chip, n <= CHIPS);
    if (n > CHIPS) {
        char buf[12];
        snprintf(buf, sizeof(buf), "+%d", n - 1);
        ui_set_text(more_label, buf);
    }
    int name_w = n > CHIPS ? TEXT_W - 8 - 48 - 44 : (TEXT_W - (chips - 1) * 8) / (chips > 0 ? chips : 1) - 44;
    for (int i = 0; i < CHIPS; i++) {
        bool shown = i < chips;
        lv_obj_set_hidden(out_chip[i], !shown);
        if (!shown) continue;
        int o = chip_out[i] = n > CHIPS ? (known ? audio.out : 0) : i;
        lv_obj_set_hidden(out_chip_name[i], name_w < 48);
        lv_obj_set_style_max_width(out_chip_name[i], name_w, 0);
        bool on = o == audio.out;
        set_icon(out_chip_icon[i], audio.outs[o].icon, false, on ? C_WHITE : C_DIM);
        set_label(out_chip_name[i], audio.outs[o].name, on ? C_WHITE : C_DIM);
        lv_obj_set_style_bg_color(out_chip[i], lv_color_hex(on ? C_CHIP_PRESSED : C_CHIP), 0);
    }
}

static void mic_render(void)
{
    button_t *b = &mic_btn;
    int mic = have_audio ? audio.mic : -1;
    bool muted = mic == 1;
    const char *name = have_audio && audio.mic_name[0] ? audio.mic_name : "Microphone";
    char buf[48];
    if (!have_audio) {
        set_label(b->icon, ICON_MIC, C_DIM);
        set_label(b->name, "waiting for PC", C_DIM);
        set_label(b->hint, "", C_DIM);
    } else if (mic < 0) {
        set_label(b->icon, ICON_MIC_OFF, C_DIM);
        set_label(b->name, "No microphone", C_DIM);
        snprintf(buf, sizeof(buf), "%s unplugged", name);
        set_label(b->hint, audio.mic_name[0] ? buf : "", C_DIM);
    } else {
        set_label(b->icon, muted ? ICON_MIC_OFF : ICON_MIC, muted ? T_HOT : C_SOFT);
        set_label(b->name, muted ? "Mic muted" : "Mic live", muted ? T_HOT : C_WHITE);
        set_label(b->hint, muted ? "tap to unmute" : "tap to mute", C_LABEL);
    }
    /* 2 px of red: the 1 px border plus a 1 px outline outside it, so the contents never shift. */
    lv_obj_set_style_border_color(b->card, lv_color_hex(muted ? T_HOT : C_BORDER), 0);
    lv_obj_set_style_outline_color(b->card, lv_color_hex(T_HOT), 0);
    lv_obj_set_style_outline_width(b->card, muted ? 1 : 0, 0);
    ui_set_text(mic_chip_name, name);
    lv_obj_set_hidden(mic_chip, !have_audio || mic < 0);
    ui_mic_badge(muted);
}

static void next_output(void)
{
    if (audio.outs_n < 2) return;
    link_send("CMD out");
    audio.out = audio.out < 0 ? 0 : (audio.out + 1) % audio.outs_n; /* optimistic; the next X confirms */
    out_render();
}

/* A chip: that output (`CMD out <i>`); the "+N" chip: the next one, as a tap on the card. */
static void chip_clicked(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    if (!have_audio) return;
    if (i < 0) {
        next_output();
        return;
    }
    int o = chip_out[i];
    if (o == audio.out || o >= audio.outs_n) return;
    link_send("CMD out %d", o);
    audio.out = o;
    out_render();
}

static void clicked(lv_event_t *e)
{
    button_t *b = lv_event_get_user_data(e);
    if (!have_audio) return;
    if (b == &out_btn) {
        next_output();
    } else {
        if (audio.mic < 0) return;
        link_send("CMD mic");
        audio.mic = !audio.mic;
        mic_render();
    }
}

void controls_tile_build(lv_obj_t *tile)
{
    bar_create(tile);
    button_build(&out_btn, tile, CARD_Y, "AUDIO OUTPUT");
    for (int i = 0; i <= CHIPS; i++) {
        lv_obj_t *c = chip_box(out_btn.chips);
        lv_obj_set_clickable(c, true);
        lv_obj_set_ext_click_area(c, 4);
        lv_obj_set_style_bg_color(c, lv_color_hex(C_BORDER), LV_STATE_PRESSED);
        lv_obj_add_event_cb(c, chip_clicked, LV_EVENT_CLICKED, (void *)(intptr_t)(i < CHIPS ? i : -1));
        if (i == CHIPS) {
            more_chip = c;
            more_label = ui_label(c, &lv_font_montserrat_14, C_SOFT, "");
            break;
        }
        out_chip[i] = c;
        out_chip_icon[i] = ui_label(c, &font_icon18, C_DIM, ICON_HEADPHONES);
        out_chip_name[i] = ui_label(c, &lv_font_montserrat_14, C_DIM, "");
        lv_label_set_long_mode(out_chip_name[i], LV_LABEL_LONG_MODE_DOTS);
        lv_obj_set_height(out_chip_name[i], lv_font_get_line_height(&lv_font_montserrat_14));
    }

    button_build(&mic_btn, tile, CARD_Y + CARD_H + CARD_GAP, "MICROPHONE");
    mic_chip = chip_box(mic_btn.chips);
    mic_chip_name = ui_label(mic_chip, &lv_font_montserrat_14, C_DIM, "");
    lv_label_set_long_mode(mic_chip_name, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_style_max_width(mic_chip_name, TEXT_W - 20, 0); /* the chip's padding */
    lv_obj_set_height(mic_chip_name, lv_font_get_line_height(&lv_font_montserrat_14));

    out_render();
    mic_render();
}

void controls_tile_show(const audio_t *a)
{
    audio = *a;
    have_audio = true;
    out_render();
    mic_render();
}
