#include <inttypes.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

#include "button_gpio.h"
#include "cJSON.h"
#include "../common/rgb_effect_params.h"
#include "driver/gpio.h"
#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_pm.h"
#include "esp_sleep.h"
#include "esp_idf_version.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "iot_button.h"

#include "audio_pipeline.h"
#include "board.h"
#include "ui_status.h"
#include "voice_ble.h"
#include "wifi_manager.h"
#include "wifi_ota.h"

static const char *TAG = "voice_stick";

/* LVGL object pool: prefer PSRAM, fall back to internal RAM. */
void *voicestick_lvgl_mem_alloc(size_t size)
{
    void *p = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p) p = heap_caps_malloc(size, MALLOC_CAP_8BIT);
    return p;
}

#define BATTERY_REFRESH_FALLBACK_US (10 * 1000000ULL)
#define ACTIVE_WINDOW_TIMEOUT_MS (15 * 1000)
#define ACTIVE_WINDOW_TIMEOUT_US (ACTIVE_WINDOW_TIMEOUT_MS * 1000ULL)
#define HANDSHAKE_WINDOW_TIMEOUT_US (3 * 1000000ULL)
#define FAST_DOWNLINK_WINDOW_US (1500 * 1000LL)
#define FAST_DOWNLINK_NOP_INTERVAL_MS 180
#define FAST_DOWNLINK_NOP_INTERVAL_US (FAST_DOWNLINK_NOP_INTERVAL_MS * 1000LL)
#define DISPLAY_ACTIVE_BRIGHTNESS 112
#define DISPLAY_DIM_BRIGHTNESS 12
#define SCREEN_OFF_TIMEOUT_US (20LL * 1000 * 1000)
#define DEEP_SLEEP_TIMEOUT_US (CONFIG_VOICE_STICK_DEEP_SLEEP_TIMEOUT_S * 1000000ULL)
#define DISCONNECTED_SLEEP_TIMEOUT_US (CONFIG_VOICE_STICK_DISCONNECTED_SLEEP_TIMEOUT_S * 1000000ULL)
#define CONNECTED_SLEEP_TIMEOUT_US (CONFIG_VOICE_STICK_CONNECTED_SLEEP_TIMEOUT_S * 1000000ULL)
#define MAX_BUTTONS 4
#define IMU_MIN_LEASE_MS 500
#define IMU_MAX_LEASE_MS 5000

typedef enum {
    AUDIO_TRIGGER_IMMEDIATE,
    AUDIO_TRIGGER_BUTTON_HOLD,
    AUDIO_TRIGGER_BUTTON_TOGGLE,
} audio_trigger_mode_t;

typedef enum {
    DISPLAY_SCENE_IDLE,
    DISPLAY_SCENE_RECORDING,
    DISPLAY_SCENE_BUSY,
    DISPLAY_SCENE_ERROR,
    DISPLAY_DIRECT,
} display_scene_t;

typedef enum {
    APP_EVENT_BUTTON_DOWN,
    APP_EVENT_BUTTON_UP,
    APP_EVENT_CONTROL_RPC,
    APP_EVENT_BLE_CONNECTED,
    APP_EVENT_BLE_DISCONNECTED,
    APP_EVENT_PAIRING_OPENED,
    APP_EVENT_PAIRING_CLOSED,
    APP_EVENT_WIFI_CHANGED,
    APP_EVENT_POWER_IRQ,
    APP_EVENT_BATTERY_REFRESH,
    APP_EVENT_INACTIVITY_TIMEOUT,
    APP_EVENT_SCREEN_OFF,
    APP_EVENT_HANDSHAKE_TIMEOUT,
    APP_EVENT_ENTER_DEEP_SLEEP,
    APP_EVENT_OTA_BEGIN,
    APP_EVENT_OTA_PROGRESS,
    APP_EVENT_OTA_DONE,
    APP_EVENT_OTA_END,
    APP_EVENT_WIFI_OTA_ERROR,
    APP_EVENT_BUTTON_GESTURE,
} app_event_type_t;

typedef struct {
    app_event_type_t type;
    uint32_t button;
    uint32_t timestamp_ms;
    uint32_t written;
    uint32_t size;
    uint8_t gesture;
    char *json;
} app_event_t;

/* Owned by app_event_task. */
static const board_button_t *s_buttons;
static size_t s_button_count;
static button_handle_t s_button_handles[MAX_BUTTONS];
static uint32_t s_buttons_mask;
static const board_imu_t *s_imu;

static uint16_t s_next_stream_id = 1;

static struct {
    bool active;
    uint16_t stream_id;
    uint16_t seq;
} s_input_stream;

static struct {
    bool active;
    uint16_t stream_id;
    uint32_t seq;
    bool capturing;
    audio_trigger_mode_t trigger_mode;
    int trigger_button_idx;
    bool local_display_feedback;
} s_audio_stream;

static struct {
    bool active;
    uint16_t stream_id;
    uint16_t seq;
    bool include_gyro;
    uint16_t rate_hz;
    uint32_t lease_ms;
    int64_t sample_period_us;
    int64_t lease_until_us;
    int64_t next_sample_us;
} s_imu_stream;

static display_scene_t s_display_scene = DISPLAY_SCENE_IDLE;
static char s_display_text[768];
static char s_output_title[32], s_output_icon[12];

/* ---- Agent completion notifications over WiFi/UDP ---- */
static int s_agent_udp_sock = -1;
static TaskHandle_t s_agent_udp_task_handle;
static TaskHandle_t s_agent_alarm_task_handle;
static void agent_tasks_stop_for_ota(void);
static struct sockaddr_in s_agent_peer;
static bool s_agent_peer_valid;
static bool s_agent_alert_active;
static char s_agent_id[64];
static int s_agent_index;
static int s_agent_count;
static int s_agent_icon_chunks;
static int s_agent_icon_received;
static uint16_t s_agent_icon_buf[32 * 32];
static char s_agent_name[64];
static char s_agent_title[128];
static char s_agent_message[512];
static uint32_t s_output_rgb, s_output_period_ms;
static bool s_output_low_battery_hint;
static bool s_display_dimmed;
static bool s_screen_off;
static esp_timer_handle_t s_screen_off_timer;
static bool s_handshake_window_open;
static bool s_app_controls_nop;
static unsigned s_nop_subscription_epoch;
static uint32_t s_nop_interval_ms = FAST_DOWNLINK_NOP_INTERVAL_MS;
static int64_t s_fast_downlink_until_us;
static int64_t s_fast_downlink_next_nop_us;
static bool s_ota_updating;
static bool s_wifi_ota_active;
/* Sticky from audio capture start until the device returns to Ready. It closes
 * the gaps between recording -> ASR/thinking -> polish -> confirmation, so an
 * Agent alert can never steal the primary-button confirmation press. */
static bool s_agent_interaction_blocked;
static bool s_pairing_open;
static bool s_recording_pm_locked;
static bool s_ota_pm_locked;

static bool s_battery_valid;
static bool s_wifi_low_latency;
static double s_power_session_mah;
static float s_power_est_ma;
static uint32_t s_power_uptime_s;
static esp_timer_handle_t s_power_stats_timer;
static int s_battery_percent;
static bool s_battery_charging;
static bool s_usb_powered;
static bool s_battery_reported;
static int s_last_reported_percent;
static bool s_last_reported_charging;
static bool s_last_reported_usb;
/* EMA low-pass for the level dot (alpha=0.15 @50Hz, ~1.4Hz) to stop static jitter. */
static float s_att_filt_ax;
static float s_att_filt_ay;
static bool s_att_filt_init;
static bool s_tilt_reset_req;
static bool s_side_active;          /* side button currently held (tilt on) */
static int64_t s_button_fast_until_us;
static bool s_mouse_mode;           /* mouse-like focus mode (toggled by primary triple-click) */
static bool s_mouse_ui_cal_done;
static bool s_mouse_scroll_mode;   /* side held -> tilt = wheel scroll */
static bool s_wheel_mode;          /* normal mode: primary double toggles wheel */
static int64_t s_wheel_next_us;
static bool s_wheel_calibrated_logged;
static float s_am_wheel_accum;
static bool s_wheel_tilt_zero_valid;
static float s_wheel_tilt_zero;
static int s_mouse_udp_sock = -1;
static struct sockaddr_in s_mouse_udp_addr;
static bool s_mouse_udp_ready;
/* ---- Air-mouse core ported from tomokusaba/m5stack-ble-mouse (AirMouse.h) ---- */
typedef struct { float x, y, z; } am_vec3;
static void am_reset(void);
static bool s_am_calibrated;
static am_vec3 s_am_bias, s_am_gravity, s_am_prev_accel;
static bool s_am_has_prev;
static int64_t s_am_prev_us;
static int64_t s_am_window_start_us;
static int s_am_cal_n;
static am_vec3 s_am_cal_gyro_sum, s_am_cal_accel_sum;
static am_vec3 s_am_cal_prev_accel;
static bool s_am_cal_has_prev;
static int64_t s_am_still_us;
static bool s_am_moving;            /* air-mouse steady detector says motion */
static bool s_am_fast_cal;           /* wheel mode: allow quicker, slightly looser calibration */
static float s_am_filt_yaw, s_am_filt_pitch;
static float s_am_pend_x, s_am_pend_y;
static float s_att_base_ax;         /* accel at the press instant (baseline) */
static bool s_tilt_local_active;    /* side button held -> local accel sampling for tilt */
static bool s_tilt_long_armed;      /* set by the button long-press event; gates tilt actions */
static bool s_tilt_enabled;         /* host opt-in: tilt runs only while task switching */
static int64_t s_tilt_local_next_us;
static bool s_tilt_baselining;      /* collecting still samples before tilt is enabled */
static int s_tilt_base_n;
static float s_tilt_base_sum_x, s_tilt_base_sum_y;
static int64_t s_tilt_base_start_us;
static float s_att_base_ay;

static esp_pm_lock_handle_t s_cpu_freq_lock;
static esp_pm_lock_handle_t s_screen_freq_lock;
static bool s_screen_boosted;
#if CONFIG_IDF_TARGET_ESP32C3
static esp_pm_lock_handle_t s_button_no_light_sleep;
/* Each held button owns one reference to the same PM lock. */
static bool s_button_pm_locked[MAX_BUTTONS];
#endif
static esp_timer_handle_t s_inactivity_timer;
static int64_t s_last_activity_us;
static int64_t s_mouse_last_active_us;  /* last real mouse motion/button (mouse mode) */
static esp_timer_handle_t s_handshake_timer;
static esp_timer_handle_t s_deep_sleep_timer;
static esp_timer_handle_t s_battery_refresh_timer;
static QueueHandle_t s_app_event_queue;

static void update_battery_status(void);
static void update_ble_link_speed(void);
static void render_display_state(void);
static void queue_app_event(app_event_type_t type);
static void queue_app_event_with_ota(app_event_type_t type, uint32_t written, uint32_t size);

static uint64_t now_timestamp_ms(void)
{
    return (uint64_t)esp_timer_get_time() / 1000ULL;
}

static bool is_external_powered(void)
{
    return s_battery_charging || s_usb_powered;
}

static uint16_t alloc_stream_id(void)
{
    for (int attempt = 0; attempt < 65535; ++attempt) {
        uint16_t id = s_next_stream_id++;
        if (s_next_stream_id == 0) {
            s_next_stream_id = 1;
        }
        if (id == 0) {
            continue;
        }
        if ((s_input_stream.active && s_input_stream.stream_id == id) ||
            (s_audio_stream.active && s_audio_stream.stream_id == id) ||
            (s_imu_stream.active && s_imu_stream.stream_id == id)) {
            continue;
        }
        return id;
    }
    return 1;
}

static esp_err_t init_power_management(void)
{
    const esp_pm_config_t pm_config = {
        .max_freq_mhz = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ,
        .min_freq_mhz = 40,
        .light_sleep_enable = false,
    };
    esp_err_t err = esp_pm_configure(&pm_config);
    if (err != ESP_OK) {
        return err;
    }
    err = esp_pm_lock_create(ESP_PM_CPU_FREQ_MAX, 0, "recording_cpu", &s_cpu_freq_lock);
    if (err != ESP_OK) {
        return err;
    }
    err = esp_pm_lock_create(ESP_PM_CPU_FREQ_MAX, 0, "screen_cpu", &s_screen_freq_lock);
    if (err != ESP_OK) {
        return err;
    }
#if CONFIG_IDF_TARGET_ESP32C3
    return esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "button_held", &s_button_no_light_sleep);
#else
    return ESP_OK;
#endif
}

static bool ensure_wifi_started(void)
{
    if (wifi_manager_ready()) return true;
    ESP_LOGI(TAG, "wifi not started; lazy init");
    esp_err_t err = wifi_manager_init();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "lazy wifi init failed: %s", esp_err_to_name(err));
        return false;
    }
    wifi_manager_status_t st;
    wifi_manager_get_status(&st);
    ui_status_set_wifi_connected(st.connected);
    return true;
}

static bool wait_wifi_connected(uint32_t timeout_ms)
{
    const int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
    while (esp_timer_get_time() < deadline) {
        wifi_manager_status_t status;
        wifi_manager_get_status(&status);
        if (status.connected) return true;
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    return false;
}

static void set_wifi_low_latency(bool on)
{
    s_wifi_low_latency = on;
    if (wifi_manager_ready()) {
        (void)wifi_manager_set_low_latency(on);
    }
}

/* ---- Rough power model (B): classify state each second and integrate mAh.
 * Coefficients are typical values; calibrate with a USB power meter. ---- */
#define PS_BASE_MA 26.0f
#define PS_BLE_SLOW_MA 2.0f
#define PS_BLE_FAST_MA 6.0f
#define PS_BLE_GAME_MA 12.0f
#define PS_WIFI_IDLE_MA 9.0f
#define PS_WIFI_ACTIVE_MA 95.0f
#define PS_SCREEN_BRIGHT_MA 28.0f
#define PS_SCREEN_DIM_MA 7.0f
#define PS_AUDIO_REC_MA 55.0f
#define PS_MOUSE_MA 18.0f

static const char *power_state_name(void)
{
    static char buf[72];
    const char *screen = s_screen_off ? "off" : (s_display_dimmed ? "dim" : "on");
    snprintf(buf, sizeof(buf), "%s%s%s%s|%s|%s",
             s_ota_updating ? "ota," : "",
             s_audio_stream.capturing ? "rec," : "",
             s_mouse_mode ? "mouse," : "",
             s_imu_stream.active ? "imu," : "",
             screen, s_wifi_low_latency ? "wifi_active" : "wifi_idle");
    return buf;
}

static float power_est_ma_now(void)
{
    float ma = PS_BASE_MA;
    if (wifi_manager_ready()) ma += s_wifi_low_latency ? PS_WIFI_ACTIVE_MA : PS_WIFI_IDLE_MA;
    if (!s_screen_off) ma += s_display_dimmed ? PS_SCREEN_DIM_MA : PS_SCREEN_BRIGHT_MA;
    if (s_audio_stream.capturing) ma += PS_AUDIO_REC_MA;
    if (s_mouse_mode) ma += PS_MOUSE_MA;
    if (s_audio_stream.capturing) ma += PS_BLE_FAST_MA;
    else if (s_imu_stream.active) ma += PS_BLE_GAME_MA;
    else ma += PS_BLE_SLOW_MA;
    return ma;
}

static cJSON *build_power_stats_json(void)
{
    cJSON *o = cJSON_CreateObject();
    if (!o) return NULL;
    cJSON_AddNumberToObject(o, "est_ma", (int)(s_power_est_ma + 0.5f));
    cJSON_AddNumberToObject(o, "session_mah", ((int)(s_power_session_mah * 100.0)) / 100.0);
    cJSON_AddNumberToObject(o, "uptime_s", s_power_uptime_s);
    if (s_battery_valid) {
        cJSON_AddNumberToObject(o, "battery_percent", s_battery_percent);
        cJSON_AddBoolToObject(o, "charging", s_battery_charging);
    }
    cJSON_AddStringToObject(o, "state", power_state_name());
    return o;
}

static void power_stats_tick_cb(void *arg)
{
    (void)arg;
    s_power_est_ma = power_est_ma_now();
    s_power_session_mah += (double)s_power_est_ma / 3600.0;
    ui_status_set_power_ma((int)(s_power_est_ma + 0.5f));
    s_power_uptime_s++;
    if ((s_power_uptime_s % 60) == 0) {
        cJSON *o = build_power_stats_json();
        if (o) {
            if (voice_ble_is_ready()) {
                char *p = cJSON_PrintUnformatted(o);
                if (p) {
                    (void)voice_ble_send_event("power.stats", now_timestamp_ms(), p);
                    cJSON_free(p);
                }
            }
            cJSON_Delete(o);
        }
        ESP_LOGI(TAG, "power est=%.0f mA session=%.2f mAh state=%s",
                 s_power_est_ma, s_power_session_mah, power_state_name());
    }
    /* Heartbeat every 5s so the client can detect a hung device. */
    if ((s_power_uptime_s % 5) == 0 && voice_ble_is_ready()) {
        char hb[64];
        snprintf(hb, sizeof(hb), "{\"uptime_s\":%u}", (unsigned)s_power_uptime_s);
        (void)voice_ble_send_event("device.heartbeat", now_timestamp_ms(), hb);
    }
}

static esp_err_t init_power_stats(void)
{
    const esp_timer_create_args_t args = {
        .callback = power_stats_tick_cb,
        .name = "power_stats",
    };
    esp_err_t err = esp_timer_create(&args, &s_power_stats_timer);
    if (err != ESP_OK) return err;
    return esp_timer_start_periodic(s_power_stats_timer, 1000000ULL);
}

static esp_err_t acquire_recording_pm_locks(void)
{
    if (s_recording_pm_locked) {
        return ESP_OK;
    }
    esp_err_t err = esp_pm_lock_acquire(s_cpu_freq_lock);
    if (err != ESP_OK) {
        return err;
    }
    s_recording_pm_locked = true;
    return ESP_OK;
}

static void release_recording_pm_locks(void)
{
    if (!s_recording_pm_locked) {
        return;
    }
    (void)esp_pm_lock_release(s_cpu_freq_lock);
    s_recording_pm_locked = false;
}

static esp_err_t acquire_ota_pm_locks(void)
{
    if (s_ota_pm_locked) {
        return ESP_OK;
    }
    esp_err_t err = esp_pm_lock_acquire(s_cpu_freq_lock);
    if (err != ESP_OK) {
        return err;
    }
    s_ota_pm_locked = true;
    set_wifi_low_latency(true);  /* WiFi OTA needs full-speed radio */
    return ESP_OK;
}

static void release_ota_pm_locks(void)
{
    if (!s_ota_pm_locked) {
        return;
    }
    (void)esp_pm_lock_release(s_cpu_freq_lock);
    s_ota_pm_locked = false;
    set_wifi_low_latency(false);  /* back to modem power-save */
}

static void restart_inactivity_timer(void)
{
    /* Record the last activity time; a periodic checker (not a one-shot timer)
     * decides when to dim/off. This survives busy periods (audio/IMU/OTA) and
     * can never be "lost" like a stopped one-shot timer. */
    s_last_activity_us = esp_timer_get_time();
}

static void restart_deep_sleep_timer(void)
{
    if (!s_deep_sleep_timer) {
        return;
    }
    (void)esp_timer_stop(s_deep_sleep_timer);
    const bool imu_busy = s_imu_stream.active && !s_mouse_mode;
    if (imu_busy || s_audio_stream.capturing || s_ota_updating || is_external_powered()) {
        return;
    }

    uint64_t timeout_us;
    if (voice_ble_is_connected()) {
        /* Stay available to the host; light sleep and the BLE idle interval keep power low. */
        timeout_us = CONNECTED_SLEEP_TIMEOUT_US;
        if (timeout_us == 0) {
            return;
        }
    } else {
        timeout_us = DEEP_SLEEP_TIMEOUT_US;
        if (DISCONNECTED_SLEEP_TIMEOUT_US < timeout_us) {
            timeout_us = DISCONNECTED_SLEEP_TIMEOUT_US;
        }
    }

    if (s_mouse_mode && s_imu_stream.active) {
        /* Mouse mode keeps an IMU stream open; sleep after a long real idle
         * (no motion/buttons), not just because the stream is active. */
        const int64_t idle_us = esp_timer_get_time() - s_mouse_last_active_us;
        if (idle_us > 0) {
            timeout_us = idle_us >= (int64_t)timeout_us ? 1000 : timeout_us - (uint64_t)idle_us;
        }
    }
    esp_err_t err = esp_timer_start_once(s_deep_sleep_timer, timeout_us);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "start deep sleep timer failed: %s", esp_err_to_name(err));
    }
}

