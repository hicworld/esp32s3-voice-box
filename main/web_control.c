#include "web_control.h"

#include <ctype.h>
#include <inttypes.h>
#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "cJSON.h"
#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "esp_wifi_default.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "settings_store.h"
#include "wifi_provision.h"

enum {
    MAX_CONTROL_BYTES = 1024,
    AUDIO_ACTIVE_US = 500000,
    CLIP_LATCH_US = 1500000,
    SAVE_DELAY_MS = 2000,
    SAVE_RETRY_MS = 5000,
    PITCH_LIMIT = 24,
    FORMANT_LIMIT = 6,
};

typedef enum {
    STORAGE_DEFAULT, STORAGE_PENDING, STORAGE_SAVING, STORAGE_SAVED, STORAGE_ERROR,
} storage_status_t;

static const char *TAG = "voice_web";
static portMUX_TYPE state_lock = portMUX_INITIALIZER_UNLOCKED;
static voice_settings_t requested = {
    .mode = VOICE_DRY, .gain = 8.0f, .processing = MIC_PROCESSING_DEFAULTS,
};
static voice_settings_t applied = {
    .mode = VOICE_DRY, .gain = 8.0f, .processing = MIC_PROCESSING_DEFAULTS,
};
static voice_audio_report_t latest_audio = {
    .processing = {.input_dbfs = -96, .filtered_dbfs = -96, .output_dbfs = -96},
    .usb_dbfs = -96,
};
static uint32_t max_dsp_us;
static float output_peak;
static uint32_t capture_errors;
static int64_t last_audio_us;
static int64_t last_clip_us = -CLIP_LATCH_US;
static bool audio_reported;
static httpd_handle_t server;
static esp_netif_t *station_netif;
static bool started;
static bool settings_initialized;
static esp_err_t settings_init_result;
static uint32_t boot_id;
static TaskHandle_t storage_task;
static storage_status_t storage_status = STORAGE_DEFAULT;
static esp_err_t storage_error = ESP_OK;
static uint32_t saved_revision;
static uint32_t storage_commit_count;
static bool storage_dirty;
static int64_t settings_changed_us;
static int64_t storage_retry_us;
static bool have_saved_settings;
static voice_settings_t saved_settings;

extern const unsigned char index_html_start[] asm("_binary_index_html_start");
extern const unsigned char index_html_end[] asm("_binary_index_html_end");

voice_settings_t web_control_get_settings(void)
{
    portENTER_CRITICAL(&state_lock);
    voice_settings_t settings = requested;
    portEXIT_CRITICAL(&state_lock);
    return settings;
}

void web_control_report_audio(const voice_settings_t *settings,
                              const voice_audio_report_t *report)
{
    if (settings == NULL || report == NULL) {
        return;
    }
    const int64_t now = esp_timer_get_time();
    float peak = report->peak;
    if (!isfinite(peak) || peak < 0.0f) {
        peak = 0.0f;
    } else if (peak > 1.0f) {
        peak = 1.0f;
    }
    portENTER_CRITICAL(&state_lock);
    applied = *settings;
    latest_audio = *report;
    if (report->dsp_us > max_dsp_us) {
        max_dsp_us = report->dsp_us;
    }
    output_peak = peak;
    last_audio_us = now;
    audio_reported = true;
    if (report->clipped) {
        last_clip_us = now;
    }
    if (report->capture_error) {
        ++capture_errors;
    }
    portEXIT_CRITICAL(&state_lock);
}

static const char *mode_name(voice_mode_t mode)
{
    switch (mode) {
    case VOICE_LOW: return "low";
    case VOICE_HIGH: return "high";
    case VOICE_CUSTOM: return "custom";
    default: return "dry";
    }
}

static const char *storage_status_name(storage_status_t status)
{
    switch (status) {
    case STORAGE_PENDING: return "pending";
    case STORAGE_SAVING: return "saving";
    case STORAGE_SAVED: return "saved";
    case STORAGE_ERROR: return "error";
    default: return "default";
    }
}

