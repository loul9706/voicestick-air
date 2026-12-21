#include "wifi_manager.h"
#include "wifi_profiles.h"
#include "nvs.h"
#include <stdatomic.h>

#include <string.h>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs_flash.h"

static const char *TAG = "wifi_manager";

#define WIFI_MANAGER_MAX_AP_RECORDS 20
#define WIFI_MANAGER_MAX_RESULTS 12
#define WIFI_MANAGER_CONNECT_TIMEOUT_US (15 * 1000 * 1000LL)
/* Driver setup and NVS migration run here, never on UDP or BLE callers. */
#define WIFI_MANAGER_TASK_STACK 8192

typedef enum {
    WIFI_CMD_SCAN,
    WIFI_CMD_CONNECT,
    WIFI_CMD_DISCONNECT,
    WIFI_CMD_AUTOCONNECT,
    WIFI_CMD_REMEMBER,
    WIFI_CMD_FORGET,
    WIFI_CMD_RETRY,
} wifi_cmd_type_t;

typedef struct {
    wifi_cmd_type_t type;
    char ssid[33];
    char password[65];
} wifi_cmd_t;

enum { WIFI_INIT_IDLE, WIFI_INIT_RUNNING, WIFI_INIT_READY, WIFI_INIT_FAILED };
static atomic_int s_init_state = WIFI_INIT_IDLE;
static esp_err_t s_init_error;
static wifi_manager_event_cb_t s_event_cb;

static SemaphoreHandle_t s_lock;
static SemaphoreHandle_t s_scan_done;
static QueueHandle_t s_cmd_queue;
static esp_timer_handle_t s_connect_timer;
static esp_timer_handle_t s_retry_timer;
static atomic_bool s_retry_enabled;
static atomic_uint s_retry_attempt;
static wifi_profiles_t s_profiles;
static uint8_t s_attempted;
static nvs_handle_t s_profile_store;
static char s_last_password[65];
static esp_netif_t *s_sta_netif;

static void schedule_wifi_retry(void);

/* Static, guarded scan buffers: no large heap allocations. */
static wifi_ap_record_t s_ap_records[WIFI_MANAGER_MAX_AP_RECORDS];
static wifi_scan_entry_t s_scan_results[WIFI_MANAGER_MAX_RESULTS];
static size_t s_scan_count;
static esp_err_t s_scan_err;

static struct {
    bool connecting;
    bool connected;
    char ssid[33];
    char ip[16];
    int8_t rssi;
} s_state;

/* Set when the local API calls esp_wifi_disconnect() so the resulting
 * WIFI_EVENT_STA_DISCONNECTED does not get reported as a failure. */
static bool s_user_disconnect;

static void lock_state(void)
{
    if (s_lock) {
        (void)xSemaphoreTake(s_lock, portMAX_DELAY);
    }
}

static void unlock_state(void)
{
    if (s_lock) {
        (void)xSemaphoreGive(s_lock);
    }
}

/* Only the manager task writes profiles after initialization. Commit before
 * publishing so a failed flash write never replaces working credentials. */
static esp_err_t commit_profiles(const wifi_profiles_t *next)
{
    esp_err_t err = nvs_set_blob(s_profile_store, "profiles_v1", next, sizeof(*next));
    if (err == ESP_OK) err = nvs_commit(s_profile_store);
    if (err == ESP_OK) {
        lock_state();
        s_profiles = *next;
        unlock_state();
        s_attempted = 0;
    }
    return err;
}

static esp_err_t load_profiles(void)
{
    esp_err_t err = nvs_open("vs_wifi", NVS_READWRITE, &s_profile_store);
    if (err != ESP_OK) return err;
    size_t size = sizeof(s_profiles);
    err = nvs_get_blob(s_profile_store, "profiles_v1", &s_profiles, &size);
    if (err == ESP_OK) {
        if (size != sizeof(s_profiles) || !wifi_profiles_valid(&s_profiles)) return ESP_ERR_INVALID_SIZE;
    } else if (err != ESP_ERR_NVS_NOT_FOUND) {
        return err;
    }
    wifi_config_t legacy = {0};
    esp_err_t read = esp_wifi_get_config(WIFI_IF_STA, &legacy);
    if (read != ESP_OK) return read;
    if (legacy.sta.ssid[0]) {
        if (err == ESP_ERR_NVS_NOT_FOUND) {
            s_profiles.count = 1;
            memcpy(s_profiles.entries[0].ssid, legacy.sta.ssid, sizeof(legacy.sta.ssid));
            memcpy(s_profiles.entries[0].password, legacy.sta.password, sizeof(legacy.sta.password));
            err = commit_profiles(&s_profiles);
            if (err != ESP_OK) return err;
        }
        /* Remove the legacy copy only after migration has committed. */
        memset(&legacy, 0, sizeof(legacy));
        err = esp_wifi_set_config(WIFI_IF_STA, &legacy);
        if (err != ESP_OK) return err;
    }
    return esp_wifi_set_storage(WIFI_STORAGE_RAM);
}

