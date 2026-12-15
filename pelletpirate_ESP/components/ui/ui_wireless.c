// WIRELESS PROBES — LCD admission screen (Settings > WIRELESS PROBES).
//
// Spec §3 model: discovery never stops (scanning IS the data link); this
// screen is the admission gate. Layout:
//
//   ACTIVE                       (bound probes; click = FORGET)
//     W1  10021721  72°  -35dB
//   DETECTED                     (admissible unbound serials; click = ADD)
//     10022129  71°  -28dB
//   Main
//
// Ghosts (the Display's own MeatNet beacon) are filtered by the firmware
// and never listed. Forgetting is cheap to undo — the W number stays
// reserved to the serial, so re-adding restores the same label.
//
// Direct encoder mode: rotate moves the highlight, click acts on the row.
// The lists refresh every 2s (probes wake/sleep while you watch).

#include "ui_wireless.h"
#include "ui_settings.h"
#include "ui.h"
#include "ui_styles.h"
#include "grill_state.h"
#include "combustion.h"
#include "encoder.h"
#include "esp_log.h"
#include <stdio.h>

static const char *TAG = "ui_wless";

#define MAX_ROWS (NUM_WIRELESS_PROBES + 8 + 1)   // bound + found + Main
#define ROW_H 30

static lv_obj_t *s_screen;
static lv_timer_t *s_timer;
static lv_timer_t *s_refresh_timer;

static lv_obj_t *s_lbl_active_hdr, *s_lbl_found_hdr, *s_lbl_hint;
static lv_obj_t *s_rows[MAX_ROWS];
static lv_obj_t *s_row_lbls[MAX_ROWS];

typedef struct {
    enum { ROW_BOUND, ROW_FOUND, ROW_MAIN } kind;
    uint32_t serial;
    uint8_t wnum;
} row_action_t;
static row_action_t s_actions[MAX_ROWS];
static int s_row_count;
static int s_cursor;

static void update_highlight(void)
{
    for (int i = 0; i < MAX_ROWS; i++) {
        bool f = (i == s_cursor && i < s_row_count);
        lv_obj_set_style_bg_color(s_rows[i],
            f ? UI_COLOR_ACCENT : lv_color_hex(0x000000), 0);
        if (s_row_lbls[i])
            lv_obj_set_style_text_color(s_row_lbls[i],
                f ? lv_color_hex(0x000000) : lv_color_hex(0xFFFFFF), 0);
    }
}

