/*
 * fault_log.c – recent faults, kept in RTC RAM
 */

#include "fault_log.h"

#include <stddef.h>
#include <string.h>
#include <sys/time.h>

#include "freertos/FreeRTOS.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_rom_crc.h"
#include "esp_system.h"

extern const char *TAG;

typedef struct {
    uint32_t size;          // Detects a layout change after a firmware update
    uint32_t count;
    uint32_t next;
    fault_entry_t entries[FAULT_LOG_SIZE];
    uint32_t crc;           // Must be last
} fault_log_t;

static RTC_NOINIT_ATTR fault_log_t rtc_log;
static portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;

static uint32_t log_crc(void) {
    return esp_rom_crc32_le(0, (const uint8_t *)&rtc_log, offsetof(fault_log_t, crc));
}

static fault_entry_t *add_entry(void) {
    fault_entry_t *e = &rtc_log.entries[rtc_log.next];
    memset(e, 0, sizeof(*e));
    rtc_log.next = (rtc_log.next + 1) % FAULT_LOG_SIZE;
    if (rtc_log.count < FAULT_LOG_SIZE) rtc_log.count++;
    return e;
}

// i = 0 is the most recent
static fault_entry_t *get_entry(int i) {
    return &rtc_log.entries[(rtc_log.next + FAULT_LOG_SIZE - 1 - i) % FAULT_LOG_SIZE];
}

// A reset can be logged while a communications fault is open, so look past those
static fault_entry_t *open_entry(void) {
    for (int i = 0; i < (int)rtc_log.count; i++) {
        fault_entry_t *e = get_entry(i);
        if (e->kind != FAULT_RESET) return e->end_s == 0 ? e : NULL;
    }
    return NULL;
}

int64_t fault_log_now_s(void) {
    // Nothing sets the clock, so this is simply the RTC timer
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return tv.tv_sec;
}

static bool is_abnormal(esp_reset_reason_t reason) {
    switch (reason) {
        case ESP_RST_PANIC:
        case ESP_RST_INT_WDT:
        case ESP_RST_TASK_WDT:
        case ESP_RST_WDT:
        case ESP_RST_BROWNOUT:
        case ESP_RST_PWR_GLITCH:
        case ESP_RST_CPU_LOCKUP:
            return true;
        default:
            return false;
    }
}

void fault_log_init(void) {
    esp_reset_reason_t reason = esp_reset_reason();
    bool valid = rtc_log.size == sizeof(rtc_log) && rtc_log.count <= FAULT_LOG_SIZE &&
                 rtc_log.next < FAULT_LOG_SIZE && rtc_log.crc == log_crc();

    if (!valid || reason == ESP_RST_POWERON) {
        memset(&rtc_log, 0, sizeof(rtc_log));
        rtc_log.size = sizeof(rtc_log);
    }
    if (is_abnormal(reason)) {
        ESP_LOGW(TAG, "Abnormal reset, reason %d", reason);
        fault_entry_t *e = add_entry();
        e->kind = FAULT_RESET;
        e->reset_reason = reason;
        e->start_s = e->end_s = fault_log_now_s();
    }
    rtc_log.crc = log_crc();
}

void fault_log_open(fault_kind_t kind, wifi_error_t wifi_first, wifi_error_t wifi_last) {
    int64_t now = fault_log_now_s();
    portENTER_CRITICAL(&lock);
    if (!open_entry()) {
        fault_entry_t *e = add_entry();
        e->kind = kind;
        e->start_s = now;
        e->wifi_first = wifi_first;
        e->wifi_last = wifi_last;
        rtc_log.crc = log_crc();
    }
    portEXIT_CRITICAL(&lock);
}

void fault_log_close(void) {
    int64_t now = fault_log_now_s();
    portENTER_CRITICAL(&lock);
    fault_entry_t *e = open_entry();
    if (e) {
        e->end_s = now > 0 ? now : 1;
        rtc_log.crc = log_crc();
    }
    portEXIT_CRITICAL(&lock);
}

void fault_log_radio_restart(void) {
    portENTER_CRITICAL(&lock);
    fault_entry_t *e = open_entry();
    if (e) {
        e->radio_restarts++;
        rtc_log.crc = log_crc();
    }
    portEXIT_CRITICAL(&lock);
}

void fault_log_power_down(void) {
    portENTER_CRITICAL(&lock);
    fault_entry_t *e = open_entry();
    if (e) {
        e->power_downs++;
        rtc_log.crc = log_crc();
    }
    portEXIT_CRITICAL(&lock);
}

int fault_log_power_downs(void) {
    portENTER_CRITICAL(&lock);
    fault_entry_t *e = open_entry();
    int n = e ? e->power_downs : 0;
    portEXIT_CRITICAL(&lock);
    return n;
}

int fault_log_read(fault_entry_t *out, int max) {
    portENTER_CRITICAL(&lock);
    int n = (int)rtc_log.count < max ? (int)rtc_log.count : max;
    for (int i = 0; i < n; i++) out[i] = *get_entry(i);
    portEXIT_CRITICAL(&lock);
    return n;
}