static void start_fast_downlink_window(void)
{
    if (s_app_controls_nop || !board_has_display() || !voice_ble_is_connected() || s_handshake_window_open ||
        s_ota_updating || voice_ble_ota_is_active()) {
        return;
    }
    const int64_t now = esp_timer_get_time();
    s_nop_interval_ms = FAST_DOWNLINK_NOP_INTERVAL_MS;
    s_fast_downlink_until_us = now + FAST_DOWNLINK_WINDOW_US;
    s_fast_downlink_next_nop_us = now + FAST_DOWNLINK_NOP_INTERVAL_US;
}

static void stop_fast_downlink_window(void)
{
    s_fast_downlink_until_us = 0;
    s_fast_downlink_next_nop_us = 0;
}

/* MOUSE FEEL LOCK (do NOT change without explicit user request):
 * mouse stream runs at 200 Hz and MUST keep the 7.5 ms game connection
 * interval (rate_hz >= 100 -> request_game_interval). Any change here has
 * historically made the air-mouse feel draggy/jumpy. */
static void update_ble_link_speed(void)
{
    if (!voice_ble_is_connected()) {
        return;
    }
    if (s_ota_updating || voice_ble_ota_is_active()) {
        (void)voice_ble_request_fast_interval();
    } else if (s_imu_stream.active && s_imu_stream.rate_hz >= 100) {
        (void)voice_ble_request_game_interval();
    } else if (s_audio_stream.capturing || esp_timer_get_time() < s_button_fast_until_us) {
        /* A record_toggle action now goes host round-trip; keep the link fast
         * so audio.capture_toggle is not stuck behind slow conn latency. */
        (void)voice_ble_request_fast_interval();
    } else if (!s_handshake_window_open) {
        (void)voice_ble_request_slow_interval();
    }
}

/* Screen stage drives CPU frequency with a PM lock instead of runtime
 * esp_pm_configure(): reconfiguring PM at runtime can trigger the interrupt
 * watchdog while BLE/flash are active. 0 = bright: hold CPU_FREQ_MAX (240MHz);
 * dim/off: release it so DFS drops to the configured minimum. */
static int s_screen_stage = -1;
static void set_screen_stage(int stage)
{
    if (s_screen_stage == stage) {
        return;
    }
    s_screen_stage = stage;
    if (stage < 2) {
        /* Bright or dimmed (still animating): keep full CPU so LVGL can keep up. */
        if (!s_screen_boosted && s_screen_freq_lock) {
            esp_pm_lock_acquire(s_screen_freq_lock);
            s_screen_boosted = true;
        }
    } else if (s_screen_boosted && s_screen_freq_lock) {
        /* Screen fully off (animations stopped): allow downclock. */
        esp_pm_lock_release(s_screen_freq_lock);
        s_screen_boosted = false;
    }
}

static void note_activity(void)
{
    if (s_display_dimmed || s_screen_off) {
        const bool was_off = s_screen_off;
        esp_err_t err = ui_status_set_brightness(DISPLAY_ACTIVE_BRIGHTNESS);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "restore brightness failed: %s", esp_err_to_name(err));
        } else {
            s_display_dimmed = false;
            s_screen_off = false;
            ui_status_set_idle_dimmed(false);
            if (s_screen_off_timer) {
                (void)esp_timer_stop(s_screen_off_timer);
            }
            if (was_off) {
                ui_status_set_screen_asleep(false);
            }
        }
    }
    restart_inactivity_timer();
    restart_deep_sleep_timer();
    update_ble_link_speed();
    set_screen_stage(0);
}

static void render_display_state(void)
{
    if (s_ota_updating || s_pairing_open) {
        return;
    }
    if (!voice_ble_is_connected()) {
        ui_status_set_advertising();
        return;
    }
    if (s_audio_stream.capturing && s_audio_stream.local_display_feedback && s_display_scene != DISPLAY_DIRECT) {
        ui_status_set_recording(s_audio_stream.stream_id);
        return;
    }
    switch (s_display_scene) {
    case DISPLAY_SCENE_IDLE:
        ui_status_set_idle_hint(s_display_text);
        ui_status_set_idle();
        break;
    case DISPLAY_SCENE_RECORDING:
        ui_status_set_recording(0);
        break;
    case DISPLAY_DIRECT:
        ui_status_set_output(s_output_rgb, s_output_period_ms, s_output_low_battery_hint, s_output_title, s_display_text, s_output_icon);
        break;
    case DISPLAY_SCENE_BUSY:
        ui_status_set_partial_text(s_display_text);
        break;
    case DISPLAY_SCENE_ERROR:
        ui_status_set_error(s_display_text[0] ? s_display_text : "Error");
        break;
    }
}

static void emit_stream_closed(uint16_t stream_id, const char *reason)
{
    char data[96];
    snprintf(data, sizeof(data), "{\"stream_id\":%u,\"reason\":\"%s\"}", stream_id, reason);
    (void)voice_ble_send_event("stream.closed", now_timestamp_ms(), data);
}

static bool start_audio_capture(void)
{
    if (!s_audio_stream.active || s_audio_stream.capturing ||
        s_ota_updating || voice_ble_ota_is_active() || !voice_ble_is_connected()) {
        return false;
    }
    s_agent_interaction_blocked = true;
    esp_err_t err = acquire_recording_pm_locks();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "acquire recording pm lock failed: %s", esp_err_to_name(err));
        return false;
    }
    err = audio_pipeline_start(s_audio_stream.stream_id, s_audio_stream.seq);
    if (err != ESP_OK) {
        release_recording_pm_locks();
        ESP_LOGE(TAG, "audio pipeline start failed: %s", esp_err_to_name(err));
        return false;
    }
    s_audio_stream.capturing = true;
    if (!s_app_controls_nop) stop_fast_downlink_window();
    note_activity();
    if (s_audio_stream.local_display_feedback) {
        ui_status_set_recording(s_audio_stream.stream_id);
    }
    /* Recording is already running here, so the cue no longer delays the
     * state transition. Its DAC setup resets the shared ES8311 ADC path, so
     * re-open the input side afterwards before returning. */
    const esp_err_t cue_err = board_speaker_play_record_start();
    if (cue_err != ESP_OK) {
        ESP_LOGW(TAG, "record start cue failed: %s", esp_err_to_name(cue_err));
    }
    const esp_err_t reopen_err = audio_pipeline_reopen_input();
    if (reopen_err != ESP_OK) {
        ESP_LOGW(TAG, "reopen audio input after cue failed: %s", esp_err_to_name(reopen_err));
    }
    return true;
}

static void stop_audio_capture(bool wait_for_exit)
{
    if (!s_audio_stream.capturing) {
        return;
    }
    s_audio_stream.capturing = false;
    (void)audio_pipeline_stop(wait_for_exit);
    (void)board_speaker_play_record_stop();
    s_audio_stream.seq = audio_pipeline_next_seq();
    release_recording_pm_locks();
    start_fast_downlink_window();
    restart_inactivity_timer();
    restart_deep_sleep_timer();
    update_ble_link_speed();
    if (s_audio_stream.local_display_feedback) {
        render_display_state();
    }
}

static void close_imu_stream(bool emit_closed, const char *reason)
{
    if (!s_imu_stream.active) {
        return;
    }
    const uint16_t closed_id = s_imu_stream.stream_id;
    s_imu_stream.active = false;
    s_imu_stream.lease_until_us = 0;
    s_tilt_local_active = false;
    if (s_imu) {
        (void)s_imu->set_enabled(false, false, 0);
    }
    if (emit_closed && reason) {
        emit_stream_closed(closed_id, reason);
    }
    restart_inactivity_timer();
    restart_deep_sleep_timer();
    update_ble_link_speed();
}

static void close_all_streams(bool emit_closed, const char *reason)
{
    if (s_audio_stream.active) {
        const uint16_t id = s_audio_stream.stream_id;
        stop_audio_capture(true);
        s_audio_stream.active = false;
        if (emit_closed && reason) {
            emit_stream_closed(id, reason);
        }
    }
    if (s_imu_stream.active) {
        close_imu_stream(emit_closed, reason);
    }
    if (s_input_stream.active) {
        const uint16_t id = s_input_stream.stream_id;
        s_input_stream.active = false;
        if (emit_closed && reason) {
            emit_stream_closed(id, reason);
        }
    }
}

static void reset_runtime_state(bool emit_closed, const char *reason)
{
    close_all_streams(emit_closed, reason);
    s_app_controls_nop = false;
    stop_fast_downlink_window();
    s_next_stream_id = 1;
    s_display_scene = DISPLAY_SCENE_IDLE;
    s_display_text[0] = '\0';
    render_display_state();
    restart_inactivity_timer();
    restart_deep_sleep_timer();
    update_ble_link_speed();
}

static void send_rpc_json(cJSON *root)
{
    char *printed = cJSON_PrintUnformatted(root);
    if (printed) {
        (void)voice_ble_send_control_json(printed);
        cJSON_free(printed);
    }
}

static void send_rpc_result(bool has_id, double id_num, cJSON *result)
{
    if (!has_id) {
        cJSON_Delete(result);
        return;
    }
    cJSON *resp = cJSON_CreateObject();
    if (!resp) {
        cJSON_Delete(result);
        return;
    }
    cJSON_AddNumberToObject(resp, "id", id_num);
    cJSON_AddItemToObject(resp, "result", result ? result : cJSON_CreateObject());
    send_rpc_json(resp);
    cJSON_Delete(resp);
}

static void send_rpc_error(bool has_id, double id_num, const char *code, const char *message)
{
    if (!has_id) {
        return;
    }
    cJSON *resp = cJSON_CreateObject();
    cJSON *err = cJSON_CreateObject();
    if (!resp || !err) {
        cJSON_Delete(resp);
        cJSON_Delete(err);
        return;
    }
    cJSON_AddNumberToObject(resp, "id", id_num);
    cJSON_AddStringToObject(err, "code", code);
    cJSON_AddStringToObject(err, "message", message);
    cJSON_AddItemToObject(resp, "error", err);
    send_rpc_json(resp);
    cJSON_Delete(resp);
}

static bool json_exact_uint(const cJSON *item, uint64_t *out)
{
    if (!cJSON_IsNumber(item)) {
        return false;
    }
    const double v = item->valuedouble;
    if (!(v >= 0.0 && v <= 9007199254740991.0) || floor(v) != v) {
        return false;
    }
    *out = (uint64_t)v;
    return true;
}

static int find_button_index(const char *name)
{
    if (!name) {
        return -1;
    }
    for (size_t i = 0; i < s_button_count; ++i) {
        if (strcmp(s_buttons[i].name, name) == 0) {
            return (int)i;
        }
    }
    return -1;
}

static void handle_rpc_device_get_info(bool has_id, double id_num)
{
    const esp_app_desc_t *app_desc = esp_app_get_description();
    const char *version = app_desc ? app_desc->version : "unknown";
    const char *uuid = voice_ble_device_uuid();

    cJSON *res = cJSON_CreateObject();
    cJSON_AddNumberToObject(res, "protocol_version", VOICE_BLE_PROTOCOL_VERSION);
    cJSON_AddStringToObject(res, "hardware", board_hardware_name());
    cJSON_AddStringToObject(res, "firmware_version", version);
    if (uuid && uuid[0] != '\0') {
        cJSON_AddStringToObject(res, "device_uuid", uuid);
    }
    cJSON_AddNumberToObject(res, "max_message_bytes", VOICE_BLE_MAX_CONTROL_MESSAGE_BYTES);

    cJSON *window = cJSON_AddObjectToObject(res, "nop_window");
    cJSON_AddNumberToObject(window, "min_interval_ms", 100);
    cJSON_AddNumberToObject(window, "max_interval_ms", 1000);
    cJSON_AddNumberToObject(window, "max_lease_ms", 10000);
    cJSON *buttons = cJSON_AddArrayToObject(res, "buttons");
    for (size_t i = 0; i < s_button_count; ++i) {
        cJSON_AddItemToArray(buttons, cJSON_CreateString(s_buttons[i].name));
    }

    cJSON *streams = cJSON_AddObjectToObject(res, "streams");
    cJSON_AddObjectToObject(streams, "input");

    cJSON *audio_in = cJSON_AddObjectToObject(streams, "audio_in");
    cJSON *codecs = cJSON_AddArrayToObject(audio_in, "codecs");
    cJSON_AddItemToArray(codecs, cJSON_CreateString("opus"));
    cJSON *rates = cJSON_AddArrayToObject(audio_in, "sample_rates");
    cJSON_AddItemToArray(rates, cJSON_CreateNumber(16000));
    cJSON *channels = cJSON_AddArrayToObject(audio_in, "channels");
    cJSON_AddItemToArray(channels, cJSON_CreateNumber(1));
    cJSON *frames = cJSON_AddArrayToObject(audio_in, "frame_ms");
    cJSON_AddItemToArray(frames, cJSON_CreateNumber(60));
    cJSON *triggers = cJSON_AddArrayToObject(audio_in, "triggers");
    cJSON_AddItemToArray(triggers, cJSON_CreateString("button_hold"));
    cJSON_AddItemToArray(triggers, cJSON_CreateString("button_toggle"));
    cJSON_AddItemToArray(triggers, cJSON_CreateString("immediate"));

    if (s_imu) {
        cJSON *imu = cJSON_AddObjectToObject(streams, "imu");
        cJSON *imu_ch = cJSON_AddArrayToObject(imu, "channels");
        cJSON_AddItemToArray(imu_ch, cJSON_CreateString("accel"));
        if (s_imu->has_gyro) {
            cJSON_AddItemToArray(imu_ch, cJSON_CreateString("gyro"));
        }
        cJSON *imu_rates = cJSON_AddArrayToObject(imu, "rates_hz");
        cJSON_AddItemToArray(imu_rates, cJSON_CreateNumber(50));
        if (s_imu->max_rate_hz >= 100) {
            cJSON_AddItemToArray(imu_rates, cJSON_CreateNumber(100));
        }
        if (s_imu->coordinate_frame) {
            cJSON_AddStringToObject(imu, "coordinate_frame", s_imu->coordinate_frame);
        }
        cJSON_AddNumberToObject(imu, "accel_lsb_per_g", s_imu->accel_lsb_per_g);
        if (s_imu->has_gyro) {
            cJSON_AddNumberToObject(imu, "gyro_lsb_per_dps", s_imu->gyro_lsb_per_dps);
        }
        cJSON_AddNumberToObject(imu, "max_lease_ms", IMU_MAX_LEASE_MS);
    }

    if (board_has_display()) {
        cJSON *display = cJSON_AddObjectToObject(res, "display");
        cJSON_AddStringToObject(display, "output", ui_status_output_kind());
        if (!strcmp(ui_status_output_kind(), "rgb")) {
            cJSON *effects = cJSON_AddArrayToObject(display, "effects");
            cJSON_AddItemToArray(effects, cJSON_CreateString("breathe"));
        }
        cJSON *scenes = cJSON_AddArrayToObject(display, "scenes");
        cJSON_AddItemToArray(scenes, cJSON_CreateString("idle"));
        cJSON_AddItemToArray(scenes, cJSON_CreateString("recording"));
        cJSON_AddItemToArray(scenes, cJSON_CreateString("busy"));
        cJSON_AddItemToArray(scenes, cJSON_CreateString("error"));
    } else {
        cJSON_AddNullToObject(res, "display");
    }

    if (s_battery_valid) {
        cJSON *bat = cJSON_AddObjectToObject(res, "battery");
        cJSON_AddNumberToObject(bat, "percent", s_battery_percent);
        cJSON_AddBoolToObject(bat, "charging", s_battery_charging);
        cJSON_AddBoolToObject(bat, "usb_powered", s_usb_powered);
        s_battery_reported = true;
        s_last_reported_percent = s_battery_percent;
        s_last_reported_charging = s_battery_charging;
        s_last_reported_usb = s_usb_powered;
    } else {
        cJSON_AddNullToObject(res, "battery");
    }

    send_rpc_result(has_id, id_num, res);
}

