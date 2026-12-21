#include "ui_status.h"

#include <inttypes.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/lock.h>
#include <sys/param.h>
#include <unistd.h>

#include "board.h"
#include "board_lcd.h"
#include "driver/ledc.h"
#include "esp_check.h"
#include "esp_err.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "lvgl.h"
#include "esp_lvgl_port.h"
#include "ui_fonts.h"

/* Boot-screen logo (generated RGB565 image, see boot_logo.c). */
extern const lv_image_dsc_t boot_logo;

/* Use the official esp_lvgl_port mutex instead of a raw newlib lock. */
#undef _lock_acquire
#undef _lock_release
#define _lock_acquire(lock) ((void)(lock), lvgl_port_lock(0))
#define _lock_release(lock) ((void)(lock), lvgl_port_unlock())

static const char *TAG = "ui_status";

#define LCD_PIXEL_CLOCK_HZ (40 * 1000 * 1000)
#define LCD_CMD_BITS 8
#define LCD_PARAM_BITS 8
#define LCD_BACKLIGHT_PWM_HZ 5000
#define LCD_BACKLIGHT_DEFAULT 128

#define LVGL_DRAW_BUF_LINES 24
#define LVGL_TICK_PERIOD_MS 10
#define LVGL_TASK_MAX_DELAY_MS 500
#define LVGL_TASK_MIN_DELAY_MS 5
#define LVGL_TASK_STACK_SIZE (5 * 1024)
#define LVGL_TASK_PRIORITY 4

#define LCD_BACKLIGHT_LEDC_MODE LEDC_LOW_SPEED_MODE
#define LCD_BACKLIGHT_LEDC_TIMER LEDC_TIMER_0
#define LCD_BACKLIGHT_LEDC_CHANNEL LEDC_CHANNEL_0

#define UI_STATUS_TEXT_MAX 64
#define UI_HINT_TEXT_MAX 768
#define UI_DEVICE_NAME_MAX 24
#define WAVE_BAR_COUNT 17
#define PANEL_BAR_COUNT 5
#define PAIR_RING_COUNT 3

#define COLOR_BG lv_color_hex(0x050706)
#define COLOR_BOOT lv_color_hex(0x050706)
#define COLOR_PANEL lv_color_hex(0x101510)
#define COLOR_GREEN lv_color_hex(0xd3ff70)
#define COLOR_TEXT lv_color_hex(0xeff5e6)
#define COLOR_MUTED lv_color_hex(0xa8b49d)
#define COLOR_DIM lv_color_hex(0x7f8a75)
#define COLOR_ERROR lv_color_hex(0xff6a4d)
#define COLOR_CHARGE lv_color_hex(0xffc742)
#define COLOR_LINE lv_color_hex(0x1e2a1b)
#define COLOR_LINE2 lv_color_hex(0x36452c)

typedef enum {
    UI_SCENE_BOOT = 0,
    UI_SCENE_IDLE,
    UI_SCENE_PAIRING,
    UI_SCENE_RECORDING,
    UI_SCENE_TRANSCRIBING,
    UI_SCENE_ERROR,
    UI_SCENE_NONE,
    UI_SCENE_CONFIRM,
    UI_SCENE_MOUSE,
    UI_SCENE_WHEEL,
    UI_SCENE_AGENT,
} ui_scene_t;

static _lock_t s_lvgl_lock;
static bool s_ready;
static lv_display_t *s_display;
static esp_lcd_panel_handle_t s_lcd_panel;
static lv_obj_t *s_screen;

static lv_obj_t *s_top_bar;
static lv_obj_t *s_top_label;
static lv_obj_t *s_ble_dot;
static lv_obj_t *s_battery_shell;
static lv_obj_t *s_battery_fill;
static lv_obj_t *s_battery_tip;
static lv_obj_t *s_battery_label;
static lv_obj_t *s_charge_label;
static lv_obj_t *s_wifi_group;
static lv_obj_t *s_wifi_bars[3];
static bool s_wifi_connected;
static bool s_mouse_calibrating;

static lv_obj_t *s_orbit;
static lv_obj_t *s_ring_outer;
static lv_obj_t *s_ring_mid;
static lv_obj_t *s_ring_inner;
static lv_obj_t *s_cross_h;
static lv_obj_t *s_cross_v;
static lv_obj_t *s_outer_marker;
static lv_obj_t *s_core;
static lv_obj_t *s_wave;
static lv_obj_t *s_wave_bars[WAVE_BAR_COUNT];
static lv_obj_t *s_pair_rings[PAIR_RING_COUNT];
static lv_obj_t *s_status_label;
static lv_obj_t *s_confirm_viewport;
static lv_obj_t *s_confirm_label;
static lv_obj_t *s_confirm_card;
static lv_obj_t *s_trans_viewport;
static lv_obj_t *s_trans_label;
static lv_obj_t *s_agent_icon_obj;
static lv_obj_t *s_agent_message;
static lv_obj_t *s_agent_queue;
static uint16_t s_agent_icon_buf[32 * 32];
static bool s_agent_has_icon;
static int s_agent_index;
static int s_agent_count;
static char s_agent_message_text[256];
static lv_image_dsc_t s_agent_img = {
    .header.magic = LV_IMAGE_HEADER_MAGIC,
    .header.cf = LV_COLOR_FORMAT_RGB565,
    .header.flags = 0,
    .header.w = 32,
    .header.h = 32,
    .header.stride = 64,
    .data_size = sizeof(s_agent_icon_buf),
    .data = (const uint8_t *)s_agent_icon_buf,
};
static lv_obj_t *s_confirm_draft_label;
static lv_obj_t *s_inner_frame;
static lv_obj_t *s_eyebrow_label;
static lv_obj_t *s_title_bar;
static lv_obj_t *s_footer_line;
static lv_obj_t *s_wheel_rail;
static lv_obj_t *s_wheel_thumb;
static lv_obj_t *s_wheel_up;
static lv_obj_t *s_wheel_down;
static lv_obj_t *s_ota_track;
static lv_obj_t *s_ota_fill;
static bool s_ota_active;
static int s_ota_percent;
static bool s_wheel_calibrating;

static void confirm_scroll_anim_cb(void *var, int32_t value)
{
    lv_obj_set_y((lv_obj_t *)var, value);
}
static lv_obj_t *s_sub_label;
static lv_obj_t *s_timer_label;
static lv_obj_t *s_hint_label;
static lv_obj_t *s_power_label;
static char s_power_text[32] = "~--mA";
static int s_power_ma_value = -1;
static int s_power_battery_percent = -1;

static void update_power_label_locked(void) {
    if (!s_power_label) return;
    if (s_power_ma_value >= 0) {
        snprintf(s_power_text, sizeof(s_power_text), "~%dmA", s_power_ma_value);
    } else {
        snprintf(s_power_text, sizeof(s_power_text), "~--mA");
    }
    lv_label_set_text(s_power_label, s_power_text);
}

static lv_obj_t *s_panel;
static lv_obj_t *s_panel_header;
static lv_obj_t *s_panel_text;
static lv_obj_t *s_panel_bars[PANEL_BAR_COUNT];

static lv_obj_t *s_dim_overlay;
static lv_obj_t *s_boot_layer;
static lv_obj_t *s_mouse_layer;
static lv_obj_t *s_boot_scan;
static lv_obj_t *s_boot_scan2;
static lv_obj_t *s_boot_line;
static lv_obj_t *s_boot_mark;
static lv_obj_t *s_boot_name;
static lv_obj_t *s_boot_sub;
static lv_timer_t *s_record_timer;
static lv_anim_t *s_core_anim;
static lv_timer_t *s_att_timer;
static int s_orbit_d;
static volatile float s_att_ax;
static volatile float s_att_ay;
static int s_att_last_dx = 0x7fffffff;
static int s_att_last_dy = 0x7fffffff;
/* Side-key tilt ruler (replaces the balance-ball dot while the side key is held). */
static lv_obj_t *s_tilt_scale_layer;
static lv_obj_t *s_tilt_scale_track;
static lv_obj_t *s_tilt_scale_ticks[6];
static lv_obj_t *s_tilt_scale_labels[7];
static lv_obj_t *s_tilt_scale_cursor;
static bool s_tilt_scale_active;
static float s_tilt_scale_angle;
static int s_tilt_scale_cy;
static int s_tilt_scale_half;
static const float kTiltScaleAngles[3] = {20.0f, 40.0f, 60.0f}; /* must match main.c kBounds */
static const float kTiltScaleMaxDeg = 60.0f; /* +/-60 degree full scale */
static bool s_asleep;
#if 0
static bool s_backlight_ready;
static esp_timer_handle_t s_tick_timer;
static SemaphoreHandle_t s_flush_sem;
#endif
static lv_anim_t *s_ring_anim;
#define RING_DOT_COUNT 28
static lv_timer_t *s_ring_timer;
static lv_obj_t *s_ring_dots[RING_DOT_COUNT];
static int s_ring_radius;
static int s_ring_center;
static float s_ring_phase;
static bool s_pair_rings_running;
static bool s_wave_running;
static bool s_boot_active;
static bool s_boot_played;

static ui_scene_t s_scene = UI_SCENE_IDLE;
static char s_status_text[UI_STATUS_TEXT_MAX] = "待命";
static char s_hint_text[UI_HINT_TEXT_MAX] = "单击主键 · 说话";
static char s_idle_hint_text[UI_HINT_TEXT_MAX] = "单击主键 · 说话";
static char s_device_name[UI_DEVICE_NAME_MAX] = "VS-0000";
static bool s_dimmed;
static bool s_compact;
static int s_width;
static int s_height;
static int s_boot_line_y;
static int s_record_seconds;

#if 0
static bool notify_lvgl_flush_ready(esp_lcd_panel_io_handle_t panel_io,
                                    esp_lcd_panel_io_event_data_t *edata,
                                    void *user_ctx)
{
    (void)panel_io;
    (void)edata;
    (void)user_ctx;
    BaseType_t woken = pdFALSE;
    if (s_flush_sem) {
        xSemaphoreGiveFromISR(s_flush_sem, &woken);
    }
    return woken == pdTRUE;
}

static void lvgl_flush_cb(lv_display_t *display, const lv_area_t *area, uint8_t *px_map)
{
    esp_lcd_panel_handle_t panel = lv_display_get_user_data(display);
    const int x1 = area->x1;
    const int x2 = area->x2;
    const int y1 = area->y1;
    const int y2 = area->y2;

    lv_draw_sw_rgb565_swap(px_map, (x2 - x1 + 1) * (y2 - y1 + 1));
    if (s_flush_sem) {
        (void)xSemaphoreTake(s_flush_sem, 0);  /* clear stale */
    }
    esp_lcd_panel_draw_bitmap(panel, x1, y1, x2 + 1, y2 + 1, px_map);
    /* Block (task truly sleeps -> IDLE runs) until the SPI DMA finishes, with a
     * safety timeout so a missed IRQ can never wedge LVGL in a busy-wait. */
    if (s_flush_sem) {
        (void)xSemaphoreTake(s_flush_sem, pdMS_TO_TICKS(100));
    }
    lv_display_flush_ready(display);
}

static void lvgl_tick_cb(void *arg)
{
    (void)arg;
    lv_tick_inc(LVGL_TICK_PERIOD_MS);
}

static void lvgl_task(void *arg)
{
    (void)arg;
    /* Re-assert the active screen once the LVGL task owns the context.  The
     * initial lv_screen_load() in create_status_ui() runs before this task
     * exists; loading again is harmless and covers any display reset. */
    _lock_acquire(&s_lvgl_lock);
    if (s_screen) {
        lv_screen_load(s_screen);
    }
    _lock_release(&s_lvgl_lock);
    while (true) {
        _lock_acquire(&s_lvgl_lock);
        uint32_t delay_ms = lv_timer_handler();
        _lock_release(&s_lvgl_lock);

        if (!s_backlight_ready) {
            /* First frame is drawn; only now turn the backlight on so the
             * uninitialized GRAM never shows as a garbage flash. */
            s_backlight_ready = true;
            (void)ui_status_set_brightness(LCD_BACKLIGHT_DEFAULT);
        }

        if (s_asleep) {
            /* Screen off: no animation to render; sleep in long chunks so the
             * CPU can enter light sleep between wake-ups. */
            usleep(200 * 1000);
            continue;
        }
        delay_ms = MAX(delay_ms, LVGL_TASK_MIN_DELAY_MS);
        delay_ms = MIN(delay_ms, LVGL_TASK_MAX_DELAY_MS);
        usleep(delay_ms * 1000);
    }
}
#endif

