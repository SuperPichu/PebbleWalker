#include <pebble.h>

// Thin client for pocketwalker-server.
// Pulls 96x64 2bpp framebuffers from the phone (PebbleKit JS bridges over HTTP),
// scales to the watch display, and forwards button events the other direction.

#define PW_W 96
#define PW_H 64
#define PW_FRAME_BYTES ((PW_W * PW_H) / 4)
#define PW_READY_INTERVAL_MS 80

// AppMessage keys (must match order in package.json messageKeys).
#define KEY_FRAME    MESSAGE_KEY_Frame
#define KEY_FLAGS    MESSAGE_KEY_Flags
#define KEY_CONTRAST MESSAGE_KEY_Contrast
#define KEY_BUTTON   MESSAGE_KEY_Button
#define KEY_READY    MESSAGE_KEY_Ready
#define KEY_ERROR    MESSAGE_KEY_Error
#define KEY_STEPS    MESSAGE_KEY_Steps

#define FLAG_POWER_SAVE 0x01

static Window *s_window;
static Layer *s_canvas;
static TextLayer *s_status;

static uint8_t s_frame[PW_FRAME_BYTES];
static uint8_t s_flags = 0;
static bool s_have_frame = false;
static bool s_outbox_busy = false;
static AppTimer *s_ready_timer = NULL;
static char s_status_text[32] = "Connecting...";

// Step sync state. We send the *absolute* Pebble today-count whenever it
// changes, so the protocol is idempotent: a lost message just means the next
// successful one carries the latest total.
static uint32_t s_steps_latest = 0;
static uint32_t s_steps_last_sent = 0;
static bool s_steps_last_sent_valid = false;
static bool s_steps_send_in_progress = false;
static uint32_t s_steps_send_value = 0;

static GColor palette_color(uint8_t idx) {
#if defined(PBL_COLOR)
    switch (idx & 0x3) {
        case 0: return GColorWhite;
        case 1: return GColorLightGray;
        case 2: return GColorDarkGray;
        default: return GColorBlack;
    }
#else
    return (idx & 0x3) >= 2 ? GColorBlack : GColorWhite;
#endif
}

static inline uint8_t frame_pixel(int x, int y) {
    const int pi = y * PW_W + x;
    const uint8_t byte = s_frame[pi >> 2];
    const int shift = (3 - (pi & 3)) * 2;
    return (byte >> shift) & 0x3;
}

static void send_ready(void);

static void schedule_ready(uint32_t delay_ms) {
    if (s_ready_timer) {
        app_timer_cancel(s_ready_timer);
        s_ready_timer = NULL;
    }
    s_ready_timer = app_timer_register(delay_ms, (AppTimerCallback)send_ready, NULL);
}

static void send_ready(void) {
    s_ready_timer = NULL;
    if (s_outbox_busy) {
        schedule_ready(40);
        return;
    }
    DictionaryIterator *iter;
    if (app_message_outbox_begin(&iter) != APP_MSG_OK) {
        schedule_ready(60);
        return;
    }
    dict_write_uint8(iter, KEY_READY, 1);
    s_outbox_busy = true;
    if (app_message_outbox_send() != APP_MSG_OK) {
        s_outbox_busy = false;
        schedule_ready(120);
    }
}

static void try_send_steps(void) {
    if (s_outbox_busy || s_steps_send_in_progress) return;
    if (s_steps_last_sent_valid && s_steps_latest == s_steps_last_sent) return;

    DictionaryIterator *iter;
    if (app_message_outbox_begin(&iter) != APP_MSG_OK) return;

    s_steps_send_value = s_steps_latest;
    s_steps_send_in_progress = true;
    dict_write_uint32(iter, KEY_STEPS, s_steps_send_value);
    s_outbox_busy = true;
    if (app_message_outbox_send() != APP_MSG_OK) {
        s_outbox_busy = false;
        s_steps_send_in_progress = false;
    }
}