static void handle_rpc_stream_start(bool has_id, double id_num, const cJSON *params)
{
    if (s_ota_updating || voice_ble_ota_is_active()) {
        send_rpc_error(has_id, id_num, "busy", "ota active");
        return;
    }
    if (!cJSON_IsObject(params)) {
        send_rpc_error(has_id, id_num, "invalid_params", "params object required");
        return;
    }
    const cJSON *kind_item = cJSON_GetObjectItemCaseSensitive(params, "kind");
    if (!cJSON_IsString(kind_item)) {
        send_rpc_error(has_id, id_num, "invalid_params", "kind string required");
        return;
    }
    const char *kind = kind_item->valuestring;

    if (strcmp(kind, "input") == 0) {
        if (s_input_stream.active) {
            send_rpc_error(has_id, id_num, "busy", "input stream already active");
            return;
        }
        const uint16_t id = alloc_stream_id();
        s_input_stream.active = true;
        s_input_stream.stream_id = id;
        s_input_stream.seq = 0;

        cJSON *res = cJSON_CreateObject();
        cJSON_AddNumberToObject(res, "stream_id", id);
        cJSON_AddNumberToObject(res, "buttons_mask", s_buttons_mask);
        send_rpc_result(has_id, id_num, res);
        ESP_LOGI(TAG, "stream.start input id=%u mask=0x%" PRIx32, id, s_buttons_mask);
        return;
    }

    if (strcmp(kind, "audio_in") == 0) {
        const bool reuse = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(params, "reuse_matching"));
        if (s_audio_stream.active && !reuse) {
            send_rpc_error(has_id, id_num, "busy", "audio_in stream already active");
            return;
        }
        const cJSON *fmt = cJSON_GetObjectItemCaseSensitive(params, "format");
        if (fmt != NULL) {
            if (!cJSON_IsObject(fmt)) {
                send_rpc_error(has_id, id_num, "invalid_params", "format must be an object");
                return;
            }
            const cJSON *codec = cJSON_GetObjectItemCaseSensitive(fmt, "codec");
            if (codec && (!cJSON_IsString(codec) || strcmp(codec->valuestring, "opus") != 0)) {
                send_rpc_error(has_id, id_num, "unsupported", "unsupported audio codec");
                return;
            }
            uint64_t val = 0;
            const cJSON *sr = cJSON_GetObjectItemCaseSensitive(fmt, "sample_rate");
            if (sr && (!json_exact_uint(sr, &val) || val != 16000)) {
                send_rpc_error(has_id, id_num, "unsupported", "unsupported sample_rate");
                return;
            }
            const cJSON *ch = cJSON_GetObjectItemCaseSensitive(fmt, "channels");
            if (ch && (!json_exact_uint(ch, &val) || val != 1)) {
                send_rpc_error(has_id, id_num, "unsupported", "unsupported channels");
                return;
            }
            const cJSON *fm = cJSON_GetObjectItemCaseSensitive(fmt, "frame_ms");
            if (fm && (!json_exact_uint(fm, &val) || val != 60)) {
                send_rpc_error(has_id, id_num, "unsupported", "unsupported frame_ms");
                return;
            }
        }

        audio_trigger_mode_t trig_mode = AUDIO_TRIGGER_IMMEDIATE;
        int trig_btn = -1;
        const cJSON *trig = cJSON_GetObjectItemCaseSensitive(params, "trigger");
        if (trig != NULL && !cJSON_IsNull(trig)) {
            if (!cJSON_IsObject(trig)) {
                send_rpc_error(has_id, id_num, "invalid_params", "trigger must be an object");
                return;
            }
            const cJSON *mode = cJSON_GetObjectItemCaseSensitive(trig, "mode");
            if (!cJSON_IsString(mode)) {
                send_rpc_error(has_id, id_num, "invalid_params", "trigger.mode required");
                return;
            }
            if (strcmp(mode->valuestring, "immediate") == 0) {
                trig_mode = AUDIO_TRIGGER_IMMEDIATE;
            } else if (strcmp(mode->valuestring, "button_hold") == 0 ||
                       strcmp(mode->valuestring, "button_toggle") == 0) {
                trig_mode = strcmp(mode->valuestring, "button_hold") == 0
                    ? AUDIO_TRIGGER_BUTTON_HOLD : AUDIO_TRIGGER_BUTTON_TOGGLE;
                const cJSON *btn = cJSON_GetObjectItemCaseSensitive(trig, "button");
                if (!cJSON_IsString(btn)) {
                    send_rpc_error(has_id, id_num, "invalid_params", "trigger.button required");
                    return;
                }
                trig_btn = find_button_index(btn->valuestring);
                if (trig_btn < 0) {
                    send_rpc_error(has_id, id_num, "invalid_params", "unknown trigger button");
                    return;
                }
            } else {
                send_rpc_error(has_id, id_num, "unsupported", "unsupported trigger mode");
                return;
            }
        }

        bool local_feedback = false;
        const cJSON *fb = cJSON_GetObjectItemCaseSensitive(params, "local_display_feedback");
        if (fb != NULL) {
            if (!cJSON_IsBool(fb)) {
                send_rpc_error(has_id, id_num, "invalid_params", "local_display_feedback must be bool");
                return;
            }
            local_feedback = cJSON_IsTrue(fb);
        }

        if (s_audio_stream.active) {
            if (s_audio_stream.trigger_mode != trig_mode || s_audio_stream.trigger_button_idx != trig_btn ||
                s_audio_stream.local_display_feedback != local_feedback) {
                send_rpc_error(has_id, id_num, "busy", "audio_in stream already active");
                return;
            }
            cJSON *res = cJSON_CreateObject();
            cJSON_AddNumberToObject(res, "stream_id", s_audio_stream.stream_id);
            send_rpc_result(has_id, id_num, res);
            ESP_LOGI(TAG, "reused audio_in stream id=%u", s_audio_stream.stream_id);
            return;
        }

        const uint16_t id = alloc_stream_id();
        s_audio_stream.active = true;
        s_audio_stream.stream_id = id;
        s_audio_stream.seq = 0;
        s_audio_stream.capturing = false;
        s_audio_stream.trigger_mode = trig_mode;
        s_audio_stream.trigger_button_idx = trig_btn;
        s_audio_stream.local_display_feedback = local_feedback;

        const bool resume_held = trig_mode == AUDIO_TRIGGER_BUTTON_HOLD &&
            cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(params, "start_if_held")) &&
            (s_buttons_mask & (1u << trig_btn)) != 0;
        if ((trig_mode == AUDIO_TRIGGER_IMMEDIATE || resume_held) && !start_audio_capture()) {
            s_audio_stream.active = false;
            send_rpc_error(has_id, id_num, "internal", "failed to start audio capture");
            return;
        }

        cJSON *res = cJSON_CreateObject();
        cJSON_AddNumberToObject(res, "stream_id", id);
        send_rpc_result(has_id, id_num, res);
        ESP_LOGI(TAG, "stream.start audio_in id=%u trigger=%d btn=%d", id, trig_mode, trig_btn);
        return;
    }

    if (strcmp(kind, "imu") == 0) {
        if (!s_imu) {
            send_rpc_error(has_id, id_num, "unsupported", "board has no imu");
            return;
        }
        if (s_imu_stream.active) {
            send_rpc_error(has_id, id_num, "busy", "imu stream already active");
            return;
        }

        const cJSON *fmt = cJSON_GetObjectItemCaseSensitive(params, "format");
        if (!cJSON_IsObject(fmt)) {
            send_rpc_error(has_id, id_num, "invalid_params", "imu format object required");
            return;
        }
        const cJSON *ch_arr = cJSON_GetObjectItemCaseSensitive(fmt, "channels");
        if (!cJSON_IsArray(ch_arr) || cJSON_GetArraySize(ch_arr) == 0) {
            send_rpc_error(has_id, id_num, "invalid_params", "format.channels array required");
            return;
        }
        bool want_accel = false;
        bool want_gyro = false;
        const int ch_count = cJSON_GetArraySize(ch_arr);
        for (int i = 0; i < ch_count; ++i) {
            const cJSON *item = cJSON_GetArrayItem(ch_arr, i);
            if (!cJSON_IsString(item)) {
                send_rpc_error(has_id, id_num, "invalid_params", "channel must be string");
                return;
            }
            if (strcmp(item->valuestring, "accel") == 0) {
                want_accel = true;
            } else if (strcmp(item->valuestring, "gyro") == 0) {
                want_gyro = true;
            } else {
                send_rpc_error(has_id, id_num, "unsupported", "unsupported imu channel");
                return;
            }
        }
        if (!want_accel) {
            send_rpc_error(has_id, id_num, "unsupported", "accel channel required");
            return;
        }
        if (want_gyro && !s_imu->has_gyro) {
            send_rpc_error(has_id, id_num, "unsupported", "board imu has no gyro");
            return;
        }

        uint64_t rate_hz = 0;
        if (!json_exact_uint(cJSON_GetObjectItemCaseSensitive(fmt, "rate_hz"), &rate_hz) ||
            (rate_hz != 50 && rate_hz != 100 && rate_hz != 200) || rate_hz > s_imu->max_rate_hz) {
            send_rpc_error(has_id, id_num, "unsupported", "unsupported imu rate_hz");
            return;
        }

        uint64_t lease_ms = 0;
        if (!json_exact_uint(cJSON_GetObjectItemCaseSensitive(params, "lease_ms"), &lease_ms) ||
            lease_ms < IMU_MIN_LEASE_MS || lease_ms > IMU_MAX_LEASE_MS) {
            send_rpc_error(has_id, id_num, "invalid_params", "lease_ms must be 500..5000");
            return;
        }

        if (!s_imu->set_enabled(true, want_gyro, (uint16_t)rate_hz)) {
            (void)s_imu->set_enabled(false, false, 0);
            send_rpc_error(has_id, id_num, "internal", "failed to enable imu");
            return;
        }

        const uint16_t id = alloc_stream_id();
        const int64_t now = esp_timer_get_time();
        s_imu_stream.active = true;
        s_tilt_local_active = false;
        s_imu_stream.stream_id = id;
        s_imu_stream.seq = 0;
        s_imu_stream.include_gyro = want_gyro;
        s_imu_stream.rate_hz = (uint16_t)rate_hz;
        s_imu_stream.lease_ms = (uint32_t)lease_ms;
        s_imu_stream.sample_period_us = 1000000LL / (int64_t)rate_hz;
        s_imu_stream.lease_until_us = now + (int64_t)lease_ms * 1000LL;
        s_imu_stream.next_sample_us = now + (want_gyro ? 80000LL : 20000LL);
        if (!s_app_controls_nop) stop_fast_downlink_window();

        note_activity();
        cJSON *res = cJSON_CreateObject();
        cJSON_AddNumberToObject(res, "stream_id", id);
        send_rpc_result(has_id, id_num, res);
        ESP_LOGI(TAG, "stream.start imu id=%u gyro=%d rate=%u lease=%" PRIu32,
                 id, want_gyro, (unsigned)rate_hz, s_imu_stream.lease_ms);
        return;
    }

    send_rpc_error(has_id, id_num, "unsupported", "unsupported stream kind");
}

static void handle_rpc_stream_renew(bool has_id, double id_num, const cJSON *params)
{
    uint64_t sid = 0;
    if (!cJSON_IsObject(params) ||
        !json_exact_uint(cJSON_GetObjectItemCaseSensitive(params, "stream_id"), &sid) ||
        sid == 0 || sid > UINT16_MAX) {
        send_rpc_error(has_id, id_num, "invalid_params", "valid stream_id required");
        return;
    }
    if (s_imu_stream.active && s_imu_stream.stream_id == (uint16_t)sid) {
        const int64_t now = esp_timer_get_time();
        s_imu_stream.lease_until_us = now + (int64_t)s_imu_stream.lease_ms * 1000LL;
        send_rpc_result(has_id, id_num, cJSON_CreateObject());
        return;
    }
    send_rpc_error(has_id, id_num, "not_found", "stream not found or not leased");
}

static void handle_rpc_stream_stop(bool has_id, double id_num, const cJSON *params)
{
    uint64_t sid = 0;
    if (!cJSON_IsObject(params) ||
        !json_exact_uint(cJSON_GetObjectItemCaseSensitive(params, "stream_id"), &sid) ||
        sid == 0 || sid > UINT16_MAX) {
        send_rpc_error(has_id, id_num, "invalid_params", "valid stream_id required");
        return;
    }
    const uint16_t id = (uint16_t)sid;
    if (s_input_stream.active && s_input_stream.stream_id == id) {
        s_input_stream.active = false;
        ESP_LOGI(TAG, "stream.stop input id=%u", id);
        send_rpc_result(has_id, id_num, cJSON_CreateObject());
        return;
    }
    if (s_audio_stream.active && s_audio_stream.stream_id == id) {
        stop_audio_capture(true);
        s_audio_stream.active = false;
        ESP_LOGI(TAG, "stream.stop audio_in id=%u", id);
        send_rpc_result(has_id, id_num, cJSON_CreateObject());
        return;
    }
    if (s_imu_stream.active && s_imu_stream.stream_id == id) {
        close_imu_stream(false, NULL);
        ESP_LOGI(TAG, "stream.stop imu id=%u", id);
        send_rpc_result(has_id, id_num, cJSON_CreateObject());
        return;
    }
    send_rpc_error(has_id, id_num, "not_found", "stream not found");
}

static void handle_rpc_display_set(bool has_id, double id_num, const cJSON *params)
{
    if (!board_has_display()) {
        send_rpc_error(has_id, id_num, "unsupported", "board has no display");
        return;
    }
    if (!cJSON_IsObject(params)) {
        send_rpc_error(has_id, id_num, "invalid_params", "params object required");
        return;
    }
    const cJSON *scene_item = cJSON_GetObjectItemCaseSensitive(params, "scene");
    if (!cJSON_IsString(scene_item)) {
        send_rpc_error(has_id, id_num, "invalid_params", "scene string required");
        return;
    }
    display_scene_t scene;
    if (strcmp(scene_item->valuestring, "idle") == 0) {
        scene = DISPLAY_SCENE_IDLE;
    } else if (strcmp(scene_item->valuestring, "recording") == 0) {
        scene = DISPLAY_SCENE_RECORDING;
    } else if (strcmp(scene_item->valuestring, "busy") == 0) {
        scene = DISPLAY_SCENE_BUSY;
    } else if (strcmp(scene_item->valuestring, "error") == 0) {
        scene = DISPLAY_SCENE_ERROR;
    } else {
        send_rpc_error(has_id, id_num, "invalid_params", "unknown display scene");
        return;
    }

    const cJSON *text_item = cJSON_GetObjectItemCaseSensitive(params, "text");
    if (text_item != NULL && !cJSON_IsString(text_item)) {
        send_rpc_error(has_id, id_num, "invalid_params", "text must be string");
        return;
    }

    s_agent_interaction_blocked = (scene != DISPLAY_SCENE_IDLE);
    s_display_scene = scene;
    strlcpy(s_display_text, text_item ? text_item->valuestring : "", sizeof(s_display_text));
    if (scene == DISPLAY_SCENE_IDLE || scene == DISPLAY_SCENE_ERROR) {
        if (!s_app_controls_nop) stop_fast_downlink_window();
    }
    note_activity();
    render_display_state();
    send_rpc_result(has_id, id_num, cJSON_CreateObject());
}

/* ---- WiFi provisioning + WiFi OTA integration ---- */

typedef struct {
    bool has_id;
    double id_num;
} wifi_rpc_task_ctx_t;

static void wifi_ota_progress_cb(uint32_t written, uint32_t size)
{
    queue_app_event_with_ota(APP_EVENT_OTA_PROGRESS, written, size);
}

static void wifi_ota_done_cb(void)
{
    queue_app_event_with_ota(APP_EVENT_OTA_DONE, 0, 0);
}

static void wifi_ota_error_cb(const char *code)
{
    ESP_LOGW(TAG, "wifi ota failed: %s", code ? code : "unknown");
    /* Runs on the wifi_ota task; marshal to app_event_task so the BLE control
     * event is emitted from the single-threaded context. */
    char *printed = NULL;
    cJSON *data = cJSON_CreateObject();
    if (data) {
        cJSON_AddStringToObject(data, "code", code ? code : "failed");
        printed = cJSON_PrintUnformatted(data);
        cJSON_Delete(data);
    }
    if (s_app_event_queue) {
        app_event_t event = {.type = APP_EVENT_WIFI_OTA_ERROR, .json = printed};
        if (xQueueSend(s_app_event_queue, &event, 0) != pdTRUE) {
            if (printed) cJSON_free(printed);
        }
    } else if (printed) {
        cJSON_free(printed);
    }
}

/* Runs on the wifi_manager worker/event context. Marshals the state change onto
 * app_event_task so BLE reporting and activity tracking stay single-threaded. */
static void wifi_event_cb(const char *state, const char *ssid, const char *ip,
                          const char *error_code)
{
    cJSON *data = cJSON_CreateObject();
    if (!data) {
        return;
    }
    cJSON_AddStringToObject(data, "state", state ? state : "");
    cJSON_AddStringToObject(data, "ssid", ssid ? ssid : "");
    cJSON_AddStringToObject(data, "ip", ip ? ip : "");
    cJSON_AddStringToObject(data, "error_code", error_code ? error_code : "");
    char *printed = cJSON_PrintUnformatted(data);
    cJSON_Delete(data);
    if (!printed) {
        return;
    }
    if (!s_app_event_queue) {
        cJSON_free(printed);
        return;
    }
    app_event_t event = {
        .type = APP_EVENT_WIFI_CHANGED,
        .written = (state && strcmp(state, "connected") == 0) ? 1 : 0,
        .json = printed,
    };
    if (xQueueSend(s_app_event_queue, &event, 0) != pdTRUE) {
        ESP_LOGW(TAG, "drop wifi.changed: event queue full");
        cJSON_free(printed);
    }
}

static void wifi_scan_rpc_task(void *arg)
{
    wifi_rpc_task_ctx_t *ctx = (wifi_rpc_task_ctx_t *)arg;
    wifi_scan_entry_t entries[12];
    size_t count = 0;
    esp_err_t err = wifi_manager_scan(entries, 12, &count);
    if (err != ESP_OK) {
        send_rpc_error(ctx->has_id, ctx->id_num, "wifi_unavailable", esp_err_to_name(err));
    } else {
        cJSON *res = cJSON_CreateObject();
        cJSON *networks = res ? cJSON_AddArrayToObject(res, "networks") : NULL;
        if (!res || !networks) {
            cJSON_Delete(res);
            send_rpc_error(ctx->has_id, ctx->id_num, "wifi_unavailable", "out of memory");
        } else {
            for (size_t i = 0; i < count; ++i) {
                cJSON *node = cJSON_CreateObject();
                if (!node) {
                    break;
                }
                cJSON_AddStringToObject(node, "ssid", entries[i].ssid);
                cJSON_AddNumberToObject(node, "rssi", entries[i].rssi);
                cJSON_AddBoolToObject(node, "secure", entries[i].secure);
                cJSON_AddNumberToObject(node, "channel", entries[i].channel);
                cJSON_AddItemToArray(networks, node);
            }
            /* Keep the serialized response under the 1024-byte control limit by
               dropping the weakest networks (array is RSSI-sorted) if needed. */
            char *check = cJSON_PrintUnformatted(res);
            while (check && strlen(check) > 940 && cJSON_GetArraySize(networks) > 0) {
                cJSON_free(check);
                cJSON_DeleteItemFromArray(networks, cJSON_GetArraySize(networks) - 1);
                check = cJSON_PrintUnformatted(res);
            }
            if (check) {
                cJSON_free(check);
            }
            send_rpc_result(ctx->has_id, ctx->id_num, res);
        }
    }
    free(ctx);
    vTaskDelete(NULL);
}

static void handle_rpc_wifi_status(bool has_id, double id_num)
{
    (void)ensure_wifi_started();
    wifi_manager_status_t status;
    wifi_manager_get_status(&status);

    cJSON *res = cJSON_CreateObject();
    if (!res) {
        send_rpc_error(has_id, id_num, "wifi_unavailable", "out of memory");
        return;
    }
    cJSON_AddBoolToObject(res, "wifi_ready", wifi_manager_ready());
    cJSON_AddBoolToObject(res, "connected", status.connected);
    cJSON_AddStringToObject(res, "ssid", status.ssid);
    cJSON_AddStringToObject(res, "ip", status.ip);
    cJSON_AddNumberToObject(res, "rssi", status.rssi);
    send_rpc_result(has_id, id_num, res);
}

static void handle_rpc_wifi_scan(bool has_id, double id_num)
{
    if (!has_id) {
        return;
    }
    if (!ensure_wifi_started()) {
        send_rpc_error(has_id, id_num, "wifi_unavailable", "wifi not ready");
        return;
    }
    wifi_rpc_task_ctx_t *ctx = (wifi_rpc_task_ctx_t *)calloc(1, sizeof(*ctx));
    if (!ctx) {
        send_rpc_error(has_id, id_num, "wifi_unavailable", "out of memory");
        return;
    }
    ctx->has_id = has_id;
    ctx->id_num = id_num;
    if (xTaskCreate(wifi_scan_rpc_task, "wifi_scan_rpc", 4096, ctx, 5, NULL) != pdPASS) {
        free(ctx);
        send_rpc_error(has_id, id_num, "wifi_unavailable", "task create failed");
    }
}

static void handle_rpc_wifi_saved(bool has_id, double id_num)
{
    if (!has_id) return;
    if (!ensure_wifi_started()) {
        send_rpc_error(true, id_num, "wifi_unavailable", "wifi not ready");
        return;
    }
    char names[8][33];
    const size_t count = wifi_manager_saved(names, 8);
    cJSON *res = cJSON_CreateObject();
    cJSON *networks = res ? cJSON_AddArrayToObject(res, "networks") : NULL;
    if (networks) {
        for (size_t i = 0; i < count; ++i) {
            cJSON *item = cJSON_CreateObject();
            if (!item || !cJSON_AddStringToObject(item, "ssid", names[i]) ||
                !cJSON_AddItemToArray(networks, item)) {
                cJSON_Delete(item);
                networks = NULL;
                break;
            }
        }
    }
    if (!networks) {
        cJSON_Delete(res);
        send_rpc_error(true, id_num, "wifi_unavailable", "out of memory");
        return;
    }
    send_rpc_result(true, id_num, res);
}

static void handle_rpc_wifi_profile(bool has_id, double id_num, const cJSON *params, bool forget)
{
    if (!has_id) return;
    const char *ssid = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(params, "ssid"));
    if (!ensure_wifi_started()) {
        send_rpc_error(true, id_num, "wifi_unavailable", "wifi not ready");
        return;
    }
    esp_err_t err = wifi_manager_saved_action(ssid, forget);
    if (err != ESP_OK) {
        send_rpc_error(true, id_num, "wifi_profile_error", esp_err_to_name(err));
        return;
    }
    send_rpc_result(true, id_num, cJSON_CreateObject());
}

static void handle_rpc_wifi_connect(bool has_id, double id_num, const cJSON *params)
{
    if (!has_id) {
        return;
    }
    const char *ssid = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(params, "ssid"));
    const char *password = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(params, "password"));

    if (!ensure_wifi_started()) {
        send_rpc_error(has_id, id_num, "wifi_unavailable", "wifi not ready");
    } else if (!ssid || ssid[0] == '\0' || strlen(ssid) > 32 ||
               (password && strlen(password) > 64)) {
        send_rpc_error(has_id, id_num, "invalid_params", "invalid ssid or password");
    } else if (wifi_manager_connect(ssid, password) != ESP_OK) {
        send_rpc_error(has_id, id_num, "wifi_unavailable", "connect failed to start");
    } else {
        cJSON *res = cJSON_CreateObject();
        cJSON_AddBoolToObject(res, "connecting", true);
        send_rpc_result(has_id, id_num, res);
    }
}

static void handle_rpc_wifi_disconnect(bool has_id, double id_num)
{
    if (!has_id) {
        return;
    }
    if (!ensure_wifi_started()) {
        send_rpc_error(has_id, id_num, "wifi_unavailable", "wifi not ready");
    } else if (wifi_manager_disconnect() != ESP_OK) {
        send_rpc_error(has_id, id_num, "wifi_unavailable", "disconnect failed");
    } else {
        send_rpc_result(has_id, id_num, cJSON_CreateObject());
    }
}

