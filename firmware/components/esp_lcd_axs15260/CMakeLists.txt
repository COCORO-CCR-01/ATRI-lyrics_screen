idf_component_register(
    SRCS "src/esp_lcd_axs15260.c"
         "src/esp_lcd_touch_axs15260.c"
    INCLUDE_DIRS "include"
    REQUIRES "driver" "esp_lcd" "esp_driver_i2c"
    PRIV_REQUIRES "esp_mm"
)