static esp_err_t send_json_error(httpd_req_t *request, const char *status,
                                 const char *message, bool close_connection)
{
    httpd_resp_set_status(request, status);
    httpd_resp_set_type(request, "application/json");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    if (close_connection) {
        httpd_resp_set_hdr(request, "Connection", "close");
    }
    const esp_err_t result = httpd_resp_send(request, message, HTTPD_RESP_USE_STRLEN);
    return close_connection ? ESP_FAIL : result;
}

static int format_settings(char *buffer, size_t capacity, const voice_settings_t *settings)
{
    const mic_processing_config_t *processing = &settings->processing;
    return snprintf(buffer, capacity,
        "{\"mode\":\"%s\",\"gain\":%.9g,\"muted\":%s,"
        "\"pitch_semitones\":%.1f,\"robot_mix\":%.6g,"
        "\"tone_mode\":%d,\"echo_mix\":%.6g,\"tremolo_mix\":%.6g,"
        "\"natural_voice\":%s,\"formant_semitones\":%.1f,"
        "\"agc_enabled\":%s,\"noise_enabled\":%s,"
        "\"agc_target_dbfs\":%d,\"agc_max_gain_db\":%d,"
        "\"noise_threshold_dbfs\":%d,\"noise_attenuation_db\":%d}",
        mode_name(settings->mode), (double)settings->gain, settings->muted ? "true" : "false",
        (double)settings->pitch_semitones, (double)settings->robot_mix,
        settings->tone_mode, (double)settings->echo_mix, (double)settings->tremolo_mix,
        settings->natural_voice ? "true" : "false", (double)settings->formant_semitones,
        processing->agc_enabled ? "true" : "false", processing->noise_enabled ? "true" : "false",
        processing->agc_target_dbfs, processing->agc_max_gain_db,
        processing->noise_threshold_dbfs, processing->noise_attenuation_db);
}

static esp_err_t send_state(httpd_req_t *request)
{
    const int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&state_lock);
    const voice_settings_t target = requested;
    const voice_settings_t actual = applied;
    const bool active = audio_reported && now - last_audio_us <= AUDIO_ACTIVE_US;
    const float peak = active ? output_peak : 0.0f;
    const bool clipped = active && now - last_clip_us <= CLIP_LATCH_US;
    const uint32_t errors = capture_errors;
    const voice_audio_report_t audio = latest_audio;
    const uint32_t dsp_max_us = max_dsp_us;
    const storage_status_t persistence = storage_status;
    const esp_err_t persistence_error = storage_error;
    const uint32_t durable_revision = saved_revision;
    const uint32_t commit_count = storage_commit_count;
    portEXIT_CRITICAL(&state_lock);

    char target_json[512];
    char actual_json[512];
    const int target_length = format_settings(target_json, sizeof(target_json), &target);
    const int actual_length = format_settings(actual_json, sizeof(actual_json), &actual);
    if (target_length < 0 || (size_t)target_length >= sizeof(target_json) ||
        actual_length < 0 || (size_t)actual_length >= sizeof(actual_json)) {
        return ESP_FAIL;
    }
    const mic_processing_stats_t *stats = &audio.processing;
    char response[2560];
    const int length = snprintf(response, sizeof(response),
        "{\"settings\":%s,\"applied\":%s,"
        "\"limits\":{\"pitch_semitones\":%d,\"formant_semitones\":%d},"
        "\"revision\":%" PRIu32 ",\"applied_revision\":%" PRIu32 ","
        "\"audio_active\":%s,\"peak\":%.6f,\"clipped\":%s,"
        "\"capture_errors\":%" PRIu32 ","
        "\"boot_id\":\"%08" PRIx32 "\",\"uptime_ms\":%" PRIu64 ","
        "\"storage\":{\"status\":\"%s\",\"saved_revision\":%" PRIu32 ","
        "\"last_error\":\"%s\",\"delay_ms\":%d,\"commit_count\":%" PRIu32 "},"
        "\"processing\":{\"input_dbfs\":%.2f,\"filtered_dbfs\":%.2f,\"output_dbfs\":%.2f,"
        "\"agc_gain_db\":%.2f,\"noise_gain_db\":%.2f,\"limiter_gain_db\":%.2f,"
        "\"usb_dbfs\":%.2f,\"natural_f0_hz\":%.1f,\"natural_confidence\":%.3f,"
        "\"natural_voiced\":%s,"
        "\"last_us\":%" PRIu32 ",\"max_us\":%" PRIu32 ","
        "\"dsp_us\":%" PRIu32 ",\"dsp_max_us\":%" PRIu32 "}}",
        target_json, actual_json, PITCH_LIMIT, FORMANT_LIMIT,
        target.revision, actual.revision, active ? "true" : "false", (double)peak,
        clipped ? "true" : "false", errors,
        boot_id, (uint64_t)(now / 1000), storage_status_name(persistence),
        durable_revision, esp_err_to_name(persistence_error), SAVE_DELAY_MS, commit_count,
        (double)stats->input_dbfs, (double)stats->filtered_dbfs, (double)stats->output_dbfs,
        (double)stats->agc_gain_db, (double)stats->noise_gain_db, (double)audio.limiter_gain_db,
        (double)audio.usb_dbfs, (double)audio.natural.input_f0_hz,
        (double)audio.natural.voicing_confidence, audio.natural.voiced ? "true" : "false",
        stats->last_us, stats->max_us, audio.dsp_us, dsp_max_us);
    if (length < 0 || (size_t)length >= sizeof(response)) {
        return ESP_FAIL;
    }
    httpd_resp_set_type(request, "application/json");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    return httpd_resp_send(request, response, length);
}