static void emit_event(const char *state, const char *ssid, const char *ip,
                       const char *error_code)
{
    wifi_manager_event_cb_t cb = s_event_cb;
    if (cb) {
        cb(state, ssid, ip, error_code);
    }
}

static const char *reason_to_code(uint8_t reason)
{
    switch (reason) {
    case WIFI_REASON_NO_AP_FOUND:
        return "network_not_found";
    case WIFI_REASON_AUTH_FAIL:
    case WIFI_REASON_AUTH_EXPIRE:
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
        return "auth_failed";
    default:
        return "failed";
    }
}

static void stop_connect_timer(void)
{
    if (s_connect_timer) {
        (void)esp_timer_stop(s_connect_timer);
    }
}

static void connect_timeout_cb(void *arg)
{
    (void)arg;
    bool connecting;
    char ssid[33];

    lock_state();
    connecting = s_state.connecting;
    strlcpy(ssid, s_state.ssid, sizeof(ssid));
    if (connecting) {
        s_state.connecting = false;
        s_state.connected = false;
        s_state.ip[0] = '\0';
    }
    unlock_state();

    if (!connecting) {
        return;
    }
    ESP_LOGW(TAG, "connect timeout ssid=%s", ssid);
    (void)esp_wifi_disconnect();
    emit_event("failed", ssid, "", "timeout");
    schedule_wifi_retry();
}

static void stop_retry_timer(void)
{
    if (s_retry_timer) (void)esp_timer_stop(s_retry_timer);
}

static void retry_timer_cb(void *arg)
{
    (void)arg;
    wifi_cmd_t cmd = {0};
    cmd.type = WIFI_CMD_RETRY;
    if (xQueueSend(s_cmd_queue, &cmd, 0) != pdTRUE) {
        ESP_LOGW(TAG, "retry queue full");
        schedule_wifi_retry();
    }
}

/* Auto-reconnect after a drop or a failed/timed-out attempt. Backoff:
 * 1s -> 2s -> 5s -> 10s (saturates), reset on GOT_IP. Manual disconnect stops it. */
static void schedule_wifi_retry(void)
{
    if (!s_retry_enabled || !s_retry_timer) return;
    static const unsigned delays_ms[] = {1000, 2000, 5000, 10000};
    const unsigned idx = s_retry_attempt < 4 ? s_retry_attempt : 3;
    const unsigned delay_ms = delays_ms[idx];
    (void)esp_timer_stop(s_retry_timer);
    if (esp_timer_start_once(s_retry_timer, (uint64_t)delay_ms * 1000ULL) == ESP_OK) {
        ESP_LOGW(TAG, "wifi retry in %u ms (attempt %u)", delay_ms, s_retry_attempt + 1);
    }
    if (s_retry_attempt < 3) ++s_retry_attempt;
}

