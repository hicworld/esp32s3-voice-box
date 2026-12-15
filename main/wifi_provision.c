#include "wifi_provision.h"

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "driver/uart.h"
#include "driver/uart_vfs.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "sdkconfig.h"

enum {
    SSID_BYTES = 32,
    PASSWORD_BYTES = 64,
    NONCE_CHARS = 16,
    RECORD_HEADER = 3,
    RECORD_VERSION = 1,
    LINE_BYTES = 256,
    MAX_SCAN_NETWORKS = 24,
    SCAN_CONNECT_WAIT_MS = 3200,
    SCAN_START_LIMIT_MS = 4300,
    SCAN_COMPLETE_LIMIT_MS = 3600,
    SCAN_READ_LIMIT_MS = 650,
};

static const char *TAG = "wifi_provision";
static const char *NAMESPACE = "diy_wifi";
static const char *KEY = "station";
static const char PREFIX[] = "DIY_WIFI ";

typedef struct {
    uint8_t ssid[SSID_BYTES];
    uint8_t password[PASSWORD_BYTES];
    size_t ssid_length;
    size_t password_length;
} credentials_t;

static credentials_t configured;
static _Atomic uint32_t current_ip;

typedef enum {
    SCAN_IDLE, SCAN_QUEUED, SCAN_RUNNING, SCAN_COLLECTING, SCAN_DRAINING,
} scan_phase_t;

typedef struct {
    char nonce[NONCE_CHARS + 1];
} scan_request_t;

typedef struct {
    uint8_t ssid[SSID_BYTES];
    uint8_t length;
    int8_t rssi;
    bool secured;
} scan_network_t;

static StaticSemaphore_t wifi_lock_storage;
static SemaphoreHandle_t wifi_lock;
static QueueHandle_t scan_queue;
static TaskHandle_t scanner;
static bool station_ready;
static bool reconnect_deferred;
static scan_phase_t scan_phase;

static int hex_digit(char value)
{
    if (value >= '0' && value <= '9') return value - '0';
    if (value >= 'a' && value <= 'f') return value - 'a' + 10;
    if (value >= 'A' && value <= 'F') return value - 'A' + 10;
    return -1;
}

static bool decode_hex(const char *text, uint8_t *bytes, size_t capacity, size_t *length)
{
    const size_t chars = strlen(text);
    if (chars == 0 || chars % 2 != 0 || chars / 2 > capacity) return false;
    for (size_t i = 0; i < chars / 2; ++i) {
        const int high = hex_digit(text[2 * i]);
        const int low = hex_digit(text[2 * i + 1]);
        if (high < 0 || low < 0) return false;
        bytes[i] = (uint8_t)((high << 4) | low);
    }
    *length = chars / 2;
    return true;
}

static bool valid_ssid(const uint8_t *bytes, size_t length)
{
    if (length == 0 || length > SSID_BYTES) return false;
    for (size_t i = 0; i < length;) {
        const uint8_t lead = bytes[i++];
        if (lead < 0x20 || lead == 0x7F) return false;
        if (lead < 0x80) continue;
        unsigned continuation;
        uint32_t scalar, minimum;
        if (lead >= 0xC2 && lead <= 0xDF) {
            continuation = 1;
            scalar = lead & 0x1F;
            minimum = 0x80;
        } else if (lead >= 0xE0 && lead <= 0xEF) {
            continuation = 2;
            scalar = lead & 0x0F;
            minimum = 0x800;
        } else if (lead >= 0xF0 && lead <= 0xF4) {
            continuation = 3;
            scalar = lead & 0x07;
            minimum = 0x10000;
        } else {
            return false;
        }
        if (continuation > length - i) return false;
        while (continuation-- > 0) {
            const uint8_t next = bytes[i++];
            if ((next & 0xC0) != 0x80) return false;
            scalar = (scalar << 6) | (next & 0x3F);
        }
        if (scalar < minimum || scalar > 0x10FFFF ||
            (scalar >= 0xD800 && scalar <= 0xDFFF)) return false;
    }
    return true;
}

static bool valid_password(const uint8_t *bytes, size_t length)
{
    if (length == 0) return true;
    if (length < 8 || length > PASSWORD_BYTES) return false;
    for (size_t i = 0; i < length; ++i) {
        if (length == PASSWORD_BYTES) {
            if (hex_digit((char)bytes[i]) < 0) return false;
        } else if (bytes[i] < 0x20 || bytes[i] > 0x7E) {
            return false;
        }
    }
    return true;
}

