#pragma once

#include <stdbool.h>
#include "esp_err.h"
#include "driver/i2c_master.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool present;
    bool charging;
    bool full;
    int percent;
    int millivolts;
} battery_state_t;

esp_err_t battery_init(i2c_master_bus_handle_t bus);
void battery_read(battery_state_t *out);
esp_err_t battery_power_off(void);
bool battery_available(void);

#ifdef __cplusplus
}
#endif