static void health_handler(HealthEventType event, void *context) {
    if (event != HealthEventMovementUpdate && event != HealthEventSignificantUpdate)
        return;

    const time_t day_start = time_start_of_today();
    const time_t now = time(NULL);
    HealthServiceAccessibilityMask ok =
        health_service_metric_accessible(HealthMetricStepCount, day_start, now);
    if (!(ok & HealthServiceAccessibilityMaskAvailable))
        return;

    const HealthValue current = health_service_sum_today(HealthMetricStepCount);
    if (current < 0) return;
    s_steps_latest = (uint32_t)current;
    try_send_steps();
}

static void send_button(ButtonId id, bool pressed) {
    const char *body = NULL;
    switch (id) {
        case BUTTON_ID_UP:     body = pressed ? "L_PRESS" : "L_RELEASE"; break;
        case BUTTON_ID_SELECT: body = pressed ? "C_PRESS" : "C_RELEASE"; break;
        case BUTTON_ID_DOWN:   body = pressed ? "R_PRESS" : "R_RELEASE"; break;
        default: return;
    }

    if (s_outbox_busy) return; // best-effort; release will usually still get through

    DictionaryIterator *iter;
    if (app_message_outbox_begin(&iter) != APP_MSG_OK) return;
    dict_write_cstring(iter, KEY_BUTTON, body);
    s_outbox_busy = true;
    if (app_message_outbox_send() != APP_MSG_OK) {
        s_outbox_busy = false;
    }
}

static void btn_down(ClickRecognizerRef ref, void *ctx) {
    send_button(click_recognizer_get_button_id(ref), true);
}

static void btn_up(ClickRecognizerRef ref, void *ctx) {
    send_button(click_recognizer_get_button_id(ref), false);
}

static void click_config_provider(void *context) {
    window_raw_click_subscribe(BUTTON_ID_UP, btn_down, btn_up, NULL);
    window_raw_click_subscribe(BUTTON_ID_SELECT, btn_down, btn_up, NULL);
    window_raw_click_subscribe(BUTTON_ID_DOWN, btn_down, btn_up, NULL);
}

static void canvas_update(Layer *layer, GContext *ctx) {
    const GRect bounds = layer_get_bounds(layer);

    graphics_context_set_fill_color(ctx, GColorBlack);
    graphics_fill_rect(ctx, bounds, 0, GCornerNone);

    if (!s_have_frame || (s_flags & FLAG_POWER_SAVE)) {
        return;
    }

    // Fit the source width to the display width, preserve 3:2 aspect ratio.
    int draw_w = bounds.size.w;
    int draw_h = (PW_H * draw_w) / PW_W;
    if (draw_h > bounds.size.h) {
        draw_h = bounds.size.h;
        draw_w = (PW_W * draw_h) / PW_H;
    }
    const int ox = (bounds.size.w - draw_w) / 2;
    const int oy = (bounds.size.h - draw_h) / 2;

    // Emit one fill_rect per same-color horizontal run in each source row. Each
    // source pixel maps to a possibly-non-square output block; widths and
    // heights are computed via fixed-point division so adjacent blocks tile
    // without gaps or overlap.
    for (int y_in = 0; y_in < PW_H; ++y_in) {
        const int y_out_start = (y_in * draw_h) / PW_H;
        const int row_h = ((y_in + 1) * draw_h) / PW_H - y_out_start;
        if (row_h <= 0) continue;

        int run_x_start = 0;
        uint8_t run_pal = frame_pixel(0, y_in);
        for (int x_in = 1; x_in <= PW_W; ++x_in) {
            const uint8_t pal = x_in < PW_W ? frame_pixel(x_in, y_in) : 0xFF;
            if (x_in == PW_W || pal != run_pal) {
                const int x_out_start = (run_x_start * draw_w) / PW_W;
                const int rect_w = (x_in * draw_w) / PW_W - x_out_start;
                if (rect_w > 0) {
                    graphics_context_set_fill_color(ctx, palette_color(run_pal));
                    graphics_fill_rect(ctx,
                        GRect(ox + x_out_start, oy + y_out_start, rect_w, row_h),
                        0, GCornerNone);
                }
                run_x_start = x_in;
                run_pal = pal;
            }
        }
    }
}

static void set_status(const char *text, bool visible) {
    strncpy(s_status_text, text, sizeof(s_status_text) - 1);
    s_status_text[sizeof(s_status_text) - 1] = '\0';
    text_layer_set_text(s_status, s_status_text);
    layer_set_hidden(text_layer_get_layer(s_status), !visible);
}