static esp_err_t load_credentials(credentials_t *destination)
{
    nvs_handle_t handle;
    esp_err_t error = nvs_open(NAMESPACE, NVS_READONLY, &handle);
    if (error != ESP_OK) return error;
    uint8_t record[RECORD_HEADER + SSID_BYTES + PASSWORD_BYTES];
    size_t length = sizeof(record);
    error = nvs_get_blob(handle, KEY, record, &length);
    nvs_close(handle);
    if (error != ESP_OK) return error;
    if (length < RECORD_HEADER || record[0] != RECORD_VERSION) return ESP_ERR_INVALID_VERSION;
    const size_t ssid_length = record[1];
    const size_t password_length = record[2];
    if (ssid_length > SSID_BYTES || password_length > PASSWORD_BYTES ||
        length != RECORD_HEADER + ssid_length + password_length ||
        !valid_ssid(record + RECORD_HEADER, ssid_length) ||
        !valid_password(record + RECORD_HEADER + ssid_length, password_length)) {
        return ESP_ERR_INVALID_SIZE;
    }
    memcpy(destination->ssid, record + RECORD_HEADER, ssid_length);
    memcpy(destination->password, record + RECORD_HEADER + ssid_length, password_length);
    destination->ssid_length = ssid_length;
    destination->password_length = password_length;
    return ESP_OK;
}

static esp_err_t save_credentials(const credentials_t *source)
{
    uint8_t record[RECORD_HEADER + SSID_BYTES + PASSWORD_BYTES] = {
        RECORD_VERSION, (uint8_t)source->ssid_length, (uint8_t)source->password_length,
    };
    memcpy(record + RECORD_HEADER, source->ssid, source->ssid_length);
    memcpy(record + RECORD_HEADER + source->ssid_length, source->password, source->password_length);
    nvs_handle_t handle;
    esp_err_t error = nvs_open(NAMESPACE, NVS_READWRITE, &handle);
    if (error != ESP_OK) return error;
    error = nvs_set_blob(handle, KEY, record, RECORD_HEADER + source->ssid_length + source->password_length);
    if (error == ESP_OK) error = nvs_commit(handle);
    nvs_close(handle);
    return error;
}

static void load_build_defaults(void)
{
    const char *ssid = CONFIG_DIY_WIFI_SSID;
    const char *password = CONFIG_DIY_WIFI_PASSWORD;
    const size_t ssid_length = strlen(ssid);
    const size_t password_length = strlen(password);
    if (ssid_length == 0 || ssid_length > SSID_BYTES || password_length > PASSWORD_BYTES) return;
    memcpy(configured.ssid, ssid, ssid_length);
    memcpy(configured.password, password, password_length);
    configured.ssid_length = ssid_length;
    configured.password_length = password_length;
}

static bool reply(const char *nonce, const char *response)
{
    return printf("%s%s %s\n", PREFIX, nonce, response) > 0 && fflush(stdout) == 0;
}

static void encode_ssid(const uint8_t *bytes, size_t length, char *hex)
{
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < length; ++i) {
        hex[2 * i] = digits[bytes[i] >> 4];
        hex[2 * i + 1] = digits[bytes[i] & 0x0F];
    }
    hex[2 * length] = '\0';
}

static void reply_status(const char *nonce)
{
    char ssid[SSID_BYTES * 2 + 1] = "-";
    if (configured.ssid_length != 0) {
        encode_ssid(configured.ssid, configured.ssid_length, ssid);
    }
    const esp_ip4_addr_t address = {.addr = atomic_load_explicit(&current_ip, memory_order_relaxed)};
    char response[sizeof(ssid) + 24];
    if (address.addr == 0) {
        snprintf(response, sizeof(response), "STATUS %s -", ssid);
    } else {
        snprintf(response, sizeof(response), "STATUS %s " IPSTR, ssid, IP2STR(&address));
    }
    reply(nonce, response);
}

static void connect_locked(void)
{
    if (configured.ssid_length == 0) return;
    if (scan_phase != SCAN_IDLE) {
        reconnect_deferred = true;
        return;
    }
    const esp_err_t error = esp_wifi_connect();
    if (error != ESP_OK) ESP_LOGW(TAG, "Wi-Fi connect failed: %s", esp_err_to_name(error));
}