static void handle_rpc_wifi_ota_start(bool has_id, double id_num, const cJSON *params)
{
    if (!has_id) {
        return;
    }
    const char *url = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(params, "url"));
    const char *sha = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(params, "sha256"));
    uint64_t size = 0;
    const cJSON *size_item = cJSON_GetObjectItemCaseSensitive(params, "size");

    if (!url || url[0] == '\0' || !sha || !json_exact_uint(size_item, &size) || size == 0) {
        send_rpc_error(has_id, id_num, "invalid_params", "url, sha256 and size required");
        return;
    }
    if (strlen(sha) != 64) {
        send_rpc_error(has_id, id_num, "invalid_params", "sha256 must be 64 hex chars");
        return;
    }
    if (!ensure_wifi_started()) {
        send_rpc_error(has_id, id_num, "wifi_unavailable", "wifi not ready");
        return;
    }
    if (!wait_wifi_connected(15000)) {
        send_rpc_error(has_id, id_num, "wifi_unavailable", "wifi connecting");
        return;
    }
    if (s_ota_updating || voice_ble_ota_is_active() || wifi_ota_is_active()) {
        send_rpc_error(has_id, id_num, "busy", "ota already active");
        return;
    }

    /* Free the two agent task stacks before creating the 8 KB OTA task. */
    agent_tasks_stop_for_ota();
    s_wifi_ota_active = true;
    set_wifi_low_latency(true);  /* full-speed radio for the download */
    esp_err_t err = wifi_ota_start(url, sha, (uint32_t)size, wifi_ota_progress_cb,
                                   wifi_ota_done_cb, wifi_ota_error_cb);
    if (err != ESP_OK) {
        s_wifi_ota_active = false;
        set_wifi_low_latency(false);
        send_rpc_error(has_id, id_num, "ota_failed", esp_err_to_name(err));
        return;
    }
    queue_app_event_with_ota(APP_EVENT_OTA_BEGIN, 0, (uint32_t)size);
    cJSON *res = cJSON_CreateObject();
    cJSON_AddBoolToObject(res, "started", true);
    send_rpc_result(has_id, id_num, res);
}

static void handle_control_rpc(const char *json)
{
    cJSON *root = cJSON_Parse(json);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return;
    }

    bool has_id = false;
    double id_num = 0;
    const cJSON *id_item = cJSON_GetObjectItemCaseSensitive(root, "id");
    uint64_t parsed_id = 0;
    if (id_item != NULL) {
        if (!json_exact_uint(id_item, &parsed_id) || parsed_id == 0) {
            cJSON_Delete(root);
            return;
        }
        has_id = true;
        id_num = (double)parsed_id;
    }

    const cJSON *method_item = cJSON_GetObjectItemCaseSensitive(root, "method");
    const cJSON *params = cJSON_GetObjectItemCaseSensitive(root, "params");
    if (!cJSON_IsString(method_item)) {
        send_rpc_error(has_id, id_num, "invalid_params", "method string required");
        cJSON_Delete(root);
        return;
    }
    const char *method = method_item->valuestring;

    /* Renewals keep IMU alive without waking the display if already dimmed. */
    if (strcmp(method, "stream.renew") != 0 && strcmp(method, "link.set_nop_window") != 0) {
        note_activity();
    }

    if (strcmp(method, "device.get_info") == 0) {
        handle_rpc_device_get_info(has_id, id_num);
    } else if (strcmp(method, "link.set_nop_window") == 0) {
        uint64_t interval = 0, lease = 0;
        const cJSON *item = cJSON_GetObjectItemCaseSensitive(params, "interval_ms");
        if (!has_id) {
            cJSON_Delete(root);
            return;
        }
        unsigned epoch = voice_ble_stream_unsubscriptions();
        if (!json_exact_uint(cJSON_GetObjectItemCaseSensitive(params, "lease_ms"), &lease) ||
                   lease > 10000 || (lease == 0 ? item != NULL :
                   (!json_exact_uint(item, &interval) || interval < 100 || interval > 1000))) {
            send_rpc_error(has_id, id_num, "invalid_params", "invalid NOP interval or lease");
        } else if (lease && (!voice_ble_is_ready() || s_ota_updating || voice_ble_ota_is_active())) {
            send_rpc_error(has_id, id_num, "busy", "link unavailable");
        } else {
            int64_t now = esp_timer_get_time();
            s_nop_subscription_epoch = epoch;
            s_app_controls_nop = true;
            s_nop_interval_ms = interval;
            s_fast_downlink_until_us = lease ? now + lease * 1000 : 0;
            s_fast_downlink_next_nop_us = now + interval * 1000;
            send_rpc_result(has_id, id_num, cJSON_CreateObject());
        }
    } else if (strcmp(method, "device.reset") == 0) {
        reset_runtime_state(false, NULL);
        send_rpc_result(has_id, id_num, cJSON_CreateObject());
        ESP_LOGI(TAG, "device.reset completed");
    } else if (strcmp(method, "stream.start") == 0) {
        handle_rpc_stream_start(has_id, id_num, params);
    } else if (strcmp(method, "stream.renew") == 0) {
        handle_rpc_stream_renew(has_id, id_num, params);
    } else if (strcmp(method, "stream.stop") == 0) {
        handle_rpc_stream_stop(has_id, id_num, params);
    } else if (strcmp(method, "mouse.net") == 0) {
        const char *ip = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(params, "ip"));
        const cJSON *portj = cJSON_GetObjectItemCaseSensitive(params, "port");
        const int port = cJSON_IsNumber(portj) ? portj->valueint : 0;
        if (port == 0) {
            /* port 0 = disable UDP, fall back to BLE */
            s_mouse_udp_ready = false;
            send_rpc_result(has_id, id_num, cJSON_CreateObject());
            return;
        }
        if (!wifi_manager_ready()) {
            send_rpc_error(has_id, id_num, "busy", "wifi not ready");
            return;
        }
        if (!ip || ip[0] == '\0' || port <= 0 || port > 65535) {
            send_rpc_error(has_id, id_num, "invalid_params", "mouse.net needs ip and port");
            return;
        }
        if (s_mouse_udp_sock < 0) {
            s_mouse_udp_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        }
        struct sockaddr_in addr;
        memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_port = htons((uint16_t)port);
        if (s_mouse_udp_sock >= 0 && inet_pton(AF_INET, ip, &addr.sin_addr) == 1) {
            s_mouse_udp_addr = addr;
            s_mouse_udp_ready = true;
            send_rpc_result(has_id, id_num, cJSON_CreateObject());
            ESP_LOGI(TAG, "mouse.net -> %s:%d (udp)", ip, port);
        } else {
            s_mouse_udp_ready = false;
            send_rpc_error(has_id, id_num, "internal", "udp setup failed");
        }
        return;
    } else if (strcmp(method, "mouse.mode") == 0 && has_id) {
        const cJSON *onj = cJSON_GetObjectItemCaseSensitive(params, "on");
        const bool on = cJSON_IsTrue(onj) || (cJSON_IsNumber(onj) && onj->valueint != 0);
        s_mouse_mode = on;
        if (on) {
            (void)voice_ble_request_game_interval();
        } else {
            (void)voice_ble_request_slow_interval();
        }
        (void)voice_ble_send_event(on ? "mouse.mode.on" : "mouse.mode.off", now_timestamp_ms(), "{}");
        s_mouse_ui_cal_done = false;
        s_mouse_last_active_us = esp_timer_get_time();
        s_mouse_scroll_mode = false;
        s_wheel_mode = false;
        s_am_fast_cal = false;
        s_am_wheel_accum = 0.0f;
        ui_status_set_mouse_mode(on);
        ui_status_set_mouse_calibrating(on);
        (void)board_speaker_play_cue(on ? 1 : 2);
        send_rpc_result(has_id, id_num, cJSON_CreateObject());
        return;
    } else if (strcmp(method, "tilt.mode") == 0 && has_id) {
        /* Tilt is opt-in: the host enables it only while Alt+Tab task switching is
         * active, so the IMU stays off the rest of the time. */
        const cJSON *onj = cJSON_GetObjectItemCaseSensitive(params, "on");
        const bool on = cJSON_IsTrue(onj) || (cJSON_IsNumber(onj) && onj->valueint != 0);
        s_tilt_enabled = on;
        if (!on) {
            s_tilt_long_armed = false;
            s_tilt_reset_req = true;
            /* No tilt work outside task switching, so hide the on-screen scale
             * and level dot rather than leaving stale marks. */
            ui_status_set_attitude(0.0f, 0.0f);
            ui_status_clear_tilt_scale();
        }
        send_rpc_result(has_id, id_num, cJSON_CreateObject());
        return;
    } else if (strcmp(method, "wheel.mode") == 0 && has_id) {
        const cJSON *onj = cJSON_GetObjectItemCaseSensitive(params, "on");
        const bool on = cJSON_IsTrue(onj) || (cJSON_IsNumber(onj) && onj->valueint != 0);
        s_wheel_mode = on;
        s_wheel_next_us = 0;
        s_am_wheel_accum = 0.0f;
        s_am_pend_x = 0.0f;
        s_am_pend_y = 0.0f;
        if (on) {
            am_reset();
            s_am_fast_cal = true;
            s_wheel_calibrated_logged = false;
            s_wheel_tilt_zero_valid = false;
            (void)s_imu->set_enabled(true, true, 100);
            (void)board_speaker_play_cue(1);
            ui_status_set_wheel_mode(true);
            ui_status_set_wheel_tilt(0.0f);
            ui_status_set_wheel_calibrating(true);
        } else {
            s_am_fast_cal = false;
            if (!s_imu_stream.active && s_imu) (void)s_imu->set_enabled(false, false, 0);
            (void)board_speaker_play_cue(2);
            ui_status_set_wheel_calibrating(false);
            ui_status_set_wheel_tilt(0.0f);
            ui_status_set_wheel_mode(false);
        }
        ESP_LOGI(TAG, "wheel mode RPC %s", on ? "ON" : "OFF");
        send_rpc_result(has_id, id_num, cJSON_CreateObject());
        return;
    } else if (strcmp(method, "audio.capture_toggle") == 0 && has_id) {
        if (!s_audio_stream.active) {
            send_rpc_error(has_id, id_num, "not_ready", "audio_in stream not active");
        } else if (s_ota_updating) {
            send_rpc_error(has_id, id_num, "busy", "ota is updating");
        } else if (s_audio_stream.capturing) {
            stop_audio_capture(false);
            send_rpc_result(has_id, id_num, cJSON_CreateObject());
        } else if (start_audio_capture()) {
            send_rpc_result(has_id, id_num, cJSON_CreateObject());
        } else {
            send_rpc_error(has_id, id_num, "internal", "failed to start audio capture");
        }
        return;
    } else if (strcmp(method, "audio.volume") == 0 && has_id) {
        const cJSON *volj = cJSON_GetObjectItemCaseSensitive(params, "volume");
        const int vol = cJSON_IsNumber(volj) ? volj->valueint : -1;
        if (vol < 0 || vol > 100) {
            send_rpc_error(has_id, id_num, "invalid_params", "volume must be 0..100");
        } else {
            (void)board_speaker_set_cue_volume((uint8_t)vol);
            send_rpc_result(has_id, id_num, cJSON_CreateObject());
        }
        return;
    } else if (strcmp(method, "audio.cue") == 0 && has_id) {
        const cJSON *kindj = cJSON_GetObjectItemCaseSensitive(params, "kind");
        const int kind = cJSON_IsNumber(kindj) ? kindj->valueint : 0;
        if (kind < 1 || kind > 7) {
            send_rpc_error(has_id, id_num, "invalid_params", "kind must be 1..7");
        } else if (s_audio_stream.capturing || audio_pipeline_is_running()) {
            /* Never touch I2S/audio output while capture/pipeline is active: it
             * can break the microphone path and leave the next recording mute. */
            send_rpc_result(has_id, id_num, cJSON_CreateObject());
        } else {
            (void)board_speaker_play_cue((uint8_t)kind);
            send_rpc_result(has_id, id_num, cJSON_CreateObject());
        }
        return;
    } else if (strcmp(method, "power.get_stats") == 0 && has_id) {
        cJSON *o = build_power_stats_json();
        if (o) send_rpc_result(has_id, id_num, o);
        else send_rpc_error(has_id, id_num, "internal", "power stats unavailable");
        return;
    } else if (strcmp(method, "output.set") == 0 && has_id) {
        const char *kind = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(params, "kind"));
        const char *title = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(params, "title"));
        const char *text = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(params, "text"));
        const char *icon = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(params, "icon"));
        const cJSON *hint = cJSON_GetObjectItemCaseSensitive(params, "low_battery_hint");
        uint64_t rgb = 0;
        uint32_t period_ms = 0;
        if (!board_has_display() || !kind || strcmp(kind, ui_status_output_kind())) {
            send_rpc_error(has_id, id_num, "unsupported", "output unavailable");
        } else if (!strcmp(kind, "rgb") && (!json_exact_uint(cJSON_GetObjectItemCaseSensitive(params, "rgb"), &rgb) || rgb > 0xffffff ||
                   (hint && !cJSON_IsBool(hint)) || !rgb_effect_period(params, &period_ms))) {
            send_rpc_error(has_id, id_num, "invalid_params", "invalid RGB color or effect");
        } else if (!strcmp(kind, "lcd") && (!title || !text || !icon ||
                   (strcmp(icon, "none") && strcmp(icon, "ready") && strcmp(icon, "mic") &&
                    strcmp(icon, "thinking") && strcmp(icon, "error")) ||
                   strlen(title) >= sizeof(s_output_title) || strlen(text) >= sizeof(s_display_text))) {
            send_rpc_error(has_id, id_num, "invalid_params", "invalid LCD content");
        } else {
            if (strcmp(kind, "lcd") == 0) {
                const bool ready = title && (strcmp(title, "Ready") == 0 || strcmp(title, "Idle") == 0);
                s_agent_interaction_blocked = !ready;
            }
            s_display_scene = DISPLAY_DIRECT;
            s_output_rgb = rgb;
            s_output_period_ms = period_ms;
            s_output_low_battery_hint = cJSON_IsTrue(hint);
            strlcpy(s_display_text, text ? text : "", sizeof(s_display_text));
            strlcpy(s_output_title, title ? title : "", sizeof(s_output_title));
            strlcpy(s_output_icon, icon ? icon : "", sizeof(s_output_icon));
            render_display_state();
            send_rpc_result(true, id_num, cJSON_CreateObject());
        }
    } else if (strcmp(method, "display.set") == 0) {
        handle_rpc_display_set(has_id, id_num, params);
    } else if (strcmp(method, "wifi.status") == 0) {
        handle_rpc_wifi_status(has_id, id_num);
    } else if (strcmp(method, "wifi.scan") == 0) {
        handle_rpc_wifi_scan(has_id, id_num);
    } else if (strcmp(method, "wifi.saved") == 0) {
        handle_rpc_wifi_saved(has_id, id_num);
    } else if (strcmp(method, "wifi.forget") == 0 || strcmp(method, "wifi.join_saved") == 0) {
        handle_rpc_wifi_profile(has_id, id_num, params, strcmp(method, "wifi.forget") == 0);
    } else if (strcmp(method, "wifi.connect") == 0) {
        handle_rpc_wifi_connect(has_id, id_num, params);
    } else if (strcmp(method, "wifi.disconnect") == 0) {
        handle_rpc_wifi_disconnect(has_id, id_num);
    } else if (strcmp(method, "wifi.ota.start") == 0) {
        handle_rpc_wifi_ota_start(has_id, id_num, params);
    } else {
        send_rpc_error(has_id, id_num, "unsupported", "unknown method");
    }

    cJSON_Delete(root);
}

static void handle_button_event(const app_event_t *event)
{
    const uint32_t idx = event->button;
    if (idx >= s_button_count) {
        return;
    }
    const bool down = event->type == APP_EVENT_BUTTON_DOWN;
    const uint32_t bit = 1u << idx;
    if (down) {
        s_buttons_mask |= bit;
        /* Start the fast-link boost at press-down (not only after gesture
         * detection) so the L2CAP interval update can finish before the host
         * answers the record_toggle RPC. */
        s_button_fast_until_us = esp_timer_get_time() + 2000000;
    } else {
        s_buttons_mask &= ~bit;
    }

    ESP_LOGI(TAG, "button %s %s mask=0x%" PRIx32,
             s_buttons[idx].name, down ? "down" : "up", s_buttons_mask);
    note_activity();

    /* Side button held -> sample accelerometer locally for tilt only. */
    const bool is_side = strcmp(s_buttons[idx].name, "secondary") == 0;
    if (is_side) {
        if (down) {
            if (!s_imu_stream.active && !s_mouse_mode && !s_audio_stream.capturing && s_imu &&
                !s_tilt_local_active) {
                /* Enable accel+gyro on press, then collect a short still window
                 * (~200 ms) and average it as the baseline. The very first sample
                 * after enabling can be stale/invalid, which previously caused a
                 * bad baseline and instant drift. */
                const bool tilt_ok = s_imu->set_enabled(true, true, 50);
                if (tilt_ok) {
                    s_tilt_local_active = true;
                    s_tilt_local_next_us = 0;
                    s_tilt_baselining = true;
                    s_tilt_base_n = 0;
                    s_tilt_base_sum_x = 0.0f;
                    s_tilt_base_sum_y = 0.0f;
                    s_tilt_base_start_us = esp_timer_get_time();
                    s_side_active = false;
                    s_att_filt_init = false;
                }
            }
        } else if (s_tilt_local_active) {
            s_tilt_local_active = false;
            s_tilt_long_armed = false;
            if (!s_imu_stream.active && s_imu) {
                (void)s_imu->set_enabled(false, false, 0);
            }
            s_side_active = false;
            s_tilt_reset_req = true;
            s_att_filt_init = false;
            s_tilt_baselining = false;
            ui_status_set_attitude(0.0f, 0.0f);
            ui_status_clear_tilt_scale();
        }
    }

    if (!voice_ble_has_active_link()) {
        if (idx == 0 && down && !s_audio_stream.capturing && !s_ota_updating) {
            voice_ble_open_pairing();
        }
        return;
    }

    /* Send HID input snapshot first so it strictly precedes any audio START/END on stream_tx. */
    if (s_input_stream.active) {
        (void)voice_ble_send_input(s_input_stream.stream_id, s_input_stream.seq++,
                                   event->timestamp_ms, s_buttons_mask);
    }

    /* Audio capture is driven by debounced button gestures (see
     * handle_button_gesture), not by raw edges, so rapid bounce cannot start and
     * immediately stop a recording. */
    if (!s_audio_stream.capturing) {
        start_fast_downlink_window();
    }
}

static void enter_deep_sleep(bool low_battery)
{
    if (s_ota_updating || voice_ble_ota_is_active() ||
        (((s_imu_stream.active && !s_mouse_mode) || s_pairing_open) && !low_battery)) {
        restart_deep_sleep_timer();
        return;
    }
    if (s_audio_stream.capturing && !low_battery) {
        restart_deep_sleep_timer();
        return;
    }
#if CONFIG_VOICE_STICK_CONNECTED_SLEEP_TIMEOUT_S == 0
    if (!low_battery && voice_ble_is_connected()) {
        ESP_LOGI(TAG, "skip deep sleep: BLE host is connected");
        restart_deep_sleep_timer();
        return;
    }
#endif
    if (low_battery) {
        close_all_streams(true, "low_battery");
    } else if (s_mouse_mode) {
        close_all_streams(true, "mouse_idle_sleep");
    }

    if (is_external_powered()) {
        ESP_LOGI(TAG, "skip deep sleep while charging or USB powered");
        restart_deep_sleep_timer();
        return;
    }

    bool charging = false;
    bool usb_powered = false;
    esp_err_t power_err = board_battery_charging(&charging);
    if (power_err == ESP_OK) {
        power_err = board_usb_powered(&usb_powered);
    }
    if (power_err == ESP_OK && (charging || usb_powered)) {
        s_battery_charging = charging;
        s_usb_powered = usb_powered;
        ESP_LOGI(TAG, "skip deep sleep after fresh power check charging=%d usb=%d",
                 charging, usb_powered);
        restart_deep_sleep_timer();
        return;
    }

    if (!low_battery && gpio_get_level(s_buttons[0].gpio) == 0) {
        ESP_LOGI(TAG, "skip deep sleep: talk button is pressed");
        restart_deep_sleep_timer();
        return;
    }

    ESP_LOGI(TAG, "entering deep sleep low_battery=%d", low_battery);
    release_recording_pm_locks();
    ESP_ERROR_CHECK_WITHOUT_ABORT(ui_status_set_brightness(0));
    ui_status_prepare_deep_sleep();
    esp_err_t err = board_prepare_deep_sleep(low_battery);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "deep sleep aborted: %s", esp_err_to_name(err));
        restart_deep_sleep_timer();
        return;
    }

    ESP_LOGI(TAG, "deep sleep go");
    esp_deep_sleep_start();
}

