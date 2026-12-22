// In Cook Dashboard — dynamic probe roster (spec §7, locked 2026-12-12,
// roster model revised 2026-12-14).
//
// Layout: top status block (MODE / PELLETS / FAN-AUG-IGN pills), one-line
// hero (big grill temp → target, follows the PID source), then a 2×3 grid
// of probe CARDS filled by the active roster — wireless first (W order),
// then wired (jack order). No static "not set" rows: a card exists because
// its probe is reporting or configured. A configured probe that goes dark
// grays out (the LOST alarm rings elsewhere) — it never silently vanishes.
//
// Card anatomy (3-row telegram — the web gets the expanded version):
//   row 1: "W1 Brisket"            (label + meat; RSSI/batt glyphs right)
//   row 2: "163°→203°  ET 2:40"    (current → target → est)
//   row 3: "120° Whiskey Shot"     (action alarm temp + name, red)
//
// Nav: rotate = Target → cards → Main. More than 6 active probes pages the
// grid as focus walks past the edge (never auto-cycles). Click a card to
// configure that probe; click Target to adjust; long-press = Main.

#include "ui_dashboard.h"
#include "ui_main_menu.h"
#include "ui_cook_mode.h"
#include "ui_set_probes.h"
#include "ui.h"
#include "ui_styles.h"
#include "grill_state.h"
#include "combustion.h"
#include "encoder.h"
#include "esp_log.h"
#include "esp_timer.h"
#include <stdio.h>
#include <time.h>

static const char *TAG = "ui_dash";

#define CARDS_ON_SCREEN 6
#define CARD_W 154
#define CARD_H 88
#define CARD_X0 4
#define CARD_Y0 118
#define CARD_XPITCH 158
#define CARD_YPITCH 94

static lv_obj_t *s_screen;
static lv_obj_t *s_lbl_mode;
static lv_obj_t *s_lbl_pellets;
static lv_obj_t *s_lbl_act[3];      // FAN/AUG/IGN status, top-right
static lv_obj_t *s_hero;            // focus target for grill-target adjust
static lv_obj_t *s_lbl_current;
static lv_obj_t *s_lbl_target;
static lv_obj_t *s_lbl_adjust;
static lv_obj_t *s_lbl_page;        // "1/2" when the roster overflows
static lv_obj_t *s_lbl_noprobes;
static lv_obj_t *s_lbl_next_goal;
static lv_obj_t *s_lbl_cook_start;
static lv_obj_t *s_btn_main;
static lv_obj_t *s_btn_mode;        // Mode/Shutdown — one click from the
                                    // dashboard (wife-test item 15)

typedef struct {
    lv_obj_t *card;
    lv_obj_t *lbl_name;
    lv_obj_t *lbl_glyph;    // wireless: signal/battery, right of row 1
    lv_obj_t *lbl_temps;    // row 2
    lv_obj_t *lbl_alarm;    // row 3
} probe_card_t;

static probe_card_t s_cards[CARDS_ON_SCREEN];

// Focus walk: 0 = target hero, 1..roster_count = cards, last = Main
#define DASH_FOCUS_TARGET 0
typedef enum { DASH_MODE_NAV, DASH_MODE_ADJUST } dash_mode_t;

static int s_focus;
static dash_mode_t s_mode;
static int s_adj_target;
static lv_timer_t *s_enc_timer = NULL;

// Pre-press jiggle undo (wife-test item 13): pushing the knob can turn it
// a detent just before the click lands — remember what the last rotation
// changed, and a click within the window restores it first.
#define ROT_UNDO_WINDOW_US (300 * 1000)
static int64_t s_rot_us = 0;
static int s_rot_prev_focus = -1;    // NAV: focus before the last rotation
static int s_rot_prev_target = -1;   // ADJUST: target before the last rotation

// ADJUST-mode safety (item 14): inactivity auto-cancels without committing
#define ADJUST_IDLE_EXIT_US (10LL * 1000 * 1000)
static int64_t s_adj_last_act_us = 0;
// Velocity step (item 10): a deliberate single detent moves 1°, a fast
// spin moves 5°/detent — fine control and fast travel from one knob
#define ADJ_FAST_DETENT_US (500 * 1000)
static int64_t s_adj_last_rot_us = 0;

// Active roster snapshot, rebuilt each update. slot >= 0 = a real probe
// slot; slot < 0 = a DETECTED wireless probe not yet activated — it joins
// the grid as a click-to-add card (admission happens where you look).
typedef struct {
    int slot;
    uint32_t serial;    // detected entries only
    float core_f;
    uint8_t wnum;       // reserved W label (0 = brand new)
} roster_ent_t;
static roster_ent_t s_roster[NUM_MEAT_PROBES + NUM_WIRELESS_PROBES];
static int s_roster_count;