static void finish_scan_locked(void)
{
    scan_phase = SCAN_IDLE;
    if (reconnect_deferred) {
        reconnect_deferred = false;
        wifi_ap_record_t association;
        if (esp_wifi_sta_get_ap_info(&association) == ESP_ERR_WIFI_NOT_CONNECT) connect_locked();
    }
}

static void queue_scan(const char *nonce)
{
    const char *error = NULL;
    xSemaphoreTake(wifi_lock, portMAX_DELAY);
    if (!station_ready || scanner == NULL) {
        error = "ERROR SCAN_FAILED";
    } else if (scan_phase != SCAN_IDLE) {
        error = "ERROR SCAN_BUSY";
    } else {
        scan_request_t request;
        memcpy(request.nonce, nonce, sizeof(request.nonce));
        scan_phase = SCAN_QUEUED;
        if (xQueueSend(scan_queue, &request, 0) != pdPASS) {
            scan_phase = SCAN_IDLE;
            error = "ERROR SCAN_BUSY";
        }
    }
    xSemaphoreGive(wifi_lock);
    if (error != NULL) reply(nonce, error);
}

static bool begin_scan(void)
{
    const wifi_scan_config_t config = {
        .show_hidden = false,
        .scan_type = WIFI_SCAN_TYPE_ACTIVE,
        .scan_time.active = {.min = 60, .max = 100},
        .home_chan_dwell_time = 30,
    };
    const TickType_t started_at = xTaskGetTickCount();
    bool tried_abort = false;
    do {
        xSemaphoreTake(wifi_lock, portMAX_DELAY);
        const esp_err_t error = esp_wifi_scan_start(&config, false);
        if (error == ESP_OK) {
            scan_phase = SCAN_RUNNING;
            xSemaphoreGive(wifi_lock);
            return true;
        }
        if (error == ESP_ERR_WIFI_STATE && !tried_abort &&
            xTaskGetTickCount() - started_at >= pdMS_TO_TICKS(SCAN_CONNECT_WAIT_MS)) {
            /* Give an in-flight connection time to finish. Abort only an attempt
             * which has not associated, even if DHCP has not issued an IP yet. */
            tried_abort = true;
            wifi_ap_record_t association;
            if (esp_wifi_sta_get_ap_info(&association) == ESP_ERR_WIFI_NOT_CONNECT &&
                esp_wifi_disconnect() == ESP_OK) {
                reconnect_deferred = true;
            }
        }
        xSemaphoreGive(wifi_lock);
        if (error != ESP_ERR_WIFI_STATE) return false;
        vTaskDelay(pdMS_TO_TICKS(100));
    } while (xTaskGetTickCount() - started_at < pdMS_TO_TICKS(SCAN_START_LIMIT_MS));
    return false;
}

static void keep_network(scan_network_t *networks, size_t *count, const wifi_ap_record_t *ap)
{
    const size_t length = strnlen((const char *)ap->ssid, sizeof(ap->ssid));
    if (!valid_ssid(ap->ssid, length)) return;
    size_t position = 0;
    while (position < *count) {
        if (networks[position].length == length &&
            memcmp(networks[position].ssid, ap->ssid, length) == 0) {
            if (networks[position].rssi >= ap->rssi) return;
            break;
        }
        ++position;
    }
    if (position == *count) {
        if (*count == MAX_SCAN_NETWORKS) {
            --position;
            if (networks[position].rssi >= ap->rssi) return;
        } else {
            ++*count;
        }
    }
    while (position > 0 && networks[position - 1].rssi < ap->rssi) {
        networks[position] = networks[position - 1];
        --position;
    }
    memcpy(networks[position].ssid, ap->ssid, length);
    networks[position].length = (uint8_t)length;
    networks[position].rssi = ap->rssi;
    networks[position].secured = ap->authmode != WIFI_AUTH_OPEN;
}

