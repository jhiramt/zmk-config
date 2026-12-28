/* SPDX-License-Identifier: MIT */

#include <string.h>

#include <zephyr/kernel.h>
#include <lvgl.h>

#include <zmk/battery.h>
#include <zmk/display.h>
#include <zmk/display/status_screen.h>
#include <zmk/event_manager.h>
#include <zmk/events/battery_state_changed.h>
#include <zmk/events/position_state_changed.h>
#include <zmk/events/usb_conn_state_changed.h>
#include <zmk/usb.h>

#define IS_CENTRAL (!IS_ENABLED(CONFIG_ZMK_SPLIT) || IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL))

#if IS_CENTRAL
#include <zmk/ble.h>
#include <zmk/endpoints.h>
#include <zmk/events/ble_active_profile_changed.h>
#include <zmk/events/endpoint_changed.h>
#else
#include <zmk/events/split_peripheral_status_changed.h>
#include <zmk/split/bluetooth/peripheral.h>
#endif

/* ---------- Drawing: portrait coordinates on a landscape panel ---------- */

#define PANEL_W 160
#define PANEL_H 68
#define VIEW_W PANEL_H
#define VIEW_H PANEL_W

#define SIG_Y 2
#define BAT_Y 16
#define DIVIDER_Y 29
#define LIFE_Y 32

static lv_color_t framebuffer[PANEL_W * PANEL_H];
static lv_img_dsc_t frame;
static lv_obj_t *frame_obj;

static void fill(int x, int y, int w, int h, bool on) {
    const bool black = on != IS_ENABLED(CONFIG_NICE_VIEW_LIFE_INVERTED);
    const lv_color_t color = black ? lv_color_black() : lv_color_white();

    for (int py = y; py < y + h; py++) {
        for (int px = x; px < x + w; px++) {
            if (px < 0 || px >= VIEW_W || py < 0 || py >= VIEW_H) {
                continue;
            }
            int bx = PANEL_W - 1 - py;
            int by = px;
            if (IS_ENABLED(CONFIG_NICE_VIEW_LIFE_FLIP)) {
                bx = PANEL_W - 1 - bx;
                by = PANEL_H - 1 - by;
            }
            framebuffer[by * PANEL_W + bx] = color;
        }
    }
}

static void refresh(void) {
    if (frame_obj != NULL) {
        lv_obj_invalidate(frame_obj);
    }
}

/* ---------- 3x5 font, drawn at 2x ---------- */

struct glyph {
    char c;
    uint8_t rows[5];
};

static const struct glyph font[] = {
    {'0', {7, 5, 5, 5, 7}}, {'1', {2, 6, 2, 2, 7}}, {'2', {7, 1, 7, 4, 7}},
    {'3', {7, 1, 7, 1, 7}}, {'4', {5, 5, 7, 1, 1}}, {'5', {7, 4, 7, 1, 7}},
    {'6', {7, 4, 7, 5, 7}}, {'7', {7, 1, 1, 1, 1}}, {'8', {7, 5, 7, 5, 7}},
    {'9', {7, 5, 7, 1, 7}}, {'A', {2, 5, 7, 5, 5}}, {'B', {6, 5, 6, 5, 6}},
    {'G', {7, 4, 5, 5, 7}}, {'I', {7, 2, 2, 2, 7}}, {'S', {3, 4, 2, 1, 6}},
    {'T', {7, 2, 2, 2, 2}}, {'U', {5, 5, 5, 5, 7}}, {'+', {0, 2, 7, 2, 0}},
};

static void draw_text(int x, int y, const char *text) {
    for (; *text; text++, x += 8) {
        for (size_t i = 0; i < ARRAY_SIZE(font); i++) {
            if (font[i].c != *text) {
                continue;
            }
            for (int r = 0; r < 5; r++) {
                for (int c = 0; c < 3; c++) {
                    if (font[i].rows[r] & BIT(2 - c)) {
                        fill(x + c * 2, y + r * 2, 2, 2, true);
                    }
                }
            }
        }
    }
}

static void draw_text_right(int y, const char *text) {
    draw_text(VIEW_W - 2 - ((int)strlen(text) * 8 - 2), y, text);
}

/* ---------- Game of Life ---------- */

#define COLS 17
#define ROWS 32
#define CELL 4

static uint32_t world[ROWS];
static uint32_t previous[ROWS];
static int generations_since_key;