// Discovered-probe cache: combustion_get_discovered hits NVS (reserved-W
// lookups), so refresh at 1 Hz, not every 16 ms LVGL pass
static combustion_probe_info_t s_disc[NUM_WIRELESS_PROBES];
static int s_disc_count;
static int64_t s_disc_last_us;

static void go_main_direct(void)
{
    if (s_enc_timer) { lv_timer_delete(s_enc_timer); s_enc_timer = NULL; }
    ui_encoder_set_direct(false);
    s_screen = NULL;
    lv_obj_t *menu = ui_main_menu_create();
    ui_load_screen(menu);
}

static void open_probe_setup(int slot)
{
    if (s_enc_timer) { lv_timer_delete(s_enc_timer); s_enc_timer = NULL; }
    ui_encoder_set_direct(false);
    s_screen = NULL;
    ui_load_screen(ui_set_probes_create_for(slot));
}

static int focus_main_index(void) { return s_roster_count + 1; }
static int focus_mode_index(void) { return s_roster_count + 2; }
static int cur_page(void)
{
    if (s_focus >= 1 && s_focus <= s_roster_count)
        return (s_focus - 1) / CARDS_ON_SCREEN;
    return 0;
}

static void open_cook_mode(void)
{
    if (s_enc_timer) { lv_timer_delete(s_enc_timer); s_enc_timer = NULL; }
    ui_encoder_set_direct(false);
    s_screen = NULL;
    ui_load_screen(ui_cook_mode_create());
}

static void update_adjust_display(void)
{
    char buf[32];
    snprintf(buf, sizeof(buf), "< -5\xC2\xB0   %d\xC2\xB0""F   +5\xC2\xB0 >", s_adj_target);
    lv_label_set_text(s_lbl_adjust, buf);
}