static bool collect_networks(scan_network_t *networks, size_t *count)
{
    uint16_t total = 0;
    esp_err_t error = esp_wifi_scan_get_ap_num(&total);
    const TickType_t started_at = xTaskGetTickCount();
    for (uint16_t i = 0; error == ESP_OK && i < total; ++i) {
        if (xTaskGetTickCount() - started_at >= pdMS_TO_TICKS(SCAN_READ_LIMIT_MS)) {
            error = ESP_ERR_TIMEOUT;
            break;
        }
        wifi_ap_record_t ap;
        error = esp_wifi_scan_get_ap_record(&ap);
        if (error == ESP_OK) keep_network(networks, count, &ap);
    }
    return error == ESP_OK;
}

static void scan_task(void *argument)
{
    (void)argument;
    scan_request_t request;
    for (;;) {
        if (xQueueReceive(scan_queue, &request, portMAX_DELAY) != pdPASS) continue;
        xTaskNotifyStateClear(NULL);
        uint32_t status = 1;
        const bool started = begin_scan();
        const bool done = started && xTaskNotifyWait(0, UINT32_MAX, &status,
                                                     pdMS_TO_TICKS(SCAN_COMPLETE_LIMIT_MS)) == pdTRUE;
        scan_network_t networks[MAX_SCAN_NETWORKS];
        size_t count = 0;
        bool success = done && status == 0 && collect_networks(networks, &count);

        xSemaphoreTake(wifi_lock, portMAX_DELAY);
        const bool draining = started && scan_phase == SCAN_RUNNING;
        if (draining) {
            // Wait for the stopped scan's event before letting another request start.
            scan_phase = SCAN_DRAINING;
            if (esp_wifi_scan_stop() == ESP_OK) esp_wifi_clear_ap_list();
        } else if (started) {
            esp_wifi_clear_ap_list();
        }
        xSemaphoreGive(wifi_lock);

        if (success) {
            for (size_t i = 0; i < count; ++i) {
                char ssid[SSID_BYTES * 2 + 1];
                char response[sizeof(ssid) + 20];
                encode_ssid(networks[i].ssid, networks[i].length, ssid);
                snprintf(response, sizeof(response), "AP %s %d %s", ssid,
                         (int)networks[i].rssi, networks[i].secured ? "SECURED" : "OPEN");
                if (!reply(request.nonce, response)) {
                    success = false;
                    break;
                }
            }
        }
        reply(request.nonce, success ? "DONE" : "ERROR SCAN_FAILED");

        if (!draining) {
            xSemaphoreTake(wifi_lock, portMAX_DELAY);
            finish_scan_locked();
            xSemaphoreGive(wifi_lock);
        }
    }
}

static void handle_line(char *line, bool invalid)
{
    const size_t prefix_length = sizeof(PREFIX) - 1;
    if (strncmp(line, PREFIX, prefix_length) != 0 ||
        strlen(line) < prefix_length + NONCE_CHARS + 1) return;
    char *nonce = line + prefix_length;
    for (size_t i = 0; i < NONCE_CHARS; ++i) {
        if (hex_digit(nonce[i]) < 0 || (nonce[i] >= 'A' && nonce[i] <= 'F')) return;
    }
    if (nonce[NONCE_CHARS] != ' ') return;
    nonce[NONCE_CHARS] = '\0';
    char *operation = nonce + NONCE_CHARS + 1;
    if (invalid) {
        reply(nonce, "ERROR FORMAT");
        return;
    }
    if (strcmp(operation, "GET") == 0) {
        reply_status(nonce);
        return;
    }
    if (strcmp(operation, "SCAN") == 0) {
        queue_scan(nonce);
        return;
    }
    if (strncmp(operation, "SET ", 4) != 0) {
        reply(nonce, "ERROR FORMAT");
        return;
    }
    char *ssid_hex = operation + 4;
    char *password_hex = strchr(ssid_hex, ' ');
    if (password_hex == NULL || strchr(password_hex + 1, ' ') != NULL) {
        reply(nonce, "ERROR FORMAT");
        return;
    }
    *password_hex++ = '\0';
    credentials_t candidate = {0};
    if (!decode_hex(ssid_hex, candidate.ssid, sizeof(candidate.ssid), &candidate.ssid_length) ||
        !valid_ssid(candidate.ssid, candidate.ssid_length)) {
        reply(nonce, "ERROR SSID");
        return;
    }
    if ((strcmp(password_hex, "-") != 0 &&
         !decode_hex(password_hex, candidate.password, sizeof(candidate.password), &candidate.password_length)) ||
        !valid_password(candidate.password, candidate.password_length)) {
        reply(nonce, "ERROR PASSWORD");
        return;
    }
    const esp_err_t error = save_credentials(&candidate);
    if (error != ESP_OK) {
        ESP_LOGE(TAG, "Wi-Fi credentials save failed: %s", esp_err_to_name(error));
        reply(nonce, "ERROR STORAGE");
        return;
    }
    if (reply(nonce, "SAVED") && uart_wait_tx_done(UART_NUM_0, pdMS_TO_TICKS(1000)) == ESP_OK) {
        vTaskDelay(pdMS_TO_TICKS(100));
        esp_restart();
    } else {
        ESP_LOGW(TAG, "Wi-Fi saved; UART acknowledgement failed, restart required");
    }
}