static esp_err_t root_handler(httpd_req_t *request)
{
    httpd_resp_set_type(request, "text/html; charset=utf-8");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    return httpd_resp_send(request, (const char *)index_html_start,
                           index_html_end - index_html_start - 1);
}

static bool has_json_content_type(httpd_req_t *request)
{
    char content_type[96];
    if (httpd_req_get_hdr_value_str(request, "Content-Type", content_type,
                                    sizeof(content_type)) != ESP_OK) {
        return false;
    }
    char *parameters = strchr(content_type, ';');
    char *end = parameters != NULL ? parameters : content_type + strlen(content_type);
    while (end > content_type && isspace((unsigned char)end[-1])) {
        --end;
    }
    *end = '\0';
    return strcasecmp(content_type, "application/json") == 0;
}

/* cJSON accepts some non-JSON number spellings and embedded NUL strings. */
static bool valid_json_tokens(const char *body, size_t length)
{
    if (memchr(body, '\0', length) != NULL || strstr(body, "\\u0000") != NULL) {
        return false;
    }
    bool quoted = false;
    bool object_seen = false;
    for (size_t i = 0; i < length; ++i) {
        const unsigned char c = (unsigned char)body[i];
        if (quoted) {
            if (c < 0x20) {
                return false;
            }
            if (c == '\\') {
                ++i;
            } else if (c == '"') {
                quoted = false;
            }
        } else if (c == '"') {
            quoted = true;
        } else if (c == '[' || c == '{') {
            // The control schema contains one flat object of scalar values.
            if (c == '[' || object_seen) {
                return false;
            }
            object_seen = true;
        } else if (c == '-' || isdigit(c)) {
            size_t end = i;
            if (body[end] == '-') {
                ++end;
            }
            if (end >= length || !isdigit((unsigned char)body[end])) {
                return false;
            }
            if (body[end++] != '0') {
                while (end < length && isdigit((unsigned char)body[end])) {
                    ++end;
                }
            }
            if (end < length && body[end] == '.') {
                ++end;
                const size_t digits = end;
                while (end < length && isdigit((unsigned char)body[end])) {
                    ++end;
                }
                if (end == digits) {
                    return false;
                }
            }
            if (end < length && (body[end] == 'e' || body[end] == 'E')) {
                ++end;
                if (end < length && (body[end] == '+' || body[end] == '-')) {
                    ++end;
                }
                const size_t digits = end;
                while (end < length && isdigit((unsigned char)body[end])) {
                    ++end;
                }
                if (end == digits) {
                    return false;
                }
            }
            if (end < length && !isspace((unsigned char)body[end]) &&
                strchr(",}]", body[end]) == NULL) {
                return false;
            }
            i = end - 1;
        } else if (c < 0x20 && c != '\t' && c != '\r' && c != '\n') {
            return false;
        }
    }
    return !quoted;
}