static void ip_to_string(const esp_ip4_addr_t *addr, char *out, size_t out_len)
{
    snprintf(out, out_len, IPSTR, IP2STR(addr));
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;

    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *d = (const wifi_event_sta_disconnected_t *)data;
        bool user;
        bool was_active;
        char ssid[33];

        lock_state();
        user = s_user_disconnect;
        s_user_disconnect = false;
        if (user || (d && d->ssid_len && (d->ssid_len != strlen(s_state.ssid) ||
            memcmp(d->ssid, s_state.ssid, d->ssid_len) != 0))) {
            unlock_state();
            return;
        }
        was_active = s_state.connecting || s_state.connected;
        s_state.connecting = false;
        s_state.connected = false;
        s_state.rssi = 0;
        s_state.ip[0] = '\0';
        strlcpy(ssid, s_state.ssid, sizeof(ssid));
        unlock_state();

        stop_connect_timer();
        if (!was_active) {
            return;
        }
        const char *code = reason_to_code(d ? d->reason : 0);
        ESP_LOGW(TAG, "disconnected reason=%u code=%s", d ? (unsigned)d->reason : 0u, code);
        emit_event("failed", ssid, "", code);
        schedule_wifi_retry();
        return;
    }

    if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *got = (const ip_event_got_ip_t *)data;
        char ip[16];
        char ssid[33];
        int8_t rssi = 0;

        ip_to_string(&got->ip_info.ip, ip, sizeof(ip));

        wifi_ap_record_t ap;
        if (esp_wifi_sta_get_ap_info(&ap) != ESP_OK) return;
        rssi = ap.rssi;
        wifi_cmd_t save = {.type = WIFI_CMD_REMEMBER};
        lock_state();
        if ((!s_state.connecting && !s_state.connected) ||
            strcmp((const char *)ap.ssid, s_state.ssid) != 0) {
            unlock_state();
            return;
        }
        s_user_disconnect = false;
        strlcpy(save.ssid, s_state.ssid, sizeof(save.ssid));
        strlcpy(save.password, s_last_password, sizeof(save.password));
        s_state.connected = true;
        s_state.connecting = false;
        s_state.rssi = rssi;
        strlcpy(s_state.ip, ip, sizeof(s_state.ip));
        strlcpy(ssid, s_state.ssid, sizeof(ssid));
        unlock_state();

        if (xQueueSend(s_cmd_queue, &save, 0) != pdTRUE) {
            ESP_LOGE(TAG, "cannot enqueue WiFi profile save");
        }
        stop_connect_timer();
        stop_retry_timer();
        s_retry_attempt = 0;
        ESP_LOGI(TAG, "connected ssid=%s ip=%s rssi=%d", ssid, ip, (int)rssi);
        emit_event("connected", ssid, ip, NULL);
        return;
    }
}

static esp_err_t do_scan_locked(void)
{
    wifi_scan_config_t scan_cfg = {0};
    scan_cfg.show_hidden = false;

    esp_err_t err = esp_wifi_scan_start(&scan_cfg, true);
    if (err != ESP_OK) {
        return err;
    }

    uint16_t num = WIFI_MANAGER_MAX_AP_RECORDS;
    err = esp_wifi_scan_get_ap_records(&num, s_ap_records);
    if (err != ESP_OK) {
        return err;
    }

    size_t n = 0;
    for (uint16_t i = 0; i < num && i < WIFI_MANAGER_MAX_AP_RECORDS; ++i) {
        const wifi_ap_record_t *rec = &s_ap_records[i];
        if (rec->ssid[0] == 0) {
            continue;
        }
        const char *ssid = (const char *)rec->ssid;
        size_t found = (size_t)-1;
        for (size_t j = 0; j < n; ++j) {
            if (strcmp(s_scan_results[j].ssid, ssid) == 0) {
                found = j;
                break;
            }
        }
        if (found != (size_t)-1) {
            if (rec->rssi > s_scan_results[found].rssi) {
                s_scan_results[found].rssi = rec->rssi;
                s_scan_results[found].channel = rec->primary;
                s_scan_results[found].secure = rec->authmode != WIFI_AUTH_OPEN;
            }
            continue;
        }
        if (n >= WIFI_MANAGER_MAX_RESULTS) {
            continue;
        }
        memset(&s_scan_results[n], 0, sizeof(s_scan_results[n]));
        strlcpy(s_scan_results[n].ssid, ssid, sizeof(s_scan_results[n].ssid));
        s_scan_results[n].rssi = rec->rssi;
        s_scan_results[n].channel = rec->primary;
        s_scan_results[n].secure = rec->authmode != WIFI_AUTH_OPEN;
        n++;
    }

    /* Insertion sort, strongest RSSI first. */
    for (size_t i = 1; i < n; ++i) {
        wifi_scan_entry_t key = s_scan_results[i];
        size_t j = i;
        while (j > 0 && s_scan_results[j - 1].rssi < key.rssi) {
            s_scan_results[j] = s_scan_results[j - 1];
            --j;
        }
        s_scan_results[j] = key;
    }

    s_scan_count = n;
    return ESP_OK;
}