static lv_obj_t *make_obj(lv_obj_t *parent, int32_t w, int32_t h, lv_color_t color, lv_opa_t opa)
{
    lv_obj_t *obj = lv_obj_create(parent);
    lv_obj_remove_style_all(obj);
    lv_obj_set_size(obj, w, h);
    lv_obj_set_style_bg_color(obj, color, 0);
    lv_obj_set_style_bg_opa(obj, opa, 0);
    lv_obj_set_style_border_width(obj, 0, 0);
    lv_obj_set_style_pad_all(obj, 0, 0);
    lv_obj_clear_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
    return obj;
}

static lv_obj_t *make_circle(lv_obj_t *parent, int32_t diameter, lv_color_t color)
{
    lv_obj_t *obj = make_obj(parent, diameter, diameter, color, LV_OPA_COVER);
    lv_obj_set_style_radius(obj, LV_RADIUS_CIRCLE, 0);
    return obj;
}

static lv_obj_t *make_label(lv_obj_t *parent, const char *text, const lv_font_t *font,
                            lv_color_t color)
{
    lv_obj_t *label = lv_label_create(parent);
    lv_obj_set_style_text_font(label, font, 0);
    lv_obj_set_style_text_color(label, color, 0);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(label, text ? text : "");
    return label;
}

static void core_anim_cb(void *var, int32_t value)
{
    lv_obj_t *obj = (lv_obj_t *)var;
    lv_obj_set_style_opa(obj, (lv_opa_t)value, 0);
    lv_obj_set_style_shadow_width(obj, 3 + value / 24, 0);
}

static void ring_anim_cb(void *var, int32_t value)
{
    lv_obj_set_style_transform_rotation((lv_obj_t *)var, value, 0);
}

static void wave_anim_cb(void *var, int32_t value)
{
    lv_obj_t *bar = (lv_obj_t *)var;
    const int index = (int)(intptr_t)lv_obj_get_user_data(bar);
    lv_obj_set_height(bar, value);
    lv_obj_align(bar, LV_ALIGN_CENTER, (index - (WAVE_BAR_COUNT - 1) / 2) * 3, 0);
    lv_obj_set_style_opa(bar, (lv_opa_t)(150 + (value - 4) * 5), 0);
}

