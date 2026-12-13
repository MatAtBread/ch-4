/*
 * main.c – CH-4 four-channel mains relay controller
 */

#include <stdio.h>
#include <stdbool.h>
#include <string.h>
#include <ctype.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"

#include "nvs_flash.h"
#include "nvs.h"
#include "esp_log.h"
#include "driver/gpio.h"
#include "sdkconfig.h"

#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_mac.h"

#include "board.h"
#include "config.h"
#include "fault_log.h"
#include "ota_http.h"
#include "relays.h"
#include "supervisor.h"
#include "mqtt.h"
#include "web.h"

#ifdef CONFIG_BLINK_LED_STRIP
#include "led_strip.h"
#endif

const char *TAG = "CH-4";

/* ── LED ────────────────────────────────────────────────────────────────── */
#define BLINK_GPIO CONFIG_BLINK_GPIO

static void blink_led(int state) {
    gpio_set_level(BLINK_GPIO, !state);
}
static void configure_led(void) {
    gpio_reset_pin(BLINK_GPIO);
    gpio_set_direction(BLINK_GPIO, GPIO_MODE_OUTPUT);
}

static volatile bool portal_active = false;

/* LED status:
 *   Updating    rapid, slightly uneven blinking
 *   Portal      rapid, even blinking
 *   Fault       double blink every second (boiler paused, trying to connect)
 *   Normal      one blink every 5 seconds
 */
static void led_task(void *arg) {
    while (1) {
        bool updating = ota_in_progress();
        bool fault = !updating && !portal_active && supervisor_is_fault();
        for (int i = 0; i < (fault ? 2 : 1); i++) {
            if (i) vTaskDelay(pdMS_TO_TICKS(125));
            blink_led(1);
            vTaskDelay(pdMS_TO_TICKS(125));
            blink_led(0);
        }
        vTaskDelay(pdMS_TO_TICKS(updating ? 175 : portal_active ? 125 : fault ? 1000 : 5000));
    }
}

/* ── NVS ─────────────────────────────────────────────────────────────────── */
static void nvs_init(void) {
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS partition truncated – erasing and reinitialising");
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);
}

/* ── WiFi STA ───────────────────────────────────────────────────────────── */
static EventGroupHandle_t wifi_event_group;
#define WIFI_CONNECTED_BIT BIT0

// At boot, keep trying for 5 minutes before falling back to the captive portal.
// After that, the supervisor keeps us connected.
#define WIFI_BOOT_TIMEOUT_MS (5 * 60 * 1000)

static esp_event_handler_instance_t ip_handler_inst;

static void got_ip_handler(void* arg, esp_event_base_t event_base, int32_t event_id, void* event_data) {
    ip_event_got_ip_t* event = (ip_event_got_ip_t*) event_data;
    ESP_LOGI(TAG, "got ip:" IPSTR, IP2STR(&event->ip_info.ip));
    xEventGroupSetBits(wifi_event_group, WIFI_CONNECTED_BIT);
}

static bool connect_sta(ch4_config_t *cfg) {
    wifi_event_group = xEventGroupCreate();

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    esp_netif_t *netif = esp_netif_create_default_wifi_sta();

    char hostname[64];
    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_STA);

    // Lowercase the device name for the hostname fallback
    char lower_dev[32] = {0};
    if (cfg->device_name[0]) {
        for (int i=0; cfg->device_name[i] && i < sizeof(lower_dev)-1; i++) {
            lower_dev[i] = tolower((unsigned char)cfg->device_name[i]);
        }
        snprintf(hostname, sizeof(hostname), "freehouse-%s", lower_dev);
    } else {
        snprintf(hostname, sizeof(hostname), "freehouse-ch4");
    }
    esp_netif_set_hostname(netif, hostname);

    wifi_init_config_t wifi_init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(dev_wifi_init(&wifi_init));

    esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &got_ip_handler, NULL, &ip_handler_inst);

    wifi_config_t wifi_config = {
        .sta = {
            .threshold = { .authmode = WIFI_AUTH_WPA2_PSK }
        },
    };
    strncpy((char*)wifi_config.sta.ssid, cfg->ssid, sizeof(wifi_config.sta.ssid));
    strncpy((char*)wifi_config.sta.password, cfg->wifi_pwd, sizeof(wifi_config.sta.password));

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
    ESP_ERROR_CHECK(esp_wifi_start());

    supervisor_sta_started(); // Makes the connection

    EventBits_t bits = xEventGroupWaitBits(wifi_event_group, WIFI_CONNECTED_BIT,
                                           pdFALSE, pdFALSE, pdMS_TO_TICKS(WIFI_BOOT_TIMEOUT_MS));
    return (bits & WIFI_CONNECTED_BIT) != 0;
}

/* ── Entry point ─────────────────────────────────────────────────────────── */
void app_main(void) {
    ESP_LOGI(TAG, "CH-4 relay controller starting");

    relays_init(); // First, as this is what pauses the boiler
    nvs_init();
    configure_led();
    fault_log_init();
    xTaskCreate(led_task, "led", 2048, NULL, 1, NULL);

    ch4_config_t cfg;
    bool has_config = config_load(&cfg);

    // Always apply loaded (or default) relays state to GPIO immediately on boot. The
    // boiler stays paused until the supervisor finds that we're being managed.
    relays_apply(cfg.mode, cfg.pause);

    if (!has_config) {
        ESP_LOGW(TAG, "Missing configuration, falling back to Captive Portal");
        portal_active = true;

        ESP_ERROR_CHECK(esp_netif_init());
        ESP_ERROR_CHECK(esp_event_loop_create_default());

        captive_portal_start(NULL);

    } else {
        ESP_LOGI(TAG, "Config loaded. Connecting to %s", cfg.ssid);
        supervisor_start();
        if (connect_sta(&cfg)) {
            ESP_LOGI(TAG, "Starting MQTT and background web interface");
            // Start background config so we can still change it without wiping
            web_config_start();
            mqtt_start(cfg.mqtt_url, cfg.device_name[0] ? cfg.device_name : "CH4");
        } else {
            ESP_LOGW(TAG, "STA connection failed, falling back to Captive Portal");
            portal_active = true;
            // Teardown STA and boot soft AP
            supervisor_stop_sta();
            esp_event_handler_instance_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, ip_handler_inst);
            esp_wifi_stop();
            esp_wifi_deinit();

            // Watch for the configured AP returning, and restart to reconnect when it does
            captive_portal_start(cfg.ssid);
            supervisor_portal_started();
        }
    }
}