typedef enum { VALUE_BOOL, VALUE_FLOAT, VALUE_INT, VALUE_MODE } control_value_type_t;

enum {
    SETTING_MODE, SETTING_GAIN, SETTING_MUTED, SETTING_PITCH, SETTING_ROBOT,
    SETTING_TONE, SETTING_ECHO, SETTING_TREMOLO,
    SETTING_FORMANT, SETTING_NATURAL,
    SETTING_AGC_ENABLED, SETTING_NOISE_ENABLED, SETTING_AGC_TARGET, SETTING_AGC_MAX,
    SETTING_NOISE_THRESHOLD, SETTING_NOISE_ATTENUATION, SETTING_COUNT,
};

typedef struct {
    const char *name;
    control_value_type_t type;
    size_t offset;
    size_t size;
    double minimum;
    double maximum;
} control_field_t;

#define CONTROL_FIELD(name, type, member, minimum, maximum) \
    {name, type, offsetof(voice_settings_t, member), \
     sizeof(((voice_settings_t *)0)->member), minimum, maximum}

static const control_field_t control_fields[SETTING_COUNT] = {
    [SETTING_MODE] = CONTROL_FIELD("mode", VALUE_MODE, mode, 0, 0),
    [SETTING_GAIN] = CONTROL_FIELD("gain", VALUE_FLOAT, gain, 0, 16),
    [SETTING_MUTED] = CONTROL_FIELD("muted", VALUE_BOOL, muted, 0, 1),
    [SETTING_PITCH] = CONTROL_FIELD("pitch_semitones", VALUE_FLOAT, pitch_semitones, -PITCH_LIMIT, PITCH_LIMIT),
    [SETTING_ROBOT] = CONTROL_FIELD("robot_mix", VALUE_FLOAT, robot_mix, 0, 1),
    [SETTING_TONE] = CONTROL_FIELD("tone_mode", VALUE_INT, tone_mode, 0, 4),
    [SETTING_ECHO] = CONTROL_FIELD("echo_mix", VALUE_FLOAT, echo_mix, 0, 0.65),
    [SETTING_TREMOLO] = CONTROL_FIELD("tremolo_mix", VALUE_FLOAT, tremolo_mix, 0, 0.35),
    [SETTING_FORMANT] = CONTROL_FIELD("formant_semitones", VALUE_FLOAT, formant_semitones, -FORMANT_LIMIT, FORMANT_LIMIT),
    [SETTING_NATURAL] = CONTROL_FIELD("natural_voice", VALUE_BOOL, natural_voice, 0, 1),
    [SETTING_AGC_ENABLED] = CONTROL_FIELD("agc_enabled", VALUE_BOOL, processing.agc_enabled, 0, 1),
    [SETTING_NOISE_ENABLED] = CONTROL_FIELD("noise_enabled", VALUE_BOOL, processing.noise_enabled, 0, 1),
    [SETTING_AGC_TARGET] = CONTROL_FIELD("agc_target_dbfs", VALUE_INT, processing.agc_target_dbfs, -36, -12),
    [SETTING_AGC_MAX] = CONTROL_FIELD("agc_max_gain_db", VALUE_INT, processing.agc_max_gain_db, 0, 24),
    [SETTING_NOISE_THRESHOLD] = CONTROL_FIELD("noise_threshold_dbfs", VALUE_INT, processing.noise_threshold_dbfs, -72, -30),
    [SETTING_NOISE_ATTENUATION] = CONTROL_FIELD("noise_attenuation_db", VALUE_INT, processing.noise_attenuation_db, 0, 24),
};

#undef CONTROL_FIELD

