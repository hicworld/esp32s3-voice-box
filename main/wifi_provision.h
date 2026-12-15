#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "esp_wifi.h"

/* Call after NVS initialization, even when Wi-Fi has no configured network. */
esp_err_t wifi_provision_start(void);

/* Read the startup configuration selected from NVS or the build defaults. */
bool wifi_provision_station_config(wifi_config_t *config);

/* Network-byte-order IPv4 from the STA event, or zero when disconnected. */
void wifi_provision_set_ip(uint32_t address);

/* Wi-Fi event/start hooks serialize reconnects with the UART scanner. */
void wifi_provision_wifi_started(void);
void wifi_provision_request_connect(void);
void wifi_provision_scan_done(uint32_t status);
