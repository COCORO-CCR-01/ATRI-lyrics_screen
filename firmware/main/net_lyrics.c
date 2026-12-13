#include <string.h>
#include <stdio.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "lwip/sockets.h"
#include "lwip/inet.h"
#include "cJSON.h"

#include "net_lyrics.h"
#include "lyrics_feed.h"
#include "wifi_manager.h"

static const char *TAG = "net_lyrics";
static int s_sock = -1;

#define DISCOVERY_PORT 8618
#define DEFAULT_TCP_PORT 8617

static bool discover_host(char *ip, size_t ip_len, int *tcp_port)
{
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        return false;
    }
    int opt = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr = { 0 };
    addr.sin_family = AF_INET;
    addr.sin_port = htons(DISCOVERY_PORT);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(sock);
        return false;
    }

    struct timeval tv = { .tv_sec = 1, .tv_usec = 0 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    bool found = false;
    char buf[512];
    while (wifi_manager_connected()) {
        struct sockaddr_in from;
        socklen_t flen = sizeof(from);
        int n = recvfrom(sock, buf, sizeof(buf) - 1, 0, (struct sockaddr *)&from, &flen);
        if (n <= 0) {
            continue;
        }
        buf[n] = 0;
        cJSON *root = cJSON_Parse(buf);
        if (!root) {
            continue;
        }
        const cJSON *type = cJSON_GetObjectItemCaseSensitive(root, "type");
        const cJSON *port = cJSON_GetObjectItemCaseSensitive(root, "tcp_port");
        if (cJSON_IsString(type) && strcmp(type->valuestring, "discover") == 0) {
            snprintf(ip, ip_len, "%s", inet_ntoa(from.sin_addr));
            *tcp_port = cJSON_IsNumber(port) ? port->valueint : DEFAULT_TCP_PORT;
            found = true;
            ESP_LOGI(TAG, "host %s:%d", ip, *tcp_port);
        }
        cJSON_Delete(root);
        if (found) {
            break;
        }
    }
    close(sock);
    return found;
}

static void net_task(void *arg)
{
    (void)arg;
    char ip[32];
    int port = DEFAULT_TCP_PORT;

    while (1) {
        if (!wifi_manager_connected()) {
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
        ip[0] = 0;
        if (!discover_host(ip, sizeof(ip), &port)) {
            continue;
        }

        int sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (sock < 0) {
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
        struct sockaddr_in srv = { 0 };
        srv.sin_family = AF_INET;
        srv.sin_port = htons(port);
        srv.sin_addr.s_addr = inet_addr(ip);
        if (connect(sock, (struct sockaddr *)&srv, sizeof(srv)) != 0) {
            ESP_LOGW(TAG, "tcp connect %s:%d failed", ip, port);
            close(sock);
            vTaskDelay(pdMS_TO_TICKS(1500));
            continue;
        }
        ESP_LOGI(TAG, "tcp connected %s:%d", ip, port);
        s_sock = sock;

        char *line = heap_caps_malloc(192 * 1024, MALLOC_CAP_SPIRAM);
        if (!line) {
            ESP_LOGW(TAG, "no mem for line buffer");
            close(sock);
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
        size_t line_cap = 192 * 1024;
        size_t len = 0;
        char rb[512];
        while (1) {
            int n = recv(sock, rb, sizeof(rb), 0);
            if (n <= 0) {
                ESP_LOGW(TAG, "tcp closed");
                break;
            }
            for (int i = 0; i < n; i++) {
                char c = rb[i];
                if (c == '\n' || c == '\r') {
                    if (len) {
                        line[len] = 0;
                        lyrics_feed_json(line);
                        len = 0;
                    }
                } else if (len < line_cap - 1) {
                    line[len++] = c;
                } else {
                    len = 0;
                }
            }
        }
        free(line);
        s_sock = -1;
        close(sock);
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

void net_lyrics_start(void)
{
    xTaskCreate(net_task, "net_lyrics", 8192, NULL, 4, NULL);
}

bool net_lyrics_send(const char *json)
{
    int sock = s_sock;
    if (sock < 0 || !json) {
        return false;
    }
    char line[256];
    int n = snprintf(line, sizeof(line), "%s\n", json);
    if (n <= 0) {
        return false;
    }
    return send(sock, line, n, 0) == n;
}
