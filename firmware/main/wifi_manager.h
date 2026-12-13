#pragma once

#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"
#include "esp_wifi.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 初始化 NVS/netif/WiFi（C5，STA 模式），并按 NVS 里的账号自动连接 */
esp_err_t wifi_manager_init(void);

/* 启动后台任务：若 NVS 里有保存的账号则自动连接 */
void wifi_manager_start_auto_connect(void);

/* 阻塞扫描，返回 AP 数量（最多 max 个），失败返回 -1 */
int wifi_manager_scan(wifi_ap_record_t *aps, int max);

/* 阻塞连接，timeout_ms 内拿到 IP 返回 ESP_OK；成功后会写入 NVS */
esp_err_t wifi_manager_connect(const char *ssid, const char *pass, int timeout_ms);

bool wifi_manager_connected(void);
void wifi_manager_ssid(char *buf, size_t len);

/* "未连接" / "连接中..." / "已连接" */
const char *wifi_manager_status(void);

/* 已连接时返回 IP，否则返回 "0.0.0.0" */
void wifi_manager_ip(char *buf, size_t len);

#ifdef __cplusplus
}
#endif