/* 3x3 seeds: R-pentomino, glider, pi-heptomino */
static const uint8_t patterns[][3] = {{3, 6, 2}, {2, 1, 7}, {7, 5, 5}};

static void tick_work_cb(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(tick_work, tick_work_cb);

static bool alive(int row, int col) {
    return world[(row + ROWS) % ROWS] & BIT((col + COLS) % COLS);
}

static void set_cell(int row, int col, bool on) {
    WRITE_BIT(world[(row + ROWS) % ROWS], (col + COLS) % COLS, on);
}

static void draw_world(void) {
    for (int r = 0; r < ROWS; r++) {
        for (int c = 0; c < COLS; c++) {
            fill(c * CELL, LIFE_Y + r * CELL, CELL - 1, CELL - 1, alive(r, c));
        }
    }
    refresh();
}

static void schedule_tick(void) {
    /* Does nothing if a tick is already pending. */
    k_work_schedule_for_queue(zmk_display_work_q(), &tick_work,
                              K_MSEC(CONFIG_NICE_VIEW_LIFE_STEP_MS));
}

/* Clears a 5x5 area, then places a randomly flipped 3x3 seed in the middle. */
static void stamp(int row, int col) {
    const uint32_t rnd = k_cycle_get_32() * 2654435761u;
    const uint8_t *pattern = patterns[(rnd >> 28) % ARRAY_SIZE(patterns)];
    const bool flip_x = rnd & BIT(27);
    const bool flip_y = rnd & BIT(26);

    for (int dy = -2; dy <= 2; dy++) {
        for (int dx = -2; dx <= 2; dx++) {
            bool on = false;
            if (dy >= -1 && dy <= 1 && dx >= -1 && dx <= 1) {
                const int pr = flip_y ? 1 - dy : 1 + dy;
                const int pc = flip_x ? 1 - dx : 1 + dx;
                on = pattern[pr] & BIT(pc);
            }
            set_cell(row + dy, col + dx, on);
        }
    }
    generations_since_key = 0;
}

static void tick_work_cb(struct k_work *work) {
    uint32_t next[ROWS] = {0};

    for (int r = 0; r < ROWS; r++) {
        for (int c = 0; c < COLS; c++) {
            int n = 0;
            for (int dy = -1; dy <= 1; dy++) {
                for (int dx = -1; dx <= 1; dx++) {
                    if ((dy || dx) && alive(r + dy, c + dx)) {
                        n++;
                    }
                }
            }
            if (n == 3 || (n == 2 && alive(r, c))) {
                next[r] |= BIT(c);
            }
        }
    }

    /* Still lifes match the current world, blinkers match the one before. */
    const bool settled = memcmp(next, world, sizeof(world)) == 0 ||
                         memcmp(next, previous, sizeof(world)) == 0;

    memcpy(previous, world, sizeof(world));
    memcpy(world, next, sizeof(world));
    draw_world();

    if (!settled && ++generations_since_key < CONFIG_NICE_VIEW_LIFE_MAX_GENERATIONS) {
        schedule_tick();
    }
}

/* ---------- Key presses (36-key, 5-column Corne positions) ---------- */

K_MSGQ_DEFINE(life_seed_msgq, sizeof(uint8_t), 16, 1);

static void seed_work_cb(struct k_work *work) {
    uint8_t pos;

    while (k_msgq_get(&life_seed_msgq, &pos, K_NO_WAIT) == 0) {
        int key_row, key_col;

        if (pos < 30) {
            key_row = pos / 10;
            key_col = pos % 5;
        } else if (pos < 36) {
            /* Thumbs sit toward the inner edge of each half. */
            key_row = 3;
            key_col = pos < 33 ? pos - 30 + 2 : pos - 33;
        } else {
            continue;
        }
        stamp((2 * key_row + 1) * ROWS / 8, (2 * key_col + 1) * COLS / 10);
    }
    draw_world();
    schedule_tick();
}

static K_WORK_DEFINE(seed_work, seed_work_cb);

static int life_key_listener(const zmk_event_t *eh) {
    const struct zmk_position_state_changed *ev = as_zmk_position_state_changed(eh);

    /* The left half also receives the right half's keys, so keep local ones only. */
    if (ev != NULL && ev->state && ev->source == ZMK_POSITION_STATE_CHANGE_SOURCE_LOCAL &&
        zmk_display_is_initialized()) {
        const uint8_t pos = ev->position;
        k_msgq_put(&life_seed_msgq, &pos, K_NO_WAIT);
        k_work_submit_to_queue(zmk_display_work_q(), &seed_work);
    }
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(nice_view_life_keys, life_key_listener);
ZMK_SUBSCRIPTION(nice_view_life_keys, zmk_position_state_changed);

/* ---------- BAT ---------- */

struct life_battery_state {
    uint8_t level;
    bool powered;
};

static void battery_update(struct life_battery_state state) {
    char text[5];
    int level = MIN(state.level, 100);
    int i = 0;

    if (level == 100) {
        text[i++] = '1';
    }
    if (level >= 10) {
        text[i++] = '0' + (level / 10) % 10;
    }
    text[i++] = '0' + level % 10;
    if (state.powered) {
        text[i++] = '+';
    }
    text[i] = '\0';

    fill(0, BAT_Y, VIEW_W, 10, false);
    draw_text(2, BAT_Y, "BAT");
    draw_text_right(BAT_Y, text);
    refresh();
}

static struct life_battery_state battery_get(const zmk_event_t *eh) {
    return (struct life_battery_state){
        .level = zmk_battery_state_of_charge(),
#if IS_ENABLED(CONFIG_USB_DEVICE_STACK)
        .powered = zmk_usb_is_powered(),
#endif
    };
}

ZMK_DISPLAY_WIDGET_LISTENER(nice_view_life_battery, struct life_battery_state, battery_update,
                            battery_get)
ZMK_SUBSCRIPTION(nice_view_life_battery, zmk_battery_state_changed);
#if IS_ENABLED(CONFIG_USB_DEVICE_STACK)
ZMK_SUBSCRIPTION(nice_view_life_battery, zmk_usb_conn_state_changed);
#endif

/* ---------- SIG ---------- */

struct life_signal_state {
    bool usb;
    bool connected;
};

static void signal_update(struct life_signal_state state) {
    fill(0, SIG_Y, VIEW_W, 10, false);
    draw_text(2, SIG_Y, "SIG");

    if (state.usb) {
        draw_text_right(SIG_Y, "USB");
    } else if (state.connected) {
        static const uint8_t heights[] = {3, 5, 8, 10};
        for (int i = 0; i < 4; i++) {
            fill(48 + i * 5, SIG_Y + 10 - heights[i], 3, heights[i], true);
        }
    } else {
        for (int i = 0; i < 10; i++) {
            fill(55 + i, SIG_Y + i, 2, 1, true);
            fill(64 - i, SIG_Y + i, 2, 1, true);
        }
    }
    refresh();
}

static struct life_signal_state signal_get(const zmk_event_t *eh) {
#if IS_CENTRAL
    return (struct life_signal_state){
        .usb = zmk_endpoints_selected().transport == ZMK_TRANSPORT_USB,
        .connected = zmk_ble_active_profile_is_connected(),
    };
#else
    return (struct life_signal_state){
        .connected = zmk_split_bt_peripheral_is_connected(),
    };
#endif
}

ZMK_DISPLAY_WIDGET_LISTENER(nice_view_life_signal, struct life_signal_state, signal_update,
                            signal_get)
#if IS_CENTRAL
ZMK_SUBSCRIPTION(nice_view_life_signal, zmk_endpoint_changed);
ZMK_SUBSCRIPTION(nice_view_life_signal, zmk_ble_active_profile_changed);
#else
ZMK_SUBSCRIPTION(nice_view_life_signal, zmk_split_peripheral_status_changed);
#endif

/* ---------- Screen ---------- */

lv_obj_t *zmk_display_status_screen(void) {
    lv_obj_t *screen = lv_obj_create(NULL);

    fill(0, 0, VIEW_W, VIEW_H, false);
    fill(0, DIVIDER_Y, VIEW_W, 1, true);

    frame.header.cf = LV_IMG_CF_TRUE_COLOR;
    frame.header.w = PANEL_W;
    frame.header.h = PANEL_H;
    frame.data_size = sizeof(framebuffer);
    frame.data = (const uint8_t *)framebuffer;

    frame_obj = lv_img_create(screen);
    lv_img_set_src(frame_obj, &frame);
    lv_obj_align(frame_obj, LV_ALIGN_TOP_LEFT, 0, 0);

    nice_view_life_battery_init();
    nice_view_life_signal_init();

    stamp(ROWS / 2, COLS / 2);
    draw_world();
    schedule_tick();

    return screen;
}