static void in_received(DictionaryIterator *iter, void *context) {
    Tuple *frame_t = dict_find(iter, KEY_FRAME);
    Tuple *flags_t = dict_find(iter, KEY_FLAGS);
    Tuple *error_t = dict_find(iter, KEY_ERROR);

    if (error_t) {
        set_status(error_t->value->cstring, true);
        schedule_ready(800);
        return;
    }

    if (frame_t && frame_t->type == TUPLE_BYTE_ARRAY && frame_t->length >= PW_FRAME_BYTES) {
        memcpy(s_frame, frame_t->value->data, PW_FRAME_BYTES);
        s_have_frame = true;
        if (flags_t) s_flags = flags_t->value->uint8;

        set_status("", false);
        layer_mark_dirty(s_canvas);
    }

    schedule_ready(PW_READY_INTERVAL_MS);
}

static void in_dropped(AppMessageResult reason, void *context) {
    APP_LOG(APP_LOG_LEVEL_WARNING, "in dropped: 0x%x", reason);
    schedule_ready(300);
}

static void out_sent(DictionaryIterator *iter, void *context) {
    s_outbox_busy = false;
    if (s_steps_send_in_progress) {
        s_steps_last_sent = s_steps_send_value;
        s_steps_last_sent_valid = true;
        s_steps_send_in_progress = false;
    }
    try_send_steps();
}

static void out_failed(DictionaryIterator *iter, AppMessageResult reason, void *context) {
    s_outbox_busy = false;
    APP_LOG(APP_LOG_LEVEL_WARNING, "out failed: 0x%x", reason);
    if (s_steps_send_in_progress) {
        // Drop the in-flight value; s_steps_latest still holds the desired
        // state, so try_send_steps() will retry with it (or a newer value).
        s_steps_send_in_progress = false;
    }
    // If a READY failed to send, retry shortly.
    schedule_ready(200);
}

static void window_load(Window *window) {
    Layer *root = window_get_root_layer(window);
    const GRect bounds = layer_get_bounds(root);

    s_canvas = layer_create(bounds);
    layer_set_update_proc(s_canvas, canvas_update);
    layer_add_child(root, s_canvas);

    const int sh = 22;
    s_status = text_layer_create(GRect(0, (bounds.size.h - sh) / 2, bounds.size.w, sh));
    text_layer_set_background_color(s_status, GColorBlack);
    text_layer_set_text_color(s_status, GColorWhite);
    text_layer_set_text_alignment(s_status, GTextAlignmentCenter);
    text_layer_set_font(s_status, fonts_get_system_font(FONT_KEY_GOTHIC_18_BOLD));
    text_layer_set_text(s_status, s_status_text);
    layer_add_child(root, text_layer_get_layer(s_status));
}

static void window_unload(Window *window) {
    text_layer_destroy(s_status);
    layer_destroy(s_canvas);
}

static void init(void) {
    s_window = window_create();
    window_set_background_color(s_window, GColorBlack);
    window_set_click_config_provider(s_window, click_config_provider);
    window_set_window_handlers(s_window, (WindowHandlers) {
        .load = window_load,
        .unload = window_unload,
    });

    app_message_register_inbox_received(in_received);
    app_message_register_inbox_dropped(in_dropped);
    app_message_register_outbox_sent(out_sent);
    app_message_register_outbox_failed(out_failed);

    // 2 + 1536 framebuffer bytes + small dict overhead.
    app_message_open(2048, 64);

    window_stack_push(s_window, true);

    // Subscribe to step events. If the service isn't accessible we just won't
    // get callbacks and the Pokewalker side won't see step injection.
    if (!health_service_events_subscribe(health_handler, NULL)) {
        APP_LOG(APP_LOG_LEVEL_WARNING, "health service subscribe failed");
    }

    // Kick off the first frame request.
    schedule_ready(200);
}

static void deinit(void) {
    if (s_ready_timer) app_timer_cancel(s_ready_timer);
    window_destroy(s_window);
}

int main(void) {
    init();
    app_event_loop();
    deinit();
}
