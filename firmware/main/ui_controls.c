/**
 * Tile 1: two big buttons fed by `X`, centred on the tile.
 *   Audio output: the current output's icon and name, the outputs as chips (the current one lit);
 *                 tap = `CMD out`, flipped optimistically to the next output.
 *   SoloCast mic: live = light-grey microphone; muted = microphone-off, label and card border in T_HOT
 *                 (the one approved colour outside temperatures); tap = `CMD mic`, toggled optimistically.
 * Until the first `X` both buttons are dimmed and say "waiting for PC". The next `X` confirms or corrects.
 * The brightness slider that sat under them (0.3.2-0.3.4) is on the settings tile since 0.3.5 (ui_settings.c).
 */
#include <string.h>
#include "ui_priv.h"

#define CARD_X 8
#define CARD_W 464
#define CARD_GAP 8
#define CARD_H 164
#define CARD_Y ((480 - 2 * CARD_H - CARD_GAP) / 2) /* the two cards centred on the tile */
#define TEXT_X 184
#define TEXT_Y ((CARD_H - 124) / 2) /* section, name, hint and chips are one 124 px block, centred */
#define TEXT_W 264
#define DISC 128

typedef struct {
    lv_obj_t *card, *disc, *icon, *section, *name, *hint, *chips;
} button_t;

static button_t out_btn, mic_btn;
static lv_obj_t *out_chip[OUT_MAX], *out_chip_icon[OUT_MAX], *out_chip_name[OUT_MAX];
static lv_obj_t *mic_chip;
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
    lv_obj_set_pos(b->hint, TEXT_X, TEXT_Y + 60);

    b->chips = ui_row(b->card, 8);
    lv_obj_set_pos(b->chips, TEXT_X, TEXT_Y + 94);
}

static void set_label(lv_obj_t *l, const char *text, uint32_t color)
{
    ui_set_text(l, text);
    ui_set_color(l, lv_color_hex(color));
}

static void out_render(void)
{
    button_t *b = &out_btn;
    bool known = have_audio && audio.out >= 0;
    bool speaker = known && audio.outs[audio.out].speaker;
    set_label(b->icon, speaker ? ICON_SPEAKER : ICON_HEADPHONES, known ? C_ACCENT : C_DIM);
    if (!have_audio) {
        set_label(b->name, "waiting for PC", C_DIM);
        set_label(b->hint, "", C_DIM);
    } else if (audio.outs_n == 0) {
        set_label(b->name, "No outputs", C_DIM);
        set_label(b->hint, "none configured on the PC", C_DIM);
    } else {
        set_label(b->name, known ? audio.outs[audio.out].name : "Other output", known ? C_WHITE : C_DIM);
        set_label(b->hint, "tap to switch", C_LABEL);
    }
    lv_obj_set_hidden(b->chips, !have_audio || audio.outs_n == 0);
    /* Chips share the text column; with more than two outputs the names give way to icons only. */
    int n = audio.outs_n > 0 ? audio.outs_n : 1;
    int name_w = (TEXT_W - (n - 1) * 8) / n - 44;
    for (int i = 0; i < OUT_MAX; i++) {
        bool shown = have_audio && i < audio.outs_n;
        lv_obj_set_hidden(out_chip[i], !shown);
        if (!shown) continue;
        lv_obj_set_hidden(out_chip_name[i], name_w < 48);
        lv_obj_set_style_max_width(out_chip_name[i], name_w, 0);
        bool on = i == audio.out;
        set_label(out_chip_icon[i], audio.outs[i].speaker ? ICON_SPEAKER : ICON_HEADPHONES, on ? C_WHITE : C_DIM);
        set_label(out_chip_name[i], audio.outs[i].name, on ? C_WHITE : C_DIM);
        lv_obj_set_style_bg_color(out_chip[i], lv_color_hex(on ? C_CHIP_PRESSED : C_CHIP), 0);
    }
}

static void mic_render(void)
{
    button_t *b = &mic_btn;
    int mic = have_audio ? audio.mic : -1;
    bool muted = mic == 1;
    if (!have_audio) {
        set_label(b->icon, ICON_MIC, C_DIM);
        set_label(b->name, "waiting for PC", C_DIM);
        set_label(b->hint, "", C_DIM);
    } else if (mic < 0) {
        set_label(b->icon, ICON_MIC_OFF, C_DIM);
        set_label(b->name, "Mic not found", C_DIM);
        set_label(b->hint, "SoloCast unplugged", C_DIM);
    } else {
        set_label(b->icon, muted ? ICON_MIC_OFF : ICON_MIC, muted ? T_HOT : C_SOFT);
        set_label(b->name, muted ? "Mic muted" : "Mic live", muted ? T_HOT : C_WHITE);
        set_label(b->hint, muted ? "tap to unmute" : "tap to mute", C_LABEL);
    }
    /* 2 px of red: the 1 px border plus a 1 px outline outside it, so the contents never shift. */
    lv_obj_set_style_border_color(b->card, lv_color_hex(muted ? T_HOT : C_BORDER), 0);
    lv_obj_set_style_outline_color(b->card, lv_color_hex(T_HOT), 0);
    lv_obj_set_style_outline_width(b->card, muted ? 1 : 0, 0);
    lv_obj_set_hidden(mic_chip, !have_audio || mic < 0);
    ui_mic_badge(muted);
}

static void clicked(lv_event_t *e)
{
    button_t *b = lv_event_get_user_data(e);
    if (!have_audio) return;
    if (b == &out_btn) {
        if (audio.outs_n == 0) return;
        link_send("CMD out");
        audio.out = audio.out < 0 ? 0 : (audio.out + 1) % audio.outs_n; /* optimistic; the next X confirms */
        out_render();
    } else {
        if (audio.mic < 0) return;
        link_send("CMD mic");
        audio.mic = !audio.mic;
        mic_render();
    }
}

void controls_tile_build(lv_obj_t *tile)
{
    button_build(&out_btn, tile, CARD_Y, "AUDIO OUTPUT");
    for (int i = 0; i < OUT_MAX; i++) {
        out_chip[i] = chip_box(out_btn.chips);
        out_chip_icon[i] = ui_label(out_chip[i], &font_icon18, C_DIM, ICON_HEADPHONES);
        out_chip_name[i] = ui_label(out_chip[i], &lv_font_montserrat_14, C_DIM, "");
        lv_label_set_long_mode(out_chip_name[i], LV_LABEL_LONG_MODE_DOTS);
        lv_obj_set_height(out_chip_name[i], lv_font_get_line_height(&lv_font_montserrat_14));
    }

    button_build(&mic_btn, tile, CARD_Y + CARD_H + CARD_GAP, "MICROPHONE");
    mic_chip = chip_box(mic_btn.chips);
    ui_label(mic_chip, &lv_font_montserrat_14, C_DIM, "HyperX SoloCast");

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
