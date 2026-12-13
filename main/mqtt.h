#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

// Initialise the MQTT client
void mqtt_start(const char *url, const char *device_name);

// True once mqtt_start() has been called
bool mqtt_is_started(void);

// Check that the broker is really there, and that we will receive commands, by
// renewing our subscription. The reply is reported by supervisor_probe_ack(). The
// broker also resends any retained command we missed. May block for several seconds.
void mqtt_probe(void);

// Handle JSON payload containing state variables 
// Used by both MQTT receiver and HTTP Web config processor
void process_state_json(const char *json_payload);

#ifdef __cplusplus
}
#endif