static void queue_app_event(app_event_type_t type)
{
    if (s_app_event_queue) {
        app_event_t event = {.type = type};
        (void)xQueueSend(s_app_event_queue, &event, 0);
    }
}

static void queue_app_event_with_ota(app_event_type_t type, uint32_t written, uint32_t size)
{
    if (s_app_event_queue) {
        app_event_t event = {.type = type, .written = written, .size = size};
        (void)xQueueSend(s_app_event_queue, &event, 0);
    }
}

static void queue_app_event_from_isr(app_event_type_t type, BaseType_t *high_task_woken)
{
    if (s_app_event_queue) {
        app_event_t event = {.type = type};
        (void)xQueueSendFromISR(s_app_event_queue, &event, high_task_woken);
    }
}

static void queue_button_event(app_event_type_t type, uint32_t button)
{
    if (s_app_event_queue) {
        app_event_t event = {
            .type = type,
            .button = button,
            .timestamp_ms = (uint32_t)now_timestamp_ms(),
        };
        (void)xQueueSend(s_app_event_queue, &event, 0);
    }
}

static void button_down_cb(void *button_handle, void *usr_data)
{
    (void)button_handle;
    const uint32_t button = (uint32_t)(uintptr_t)usr_data;
#if CONFIG_IDF_TARGET_ESP32C3
    if (!s_button_pm_locked[button]) {
        esp_err_t err = esp_pm_lock_acquire(s_button_no_light_sleep);
        s_button_pm_locked[button] = err == ESP_OK;
    }
#endif
    queue_button_event(APP_EVENT_BUTTON_DOWN, button);
}

static void button_up_cb(void *button_handle, void *usr_data)
{
    (void)button_handle;
    const uint32_t button = (uint32_t)(uintptr_t)usr_data;
#if CONFIG_IDF_TARGET_ESP32C3
    if (s_button_pm_locked[button]) {
        esp_err_t err = esp_pm_lock_release(s_button_no_light_sleep);
        s_button_pm_locked[button] = err != ESP_OK;
    }
#endif
    queue_button_event(APP_EVENT_BUTTON_UP, button);
}

static void queue_button_gesture(uint32_t button, uint8_t gesture)
{
    if (s_app_event_queue) {
        app_event_t event = {
            .type = APP_EVENT_BUTTON_GESTURE,
            .button = button,
            .timestamp_ms = (uint32_t)now_timestamp_ms(),
            .gesture = gesture,
        };
        (void)xQueueSend(s_app_event_queue, &event, 0);
    }
}

/* Press-type is detected in firmware (debounced by the button component).
 * Firmware reports the gesture to the client as a "button.gesture" event; what to
 * do with it is the client's business. For the local microphone (audio trigger
 * button) firmware also drives capture so talk stays low-latency on-device:
 *   - single click -> toggle continuous recording (click-to-talk)
 *   - long press   -> push-to-talk: start at the long-press threshold, stop on release
 */
enum {
    BUTTON_GESTURE_SINGLE = 0,
    BUTTON_GESTURE_DOUBLE,
    BUTTON_GESTURE_TRIPLE,
    BUTTON_GESTURE_LONG_START,
    BUTTON_GESTURE_LONG_UP,
};

static const char *button_gesture_name(uint8_t g)
{
    switch (g) {
    case BUTTON_GESTURE_SINGLE: return "single";
    case BUTTON_GESTURE_DOUBLE: return "double";
    case BUTTON_GESTURE_TRIPLE: return "triple";
    case BUTTON_GESTURE_LONG_START: return "long_start";
    case BUTTON_GESTURE_LONG_UP: return "long_up";
    default: return "single";
    }
}

static void button_single_click_cb(void *h, void *usr)
{
    (void)h;
    queue_button_gesture((uint32_t)(uintptr_t)usr, BUTTON_GESTURE_SINGLE);
}
static void button_double_click_cb(void *h, void *usr)
{
    (void)h;
    queue_button_gesture((uint32_t)(uintptr_t)usr, BUTTON_GESTURE_DOUBLE);
}
static void button_triple_click_cb(void *h, void *usr)
{
    (void)h;
    queue_button_gesture((uint32_t)(uintptr_t)usr, BUTTON_GESTURE_TRIPLE);
}
static void button_long_start_cb(void *h, void *usr)
{
    (void)h;
    queue_button_gesture((uint32_t)(uintptr_t)usr, BUTTON_GESTURE_LONG_START);
}
static void button_long_up_cb(void *h, void *usr)
{
    (void)h;
    queue_button_gesture((uint32_t)(uintptr_t)usr, BUTTON_GESTURE_LONG_UP);
}

/* Firmware-side tilt gesture detection (mirrors the level-dot frame:
 * horizontal = -ay, vertical = -ax). Emits a "tilt.gesture" event so the client
 * only executes the configured action, exactly like "button.gesture". */
static const char *tilt_dir_name(int d)
{
    static const char *kNames[] = { "left", "right", "forward", "back" };
    return (d >= 0 && d < 4) ? kNames[d] : "left";
}

static int side_button_gpio(void)
{
    static int gpio = -2;
    if (gpio == -2) {
        gpio = -1;
        for (size_t i = 0; i < s_button_count; ++i) {
            if (strcmp(s_buttons[i].name, "secondary") == 0) {
                gpio = (int)s_buttons[i].gpio;
                break;
            }
        }
    }
    return gpio;
}

static inline am_vec3 am_make(float x, float y, float z) { am_vec3 v = {x, y, z}; return v; }
static inline am_vec3 am_add(am_vec3 a, am_vec3 b) { return am_make(a.x + b.x, a.y + b.y, a.z + b.z); }
static inline am_vec3 am_sub(am_vec3 a, am_vec3 b) { return am_make(a.x - b.x, a.y - b.y, a.z - b.z); }
static inline float am_len(am_vec3 v) { return sqrtf(v.x * v.x + v.y * v.y + v.z * v.z); }
static inline float am_dot(am_vec3 a, am_vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static inline am_vec3 am_cross(am_vec3 a, am_vec3 b) {
    return am_make(a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x);
}

static inline float am_soften(float r) {
    const float dz = 1.5f, knee = 1.0f;
    const float e = fabsf(r) - dz;
    if (e <= 0.0f) return 0.0f;
    const float v = (e < knee) ? (e * e / (2.0f * knee)) : (e - knee * 0.5f);
    return copysignf(v, r);
}

/* Project gyro rate onto gravity-relative yaw (about UP) and pitch (about RIGHT). */
static void am_project(am_vec3 omega, am_vec3 gravity, bool valid, float *yaw, float *pitch) {
    const float n = am_len(gravity);
    if (!valid || n < 0.1f) { *yaw = omega.z; *pitch = omega.x; return; }
    const am_vec3 up = am_make(gravity.x / n, gravity.y / n, gravity.z / n);
    const am_vec3 forward = am_make(0.0f, 1.0f, 0.0f);
    const float d = am_dot(forward, up);
    const am_vec3 horiz = am_make(forward.x - up.x * d, forward.y - up.y * d, forward.z - up.z * d);
    const float hl = am_len(horiz);
    if (hl < 0.10f) { *yaw = omega.z; *pitch = omega.x; return; }
    const am_vec3 right = am_cross(am_make(horiz.x / hl, horiz.y / hl, horiz.z / hl), up);
    *yaw = am_dot(omega, up);
    *pitch = am_dot(omega, right);
}

static int am_take(float *v) {
    float c = *v;
    if (c > 127.0f) c = 127.0f;
    if (c < -127.0f) c = -127.0f;
    const int d = (int)c;
    *v -= (float)d;
    return d;
}

static void am_reset(void) {
    s_am_calibrated = false;
    s_am_has_prev = false;
    s_am_prev_us = 0;
    s_am_window_start_us = 0;
    s_am_cal_n = 0;
    s_am_still_us = 0;
    s_am_filt_yaw = s_am_filt_pitch = 0.0f;
    s_am_pend_x = s_am_pend_y = 0.0f;
    s_am_cal_gyro_sum = am_make(0, 0, 0);
    s_am_cal_accel_sum = am_make(0, 0, 0);
    s_am_cal_prev_accel = am_make(0, 0, 0);
    s_am_cal_has_prev = false;
}

/* Calibration MUST anchor to a truly still pose. We only accumulate gyro/accel
 * while the device is stationary (low angular rate AND stable accel) and require
 * ~0.5 s of such samples. Any motion discards the window and restarts, so a
 * moving pose can never become the zero/bias baseline (which would cause drift). */
static void am_calibrate(am_vec3 gyro, am_vec3 accel, int64_t now) {
    const float gn = am_len(gyro);
    const float an = am_len(accel);
    const bool accel_stable = !s_am_cal_has_prev ||
                              am_len(am_sub(accel, s_am_cal_prev_accel)) < 0.04f;
    s_am_cal_prev_accel = accel;
    s_am_cal_has_prev = true;
    const bool still = s_am_fast_cal
                           ? ((gn < 6.0f) && (an > 0.82f && an < 1.18f))
                           : ((gn < 1.8f) && (an > 0.85f && an < 1.15f) && accel_stable);
    if (!still) {
        /* Motion: discard the candidate window, wait for stillness again. */
        s_am_cal_n = 0;
        s_am_cal_gyro_sum = am_make(0, 0, 0);
        s_am_cal_accel_sum = am_make(0, 0, 0);
        s_am_window_start_us = now;
        return;
    }
    if (s_am_cal_n == 0) s_am_window_start_us = now;
    s_am_cal_gyro_sum = am_add(s_am_cal_gyro_sum, gyro);
    s_am_cal_accel_sum = am_add(s_am_cal_accel_sum, accel);
    s_am_cal_n++;
    const bool enough_samples = (s_am_cal_n >= (s_am_fast_cal ? 8 : 20));
    const bool enough_time = (now - s_am_window_start_us >= (s_am_fast_cal ? 250000 : 500000));
    if (!enough_samples || !enough_time) return;
    const float inv = 1.0f / (float)s_am_cal_n;
    s_am_bias = am_make(s_am_cal_gyro_sum.x * inv, s_am_cal_gyro_sum.y * inv, s_am_cal_gyro_sum.z * inv);
    s_am_gravity = am_make(s_am_cal_accel_sum.x * inv, s_am_cal_accel_sum.y * inv, s_am_cal_accel_sum.z * inv);
    s_am_calibrated = true;
}

static void am_sample(am_vec3 raw_gyro, am_vec3 accel, int64_t now) {
    const int64_t elapsed = s_am_has_prev ? (now - s_am_prev_us) : 0;
    const bool gap = (!s_am_has_prev) || (elapsed > 30000);
    s_am_prev_us = now;
    s_am_has_prev = true;
    if (!s_am_calibrated) { am_calibrate(raw_gyro, accel, now); s_am_prev_accel = accel; return; }
    const float dt = (elapsed > 0) ? ((float)elapsed * 0.000001f) : 0.01f;
    am_vec3 omega = am_sub(raw_gyro, s_am_bias);
    const float an = am_len(accel);
    const bool valid_g = fabsf(an - 1.0f) <= 0.20f;
    s_am_moving = false;
    const bool steady = fabsf(an - 1.0f) <= 0.06f &&
                        am_len(am_sub(accel, s_am_prev_accel)) <= 0.025f &&
                        am_len(am_sub(accel, s_am_gravity)) <= 0.06f;
    s_am_prev_accel = accel;
    if (gap) { if (valid_g) s_am_gravity = accel; return; }
    const bool is_still = steady && am_len(omega) < 2.5f;
    s_am_moving = !is_still;
    if (is_still) {
        s_am_still_us += elapsed;
        if (s_am_still_us > 300000) s_am_still_us = 300000;
        if (s_am_still_us >= 300000) {
            /* Faster bias tracking: pull the zero toward the current reading so
             * a small residual does not become visible drift. */
            const float f = dt / (12.0f + dt);
            s_am_bias = am_add(s_am_bias, am_make(omega.x * f, omega.y * f, omega.z * f));
            omega = am_sub(raw_gyro, s_am_bias);
        }
    } else {
        s_am_still_us = 0;
    }
    if (valid_g) {
        const float f = dt / (0.15f + dt);
        s_am_gravity = am_add(s_am_gravity,
                              am_make((accel.x - s_am_gravity.x) * f,
                                      (accel.y - s_am_gravity.y) * f,
                                      (accel.z - s_am_gravity.z) * f));
    }
    float yaw, pitch;
    am_project(omega, s_am_gravity, valid_g, &yaw, &pitch);
    yaw = am_soften(yaw);
    pitch = am_soften(pitch);
    s_am_filt_yaw = (yaw == 0.0f) ? 0.0f : (s_am_filt_yaw + 0.80f * (yaw - s_am_filt_yaw));
    s_am_filt_pitch = (pitch == 0.0f) ? 0.0f : (s_am_filt_pitch + 0.80f * (pitch - s_am_filt_pitch));
    const float px_per_deg = 22.0f;
    const float xsign = -1.0f, ysign = -1.0f;
    s_am_pend_x += xsign * px_per_deg * s_am_filt_yaw * dt;
    s_am_pend_y += ysign * px_per_deg * s_am_filt_pitch * dt;
}

static void tilt_emit_direction(int d)
{
    cJSON *obj = cJSON_CreateObject();
    if (!obj) return;
    cJSON_AddStringToObject(obj, "gesture", tilt_dir_name(d));
    char *printed = cJSON_PrintUnformatted(obj);
    cJSON_Delete(obj);
    if (printed) {
        (void)voice_ble_send_event("tilt.gesture", now_timestamp_ms(), printed);
        cJSON_free(printed);
    }
    ESP_LOGI(TAG, "tilt gesture %s", tilt_dir_name(d));
}

static float tilt_angle_deg(float h, float v)
{
    float mag = sqrtf(h * h + v * v) * 0.5f; /* h,v = 2 * delta-accel */
    if (mag > 1.0f) mag = 1.0f;
    return asinf(mag) * 57.29578f;
}

/* Knob-style tilt: every 30 degrees of tilt from the side-press baseline is
 * one detent, three detents to +/-90 degrees. Crossing outward fires the
 * current direction; crossing back fires the opposite direction (so the
 * client's left/right pair acts like a knob: next / previous). A 2 degree
 * hysteresis around 30/60/90 prevents chatter at the boundaries. */
static void handle_tilt_sample(float h, float v, int64_t now_us)
{
    (void)now_us;
    static int stage = 0;   /* 0..3 = current detent away from baseline */
    static int dir = -1;    /* 0 left, 1 right, 2 forward, 3 back */
    if (s_tilt_reset_req) {
        stage = 0;
        dir = -1;
        s_tilt_reset_req = false;
        return;
    }
    const float mh = h < 0.0f ? -h : h;
    const float mv = v < 0.0f ? -v : v;
    const float angle = tilt_angle_deg(h, v);
    const int new_dir = (mh >= mv) ? (h >= 0.0f ? 1 : 0) : (v >= 0.0f ? 2 : 3);
    static const float kBounds[3] = {20.0f, 40.0f, 60.0f}; /* three equal steps within +/-60 degrees */
    while (stage < 3 && angle >= kBounds[stage]) {
        if (stage == 0) dir = new_dir;
        ++stage;
        tilt_emit_direction(dir);
    }
    /* On the way back: 60->40 returns to stage 2, 40->20 to stage 1,
     * 20->0 to neutral. 2 degrees of hysteresis on the first two boundaries. */
    while (stage > 0) {
        const float lower = (stage >= 2) ? kBounds[stage - 2] : 5.0f;
        const float hysteresis = (stage >= 2) ? 2.0f : 0.0f;
        if (angle >= lower - hysteresis) break;
        const int opposite = (dir == 0) ? 1 : (dir == 1) ? 0 : (dir == 2) ? 3 : 2;
        --stage;
        tilt_emit_direction(opposite);
        if (stage == 0) dir = -1;
    }
}

/* ---- Optional WiFi(UDP) transport for the high-rate air-mouse data ---- */
#define MOUSE_PKT_MOVE 1
#define MOUSE_PKT_WHEEL 2

static void mouse_udp_send(uint8_t type, int16_t a, int16_t b)
{
    if (s_mouse_udp_sock < 0 || !s_mouse_udp_ready) return;
    uint8_t pkt[5];
    pkt[0] = type;
    pkt[1] = (uint8_t)(a & 0xFF);
    pkt[2] = (uint8_t)((a >> 8) & 0xFF);
    pkt[3] = (uint8_t)(b & 0xFF);
    pkt[4] = (uint8_t)((b >> 8) & 0xFF);
    (void)sendto(s_mouse_udp_sock, pkt, sizeof(pkt), 0,
                 (struct sockaddr *)&s_mouse_udp_addr, sizeof(s_mouse_udp_addr));
}

static void mouse_emit_move(int dx, int dy)
{
    /* Count real cursor displacement per second as activity. Static gyro noise
     * produces ~0 px, so it cannot keep the screen awake / block standby. */
    static int s_move_acc;
    static int64_t s_move_win_us;
    const int64_t now_us = esp_timer_get_time();
    s_move_acc += (dx < 0 ? -dx : dx) + (dy < 0 ? -dy : dy);
    if (now_us - s_move_win_us >= 1000000LL) {
        if (s_move_acc >= 20) {
            s_mouse_last_active_us = now_us;
            note_activity();
        }
        s_move_acc = 0;
        s_move_win_us = now_us;
    }
    if (s_mouse_udp_ready) {
        mouse_udp_send(MOUSE_PKT_MOVE, (int16_t)dx, (int16_t)dy);
        return;
    }
    (void)voice_ble_send_mouse_bin(1, (int16_t)dx, (int16_t)dy);
}

static void mouse_emit_wheel(int delta)
{
    if (s_mouse_udp_ready) {
        mouse_udp_send(MOUSE_PKT_WHEEL, (int16_t)delta, 0);
        return;
    }
    (void)voice_ble_send_mouse_bin(2, (int16_t)delta, 0);
}

static void agent_send_ack(void)
{
    if (s_agent_udp_sock < 0 || !s_agent_peer_valid) return;
    char json[128];
    snprintf(json, sizeof(json), "{\"type\":\"ack\",\"id\":\"%s\",\"device_id\":\"%s\"}", s_agent_id, voice_ble_device_id());
    (void)sendto(s_agent_udp_sock, json, strlen(json), 0,
                 (struct sockaddr *)&s_agent_peer, sizeof(s_agent_peer));
}

static void agent_dismiss(void)
{
    if (!s_agent_alert_active) return;
    s_agent_alert_active = false;
    agent_send_ack();
    ui_status_clear_agent();
}

static void agent_alarm_task(void *arg)
{
    (void)arg;
    while (true) {
        if (s_agent_alert_active) {
            if (!s_agent_interaction_blocked) {
                note_activity();
                if (!s_audio_stream.capturing && !audio_pipeline_is_running()) {
                    (void)board_speaker_play_cue(7);
                }
            }
        }
        vTaskDelay(pdMS_TO_TICKS(1800));
    }
}

static void agent_tasks_stop_for_ota(void)
{
    s_agent_peer_valid = false;
    s_agent_alert_active = false;
    if (s_agent_udp_sock >= 0) {
        close(s_agent_udp_sock);
        s_agent_udp_sock = -1;
    }
    if (s_agent_udp_task_handle) {
        vTaskDelete(s_agent_udp_task_handle);
        s_agent_udp_task_handle = NULL;
    }
    if (s_agent_alarm_task_handle) {
        vTaskDelete(s_agent_alarm_task_handle);
        s_agent_alarm_task_handle = NULL;
    }
}

static bool agent_notification_blocked(void)
{
    if (s_agent_interaction_blocked || s_ota_updating || s_audio_stream.capturing ||
        audio_pipeline_is_running()) {
        return true;
    }
    /* Do not switch scenes out from under an active input mode: wheel holds the
     * IMU loop, side-hold drives the tilt ruler/task switcher, and mouse mode
     * has its own screen. The device polls every 2.5 s, so deferring here
     * delivers the notification after the mode ends. */
    if (s_wheel_mode || s_side_active || s_tilt_local_active || s_mouse_mode ||
        s_mouse_scroll_mode || s_imu_stream.active) {
        return true;
    }
    if (s_display_scene == DISPLAY_SCENE_RECORDING || s_display_scene == DISPLAY_SCENE_BUSY) {
        return true;
    }
    if (s_display_scene == DISPLAY_DIRECT &&
        (strstr(s_output_title, "润色") || strstr(s_output_title, "转写") ||
         strstr(s_output_title, "识别") || strstr(s_output_title, "翻译"))) {
        return true;
    }
    return s_agent_alert_active;
}

static void agent_send_pending_query(void)
{
    if (s_agent_udp_sock < 0) return;
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(17862);
    addr.sin_addr.s_addr = htonl(INADDR_BROADCAST);
    char msg[96];
    snprintf(msg, sizeof(msg), "{\"type\":\"agent.pending\",\"device_id\":\"%s\"}", voice_ble_device_id());
    (void)sendto(s_agent_udp_sock, msg, strlen(msg), 0,
                 (struct sockaddr *)&addr, sizeof(addr));
    ESP_LOGI(TAG, "agent pending query sent (wifi connected)");
}

static void agent_udp_task(void *arg)
{
    (void)arg;
    /* Agent reminders need WiFi. The normal UI keeps WiFi lazy, but when the
     * agent link is present we initialize it once the boot settles. */
    vTaskDelay(pdMS_TO_TICKS(1500));
    if (!wifi_manager_ready()) {
        esp_err_t wifi_err = wifi_manager_init();
        if (wifi_err != ESP_OK) {
            ESP_LOGW(TAG, "agent wifi init failed: %s", esp_err_to_name(wifi_err));
        }
    }
    /* lwIP/esp_netif is initialized by wifi_manager_init; never create a socket
     * before that (tcpip_send_msg_wait_sem Invalid mbox). */
    while (!wifi_manager_ready()) {
        vTaskDelay(pdMS_TO_TICKS(500));
    }
    s_agent_udp_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s_agent_udp_sock < 0) {
        ESP_LOGE(TAG, "agent udp socket failed");
        s_agent_udp_task_handle = NULL;
        vTaskDelete(NULL);
        return;
    }
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(17861);
    if (bind(s_agent_udp_sock, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        ESP_LOGE(TAG, "agent udp bind failed");
        close(s_agent_udp_sock);
        s_agent_udp_sock = -1;
        s_agent_udp_task_handle = NULL;
        vTaskDelete(NULL);
        return;
    }
    /* WiFi came up after sleep: ask the bridge for the head of its persisted
     * queue immediately, instead of waiting for the 2.5 s rebroadcast tick. */
    while (true) {
        wifi_manager_status_t st;
        wifi_manager_get_status(&st);
        if (st.connected) break;
        vTaskDelay(pdMS_TO_TICKS(500));
    }
    agent_send_pending_query();
    ESP_LOGI(TAG, "agent UDP ready, minimum free stack: %u bytes",
             (unsigned)uxTaskGetStackHighWaterMark(NULL));
    int64_t last_pending_query_us = esp_timer_get_time();

    /* Single UDP listener. Keep packet storage off its 4 KiB stack. */
    static uint8_t buf[1400];
    while (true) {
        /* Poll our paired bridge with our device_id every 2.5 s. The bridge
         * answers only the matching device and unicasts to its address. */
        fd_set readfds;
        FD_ZERO(&readfds);
        FD_SET(s_agent_udp_sock, &readfds);
        struct timeval tv = {0, 250000};
        if (select(s_agent_udp_sock + 1, &readfds, NULL, NULL, &tv) <= 0) {
            if (esp_timer_get_time() - last_pending_query_us >= 2500000) {
                agent_send_pending_query();
                last_pending_query_us = esp_timer_get_time();
            }
            continue;
        }
        struct sockaddr_in peer;
        socklen_t plen = sizeof(peer);
        int n = recvfrom(s_agent_udp_sock, buf, sizeof(buf), 0,
                         (struct sockaddr *)&peer, &plen);
        if (n <= 0) continue;
        last_pending_query_us = esp_timer_get_time();
        if (n >= 8 && memcmp(buf, "AIVS", 4) == 0 && buf[4] == 2) {
            if (!s_agent_alert_active) continue;
            const int chunk = buf[5];
            const int count = buf[6];
            if (count <= 0 || count > 8 || chunk < 0 || chunk >= count) continue;
            const int payload = n - 8;
            if (payload <= 0) continue;
            const int off = chunk * 1024;
            if (off + payload > (int)sizeof(s_agent_icon_buf)) continue;
            memcpy((uint8_t *)s_agent_icon_buf + off, buf + 8, payload);
            ++s_agent_icon_received;
            if (s_agent_icon_received >= count) {
                ui_status_set_agent(s_agent_name, s_agent_title, s_agent_message,
                                    s_agent_index, s_agent_count, s_agent_icon_buf);
            }
            continue;
        }
        /* JSON metadata packet. */
        if (n >= (int)sizeof(buf) - 1) continue;
        buf[n] = 0;
        cJSON *root = cJSON_Parse((const char *)buf);
        if (!root) continue;
        const cJSON *type = cJSON_GetObjectItemCaseSensitive(root, "type");
        if (cJSON_IsString(type) && strcmp(type->valuestring, "agent") == 0) {
            const char *device_id = cJSON_GetStringValue(
                cJSON_GetObjectItemCaseSensitive(root, "device_id"));
            if (device_id == NULL || strcmp(device_id, voice_ble_device_id()) != 0) {
                cJSON_Delete(root);
                continue;
            }
            if (agent_notification_blocked()) {
                ESP_LOGI(TAG, "agent notification deferred: device busy");
                cJSON_Delete(root);
                continue;
            }
            const char *id = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root, "id"));
            const char *name = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root, "agent"));
            const char *title = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root, "title"));
            const char *message = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root, "message"));
            const cJSON *index = cJSON_GetObjectItemCaseSensitive(root, "index");
            const cJSON *count = cJSON_GetObjectItemCaseSensitive(root, "count");
            const cJSON *chunks = cJSON_GetObjectItemCaseSensitive(root, "icon_chunks");
            strlcpy(s_agent_id, id ? id : "", sizeof(s_agent_id));
            strlcpy(s_agent_name, name ? name : "Agent", sizeof(s_agent_name));
            strlcpy(s_agent_title, title ? title : "任务完成", sizeof(s_agent_title));
            strlcpy(s_agent_message, message ? message : "", sizeof(s_agent_message));
            s_agent_index = cJSON_IsNumber(index) ? index->valueint : 1;
            s_agent_count = cJSON_IsNumber(count) ? count->valueint : 1;
            s_agent_icon_chunks = cJSON_IsNumber(chunks) ? chunks->valueint : 0;
            s_agent_icon_received = 0;
            s_agent_peer = peer;
            s_agent_peer_valid = true;
            s_agent_alert_active = true;
            note_activity();
            if (s_agent_icon_chunks <= 0) {
                ui_status_set_agent(s_agent_name, s_agent_title, s_agent_message,
                                    s_agent_index, s_agent_count, NULL);
            } else {
                ui_status_set_agent(s_agent_name, s_agent_title, s_agent_message,
                                    s_agent_index, s_agent_count, NULL);
            }
        }
        cJSON_Delete(root);
    }
}