static bool parse_control_value(const cJSON *item, const control_field_t *field,
                                voice_settings_t *patch)
{
    void *destination = (uint8_t *)patch + field->offset;
    if (field->type == VALUE_MODE) {
        if (!cJSON_IsString(item)) return false;
        for (voice_mode_t mode = VOICE_DRY; mode < VOICE_MODE_COUNT; ++mode) {
            if (strcmp(item->valuestring, mode_name(mode)) == 0) {
                memcpy(destination, &mode, sizeof(mode));
                return true;
            }
        }
        return false;
    }
    if (field->type == VALUE_BOOL) {
        if (!cJSON_IsBool(item)) return false;
        const bool value = cJSON_IsTrue(item);
        memcpy(destination, &value, sizeof(value));
        return true;
    }
    if (!cJSON_IsNumber(item) || !isfinite(item->valuedouble) ||
        item->valuedouble < field->minimum || item->valuedouble > field->maximum) {
        return false;
    }
    if (field->type == VALUE_INT) {
        if (floor(item->valuedouble) != item->valuedouble) return false;
        const int value = (int)item->valuedouble;
        memcpy(destination, &value, sizeof(value));
    } else {
        // Normalize negative zero so repeated scalar patches stay idempotent.
        float value = item->valuedouble == 0 ? 0.0f : (float)item->valuedouble;
        if (field == &control_fields[SETTING_PITCH] || field == &control_fields[SETTING_FORMANT]) {
            const int tenths = (int)(value * 10.0f + (value >= 0.0f ? 0.5f : -0.5f));
            value = (float)tenths * 0.1f;
        }
        memcpy(destination, &value, sizeof(value));
    }
    return true;
}

static float preset_pitch(voice_mode_t mode)
{
    if (mode == VOICE_LOW) return -4.0f;
    if (mode == VOICE_HIGH) return 4.0f;
    return 0.0f;
}

static bool settings_equal(const voice_settings_t *left, const voice_settings_t *right)
{
    for (size_t i = 0; i < SETTING_COUNT; ++i) {
        const control_field_t *field = &control_fields[i];
        if (memcmp((const uint8_t *)left + field->offset,
                   (const uint8_t *)right + field->offset, field->size) != 0) {
            return false;
        }
    }
    return true;
}

/* Flash writes stay out of the HTTP handler and the real-time audio callback. */
static void save_settings_task(void *context)
{
    (void)context;
    for (;;) {
        TickType_t wait_ticks = portMAX_DELAY;
        bool write_snapshot = false;
        voice_settings_t snapshot = {0};
        const int64_t now = esp_timer_get_time();
        portENTER_CRITICAL(&state_lock);
        if (storage_dirty) {
            int64_t deadline = settings_changed_us + SAVE_DELAY_MS * 1000LL;
            if (storage_retry_us > deadline) deadline = storage_retry_us;
            if (now < deadline) {
                wait_ticks = pdMS_TO_TICKS((uint32_t)((deadline - now + 999) / 1000));
                if (wait_ticks == 0) wait_ticks = 1;
            } else if (have_saved_settings && settings_equal(&requested, &saved_settings)) {
                // Returning a slider to its durable value needs no Flash write.
                saved_revision = requested.revision;
                storage_dirty = false;
                storage_status = STORAGE_SAVED;
                storage_error = ESP_OK;
                storage_retry_us = 0;
            } else {
                snapshot = requested;
                storage_status = STORAGE_SAVING;
                write_snapshot = true;
            }
        }
        portEXIT_CRITICAL(&state_lock);

        if (write_snapshot) {
            const esp_err_t error = settings_store_save(&snapshot);
            portENTER_CRITICAL(&state_lock);
            storage_error = error;
            if (error == ESP_OK) {
                ++storage_commit_count;
                saved_settings = snapshot;
                have_saved_settings = true;
                storage_retry_us = 0;
                storage_dirty = !settings_equal(&requested, &snapshot);
                saved_revision = storage_dirty ? snapshot.revision : requested.revision;
                storage_status = storage_dirty ? STORAGE_PENDING : STORAGE_SAVED;
            } else {
                // NVS may have written before reporting failure; force a new
                // commit even if controls return to the previously saved value.
                have_saved_settings = false;
                storage_dirty = true;
                storage_status = STORAGE_ERROR;
                storage_retry_us = esp_timer_get_time() + SAVE_RETRY_MS * 1000LL;
            }
            portEXIT_CRITICAL(&state_lock);
            if (error != ESP_OK) {
                ESP_LOGE(TAG, "Settings save failed: %s; retrying after %d ms",
                         esp_err_to_name(error), SAVE_RETRY_MS);
            }
            continue;
        }
        ulTaskNotifyTake(pdTRUE, wait_ticks);
    }
}

