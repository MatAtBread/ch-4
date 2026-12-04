#pragma once

#ifdef __cplusplus
extern "C" {
#endif

// Start the fallback configuration web server
void web_config_start(void);

// Start the captive portal AP and configuration web server.
// sta_ssid: the configured network that couldn't be reached (or NULL); the portal
// restarts the device when it becomes visible again.
void captive_portal_start(const char *sta_ssid);

#ifdef __cplusplus
}
#endif
