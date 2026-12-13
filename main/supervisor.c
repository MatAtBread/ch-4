/*
 * supervisor.c – connection health, fail-safe and recovery
 *
 * supervisor_task owns every recovery decision, and is watched by the task
 * watchdog. Probing the broker can block for many seconds while the network is
 * failing, so that happens in probe_task and can't delay the fail-safe.
 */

#include "supervisor.h"
#include "fault_log.h"
#include "mqtt.h"
#include "ota_http.h"
#include "relays.h"

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_sleep.h"
#include "esp_task_wdt.h"
#include "esp_timer.h"
#include "esp_wifi.h"

extern const char *TAG;

#define SECONDS(n) ((n) * 1000000LL)
#define MINUTES(n) SECONDS((n) * 60)

// With every TRV closed, the boiler goes into an error state within a minute or
// two, so the fail-safe has to act sooner than that.
#define PROBE_INTERVAL_MS       (10 * 1000)
#define UNMANAGED_TIMEOUT_US    SECONDS(45)
// After reconnecting, wait for any commands queued while we were away to be applied
#define ACKS_TO_RESUME          2
#define RESUME_SETTLE_US        SECONDS(10)

#define WIFI_RETRY_MIN_US       SECONDS(1)
#define WIFI_RETRY_MAX_US       SECONDS(5) // Short, to ride out a brief dropout without pausing
#define WIFI_ATTEMPT_TIMEOUT_US SECONDS(30)

#define RADIO_RESTART_FIRST_US  MINUTES(2)
#define RADIO_RESTART_REPEAT_US MINUTES(5)
#define POWER_DOWN_US           SECONDS(10)
#define PORTAL_CLIENT_QUIET_US  MINUTES(5)
#define WATCHDOG_TIMEOUT_MS     (30 * 1000)

typedef enum { PHASE_IDLE, PHASE_STA, PHASE_PORTAL } phase_t;
typedef enum { STA_DOWN, STA_CONNECTING, STA_NO_IP, STA_UP } sta_state_t;

// Held while using the WiFi driver, so the STA isn't shut down underneath us
static SemaphoreHandle_t wifi_mutex;

// Protects everything below. Shared by supervisor_task, the event loop and the MQTT task.
static portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
static phase_t phase = PHASE_IDLE;
static sta_state_t sta_state = STA_DOWN;
static int64_t sta_state_since_us;
static int64_t next_connect_us;
static int64_t retry_delay_us = WIFI_RETRY_MIN_US;
static wifi_error_t first_error;   // Both since the broker last answered
static wifi_error_t last_error;
static bool mqtt_up;
static int64_t mqtt_up_since_us;
static int64_t last_ack_us;
static int ack_count;
static bool fault = true;
static int64_t unmanaged_since_us; // Valid while fault is set
static int64_t portal_since_us;
static int64_t last_portal_client_us;

// Used only by supervisor_task
static int64_t next_radio_restart_us = RADIO_RESTART_FIRST_US; // Time since unmanaged_since_us

/* ── Events ─────────────────────────────────────────────────────────────── */

// Call with the lock held
static void set_sta_state(sta_state_t state, int64_t now) {
    sta_state = state;
    sta_state_since_us = now;
}

static void wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data) {
    int64_t now = esp_timer_get_time();

    if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        portENTER_CRITICAL(&lock);
        set_sta_state(STA_UP, now);
        retry_delay_us = WIFI_RETRY_MIN_US;
        portEXIT_CRITICAL(&lock);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_LOST_IP) {
        ESP_LOGW(TAG, "Lost IP address");
        portENTER_CRITICAL(&lock);
        if (sta_state == STA_UP) set_sta_state(STA_NO_IP, now);
        portEXIT_CRITICAL(&lock);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_CONNECTED) {
        portENTER_CRITICAL(&lock);
        set_sta_state(STA_NO_IP, now);
        portEXIT_CRITICAL(&lock);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *e = (wifi_event_sta_disconnected_t *)data;
        ESP_LOGW(TAG, "WiFi disconnected, reason %d, RSSI %d", e->reason, e->rssi);
        portENTER_CRITICAL(&lock);
        set_sta_state(STA_DOWN, now);
        next_connect_us = now + retry_delay_us;
        retry_delay_us *= 2;
        if (retry_delay_us > WIFI_RETRY_MAX_US) retry_delay_us = WIFI_RETRY_MAX_US;
        // ASSOC_LEAVE is our own doing, and would hide the real reason
        if (e->reason != WIFI_REASON_ASSOC_LEAVE) {
            last_error = (wifi_error_t){ .reason = e->reason, .rssi = e->rssi };
            if (!first_error.rssi) first_error = last_error;
        }
        portEXIT_CRITICAL(&lock);
    }
}

