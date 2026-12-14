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
    bool vbus_in;
    int percent;
    int millivolts;
    int vbus_mv;
    int sys_mv;
    int temp_c10;      /* battery temperature * 10, -32768 if unavailable */
    int charge_state;  /* 0 tri, 1 pre, 2 CC, 3 CV, 4 done, 5 not charging */
} battery_state_t;

esp_err_t battery_init(i2c_master_bus_handle_t bus);
void battery_read(battery_state_t *out);
esp_err_t battery_power_off(void);
bool battery_available(void);

#ifdef __cplusplus
}
#endif
