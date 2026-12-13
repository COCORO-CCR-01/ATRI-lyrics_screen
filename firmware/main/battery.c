#include "battery.h"

#include <string.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"

static const char *TAG = "battery";
static i2c_master_dev_handle_t s_dev;

#define AXP_ADDR 0x34

static esp_err_t rd(uint8_t reg, uint8_t *buf, size_t len)
{
    if (!s_dev) return ESP_ERR_INVALID_STATE;
    return i2c_master_transmit_receive(s_dev, &reg, 1, buf, len, 100);
}

static esp_err_t wr(uint8_t reg, uint8_t value)
{
    if (!s_dev) return ESP_ERR_INVALID_STATE;
    uint8_t buf[2] = { reg, value };
    return i2c_master_transmit(s_dev, buf, sizeof(buf), 100);
}

/* Open-circuit Li-ion voltage to remaining capacity, linearly interpolated. */
static int voltage_to_percent(int mv)
{
    static const int volts[] = { 4200, 4100, 4000, 3900, 3800, 3700, 3600, 3500, 3400, 3300, 3200 };
    static const int pct[]   = { 100,   90,   78,   65,   50,   32,   15,    7,    3,    1,    0 };
    if (mv >= volts[0]) return 100;
    if (mv <= volts[10]) return 0;
    for (int i = 1; i < 11; i++) {
        if (mv >= volts[i]) {
            int span = volts[i - 1] - volts[i];
            int part = mv - volts[i];
            return pct[i] + part * (pct[i - 1] - pct[i]) / span;
        }
    }
    return 0;
}

esp_err_t battery_init(i2c_master_bus_handle_t bus)
{
    if (!bus || s_dev) return ESP_ERR_INVALID_STATE;
    i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = AXP_ADDR,
        .scl_speed_hz = 100000,
    };
    esp_err_t err = i2c_master_bus_add_device(bus, &cfg, &s_dev);
    if (err != ESP_OK) {
        s_dev = NULL;
        ESP_LOGW(TAG, "AXP2101 not available: %s", esp_err_to_name(err));
        return err;
    }
    uint8_t id = 0;
    if (rd(0x03, &id, 1) != ESP_OK || id != 0x4A) {
        ESP_LOGW(TAG, "unexpected PMU id 0x%02X", id);
        i2c_master_bus_rm_device(s_dev);
        s_dev = NULL;
        return ESP_ERR_NOT_FOUND;
    }
    ESP_LOGI(TAG, "AXP2101 ready");
    return ESP_OK;
}

bool battery_available(void)
{
    return s_dev != NULL;
}

void battery_read(battery_state_t *out)
{
    memset(out, 0, sizeof(*out));
    out->millivolts = -1;
    if (!s_dev) return;
    uint8_t status0 = 0, status1 = 0, v[2] = { 0, 0 };
    if (rd(0x00, &status0, 1) != ESP_OK) return;
    if (rd(0x01, &status1, 1) != ESP_OK) return;
    if (rd(0x34, v, 2) != ESP_OK) return;
    out->present = (status0 & 0x08) != 0;
    unsigned mv = ((unsigned)(v[0] & 0x3F) << 8) | v[1];
    out->millivolts = (int)mv;
    uint8_t charge = (status1 >> 5) & 0x07;
    out->full = charge == 0x04;
    out->charging = charge >= 0x01 && charge <= 0x03;
    out->percent = voltage_to_percent((int)mv);
}

esp_err_t battery_power_off(void)
{
    if (!s_dev) return ESP_ERR_INVALID_STATE;
    /* AXP2101 soft power-off: PMU_OFF bit. */
    return wr(0x10, 0x01);
}
