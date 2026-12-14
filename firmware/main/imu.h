#pragma once

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    float ax, ay, az;   /* g, low-pass filtered, relative to calibration zero */
    float gx, gy, gz;   /* deg/s, low-pass filtered */
    float temp_c;
    float magnitude;      /* g magnitude (raw filtered) */
    float rel_ax, rel_ay, rel_az;
    float rel_magnitude;  /* g change since calibration */
    bool valid;
} imu_data_t;

esp_err_t imu_init(void);
bool imu_available(void);
void imu_get(imu_data_t *out);
void imu_calibrate(void);

#ifdef __cplusplus
}
#endif