void supervisor_probe_ack(void) {
    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&lock);
    last_ack_us = now;
    ack_count++;
    first_error = last_error = (wifi_error_t){0};
    portEXIT_CRITICAL(&lock);
}

void supervisor_mqtt_connected(bool connected) {
    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&lock);
    mqtt_up = connected;
    mqtt_up_since_us = now;
    ack_count = 0;
    portEXIT_CRITICAL(&lock);
}

bool supervisor_is_fault(void) {
    portENTER_CRITICAL(&lock);
    bool f = fault;
    portEXIT_CRITICAL(&lock);
    return f;
}

/* ── Fail-safe ──────────────────────────────────────────────────────────── */

static void check_managed(void) {
    portENTER_CRITICAL(&lock);
    // Read the time inside the lock, so that last_ack_us can't be later than it
    int64_t now = esp_timer_get_time();
    bool stale = now - last_ack_us >= UNMANAGED_TIMEOUT_US;
    if (stale) ack_count = 0;
    bool start = stale && !fault;
    bool end = fault && mqtt_up && ack_count >= ACKS_TO_RESUME && now - mqtt_up_since_us >= RESUME_SETTLE_US;
    if (start) {
        fault = true;
        unmanaged_since_us = last_ack_us;
    }
    if (end) fault = false;
    // At boot we're already paused, but it's only worth logging if it goes on too
    // long. Don't use stale, as an unstable connection can still answer some probes.
    bool log = fault && now - unmanaged_since_us >= UNMANAGED_TIMEOUT_US;
    fault_kind_t kind = phase == PHASE_PORTAL || sta_state == STA_DOWN || sta_state == STA_CONNECTING ? FAULT_NO_WIFI
                      : sta_state == STA_NO_IP ? FAULT_NO_IP
                      : !mqtt_up ? FAULT_MQTT_DISCONNECTED
                      : FAULT_MQTT_NO_REPLY;
    wifi_error_t first = first_error;
    wifi_error_t last = kind == FAULT_NO_WIFI ? last_error : (wifi_error_t){0};
    portEXIT_CRITICAL(&lock);

    if (start) {
        relays_set_fault(true);
        ESP_LOGE(TAG, "The MQTT broker isn't answering (fault %d): boiler paused", kind);
    }
    // No effect if it's already logged
    if (log) fault_log_open(kind, first, last);
    if (end) {
        fault_log_close();
        relays_set_fault(false);
        next_radio_restart_us = RADIO_RESTART_FIRST_US;
        ESP_LOGI(TAG, "The MQTT broker is answering: boiler under normal control");
    }
}

/* ── Recovery ───────────────────────────────────────────────────────────── */

// Call the rest of this section with wifi_mutex held

static void keep_wifi_connected(void) {
    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&lock);
    bool connect = sta_state == STA_DOWN && now >= next_connect_us;
    bool give_up = (sta_state == STA_CONNECTING || sta_state == STA_NO_IP) &&
                   now - sta_state_since_us >= WIFI_ATTEMPT_TIMEOUT_US;
    if (connect) set_sta_state(STA_CONNECTING, now);
    if (give_up) {
        // Don't rely on an event to prompt the next attempt
        set_sta_state(STA_DOWN, now);
        next_connect_us = now + WIFI_RETRY_MIN_US;
    }
    portEXIT_CRITICAL(&lock);

    if (give_up) {
        ESP_LOGW(TAG, "WiFi connection attempt timed out");
        esp_wifi_disconnect();
    }
    if (connect) {
        ESP_LOGI(TAG, "Connecting to WiFi");
        esp_err_t err = esp_wifi_connect();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_wifi_connect: %s", esp_err_to_name(err));
            if (err == ESP_ERR_WIFI_NOT_STARTED) esp_wifi_start();
            portENTER_CRITICAL(&lock);
            set_sta_state(STA_DOWN, now);
            next_connect_us = now + WIFI_RETRY_MAX_US;
            portEXIT_CRITICAL(&lock);
        }
    }
}

static void restart_radio(void) {
    ESP_LOGW(TAG, "Restarting the WiFi radio");
    fault_log_radio_restart();
    esp_wifi_stop();
    esp_err_t err = esp_wifi_start(); // If this fails, keep_wifi_connected() tries again
    if (err != ESP_OK) ESP_LOGE(TAG, "esp_wifi_start: %s", esp_err_to_name(err));

    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&lock);
    set_sta_state(STA_DOWN, now);
    next_connect_us = now + WIFI_RETRY_MIN_US;
    retry_delay_us = WIFI_RETRY_MIN_US;
    portEXIT_CRITICAL(&lock);
}