esp_err_t web_control_init_settings(void)
{
    // Startup-only: app_main invokes this before starting any audio tasks.
    if (settings_initialized) return settings_init_result;
    settings_initialized = true;
    boot_id = esp_random();
    settings_init_result = nvs_flash_init();
    if (settings_init_result != ESP_OK) {
        storage_status = STORAGE_ERROR;
        storage_error = settings_init_result;
        ESP_LOGE(TAG, "NVS init failed: %s; using audio defaults, NVS retained",
                 esp_err_to_name(settings_init_result));
        return settings_init_result;
    }

    voice_settings_t restored = requested;
    const esp_err_t load_error = settings_store_load(&restored);
    if (load_error == ESP_OK) {
        requested = restored;
        applied = restored;
        saved_settings = restored;
        have_saved_settings = true;
        saved_revision = restored.revision;
        storage_status = STORAGE_SAVED;
        ESP_LOGI(TAG, "Restored saved audio settings from NVS");
    } else if (load_error == ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGI(TAG, "No saved audio settings; using defaults");
    } else {
        storage_status = STORAGE_ERROR;
        storage_error = load_error;
        ESP_LOGE(TAG, "Saved settings unavailable: %s; using defaults, record retained",
                 esp_err_to_name(load_error));
    }
    if (xTaskCreatePinnedToCore(save_settings_task, "settings_save", 4096, NULL, 2,
                                &storage_task, 0) != pdPASS) {
        storage_task = NULL;
        portENTER_CRITICAL(&state_lock);
        storage_status = STORAGE_ERROR;
        storage_error = ESP_ERR_NO_MEM;
        portEXIT_CRITICAL(&state_lock);
        ESP_LOGE(TAG, "Could not start settings save task");
    }
    return ESP_OK;
}

