#include "imu.h"

#include <math.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/i2c_master.h"
#include "esp_log.h"

static const char *TAG = "imu";
static i2c_master_bus_handle_t s_bus;
static i2c_master_dev_handle_t s_dev;

static volatile float s_ax, s_ay, s_az, s_gx, s_gy, s_gz, s_temp;
static volatile float s_zero_ax, s_zero_ay, s_zero_az;
static volatile int s_has_zero;
static volatile bool s_valid;
static volatile float s_sum_x, s_sum_y, s_sum_z;
static volatile int s_cal_count;
static int s_type; /* 1 = QMI8658, 2 = SC7A20 accelerometer */

#define IMU_ADDR 0x6A

static esp_err_t rd(uint8_t reg, uint8_t *buf, size_t len)
{
    return i2c_master_transmit_receive(s_dev, &reg, 1, buf, len, 100);
}

static esp_err_t wr(uint8_t reg, uint8_t val)
{
    uint8_t b[2] = { reg, val };
    return i2c_master_transmit(s_dev, b, 2, 100);
}

static void imu_task(void *arg)
{
    (void)arg;
    while (1) {
        int16_t ax = 0, ay = 0, az = 0, gx = 0, gy = 0, gz = 0, temp = 0;
        bool ok = false;
        float ascale = 8.0f / 32768.0f, gscale = 512.0f / 32768.0f;
        if (s_type == 1) {
            uint8_t b[14];
            if (rd(0x33, b, sizeof(b)) == ESP_OK) {
                ax = (int16_t)((b[3] << 8) | b[2]);
                ay = (int16_t)((b[5] << 8) | b[4]);
                az = (int16_t)((b[7] << 8) | b[6]);
                gx = (int16_t)((b[9] << 8) | b[8]);
                gy = (int16_t)((b[11] << 8) | b[10]);
                gz = (int16_t)((b[13] << 8) | b[12]);
                temp = (int16_t)((b[1] << 8) | b[0]);
                ok = true;
            }
        } else if (s_type == 2) {
            uint8_t b[6];
            if (rd(0x28 | 0x80, b, sizeof(b)) == ESP_OK) {
                /* SC7A20/LIS2DH12: 12-bit left-justified, +-2g => 1 mg/LSB.
                 * Arithmetic shift is required so negative samples stay negative. */
                ax = ((int16_t)((b[1] << 8) | b[0])) / 16;
                ay = ((int16_t)((b[3] << 8) | b[2])) / 16;
                az = ((int16_t)((b[5] << 8) | b[4])) / 16;
                ok = true;
            }
        }
        if (ok) {
            if (s_type == 2) {
                float x = ax / 1000.0f, y = ay / 1000.0f, z = az / 1000.0f;
                if (!s_has_zero) {
                    s_ax = x; s_ay = y; s_az = z;
                    s_sum_x += x; s_sum_y += y; s_sum_z += z;
                    s_valid = true;
                    if (++s_cal_count >= 24) {
                        s_zero_ax = s_sum_x / s_cal_count;
                        s_zero_ay = s_sum_y / s_cal_count;
                        s_zero_az = s_sum_z / s_cal_count;
                        s_sum_x = s_sum_y = s_sum_z = 0;
                        s_has_zero = 1;
                    }
                } else {
                    s_ax += (x - s_ax) * 0.08f;
                    s_ay += (y - s_ay) * 0.08f;
                    s_az += (z - s_az) * 0.08f;
                    s_valid = true;
                }
                vTaskDelay(pdMS_TO_TICKS(50));
                continue;
            }
            float x = ax * ascale, y = ay * ascale, z = az * ascale;
            if (!s_has_zero) {
                s_ax = x; s_ay = y; s_az = z;
                s_gx = gx * gscale; s_gy = gy * gscale; s_gz = gz * gscale;
                s_temp = temp / 256.0f;
                s_valid = true;
                s_sum_x += x; s_sum_y += y; s_sum_z += z;
                if (++s_cal_count >= 24) {
                    s_zero_ax = s_sum_x / s_cal_count;
                    s_zero_ay = s_sum_y / s_cal_count;
                    s_zero_az = s_sum_z / s_cal_count;
                    s_sum_x = s_sum_y = s_sum_z = 0;
                    s_has_zero = 1;
                }
            } else {
                s_ax += (x - s_ax) * 0.15f;
                s_ay += (y - s_ay) * 0.15f;
                s_az += (z - s_az) * 0.15f;
                s_gx += (gx * gscale - s_gx) * 0.15f;
                s_gy += (gy * gscale - s_gy) * 0.15f;
                s_gz += (gz * gscale - s_gz) * 0.15f;
                s_temp += (temp / 256.0f - s_temp) * 0.05f;
                s_valid = true;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}

esp_err_t imu_init(void)
{
    i2c_master_bus_config_t cfg = {
        .i2c_port = I2C_NUM_1,
        .sda_io_num = GPIO_NUM_7,
        .scl_io_num = GPIO_NUM_8,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    esp_err_t err = i2c_new_master_bus(&cfg, &s_bus);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "i2c bus %s", esp_err_to_name(err));
        return err;
    }
    i2c_device_config_t dc = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = 0x19,
        .scl_speed_hz = 100000,
    };
    uint8_t who = 0;
    /* This board carries an SC7A20 accelerometer at 0x19. Try it first. */
    if (i2c_master_bus_add_device(s_bus, &dc, &s_dev) == ESP_OK) {
        if (rd(0x0F, &who, 1) == ESP_OK && who == 0x11) {
            wr(0x20, 0x57);
            wr(0x23, 0x88);
            s_type = 2;
            xTaskCreate(imu_task, "imu", 3072, NULL, 3, NULL);
            ESP_LOGI(TAG, "SC7A20 accelerometer ready at 0x19");
            return ESP_OK;
        }
        i2c_master_bus_rm_device(s_dev);
        s_dev = NULL;
    }
    bool found = false;
    for (int addr = 0x6A; addr <= 0x6B && !found; addr++) {
        dc.device_address = addr;
        if (i2c_master_bus_add_device(s_bus, &dc, &s_dev) == ESP_OK) {
            if (rd(0x00, &who, 1) == ESP_OK && who == 0x05) {
                found = true;
                ESP_LOGI(TAG, "QMI8658 WHO=0x%02X at 0x%02X", who, addr);
                break;
            }
            i2c_master_bus_rm_device(s_dev);
            s_dev = NULL;
        }
    }
    if (!found) {
        ESP_LOGW(TAG, "no IMU found");
        return ESP_ERR_NOT_FOUND;
    }
    wr(0x60, 0xB0);
    vTaskDelay(pdMS_TO_TICKS(30));
    wr(0x02, 0x40);
    wr(0x03, 0x26);
    wr(0x04, 0x56);
    wr(0x06, 0x00);
    wr(0x08, 0x03);
    vTaskDelay(pdMS_TO_TICKS(10));
    s_type = 1;
    xTaskCreate(imu_task, "imu", 3072, NULL, 3, NULL);
    ESP_LOGI(TAG, "QMI8658A ready at 0x%02X", IMU_ADDR);
    return ESP_OK;
}

bool imu_available(void)
{
    return s_dev && s_valid;
}

void imu_get(imu_data_t *out)
{
    memset(out, 0, sizeof(*out));
    if (!s_dev || !s_has_zero) return;
    out->ax = s_ax; out->ay = s_ay; out->az = s_az;
    out->rel_ax = s_ax - s_zero_ax;
    out->rel_ay = s_ay - s_zero_ay;
    out->rel_az = s_az - s_zero_az;
    out->gx = s_gx; out->gy = s_gy; out->gz = s_gz;
    out->temp_c = s_temp;
    out->magnitude = sqrtf(out->ax * out->ax + out->ay * out->ay + out->az * out->az);
    out->rel_magnitude = sqrtf(out->rel_ax * out->rel_ax + out->rel_ay * out->rel_ay + out->rel_az * out->rel_az);
    out->valid = true;
}

void imu_calibrate(void)
{
    s_sum_x = s_sum_y = s_sum_z = 0;
    s_cal_count = 0;
    s_has_zero = 0;
}