static void handle_button_gesture(const app_event_t *event)
{
    const uint32_t idx = event->button;
    if (idx >= s_button_count) {
        return;
    }
    const char *gname = button_gesture_name(event->gesture);
    const bool is_primary = strcmp(s_buttons[idx].name, "primary") == 0;
    const bool is_secondary = strcmp(s_buttons[idx].name, "secondary") == 0;
    /* The button.gesture went to the host; pre-emptively switch to a fast BLE
     * connection event schedule so the host's record_toggle RPC is quick
     * rather than waiting out slave latency (was ~2.4s at slow interval). */
    s_button_fast_until_us = esp_timer_get_time() + 1500000;
    update_ble_link_speed();
    if (s_agent_alert_active) {
        /* While the alert owns the screen only the primary single click may
         * dismiss it; all other button gestures must not reach wheel/mouse/etc. */
        if (is_primary && event->gesture == BUTTON_GESTURE_SINGLE) agent_dismiss();
        return;
    }

    /* In mouse (focus-navigation) mode the buttons are a fixed system table.
     * The only way out is primary triple; it stays firmware-owned because the
     * mouse screen owns that context (the client sees no button.gesture in it). */
    if (s_mouse_mode) {
        if (event->gesture == BUTTON_GESTURE_TRIPLE && is_primary) {
            s_mouse_mode = false;
            (void)voice_ble_request_slow_interval();
            (void)voice_ble_send_event("mouse.mode.off", now_timestamp_ms(), "{}");
            ESP_LOGI(TAG, "mouse mode OFF (triple)");
            s_mouse_ui_cal_done = false;
            s_mouse_last_active_us = esp_timer_get_time();
            s_mouse_scroll_mode = false;
            s_wheel_mode = false;
            s_am_fast_cal = false;
            s_am_wheel_accum = 0.0f;
            ui_status_set_mouse_mode(false);
            ui_status_set_mouse_calibrating(false);
            (void)board_speaker_play_cue(2);
            note_activity();
            return;
        }
        if (event->gesture == BUTTON_GESTURE_SINGLE && is_primary) {
            (void)voice_ble_send_event("mouse.confirm", now_timestamp_ms(), "{}");
        } else if (event->gesture == BUTTON_GESTURE_DOUBLE && is_primary) {
            /* Primary double = left double-click. */
            (void)voice_ble_send_event("mouse.double", now_timestamp_ms(), "{}");
        } else if (event->gesture == BUTTON_GESTURE_SINGLE && is_secondary) {
            (void)voice_ble_send_event("mouse.next", now_timestamp_ms(), "{}");
        } else if (event->gesture == BUTTON_GESTURE_DOUBLE && is_secondary) {
            (void)voice_ble_send_event("mouse.prev", now_timestamp_ms(), "{}");
        } else if (event->gesture == BUTTON_GESTURE_LONG_START && is_primary) {
            /* Press-and-hold = hold the left button down (drag). */
            (void)voice_ble_send_event("mouse.down", now_timestamp_ms(), "{}");
        } else if (event->gesture == BUTTON_GESTURE_LONG_UP && is_primary) {
            (void)voice_ble_send_event("mouse.up", now_timestamp_ms(), "{}");
        } else if (event->gesture == BUTTON_GESTURE_LONG_START && is_secondary) {
            /* Hold the side button -> tilt up/down scrolls the wheel. */
            s_mouse_scroll_mode = true;
            s_am_wheel_accum = 0.0f;
        } else if (event->gesture == BUTTON_GESTURE_LONG_UP && is_secondary) {
            s_mouse_scroll_mode = false;
        }
        ESP_LOGI(TAG, "mouse key %s %s", s_buttons[idx].name, gname);
        s_mouse_last_active_us = esp_timer_get_time();
        note_activity();
        return;
    }

    /* Wheel mode is entered/exited by the client ButtonRouter via wheel.mode
     * RPC. While it is on, ignore unrelated gestures but let the long_up that
     * ends the hold reach the host. */
    if (s_wheel_mode && !(is_primary && event->gesture == BUTTON_GESTURE_LONG_UP)) {
        note_activity();
        return;
    }

    /* The button's own long-press event arms tilt actions; sampling itself starts
     * on press so the baseline is taken at that instant. */
    if (is_secondary) {
        if (event->gesture == BUTTON_GESTURE_LONG_START) {
            s_tilt_long_armed = true;
            s_tilt_reset_req = true;
        } else if (event->gesture == BUTTON_GESTURE_LONG_UP ||
                   event->gesture == BUTTON_GESTURE_SINGLE ||
                   event->gesture == BUTTON_GESTURE_DOUBLE) {
            s_tilt_long_armed = false;
        }
    }

    /* Normal context: the firmware only reports the raw button.gesture.
     * The client ButtonRouter is the single owner for normal actions
     * (record_toggle, mouse mode, wheel mode, task switch, etc.). */
    cJSON *obj = cJSON_CreateObject();
    if (obj) {
        cJSON_AddStringToObject(obj, "button", s_buttons[idx].name);
        cJSON_AddStringToObject(obj, "gesture", gname);
        char *printed = cJSON_PrintUnformatted(obj);
        cJSON_Delete(obj);
        if (printed) {
            (void)voice_ble_send_event("button.gesture", now_timestamp_ms(), printed);
            cJSON_free(printed);
        }
    }
    ESP_LOGI(TAG, "button gesture %s %s", s_buttons[idx].name, gname);
    note_activity();
}
static void ble_connection_cb(bool connected)
{
    if (!connected) {
        s_agent_interaction_blocked = false;
    }
    queue_app_event(connected ? APP_EVENT_BLE_CONNECTED : APP_EVENT_BLE_DISCONNECTED);
}

static void ble_pairing_cb(bool open)
{
    queue_app_event(open ? APP_EVENT_PAIRING_OPENED : APP_EVENT_PAIRING_CLOSED);
}

static void ble_control_cb(const char *json)
{
    if (!s_app_event_queue || !json) {
        return;
    }
    char *copy = strdup(json);
    if (!copy) {
        ESP_LOGW(TAG, "drop control rpc: out of memory");
        return;
    }
    app_event_t event = {
        .type = APP_EVENT_CONTROL_RPC,
        .json = copy,
    };
    if (xQueueSend(s_app_event_queue, &event, 0) != pdTRUE) {
        ESP_LOGW(TAG, "drop control rpc: event queue full");
        free(copy);
    }
}

static void ble_ota_cb(voice_ble_ota_event_t event, uint32_t written, uint32_t size)
{
    switch (event) {
    case VOICE_BLE_OTA_EVENT_BEGIN:
        queue_app_event_with_ota(APP_EVENT_OTA_BEGIN, written, size);
        break;
    case VOICE_BLE_OTA_EVENT_PROGRESS:
        queue_app_event_with_ota(APP_EVENT_OTA_PROGRESS, written, size);
        break;
    case VOICE_BLE_OTA_EVENT_DONE:
        queue_app_event_with_ota(APP_EVENT_OTA_DONE, written, size);
        break;
    case VOICE_BLE_OTA_EVENT_ERROR:
    case VOICE_BLE_OTA_EVENT_ABORT:
        queue_app_event(APP_EVENT_OTA_END);
        break;
    }
}

/* Conditional tilt: only while the SIDE button is held (and not recording/
 * mouse). The pose at press instant is the level baseline. Shared by the BLE
 * IMU stream path and the local side-hold sampling path. */
static void process_conditional_tilt(float gx, float gy, int64_t now)
{
    const int side_gpio = side_button_gpio();
    /* Sampling runs as soon as the button is down (the baseline is captured then),
     * but tilt actions only fire after the button's own long-press event. A quick
     * tap therefore never produces a tilt action. */
    const bool tilt_down = (s_tilt_enabled && !s_mouse_mode && !s_audio_stream.capturing &&
                            side_gpio >= 0 &&
                            gpio_get_level((gpio_num_t)side_gpio) == 0);
    if (!tilt_down) s_tilt_long_armed = false;
    const bool tilt_on = tilt_down;
    if (tilt_on) {
        if (!s_side_active) {
            s_side_active = true;
            s_att_base_ax = gx;
            s_att_base_ay = gy;
            s_att_filt_ax = gx;
            s_att_filt_ay = gy;
            s_att_filt_init = true;
            s_tilt_reset_req = true;
        } else {
            const float a = 0.15f;
            s_att_filt_ax += a * (gx - s_att_filt_ax);
            s_att_filt_ay += a * (gy - s_att_filt_ay);
        }
        const float kTiltGain = 2.0f;
        const float dh = (-s_att_filt_ay - (-s_att_base_ay)) * kTiltGain;
        const float dv = (-s_att_filt_ax - (-s_att_base_ax)) * kTiltGain;
        const float tilt_mag_deg = tilt_angle_deg(dh, dv);
        const bool tilt_horiz = fabsf(dh) >= fabsf(dv);
        const float tilt_deg = tilt_horiz ? (dh >= 0.0f ? tilt_mag_deg : -tilt_mag_deg) : 0.0f;
        ui_status_set_tilt_scale(tilt_deg);
        if (s_tilt_long_armed) handle_tilt_sample(dh, dv, now);
    } else {
        if (s_side_active) {
            s_side_active = false;
            s_tilt_reset_req = true;
        }
        ui_status_set_attitude(0.0f, 0.0f);
        ui_status_clear_tilt_scale();
        s_att_filt_init = false;
    }
}

