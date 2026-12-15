#pragma once

#include "esp_err.h"
#include "web_control.h"

/* The caller initializes NVS first and serializes saves from its control task.
 * Load changes audio settings only after a complete, validated read. It preserves
 * the caller's revision. NOT_FOUND, INVALID_VERSION, INVALID_ARG, and NVS errors
 * leave the destination untouched. v1/24-byte and v2/36-byte records default the
 * natural-voice switch to false and formant shift to zero. v1 also defaults the
 * three v2 effects to zero. Loading never rewrites a record or erases NVS.
 */
esp_err_t settings_store_load(voice_settings_t *settings);

/* Save one explicit v3/44-byte blob and commit it. Success requires both operations. */
esp_err_t settings_store_save(const voice_settings_t *settings);
