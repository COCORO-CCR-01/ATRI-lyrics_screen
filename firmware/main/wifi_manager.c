#include <string.h>
#include <stdio.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_event.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "esp_wifi.h"

#include "wifi_manager.h"

static const char *TAG = "wifi_mgr";

#define WIFI_NVS_NS   "lyrics"
#define WIFI_NVS_SSID "ssid"
#define WIFI_NVS_PASS "pass"

#define BIT_CONNECTED BIT0
#define BIT_GOT_IP    BIT1
#define BIT_FAIL      BIT2

static EventGroupHandle_t s_events;
static SemaphoreHandle_t s_operation;
static esp_netif_t *s_netif;
static volatile bool s_connected;
static portMUX_TYPE s_ssid_lock = portMUX_INITIALIZER_UNLOCKED;
static char s_ssid[33];
static char s_ip[16] = "0.0.0.0";
static char s_status[32] = "未连接";
static volatile bool s_auto_tried;
static volatile bool s_manual_connect;
static volatile bool s_reconnect_running;
static volatile bool s_have_creds;

static void reconnect_task(void *arg)
{
    (void)arg;
    for (int i = 0; i < 8 && !s_connected; i++) {
        vTaskDelay(pdMS_TO_TICKS(3000));
        if (s_connected) {
            break;
        }
        if (xSemaphoreTake(s_operation, 0) != pdTRUE) continue;
        if (!s_connected) {
            ESP_LOGI(TAG, "reconnect attempt %d", i + 1);
            esp_wifi_connect();
        }
        xSemaphoreGive(s_operation);
    }
    s_reconnect_running = false;
    vTaskDelete(NULL);
}

static void set_status(const char *s)
{
    snprintf(s_status, sizeof(s_status), "%s", s);
}

static void save_credentials(const char *ssid, const char *pass)
{
    nvs_handle_t h;
    if (nvs_open(WIFI_NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    nvs_set_str(h, WIFI_NVS_SSID, ssid);
    nvs_set_str(h, WIFI_NVS_PASS, pass ? pass : "");
    nvs_commit(h);
    nvs_close(h);
    s_have_creds = true;
}

static bool load_credentials(char *ssid, size_t ssid_len, char *pass, size_t pass_len)
{
    nvs_handle_t h;
    if (nvs_open(WIFI_NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    size_t n = ssid_len;
    bool ok = (nvs_get_str(h, WIFI_NVS_SSID, ssid, &n) == ESP_OK) && ssid[0];
    if (ok) {
        n = pass_len;
        if (nvs_get_str(h, WIFI_NVS_PASS, pass, &n) != ESP_OK) {
            pass[0] = 0;
        }
    }
    nvs_close(h);
    if (ok) {
        s_have_creds = true;
    }
    return ok;
}

static void event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        ESP_LOGI(TAG, "STA started");
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_CONNECTED) {
        const wifi_event_sta_connected_t *ev = data;
        size_t len = ev->ssid_len < sizeof(s_ssid) ? ev->ssid_len : sizeof(s_ssid) - 1;
        portENTER_CRITICAL(&s_ssid_lock);
        memcpy(s_ssid, ev->ssid, len);
        s_ssid[len] = 0;
        portEXIT_CRITICAL(&s_ssid_lock);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        s_connected = false;
        xEventGroupClearBits(s_events, BIT_CONNECTED | BIT_GOT_IP);
        set_status("未连接");
        ESP_LOGW(TAG, "disconnected");
        /* 非用户主动连接，且已保存过账号 -> 自动重连（3s 间隔，最多 8 次） */
        if (!s_manual_connect && s_have_creds && !s_reconnect_running) {
            s_reconnect_running = true;
            xTaskCreate(reconnect_task, "wifi_reconn", 3072, NULL, 3, NULL);
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *ev = (ip_event_got_ip_t *)data;
        snprintf(s_ip, sizeof(s_ip), IPSTR, IP2STR(&ev->ip_info.ip));
        s_connected = true;
        set_status("已连接");
        xEventGroupSetBits(s_events, BIT_CONNECTED | BIT_GOT_IP);
        ESP_LOGI(TAG, "got ip %s", s_ip);
    }
}

esp_err_t wifi_manager_init(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    if (err != ESP_OK) {
        return err;
    }

    s_events = xEventGroupCreate();
    s_operation = xSemaphoreCreateMutex();
    if (!s_events || !s_operation) return ESP_ERR_NO_MEM;
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    s_netif = esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, event_handler, NULL));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_start());
    esp_wifi_set_country_code("CN", true);
    ESP_LOGI(TAG, "wifi init done");
    return ESP_OK;
}