static esp_err_t control_handler(httpd_req_t *request)
{
    if (!has_json_content_type(request)) {
        return send_json_error(request, "415 Unsupported Media Type",
            "{\"error\":\"Content-Type must be application/json\"}", true);
    }
    if (request->content_len == 0 || request->content_len > MAX_CONTROL_BYTES) {
        return send_json_error(request, request->content_len == 0 ?
            "400 Bad Request" : "413 Payload Too Large",
            "{\"error\":\"JSON body must contain 1 to 1024 bytes\"}", true);
    }

    char body[MAX_CONTROL_BYTES + 1];
    size_t received = 0;
    while (received < request->content_len) {
        int count = httpd_req_recv(request, body + received, request->content_len - received);
        if (count <= 0) {
            return send_json_error(request, count == HTTPD_SOCK_ERR_TIMEOUT ?
                "408 Request Timeout" : "400 Bad Request",
                "{\"error\":\"Could not read complete JSON body\"}", true);
        }
        received += count;
    }
    body[received] = '\0';
    cJSON *json = valid_json_tokens(body, received) ?
        cJSON_ParseWithLengthOpts(body, received + 1, NULL, true) : NULL;
    if (!cJSON_IsObject(json)) {
        cJSON_Delete(json);
        return send_json_error(request, "400 Bad Request",
            "{\"error\":\"Expected a JSON object\"}", false);
    }

    uint32_t fields = 0;
    voice_settings_t patch = {0};
    const cJSON *item;
    bool valid = true;
    cJSON_ArrayForEach(item, json) {
        size_t index = 0;
        while (index < SETTING_COUNT && strcmp(item->string, control_fields[index].name) != 0) {
            ++index;
        }
        if (index == SETTING_COUNT || (fields & (1u << index)) != 0 ||
            !parse_control_value(item, &control_fields[index], &patch)) {
            valid = false;
            break;
        }
        fields |= 1u << index;
    }
    cJSON_Delete(json);
    const bool has_mode = (fields & (1u << SETTING_MODE)) != 0;
    const bool has_pitch = (fields & (1u << SETTING_PITCH)) != 0;
    if (has_mode && has_pitch && patch.mode != VOICE_CUSTOM &&
        patch.pitch_semitones != preset_pitch(patch.mode)) {
        valid = false;
    }
    if (!valid) {
        return send_json_error(request, "400 Bad Request",
            "{\"error\":\"Unknown, duplicate, invalid or conflicting control fields\"}",
            false);
    }

    bool changed = false;
    portENTER_CRITICAL(&state_lock);
    voice_settings_t next = requested;
    for (size_t i = 0; i < SETTING_COUNT; ++i) {
        if ((fields & (1u << i)) != 0) {
            const control_field_t *field = &control_fields[i];
            memcpy((uint8_t *)&next + field->offset,
                   (const uint8_t *)&patch + field->offset, field->size);
        }
    }
    if (has_mode && next.mode != VOICE_CUSTOM) {
        next.pitch_semitones = preset_pitch(next.mode);
    } else if (has_pitch && !has_mode) {
        next.mode = VOICE_CUSTOM;
    }
    if (!settings_equal(&next, &requested)) {
        next.revision = requested.revision + 1;
        requested = next;
        settings_changed_us = esp_timer_get_time();
        storage_dirty = true;
        storage_status = storage_task != NULL ? STORAGE_PENDING : STORAGE_ERROR;
        changed = true;
    }
    portEXIT_CRITICAL(&state_lock);
    if (changed && storage_task != NULL) xTaskNotifyGive(storage_task);
    return send_state(request);
}

static esp_err_t start_http_server(void)
{
    if (server != NULL) {
        return ESP_OK;
    }
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.stack_size = 8192;
    config.core_id = 0;
    config.lru_purge_enable = true;
    config.recv_wait_timeout = 3;
    esp_err_t error = httpd_start(&server, &config);
    if (error != ESP_OK) {
        server = NULL;
        return error;
    }
    const httpd_uri_t routes[] = {
        {.uri = "/", .method = HTTP_GET, .handler = root_handler},
        {.uri = "/api/state", .method = HTTP_GET, .handler = send_state},
        {.uri = "/api/control", .method = HTTP_POST, .handler = control_handler},
    };
    for (size_t i = 0; i < sizeof(routes) / sizeof(routes[0]); ++i) {
        error = httpd_register_uri_handler(server, &routes[i]);
        if (error != ESP_OK) {
            httpd_stop(server);
            server = NULL;
            return error;
        }
    }
    return ESP_OK;
}