static void start_connect_attempt(const char *ssid, const char *password, bool report_connecting)
{
    s_retry_enabled = true;
    int index = wifi_profiles_find(&s_profiles, ssid);
    if (index >= 0 && !strcmp(s_profiles.entries[index].password, password))
        s_attempted |= (uint8_t)(1u << index);
    wifi_config_t cfg = {0};
    memcpy(cfg.sta.ssid, ssid, strlen(ssid));
    memcpy(cfg.sta.password, password, strlen(password));
    if (!password[0]) cfg.sta.threshold.authmode = WIFI_AUTH_OPEN;

    lock_state();
    const bool was_active = s_state.connecting || s_state.connected;
    if (was_active) {
        /* Ignore the disconnect event caused by dropping the previous association. */
        s_user_disconnect = true;
    }
    strlcpy(s_last_password, password, sizeof(s_last_password));
    s_state.connecting = true;
    s_state.connected = false;
    s_state.rssi = 0;
    s_state.ip[0] = '\0';
    strlcpy(s_state.ssid, ssid, sizeof(s_state.ssid));
    unlock_state();

    if (was_active && esp_wifi_disconnect() != ESP_OK) {
        lock_state();
        s_user_disconnect = false;
        unlock_state();
    }
    esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &cfg);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "set_config failed: %s", esp_err_to_name(err));
        lock_state();
        s_state.connecting = false;
        unlock_state();
        emit_event("failed", ssid, "", "failed");
        schedule_wifi_retry();
        return;
    }


    stop_connect_timer();
    (void)esp_timer_start_once(s_connect_timer, WIFI_MANAGER_CONNECT_TIMEOUT_US);

    err = esp_wifi_connect();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "connect failed: %s", esp_err_to_name(err));
        stop_connect_timer();
        lock_state();
        s_state.connecting = false;
        unlock_state();
        emit_event("failed", ssid, "", "failed");
        schedule_wifi_retry();
        return;
    }

    ESP_LOGI(TAG, "connecting ssid=%s", ssid);
    if (report_connecting) {
        emit_event("connecting", ssid, "", NULL);
    }
}

static void do_user_disconnect(const char *ssid)
{
    s_retry_enabled = false;
    s_retry_attempt = 0;
    stop_retry_timer();
    lock_state();
    s_user_disconnect = s_state.connected || s_state.connecting;
    s_state.connecting = false;
    s_state.connected = false;
    s_state.rssi = 0;
    s_state.ip[0] = '\0';
    unlock_state();

    stop_connect_timer();
    if (esp_wifi_disconnect() != ESP_OK) {
        lock_state();
        s_user_disconnect = false;
        unlock_state();
    }
    ESP_LOGI(TAG, "disconnect ssid=%s", ssid);
    emit_event("disconnected", ssid, "", NULL);
}

static void retry_saved_network(void)
{
    lock_state();
    bool idle = !s_state.connected && !s_state.connecting;
    unlock_state();
    if (!s_retry_enabled || !idle || !s_profiles.count) return;

    int8_t rssi[WIFI_PROFILE_LIMIT];
    memset(rssi, INT8_MIN, sizeof(rssi));
    if (s_profiles.count > 1) {
        wifi_scan_config_t cfg = {0};
        uint16_t count = WIFI_MANAGER_MAX_AP_RECORDS;
        if (esp_wifi_scan_start(&cfg, true) == ESP_OK &&
            esp_wifi_scan_get_ap_records(&count, s_ap_records) == ESP_OK) {
            for (uint16_t i = 0; i < count; ++i) {
                const wifi_ap_record_t *ap = &s_ap_records[i];
                int k = wifi_profiles_find(&s_profiles, (const char *)ap->ssid);
                if (k >= 0 && ap->rssi > rssi[k]) rssi[k] = ap->rssi;
            }
        }
    }
    int k = wifi_profiles_next(&s_profiles, s_attempted, rssi);
    if (k < 0) {
        s_attempted = 0;
        k = wifi_profiles_next(&s_profiles, 0, rssi);
    }
    if (k >= 0) {
        const wifi_profile_t *entry = &s_profiles.entries[k];
        start_connect_attempt(entry->ssid, entry->password, false);
    }
}