int wifi_manager_scan(wifi_ap_record_t *aps, int max)
{
    if (!s_operation || xSemaphoreTake(s_operation, 0) != pdTRUE) return -1;
    set_status("扫描中...");
    wifi_scan_config_t scan_cfg = { 0 };
    esp_err_t err = esp_wifi_scan_start(&scan_cfg, true);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "scan failed: %s", esp_err_to_name(err));
        set_status(s_connected ? "已连接" : "未连接");
        xSemaphoreGive(s_operation);
        return -1;
    }
    uint16_t num = 0;
    esp_wifi_scan_get_ap_num(&num);
    if (num > max) {
        num = max;
    }
    if (num > 0) {
        esp_wifi_scan_get_ap_records(&num, aps);
    }
    set_status(s_connected ? "已连接" : "未连接");
    xSemaphoreGive(s_operation);
    return num;
}

esp_err_t wifi_manager_connect(const char *ssid, const char *pass, int timeout_ms)
{
    if (!ssid || !ssid[0]) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_operation || xSemaphoreTake(s_operation, 0) != pdTRUE) return ESP_ERR_INVALID_STATE;
    s_manual_connect = true;
    set_status("连接中...");
    xEventGroupClearBits(s_events, BIT_CONNECTED | BIT_GOT_IP | BIT_FAIL);

    wifi_config_t wc = { 0 };
    memcpy(wc.sta.ssid, ssid, strnlen(ssid, sizeof(wc.sta.ssid)));
    if (pass) memcpy(wc.sta.password, pass, strnlen(pass, sizeof(wc.sta.password)));
    wc.sta.threshold.authmode = WIFI_AUTH_OPEN;
    wc.sta.pmf_cfg.capable = true;

    esp_wifi_disconnect();
    esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &wc);
    if (err == ESP_OK) err = esp_wifi_connect();
    if (err != ESP_OK) {
        s_manual_connect = false;
        set_status("连接失败");
        xSemaphoreGive(s_operation);
        return err;
    }

    EventBits_t bits = xEventGroupWaitBits(s_events, BIT_GOT_IP | BIT_FAIL,
                                           pdFALSE, pdFALSE, pdMS_TO_TICKS(timeout_ms));
    if (bits & BIT_GOT_IP) {
        save_credentials(ssid, pass);
        s_manual_connect = false;
        set_status("已连接");
        xSemaphoreGive(s_operation);
        return ESP_OK;
    }
    esp_wifi_disconnect();
    s_manual_connect = false;
    set_status("连接失败");
    xSemaphoreGive(s_operation);
    return ESP_FAIL;
}

void wifi_manager_ssid(char *buf, size_t len)
{
    char snapshot[sizeof(s_ssid)];
    portENTER_CRITICAL(&s_ssid_lock);
    memcpy(snapshot, s_ssid, sizeof(snapshot));
    portEXIT_CRITICAL(&s_ssid_lock);
    snprintf(buf, len, "%s", s_connected ? snapshot : "");
}

bool wifi_manager_connected(void)
{
    return s_connected;
}

const char *wifi_manager_status(void)
{
    return s_status;
}

void wifi_manager_ip(char *buf, size_t len)
{
    snprintf(buf, len, "%s", s_ip);
}

/* 开机自动连接 NVS 里保存的 WiFi */
static void auto_connect_task(void *arg)
{
    (void)arg;
    if (s_auto_tried) {
        vTaskDelete(NULL);
        return;
    }
    s_auto_tried = true;

    char ssid[33] = { 0 };
    char pass[65] = { 0 };
    if (load_credentials(ssid, sizeof(ssid), pass, sizeof(pass))) {
        ESP_LOGI(TAG, "auto connect to \"%s\"", ssid);
        for (int i = 0; i < 5 && !s_connected; i++) {
            if (wifi_manager_connect(ssid, pass, 15000) == ESP_OK) {
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(5000));
        }
    }
    vTaskDelete(NULL);
}

void wifi_manager_start_auto_connect(void)
{
    xTaskCreate(auto_connect_task, "wifi_auto", 4096, NULL, 3, NULL);
}
