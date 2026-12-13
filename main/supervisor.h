#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Decides whether the boiler is being managed, and recovers the connection when
// it isn't.
//
// The boiler is "managed" while the MQTT broker is answering our probes (see
// mqtt_probe()). When it stops answering, for whatever reason, our information is
// stale and the boiler is paused. It also starts up paused.

// Start supervising. Call before connecting to WiFi.
void supervisor_start(void);

// Hand over control of the STA connection. Call after esp_wifi_start().
void supervisor_sta_started(void);

// The STA is about to be shut down to run the captive portal. On return, the
// supervisor is no longer using WiFi.
void supervisor_stop_sta(void);

// The captive portal is running because the configured network was unreachable
void supervisor_portal_started(void);

// The broker answered a probe
void supervisor_probe_ack(void);

// The MQTT connection was made or lost
void supervisor_mqtt_connected(bool connected);

// True while the boiler is paused because it isn't being managed
bool supervisor_is_fault(void);

#ifdef __cplusplus
}
#endif