static __attribute__((noinline)) void update_profiles(const wifi_cmd_t *cmd)
{
    wifi_profiles_t next = s_profiles;
    const bool forget = cmd->type == WIFI_CMD_FORGET;
    if (forget) {
        if (!wifi_profiles_remove(&next, cmd->ssid)) {
            emit_event("failed", cmd->ssid, "", "not_saved");
            return;
        }
    } else {
        /* A queued GOT_IP can outlive a forget or a newer manual connection. */
        lock_state();
        bool still_current = s_retry_enabled && strcmp(s_state.ssid, cmd->ssid) == 0 &&
                             strcmp(s_last_password, cmd->password) == 0;
        unlock_state();
        if (!still_current) return;
        wifi_profile_t entry = {0};
        strlcpy(entry.ssid, cmd->ssid, sizeof(entry.ssid));
        strlcpy(entry.password, cmd->password, sizeof(entry.password));
        s_attempted = 0;
        if (!wifi_profiles_remember(&next, &entry)) return;
    }
    esp_err_t err = commit_profiles(&next);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "profile save failed: %s", esp_err_to_name(err));
        emit_event("save_failed", cmd->ssid, "", "storage_error");
        return;
    }
    if (forget) {
        lock_state();
        bool matches = strcmp(cmd->ssid, s_state.ssid) == 0;
        bool current = matches && s_retry_enabled;
        if (matches) memset(s_last_password, 0, sizeof(s_last_password));
        unlock_state();
        if (current) {
            do_user_disconnect(cmd->ssid);
            if (next.count) {
                s_retry_enabled = true;
                schedule_wifi_retry();
            }
        }
        emit_event("forgotten", cmd->ssid, "", NULL);
    }
}

static esp_err_t initialize_wifi(void);