static void pair_ring_anim_cb(void *var, int32_t value)
{
    lv_obj_t *ring = (lv_obj_t *)var;
    const int index = (int)(intptr_t)lv_obj_get_user_data(ring);
    const int max_d = s_compact ? 52 : 70;
    const int min_d = s_compact ? 18 : 24;

    if (value <= 0) {
        lv_obj_add_flag(ring, LV_OBJ_FLAG_HIDDEN);
        return;
    }

    if (index == 0) {
        /* Ring 0: 0 -> 700 expands; 701 -> 1000 fades out in place. */
        int d;
        if (value <= 700) {
            d = min_d + ((max_d - min_d) * value) / 700;
        } else {
            d = max_d;
        }
        lv_obj_clear_flag(ring, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_size(ring, d, d);
        lv_obj_align(ring, LV_ALIGN_CENTER, 0, 0);
        lv_obj_set_style_border_opa(ring, (lv_opa_t)(160 - (value * 120) / 1000), 0);
    } else if (index == 1) {
        /* Ring 1: 0 -> 370 expands; 371 -> 700 fades out in place. */
        int d;
        if (value <= 370) {
            d = min_d + ((max_d - min_d) * value) / 370;
        } else {
            d = max_d;
        }
        lv_obj_clear_flag(ring, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_size(ring, d, d);
        lv_obj_align(ring, LV_ALIGN_CENTER, 0, 0);
        const int opa = value <= 370 ? 150 - (value * 70) / 370 : 80 - ((value - 370) * 80) / 330;
        lv_obj_set_style_border_opa(ring, (lv_opa_t)MAX(0, opa), 0);
    } else {
        /* Ring 2: 0 -> 1000 expands and fades out continuously. */
        const int d = min_d + ((max_d - min_d) * value) / 1000;
        lv_obj_clear_flag(ring, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_size(ring, d, d);
        lv_obj_align(ring, LV_ALIGN_CENTER, 0, 0);
        lv_obj_set_style_border_opa(ring, (lv_opa_t)(140 - (value * 140) / 1000), 0);
    }
}

static lv_obj_t *make_pair_ring(lv_obj_t *parent)
{
    lv_obj_t *ring = make_circle(parent, 24, COLOR_BG);
    lv_obj_set_style_bg_opa(ring, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(ring, 2, 0);
    lv_obj_set_style_border_color(ring, COLOR_GREEN, 0);
    lv_obj_set_style_border_opa(ring, LV_OPA_TRANSP, 0);
    lv_obj_align(ring, LV_ALIGN_CENTER, 0, 0);
    lv_obj_add_flag(ring, LV_OBJ_FLAG_HIDDEN);
    return ring;
}

static void stop_pair_rings(void)
{
    if (!s_pair_rings_running) {
        return;
    }
    for (int i = 0; i < PAIR_RING_COUNT; ++i) {
        lv_anim_delete(s_pair_rings[i], pair_ring_anim_cb);
        lv_obj_add_flag(s_pair_rings[i], LV_OBJ_FLAG_HIDDEN);
    }
    s_pair_rings_running = false;
}

static void start_pair_rings(void)
{
    if (s_pair_rings_running || !s_pair_rings[0]) {
        return;
    }
    s_pair_rings_running = true;
    for (int i = 0; i < PAIR_RING_COUNT; ++i) {
        lv_obj_set_user_data(s_pair_rings[i], (void *)(intptr_t)i);
        lv_obj_add_flag(s_pair_rings[i], LV_OBJ_FLAG_HIDDEN);

        lv_anim_t anim;
        lv_anim_init(&anim);
        lv_anim_set_var(&anim, s_pair_rings[i]);
        lv_anim_set_exec_cb(&anim, pair_ring_anim_cb);
        lv_anim_set_values(&anim, 0, 1000);
        lv_anim_set_duration(&anim, 2600);
        lv_anim_set_repeat_count(&anim, LV_ANIM_REPEAT_INFINITE);
        lv_anim_set_delay(&anim, i * 860);
        lv_anim_start(&anim);
    }
}


static void status_fade_cb(void *var, int32_t value)
{
    lv_obj_set_style_opa((lv_obj_t *)var, (lv_opa_t)value, 0);
}

static lv_opa_t boot_scan_opa(int32_t value)
{
    if (value < 120) {
        return (lv_opa_t)(value * 160 / 120);
    }
    if (value > 850) {
        return (lv_opa_t)((1000 - value) * 160 / 150);
    }
    return 160;
}

static void boot_scan_up_cb(void *var, int32_t value)
{
    lv_obj_t *line = (lv_obj_t *)var;
    const int mid = s_height / 2;
    lv_obj_set_y(line, mid - (mid * value) / 1000);
    lv_obj_set_style_opa(line, boot_scan_opa(value), 0);
}

static void boot_scan_down_cb(void *var, int32_t value)
{
    lv_obj_t *line = (lv_obj_t *)var;
    const int mid = s_height / 2;
    lv_obj_set_y(line, mid + ((s_height - mid) * value) / 1000);
    lv_obj_set_style_opa(line, boot_scan_opa(value), 0);
}

static void boot_line_cb(void *var, int32_t value)
{
    lv_obj_t *line = (lv_obj_t *)var;
    lv_obj_set_width(line, value);
    lv_obj_align(line, LV_ALIGN_TOP_MID, 0, s_boot_line_y);
}

static void boot_vs_opa_cb(void *var, int32_t value)
{
    lv_obj_set_style_opa((lv_obj_t *)var, (lv_opa_t)value, 0);
}

static void boot_name_opa_cb(void *var, int32_t value)
{
    lv_obj_set_style_opa((lv_obj_t *)var, (lv_opa_t)value, 0);
}

static void boot_sub_opa_cb(void *var, int32_t value)
{
    lv_obj_set_style_opa((lv_obj_t *)var, (lv_opa_t)value, 0);
}

static void boot_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    s_boot_active = false;
    if (s_boot_layer) {
        lv_obj_add_flag(s_boot_layer, LV_OBJ_FLAG_HIDDEN);
    }
}

static void record_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    if (s_scene != UI_SCENE_RECORDING) {
        return;
    }
    ++s_record_seconds;
    char text[16];
    snprintf(text, sizeof(text), "%02d:%02d", s_record_seconds / 60, s_record_seconds % 60);
    lv_label_set_text(s_timer_label, text);
}

/* Move the center dot like a spirit-level bubble: it leans in the tilt
 * direction (left/right = ax, forward/back = az). Runs in the LVGL task. */
static void attitude_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    if (!s_core || s_orbit_d <= 0) {
        return;
    }
    // Only while the orbit (with the core dot) is actually visible.
    if (s_scene == UI_SCENE_CONFIRM || s_scene == UI_SCENE_NONE) {
        return;
    }
    const int core = 7;
    const float maxr = (float)(s_orbit_d / 2) - (core / 2.0f) - 4.0f;
    float nx = s_att_ax;
    float ny = s_att_ay;
    if (nx > 1.0f) nx = 1.0f;
    if (nx < -1.0f) nx = -1.0f;
    if (ny > 1.0f) ny = 1.0f;
    if (ny < -1.0f) ny = -1.0f;
    const int dx = (int)(nx * maxr + (nx >= 0 ? 0.5f : -0.5f));
    const int dy = (int)(ny * maxr + (ny >= 0 ? 0.5f : -0.5f));
    // Repaint ONLY when the dot actually moves (constant re-invalidation at
    // 30 Hz was overloading the display and eventually freezing the UI).
    if (dx == s_att_last_dx && dy == s_att_last_dy) {
        return;
    }
    s_att_last_dx = dx;
    s_att_last_dy = dy;
    lv_obj_set_pos(s_core, s_orbit_d / 2 - core / 2 + dx, s_orbit_d / 2 - core / 2 + dy);
}

void ui_status_set_attitude(float ax_g, float ay_g)
{
    s_att_ax = ax_g;
    s_att_ay = ay_g;
}

static void stop_wave_anims(void);
static void stop_pair_rings(void);

void ui_status_set_screen_asleep(bool asleep)
{
    if (s_asleep == asleep) {
        return;
    }
    s_asleep = asleep;
    _lock_acquire(&s_lvgl_lock);
    if (asleep) {
        if (s_core_anim) {
            lv_anim_delete(s_core, core_anim_cb);
            s_core_anim = NULL;
        }
        if (s_ring_anim) {
            lv_anim_delete(s_ring_mid, ring_anim_cb);
            s_ring_anim = NULL;
        }
        stop_wave_anims();
        stop_pair_rings();
        if (s_att_timer) {
            lv_timer_pause(s_att_timer);
        }
    } else {
        if (s_att_timer) {
            lv_timer_resume(s_att_timer);
        }
    }
    _lock_release(&s_lvgl_lock);
}

static void stop_wave_anims(void)
{
    if (!s_wave_running) {
        return;
    }
    for (int i = 0; i < WAVE_BAR_COUNT; ++i) {
        lv_anim_delete(s_wave_bars[i], wave_anim_cb);
        lv_obj_set_height(s_wave_bars[i], 3);
        lv_obj_align(s_wave_bars[i], LV_ALIGN_CENTER, (i - (WAVE_BAR_COUNT - 1) / 2) * 3, 0);
    }
    s_wave_running = false;
}

static void start_wave_anims(void)
{
    if (s_wave_running) {
        return;
    }
    s_wave_running = true;
    for (int i = 0; i < WAVE_BAR_COUNT; ++i) {
        /* Deliberately uneven peaks, durations and delays so the 17 bars read
         * as a lively voice waveform instead of a subtle shimmer. */
        static const int8_t peaks[WAVE_BAR_COUNT] = {
            24, 15, 21, 12, 18, 9, 16, 11, 20, 13, 23, 10, 17, 14, 22, 8, 19
        };
        const int peak = s_compact ? 4 + ((peaks[i] - 4) * 2) / 3 : peaks[i];
        const int duration = 380 + (i * 137) % 460; /* 380..840 ms */
        lv_anim_t anim;
        lv_anim_init(&anim);
        lv_anim_set_var(&anim, s_wave_bars[i]);
        lv_anim_set_exec_cb(&anim, wave_anim_cb);
        lv_anim_set_values(&anim, 4, peak);
        lv_anim_set_duration(&anim, duration);
        lv_anim_set_playback_duration(&anim, 420 + (i * 191) % 520);
        lv_anim_set_repeat_count(&anim, LV_ANIM_REPEAT_INFINITE);
        lv_anim_set_delay(&anim, (i * 83) % 700);
        lv_anim_start(&anim);
    }
}

static void update_texts_locked(void)
{
    lv_obj_set_style_text_font(s_status_label, &ui_font_serif_24, 0);
    lv_label_set_text(s_status_label, s_status_text);
    lv_label_set_long_mode(s_status_label, LV_LABEL_LONG_DOT);
    lv_obj_set_width(s_status_label, s_width - 24);
    lv_obj_set_height(s_status_label, LV_SIZE_CONTENT);
    lv_obj_set_style_text_align(s_status_label, LV_TEXT_ALIGN_LEFT, 0);
    lv_obj_set_pos(s_status_label, 16, 46);

    lv_obj_set_style_text_font(s_sub_label, &ui_font_sans_10, 0);
    lv_label_set_long_mode(s_sub_label, LV_LABEL_LONG_WRAP);
    lv_obj_set_pos(s_sub_label, 16, 80);
    lv_obj_set_width(s_sub_label, s_width - 25);
    lv_obj_set_style_text_align(s_sub_label, LV_TEXT_ALIGN_LEFT, 0);
    lv_obj_set_height(s_sub_label, LV_SIZE_CONTENT);
    lv_obj_set_style_text_align(s_sub_label, LV_TEXT_ALIGN_LEFT, 0);
    lv_obj_set_style_text_font(s_timer_label, &ui_font_barlow_12, 0);
    lv_obj_align(s_timer_label, LV_ALIGN_TOP_RIGHT, -9, 78);

    lv_obj_add_flag(s_sub_label, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_timer_label, LV_OBJ_FLAG_HIDDEN);
    if (s_trans_viewport) {
        lv_obj_add_flag(s_trans_viewport, LV_OBJ_FLAG_HIDDEN);
        lv_anim_del(s_trans_label, nullptr);
        lv_obj_set_y(s_trans_label, 0);
    }
    if (s_agent_icon_obj) lv_obj_add_flag(s_agent_icon_obj, LV_OBJ_FLAG_HIDDEN);
    if (s_agent_queue) lv_obj_add_flag(s_agent_queue, LV_OBJ_FLAG_HIDDEN);
    if (s_agent_message) lv_obj_add_flag(s_agent_message, LV_OBJ_FLAG_HIDDEN);

    const char *eyebrow = "READY";
    switch (s_scene) {
    case UI_SCENE_PAIRING: eyebrow = "PAIRING"; break;
    case UI_SCENE_RECORDING: eyebrow = "LISTENING"; break;
    case UI_SCENE_TRANSCRIBING: eyebrow = "THINKING"; break;
    case UI_SCENE_ERROR: eyebrow = "ERROR"; break;
    case UI_SCENE_CONFIRM: eyebrow = "CONFIRM"; break;
    case UI_SCENE_MOUSE: eyebrow = "POINTER"; break;
    case UI_SCENE_WHEEL: eyebrow = "WHEEL"; break;
    case UI_SCENE_NONE: eyebrow = "DISPLAY"; break;
    case UI_SCENE_IDLE: eyebrow = "READY"; break;
    default: eyebrow = ""; break;
    }
    if (s_scene == UI_SCENE_TRANSCRIBING) {
        if (strstr(s_status_text, "润色")) eyebrow = "REFINING";
        else if (strstr(s_status_text, "重启")) eyebrow = "UPDATE";
        else if (strstr(s_status_text, "更新")) eyebrow = "UPDATE";
    }
    lv_label_set_text(s_eyebrow_label, eyebrow);
    lv_obj_set_style_bg_color(s_title_bar,
        (s_scene == UI_SCENE_ERROR ? COLOR_ERROR : COLOR_GREEN), 0);

    const char *hint = s_hint_text;

    switch (s_scene) {
    case UI_SCENE_IDLE:
        lv_label_set_text(s_sub_label, "VoiceStick Air");
        lv_obj_clear_flag(s_sub_label, LV_OBJ_FLAG_HIDDEN);
        hint = s_hint_text[0] ? s_hint_text : s_idle_hint_text;
        break;
    case UI_SCENE_PAIRING:
        if (!s_compact) {
            char sub[128];
            strlcpy(sub, s_device_name, sizeof(sub));
            strlcat(sub, " · 蓝牙", sizeof(sub));
            lv_label_set_text(s_sub_label, sub);
            lv_obj_clear_flag(s_sub_label, LV_OBJ_FLAG_HIDDEN);
        }
        hint = s_hint_text[0] ? s_hint_text : "在桌面端选择设备";
        break;
    case UI_SCENE_RECORDING:
        lv_label_set_text(s_status_label, "正在聆听");
        lv_label_set_text(s_timer_label, "00:00");
        lv_obj_clear_flag(s_timer_label, LV_OBJ_FLAG_HIDDEN);
        hint = "单击主键 · 停止";
        break;
    case UI_SCENE_TRANSCRIBING: {
        lv_obj_add_flag(s_sub_label, LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text(s_trans_label, s_hint_text[0] ? s_hint_text : "正在识别语音…");
        lv_obj_set_width(s_trans_label, s_width - 18);
        lv_obj_set_height(s_trans_label, LV_SIZE_CONTENT);
        lv_obj_set_pos(s_trans_label, 0, 0);
        lv_obj_update_layout(s_trans_label);
        const int vh = s_compact ? 132 : 150;
        lv_obj_set_height(s_trans_viewport, vh);
        const int overflow = lv_obj_get_height(s_trans_label) - vh;
        lv_anim_del(s_trans_label, nullptr);
        if (overflow > 4) {
            uint32_t dur = (uint32_t)overflow * 28u;
            if (dur < 2200) dur = 2200;
            if (dur > 16000) dur = 16000;
            lv_anim_t a;
            lv_anim_init(&a);
            lv_anim_set_var(&a, s_trans_label);
            lv_anim_set_exec_cb(&a, confirm_scroll_anim_cb);
            lv_anim_set_values(&a, 0, -overflow);
            lv_anim_set_duration(&a, dur);
            lv_anim_set_playback_duration(&a, dur);
            lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
            lv_anim_set_path_cb(&a, lv_anim_path_ease_in_out);
            lv_anim_start(&a);
        }
        lv_obj_clear_flag(s_trans_viewport, LV_OBJ_FLAG_HIDDEN);
        hint = s_ota_active ? "请勿断开连接" : "摇一摇 · 删除最后一句";
        break;
    }
    case UI_SCENE_ERROR:
        lv_label_set_text(s_sub_label, s_hint_text);
        lv_obj_clear_flag(s_sub_label, LV_OBJ_FLAG_HIDDEN);
        hint = "主键 · 重试";
        break;
    case UI_SCENE_CONFIRM: {
        hint = "主键粘贴 · 双击取消";
        const int vh = s_compact ? 142 : 150;
        lv_obj_set_height(s_confirm_viewport, vh);
        lv_label_set_text(s_confirm_label, s_hint_text);
        lv_obj_set_width(s_confirm_label, s_width - 26);
        lv_obj_set_height(s_confirm_label, LV_SIZE_CONTENT);
        lv_obj_set_style_text_align(s_confirm_label, LV_TEXT_ALIGN_LEFT, 0);
        lv_obj_set_pos(s_confirm_label, 0, 0);
        lv_obj_update_layout(s_confirm_label);
        const int content_h = lv_obj_get_height(s_confirm_label);
        const int overflow = content_h - vh;
        lv_anim_del(s_confirm_label, nullptr);
        if (overflow > 8) {
            uint32_t dur = (uint32_t)overflow * 25u;
            if (dur < 2500) dur = 2500;
            if (dur > 20000) dur = 20000;
            lv_anim_t a;
            lv_anim_init(&a);
            lv_anim_set_var(&a, s_confirm_label);
            lv_anim_set_exec_cb(&a, confirm_scroll_anim_cb);
            lv_anim_set_values(&a, 0, -overflow);
            lv_anim_set_duration(&a, dur);
            lv_anim_set_playback_duration(&a, dur);
            lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
            lv_anim_set_path_cb(&a, lv_anim_path_ease_in_out);
            lv_anim_start(&a);
        }
        break;
    }
    case UI_SCENE_MOUSE:
        lv_label_set_text(s_status_label, "鼠标模式");
        lv_label_set_text(s_sub_label, s_mouse_calibrating ? "校准中 · 请保持不动" : "单击左键 · 侧键右键");
        lv_obj_set_pos(s_sub_label, 0, 80);
        lv_obj_set_width(s_sub_label, s_width);
        lv_obj_set_style_text_align(s_sub_label, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_clear_flag(s_sub_label, LV_OBJ_FLAG_HIDDEN);
        hint = "三击退出 · 长按拖拽";
        break;
    case UI_SCENE_WHEEL:
        lv_label_set_text(s_status_label, "滚轮模式");
        lv_label_set_text(s_sub_label, s_wheel_calibrating ? "校准中 · 请保持不动" : "倾斜滚动");
        lv_obj_set_pos(s_sub_label, 0, 80);
        lv_obj_set_width(s_sub_label, s_width);
        lv_obj_set_style_text_align(s_sub_label, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_clear_flag(s_sub_label, LV_OBJ_FLAG_HIDDEN);
        hint = "松开主键 · 退出";
        break;
    case UI_SCENE_AGENT:
        lv_obj_set_pos(s_status_label, 16, 70);
        lv_label_set_text(s_sub_label, s_hint_text[0] ? s_hint_text : "任务完成");
        lv_obj_set_pos(s_sub_label, 16, 102);
        lv_obj_clear_flag(s_sub_label, LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text(s_agent_message, s_agent_message_text);
        lv_obj_clear_flag(s_agent_message, LV_OBJ_FLAG_HIDDEN);
        if (s_agent_has_icon) lv_obj_clear_flag(s_agent_icon_obj, LV_OBJ_FLAG_HIDDEN);
        if (s_agent_count > 1) {
            char queue[16];
            snprintf(queue, sizeof(queue), "%d/%d", s_agent_index, s_agent_count);
            lv_label_set_text(s_agent_queue, queue);
            lv_obj_clear_flag(s_agent_queue, LV_OBJ_FLAG_HIDDEN);
        }
        hint = "主键 · 打开";
        break;
    case UI_SCENE_NONE:
        hint = s_hint_text;
        break;
    case UI_SCENE_BOOT:
    default:
        break;
    }

    lv_obj_set_style_text_font(s_hint_label, &ui_font_sans_10, 0);
    lv_label_set_long_mode(s_hint_label, LV_LABEL_LONG_DOT);
    lv_obj_set_width(s_hint_label, s_width - 18);
    lv_obj_set_height(s_hint_label, LV_SIZE_CONTENT);
    lv_obj_align(s_hint_label, LV_ALIGN_BOTTOM_MID, 0, -5);
    lv_label_set_text(s_hint_label, hint);

    /* Confirm draft is rendered in s_status_label (configured above); the small
     * draft panel is no longer used. */
}

static void apply_mode_locked(void)
{
    const bool orbit_visible = (s_scene == UI_SCENE_IDLE || s_scene == UI_SCENE_PAIRING ||
                                s_scene == UI_SCENE_RECORDING) && !s_tilt_scale_active;
    if (orbit_visible) {
        lv_obj_clear_flag(s_orbit, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(s_orbit, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_tilt_scale_layer) {
        /* The ruler overlay is only valid on the normal input screens. A scene
         * change (agent notification, confirm, mouse/wheel...) must hide it,
         * otherwise it stays on top of the new screen and garbles LVGL. */
        const bool tilt_scale_visible = s_tilt_scale_active &&
            (s_scene == UI_SCENE_IDLE || s_scene == UI_SCENE_PAIRING ||
             s_scene == UI_SCENE_RECORDING);
        if (tilt_scale_visible) lv_obj_clear_flag(s_tilt_scale_layer, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(s_tilt_scale_layer, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_mouse_layer) {
        if (s_scene == UI_SCENE_MOUSE) {
            lv_obj_clear_flag(s_mouse_layer, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_mouse_layer, LV_OBJ_FLAG_HIDDEN);
        }
    }

    if (s_scene == UI_SCENE_RECORDING) {
        lv_obj_clear_flag(s_wave, LV_OBJ_FLAG_HIDDEN);
        start_wave_anims();
    } else {
        stop_wave_anims();
        lv_obj_add_flag(s_wave, LV_OBJ_FLAG_HIDDEN);
    }

    if (s_scene == UI_SCENE_PAIRING) {
        start_pair_rings();
    } else {
        stop_pair_rings();
    }

    const lv_color_t core_color = s_scene == UI_SCENE_ERROR ? COLOR_ERROR : COLOR_GREEN;
    lv_obj_set_style_bg_color(s_core, core_color, 0);
    lv_obj_set_style_shadow_color(s_core, core_color, 0);
    lv_obj_set_style_bg_color(s_outer_marker, core_color, 0);

    lv_obj_clear_flag(s_top_bar, LV_OBJ_FLAG_HIDDEN);
    if (s_eyebrow_label) {
        if (s_scene == UI_SCENE_BOOT) lv_obj_add_flag(s_eyebrow_label, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_clear_flag(s_eyebrow_label, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_title_bar) {
        if (s_scene == UI_SCENE_CONFIRM || s_scene == UI_SCENE_BOOT) lv_obj_add_flag(s_title_bar, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_clear_flag(s_title_bar, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_footer_line) {
        if (s_scene == UI_SCENE_BOOT) lv_obj_add_flag(s_footer_line, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_clear_flag(s_footer_line, LV_OBJ_FLAG_HIDDEN);
    }

    /* Keep the power estimate out of text-heavy scenes (listening / thinking /
     * confirmation / error), where it would overlap the main status text. */
    if (s_power_label) {
        if (s_scene == UI_SCENE_IDLE) {
            lv_obj_clear_flag(s_power_label, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_power_label, LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (s_confirm_viewport) {
        if (s_scene == UI_SCENE_CONFIRM) {
            lv_obj_clear_flag(s_confirm_viewport, LV_OBJ_FLAG_HIDDEN);
            lv_obj_clear_flag(s_confirm_card, LV_OBJ_FLAG_HIDDEN);
            lv_obj_clear_flag(s_confirm_draft_label, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(s_status_label, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_confirm_viewport, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(s_confirm_card, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(s_confirm_draft_label, LV_OBJ_FLAG_HIDDEN);
            lv_obj_clear_flag(s_status_label, LV_OBJ_FLAG_HIDDEN);
            lv_anim_del(s_confirm_label, nullptr);
            lv_obj_set_y(s_confirm_label, 0);
        }
    }
    if (s_wheel_rail) {
        if (s_scene == UI_SCENE_WHEEL) {
            lv_obj_clear_flag(s_wheel_rail, LV_OBJ_FLAG_HIDDEN);
            lv_obj_clear_flag(s_wheel_thumb, LV_OBJ_FLAG_HIDDEN);
            lv_obj_clear_flag(s_wheel_up, LV_OBJ_FLAG_HIDDEN);
            lv_obj_clear_flag(s_wheel_down, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_wheel_rail, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(s_wheel_thumb, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(s_wheel_up, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(s_wheel_down, LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (s_ota_track) {
        if (s_scene == UI_SCENE_TRANSCRIBING && s_ota_active) lv_obj_clear_flag(s_ota_track, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(s_ota_track, LV_OBJ_FLAG_HIDDEN);
    }

    /* The draft panel is hidden; the confirmation draft is shown in the big
     * status label instead. */
    lv_obj_add_flag(s_panel, LV_OBJ_FLAG_HIDDEN);

    lv_obj_set_style_opa(s_status_label, LV_OPA_TRANSP, 0);
    lv_anim_t status_anim;
    lv_anim_init(&status_anim);
    lv_anim_set_var(&status_anim, s_status_label);
    lv_anim_set_exec_cb(&status_anim, status_fade_cb);
    lv_anim_set_values(&status_anim, LV_OPA_TRANSP, LV_OPA_COVER);
    lv_anim_set_duration(&status_anim, 180);
    lv_anim_start(&status_anim);

    if (s_dimmed) {
        lv_obj_clear_flag(s_dim_overlay, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(s_dim_overlay, LV_OBJ_FLAG_HIDDEN);
    }
}

static void render_current_locked(void)
{
    apply_mode_locked();
    update_texts_locked();
}

static const char *localized_status_text(const char *text)
{
    static const struct {
        const char *en;
        const char *zh;
    } kMap[] = {
        {"READY", "待命"},          {"Ready", "待命"},
        {"PAIRING", "配对"},        {"Pairing", "配对"},
        {"LISTENING", "聆听"},      {"Listening", "聆听"},
        {"PROCESSING", "转写"},     {"Thinking", "转写"},
        {"CONFIRM", "请确认"},      {"Confirm", "请确认"},
        {"Press to send", "确认后粘贴到\n当前输入框"},
        {"Confirm or cancel", "确认后粘贴到\n当前输入框"},
        {"NO SIGNAL", "无信号"},    {"Error", "无信号"},
        {"DISCONNECTED", "未连接"},
        {"PRESS MAIN TO PAIR", "按住主键 · 配对"},
        {"SELECT ON DESKTOP", "在桌面端选择设备"},
        {"RELEASE TO SEND", "松开 · 发送"},
        {"HOLD MAIN TO SPEAK", "单击主键 · 说话"},
        {"ASR / EDGE", "边缘识别"},
        {"UPDATING", "更新中"},
        {"REBOOTING", "重启中"},
        {"FIRMWARE UPDATED", "固件已更新"},
        {"UNKNOWN ERROR", "未知错误"},
        {"Battery low", "电量不足"}, {"battery low", "电量不足"},
        {"BLE init failed", "蓝牙初始化失败"},
        {"Audio init failed", "音频初始化失败"},
    };

    if (!text) {
        return "";
    }
    if (!text[0]) {
        return text;
    }
    for (size_t i = 0; i < sizeof(kMap) / sizeof(kMap[0]); ++i) {
        if (strcmp(text, kMap[i].en) == 0) {
            return kMap[i].zh;
        }
    }
    return text;
}

static void set_scene(ui_scene_t scene, const char *status, const char *hint)
{
    _lock_acquire(&s_lvgl_lock);
    const bool scene_changed = s_scene != scene;
    s_scene = scene;
    strlcpy(s_status_text, localized_status_text(status), sizeof(s_status_text));
    strlcpy(s_hint_text, localized_status_text(hint), sizeof(s_hint_text));
    if (scene == UI_SCENE_RECORDING) {
        s_record_seconds = 0;
        if (s_record_timer) {
            lv_timer_resume(s_record_timer);
        }
    } else if (s_record_timer) {
        lv_timer_pause(s_record_timer);
    }
    if (scene == UI_SCENE_ERROR && s_boot_active && s_boot_layer) {
        s_boot_active = false;
        lv_obj_add_flag(s_boot_layer, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_ready) {
        if (scene_changed) {
            render_current_locked();
        } else {
            update_texts_locked();
        }
    }
    _lock_release(&s_lvgl_lock);
}

static void create_top_bar(void)
{
    const int top_h = s_compact ? 20 : 22;
    s_top_bar = make_obj(s_screen, s_width, top_h, COLOR_BG, LV_OPA_COVER);
    lv_obj_set_pos(s_top_bar, 0, 0);

    const int dot_y = (top_h - 4) / 2;
    s_ble_dot = make_circle(s_top_bar, 4, COLOR_GREEN);
    lv_obj_set_pos(s_ble_dot, 8, dot_y);

    s_top_label = make_label(s_top_bar, "VS AIR", &ui_font_barlow_12, COLOR_TEXT);
    lv_obj_set_pos(s_top_label, 15, (top_h - 14) / 2);
    lv_obj_set_width(s_top_label, s_width - 66);
    lv_obj_set_style_text_align(s_top_label, LV_TEXT_ALIGN_LEFT, 0);
    lv_label_set_long_mode(s_top_label, LV_LABEL_LONG_DOT);

    const int shell_w = 12;
    const int shell_h = 6;
    const int shell_x = s_width - 37;
    s_battery_shell = make_obj(s_top_bar, shell_w, shell_h, COLOR_BG, LV_OPA_TRANSP);
    lv_obj_set_style_border_width(s_battery_shell, 1, 0);
    lv_obj_set_style_border_color(s_battery_shell, COLOR_GREEN, 0);
    lv_obj_set_style_border_opa(s_battery_shell, LV_OPA_70, 0);
    lv_obj_set_style_radius(s_battery_shell, 1, 0);
    lv_obj_set_pos(s_battery_shell, shell_x, (top_h - shell_h) / 2);

    s_battery_fill = make_obj(s_battery_shell, MAX(2, shell_w - 4), MAX(1, shell_h - 3), COLOR_GREEN, LV_OPA_COVER);
    lv_obj_set_style_radius(s_battery_fill, 1, 0);
    lv_obj_set_pos(s_battery_fill, 1, 1);

    /* Keep the positive terminal outside the shell; a child of the shell
     * would be clipped at its right edge on small panels. */
    s_battery_tip = make_obj(s_top_bar, 2, 4, COLOR_GREEN, LV_OPA_70);
    lv_obj_set_style_radius(s_battery_tip, 1, 0);
    lv_obj_set_pos(s_battery_tip, shell_x + shell_w, (top_h - 4) / 2);

    s_battery_label = make_label(s_top_bar, "--%", &ui_font_sans_9, COLOR_MUTED);
    lv_obj_set_pos(s_battery_label, s_width - 23, (top_h - 12) / 2);
    /* 100% needs more than 19 px at 9 px; keep it on one line. */
    lv_obj_set_width(s_battery_label, 23);
    lv_obj_set_style_text_align(s_battery_label, LV_TEXT_ALIGN_RIGHT, 0);

    /* Charging marker shown to the left of the battery while the device is
     * charging (amber "充"). Hidden otherwise. */
    s_charge_label = make_label(s_top_bar, "充", &ui_font_sans_9, COLOR_CHARGE);
    lv_obj_set_pos(s_charge_label, shell_x - (s_compact ? 11 : 12), (top_h - 12) / 2);
    lv_obj_add_flag(s_charge_label, LV_OBJ_FLAG_HIDDEN);

    /* WiFi link indicator: three rising bars (like a signal). Green when
     * connected, dim when not. Sits just left of the charge/battery cluster. */
    {
        /* Fixed 7px-tall group, vertically centred as a whole. Individual bars
         * are bottom-aligned inside it, so differing heights cannot shift the
         * icon's optical centre. */
        static const int kBarH[3] = {3, 5, 7};
        s_wifi_group = make_obj(s_top_bar, 9, 7, COLOR_BG, LV_OPA_TRANSP);
        lv_obj_set_pos(s_wifi_group, shell_x - 21, (top_h - 6) / 2);
        for (int i = 0; i < 3; ++i) {
            s_wifi_bars[i] = make_obj(s_wifi_group, 2, kBarH[i], COLOR_MUTED, LV_OPA_40);
            lv_obj_set_style_radius(s_wifi_bars[i], 0, 0);
            lv_obj_set_pos(s_wifi_bars[i], i * 3, 7 - kBarH[i]);
        }
    }

    lv_obj_t *line = make_obj(s_top_bar, s_width - 8, 1, COLOR_LINE, LV_OPA_COVER);
    lv_obj_set_pos(line, 4, top_h - 1);
}

static void create_orbit(void)
{
    const int orbit_d = s_compact ? 56 : 70;
    s_orbit_d = orbit_d;
    const int orbit_cy = 125;
    const int orbit_x = (s_width - orbit_d) / 2;
    const int orbit_y = orbit_cy - orbit_d / 2;

    s_orbit = make_obj(s_screen, orbit_d, orbit_d, COLOR_BG, LV_OPA_TRANSP);
    lv_obj_set_pos(s_orbit, orbit_x, orbit_y);

    s_ring_outer = make_circle(s_orbit, orbit_d, COLOR_BG);
    lv_obj_set_style_bg_opa(s_ring_outer, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_ring_outer, 1, 0);
    lv_obj_set_style_border_color(s_ring_outer, COLOR_LINE2, 0);
    lv_obj_set_style_border_opa(s_ring_outer, LV_OPA_COVER, 0);
    lv_obj_set_pos(s_ring_outer, 0, 0);

    const int inner_d = s_compact ? 20 : 26;
    s_ring_inner = make_circle(s_orbit, inner_d, COLOR_BG);
    lv_obj_set_style_bg_opa(s_ring_inner, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_ring_inner, 1, 0);
    lv_obj_set_style_border_color(s_ring_inner, COLOR_LINE, 0);
    lv_obj_set_style_border_opa(s_ring_inner, LV_OPA_COVER, 0);
    lv_obj_set_pos(s_ring_inner, (orbit_d - inner_d) / 2, (orbit_d - inner_d) / 2);

    /* Three concentric pulse rings for PAIRING; animated by start_pair_rings(). */
    for (int i = 0; i < PAIR_RING_COUNT; ++i) {
        s_pair_rings[i] = make_pair_ring(s_orbit);
    }

    if (!s_compact) {
        s_cross_h = make_obj(s_orbit, orbit_d, 1, COLOR_GREEN, 18);
        lv_obj_set_pos(s_cross_h, 0, orbit_d / 2);
        s_cross_v = make_obj(s_orbit, 1, orbit_d, COLOR_GREEN, 18);
        lv_obj_set_pos(s_cross_v, orbit_d / 2, 0);
    }

    const int mid_d = s_compact ? 50 : 70;
    s_ring_mid = make_obj(s_orbit, mid_d, mid_d, COLOR_BG, LV_OPA_TRANSP);
    lv_obj_set_pos(s_ring_mid, (orbit_d - mid_d) / 2, (orbit_d - mid_d) / 2);
    lv_obj_set_style_transform_pivot_x(s_ring_mid, LV_PCT(50), 0);
    lv_obj_set_style_transform_pivot_y(s_ring_mid, LV_PCT(50), 0);
    const float radius = (float)(mid_d / 2 - 2);
    s_ring_radius = (int)radius;
    s_ring_center = mid_d / 2;
    s_ring_phase = 0.0f;
    for (int i = 0; i < RING_DOT_COUNT; ++i) {
        const float angle = (6.283185307179586f * (float)i) / (float)RING_DOT_COUNT;
        const int x = mid_d / 2 + (int)(radius * cosf(angle)) - 1;
        const int y = mid_d / 2 + (int)(radius * sinf(angle)) - 1;
        lv_obj_t *dot = make_circle(s_ring_mid, 3, COLOR_GREEN);
        lv_obj_set_style_bg_opa(dot, LV_OPA_80, 0);
        lv_obj_set_pos(dot, x, y);
        s_ring_dots[i] = dot;
    }

    s_outer_marker = make_obj(s_orbit, orbit_d, orbit_d, COLOR_BG, LV_OPA_TRANSP);
    lv_obj_set_pos(s_outer_marker, 0, 0);
    lv_obj_add_flag(s_outer_marker, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_ring_mid, LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_style_transform_pivot_x(s_outer_marker, LV_PCT(50), 0);
    lv_obj_set_style_transform_pivot_y(s_outer_marker, LV_PCT(50), 0);
    lv_obj_t *marker = make_obj(s_outer_marker, 2, s_compact ? 4 : 6, COLOR_GREEN, LV_OPA_COVER);
    lv_obj_set_style_radius(marker, 1, 0);
    lv_obj_set_pos(marker, orbit_d / 2 - 1, 0);

    const int wave_w = s_compact ? 52 : 60;
    s_wave = make_obj(s_orbit, wave_w, 26, COLOR_BG, LV_OPA_TRANSP);
    lv_obj_set_pos(s_wave, orbit_d / 2 - wave_w / 2, orbit_d / 2 - 13);
    for (int i = 0; i < WAVE_BAR_COUNT; ++i) {
        s_wave_bars[i] = make_obj(s_wave, 2, 3, COLOR_GREEN, LV_OPA_COVER);
        lv_obj_set_style_radius(s_wave_bars[i], 1, 0);
        lv_obj_set_user_data(s_wave_bars[i], (void *)(intptr_t)i);
        lv_obj_align(s_wave_bars[i], LV_ALIGN_CENTER, (i - (WAVE_BAR_COUNT - 1) / 2) * 3, 0);
    }
    lv_obj_add_flag(s_wave, LV_OBJ_FLAG_HIDDEN);

    s_core = make_circle(s_orbit, 5, COLOR_GREEN);
    lv_obj_set_pos(s_core, orbit_d / 2 - 2, orbit_d / 2 - 2);
}

static void create_texts(void)
{
    s_eyebrow_label = make_label(s_screen, "READY", &ui_font_sans_9, COLOR_DIM);
    lv_obj_set_pos(s_eyebrow_label, 9, 28);
    lv_obj_set_width(s_eyebrow_label, s_width - 18);
    lv_obj_set_style_text_letter_space(s_eyebrow_label, 1, 0);

    s_title_bar = make_obj(s_screen, 2, 24, COLOR_GREEN, LV_OPA_COVER);
    lv_obj_set_pos(s_title_bar, 9, 44);

    s_status_label = make_label(s_screen, "待命", &ui_font_serif_24, COLOR_TEXT);
    lv_obj_set_width(s_status_label, s_width - 24);
    lv_label_set_long_mode(s_status_label, LV_LABEL_LONG_DOT);
    lv_obj_set_pos(s_status_label, 16, 46);

    s_footer_line = make_obj(s_screen, s_width - 8, 1, COLOR_LINE, LV_OPA_COVER);
    lv_obj_set_pos(s_footer_line, 4, s_compact ? 219 : s_height - 21);

    /* Confirmation viewport: clips a taller label and auto-scrolls down/up for
     * long polished text, so content is never silently cut off. */
    s_confirm_viewport = make_obj(s_screen, s_width - 26, s_compact ? 142 : 140,
                                  COLOR_BG, LV_OPA_TRANSP);
    lv_obj_set_pos(s_confirm_viewport, 13, 58);
    lv_obj_clear_flag(s_confirm_viewport, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_confirm_viewport, LV_OBJ_FLAG_HIDDEN);
    s_confirm_label = make_label(s_confirm_viewport, "", &ui_font_serif_12, COLOR_TEXT);
    lv_obj_set_width(s_confirm_label, s_width - 12);
    lv_label_set_long_mode(s_confirm_label, LV_LABEL_LONG_WRAP);
    lv_obj_set_pos(s_confirm_label, 0, 0);

    s_trans_viewport = make_obj(s_screen, s_width - 18, s_compact ? 132 : 150,
                                 COLOR_BG, LV_OPA_TRANSP);
    lv_obj_set_pos(s_trans_viewport, 9, 78);
    lv_obj_clear_flag(s_trans_viewport, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_trans_viewport, LV_OBJ_FLAG_HIDDEN);
    s_trans_label = make_label(s_trans_viewport, "", &ui_font_sans_10, COLOR_TEXT);
    lv_obj_set_width(s_trans_label, s_width - 18);
    lv_label_set_long_mode(s_trans_label, LV_LABEL_LONG_WRAP);
    lv_obj_set_pos(s_trans_label, 0, 0);

    s_agent_icon_obj = lv_image_create(s_screen);
    lv_image_set_src(s_agent_icon_obj, &s_agent_img);
    lv_obj_set_pos(s_agent_icon_obj, (s_width - 32) / 2, 34);
    lv_obj_add_flag(s_agent_icon_obj, LV_OBJ_FLAG_HIDDEN);

    s_agent_queue = make_label(s_screen, "", &ui_font_sans_10, COLOR_MUTED);
    lv_obj_set_width(s_agent_queue, s_width - 18);
    lv_obj_set_style_text_align(s_agent_queue, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_pos(s_agent_queue, 9, 34);
    lv_obj_add_flag(s_agent_queue, LV_OBJ_FLAG_HIDDEN);

    s_agent_message = make_label(s_screen, "", &ui_font_sans_10, COLOR_MUTED);
    lv_obj_set_width(s_agent_message, s_width - 18);
    lv_label_set_long_mode(s_agent_message, LV_LABEL_LONG_WRAP);
    lv_obj_set_pos(s_agent_message, 9, 122);
    lv_obj_set_height(s_agent_message, 86);
    lv_obj_add_flag(s_agent_message, LV_OBJ_FLAG_HIDDEN);

    s_confirm_card = make_obj(s_screen, s_width - 14, s_compact ? 170 : 140,
                              COLOR_PANEL, LV_OPA_COVER);
    lv_obj_set_pos(s_confirm_card, 7, 38);
    lv_obj_set_style_border_width(s_confirm_card, 1, 0);
    lv_obj_set_style_border_color(s_confirm_card, COLOR_LINE2, 0);
    lv_obj_set_style_radius(s_confirm_card, 6, 0);
    lv_obj_add_flag(s_confirm_card, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_background(s_confirm_card);
    s_confirm_draft_label = make_label(s_screen, "DRAFT", &ui_font_sans_9, COLOR_DIM);
    lv_obj_set_pos(s_confirm_draft_label, 13, 46);
    lv_obj_add_flag(s_confirm_draft_label, LV_OBJ_FLAG_HIDDEN);

    s_wheel_rail = make_obj(s_screen, 1, 88, COLOR_LINE, LV_OPA_COVER);
    lv_obj_set_pos(s_wheel_rail, s_width / 2, 106);
    s_wheel_thumb = make_obj(s_screen, 7, 30, COLOR_GREEN, LV_OPA_COVER);
    lv_obj_set_pos(s_wheel_thumb, s_width / 2 - 3, 135);
    lv_obj_set_style_radius(s_wheel_thumb, 3, 0);
    s_wheel_up = make_label(s_screen, "^", &ui_font_sans_10, COLOR_MUTED);
    lv_obj_align(s_wheel_up, LV_ALIGN_TOP_MID, 0, 93);
    s_wheel_down = make_label(s_screen, "v", &ui_font_sans_10, COLOR_MUTED);
    lv_obj_align(s_wheel_down, LV_ALIGN_TOP_MID, 0, 196);
    lv_obj_add_flag(s_wheel_rail, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_wheel_thumb, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_wheel_up, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_wheel_down, LV_OBJ_FLAG_HIDDEN);

    s_ota_track = make_obj(s_screen, s_width - 28, 4, COLOR_LINE, LV_OPA_COVER);
    lv_obj_set_pos(s_ota_track, 14, 108);
    lv_obj_set_style_radius(s_ota_track, 2, 0);
    s_ota_fill = make_obj(s_ota_track, 1, 4, COLOR_GREEN, LV_OPA_COVER);
    lv_obj_set_pos(s_ota_fill, 0, 0);
    lv_obj_set_style_radius(s_ota_fill, 2, 0);
    lv_obj_add_flag(s_ota_track, LV_OBJ_FLAG_HIDDEN);
    s_ota_active = false;

    s_sub_label = make_label(s_screen, "", &ui_font_sans_10, COLOR_MUTED);
    lv_obj_set_width(s_sub_label, s_width - 16);
    lv_label_set_long_mode(s_sub_label, LV_LABEL_LONG_DOT);
    lv_obj_align(s_sub_label, LV_ALIGN_TOP_MID, 0, 195);
    lv_obj_add_flag(s_sub_label, LV_OBJ_FLAG_HIDDEN);

    s_timer_label = make_label(s_screen, "00:00", &ui_font_barlow_12, COLOR_GREEN);
    lv_obj_set_width(s_timer_label, s_width - 16);
    lv_obj_align(s_timer_label, LV_ALIGN_TOP_MID, 0, 195);
    lv_obj_add_flag(s_timer_label, LV_OBJ_FLAG_HIDDEN);

    s_hint_label = make_label(s_screen, "单击主键 · 说话", &ui_font_serif_12, COLOR_MUTED);
    lv_obj_set_width(s_hint_label, s_width - 16);
    lv_label_set_long_mode(s_hint_label, LV_LABEL_LONG_DOT);
    lv_obj_align(s_hint_label, LV_ALIGN_BOTTOM_MID, 0, s_compact ? -2 : -6);

    /* Live estimated current, small text under the top bar. */
    s_power_label = make_label(s_screen, s_power_text, &ui_font_sans_10, COLOR_TEXT);
    /* Small power estimate lives above the footer, right-aligned; never in the
     * title/eyebrow zone. */
    lv_obj_set_width(s_power_label, s_width - 18);
    lv_obj_set_style_text_align(s_power_label, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_align(s_power_label, LV_ALIGN_BOTTOM_RIGHT, -9, -30);
    lv_obj_set_style_text_align(s_power_label, LV_TEXT_ALIGN_LEFT, 0);
}

static void create_panel(void)
{
    const int panel_w = 122;
    const int panel_h = s_compact ? 58 : 86;
    const int panel_y = s_compact ? 6 : 40;
    s_panel = make_obj(s_screen, panel_w, panel_h, COLOR_PANEL, LV_OPA_COVER);
    lv_obj_set_style_radius(s_panel, 2, 0);
    lv_obj_set_style_border_width(s_panel, 1, 0);
    lv_obj_set_style_border_color(s_panel, COLOR_GREEN, 0);
    lv_obj_set_style_border_opa(s_panel, 90, 0);
    lv_obj_set_pos(s_panel, (s_width - panel_w) / 2, panel_y);

    /* Header is pinned 6 px below the panel top; body starts at 24 px so the
     * two never overlap (previously they collided at y ~45/49). */
    s_panel_header = make_label(s_panel, "草稿 / 确认", &ui_font_sans_9, COLOR_MUTED);
    lv_obj_set_width(s_panel_header, panel_w - 12);
    lv_obj_align(s_panel_header, LV_ALIGN_TOP_MID, 0, s_compact ? 4 : 6);

    s_panel_text = make_label(s_panel, "", &ui_font_sans_10, COLOR_TEXT);
    lv_obj_set_width(s_panel_text, panel_w - 12);
    lv_obj_set_height(s_panel_text, s_compact ? 34 : 56);
    lv_label_set_long_mode(s_panel_text, LV_LABEL_LONG_WRAP);
    lv_obj_align(s_panel_text, LV_ALIGN_TOP_MID, 0, s_compact ? 16 : 24);

    for (int i = 0; i < PANEL_BAR_COUNT; ++i) {
        s_panel_bars[i] = make_obj(s_panel, 14, 2, COLOR_GREEN, LV_OPA_COVER);
        lv_obj_set_pos(s_panel_bars[i], 8 + i * 19, panel_h - (s_compact ? 9 : 7));
    }
    lv_obj_add_flag(s_panel, LV_OBJ_FLAG_HIDDEN);
}

static void create_boot_layer(void)
{
    s_boot_layer = make_obj(s_screen, s_width, s_height, COLOR_BOOT, LV_OPA_COVER);
    lv_obj_set_pos(s_boot_layer, 0, 0);

    /* Two lines start at the vertical centre and spread apart (up / down). */
    s_boot_scan = make_obj(s_boot_layer, s_width, 1, COLOR_GREEN, LV_OPA_TRANSP);
    lv_obj_set_pos(s_boot_scan, 0, s_height / 2);
    s_boot_scan2 = make_obj(s_boot_layer, s_width, 1, COLOR_GREEN, LV_OPA_TRANSP);
    lv_obj_set_pos(s_boot_scan2, 0, s_height / 2);

    s_boot_line_y = s_height / 2;
    s_boot_line = make_obj(s_boot_layer, 0, 2, COLOR_GREEN, LV_OPA_COVER);
    lv_obj_align(s_boot_line, LV_ALIGN_TOP_MID, 0, s_boot_line_y);

    s_boot_mark = lv_image_create(s_boot_layer);
    lv_image_set_src(s_boot_mark, &boot_logo);
    lv_obj_set_style_opa(s_boot_mark, LV_OPA_TRANSP, 0);
    lv_obj_align(s_boot_mark, LV_ALIGN_TOP_MID, 0, s_height / 2 - (s_compact ? 60 : 80));

    s_boot_name = make_label(s_boot_layer, "声 音 / 信 号", &ui_font_serif_12, COLOR_GREEN);
    lv_obj_set_width(s_boot_name, s_width - 24);
    lv_obj_set_style_text_letter_space(s_boot_name, 1, 0);
    lv_obj_set_style_opa(s_boot_name, LV_OPA_TRANSP, 0);
    lv_obj_align(s_boot_name, LV_ALIGN_TOP_MID, 0, s_height / 2 + 18);

    s_boot_sub = make_label(s_boot_layer, "让声音成为文字", &ui_font_sans_10, COLOR_DIM);
    lv_obj_set_width(s_boot_sub, s_width - 30);
    lv_label_set_long_mode(s_boot_sub, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_opa(s_boot_sub, LV_OPA_TRANSP, 0);
    lv_obj_align(s_boot_sub, LV_ALIGN_TOP_MID, 0, s_height / 2 + 38);

    lv_obj_move_foreground(s_boot_layer);
}

static void start_boot_animations(void)
{
    lv_anim_t anim;
    /* Single, constant-speed sweep from the very top to the bottom over the
     * full 2.6s (the old two-phase start was too fast at the top, so it looked
     * like the line began in the middle). */
    lv_anim_init(&anim);
    lv_anim_set_var(&anim, s_boot_scan);
    lv_anim_set_exec_cb(&anim, boot_scan_up_cb);
    lv_anim_set_values(&anim, 0, 1000);
    lv_anim_set_duration(&anim, 2600);
    lv_anim_start(&anim);

    lv_anim_init(&anim);
    lv_anim_set_var(&anim, s_boot_scan2);
    lv_anim_set_exec_cb(&anim, boot_scan_down_cb);
    lv_anim_set_values(&anim, 0, 1000);
    lv_anim_set_duration(&anim, 2600);
    lv_anim_start(&anim);

    lv_anim_init(&anim);
    lv_anim_set_var(&anim, s_boot_line);
    lv_anim_set_exec_cb(&anim, boot_line_cb);
    lv_anim_set_values(&anim, 0, s_compact ? 90 : 118);
    lv_anim_set_duration(&anim, 680);
    lv_anim_set_delay(&anim, 120);
    lv_anim_start(&anim);

    lv_anim_init(&anim);
    lv_anim_set_var(&anim, s_boot_mark);
    lv_anim_set_exec_cb(&anim, boot_vs_opa_cb);
    lv_anim_set_values(&anim, LV_OPA_TRANSP, LV_OPA_COVER);
    lv_anim_set_duration(&anim, 830);
    lv_anim_set_delay(&anim, 220);
    lv_anim_start(&anim);

    lv_anim_init(&anim);
    lv_anim_set_var(&anim, s_boot_name);
    lv_anim_set_exec_cb(&anim, boot_name_opa_cb);
    lv_anim_set_values(&anim, LV_OPA_TRANSP, LV_OPA_COVER);
    lv_anim_set_duration(&anim, 550);
    lv_anim_set_delay(&anim, 650);
    lv_anim_start(&anim);

    lv_anim_init(&anim);
    lv_anim_set_var(&anim, s_boot_sub);
    lv_anim_set_exec_cb(&anim, boot_sub_opa_cb);
    lv_anim_set_values(&anim, LV_OPA_TRANSP, LV_OPA_COVER);
    lv_anim_set_duration(&anim, 500);
    lv_anim_set_delay(&anim, 850);
    lv_anim_start(&anim);

    /* The full-screen boot layer must not be faded as a single object: that
     * creates a full-screen draw layer whose buffer cannot fit in the LVGL
     * heap and permanently stalls draw dispatch.  Hide it with the timer. */

    /* Animation finishes ~2.6s; hold the finished boot screen ~0.9s more before
     * hiding it and entering the main UI ("停顿一会再进主程序"). */
    lv_timer_t *timer = lv_timer_create(boot_timer_cb, 3700, NULL);
    lv_timer_set_repeat_count(timer, 1);
}

void ui_status_start_boot_animation(void)
{
    _lock_acquire(&s_lvgl_lock);
    if (s_boot_layer && !s_boot_played) {
        s_boot_played = true;
        s_boot_active = true;
        lv_obj_clear_flag(s_boot_layer, LV_OBJ_FLAG_HIDDEN);
        start_boot_animations();
        /* Force the first animated frame out now: at 20 fps the normal refresh
         * timer can lag the boot sound by up to 50 ms. */
        lv_refr_now(NULL);
    }
    _lock_release(&s_lvgl_lock);
}

void ui_status_skip_boot_animation(void)
{
    _lock_acquire(&s_lvgl_lock);
    s_boot_played = true;
    s_boot_active = false;
    if (s_boot_layer) {
        lv_obj_add_flag(s_boot_layer, LV_OBJ_FLAG_HIDDEN);
    }
    _lock_release(&s_lvgl_lock);
}

/* Low-rate ring rotation (~10 fps). A continuous lv_anim redraws every frame
 * and kept LVGL from ever idling (watchdog); 10 fps is cheap and looks the same. */
static void ring_rotate_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    if (s_asleep || !s_ring_mid || s_ring_radius <= 0) {
        return;
    }
    if (s_scene == UI_SCENE_CONFIRM || s_scene == UI_SCENE_NONE ||
        s_scene == UI_SCENE_MOUSE) {
        return;  /* orbit hidden */
    }
    /* Rotate the dashed ring by moving the 28 dots along the circle. No
     * transform_rotation (which allocates a temp layer every frame and, over
     * time, exhausts the LVGL heap and stalls draw dispatch -> watchdog). */
    s_ring_phase += 0.035f;  /* ~20 deg/s at 10 fps */
    if (s_ring_phase >= 6.283185307179586f) {
        s_ring_phase -= 6.283185307179586f;
    }
    const float step = 6.283185307179586f / (float)RING_DOT_COUNT;
    for (int i = 0; i < RING_DOT_COUNT; ++i) {
        if (!s_ring_dots[i]) {
            continue;
        }
        const float a = s_ring_phase + step * (float)i;
        const int x = s_ring_center + (int)(s_ring_radius * cosf(a)) - 1;
        const int y = s_ring_center + (int)(s_ring_radius * sinf(a)) - 1;
        lv_obj_set_pos(s_ring_dots[i], x, y);
    }
}

/* Mouse-like focus mode: a minimal instrument "focus reticle" (thin green
 * box + centre dot + < > hints), matching the app's dark/green design language.
 * The status/hint text reuse the normal labels via set_scene(). */
static void create_mouse_layer(void)
{
    s_mouse_layer = make_obj(s_screen, s_width, s_height, COLOR_BG, LV_OPA_TRANSP);
    lv_obj_set_pos(s_mouse_layer, 0, 0);
    lv_obj_add_flag(s_mouse_layer, LV_OBJ_FLAG_HIDDEN);

    const int rw = s_compact ? 66 : 84;
    const int rh = s_compact ? 46 : 56;
    const int cy = 5;

    lv_obj_t *box = make_obj(s_mouse_layer, rw, rh, COLOR_BG, LV_OPA_TRANSP);
    lv_obj_set_style_border_color(box, COLOR_GREEN, 0);
    lv_obj_set_style_border_width(box, 2, 0);
    lv_obj_set_style_radius(box, 10, 0);
    lv_obj_align(box, LV_ALIGN_CENTER, 0, cy);

    lv_obj_t *dot = make_circle(s_mouse_layer, 6, COLOR_GREEN);
    lv_obj_align(dot, LV_ALIGN_CENTER, 0, cy);

    lv_obj_t *left = make_label(s_mouse_layer, "<", &ui_font_serif_24, COLOR_GREEN);
    lv_obj_align(left, LV_ALIGN_CENTER, -(rw / 2 + 12), cy);
    lv_obj_t *right = make_label(s_mouse_layer, ">", &ui_font_serif_24, COLOR_GREEN);
    lv_obj_align(right, LV_ALIGN_CENTER, (rw / 2 + 12), cy);

    /* Use the empty lower third as a compact control legend. */
    lv_obj_t *legend = make_label(s_mouse_layer, "单击 · 左键\n侧键 · 右键\n长按 · 拖拽",
                                  &ui_font_sans_10, COLOR_MUTED);
    lv_obj_set_width(legend, s_width);
    lv_obj_set_style_text_align(legend, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_line_space(legend, 3, 0);
    lv_obj_align(legend, LV_ALIGN_TOP_MID, 0, 162);
}

static void create_tilt_scale(void)
{
    s_tilt_scale_layer = make_obj(s_screen, s_width, s_height, COLOR_BG, LV_OPA_TRANSP);
    lv_obj_set_pos(s_tilt_scale_layer, 0, 0);
    lv_obj_add_flag(s_tilt_scale_layer, LV_OBJ_FLAG_HIDDEN);

    s_tilt_scale_cy = s_height >= 200 ? 125 : s_height / 2;
    const int usable = s_width - 24;
    const int track_x = (s_width - usable) / 2;
    s_tilt_scale_half = (usable - 1) / 2;

    s_tilt_scale_track = make_obj(s_tilt_scale_layer, usable, 2, COLOR_LINE2, LV_OPA_COVER);
    lv_obj_set_style_radius(s_tilt_scale_track, 1, 0);
    lv_obj_set_pos(s_tilt_scale_track, track_x, s_tilt_scale_cy - 1);

    /* Three tick marks on each side of zero (20 / 40 / 60 degrees; same as trigger). */
    for (int i = 1; i <= 3; ++i) {
        const int off = (int)lroundf((float)s_tilt_scale_half * kTiltScaleAngles[i - 1] / kTiltScaleMaxDeg);
        const int tick_h = 6 + i * 3;
        for (int side = 0; side < 2; ++side) {
            const int x = s_width / 2 + (side == 0 ? -off : off);
            lv_obj_t *tick = make_obj(s_tilt_scale_layer, 2, tick_h, COLOR_MUTED, LV_OPA_60);
            lv_obj_set_style_radius(tick, 1, 0);
            lv_obj_set_pos(tick, x - 1, s_tilt_scale_cy - tick_h / 2);
            s_tilt_scale_ticks[(i - 1) + side * 3] = tick;
        }
    }

    static const char *kLabels[7] = {"-3", "-2", "-1", "0", "1", "2", "3"};
    for (int i = 0; i < 7; ++i) {
        const int slot = i - 3;
        const int ai = slot < 0 ? -slot : slot;
        const int off = slot == 0 ? 0 : (int)lroundf((float)s_tilt_scale_half * kTiltScaleAngles[ai - 1] / kTiltScaleMaxDeg);
        const int x = s_width / 2 + (slot < 0 ? -off : off);
        lv_obj_t *label = make_label(s_tilt_scale_layer, kLabels[i], &ui_font_barlow_12,
                                     slot == 0 ? COLOR_TEXT : COLOR_DIM);
        lv_obj_set_width(label, 24);
        lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_pos(label, x - 12, s_tilt_scale_cy + 13);
        s_tilt_scale_labels[i] = label;
    }

    lv_obj_t *zero = make_obj(s_tilt_scale_layer, 2, 16, COLOR_TEXT, LV_OPA_COVER);
    lv_obj_set_style_radius(zero, 1, 0);
    lv_obj_set_pos(zero, s_width / 2 - 1, s_tilt_scale_cy - 8);

    s_tilt_scale_cursor = make_obj(s_tilt_scale_layer, 3, 24, COLOR_GREEN, LV_OPA_COVER);
    lv_obj_set_style_radius(s_tilt_scale_cursor, 1, 0);
    lv_obj_set_pos(s_tilt_scale_cursor, s_width / 2 - 1, s_tilt_scale_cy - 12);
}

void ui_status_set_tilt_scale(float angle_degrees)
{
    if (angle_degrees < -kTiltScaleMaxDeg) angle_degrees = -kTiltScaleMaxDeg;
    if (angle_degrees > kTiltScaleMaxDeg) angle_degrees = kTiltScaleMaxDeg;
    _lock_acquire(&s_lvgl_lock);
    if (s_tilt_scale_layer) {
        if (!s_tilt_scale_active) {
            s_tilt_scale_active = true;
            lv_obj_clear_flag(s_tilt_scale_layer, LV_OBJ_FLAG_HIDDEN);
            if (s_orbit) lv_obj_add_flag(s_orbit, LV_OBJ_FLAG_HIDDEN);
        }
        s_tilt_scale_angle = angle_degrees;
        const float norm = angle_degrees / kTiltScaleMaxDeg;
        const int x = s_width / 2 + (int)lroundf(norm * (float)s_tilt_scale_half);
        lv_obj_set_pos(s_tilt_scale_cursor, x - 1, s_tilt_scale_cy - 12);
        const float abs_deg = angle_degrees < 0.0f ? -angle_degrees : angle_degrees;
        int lit = 0;
        for (int k = 0; k < 3; ++k) if (abs_deg >= kTiltScaleAngles[k]) lit = k + 1;
        for (int i = 1; i <= 3; ++i) {
            const lv_color_t c = i <= lit ? COLOR_GREEN : COLOR_MUTED;
            lv_obj_set_style_bg_color(s_tilt_scale_ticks[i - 1], c, 0);
            lv_obj_set_style_bg_color(s_tilt_scale_ticks[i + 2], c, 0);
        }
    }
    _lock_release(&s_lvgl_lock);
}

void ui_status_clear_tilt_scale(void)
{
    if (!s_tilt_scale_active) return;
    _lock_acquire(&s_lvgl_lock);
    if (s_tilt_scale_active) {
        s_tilt_scale_active = false;
        if (s_tilt_scale_layer) lv_obj_add_flag(s_tilt_scale_layer, LV_OBJ_FLAG_HIDDEN);
        if (s_orbit && (s_scene == UI_SCENE_IDLE || s_scene == UI_SCENE_PAIRING ||
                        s_scene == UI_SCENE_RECORDING)) {
            lv_obj_clear_flag(s_orbit, LV_OBJ_FLAG_HIDDEN);
        }
    }
    _lock_release(&s_lvgl_lock);
}

void ui_status_set_mouse_mode(bool on)
{
    if (on) {
        set_scene(UI_SCENE_MOUSE,
                  s_mouse_calibrating ? "校准中" : "鼠标模式",
                  s_mouse_calibrating ? "请保持静止 · 正在校准" : "倾斜移动 · 主键点击/拖动 · 长按侧键滚动");
    } else {
        ui_status_set_idle();
    }
}

void ui_status_set_mouse_calibrating(bool calibrating)
{
    s_mouse_calibrating = calibrating;
    _lock_acquire(&s_lvgl_lock);
    if (s_scene == UI_SCENE_MOUSE) {
        strlcpy(s_status_text, "鼠标模式", sizeof(s_status_text));
        strlcpy(s_hint_text,
                calibrating ? "校准中 · 请保持不动" : "倾斜移动 · 主键点击/拖动 · 长按侧键滚动",
                sizeof(s_hint_text));
        update_texts_locked();
    }
    _lock_release(&s_lvgl_lock);
}

void ui_status_set_wheel_mode(bool on)
{
    if (on) set_scene(UI_SCENE_WHEEL, "滚轮模式", "倾斜滚动");
    else ui_status_set_idle();
}

void ui_status_set_wheel_calibrating(bool calibrating)
{
    s_wheel_calibrating = calibrating;
    _lock_acquire(&s_lvgl_lock);
    if (s_scene == UI_SCENE_WHEEL) {
        strlcpy(s_status_text, "滚轮模式", sizeof(s_status_text));
        strlcpy(s_hint_text, calibrating ? "校准中 · 请保持不动" : "倾斜滚动",
                sizeof(s_hint_text));
        update_texts_locked();
    }
    _lock_release(&s_lvgl_lock);
}

void ui_status_set_wheel_tilt(float tilt)
{
    if (tilt < -1.0f) tilt = -1.0f;
    if (tilt > 1.0f) tilt = 1.0f;
    _lock_acquire(&s_lvgl_lock);
    if (s_ready && s_scene == UI_SCENE_WHEEL && s_wheel_thumb) {
        /* Rail y=106..194, thumb height 30 -> 58px travel. */
        const int travel = 58;
        const int y = 106 + (int)((1.0f - tilt) * 0.5f * (float)travel + 0.5f);
        lv_obj_set_pos(s_wheel_thumb, s_width / 2 - 3, y);
    }
    _lock_release(&s_lvgl_lock);
}

void ui_status_set_agent(const char *agent, const char *title, const char *message,
                         int index, int count, const uint16_t *icon_rgb565)
{
    _lock_acquire(&s_lvgl_lock);
    s_agent_index = index;
    s_agent_count = count;
    strlcpy(s_agent_message_text, message ? message : "", sizeof(s_agent_message_text));
    s_agent_has_icon = icon_rgb565 != NULL;
    if (s_agent_has_icon) {
        memcpy(s_agent_icon_buf, icon_rgb565, sizeof(s_agent_icon_buf));
    }
    _lock_release(&s_lvgl_lock);
    set_scene(UI_SCENE_AGENT, agent ? agent : "Agent", title ? title : "任务完成");
}

void ui_status_clear_agent(void)
{
    ui_status_set_idle();
}

void ui_status_set_wifi_connected(bool connected)
{
    s_wifi_connected = connected;
    _lock_acquire(&s_lvgl_lock);
    for (int i = 0; i < 3; ++i) {
        if (s_wifi_bars[i]) {
            lv_obj_set_style_bg_color(s_wifi_bars[i], connected ? COLOR_GREEN : COLOR_MUTED, 0);
            lv_obj_set_style_bg_opa(s_wifi_bars[i], connected ? LV_OPA_COVER : LV_OPA_40, 0);
        }
    }
    _lock_release(&s_lvgl_lock);
}

static void create_status_ui(int width)
{
    s_width = width;
    s_height = board_lcd_config().height;
    /* The V2 layout is designed for the 135x240 StickS3 panel; width is the
     * reliable discriminator (height-only would select the old large-screen
     * branch and push the main icon too high). */
    s_compact = (s_height < 180) || (s_width <= 160);

    s_screen = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(s_screen, COLOR_BG, 0);
    lv_obj_set_style_bg_opa(s_screen, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(s_screen, 0, 0);
    lv_obj_clear_flag(s_screen, LV_OBJ_FLAG_SCROLLABLE);

    s_inner_frame = make_obj(s_screen, s_width - 4, s_height - 4, COLOR_BG, LV_OPA_TRANSP);
    lv_obj_set_pos(s_inner_frame, 2, 2);
    lv_obj_set_style_border_width(s_inner_frame, 1, 0);
    lv_obj_set_style_border_color(s_inner_frame, COLOR_LINE, 0);
    lv_obj_set_style_border_opa(s_inner_frame, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_inner_frame, 6, 0);
    lv_obj_clear_flag(s_inner_frame, LV_OBJ_FLAG_SCROLLABLE);

    create_top_bar();
    create_orbit();
    create_texts();
    create_panel();
    create_mouse_layer();
    create_tilt_scale();

    s_dim_overlay = make_obj(s_screen, s_width, s_height, lv_color_black(), LV_OPA_50);
    lv_obj_set_pos(s_dim_overlay, 0, 0);
    lv_obj_add_flag(s_dim_overlay, LV_OBJ_FLAG_HIDDEN);

    create_boot_layer();

    /* lv_obj_create(NULL) creates an independent screen; it must be loaded
     * explicitly or LVGL keeps rendering the default blank screen. */
    lv_screen_load(s_screen);

    s_ready = true;
    s_scene = UI_SCENE_IDLE;
    lv_label_set_text(s_top_label, "VS AIR");
    render_current_locked();
    /* Perpetual ring-rotation / core-pulse animations are intentionally NOT
     * started: they redraw forever, keep LVGL from ever going idle, and (after
     * a downclock) overflow the refresh backlog until the task watchdog fires.
     * The UI is static when idle; only the attitude dot updates on movement. */
    if (!s_att_timer) {
        s_att_timer = lv_timer_create(attitude_timer_cb, 30, NULL);
    }
    if (!s_ring_timer) {
        s_ring_timer = lv_timer_create(ring_rotate_timer_cb, 100, NULL);
        /* V2 keeps the ring static (ring_mid hidden); the old 28-dot rotating
         * animation is dead work, so pause its timer to avoid idle wakeups. */
        lv_timer_pause(s_ring_timer);
    }
    /* The boot animation is started by a dedicated task shortly AFTER init
     * (ui_status_start_boot_animation). Starting it inline here is unreliable:
     * the first full-screen refresh can swallow it before the animation frames
     * land, so it would sometimes show and sometimes not. */

    if (s_record_timer == NULL) {
        s_record_timer = lv_timer_create(record_timer_cb, 1000, NULL);
        lv_timer_pause(s_record_timer);
    }
}

esp_err_t ui_status_init(void)
{
    const board_lcd_t lcd = board_lcd_config();
    s_compact = lcd.height < 180;

    const ledc_timer_config_t backlight_timer = {
        .speed_mode = LCD_BACKLIGHT_LEDC_MODE,
        .duty_resolution = LEDC_TIMER_8_BIT,
        .timer_num = LCD_BACKLIGHT_LEDC_TIMER,
        .freq_hz = LCD_BACKLIGHT_PWM_HZ,
        .clk_cfg = LEDC_USE_RC_FAST_CLK,
    };
    ESP_RETURN_ON_ERROR(ledc_timer_config(&backlight_timer), TAG, "configure backlight timer");

    const ledc_channel_config_t backlight_channel = {
        .gpio_num = lcd.backlight,
        .speed_mode = LCD_BACKLIGHT_LEDC_MODE,
        .channel = LCD_BACKLIGHT_LEDC_CHANNEL,
        .intr_type = LEDC_INTR_DISABLE,
        .timer_sel = LCD_BACKLIGHT_LEDC_TIMER,
        .duty = 0,
        .hpoint = 0,
        .sleep_mode = LEDC_SLEEP_MODE_KEEP_ALIVE,
        .flags.output_invert = lcd.backlight_inverted,
    };
    ESP_RETURN_ON_ERROR(ledc_channel_config(&backlight_channel), TAG, "configure backlight channel");

    spi_bus_config_t bus_config = {
        .sclk_io_num = lcd.sck,
        .mosi_io_num = lcd.mosi,
        .miso_io_num = -1,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = lcd.width * LVGL_DRAW_BUF_LINES * sizeof(lv_color16_t),
    };
    ESP_RETURN_ON_ERROR(spi_bus_initialize(lcd.host, &bus_config, SPI_DMA_CH_AUTO),
                        TAG, "initialize lcd spi bus");

    esp_lcd_panel_io_handle_t io = NULL;
    esp_lcd_panel_io_spi_config_t io_config = {
        .dc_gpio_num = lcd.dc,
        .cs_gpio_num = lcd.cs,
        .pclk_hz = LCD_PIXEL_CLOCK_HZ,
        .lcd_cmd_bits = LCD_CMD_BITS,
        .lcd_param_bits = LCD_PARAM_BITS,
        .spi_mode = 0,
        .trans_queue_depth = 10,
    };
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)lcd.host,
                                                 &io_config, &io),
                        TAG, "create lcd panel io");

    esp_lcd_panel_handle_t panel = NULL;
    ESP_RETURN_ON_ERROR(lcd.new_panel(io, &panel), TAG, "create LCD panel");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_reset(panel), TAG, "reset panel");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_init(panel), TAG, "init panel");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_invert_color(panel, lcd.invert_colors), TAG, "set panel color inversion");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_mirror(panel, lcd.mirror, lcd.mirror), TAG, "mirror panel");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_set_gap(panel, lcd.gap_x, lcd.gap_y), TAG, "set panel gap");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_disp_on_off(panel, true), TAG, "turn display on");

    s_lcd_panel = panel;

    /* Official esp_lvgl_port: it owns the LVGL task, tick timer, mutex, DMA
     * flush and double buffering (the robust path that avoids busy-wait / layer
     * exhaustion). */
    static const lvgl_port_cfg_t port_cfg = ESP_LVGL_PORT_INIT_CONFIG();
    ESP_RETURN_ON_ERROR(lvgl_port_init(&port_cfg), TAG, "lvgl_port_init");

    const lvgl_port_display_cfg_t disp_cfg = {
        .io_handle = io,
        .panel_handle = panel,
        .buffer_size = (uint32_t)(lcd.width * LVGL_DRAW_BUF_LINES),
        .double_buffer = true,
        .hres = (uint32_t)lcd.width,
        .vres = (uint32_t)lcd.height,
        .monochrome = false,
        .rotation = {
            .swap_xy = false,
            .mirror_x = lcd.mirror,
            .mirror_y = lcd.mirror,
        },
        .color_format = LV_COLOR_FORMAT_RGB565,
        .flags = {
            .buff_dma = true,
            .swap_bytes = true,
        },
    };
    s_display = lvgl_port_add_disp(&disp_cfg);
    ESP_RETURN_ON_FALSE(s_display, ESP_ERR_NO_MEM, TAG, "lvgl_port_add_disp");

    if (!lvgl_port_lock(0)) {
        return ESP_ERR_TIMEOUT;
    }
    create_status_ui(lcd.width);
    lvgl_port_unlock();

    lv_mem_monitor_t mem_mon;
    lv_mem_monitor(&mem_mon);
    ESP_LOGI(TAG, "lvgl mem total=%u free=%u biggest=%u used=%u%%", (unsigned)mem_mon.total_size,
             (unsigned)mem_mon.free_size, (unsigned)mem_mon.free_biggest_size,
             (unsigned)mem_mon.used_pct);

    /* Let the port task render the first (dark boot) frame before backlight on. */
    vTaskDelay(pdMS_TO_TICKS(60));
    (void)ui_status_set_brightness(LCD_BACKLIGHT_DEFAULT);

    ESP_LOGI(TAG, "%dx%d display ready (esp_lvgl_port)", lcd.width, lcd.height);
    return ESP_OK;
}

esp_err_t ui_status_set_brightness(uint8_t brightness)
{
    ESP_RETURN_ON_ERROR(ledc_set_duty(LCD_BACKLIGHT_LEDC_MODE,
                                      LCD_BACKLIGHT_LEDC_CHANNEL,
                                      brightness),
                        TAG, "set backlight duty");
    return ledc_update_duty(LCD_BACKLIGHT_LEDC_MODE, LCD_BACKLIGHT_LEDC_CHANNEL);
}

void ui_status_prepare_deep_sleep(void)
{
    (void)ui_status_set_brightness(0);

    _lock_acquire(&s_lvgl_lock);
    if (s_display) {
        esp_lcd_panel_handle_t panel = s_lcd_panel;
        if (panel) {
            ESP_ERROR_CHECK_WITHOUT_ABORT(esp_lcd_panel_disp_on_off(panel, false));
        }
    }
    _lock_release(&s_lvgl_lock);
}

void ui_status_set_device_name(const char *device_name)
{
    strlcpy(s_device_name, device_name && device_name[0] ? device_name : "VS-0000",
            sizeof(s_device_name));
    _lock_acquire(&s_lvgl_lock);
    if (s_ready) {
        lv_label_set_text(s_top_label, "VS AIR");
    }
    _lock_release(&s_lvgl_lock);
}

void ui_status_set_advertising(void)
{
    set_scene(UI_SCENE_PAIRING, "未连接", "按住主键 · 配对");
}

void ui_status_set_pairing(const char *device_name)
{
    ui_status_set_device_name(device_name);
    set_scene(UI_SCENE_PAIRING, "配对", "在桌面端选择设备");
}

bool board_has_display(void)
{
    return true;
}

void ui_status_flash_connected(void)
{
}

void ui_status_set_idle_hint(const char *hint)
{
    const char *localized = localized_status_text(hint);
    /* An empty hint must fall back to the built-in standby prompt, never blank it. */
    const char *next_hint = (localized && localized[0]) ? localized : "单击主键 · 说话";
    _lock_acquire(&s_lvgl_lock);
    strlcpy(s_idle_hint_text, next_hint, sizeof(s_idle_hint_text));
    if (s_scene == UI_SCENE_IDLE && s_ready) {
        strlcpy(s_hint_text, s_idle_hint_text, sizeof(s_hint_text));
        render_current_locked();
    }
    _lock_release(&s_lvgl_lock);
}

void ui_status_set_idle(void)
{
    set_scene(UI_SCENE_IDLE, "待命", s_idle_hint_text);
}

void ui_status_set_idle_dimmed(bool dimmed)
{
    _lock_acquire(&s_lvgl_lock);
    if (s_dimmed != dimmed) {
        s_dimmed = dimmed;
        if (s_ready) {
            render_current_locked();
        }
    }
    _lock_release(&s_lvgl_lock);
}

void ui_status_set_recording(uint32_t session_id)
{
    (void)session_id;
    set_scene(UI_SCENE_RECORDING, "聆听", "松开 · 发送");
}

void ui_status_set_power_ma(int est_ma)
{
    if (est_ma < 0) est_ma = 0;
    s_power_ma_value = est_ma;
    _lock_acquire(&s_lvgl_lock);
    if (s_ready) update_power_label_locked();
    _lock_release(&s_lvgl_lock);
}

void ui_status_set_battery(int level_percent, bool charging, bool usb_powered)
{
    (void)usb_powered;
    if (level_percent < 0) {
        level_percent = 0;
    } else if (level_percent > 100) {
        level_percent = 100;
    }

    s_power_battery_percent = level_percent;
    _lock_acquire(&s_lvgl_lock);
    if (s_ready) {
        const int max_fill = s_compact ? 9 : 12;
        const int fill_width = MAX(1, (level_percent * max_fill) / 100);
        lv_obj_set_width(s_battery_fill, fill_width);
        const lv_color_t fill_color = level_percent <= 20
                                          ? COLOR_ERROR
                                          : (charging ? COLOR_CHARGE : COLOR_GREEN);
        lv_obj_set_style_bg_color(s_battery_fill, fill_color, 0);
        lv_label_set_text_fmt(s_battery_label, "%d%%", level_percent);
        if (charging) {
            lv_obj_set_style_text_color(s_battery_label, COLOR_CHARGE, 0);
            lv_obj_clear_flag(s_charge_label, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_set_style_text_color(s_battery_label, COLOR_MUTED, 0);
            lv_obj_add_flag(s_charge_label, LV_OBJ_FLAG_HIDDEN);
        }
    }
    _lock_release(&s_lvgl_lock);
}

const char *ui_status_output_kind(void)
{
    return "lcd";
}

void ui_status_set_output(uint32_t rgb, uint32_t period_ms, bool low_battery_hint,
                          const char *title, const char *text, const char *icon)
{
    (void)rgb;
    (void)period_ms;
    (void)low_battery_hint;

    if (title && strcmp(title, "Confirm") == 0) {
        set_scene(UI_SCENE_CONFIRM, "请确认", text ? text : "");
        return;
    }

    if (icon && strcmp(icon, "none") == 0) {
        set_scene(UI_SCENE_NONE, title ? title : "待命", text ? text : "");
    } else if (icon && strcmp(icon, "mic") == 0) {
        set_scene(UI_SCENE_RECORDING, title ? title : "聆听", text ? text : "松开 · 发送");
    } else if (icon && strcmp(icon, "thinking") == 0) {
        set_scene(UI_SCENE_TRANSCRIBING, title ? title : "转写", text ? text : "");
    } else if (icon && strcmp(icon, "error") == 0) {
        set_scene(UI_SCENE_ERROR, "无信号", text ? text : "");
    } else {
        set_scene(UI_SCENE_IDLE, title ? title : "待命", text ? text : "");
    }
}

void ui_status_set_partial_text(const char *text)
{
    s_ota_active = false;
    set_scene(UI_SCENE_TRANSCRIBING, "转写", text ? text : "边缘识别");
}

void ui_status_set_ota_progress(uint32_t written, uint32_t size)
{
    char hint[32];
    uint32_t percent = 0;
    if (size > 0) {
        percent = MIN(100, (written * 100) / size);
    }
    s_ota_active = true;
    s_ota_percent = (int)percent;
    snprintf(hint, sizeof(hint), "正在写入 · %" PRIu32 "%%", percent);
    set_scene(UI_SCENE_TRANSCRIBING, "更新固件", hint);
    _lock_acquire(&s_lvgl_lock);
    if (s_ready && s_ota_fill) {
        lv_obj_set_width(s_ota_fill, MAX(1, (s_width - 28) * s_ota_percent / 100));
    }
    _lock_release(&s_lvgl_lock);
}

void ui_status_set_ota_rebooting(void)
{
    s_ota_active = false;
    set_scene(UI_SCENE_TRANSCRIBING, "重启中", "固件已更新");
}

void ui_status_set_error(const char *message)
{
    ESP_LOGE(TAG, "%s", message ? message : "unknown error");
    set_scene(UI_SCENE_ERROR, "无信号", message ? message : "未知错误");
}
