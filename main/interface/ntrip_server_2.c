/*
 * This file is part of the ESP32-XBee distribution (https://github.com/nebkat/esp32-xbee).
 * Copyright (c) 2019 Nebojsa Cvetkovic.
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, version 3.
 *
 * This program is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
 * General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 */

#include <stdbool.h>
#include <errno.h>
#include <string.h>
#include <esp_log.h>
#include <esp_event_base.h>
#include <sys/socket.h>
#include <wifi.h>
#include <tasks.h>
#include <status_led.h>
#include <retry.h>
#include <stream_stats.h>
#include <freertos/event_groups.h>
#include <freertos/ringbuf.h>
#include <freertos/semphr.h>
#include <esp_ota_ops.h>
#include <esp_app_format.h>
#include "interface/ntrip.h"
#include "config.h"
#include "util.h"
#include "uart.h"

static const char *TAG = "NTRIP_SERVER_2";

#define BUFFER_SIZE 512
#define TX_RINGBUF_SIZE 8192
#define TX_CHUNK_SIZE 1024

static const int CASTER_READY_BIT = BIT0;
static const int DATA_READY_BIT = BIT1;
static const int DATA_SENT_BIT = BIT2;

static int sock = -1;
static SemaphoreHandle_t sock_mutex = NULL;

static RingbufHandle_t tx_ringbuf = NULL;
static volatile bool tx_overflow = false;

static volatile int data_keep_alive;
static EventGroupHandle_t server_event_group;

static status_led_handle_t status_led = NULL;
static stream_stats_handle_t stream_stats = NULL;

static TaskHandle_t server_task = NULL;
static TaskHandle_t sleep_task = NULL;

static void drain_tx_ringbuf(void) {
    if (tx_ringbuf == NULL) return;
    size_t item_size = 0;
    void *item;
    while ((item = xRingbufferReceiveUpTo(tx_ringbuf, &item_size, 0, TX_RINGBUF_SIZE)) != NULL) {
        vRingbufferReturnItem(tx_ringbuf, item);
    }
}

static void ntrip_server_uart_handler(void* handler_args, esp_event_base_t base, int32_t length, void* buffer) {
    EventBits_t event_bits = xEventGroupGetBits(server_event_group);

    // Reset data availability bit
    if ((event_bits & DATA_READY_BIT) == 0) {
        xEventGroupSetBits(server_event_group, DATA_READY_BIT);

        if (event_bits & DATA_SENT_BIT)
            ESP_LOGI(TAG, "Data received by UART, will now reconnect to caster if disconnected");
    }
    data_keep_alive = 0;

    // Ignore if caster is not connected and ready for data
    if ((event_bits & CASTER_READY_BIT) == 0) return;

    // Caster is connected and some data will be sent
    if ((event_bits & DATA_SENT_BIT) == 0) xEventGroupSetBits(server_event_group, DATA_SENT_BIT);

    if (length <= 0 || tx_ringbuf == NULL) return;

    // Non-blocking enqueue so a stalled caster never blocks sys_evt (httpd, WiFi, or the other NTRIP server)
    if (xRingbufferSend(tx_ringbuf, buffer, (size_t)length, 0) != pdTRUE) {
        tx_overflow = true;
    }
}

static void ntrip_server_sleep_task(void *ctx) {
    vTaskSuspend(NULL);

    ESP_LOGI(TAG, "Sleep task stack high water mark: %d bytes remaining", uxTaskGetStackHighWaterMark(NULL) * 4);

    while (true) {
        // If wait time exceeded, clear data ready bit
        if (data_keep_alive >= NTRIP_KEEP_ALIVE_THRESHOLD) {
            EventBits_t bits = xEventGroupGetBits(server_event_group);
            if (bits & CASTER_READY_BIT) {
                bool forced = false;
                xSemaphoreTake(sock_mutex, portMAX_DELAY);
                if (data_keep_alive >= NTRIP_KEEP_ALIVE_THRESHOLD &&
                    (xEventGroupGetBits(server_event_group) & CASTER_READY_BIT)) {
                    xEventGroupClearBits(server_event_group, CASTER_READY_BIT);
                    if (sock >= 0) shutdown(sock, SHUT_RDWR);
                    forced = true;
                }
                xSemaphoreGive(sock_mutex);
                if (forced) {
                    ESP_LOGW(TAG, "No data received by UART in %d seconds while connected, forcing reconnect", NTRIP_KEEP_ALIVE_THRESHOLD / 1000);
                }
            }
            if (bits & DATA_READY_BIT) {
                xEventGroupClearBits(server_event_group, DATA_READY_BIT);
                ESP_LOGW(TAG, "No data received by UART in %d seconds, will not reconnect to caster if disconnected", NTRIP_KEEP_ALIVE_THRESHOLD / 1000);
            }
        }
        data_keep_alive += NTRIP_KEEP_ALIVE_THRESHOLD / 10;
        vTaskDelay(pdMS_TO_TICKS(NTRIP_KEEP_ALIVE_THRESHOLD / 10));
    }
}