static void update_focus_visual(void)
{
    if (s_mode == DASH_MODE_ADJUST) {
        lv_obj_add_flag(s_lbl_current, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_lbl_target, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(s_lbl_adjust, LV_OBJ_FLAG_HIDDEN);
        update_adjust_display();
        lv_obj_set_style_bg_color(s_btn_main, lv_color_hex(0x000000), 0);
        return;
    }

    lv_obj_clear_flag(s_lbl_current, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(s_lbl_target, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_lbl_adjust, LV_OBJ_FLAG_HIDDEN);

    lv_obj_set_style_border_opa(s_hero,
        s_focus == DASH_FOCUS_TARGET ? LV_OPA_COVER : LV_OPA_TRANSP, 0);

    // Card borders (focus + alarm state) are painted exclusively by
    // ui_dashboard_update — it runs every LVGL pass and was clobbering
    // anything set here within 16 ms (the invisible-focus bug).

    lv_obj_set_style_bg_color(s_btn_main,
        s_focus == focus_main_index() ? UI_COLOR_ACCENT : lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_color(s_btn_mode,
        s_focus == focus_mode_index() ? UI_COLOR_ACCENT : lv_color_hex(0x000000), 0);
}

static void dash_encoder_timer_cb(lv_timer_t *timer)
{
    if (!s_screen) return;
    if (ui_encoder_swallowed()) {   // alarm-ack gesture owns the encoder
        encoder_get_diff(); encoder_get_button_event();
        return;
    }
    int diff = encoder_get_diff();
    encoder_btn_event_t btn = encoder_get_button_event();
    int64_t now = esp_timer_get_time();

    if (s_mode == DASH_MODE_NAV) {
        if (diff != 0) {
            int prev_page = cur_page();
            s_rot_prev_focus = s_focus;
            s_rot_us = now;
            s_focus += (diff > 0) ? 1 : -1;
            if (s_focus < 0) s_focus = 0;
            if (s_focus > focus_mode_index()) s_focus = focus_mode_index();
            if (cur_page() != prev_page) ui_dashboard_update();  // page flip
            update_focus_visual();
        }
        if (btn == ENCODER_BTN_SHORT) {
            // Press-jiggle undo: a rotation just before the click moved
            // focus — the click means the item the user was LOOKING at
            if (s_rot_prev_focus >= 0 && now - s_rot_us < ROT_UNDO_WINDOW_US) {
                s_focus = s_rot_prev_focus;
                ui_dashboard_update();
                update_focus_visual();
            }
            s_rot_prev_focus = -1;
            if (s_focus == DASH_FOCUS_TARGET) {
                s_mode = DASH_MODE_ADJUST;
                s_adj_last_act_us = now;
                update_focus_visual();
            } else if (s_focus >= 1 && s_focus <= s_roster_count) {
                roster_ent_t *re = &s_roster[s_focus - 1];
                if (re->slot >= 0) {
                    open_probe_setup(re->slot); return;
                }
                // Detected card: one click activates (spec §3 admission)
                int slot = combustion_activate(re->serial);
                ESP_LOGI(TAG, "dashboard activate %08lX -> slot %d",
                         (unsigned long)re->serial, slot);
                s_disc_last_us = 0;          // force a discovered refresh
                ui_dashboard_update();
                update_focus_visual();
            } else if (s_focus == focus_mode_index()) {
                open_cook_mode(); return;    // Shutdown one click away
            } else {
                go_main_direct(); return;
            }
        }
        if (btn == ENCODER_BTN_LONG) go_main_direct();
    } else {
        // ADJUST mode
        if (diff != 0) {
            // Velocity step: deliberate detents = 1°, a fast spin = 5°
            int step = (now - s_adj_last_rot_us > ADJ_FAST_DETENT_US) ? 1 : 5;
            s_adj_last_rot_us = now;
            s_adj_last_act_us = now;
            s_rot_prev_target = s_adj_target;
            s_rot_us = now;
            s_adj_target += diff * step;
            if (s_adj_target < TARGET_TEMP_MIN) s_adj_target = TARGET_TEMP_MIN;
            if (s_adj_target > TARGET_TEMP_MAX) s_adj_target = TARGET_TEMP_MAX;
            update_adjust_display();
        }
        if (btn == ENCODER_BTN_SHORT) {
            // Press-jiggle undo: commit the number the user was looking at
            if (s_rot_prev_target >= 0 && now - s_rot_us < ROT_UNDO_WINDOW_US) {
                s_adj_target = s_rot_prev_target;
            }
            s_rot_prev_target = -1;
            ESP_LOGI(TAG, "Target confirmed: %d", s_adj_target);
            grill_state_lock();
            grill_state_get()->grill_target = s_adj_target;
            grill_state_save_to_nvs();
            grill_state_unlock();
            s_mode = DASH_MODE_NAV;
            update_focus_visual();
        } else if (btn == ENCODER_BTN_LONG ||
                   now - s_adj_last_act_us > ADJUST_IDLE_EXIT_US) {
            // Cancel: hold backs out of adjust WITHOUT committing (wife-test
            // item 14 — it used to warp to the main menu), and walking away
            // auto-cancels so a stray click can't strand the dashboard here
            grill_state_lock();
            s_adj_target = grill_state_get()->grill_target;   // revert
            grill_state_unlock();
            s_rot_prev_target = -1;
            s_mode = DASH_MODE_NAV;
            update_focus_visual();
        }
    }
}

lv_obj_t *ui_dashboard_create(void)
{
    s_screen = lv_obj_create(NULL);
    lv_obj_remove_style_all(s_screen);
    lv_obj_set_size(s_screen, 320, 480);
    lv_obj_set_style_bg_color(s_screen, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_screen, LV_OPA_COVER, 0);
    lv_obj_clear_flag(s_screen, LV_OBJ_FLAG_SCROLLABLE);

    grill_state_lock();
    s_adj_target = grill_state_get()->grill_target;
    grill_state_unlock();

    s_mode = DASH_MODE_NAV;
    s_focus = DASH_FOCUS_TARGET;
    s_roster_count = 0;

    int y = 2;

    // Top block: MODE / PELLETS titles + FAN/AUG/IGN pills (unchanged)
    lv_obj_t *title = lv_label_create(s_screen);
    lv_label_set_text(title, "MODE");
    lv_obj_set_style_text_font(title, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(title, UI_COLOR_TEXT_DIM, 0);
    lv_obj_set_pos(title, 8, y);

    title = lv_label_create(s_screen);
    lv_label_set_text(title, "PELLETS");
    lv_obj_set_style_text_font(title, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(title, UI_COLOR_TEXT_DIM, 0);
    lv_obj_align(title, LV_ALIGN_TOP_RIGHT, -8 - 3 * 46, y);

    static const char *act_names[3] = { "FAN", "AUG", "IGN" };
    for (int i = 0; i < 3; i++) {
        s_lbl_act[i] = lv_label_create(s_screen);
        lv_label_set_text(s_lbl_act[i], act_names[i]);
        lv_obj_set_style_text_font(s_lbl_act[i], &lv_font_montserrat_16, 0);
        lv_obj_set_style_text_color(s_lbl_act[i], UI_COLOR_TEXT_DIM, 0);
        lv_obj_align(s_lbl_act[i], LV_ALIGN_TOP_RIGHT, -8 - (2 - i) * 46, y);
    }
    y += 16;

    s_lbl_mode = lv_label_create(s_screen);
    lv_obj_set_style_text_font(s_lbl_mode, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(s_lbl_mode, UI_COLOR_ACCENT, 0);
    lv_obj_set_pos(s_lbl_mode, 8, y);

    s_lbl_pellets = lv_label_create(s_screen);
    lv_obj_set_style_text_font(s_lbl_pellets, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(s_lbl_pellets, UI_COLOR_TEXT_DIM, 0);
    lv_label_set_text(s_lbl_pellets, "");
    lv_obj_align(s_lbl_pellets, LV_ALIGN_TOP_RIGHT, -8 - 3 * 46, y);
    y += 24;

    // Hero: one line — big current temp → target. Whole line is the focus
    // target for grill-target adjustment.
    s_hero = lv_obj_create(s_screen);
    lv_obj_remove_style_all(s_hero);
    lv_obj_set_size(s_hero, 304, 66);
    lv_obj_set_pos(s_hero, 8, y);
    lv_obj_set_style_radius(s_hero, 6, 0);
    lv_obj_set_style_border_width(s_hero, 2, 0);
    lv_obj_set_style_border_color(s_hero, UI_COLOR_ACCENT, 0);
    lv_obj_set_style_border_opa(s_hero, LV_OPA_TRANSP, 0);
    lv_obj_clear_flag(s_hero, LV_OBJ_FLAG_SCROLLABLE);

    s_lbl_current = lv_label_create(s_hero);
    lv_obj_set_style_text_font(s_lbl_current, &lv_font_montserrat_48, 0);
    lv_obj_set_style_text_color(s_lbl_current, lv_color_hex(0xFFFFFF), 0);
    lv_obj_align(s_lbl_current, LV_ALIGN_LEFT_MID, 10, 0);
    lv_label_set_text(s_lbl_current, "--");

    s_lbl_target = lv_label_create(s_hero);
    lv_obj_set_style_text_font(s_lbl_target, &lv_font_montserrat_28, 0);
    lv_obj_set_style_text_color(s_lbl_target, UI_COLOR_ACCENT, 0);
    lv_obj_align(s_lbl_target, LV_ALIGN_RIGHT_MID, -10, 2);
    lv_label_set_text(s_lbl_target, "");

    s_lbl_adjust = lv_label_create(s_hero);
    lv_obj_set_style_text_font(s_lbl_adjust, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(s_lbl_adjust, UI_COLOR_GREEN, 0);
    lv_obj_center(s_lbl_adjust);
    lv_obj_add_flag(s_lbl_adjust, LV_OBJ_FLAG_HIDDEN);

    // 2×3 probe card grid
    for (int i = 0; i < CARDS_ON_SCREEN; i++) {
        int cx = CARD_X0 + (i % 2) * CARD_XPITCH;
        int cy = CARD_Y0 + (i / 2) * CARD_YPITCH;

        s_cards[i].card = lv_obj_create(s_screen);
        lv_obj_remove_style_all(s_cards[i].card);
        lv_obj_set_size(s_cards[i].card, CARD_W, CARD_H);
        lv_obj_set_pos(s_cards[i].card, cx, cy);
        lv_obj_set_style_radius(s_cards[i].card, 6, 0);
        lv_obj_set_style_border_width(s_cards[i].card, 1, 0);
        lv_obj_set_style_border_color(s_cards[i].card, lv_color_hex(0x333333), 0);
        lv_obj_set_style_bg_color(s_cards[i].card, lv_color_hex(0x000000), 0);
        lv_obj_set_style_bg_opa(s_cards[i].card, LV_OPA_COVER, 0);
        lv_obj_set_style_pad_left(s_cards[i].card, 6, 0);
        lv_obj_set_style_pad_right(s_cards[i].card, 6, 0);
        lv_obj_clear_flag(s_cards[i].card, LV_OBJ_FLAG_SCROLLABLE);

        s_cards[i].lbl_name = lv_label_create(s_cards[i].card);
        lv_obj_set_style_text_font(s_cards[i].lbl_name, &lv_font_montserrat_16, 0);
        lv_obj_set_style_text_color(s_cards[i].lbl_name, lv_color_hex(0xFFFFFF), 0);
        lv_label_set_long_mode(s_cards[i].lbl_name, LV_LABEL_LONG_CLIP);
        lv_obj_set_width(s_cards[i].lbl_name, 108);
        lv_obj_set_pos(s_cards[i].lbl_name, 0, 6);

        s_cards[i].lbl_glyph = lv_label_create(s_cards[i].card);
        lv_obj_set_style_text_font(s_cards[i].lbl_glyph, &lv_font_montserrat_14, 0);
        lv_obj_set_style_text_color(s_cards[i].lbl_glyph, UI_COLOR_TEXT_DIM, 0);
        lv_obj_align(s_cards[i].lbl_glyph, LV_ALIGN_TOP_RIGHT, 0, 7);
        lv_label_set_text(s_cards[i].lbl_glyph, "");

        s_cards[i].lbl_temps = lv_label_create(s_cards[i].card);
        lv_obj_set_style_text_font(s_cards[i].lbl_temps, &lv_font_montserrat_20, 0);
        lv_obj_set_style_text_color(s_cards[i].lbl_temps, lv_color_hex(0xFFFFFF), 0);
        lv_label_set_long_mode(s_cards[i].lbl_temps, LV_LABEL_LONG_CLIP);
        lv_obj_set_width(s_cards[i].lbl_temps, 142);
        lv_obj_set_pos(s_cards[i].lbl_temps, 0, 32);

        s_cards[i].lbl_alarm = lv_label_create(s_cards[i].card);
        lv_obj_set_style_text_font(s_cards[i].lbl_alarm, &lv_font_montserrat_14, 0);
        lv_obj_set_style_text_color(s_cards[i].lbl_alarm, UI_COLOR_RED, 0);
        lv_label_set_long_mode(s_cards[i].lbl_alarm, LV_LABEL_LONG_CLIP);
        lv_obj_set_width(s_cards[i].lbl_alarm, 142);
        lv_obj_set_pos(s_cards[i].lbl_alarm, 0, 62);

        lv_obj_add_flag(s_cards[i].card, LV_OBJ_FLAG_HIDDEN);
    }

    s_lbl_noprobes = lv_label_create(s_screen);
    lv_label_set_text(s_lbl_noprobes,
                      "No probes active\nPlug one in or wake a wireless probe");
    lv_obj_set_style_text_font(s_lbl_noprobes, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(s_lbl_noprobes, UI_COLOR_TEXT_DIM, 0);
    lv_obj_set_style_text_align(s_lbl_noprobes, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_lbl_noprobes, LV_ALIGN_TOP_MID, 0, CARD_Y0 + 60);
    lv_obj_add_flag(s_lbl_noprobes, LV_OBJ_FLAG_HIDDEN);

    s_lbl_page = lv_label_create(s_screen);
    lv_obj_set_style_text_font(s_lbl_page, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_lbl_page, UI_COLOR_TEXT_DIM, 0);
    lv_obj_align(s_lbl_page, LV_ALIGN_BOTTOM_MID, 0, -26);
    lv_label_set_text(s_lbl_page, "");

    // Main button
    lv_group_t *g = lv_group_get_default();
    if (g) lv_group_remove_all_objs(g);

    s_btn_main = lv_button_create(s_screen);
    lv_obj_set_size(s_btn_main, 86, 34);
    lv_obj_align(s_btn_main, LV_ALIGN_BOTTOM_LEFT, 8, -4);
    lv_obj_set_style_bg_color(s_btn_main, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_btn_main, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(s_btn_main, UI_COLOR_ACCENT, 0);
    lv_obj_set_style_border_width(s_btn_main, 2, 0);
    lv_obj_set_style_radius(s_btn_main, 4, 0);
    lv_obj_set_style_shadow_width(s_btn_main, 0, 0);
    lv_obj_t *l1 = lv_label_create(s_btn_main);
    lv_label_set_text(l1, "Main");
    lv_obj_set_style_text_font(l1, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(l1, lv_color_hex(0xFFFFFF), 0);
    lv_obj_center(l1);

    // Mode button: Smoke/Cook/SHUTDOWN are one click away — ending the cook
    // used to be a three-screen journey (wife-test item 15)
    s_btn_mode = lv_button_create(s_screen);
    lv_obj_set_size(s_btn_mode, 86, 34);
    lv_obj_align(s_btn_mode, LV_ALIGN_BOTTOM_LEFT, 102, -4);
    lv_obj_set_style_bg_color(s_btn_mode, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_btn_mode, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(s_btn_mode, UI_COLOR_ACCENT, 0);
    lv_obj_set_style_border_width(s_btn_mode, 2, 0);
    lv_obj_set_style_radius(s_btn_mode, 4, 0);
    lv_obj_set_style_shadow_width(s_btn_mode, 0, 0);
    lv_obj_t *l2 = lv_label_create(s_btn_mode);
    lv_label_set_text(l2, "Mode");
    lv_obj_set_style_text_font(l2, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(l2, lv_color_hex(0xFFFFFF), 0);
    lv_obj_center(l2);

    // Bottom-right stack: soonest goal countdown + fixed cook start time
    s_lbl_next_goal = lv_label_create(s_screen);
    lv_obj_set_style_text_font(s_lbl_next_goal, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(s_lbl_next_goal, UI_COLOR_ACCENT2, 0);
    lv_obj_align(s_lbl_next_goal, LV_ALIGN_BOTTOM_RIGHT, -8, -22);
    lv_label_set_text(s_lbl_next_goal, "");

    s_lbl_cook_start = lv_label_create(s_screen);
    lv_obj_set_style_text_font(s_lbl_cook_start, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_lbl_cook_start, UI_COLOR_TEXT_DIM, 0);
    lv_obj_align(s_lbl_cook_start, LV_ALIGN_BOTTOM_RIGHT, -8, -4);
    lv_label_set_text(s_lbl_cook_start, "");

    ui_encoder_set_direct(true);
    encoder_get_button_event();
    encoder_get_diff();
    s_enc_timer = lv_timer_create(dash_encoder_timer_cb, 80, NULL);

    ui_dashboard_update();
    update_focus_visual();

    return s_screen;
}

static void format_time(char *buf, int bufsize, int minutes)
{
    snprintf(buf, bufsize, "%d:%02d", minutes / 60, minutes % 60);
}

void ui_dashboard_update(void)
{
    if (!s_screen) return;

    // Refresh the discovered-probe cache at 1 Hz. Takes the combustion
    // lock + NVS reads, so it runs BEFORE the grill_state lock.
    int64_t now_us = esp_timer_get_time();
    if (s_disc_last_us == 0 || now_us - s_disc_last_us > 1000000) {
        s_disc_last_us = now_us;
        s_disc_count = combustion_get_discovered(s_disc, NUM_WIRELESS_PROBES);
    }

    grill_state_lock();
    grill_state_t *gs = grill_state_get();

    // Mode value; during Shutdown append the burn-off countdown
    if (gs->mode == GRILL_MODE_SHUTDOWN) {
        int rem = SHUTDOWN_BURNOFF_SEC -
                  (int)((uint32_t)(esp_timer_get_time() / 1000000ULL) -
                        gs->shutdown_start_time);
        if (rem < 0) rem = 0;
        lv_label_set_text_fmt(s_lbl_mode, "%s %d:%02d",
                              grill_mode_name(gs->mode), rem / 60, rem % 60);
    } else {
        lv_label_set_text(s_lbl_mode, grill_mode_name(gs->mode));
    }

    // Pellet gauge: -- when no sensor, color ladder green/yellow/red
    if (gs->hopper_pct < 0) {
        lv_label_set_text(s_lbl_pellets, "--");
        lv_obj_set_style_text_color(s_lbl_pellets, UI_COLOR_TEXT_DIM, 0);
    } else {
        lv_label_set_text_fmt(s_lbl_pellets, "%d%%", gs->hopper_pct);
        lv_obj_set_style_text_color(s_lbl_pellets,
            gs->hopper_pct <= 10 ? UI_COLOR_RED :
            gs->hopper_pct <= 20 ? UI_COLOR_YELLOW : UI_COLOR_GREEN, 0);
    }
    lv_obj_align(s_lbl_pellets, LV_ALIGN_TOP_RIGHT, -8 - 3 * 46, 18);

    char buf[64];

    // Actuator pills: green = running (igniter red), dim = off. The fan
    // pill shows its phase level when modulating ("62%" instead of "FAN")
    int flpct = (int)(gs->fan_level * 100.0f + 0.5f);
    if (gs->fan_on && flpct > 0 && flpct < 100) {
        lv_label_set_text_fmt(s_lbl_act[0], "%d%%", flpct);
    } else {
        lv_label_set_text(s_lbl_act[0], "FAN");
    }
    lv_obj_set_style_text_color(s_lbl_act[0],
        gs->fan_on ? UI_COLOR_GREEN : UI_COLOR_TEXT_DIM, 0);
    lv_obj_set_style_text_color(s_lbl_act[1],
        gs->auger_on ? UI_COLOR_GREEN : UI_COLOR_TEXT_DIM, 0);
    lv_obj_set_style_text_color(s_lbl_act[2],
        gs->igniter_on ? UI_COLOR_RED : UI_COLOR_TEXT_DIM, 0);

    snprintf(buf, sizeof(buf), "%d\xC2\xB0", (int)gs->grill_temp);
    lv_label_set_text(s_lbl_current, buf);
    if (s_mode != DASH_MODE_ADJUST) {
        s_adj_target = gs->grill_target;
        // LV_SYMBOL_RIGHT: the built-in Montserrat fonts only cover ASCII +
        // the FontAwesome symbol set — a UTF-8 arrow renders as a tofu box
        snprintf(buf, sizeof(buf), LV_SYMBOL_RIGHT " %d\xC2\xB0""F", gs->grill_target);
        lv_label_set_text(s_lbl_target, buf);
    }

    // Rebuild the active roster: wireless first (W order), then wired,
    // then DETECTED wireless probes as click-to-add cards.
    // Active = reporting (online) or configured (enabled).
    roster_ent_t roster[NUM_MEAT_PROBES + NUM_WIRELESS_PROBES];
    int rc = 0;
    for (int w = 1; w <= 99 && rc < NUM_WIRELESS_PROBES; w++) {   // W order
        for (int i = WIRELESS_SLOT_BASE; i < NUM_MEAT_PROBES; i++) {
            probe_state_t *p = &gs->probes[i];
            if (p->wnum == w && (p->online || p->enabled)) {
                roster[rc].slot = i;
                roster[rc].serial = 0;
                rc++;
            }
        }
    }
    for (int i = 0; i < NUM_WIRED_PROBES; i++) {
        probe_state_t *p = &gs->probes[i];
        if (p->online || p->enabled) {
            roster[rc].slot = i;
            roster[rc].serial = 0;
            rc++;
        }
    }
    for (int i = 0; i < s_disc_count &&
                    rc < (int)(sizeof(roster) / sizeof(roster[0])); i++) {
        roster[rc].slot = -1;
        roster[rc].serial = s_disc[i].serial;
        roster[rc].core_f = s_disc[i].core_f;
        roster[rc].wnum = s_disc[i].wnum;
        rc++;
    }
    for (int i = 0; i < rc; i++) s_roster[i] = roster[i];
    bool roster_changed = (rc != s_roster_count);
    s_roster_count = rc;

    // Clamp focus if the roster shrank under it
    if (s_focus > focus_mode_index()) s_focus = focus_mode_index();

    int page = cur_page();
    int pages = (rc + CARDS_ON_SCREEN - 1) / CARDS_ON_SCREEN;
    if (pages < 1) pages = 1;

    for (int ci = 0; ci < CARDS_ON_SCREEN; ci++) {
        int ri = page * CARDS_ON_SCREEN + ci;
        probe_card_t *c = &s_cards[ci];
        if (ri >= rc) {
            lv_obj_add_flag(c->card, LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        lv_obj_clear_flag(c->card, LV_OBJ_FLAG_HIDDEN);

        if (roster[ri].slot < 0) {
            // DETECTED card: teal, one click adds it to the roster
            roster_ent_t *re = &roster[ri];
            if (re->wnum > 0)
                lv_label_set_text_fmt(c->lbl_name, "NEW W%u", re->wnum);
            else
                lv_label_set_text(c->lbl_name, "NEW PROBE");
            lv_obj_set_style_text_color(c->lbl_name, UI_COLOR_ACCENT2, 0);
            lv_label_set_text(c->lbl_glyph, LV_SYMBOL_PLUS);
            lv_obj_set_style_text_color(c->lbl_glyph, UI_COLOR_ACCENT2, 0);
            lv_label_set_text_fmt(c->lbl_temps, "%d\xC2\xB0  %08lX",
                                  (int)re->core_f, (unsigned long)re->serial);
            lv_obj_set_style_text_color(c->lbl_temps, lv_color_hex(0xFFFFFF), 0);
            lv_label_set_text(c->lbl_alarm, "click to ADD");
            lv_obj_set_style_text_color(c->lbl_alarm, UI_COLOR_ACCENT2, 0);
            bool dfoc = (s_mode == DASH_MODE_NAV &&
                         s_focus == page * CARDS_ON_SCREEN + ci + 1);
            lv_obj_set_style_border_width(c->card, dfoc ? 3 : 1, 0);
            lv_obj_set_style_border_color(c->card,
                                          dfoc ? UI_COLOR_ACCENT : UI_COLOR_ACCENT2, 0);
            continue;
        }

        int slot = roster[ri].slot;
        probe_state_t *p = &gs->probes[slot];
        bool wireless = (slot >= WIRELESS_SLOT_BASE);
        bool dark = p->enabled && !p->online;   // configured, gone quiet

        char lbl[8];
        grill_state_probe_label(slot, lbl, sizeof(lbl));

        // Row 1: label + meat; colors dim when dark
        lv_label_set_text_fmt(c->lbl_name, "%s %s", lbl,
                              p->food_type[0] ? p->food_type : "");
        lv_obj_set_style_text_color(c->lbl_name,
            dark ? UI_COLOR_TEXT_DIM : lv_color_hex(0xFFFFFF), 0);

        // Glyphs: wireless signal + battery; reconnecting = yellow refresh
        // (data held, no drama); dark card says LOST
        bool recon = wireless && p->link == LINK_RECON;
        if (wireless) {
            if (!p->online) {
                lv_label_set_text(c->lbl_glyph, LV_SYMBOL_WARNING);
                lv_obj_set_style_text_color(c->lbl_glyph, UI_COLOR_RED, 0);
            } else if (recon) {
                lv_label_set_text(c->lbl_glyph, LV_SYMBOL_REFRESH);
                lv_obj_set_style_text_color(c->lbl_glyph, UI_COLOR_YELLOW, 0);
            } else if (p->batt_low) {
                lv_label_set_text(c->lbl_glyph,
                                  LV_SYMBOL_BATTERY_1 " " LV_SYMBOL_WIFI);
                lv_obj_set_style_text_color(c->lbl_glyph, UI_COLOR_YELLOW, 0);
            } else {
                lv_label_set_text(c->lbl_glyph, LV_SYMBOL_WIFI);
                lv_obj_set_style_text_color(c->lbl_glyph,
                    p->rssi > -70 ? UI_COLOR_TEXT_DIM : UI_COLOR_YELLOW, 0);
            }
        } else {
            lv_label_set_text(c->lbl_glyph, "");
        }

        // Row 2: current > target > EST ("--" when dark). Chevron is
        // LV_SYMBOL_RIGHT: UTF-8 arrows/dashes aren't in the built-in fonts.
        if (!p->online) {
            lv_label_set_text(c->lbl_temps, "--");
            lv_obj_set_style_text_color(c->lbl_temps, UI_COLOR_TEXT_DIM, 0);
        } else {
            lv_obj_set_style_text_color(c->lbl_temps, lv_color_hex(0xFFFFFF), 0);
            if (p->enabled && p->target_temp > 0) {
                int est = grill_state_get_est_minutes(slot);
                if (est >= 0) {
                    char tb[12];
                    format_time(tb, sizeof(tb), est);
                    lv_label_set_text_fmt(c->lbl_temps,
                        "%d\xC2\xB0" LV_SYMBOL_RIGHT "%d\xC2\xB0 %s",
                        (int)p->current_temp, (int)p->target_temp, tb);
                } else if (est == -2) {
                    lv_label_set_text_fmt(c->lbl_temps,
                        "%d\xC2\xB0" LV_SYMBOL_RIGHT "%d\xC2\xB0 stall",
                        (int)p->current_temp, (int)p->target_temp);
                } else {
                    lv_label_set_text_fmt(c->lbl_temps,
                        "%d\xC2\xB0" LV_SYMBOL_RIGHT "%d\xC2\xB0",
                        (int)p->current_temp, (int)p->target_temp);
                }
            } else {
                lv_label_set_text_fmt(c->lbl_temps, "%d\xC2\xB0",
                                      (int)p->current_temp);
            }
        }

        // Row 3: action alarm, goal state, or hint
        if (gs->goal_alarm[slot] == ALARM_ACTIVE) {
            lv_label_set_text(c->lbl_alarm, "GOAL REACHED");
            lv_obj_set_style_text_color(c->lbl_alarm, UI_COLOR_GREEN, 0);
        } else if (recon) {
            lv_label_set_text(c->lbl_alarm, "reconnecting...");
            lv_obj_set_style_text_color(c->lbl_alarm, UI_COLOR_YELLOW, 0);
        } else if (dark) {
            lv_label_set_text(c->lbl_alarm,
                              wireless ? "LOST - batt? range?" : "LOST - unplugged?");
            lv_obj_set_style_text_color(c->lbl_alarm, UI_COLOR_RED, 0);
        } else if (p->enabled && p->alarm_temp > 0) {
            lv_label_set_text_fmt(c->lbl_alarm, "%d\xC2\xB0 %s",
                                  (int)p->alarm_temp, p->alarm_type);
            lv_obj_set_style_text_color(c->lbl_alarm, UI_COLOR_RED, 0);
        } else if (!p->enabled) {
            lv_label_set_text(c->lbl_alarm, "click to set up");
            lv_obj_set_style_text_color(c->lbl_alarm, UI_COLOR_TEXT_DIM, 0);
        } else {
            lv_label_set_text(c->lbl_alarm, "");
        }

        // Border: FOCUS wins (thick accent — this loop runs every LVGL
        // pass, so it must own the border or it erases the focus ring),
        // then alarm class, then idle gray.
        bool focused = (s_mode == DASH_MODE_NAV &&
                        s_focus == page * CARDS_ON_SCREEN + ci + 1);
        lv_color_t bc = lv_color_hex(0x333333);
        if (gs->probe_alarm[slot] == ALARM_ACTIVE ||
            gs->lost_alarm[slot] == ALARM_ACTIVE || dark) bc = UI_COLOR_RED;
        else if (gs->goal_alarm[slot] == ALARM_ACTIVE) bc = UI_COLOR_GREEN;
        lv_obj_set_style_border_width(c->card, focused ? 3 : 1, 0);
        lv_obj_set_style_border_color(c->card,
                                      focused ? UI_COLOR_ACCENT : bc, 0);
    }

    if (rc == 0) lv_obj_clear_flag(s_lbl_noprobes, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(s_lbl_noprobes, LV_OBJ_FLAG_HIDDEN);

    if (pages > 1) lv_label_set_text_fmt(s_lbl_page, "%d/%d", page + 1, pages);
    else lv_label_set_text(s_lbl_page, "");

    // Next goal countdown + cook start
    int ng_probe = -1;
    int ng = grill_state_next_goal_minutes(&ng_probe);
    if (ng >= 0) {
        char tbuf[16], lbl[8];
        format_time(tbuf, sizeof(tbuf), ng);
        grill_state_probe_label(ng_probe, lbl, sizeof(lbl));
        lv_label_set_text_fmt(s_lbl_next_goal, "Next: %s %s", lbl, tbuf);
    } else {
        lv_label_set_text(s_lbl_next_goal, "");
    }

    if (gs->cook_start_wall > 0) {
        time_t cs = (time_t)gs->cook_start_wall;
        struct tm tm;
        localtime_r(&cs, &tm);
        char ts[40];
        strftime(ts, sizeof(ts), "Start %m/%d %I:%M %p", &tm);
        lv_label_set_text(s_lbl_cook_start, ts);
    } else {
        lv_label_set_text(s_lbl_cook_start, "");
    }

    // Record history periodically
    grill_state_record_history();

    grill_state_unlock();

    if (roster_changed) update_focus_visual();
}
