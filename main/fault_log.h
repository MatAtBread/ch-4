#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// A short history of faults, kept in RTC RAM. It survives deep sleep, software
// restarts, crashes and watchdog resets, but not loss of mains power.

typedef enum {
    FAULT_NO_WIFI = 1,      // Not associated with the AP
    FAULT_NO_IP,            // Associated, but no IP address
    FAULT_MQTT_DISCONNECTED,// Network is up, but there's no MQTT connection
    FAULT_MQTT_NO_REPLY,    // MQTT appears connected, but the broker isn't answering
    FAULT_RESET,            // The device reset unexpectedly (crash, watchdog, brownout)
} fault_kind_t;

typedef struct {
    int64_t start_s;        // See fault_log_now_s()
    int64_t end_s;          // 0 while the fault is still active
    uint8_t kind;           // fault_kind_t
    uint8_t wifi_reason;    // Last WiFi disconnect reason (wifi_err_reason_t), 0 if none
    int8_t  wifi_rssi;      // RSSI at that disconnect
    uint8_t reset_reason;   // esp_reset_reason_t, for FAULT_RESET
    uint16_t radio_restarts;
    uint16_t power_downs;
} fault_entry_t;

#define FAULT_LOG_SIZE 10

// Validate the log (or clear it after a power cut), and record any abnormal reset.
void fault_log_init(void);

// Seconds since mains power was applied. Unlike esp_timer_get_time(), this
// carries on through restarts and deep sleep.
int64_t fault_log_now_s(void);

// Start a fault, unless one is already open (including from before a restart)
void fault_log_open(fault_kind_t kind, uint8_t wifi_reason, int8_t wifi_rssi);

// End the open fault, if any
void fault_log_close(void);

// Count recovery actions against the open fault
void fault_log_radio_restart(void);
void fault_log_power_down(void);

// The number of power-downs already tried for the open fault, or 0
int fault_log_power_downs(void);

// Copy entries, most recent first. Returns the number copied.
int fault_log_read(fault_entry_t *out, int max);

#ifdef __cplusplus
}
#endif