static void ntrip_server_task(void *ctx) {
    sock_mutex = xSemaphoreCreateMutex();
    server_event_group = xEventGroupCreate();
    tx_ringbuf = xRingbufferCreate(TX_RINGBUF_SIZE, RINGBUF_TYPE_BYTEBUF);
    if (sock_mutex == NULL || server_event_group == NULL || tx_ringbuf == NULL) {
        ESP_LOGE(TAG, "Could not allocate NTRIP server resources");
        vTaskDelete(NULL);
        return;
    }

    uart_register_read_handler(ntrip_server_uart_handler);
    xTaskCreate(ntrip_server_sleep_task, "ntrip_server_2_sl", 6144, NULL, TASK_PRIORITY_INTERFACE, &sleep_task);

    config_color_t status_led_color = config_get_color(CONF_ITEM(KEY_CONFIG_NTRIP_SERVER_2_COLOR));
    if (status_led_color.rgba != 0) status_led = status_led_add(status_led_color.rgba, STATUS_LED_FADE, 500, 2000, 0);
    if (status_led != NULL) status_led->active = false;

    stream_stats = stream_stats_new("ntrip_server_2");

    retry_delay_handle_t delay_handle = retry_init(true, 5, 2000, 0);

    while (true) {
        retry_delay(delay_handle);

        // Wait for data to be available
        if ((xEventGroupGetBits(server_event_group) & DATA_READY_BIT) == 0) {
            ESP_LOGI(TAG, "Waiting for UART input to connect to caster");
            uart_nmea("$PESP,NTRIP,SRV2,WAITING");
            xEventGroupWaitBits(server_event_group, DATA_READY_BIT, true, false, portMAX_DELAY);
        }

        vTaskResume(sleep_task);

        wait_for_ip();

        char *buffer = NULL;

        char *host = NULL, *mountpoint = NULL, *password = NULL;
        uint16_t port = 0;
        config_get_primitive(CONF_ITEM(KEY_CONFIG_NTRIP_SERVER_2_PORT), &port);
        config_get_str_blob_alloc(CONF_ITEM(KEY_CONFIG_NTRIP_SERVER_2_HOST), (void **) &host);
        config_get_str_blob_alloc(CONF_ITEM(KEY_CONFIG_NTRIP_SERVER_2_PASSWORD), (void **) &password);
        config_get_str_blob_alloc(CONF_ITEM(KEY_CONFIG_NTRIP_SERVER_2_MOUNTPOINT), (void **) &mountpoint);

        ERROR_ACTION(TAG, host == NULL || password == NULL || mountpoint == NULL, goto _error,
                "Could not read config from NVS (host=%s, mountpoint=%s)", host ? host : "NULL", mountpoint ? mountpoint : "NULL");

        ESP_LOGI(TAG, "Connecting to %s:%d/%s", host, port, mountpoint);
        uart_nmea("$PESP,NTRIP,SRV2,CONNECTING,%s:%d,%s", host, port, mountpoint);
        int new_sock = connect_socket(host, port, SOCK_STREAM);
        xSemaphoreTake(sock_mutex, portMAX_DELAY);
        sock = new_sock;
        xSemaphoreGive(sock_mutex);
        ERROR_ACTION(TAG, sock == CONNECT_SOCKET_ERROR_RESOLVE, goto _error, "Could not resolve host");
        ERROR_ACTION(TAG, sock == CONNECT_SOCKET_ERROR_CONNECT, goto _error, "Could not connect to host");
        ERROR_ACTION(TAG, sock < 0, goto _error, "Could not configure socket options");

        buffer = malloc(BUFFER_SIZE);
        ERROR_ACTION(TAG, buffer == NULL, goto _error, "Could not allocate NTRIP buffer");

        const char *ver = esp_app_get_description()->version;
        if (ver[0] == 'v') ver++;
        snprintf(buffer, BUFFER_SIZE, "SOURCE %s /%s" NEWLINE \
                "Source-Agent: NTRIP %s/%s" NEWLINE \
                NEWLINE, password, mountpoint, NTRIP_SERVER_NAME, ver);

        int err = write(sock, buffer, strlen(buffer));
        ERROR_ACTION(TAG, err < 0, goto _error, "Could not send request to caster: %d %s", errno, strerror(errno));

        int len = read(sock, buffer, BUFFER_SIZE - 1);
        ERROR_ACTION(TAG, len <= 0, goto _error, "Could not receive response from caster: %s",
                (errno == EAGAIN || errno == EWOULDBLOCK) ? "Timed out waiting for response (10s)" : strerror(errno));
        buffer[len] = '\0';

        char *status = extract_http_header(buffer, "");
        ERROR_ACTION(TAG, status == NULL || !ntrip_response_ok(status), free(status); goto _error,
                "Could not connect to mountpoint: %s", status == NULL ? "HTTP response malformed" : status);
        free(status);

        free(buffer);
        buffer = NULL;

        ESP_LOGI(TAG, "Successfully connected to %s:%d/%s", host, port, mountpoint);
        ESP_LOGI(TAG, "Stack high water mark: %d bytes remaining", uxTaskGetStackHighWaterMark(NULL) * 4);
        uart_nmea("$PESP,NTRIP,SRV2,CONNECTED,%s:%d,%s", host, port, mountpoint);

        retry_reset(delay_handle);

        if (status_led != NULL) status_led->active = true;

        // Clear any stale bytes before accepting live UART chunks
        drain_tx_ringbuf();
        tx_overflow = false;

        // Connected
        xEventGroupSetBits(server_event_group, CASTER_READY_BIT);

        // Stream UART data from tx_ringbuf until socket error, TX overflow, or sleep_task watchdog
        while (xEventGroupGetBits(server_event_group) & CASTER_READY_BIT) {
            if (tx_overflow) {
                ESP_LOGW(TAG, "TX buffer overflow (caster stalled), reconnecting");
                break;
            }

            size_t item_size = 0;
            uint8_t *item = (uint8_t *)xRingbufferReceiveUpTo(
                    tx_ringbuf, &item_size, pdMS_TO_TICKS(500), TX_CHUNK_SIZE);
            if (item == NULL) continue;

            size_t offset = 0;
            bool write_failed = false;
            while (offset < item_size) {
                int sent = write(sock, item + offset, item_size - offset);
                if (sent <= 0) {
                    ESP_LOGW(TAG, "Write to caster failed: %d %s", errno,
                            (errno == EAGAIN || errno == EWOULDBLOCK) ? "Send timeout (10s)" : strerror(errno));
                    write_failed = true;
                    break;
                }
                stream_stats_increment(stream_stats, 0, sent);
                offset += (size_t)sent;
            }

            vRingbufferReturnItem(tx_ringbuf, item);

            if (write_failed) break;
        }

        // Disconnected
        xEventGroupClearBits(server_event_group, CASTER_READY_BIT | DATA_SENT_BIT);

        if (status_led != NULL) status_led->active = false;

        ESP_LOGW(TAG, "Disconnected from %s:%d/%s", host, port, mountpoint);
        uart_nmea("$PESP,NTRIP,SRV2,DISCONNECTED,%s:%d,%s", host, port, mountpoint);

        _error:
        xEventGroupClearBits(server_event_group, CASTER_READY_BIT);

        xSemaphoreTake(sock_mutex, portMAX_DELAY);
        destroy_socket(&sock);
        vTaskSuspend(sleep_task);
        xSemaphoreGive(sock_mutex);

        drain_tx_ringbuf();

        free(buffer);
        free(host);
        free(mountpoint);
        free(password);
    }
}

void ntrip_server_2_init() {
    if (!config_get_bool1(CONF_ITEM(KEY_CONFIG_NTRIP_SERVER_2_ACTIVE))) return;

    xTaskCreate(ntrip_server_task, "ntrip_server_2_task", 8192, NULL, TASK_PRIORITY_INTERFACE, &server_task);
}
