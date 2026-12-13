#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

// Set up GPIO pins 17, 18, 19, 20. The boiler starts paused by a fault, until
// relays_set_fault(false) is called.
void relays_init(void);

// True if mode is one of "on", "clock" or "off"
bool relays_mode_valid(const char *mode);

// Apply the requested state to the relays. The boiler is paused if either pause
// is set here, or there is a fault.
void relays_apply(const char *mode, bool pause);

// Pause the boiler because of a fault, without changing the requested state
void relays_set_fault(bool fault);

// Pause the boiler and latch all the relays, so they keep their state through
// deep sleep and the following restart. Undone by relays_init().
void relays_hold(void);

#ifdef __cplusplus
}
#endif