static void app_event_task(void *arg)
{
    (void)arg;
    app_event_t event;
    while (true) {
        TickType_t wait = portMAX_DELAY;
        if (s_wheel_mode && !s_imu_stream.active) {
            const int64_t wnow = esp_timer_get_time();
            if (wnow >= s_wheel_next_us) {
                uint8_t samples[12];
                if (s_imu->read_samples(true, samples)) {
                    const int16_t ax_raw = (int16_t)((uint16_t)samples[0] | ((uint16_t)samples[1] << 8));
                    const int16_t ay_raw = (int16_t)((uint16_t)samples[2] | ((uint16_t)samples[3] << 8));
                    const int16_t az_raw = (int16_t)((uint16_t)samples[4] | ((uint16_t)samples[5] << 8));
                    const int16_t gx_raw = (int16_t)((uint16_t)samples[6] | ((uint16_t)samples[7] << 8));
                    const int16_t gy_raw = (int16_t)((uint16_t)samples[8] | ((uint16_t)samples[9] << 8));
                    const int16_t gz_raw = (int16_t)((uint16_t)samples[10] | ((uint16_t)samples[11] << 8));
                    const float lsb = s_imu->accel_lsb_per_g ? (float)s_imu->accel_lsb_per_g : 8192.0f;
                    const float glsb = s_imu->gyro_lsb_per_dps ? (float)s_imu->gyro_lsb_per_dps : 16.384f;
                    am_vec3 gyro = am_make((float)gx_raw / glsb, (float)gy_raw / glsb,
                                           (float)gz_raw / glsb);
                    am_vec3 gyro_p = am_make(gyro.y, -gyro.x, gyro.z);
                    am_vec3 accel_p = am_make((float)ay_raw / lsb, -(float)ax_raw / lsb,
                                              (float)az_raw / lsb);
                    am_sample(gyro_p, accel_p, wnow);
                    if (s_am_calibrated) {
                        const float pitch_deg = atan2f(accel_p.y,
                            sqrtf(accel_p.x * accel_p.x + accel_p.z * accel_p.z)) *
                            57.29578f;
                        if (!s_wheel_tilt_zero_valid) {
                            s_wheel_tilt_zero = pitch_deg;
                            s_wheel_tilt_zero_valid = true;
                        }
                        float tilt_norm = (pitch_deg - s_wheel_tilt_zero) / 25.0f;
                        if (tilt_norm < -1.0f) tilt_norm = -1.0f;
                        if (tilt_norm > 1.0f) tilt_norm = 1.0f;
                        ui_status_set_wheel_tilt(tilt_norm);
                        if (!s_wheel_calibrated_logged) {
                            s_wheel_calibrated_logged = true;
                            ui_status_set_wheel_calibrating(false);
            ui_status_set_wheel_tilt(0.0f);
                            (void)board_speaker_play_cue(3);
                            ESP_LOGI(TAG, "wheel mode calibrated");
                        }
                        s_am_wheel_accum += (-s_am_pend_y) * 0.02f;
                        s_am_pend_x = 0.0f;
                        s_am_pend_y = 0.0f;
                        const int wt = (int)s_am_wheel_accum;
                        if (wt != 0) {
                            s_am_wheel_accum -= (float)wt;
                            mouse_emit_wheel(wt);
                            note_activity();
                        }
                    }
                }
                s_wheel_next_us = wnow + 10000;  /* 100 Hz */
            }
            const int64_t wrem = s_wheel_next_us - esp_timer_get_time();
            wait = wrem > 0 ? pdMS_TO_TICKS((wrem + 999) / 1000) : 0;
        }
        if (s_tilt_local_active && !s_imu_stream.active) {
            const int64_t tnow = esp_timer_get_time();
            if (tnow >= s_tilt_local_next_us) {
                uint8_t samples[12];
                const bool ok = s_imu->read_samples(true, samples);
                if (ok) {
                    const int16_t ax_raw = (int16_t)((uint16_t)samples[0] | ((uint16_t)samples[1] << 8));
                    const int16_t ay_raw = (int16_t)((uint16_t)samples[2] | ((uint16_t)samples[3] << 8));
                    const int16_t az_raw = (int16_t)((uint16_t)samples[4] | ((uint16_t)samples[5] << 8));
                    const int16_t gx_raw = (int16_t)((uint16_t)samples[6] | ((uint16_t)samples[7] << 8));
                    const int16_t gy_raw = (int16_t)((uint16_t)samples[8] | ((uint16_t)samples[9] << 8));
                    const int16_t gz_raw = (int16_t)((uint16_t)samples[10] | ((uint16_t)samples[11] << 8));
                    const float lsb = s_imu->accel_lsb_per_g
                                          ? (float)s_imu->accel_lsb_per_g : 8192.0f;
                    const float glsb = s_imu->gyro_lsb_per_dps
                                           ? (float)s_imu->gyro_lsb_per_dps : 16.384f;
                    const float gx = (float)ax_raw / lsb;
                    const float gy = (float)ay_raw / lsb;
                    const float gz = (float)az_raw / lsb;
                    const float an = sqrtf(gx * gx + gy * gy + gz * gz);
                    const float gmag = sqrtf((float)gx_raw * gx_raw + (float)gy_raw * gy_raw +
                                             (float)gz_raw * gz_raw) / glsb;
                    if (s_tilt_baselining) {
                        const bool valid = (an > 0.7f && an < 1.3f && gmag < 40.0f);
                        if (valid) {
                            s_tilt_base_sum_x += gx;
                            s_tilt_base_sum_y += gy;
                            s_tilt_base_n++;
                        }
                        const int64_t base_elapsed = tnow - s_tilt_base_start_us;
                        if ((s_tilt_base_n >= 6 && base_elapsed >= 150000) ||
                            base_elapsed >= 350000) {
                            if (s_tilt_base_n > 0) {
                                const float inv = 1.0f / (float)s_tilt_base_n;
                                s_att_base_ax = s_tilt_base_sum_x * inv;
                                s_att_base_ay = s_tilt_base_sum_y * inv;
                            } else {
                                s_att_base_ax = gx;
                                s_att_base_ay = gy;
                            }
                            s_att_filt_ax = s_att_base_ax;
                            s_att_filt_ay = s_att_base_ay;
                            s_att_filt_init = true;
                            s_side_active = true;
                            s_tilt_reset_req = true;
                            s_tilt_baselining = false;
                            ESP_LOGI(TAG, "tilt baseline set n=%d ax=%.2f ay=%.2f",
                                     s_tilt_base_n, s_att_base_ax, s_att_base_ay);
                        } else {
                            ui_status_set_tilt_scale(0.0f);
                        }
                    } else {
                        process_conditional_tilt(gx, gy, tnow);
                    }
                }
                s_tilt_local_next_us = tnow + 50000;
            }
            const int64_t rem = s_tilt_local_next_us - esp_timer_get_time();
            wait = rem > 0 ? pdMS_TO_TICKS((rem + 999) / 1000) : 0;
        }
        if (s_imu_stream.active) {
            const int64_t now = esp_timer_get_time();
            if (now >= s_imu_stream.lease_until_us || !voice_ble_is_connected()) {
                ESP_LOGI(TAG, "imu stream id=%u lease expired", s_imu_stream.stream_id);
                close_imu_stream(voice_ble_is_connected(), "lease_expired");
            } else {
                if (now >= s_imu_stream.next_sample_us) {
                    uint8_t samples[12];
                    const size_t sample_bytes = s_imu_stream.include_gyro ? 12 : 6;
                    if (s_imu->read_samples(s_imu_stream.include_gyro, samples)) {
                        /* Drive the on-screen "gyroscope" dot from the live accel. */
                        const int16_t ax_raw = (int16_t)((uint16_t)samples[0] | ((uint16_t)samples[1] << 8));
                        const int16_t ay_raw = (int16_t)((uint16_t)samples[2] | ((uint16_t)samples[3] << 8));
                        const int16_t az_raw = (int16_t)((uint16_t)samples[4] | ((uint16_t)samples[5] << 8));
                        const float lsb = s_imu->accel_lsb_per_g
                                              ? (float)s_imu->accel_lsb_per_g
                                              : 8192.0f;
                        const float gx = (float)ax_raw / lsb;
                        const float gy = (float)ay_raw / lsb;
#if 0  /* superseded by ported AirMouse core (below) */
                        /* Air-mouse: convert GYRO angular rate to cursor velocity.
                         * (accel-tilt drifts because a held tilt = constant speed;
                         * gyro rate is ~0 at rest). Static bias is calibrated on
                         * mode entry, then deadzone + smoothing + sub-pixel carry. */
                        if (s_mouse_mode) {
                            if (s_imu_stream.include_gyro) {
                                const int16_t gxr = (int16_t)((uint16_t)samples[6] | ((uint16_t)samples[7] << 8));
                                const int16_t gzr = (int16_t)((uint16_t)samples[10] | ((uint16_t)samples[11] << 8));
                                const float glsb = s_imu->gyro_lsb_per_dps
                                                       ? (float)s_imu->gyro_lsb_per_dps
                                                       : 0.0f;
                                if (glsb > 0.0f) {
                                    const float pitch = (float)gxr / glsb; /* dps */
                                    const float yaw = (float)gzr / glsb;   /* dps */
                                    if (!s_mouse_cal_done) {
                                        s_mouse_cal_sum_x += pitch;
                                        s_mouse_cal_sum_z += yaw;
                                        if (++s_mouse_cal_n >= 30) {
                                            s_mouse_bias_x = s_mouse_cal_sum_x / s_mouse_cal_n;
                                            s_mouse_bias_z = s_mouse_cal_sum_z / s_mouse_cal_n;
                                            s_mouse_cal_done = true;
                                        }
                                    } else {
                                        /* Still-detection + continuous bias tracking:
                                         * while the device is near-still, slowly pull the
                                         * bias toward the current reading. This cancels the
                                         * slow gyro drift that made the cursor creep. */
                                        const float rawx = pitch - s_mouse_bias_x;
                                        const float rawy = yaw - s_mouse_bias_z;
                                        const float still = 8.0f;
                                        if (fabsf(rawx) < still && fabsf(rawy) < still) {
                                            if (++s_mouse_still_n > 10) {
                                                s_mouse_bias_x += rawx * 0.10f;
                                                s_mouse_bias_z += rawy * 0.10f;
                                            }
                                        } else {
                                            s_mouse_still_n = 0;
                                        }
                                        /* Left/right inverted earlier -> negate yaw. */
                                        float rx = -(yaw - s_mouse_bias_z);  /* cursor X */
                                        float ry = pitch - s_mouse_bias_x;   /* cursor Y (up +) */
                                        const float dead = 5.0f;             /* kill residual drift */
                                        const bool x_active = fabsf(rx) >= dead;
                                        const bool y_active = fabsf(ry) >= dead;
                                        if (!x_active && !y_active) {
                                            /* Fully still: stop and clear carry so there is
                                             * absolutely no creep/drift. */
                                            s_mouse_vel_x = 0.0f;
                                            s_mouse_vel_z = 0.0f;
                                            s_mouse_rem_x = 0.0f;
                                            s_mouse_rem_y = 0.0f;
                                        } else {
                                            if (!x_active) rx = 0.0f;
                                            if (!y_active) ry = 0.0f;
                                            s_mouse_vel_x = s_mouse_vel_x * 0.35f + rx * 0.65f;
                                            s_mouse_vel_z = s_mouse_vel_z * 0.35f + ry * 0.65f;
                                            /* Separate gains: vertical needs much more. */
                                            const float kx = 0.12f;
                                            const float ky = 0.45f;
                                            float fx = s_mouse_rem_x + s_mouse_vel_x * kx;
                                            float fy = s_mouse_rem_y + (-s_mouse_vel_z) * ky;
                                            int mdx = (int)fx;
                                            int mdy = (int)fy;
                                            if (mdx > 80) mdx = 80;
                                            if (mdx < -80) mdx = -80;
                                            if (mdy > 80) mdy = 80;
                                            if (mdy < -80) mdy = -80;
                                            s_mouse_rem_x = fx - mdx;
                                            s_mouse_rem_y = fy - mdy;
                                            if (mdx != 0 || mdy != 0) {
                                                cJSON *m = cJSON_CreateObject();
                                                if (m) {
                                                    cJSON_AddNumberToObject(m, "dx", mdx);
                                                    cJSON_AddNumberToObject(m, "dy", mdy);
                                                    char *pm = cJSON_PrintUnformatted(m);
                                                    cJSON_Delete(m);
                                                    if (pm) {
                                                        (void)voice_ble_send_event("mouse.move", now_timestamp_ms(), pm);
                                                        cJSON_free(pm);
                                                    }
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                        } else {
                            s_mouse_cal_done = false;
                            s_mouse_cal_n = 0;
                            s_mouse_cal_sum_x = 0.0f;
                            s_mouse_cal_sum_z = 0.0f;
                            s_mouse_vel_x = 0.0f;
                            s_mouse_vel_z = 0.0f;
                            s_mouse_rem_x = 0.0f;
                            s_mouse_rem_y = 0.0f;
                            s_mouse_still_n = 0;
                        }
#endif
                        if (s_mouse_mode) {
                            if (s_imu_stream.include_gyro) {
                                const int16_t gxr = (int16_t)((uint16_t)samples[6] | ((uint16_t)samples[7] << 8));
                                const int16_t gyr = (int16_t)((uint16_t)samples[8] | ((uint16_t)samples[9] << 8));
                                const int16_t gzr = (int16_t)((uint16_t)samples[10] | ((uint16_t)samples[11] << 8));
                                const float glsb = s_imu->gyro_lsb_per_dps
                                                       ? (float)s_imu->gyro_lsb_per_dps : 0.0f;
                                if (glsb > 0.0f) {
                                    const float az_g = (float)az_raw / lsb;
                                    am_vec3 gyro = am_make((float)gxr / glsb, (float)gyr / glsb, (float)gzr / glsb);
                                    am_vec3 gyro_p = am_make(gyro.y, -gyro.x, gyro.z); /* StickS3 native->pointer */
                                    am_vec3 accel_p = am_make(gy, -gx, az_g);
                                    am_sample(gyro_p, accel_p, now);
                                    /* Only motion above the calibrated gyro bias counts
                                     * as mouse activity; raw bias/noise must not keep
                                     * the device awake/undimmed. */
                                    if (s_am_calibrated && !s_mouse_ui_cal_done) {
                                        s_mouse_ui_cal_done = true;
                                        ui_status_set_mouse_calibrating(false);
                                        (void)board_speaker_play_cue(3);
                                    }
                                    if (s_mouse_scroll_mode) {
                                        /* Tilt up/down -> continuous wheel; no cursor move. */
                                        s_am_wheel_accum += (-s_am_pend_y) * 0.02f;
                                        s_am_pend_x = 0.0f;
                                        s_am_pend_y = 0.0f;
                                        int wt = (int)s_am_wheel_accum;
                                        s_am_wheel_accum -= (float)wt;
                                        if (wt != 0) {
                                            mouse_emit_wheel(wt);
                                        }
                                    } else {
                                        const int mdx = am_take(&s_am_pend_x);
                                        const int mdy = am_take(&s_am_pend_y);
                                        if (mdx != 0 || mdy != 0) {
                                            mouse_emit_move(mdx, mdy);
                                        }
                                    }
                                }
                            }
                        } else {
                            am_reset();
                        }
                        process_conditional_tilt(gx, gy, now);
                        if (!s_mouse_mode) {
                            /* Mouse mode sends only compact mouse.move events;
                             * skip the bulky IMU frames to halve BLE traffic. */
                            (void)voice_ble_send_imu(s_imu_stream.stream_id, s_imu_stream.seq++,
                                                     (uint32_t)((uint64_t)now / 1000ULL),
                                                     samples, sample_bytes);
                        }
                    }
                    s_imu_stream.next_sample_us = now + s_imu_stream.sample_period_us;
                }
                const int64_t remaining = s_imu_stream.next_sample_us - esp_timer_get_time();
                wait = remaining > 0 ? pdMS_TO_TICKS((remaining + 999) / 1000) : 0;
            }
        } else if (false) {
            /* duplicate local sampling path disabled (handled above) */
            static int tilt_dbg_n;
            const int64_t now = esp_timer_get_time();
            if (now >= s_tilt_local_next_us) {
                uint8_t samples[12];
                if (s_imu->read_samples(false, samples)) {
                    const int16_t ax_raw = (int16_t)((uint16_t)samples[0] | ((uint16_t)samples[1] << 8));
                    const int16_t ay_raw = (int16_t)((uint16_t)samples[2] | ((uint16_t)samples[3] << 8));
                    const float lsb = s_imu->accel_lsb_per_g
                                          ? (float)s_imu->accel_lsb_per_g : 8192.0f;
                    const float gx = (float)ax_raw / lsb;
                    const float gy = (float)ay_raw / lsb;
                    if ((++tilt_dbg_n % 10) == 0) {
                        const int sg = side_button_gpio();
                        ESP_LOGI(TAG, "tilt local ax=%.2f ay=%.2f side=%d",
                                 gx, gy, sg >= 0 ? gpio_get_level((gpio_num_t)sg) : -1);
                    }
                    process_conditional_tilt(gx, gy, now);
                }
                s_tilt_local_next_us = now + 50000;  /* 20 Hz */
            }
            const int64_t rem = s_tilt_local_next_us - esp_timer_get_time();
            wait = rem > 0 ? pdMS_TO_TICKS((rem + 999) / 1000) : 0;
        }
        if (s_fast_downlink_until_us > 0) {
            const int64_t now = esp_timer_get_time();
            if (now >= s_fast_downlink_until_us || !voice_ble_is_connected() ||
                (!s_app_controls_nop && (s_audio_stream.capturing || s_imu_stream.active)) ||
                (s_app_controls_nop && (!voice_ble_is_ready() ||
                 voice_ble_stream_unsubscriptions() != s_nop_subscription_epoch)) || s_ota_updating || voice_ble_ota_is_active()) {
                stop_fast_downlink_window();
            } else {
                if (now >= s_fast_downlink_next_nop_us) {
                    const uint32_t now_ms = (uint32_t)((uint64_t)now / 1000ULL);
                    const uint32_t since_tx_ms = now_ms - voice_ble_last_tx_ms();
                    if (since_tx_ms >= s_nop_interval_ms) {
                        (void)voice_ble_send_nop();
                        s_fast_downlink_next_nop_us = now + s_nop_interval_ms * 1000LL;
                    } else {
                        const int64_t defer_us =
                            (int64_t)(s_nop_interval_ms - since_tx_ms) * 1000LL;
                        s_fast_downlink_next_nop_us = now + defer_us;
                    }
                }
                const int64_t remaining = s_fast_downlink_next_nop_us - esp_timer_get_time();
                TickType_t nop_wait = remaining > 0 ? pdMS_TO_TICKS((remaining + 999) / 1000) : 0;
                if (nop_wait == 0 && remaining > 0) {
                    nop_wait = 1;
                }
                if (nop_wait < wait) {
                    wait = nop_wait;
                }
            }
        }

        if (xQueueReceive(s_app_event_queue, &event, wait) != pdTRUE) {
            continue;
        }

        switch (event.type) {
        case APP_EVENT_BUTTON_DOWN:
        case APP_EVENT_BUTTON_UP:
            handle_button_event(&event);
            break;
        case APP_EVENT_BUTTON_GESTURE:
            handle_button_gesture(&event);
            break;
        case APP_EVENT_CONTROL_RPC:
            handle_control_rpc(event.json);
            free(event.json);
            break;
        case APP_EVENT_BLE_CONNECTED:
            s_battery_reported = false;
            s_handshake_window_open = true;
            if (s_handshake_timer) {
                (void)esp_timer_stop(s_handshake_timer);
                (void)esp_timer_start_once(s_handshake_timer, HANDSHAKE_WINDOW_TIMEOUT_US);
            }
            reset_runtime_state(false, NULL);
            note_activity();
            if (voice_ble_is_connected()) {
                ui_status_flash_connected();
            }
            break;
        case APP_EVENT_BLE_DISCONNECTED:
            if (s_wheel_mode) {
                s_wheel_mode = false;
                if (!s_imu_stream.active && s_imu) (void)s_imu->set_enabled(false, false, 0);
            }
            if (s_tilt_local_active) {
                s_tilt_local_active = false;
                if (!s_imu_stream.active && s_imu) (void)s_imu->set_enabled(false, false, 0);
            }
            s_ota_updating = false;
            s_wifi_ota_active = false;
            s_battery_reported = false;
            s_handshake_window_open = false;
            if (s_handshake_timer) {
                (void)esp_timer_stop(s_handshake_timer);
            }
            release_ota_pm_locks();
            reset_runtime_state(false, NULL);
            if (!s_pairing_open) {
                ui_status_set_advertising();
            }
            break;
        case APP_EVENT_PAIRING_OPENED:
            s_pairing_open = true;
            reset_runtime_state(false, NULL);
            note_activity();
            ui_status_set_pairing(voice_ble_device_name());
            break;
        case APP_EVENT_PAIRING_CLOSED:
            s_pairing_open = false;
            render_display_state();
            break;
        case APP_EVENT_WIFI_CHANGED: {
            /* Forgetting another profile does not drop the active WiFi link. */
            wifi_manager_status_t current;
            wifi_manager_get_status(&current);
            ui_status_set_wifi_connected(current.connected);
            if (event.json) {
                (void)voice_ble_send_event("wifi.changed", now_timestamp_ms(), event.json);
                if (event.written) {
                    note_activity();
                }
                cJSON_free(event.json);
            }
            break;
        }
        case APP_EVENT_POWER_IRQ:
            board_power_events_rearm();
            /* fall through */
        case APP_EVENT_BATTERY_REFRESH:
            update_battery_status();
            break;
        case APP_EVENT_INACTIVITY_TIMEOUT:
            if (s_audio_stream.capturing || (s_imu_stream.active && !s_mouse_mode) ||
                s_ota_updating) {
                /* Busy: the periodic checker will retry; do nothing here. */
                break;
            }
            if (!s_display_dimmed && !s_screen_off) {
                esp_err_t err = ui_status_set_brightness(DISPLAY_DIM_BRIGHTNESS);
                if (err == ESP_OK) {
                    s_display_dimmed = true;
                    ui_status_set_idle_dimmed(true);
                    set_screen_stage(1);
                    if (s_screen_off_timer) {
                        (void)esp_timer_stop(s_screen_off_timer);
                        (void)esp_timer_start_once(s_screen_off_timer, SCREEN_OFF_TIMEOUT_US);
                    }
                    ESP_LOGI(TAG, "display dimmed after inactivity");
                }
            } else if (s_display_dimmed && !s_screen_off) {
                /* Already dimmed but the off timer may have been lost: re-arm it. */
                if (s_screen_off_timer) {
                    (void)esp_timer_stop(s_screen_off_timer);
                    (void)esp_timer_start_once(s_screen_off_timer, SCREEN_OFF_TIMEOUT_US);
                }
            }
            break;
        case APP_EVENT_SCREEN_OFF:
            if (s_display_dimmed && !s_screen_off) {
                if (s_audio_stream.capturing || (s_imu_stream.active && !s_mouse_mode) ||
                    s_ota_updating) {
                    /* Busy: re-arm the off timer instead of giving up forever. */
                    if (s_screen_off_timer) {
                        (void)esp_timer_stop(s_screen_off_timer);
                        (void)esp_timer_start_once(s_screen_off_timer, 3 * 1000 * 1000ULL);
                    }
                    break;
                }
                if (ui_status_set_brightness(0) == ESP_OK) {
                    s_screen_off = true;
                    set_screen_stage(2);
                    ui_status_set_screen_asleep(true);
                    ESP_LOGI(TAG, "screen off (backlight 0) after extended inactivity");
                } else if (s_screen_off_timer) {
                    (void)esp_timer_stop(s_screen_off_timer);
                    (void)esp_timer_start_once(s_screen_off_timer, 3 * 1000 * 1000ULL);
                }
            }
            break;
        case APP_EVENT_HANDSHAKE_TIMEOUT:
            s_handshake_window_open = false;
            update_ble_link_speed();
            break;
        case APP_EVENT_ENTER_DEEP_SLEEP:
            enter_deep_sleep(false);
            break;
        case APP_EVENT_OTA_BEGIN:
            s_ota_updating = true;
            s_agent_interaction_blocked = true;
            close_all_streams(true, "ota");
            stop_fast_downlink_window();
            if (acquire_ota_pm_locks() != ESP_OK) {
                ESP_LOGW(TAG, "acquire OTA pm lock failed");
            }
            note_activity();
            ui_status_set_ota_progress(event.written, event.size);
            break;
        case APP_EVENT_OTA_PROGRESS:
            s_ota_updating = true;
            ui_status_set_ota_progress(event.written, event.size);
            if (s_wifi_ota_active) {
                char progress_json[64];
                snprintf(progress_json, sizeof(progress_json),
                         "{\"written\":%lu,\"size\":%lu}",
                         (unsigned long)event.written, (unsigned long)event.size);
                (void)voice_ble_send_event("ota.progress", now_timestamp_ms(), progress_json);
            }
            break;
        case APP_EVENT_OTA_DONE:
            /* Do not push a "rebooting" prompt to the device after the image
             * transfer; the device will reboot on its own. */
            if (s_wifi_ota_active) {
                (void)voice_ble_send_event("ota.done", now_timestamp_ms(),
                                           "{\"reboot_ms\":1500}");
            }
            break;
        case APP_EVENT_WIFI_OTA_ERROR:
            if (s_wifi_ota_active && event.json) {
                (void)voice_ble_send_event("ota.error", now_timestamp_ms(), event.json);
            }
            if (event.json) {
                cJSON_free(event.json);
            }
            s_wifi_ota_active = false;
            s_ota_updating = false;
            s_agent_interaction_blocked = false;
            release_ota_pm_locks();
            s_display_scene = DISPLAY_SCENE_IDLE;
            s_display_text[0] = '\0';
            note_activity();
            render_display_state();
            break;
        case APP_EVENT_OTA_END:
            s_ota_updating = false;
            release_ota_pm_locks();
            s_display_scene = DISPLAY_SCENE_IDLE;
            s_display_text[0] = '\0';
            note_activity();
            render_display_state();
            break;
        }
    }
}

static esp_err_t init_gpio_button(gpio_num_t gpio_num, button_handle_t *button)
{
    const button_config_t button_config = {
        .long_press_time = 400,
    };
    const button_gpio_config_t gpio_config = {
        .gpio_num = gpio_num,
        .active_level = 0,
        .enable_power_save = true,
    };
    return iot_button_new_gpio_device(&button_config, &gpio_config, button);
}

static esp_err_t init_buttons(void)
{
    s_app_event_queue = xQueueCreate(16, sizeof(app_event_t));
    if (!s_app_event_queue) {
        return ESP_ERR_NO_MEM;
    }

    s_button_count = board_buttons(&s_buttons);
    if (s_button_count == 0 || s_button_count > MAX_BUTTONS) {
        return ESP_ERR_INVALID_SIZE;
    }

    s_buttons_mask = 0;
    for (size_t i = 0; i < s_button_count; ++i) {
        esp_err_t err = init_gpio_button(s_buttons[i].gpio, &s_button_handles[i]);
        if (err != ESP_OK) {
            return err;
        }
        if (gpio_get_level(s_buttons[i].gpio) == 0) {
            s_buttons_mask |= (1u << i);
        }
        void *index = (void *)(uintptr_t)i;
        err = iot_button_register_cb(s_button_handles[i], BUTTON_PRESS_DOWN, NULL,
                                     button_down_cb, index);
        if (err != ESP_OK) {
            return err;
        }
        err = iot_button_register_cb(s_button_handles[i], BUTTON_PRESS_UP, NULL,
                                     button_up_cb, index);
        if (err != ESP_OK) {
            return err;
        }
        err = iot_button_register_cb(s_button_handles[i], BUTTON_SINGLE_CLICK, NULL,
                                     button_single_click_cb, index);
        if (err != ESP_OK) {
            return err;
        }
        err = iot_button_register_cb(s_button_handles[i], BUTTON_DOUBLE_CLICK, NULL,
                                     button_double_click_cb, index);
        if (err != ESP_OK) {
            return err;
        }
        button_event_args_t multi_args = {0};
        multi_args.multiple_clicks.clicks = 3;
        err = iot_button_register_cb(s_button_handles[i], BUTTON_MULTIPLE_CLICK, &multi_args,
                                     button_triple_click_cb, index);
        if (err != ESP_OK) {
            return err;
        }
        err = iot_button_register_cb(s_button_handles[i], BUTTON_LONG_PRESS_START, NULL,
                                     button_long_start_cb, index);
        if (err != ESP_OK) {
            return err;
        }
        err = iot_button_register_cb(s_button_handles[i], BUTTON_LONG_PRESS_UP, NULL,
                                     button_long_up_cb, index);
        if (err != ESP_OK) {
            return err;
        }
    }

    BaseType_t ok = xTaskCreate(app_event_task, "app_event_task", 5120,
                                NULL, 6, NULL);
    return ok == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}

static void inactivity_timer_cb(void *arg)
{
    (void)arg;
    if (s_audio_stream.capturing || s_ota_updating) {
        return;  /* busy: check again next tick */
    }
    int64_t last_activity_us = s_last_activity_us;
    if (s_imu_stream.active) {
        if (!s_mouse_mode) {
            return;  /* non-mouse stream keeps the screen on */
        }
        last_activity_us = s_mouse_last_active_us;
    }
    const int64_t idle_us = esp_timer_get_time() - last_activity_us;
    if (!s_display_dimmed && !s_screen_off) {
        if (idle_us >= ACTIVE_WINDOW_TIMEOUT_US) {
            queue_app_event(APP_EVENT_INACTIVITY_TIMEOUT);
        }
    } else if (s_display_dimmed && !s_screen_off) {
        if (idle_us >= ACTIVE_WINDOW_TIMEOUT_US + SCREEN_OFF_TIMEOUT_US) {
            queue_app_event(APP_EVENT_SCREEN_OFF);
        }
    }
}

static esp_err_t init_inactivity_timer(void)
{
    const esp_timer_create_args_t timer_args = {
        .callback = inactivity_timer_cb,
        .name = "inactivity",
    };
    esp_err_t err = esp_timer_create(&timer_args, &s_inactivity_timer);
    if (err != ESP_OK) return err;
    s_last_activity_us = esp_timer_get_time();
    return esp_timer_start_periodic(s_inactivity_timer, 5 * 1000 * 1000ULL);
}

static void screen_off_timer_cb(void *arg)
{
    (void)arg;
    queue_app_event(APP_EVENT_SCREEN_OFF);
}

static esp_err_t init_screen_off_timer(void)
{
    const esp_timer_create_args_t timer_args = {
        .callback = screen_off_timer_cb,
        .name = "screen_off",
    };
    return esp_timer_create(&timer_args, &s_screen_off_timer);
}

static void handshake_timer_cb(void *arg)
{
    (void)arg;
    queue_app_event(APP_EVENT_HANDSHAKE_TIMEOUT);
}

static esp_err_t init_handshake_timer(void)
{
    const esp_timer_create_args_t timer_args = {
        .callback = handshake_timer_cb,
        .name = "handshake",
    };
    return esp_timer_create(&timer_args, &s_handshake_timer);
}

static void deep_sleep_timer_cb(void *arg)
{
    (void)arg;
    queue_app_event(APP_EVENT_ENTER_DEEP_SLEEP);
}

static esp_err_t init_deep_sleep_timer(void)
{
    const esp_timer_create_args_t timer_args = {
        .callback = deep_sleep_timer_cb,
        .name = "deep_sleep",
    };
    return esp_timer_create(&timer_args, &s_deep_sleep_timer);
}

/* Long-press the hardware power key (>= 2.5 s) to power off. The PMIC holds the
 * 3V3 rail on, so we issue an explicit shutdown command; a short click is
 * ignored because single-click reset is disabled in the PMIC setup. */
static esp_timer_handle_t s_power_key_timer;
static int64_t s_power_key_down_us;
static bool s_power_key_shutdown_sent;
#define POWER_KEY_SHUTDOWN_HOLD_US (2500LL * 1000LL)

static void power_key_poll_cb(void *arg)
{
    (void)arg;
    if (!board_power_key_pressed()) {
        s_power_key_down_us = 0;
        s_power_key_shutdown_sent = false;
        return;
    }
    const int64_t now = esp_timer_get_time();
    if (s_power_key_down_us == 0) {
        s_power_key_down_us = now;
        return;
    }
    if (!s_power_key_shutdown_sent && (now - s_power_key_down_us) >= POWER_KEY_SHUTDOWN_HOLD_US) {
        s_power_key_shutdown_sent = true;
        ESP_LOGI(TAG, "power key long-press: shutting down");
        esp_err_t err = board_power_off();
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "power off unsupported (%s): deep sleep instead", esp_err_to_name(err));
        }
        vTaskDelay(pdMS_TO_TICKS(60));
        esp_deep_sleep_start();
    }
}

extern void (*g_boot_cue_start_hook)(void);
static SemaphoreHandle_t s_boot_sound_done;
static void boot_sound_task(void *arg)
{
    (void)arg;
    g_boot_cue_start_hook = ui_status_start_boot_animation;
    esp_err_t e = board_speaker_play_boot();
    if (e != ESP_OK && e != ESP_ERR_NOT_SUPPORTED) {
        ESP_LOGW(TAG, "boot sound failed: %s", esp_err_to_name(e));
    }
    /* Note: do NOT (re)start the boot animation here. It already starts in
     * ui_status_init; calling again after the sound finishes could restart it a
     * second time (the boot-layer timer may have cleared s_boot_active by then). */
    if (s_boot_sound_done) {
        xSemaphoreGive(s_boot_sound_done);
    }
    vTaskDelete(NULL);
}

static void boot_anim_task(void *arg)
{
    (void)arg;
    /* Let the first frame settle, then start the boot animation from task
     * context (reliable) exactly once. */
    vTaskDelay(pdMS_TO_TICKS(80));
    ui_status_start_boot_animation();
    vTaskDelete(NULL);
}

static esp_err_t init_power_key_timer(void)
{
    const esp_timer_create_args_t timer_args = {
        .callback = power_key_poll_cb,
        .name = "power_key",
    };
    esp_err_t err = esp_timer_create(&timer_args, &s_power_key_timer);
    if (err != ESP_OK) {
        return err;
    }
    return esp_timer_start_periodic(s_power_key_timer, 250 * 1000);
}

static void battery_refresh_timer_cb(void *arg)
{
    (void)arg;
    queue_app_event(APP_EVENT_BATTERY_REFRESH);
}

static esp_err_t init_battery_refresh_timer(void)
{
    const esp_timer_create_args_t timer_args = {
        .callback = battery_refresh_timer_cb,
        .name = "battery_refresh",
        .skip_unhandled_events = true,
    };
    esp_err_t err = esp_timer_create(&timer_args, &s_battery_refresh_timer);
    if (err != ESP_OK) {
        return err;
    }
    return esp_timer_start_periodic(s_battery_refresh_timer, BATTERY_REFRESH_FALLBACK_US);
}

static void IRAM_ATTR power_event_cb(void)
{
    if (!xPortInIsrContext()) {
        queue_app_event(APP_EVENT_POWER_IRQ);
        return;
    }
    BaseType_t high_task_woken = pdFALSE;
    queue_app_event_from_isr(APP_EVENT_POWER_IRQ, &high_task_woken);
    if (high_task_woken) {
        portYIELD_FROM_ISR();
    }
}

static void update_battery_status(void)
{
    int level = 0;
    bool charging = false;
    bool usb_powered = false;
    /* Tell the board layer whether voltage can be trusted right now. Audio,
     * IMU and OTA all draw current and sag the pack voltage, so sampling SOC
     * then would make the percentage jump. */
    board_battery_set_busy(s_audio_stream.capturing || s_imu_stream.active ||
                           s_ota_updating || voice_ble_ota_is_active());
    esp_err_t err = board_battery_level(&level);
    if (err == ESP_OK) {
        err = board_battery_charging(&charging);
    }
    if (err == ESP_OK) {
        err = board_usb_powered(&usb_powered);
    }
    if (err == ESP_OK) {
        if (level < 0) {
            level = 0;
        } else if (level > 100) {
            level = 100;
        }
        /* CHG_STAT can pulse while the charger tops up. Keep the reported
         * charging flag stable for the UI/desktop, and use only the stable
         * USB presence for power-source change decisions. */
        const bool charging_indicated = charging || (usb_powered && level < 100);
        const bool external_power_changed = !s_battery_valid ||
                                            (usb_powered != s_usb_powered);
        s_battery_valid = true;
        s_battery_percent = level;
        s_battery_charging = charging_indicated;
        s_usb_powered = usb_powered;
        ui_status_set_battery(level, charging_indicated, usb_powered);

        if (voice_ble_control_ready() &&
            (!s_battery_reported || level != s_last_reported_percent ||
             charging_indicated != s_last_reported_charging || usb_powered != s_last_reported_usb)) {
            char data[96];
            snprintf(data, sizeof(data),
                     "{\"percent\":%d,\"charging\":%s,\"usb_powered\":%s}",
                     level, charging_indicated ? "true" : "false", usb_powered ? "true" : "false");
            if (voice_ble_send_event("battery.changed", now_timestamp_ms(), data) == ESP_OK) {
                s_battery_reported = true;
                s_last_reported_percent = level;
                s_last_reported_charging = charging_indicated;
                s_last_reported_usb = usb_powered;
            }
        }

        if (external_power_changed) {
            ESP_LOGI(TAG, "power source changed charging=%d usb=%d", charging, usb_powered);
            restart_deep_sleep_timer();
        }
    } else {
        ESP_LOGW(TAG, "battery read failed: %s", esp_err_to_name(err));
    }

    if (!is_external_powered() && board_battery_critical()) {
        ESP_LOGW(TAG, "battery critical, sleeping until USB is connected");
        ui_status_set_error("Battery low");
        enter_deep_sleep(true);
    }
}

static bool primary_woke_device(void)
{
    if (esp_reset_reason() != ESP_RST_DEEPSLEEP) {
        return false;
    }
#if SOC_GPIO_SUPPORT_HP_PERIPH_PD_SLEEP_WAKEUP
    uint64_t pins = esp_sleep_get_gpio_wakeup_status();
    while (pins) {
        unsigned bit = __builtin_ctzll(pins);
        if (esp_sleep_wakeup_io_bit2num(bit) == s_buttons[0].gpio) {
            return true;
        }
        pins &= pins - 1;
    }
#endif
#if SOC_PM_SUPPORT_EXT1_WAKEUP
    return (esp_sleep_get_ext1_wakeup_status() & BIT64(s_buttons[0].gpio)) != 0;
#else
    return false;
#endif
}

void app_main(void)
{
#if ESP_IDF_VERSION_MAJOR >= 6
    ESP_LOGI(TAG, "boot reset_reason=%d wakeup_causes=0x%" PRIx32,
             esp_reset_reason(), esp_sleep_get_wakeup_causes());
#else
    ESP_LOGI(TAG, "boot reset_reason=%d wakeup_cause=%d",
             esp_reset_reason(), esp_sleep_get_wakeup_cause());
#endif

    ESP_ERROR_CHECK(init_power_management());
    set_screen_stage(0);  /* hold 240MHz while the screen is active */
    ESP_ERROR_CHECK(board_init());
    s_imu = board_imu();
    ESP_ERROR_CHECK(ui_status_init());
    const bool fast_wake = esp_reset_reason() == ESP_RST_DEEPSLEEP;
    if (fast_wake) {
        /* Button/timer wake from deep sleep goes straight to the main UI. */
        ui_status_skip_boot_animation();
    } else {
        /* Cold boot: start the boot cue and animation together. */
        s_boot_sound_done = xSemaphoreCreateBinary();
        xTaskCreate(boot_sound_task, "boot_snd", 6144, NULL, 5, NULL);
        xTaskCreate(boot_anim_task, "boot_anim", 3072, NULL, 4, NULL);
    }
    ESP_ERROR_CHECK(init_inactivity_timer());
    ESP_ERROR_CHECK(init_screen_off_timer());
    ESP_ERROR_CHECK(init_handshake_timer());
    ESP_ERROR_CHECK(init_deep_sleep_timer());
    note_activity();
    voice_ble_set_connection_callback(ble_connection_cb);
    voice_ble_set_pairing_callback(ble_pairing_cb);
    voice_ble_set_control_callback(ble_control_cb);
    voice_ble_set_ota_callback(ble_ota_cb);
    ESP_ERROR_CHECK(init_buttons());
    if (xTaskCreate(agent_udp_task, "agent_udp", 4096, NULL, 4,
                    &s_agent_udp_task_handle) != pdPASS) {
        ESP_LOGE(TAG, "cannot start agent UDP listener");
    }
    xTaskCreate(agent_alarm_task, "agent_alarm", 3072, NULL, 3, &s_agent_alarm_task_handle);

    /* Hold the app on the boot screen until the boot animation AND boot sound
     * both finish. Starting BLE/WiFi bring-up inside the animation window
     * starves the LVGL render task (core 0), which made the boot animation be
     * skipped entirely. Per product decision, a slightly later start is fine. */
    if (s_boot_sound_done) {
        (void)xSemaphoreTake(s_boot_sound_done, pdMS_TO_TICKS(4000));
        vSemaphoreDelete(s_boot_sound_done);
        s_boot_sound_done = NULL;
    }
    vTaskDelay(pdMS_TO_TICKS(60));  /* let the final boot frame settle */

    esp_err_t err = voice_ble_init(fast_wake && primary_woke_device());
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "BLE init failed: %s", esp_err_to_name(err));
        ui_status_set_error("BLE init failed");
    } else {
        ui_status_set_device_name(voice_ble_device_name());
    }

    esp_err_t audio_err = audio_pipeline_init();
    if (audio_err != ESP_OK) {
        ESP_LOGE(TAG, "audio init failed: %s", esp_err_to_name(audio_err));
        ui_status_set_error("Audio init failed");
    }

    if (err == ESP_OK && !s_pairing_open) {
        ui_status_set_advertising();
    }

    /* WiFi is lazy-started: normal voice/mouse operation is BLE-only. It is
       initialized on the first WiFi status/scan/connect/OTA request, saving
       boot time and idle WiFi current. */
    wifi_manager_set_event_callback(wifi_event_cb);
    ui_status_set_wifi_connected(false);

    ESP_LOGI(TAG, "heap boot: internal_free=%u internal_largest=%u psram_free=%u psram_largest=%u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    ESP_LOGI(TAG, "Voice Stick booted (Protocol v%d)", VOICE_BLE_PROTOCOL_VERSION);

    update_battery_status();
    ESP_ERROR_CHECK(init_battery_refresh_timer());
    ESP_ERROR_CHECK(init_power_stats());
    ESP_ERROR_CHECK(board_power_events_init(power_event_cb));
    ESP_ERROR_CHECK(init_power_key_timer());

#if CONFIG_FREERTOS_USE_TICKLESS_IDLE
    const esp_pm_config_t pm_config = {
        .max_freq_mhz = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ,
        .min_freq_mhz = 40,
        /* Light sleep makes LVGL animations stutter (frames pause while the
         * chip sleeps and resume in bursts). Keep it off for a smooth UI. */
        .light_sleep_enable = false,
    };
    esp_err_t pm_err = esp_pm_configure(&pm_config);
    if (pm_err == ESP_OK) {
        ESP_LOGI(TAG, "light sleep enabled for connected idle");
    } else {
        /* Boards without working automatic light sleep stay connected at higher idle current. */
        ESP_LOGW(TAG, "light sleep unavailable: %s", esp_err_to_name(pm_err));
    }
#endif
}