// The last resort, and the closest we can get to switching off at the mains
static void power_down(void) {
    ESP_LOGE(TAG, "Unable to recover: powering down for %llds", POWER_DOWN_US / 1000000);
    fault_log_power_down();
    relays_hold();
    esp_sleep_enable_timer_wakeup(POWER_DOWN_US);
    esp_wifi_stop(); // If this hangs, the watchdog restarts us instead
    esp_deep_sleep_start();
}

// Each power-down that doesn't help makes the next one less urgent
static int64_t power_down_interval(void) {
    static const int64_t intervals[] = { MINUTES(5), MINUTES(10), MINUTES(20), MINUTES(30) };
    int n = fault_log_power_downs();
    int last = sizeof(intervals) / sizeof(intervals[0]) - 1;
    return intervals[n < last ? n : last];
}

static void recover_sta(void) {
    keep_wifi_connected();
    if (ota_in_progress()) return;

    portENTER_CRITICAL(&lock);
    int64_t unmanaged = fault ? esp_timer_get_time() - unmanaged_since_us : 0;
    portEXIT_CRITICAL(&lock);

    // Until WiFi first connects, app_main falls back to the captive portal instead
    if (mqtt_is_started() && unmanaged >= power_down_interval()) {
        power_down();
    } else if (unmanaged >= next_radio_restart_us) {
        next_radio_restart_us = unmanaged + RADIO_RESTART_REPEAT_US;
        restart_radio();
    }
}

static void recover_portal(void) {
    int64_t now = esp_timer_get_time();
    wifi_sta_list_t clients;
    if (esp_wifi_ap_get_sta_list(&clients) == ESP_OK && clients.num > 0) last_portal_client_us = now;

    // Always leave the portal up long enough for someone to use it
    int64_t interval = power_down_interval();
    if (interval < MINUTES(10)) interval = MINUTES(10);

    bool in_use = last_portal_client_us && now - last_portal_client_us < PORTAL_CLIENT_QUIET_US;
    if (now - portal_since_us >= interval && !in_use && !ota_in_progress()) power_down();
}

/* ── Tasks ──────────────────────────────────────────────────────────────── */

static void supervisor_task(void *arg) {
    ESP_ERROR_CHECK(esp_task_wdt_add(NULL));
    while (1) {
        esp_task_wdt_reset();
        check_managed();

        // Don't wait: the fail-safe check must keep running
        if (xSemaphoreTake(wifi_mutex, 0) == pdTRUE) {
            if (phase == PHASE_STA) recover_sta();
            else if (phase == PHASE_PORTAL) recover_portal();
            xSemaphoreGive(wifi_mutex);
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

static void probe_task(void *arg) {
    while (1) {
        vTaskDelay(pdMS_TO_TICKS(PROBE_INTERVAL_MS));
        mqtt_probe();
    }
}

void supervisor_start(void) {
    wifi_mutex = xSemaphoreCreateMutex();
    last_ack_us = unmanaged_since_us = esp_timer_get_time();

    // By default the watchdog only logs a warning. Make it restart us.
    const esp_task_wdt_config_t wdt = {
        .timeout_ms = WATCHDOG_TIMEOUT_MS,
        .idle_core_mask = 1,
        .trigger_panic = true,
    };
    ESP_ERROR_CHECK(esp_task_wdt_reconfigure(&wdt));

    // Higher priority than the web server, MQTT and OTA, so they can't hold it up
    configASSERT(xTaskCreate(supervisor_task, "supervisor", 4096, NULL, 10, NULL) == pdPASS);
    configASSERT(xTaskCreate(probe_task, "mqtt_probe", 3072, NULL, 5, NULL) == pdPASS);
}

static void set_phase(phase_t p) {
    xSemaphoreTake(wifi_mutex, portMAX_DELAY);
    portENTER_CRITICAL(&lock);
    phase = p;
    portEXIT_CRITICAL(&lock);
    xSemaphoreGive(wifi_mutex);
}

static esp_event_handler_instance_t wifi_handler;
static esp_event_handler_instance_t ip_handler;

void supervisor_sta_started(void) {
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event, NULL, &wifi_handler));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, ESP_EVENT_ANY_ID, wifi_event, NULL, &ip_handler));
    set_phase(PHASE_STA);
}

void supervisor_stop_sta(void) {
    set_phase(PHASE_IDLE);
    esp_event_handler_instance_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_handler);
    esp_event_handler_instance_unregister(IP_EVENT, ESP_EVENT_ANY_ID, ip_handler);
    portENTER_CRITICAL(&lock);
    sta_state = STA_DOWN;
    portEXIT_CRITICAL(&lock);
}

void supervisor_portal_started(void) {
    portal_since_us = esp_timer_get_time();
    set_phase(PHASE_PORTAL);
}