static void receive_task(void *argument)
{
    (void)argument;
    uint8_t input[64];
    char line[LINE_BYTES];
    size_t length = 0;
    bool invalid = false;
    for (;;) {
        const int count = uart_read_bytes(UART_NUM_0, input, sizeof(input), pdMS_TO_TICKS(100));
        for (int i = 0; i < count; ++i) {
            const uint8_t byte = input[i];
            if (byte == '\n') {
                if (length > 0 && line[length - 1] == '\r') --length;
                line[length] = '\0';
                handle_line(line, invalid || strchr(line, '\r') != NULL);
                length = 0;
                invalid = false;
            } else if (length + 1 >= sizeof(line) ||
                       (byte < 0x20 && byte != '\r') || byte > 0x7E) {
                invalid = true;
            } else {
                line[length++] = (char)byte;
            }
        }
    }
}

esp_err_t wifi_provision_start(void)
{
    wifi_lock = xSemaphoreCreateMutexStatic(&wifi_lock_storage);
    const esp_err_t load_error = load_credentials(&configured);
    if (load_error != ESP_OK) {
        load_build_defaults();
        if (load_error != ESP_ERR_NVS_NOT_FOUND) {
            ESP_LOGW(TAG, "Stored Wi-Fi configuration unavailable: %s", esp_err_to_name(load_error));
        }
    }
    if (!uart_is_driver_installed(UART_NUM_0)) {
        const esp_err_t error = uart_driver_install(UART_NUM_0, 512, 0, 0, NULL, 0);
        if (error != ESP_OK) return error;
    }
    uart_vfs_dev_use_driver(UART_NUM_0);
    scan_queue = xQueueCreate(1, sizeof(scan_request_t));
    if (scan_queue != NULL &&
        xTaskCreatePinnedToCore(scan_task, "wifi_scan", 4096, NULL, 2, &scanner, 0) != pdPASS) {
        vQueueDelete(scan_queue);
        scan_queue = NULL;
    }
    return xTaskCreatePinnedToCore(receive_task, "wifi_provision", 4096, NULL, 2, NULL, 0) == pdPASS
        ? ESP_OK : ESP_ERR_NO_MEM;
}

bool wifi_provision_station_config(wifi_config_t *config)
{
    if (configured.ssid_length == 0) return false;
    memset(config, 0, sizeof(*config));
    memcpy(config->sta.ssid, configured.ssid, configured.ssid_length);
    memcpy(config->sta.password, configured.password, configured.password_length);
    config->sta.pmf_cfg.capable = true;
    return true;
}

void wifi_provision_set_ip(uint32_t address)
{
    atomic_store_explicit(&current_ip, address, memory_order_relaxed);
}

void wifi_provision_wifi_started(void)
{
    xSemaphoreTake(wifi_lock, portMAX_DELAY);
    station_ready = true;
    xSemaphoreGive(wifi_lock);
}

void wifi_provision_request_connect(void)
{
    xSemaphoreTake(wifi_lock, portMAX_DELAY);
    connect_locked();
    xSemaphoreGive(wifi_lock);
}

void wifi_provision_scan_done(uint32_t status)
{
    xSemaphoreTake(wifi_lock, portMAX_DELAY);
    if (scan_phase == SCAN_RUNNING) {
        scan_phase = SCAN_COLLECTING;
        xTaskNotify(scanner, status, eSetValueWithOverwrite);
    } else if (scan_phase == SCAN_DRAINING) {
        esp_wifi_clear_ap_list();
        finish_scan_locked();
    }
    xSemaphoreGive(wifi_lock);
}