static void refresh_lists(void)
{
    combustion_probe_info_t bound[NUM_WIRELESS_PROBES], found[8];
    int nb = combustion_get_bound(bound, NUM_WIRELESS_PROBES);
    int nf = combustion_get_discovered(found, 8);

    int y = 60;
    int r = 0;
    char buf[48];

    lv_obj_set_pos(s_lbl_active_hdr, 8, y);
    y += 22;
    if (nb == 0) {
        // keep the header meaningful with an inert "none" row? No row —
        // the header alone reads fine; nothing to click.
    }
    for (int i = 0; i < nb && r < MAX_ROWS - 1; i++, r++) {
        if (bound[i].age_s < 0) {
            snprintf(buf, sizeof(buf), "W%u  %08lX  not seen",
                     bound[i].wnum, (unsigned long)bound[i].serial);
        } else if (!bound[i].online) {
            snprintf(buf, sizeof(buf), "W%u  %08lX  offline %ds",
                     bound[i].wnum, (unsigned long)bound[i].serial,
                     bound[i].age_s);
        } else {
            snprintf(buf, sizeof(buf), "W%u  %08lX  %d\xC2\xB0  %ddB%s",
                     bound[i].wnum, (unsigned long)bound[i].serial,
                     (int)bound[i].core_f, bound[i].rssi,
                     bound[i].batt_low ? " BATT" : "");
        }
        lv_label_set_text(s_row_lbls[r], buf);
        lv_obj_set_pos(s_rows[r], 4, y);
        lv_obj_clear_flag(s_rows[r], LV_OBJ_FLAG_HIDDEN);
        s_actions[r].kind = ROW_BOUND;
        s_actions[r].serial = bound[i].serial;
        s_actions[r].wnum = bound[i].wnum;
        y += ROW_H;
    }

    y += 10;
    lv_obj_set_pos(s_lbl_found_hdr, 8, y);
    y += 22;
    for (int i = 0; i < nf && r < MAX_ROWS - 1; i++, r++) {
        if (found[i].wnum > 0) {   // the W number the next ADD will assign
            snprintf(buf, sizeof(buf), "%08lX  %d\xC2\xB0  %ddB  ADD (W%u)",
                     (unsigned long)found[i].serial, (int)found[i].core_f,
                     found[i].rssi, found[i].wnum);
        } else {
            snprintf(buf, sizeof(buf), "%08lX  %d\xC2\xB0  %ddB  ADD",
                     (unsigned long)found[i].serial, (int)found[i].core_f,
                     found[i].rssi);
        }
        lv_label_set_text(s_row_lbls[r], buf);
        lv_obj_set_pos(s_rows[r], 4, y);
        lv_obj_clear_flag(s_rows[r], LV_OBJ_FLAG_HIDDEN);
        s_actions[r].kind = ROW_FOUND;
        s_actions[r].serial = found[i].serial;
        s_actions[r].wnum = found[i].wnum;
        y += ROW_H;
    }
    if (nf == 0) {
        lv_label_set_text(s_lbl_hint,
            "Nothing new heard - wake a probe\noff its charger to add it");
        lv_obj_set_pos(s_lbl_hint, 8, y);
        lv_obj_clear_flag(s_lbl_hint, LV_OBJ_FLAG_HIDDEN);
        y += 40;
    } else {
        lv_obj_add_flag(s_lbl_hint, LV_OBJ_FLAG_HIDDEN);
    }

    // Main row last
    y += 10;
    lv_label_set_text(s_row_lbls[r], "Main");
    lv_obj_set_pos(s_rows[r], 4, y);
    lv_obj_clear_flag(s_rows[r], LV_OBJ_FLAG_HIDDEN);
    s_actions[r].kind = ROW_MAIN;
    r++;

    for (int i = r; i < MAX_ROWS; i++)
        lv_obj_add_flag(s_rows[i], LV_OBJ_FLAG_HIDDEN);

    s_row_count = r;
    if (s_cursor >= r) s_cursor = r - 1;
    update_highlight();
}

static void go_back(void)
{
    if (s_timer) { lv_timer_delete(s_timer); s_timer = NULL; }
    if (s_refresh_timer) { lv_timer_delete(s_refresh_timer); s_refresh_timer = NULL; }
    ui_encoder_set_direct(false);
    s_screen = NULL;
    ui_load_screen(ui_settings_create());
}

static void timer_cb(lv_timer_t *t)
{
    if (!s_screen) return;
    if (ui_encoder_swallowed()) {
        encoder_get_diff(); encoder_get_button_event();
        return;
    }
    int diff = encoder_get_diff();
    encoder_btn_event_t btn = encoder_get_button_event();

    if (diff != 0) {
        s_cursor += (diff > 0) ? 1 : -1;
        if (s_cursor < 0) s_cursor = 0;
        if (s_cursor >= s_row_count) s_cursor = s_row_count - 1;
        update_highlight();
    }
    if (btn == ENCODER_BTN_LONG) { go_back(); return; }
    if (btn == ENCODER_BTN_SHORT && s_cursor < s_row_count) {
        row_action_t *a = &s_actions[s_cursor];
        switch (a->kind) {
        case ROW_MAIN:
            go_back();
            return;
        case ROW_FOUND: {
            int slot = combustion_activate(a->serial);
            ESP_LOGI(TAG, "activate %08lX -> %d", (unsigned long)a->serial, slot);
            refresh_lists();
            break;
        }
        case ROW_BOUND:
            combustion_forget(a->serial);
            ESP_LOGI(TAG, "forgot W%u", a->wnum);
            refresh_lists();
            break;
        }
    }
}