static void wifi_event(void *context, esp_event_base_t base, int32_t id, void *data)
{
    (void)context;
    if (base == WIFI_EVENT && (id == WIFI_EVENT_STA_START ||
                               id == WIFI_EVENT_STA_DISCONNECTED)) {
        if (id == WIFI_EVENT_STA_DISCONNECTED) {
            wifi_provision_set_ip(0);
            const wifi_event_sta_disconnected_t *event = data;
            ESP_LOGW(TAG, "Wi-Fi disconnected (reason %u)", event->reason);
        }
        wifi_provision_request_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_SCAN_DONE) {
        const wifi_event_sta_scan_done_t *event = data;
        wifi_provision_scan_done(event->status);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *event = data;
        wifi_provision_set_ip(event->ip_info.ip.addr);
        ESP_LOGI(TAG, "Wi-Fi connected, local IP " IPSTR, IP2STR(&event->ip_info.ip));
        const esp_err_t error = start_http_server();
        if (error == ESP_OK) {
            ESP_LOGI(TAG, "Open http://" IPSTR " on the same Wi-Fi", IP2STR(&event->ip_info.ip));
        } else {
            ESP_LOGE(TAG, "Web server startup failed: %s", esp_err_to_name(error));
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_LOST_IP) {
        wifi_provision_set_ip(0);
    }
}

esp_err_t web_control_start(void)
{
    if (started) {
        return ESP_OK;
    }
    wifi_config_t wifi_config;
    const bool configured = wifi_provision_station_config(&wifi_config);
    esp_err_t error = web_control_init_settings();
    if (error != ESP_OK) {
        ESP_LOGE(TAG, "NVS init failed: %s. Inspect NVS before restarting Wi-Fi setup.",
                 esp_err_to_name(error));
        return error;
    }
    error = esp_netif_init();
    if (error != ESP_OK) {
        return error;
    }
    bool own_event_loop = false;
    bool wifi_initialized = false;
    esp_event_handler_instance_t wifi_handler = NULL;
    esp_event_handler_instance_t ip_handler = NULL;
    error = esp_event_loop_create_default();
    if (error == ESP_OK) {
        own_event_loop = true;
    } else if (error != ESP_ERR_INVALID_STATE) {
        return error;
    }

    const esp_netif_config_t netif_config = ESP_NETIF_DEFAULT_WIFI_STA();
    station_netif = esp_netif_new(&netif_config);
    if (station_netif == NULL) {
        error = ESP_ERR_NO_MEM;
        goto failure;
    }
    error = esp_netif_attach_wifi_station(station_netif);
    if (error != ESP_OK) goto failure;
    error = esp_wifi_set_default_wifi_sta_handlers();
    if (error != ESP_OK) goto failure;
    error = esp_netif_set_hostname(station_netif, "diy-voice");
    if (error != ESP_OK) goto failure;

    wifi_init_config_t init_config = WIFI_INIT_CONFIG_DEFAULT();
    error = esp_wifi_init(&init_config);
    if (error != ESP_OK) goto failure;
    wifi_initialized = true;
    error = esp_wifi_set_storage(WIFI_STORAGE_RAM);
    if (error != ESP_OK) goto failure;
    error = esp_wifi_set_mode(WIFI_MODE_STA);
    if (error != ESP_OK) goto failure;
    if (configured) {
        error = esp_wifi_set_config(WIFI_IF_STA, &wifi_config);
        if (error != ESP_OK) goto failure;
    }
    error = esp_wifi_set_ps(WIFI_PS_NONE);
    if (error != ESP_OK) goto failure;
    error = esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                               wifi_event, NULL, &wifi_handler);
    if (error != ESP_OK) goto failure;
    error = esp_event_handler_instance_register(IP_EVENT, ESP_EVENT_ANY_ID,
                                               wifi_event, NULL, &ip_handler);
    if (error != ESP_OK) goto failure;
    error = esp_wifi_start();
    if (error != ESP_OK) goto failure;
    wifi_provision_wifi_started();
    started = true;
    if (configured) {
        ESP_LOGI(TAG, "Joining configured Wi-Fi as diy-voice. The web URL appears after DHCP.");
    } else {
        ESP_LOGI(TAG, "Wi-Fi is ready to scan. Use the UART provisioning panel to set a network.");
    }
    return ESP_OK;

failure:
    if (wifi_handler != NULL) {
        esp_event_handler_instance_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_handler);
    }
    if (ip_handler != NULL) {
        esp_event_handler_instance_unregister(IP_EVENT, ESP_EVENT_ANY_ID, ip_handler);
    }
    if (wifi_initialized) {
        esp_wifi_stop();
        esp_wifi_deinit();
    }
    if (station_netif != NULL) {
        esp_netif_destroy_default_wifi(station_netif);
        station_netif = NULL;
    }
    if (own_event_loop) {
        esp_event_loop_delete_default();
    }
    ESP_LOGE(TAG, "Wi-Fi setup failed: %s", esp_err_to_name(error));
    return error;
}
