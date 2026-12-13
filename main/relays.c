#include "relays.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include <strings.h>

extern const char *TAG;

#define RELAY_ONOFF       20
#define RELAY_CLOCKBYPASS 18
#define RELAY_PAUSE       19
#define RELAY_UNUSED      17

// The only writer of RELAY_PAUSE is update_pause(), so that a command can't
// override a fault, nor the end of a fault override a requested pause.
static portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
static bool requested_pause = true;
static bool fault_pause = true;

static void update_pause(void) {
    gpio_set_level(RELAY_PAUSE, requested_pause || fault_pause); // low == closed (not paused)
}

void relays_init(void) {
    for (int i=RELAY_UNUSED; i<=RELAY_ONOFF; i++) {
        gpio_reset_pin(i);
        gpio_set_level(i, 1); // Before enabling the output, so the relay doesn't blip
        gpio_set_direction(i, GPIO_MODE_OUTPUT);
        gpio_hold_dis(i);     // In case we were latched by relays_hold() before restarting
    }
}

bool relays_mode_valid(const char *mode) {
    return mode && (strcasecmp(mode, "on") == 0 || strcasecmp(mode, "clock") == 0 || strcasecmp(mode, "off") == 0);
}

void relays_apply(const char *mode, bool pause) {
    // Anything unrecognised is treated as "off"
    int bypass = 0;
    int onoff = 0;
    if (!relays_mode_valid(mode)) {
        ESP_LOGW(TAG, "Unknown mode '%s', turning off", mode ? mode : "");
    } else if (strcasecmp(mode, "on") == 0) {
        bypass = 1;
        onoff = 1;
    } else if (strcasecmp(mode, "clock") == 0) {
        onoff = 1;
    }

    portENTER_CRITICAL(&lock);
    gpio_set_level(RELAY_CLOCKBYPASS, bypass); // high == closed
    gpio_set_level(RELAY_ONOFF, !onoff); // low == closed
    requested_pause = pause;
    update_pause();
    bool fault = fault_pause;
    portEXIT_CRITICAL(&lock);

    ESP_LOGI(TAG, "Mode %s: bypass[%d]=%d, on/off[%d]=%d, pause[%d]=%d, fault=%d", mode ? mode : "?", RELAY_CLOCKBYPASS, bypass, RELAY_ONOFF, onoff, RELAY_PAUSE, pause, fault);

    // Relay 4 is currently unused
    gpio_set_level(RELAY_UNUSED, !0);
}

void relays_set_fault(bool fault) {
    portENTER_CRITICAL(&lock);
    fault_pause = fault;
    update_pause();
    portEXIT_CRITICAL(&lock);
}

void relays_hold(void) {
    relays_set_fault(true);
    for (int i=RELAY_UNUSED; i<=RELAY_ONOFF; i++) {
        gpio_hold_en(i);
    }
}