static void wifi_manager_task(void *arg)
{
    (void)arg;
    esp_err_t result = initialize_wifi();
    if (result != ESP_OK) {
        /* SDK resources may already be registered. Never initialize them twice. */
        s_init_error = result;
        atomic_store(&s_init_state, WIFI_INIT_FAILED);
        vTaskDelete(NULL);
        return;
    }
    atomic_store(&s_init_state, WIFI_INIT_READY);
    ESP_LOGI(TAG, "wifi ready, minimum free stack: %u bytes",
             (unsigned)uxTaskGetStackHighWaterMark(NULL));
    wifi_cmd_t cmd;
    while (true) {
        if (xQueueReceive(s_cmd_queue, &cmd, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        switch (cmd.type) {
        case WIFI_CMD_SCAN: {
            esp_err_t err = do_scan_locked();
            lock_state();
            s_scan_err = err;
            unlock_state();
            (void)xSemaphoreGive(s_scan_done);
            break;
        }
        case WIFI_CMD_REMEMBER:
        case WIFI_CMD_FORGET:
            update_profiles(&cmd);
            ESP_LOGI(TAG, "after profile update, minimum free stack: %u bytes",
                     (unsigned)uxTaskGetStackHighWaterMark(NULL));
            break;
        case WIFI_CMD_CONNECT:
            s_attempted = 0;
            s_retry_attempt = 0;
            stop_retry_timer();
            start_connect_attempt(cmd.ssid, cmd.password, true);
            break;
        case WIFI_CMD_AUTOCONNECT:
            s_retry_attempt = 0;
            start_connect_attempt(cmd.ssid, cmd.password, false);
            break;
        case WIFI_CMD_RETRY:
            retry_saved_network();
            break;
        case WIFI_CMD_DISCONNECT:
            do_user_disconnect(cmd.ssid);
            break;
        default:
            break;
        }
    }
}

esp_err_t wifi_manager_init(void)
{
    /* BLE and the reminder listener can request initialization concurrently. */
    int expected = WIFI_INIT_IDLE;
    if (atomic_compare_exchange_strong(&s_init_state, &expected, WIFI_INIT_RUNNING)) {
        if (xTaskCreate(wifi_manager_task, "wifi_manager", WIFI_MANAGER_TASK_STACK,
                        NULL, 4, NULL) != pdPASS) {
            atomic_store(&s_init_state, WIFI_INIT_IDLE);
            return ESP_ERR_NO_MEM;
        }
    }
    TickType_t start = xTaskGetTickCount();
    while (atomic_load(&s_init_state) == WIFI_INIT_RUNNING) {
        if (xTaskGetTickCount() - start >= pdMS_TO_TICKS(15000)) return ESP_ERR_TIMEOUT;
        vTaskDelay(1);
    }
    int state = atomic_load(&s_init_state);
    if (state == WIFI_INIT_READY) return ESP_OK;
    return state == WIFI_INIT_FAILED ? s_init_error : ESP_ERR_NO_MEM;
}

static __attribute__((noinline)) esp_err_t initialize_wifi(void)
{
    s_lock = xSemaphoreCreateMutex();
    s_scan_done = xSemaphoreCreateBinary();
    s_cmd_queue = xQueueCreate(4, sizeof(wifi_cmd_t));
    if (!s_lock || !s_scan_done || !s_cmd_queue) {
        return ESP_ERR_NO_MEM;
    }

    const esp_timer_create_args_t timer_args = {
        .callback = connect_timeout_cb,
        .name = "wifi_conn_to",
    };
    esp_err_t err = esp_timer_create(&timer_args, &s_connect_timer);
    if (err != ESP_OK) {
        return err;
    }

    const esp_timer_create_args_t retry_args = {
        .callback = retry_timer_cb,
        .name = "wifi_retry",
    };
    err = esp_timer_create(&retry_args, &s_retry_timer);
    if (err != ESP_OK) {
        return err;
    }

    err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "nvs needs erase: %s", esp_err_to_name(err));
        err = nvs_flash_erase();
        if (err == ESP_OK) {
            err = nvs_flash_init();
        }
    }
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "nvs_flash_init failed: %s", esp_err_to_name(err));
        return err;
    }

    err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "esp_netif_init failed: %s", esp_err_to_name(err));
        return err;
    }

    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "event loop create failed: %s", esp_err_to_name(err));
        return err;
    }

    s_sta_netif = esp_netif_create_default_wifi_sta();
    if (!s_sta_netif) {
        ESP_LOGE(TAG, "create default wifi sta failed");
        return ESP_FAIL;
    }

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    err = esp_wifi_init(&init_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_init failed: %s", esp_err_to_name(err));
        return err;
    }

    err = esp_wifi_set_storage(WIFI_STORAGE_FLASH);
    if (err != ESP_OK) return err;

    err = esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL);
    if (err != ESP_OK) {
        return err;
    }
    err = esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL);
    if (err != ESP_OK) {
        return err;
    }

    err = esp_wifi_set_mode(WIFI_MODE_STA);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "set_mode failed: %s", esp_err_to_name(err));
        return err;
    }

    err = load_profiles();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "cannot load network profiles: %s", esp_err_to_name(err));
        return err;
    }
    err = esp_wifi_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_start failed: %s", esp_err_to_name(err));
        return err;
    }

    /* Default to modem power-save to extend battery. The radio is switched to
     * WIFI_PS_NONE (low latency, ~10x faster) only while a WiFi OTA is running. */
    (void)esp_wifi_set_ps(WIFI_PS_MIN_MODEM);

    if (s_profiles.count) {
        wifi_cmd_t cmd = {.type = WIFI_CMD_AUTOCONNECT};
        strlcpy(cmd.ssid, s_profiles.entries[0].ssid, sizeof(cmd.ssid));
        strlcpy(cmd.password, s_profiles.entries[0].password, sizeof(cmd.password));
        if (xQueueSend(s_cmd_queue, &cmd, 0) != pdTRUE) return ESP_ERR_INVALID_STATE;
    }
    return ESP_OK;
}

bool wifi_manager_ready(void)
{
    return atomic_load(&s_init_state) == WIFI_INIT_READY;
}

esp_err_t wifi_manager_set_low_latency(bool enable)
{
    return esp_wifi_set_ps(enable ? WIFI_PS_NONE : WIFI_PS_MIN_MODEM);
}

