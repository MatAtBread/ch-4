#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

// Launch an OTA update against a predetermined server
void start_http_ota(void);

// True while an update is being downloaded
bool ota_in_progress(void);

#ifdef __cplusplus
}
#endif