static void refresh_timer_cb(lv_timer_t *t)
{
    if (s_screen) refresh_lists();
}

lv_obj_t *ui_wireless_create(void)
{
    s_screen = lv_obj_create(NULL);
    lv_obj_remove_style_all(s_screen);
    lv_obj_set_size(s_screen, 320, 480);
    lv_obj_set_style_bg_color(s_screen, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_screen, LV_OPA_COVER, 0);
    lv_obj_clear_flag(s_screen, LV_OBJ_FLAG_SCROLLABLE);

    lv_group_t *g = lv_group_get_default();
    if (g) lv_group_remove_all_objs(g);

    lv_obj_t *lbl = lv_label_create(s_screen);
    lv_label_set_text(lbl, "WIRELESS PROBES");
    lv_obj_set_style_text_font(lbl, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(lbl, UI_COLOR_ACCENT, 0);
    lv_obj_set_pos(lbl, 8, 4);

    lv_obj_t *sub = lv_label_create(s_screen);
    lv_label_set_text(sub, "Click: ADD a detected probe / FORGET an active one");
    lv_obj_set_style_text_font(sub, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(sub, UI_COLOR_TEXT_DIM, 0);
    lv_obj_set_pos(sub, 8, 32);

    s_lbl_active_hdr = lv_label_create(s_screen);
    lv_label_set_text(s_lbl_active_hdr, "ACTIVE");
    lv_obj_set_style_text_font(s_lbl_active_hdr, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(s_lbl_active_hdr, UI_COLOR_ACCENT2, 0);

    s_lbl_found_hdr = lv_label_create(s_screen);
    lv_label_set_text(s_lbl_found_hdr, "DETECTED");
    lv_obj_set_style_text_font(s_lbl_found_hdr, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(s_lbl_found_hdr, UI_COLOR_ACCENT2, 0);

    s_lbl_hint = lv_label_create(s_screen);
    lv_obj_set_style_text_font(s_lbl_hint, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_lbl_hint, UI_COLOR_TEXT_DIM, 0);
    lv_obj_add_flag(s_lbl_hint, LV_OBJ_FLAG_HIDDEN);

    for (int i = 0; i < MAX_ROWS; i++) {
        s_rows[i] = lv_obj_create(s_screen);
        lv_obj_remove_style_all(s_rows[i]);
        lv_obj_set_size(s_rows[i], 312, ROW_H - 2);
        lv_obj_set_style_bg_color(s_rows[i], lv_color_hex(0x000000), 0);
        lv_obj_set_style_bg_opa(s_rows[i], LV_OPA_COVER, 0);
        lv_obj_set_style_radius(s_rows[i], 4, 0);
        lv_obj_clear_flag(s_rows[i], LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(s_rows[i], LV_OBJ_FLAG_HIDDEN);

        s_row_lbls[i] = lv_label_create(s_rows[i]);
        lv_obj_set_style_text_font(s_row_lbls[i], &lv_font_montserrat_16, 0);
        lv_obj_set_style_text_color(s_row_lbls[i], lv_color_hex(0xFFFFFF), 0);
        lv_obj_align(s_row_lbls[i], LV_ALIGN_LEFT_MID, 6, 0);
    }

    s_cursor = 0;
    s_row_count = 0;
    refresh_lists();

    ui_encoder_set_direct(true);
    encoder_get_button_event();
    encoder_get_diff();
    s_timer = lv_timer_create(timer_cb, 80, NULL);
    s_refresh_timer = lv_timer_create(refresh_timer_cb, 2000, NULL);

    return s_screen;
}