esp_err_t wifi_manager_scan(wifi_scan_entry_t *out, size_t max, size_t *count)
{
    if (!out || !count) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!wifi_manager_ready()) {
        return ESP_ERR_INVALID_STATE;
    }

    /* Drop a stale completion left by a previous timed-out scan so the next
       take cannot return an old result set. */
    (void)xSemaphoreTake(s_scan_done, 0);

    wifi_cmd_t cmd = {0};
    cmd.type = WIFI_CMD_SCAN;
    if (xQueueSend(s_cmd_queue, &cmd, 0) != pdTRUE) {
        return ESP_ERR_INVALID_STATE;
    }
    if (xSemaphoreTake(s_scan_done, pdMS_TO_TICKS(20000)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    esp_err_t err;
    lock_state();
    err = s_scan_err;
    if (err == ESP_OK) {
        size_t n = s_scan_count < max ? s_scan_count : max;
        memcpy(out, s_scan_results, n * sizeof(wifi_scan_entry_t));
        *count = n;
    } else {
        *count = 0;
    }
    unlock_state();
    return err;
}

esp_err_t wifi_manager_connect(const char *ssid, const char *password)
{
    if (!ssid || ssid[0] == '\0' || strlen(ssid) > 32) {
        return ESP_ERR_INVALID_ARG;
    }
    if (password && strlen(password) > 64) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!wifi_manager_ready()) {
        return ESP_ERR_INVALID_STATE;
    }

    wifi_cmd_t cmd = {0};
    cmd.type = WIFI_CMD_CONNECT;
    strlcpy(cmd.ssid, ssid, sizeof(cmd.ssid));
    strlcpy(cmd.password, password ? password : "", sizeof(cmd.password));
    if (xQueueSend(s_cmd_queue, &cmd, 0) != pdTRUE) {
        return ESP_ERR_INVALID_STATE;
    }
    return ESP_OK;
}

size_t wifi_manager_saved(char (*names)[33], size_t capacity)
{
    if (!wifi_manager_ready()) return 0;
    lock_state();
    size_t n = s_profiles.count < capacity ? s_profiles.count : capacity;
    for (size_t i = 0; i < n; ++i) strlcpy(names[i], s_profiles.entries[i].ssid, 33);
    unlock_state();
    return n;
}

esp_err_t wifi_manager_saved_action(const char *ssid, bool forget)
{
    if (!ssid || !ssid[0] || strlen(ssid) > 32) return ESP_ERR_INVALID_ARG;
    if (!wifi_manager_ready()) return ESP_ERR_INVALID_STATE;
    wifi_cmd_t cmd = {.type = forget ? WIFI_CMD_FORGET : WIFI_CMD_CONNECT};
    lock_state();
    int index = wifi_profiles_find(&s_profiles, ssid);
    if (index >= 0 && !forget)
        strlcpy(cmd.password, s_profiles.entries[index].password, sizeof(cmd.password));
    unlock_state();
    if (index < 0) return ESP_ERR_NOT_FOUND;
    strlcpy(cmd.ssid, ssid, sizeof(cmd.ssid));
    return xQueueSend(s_cmd_queue, &cmd, 0) == pdTRUE ? ESP_OK : ESP_ERR_INVALID_STATE;
}

esp_err_t wifi_manager_disconnect(void)
{
    char ssid[33];
    lock_state();
    strlcpy(ssid, s_state.ssid, sizeof(ssid));
    unlock_state();

    if (!wifi_manager_ready()) {
        return ESP_ERR_INVALID_STATE;
    }

    wifi_cmd_t cmd = {0};
    cmd.type = WIFI_CMD_DISCONNECT;
    strlcpy(cmd.ssid, ssid, sizeof(cmd.ssid));
    if (xQueueSend(s_cmd_queue, &cmd, 0) != pdTRUE) {
        return ESP_ERR_INVALID_STATE;
    }
    return ESP_OK;
}

void wifi_manager_get_status(wifi_manager_status_t *out)
{
    if (!out) {
        return;
    }
    memset(out, 0, sizeof(*out));
    if (!wifi_manager_ready()) return;
    lock_state();
    out->connected = s_state.connected;
    out->connecting = s_state.connecting;
    out->rssi = s_state.rssi;
    strlcpy(out->ssid, s_state.ssid, sizeof(out->ssid));
    strlcpy(out->ip, s_state.ip, sizeof(out->ip));
    unlock_state();
}

void wifi_manager_set_event_callback(wifi_manager_event_cb_t cb)
{
    s_event_cb = cb;
}
