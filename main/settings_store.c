#include "settings_store.h"

#include <float.h>
#include <math.h>
#include <string.h>

#include "nvs.h"

enum {
    STORE_VERSION_LEGACY = 1,
    STORE_VERSION_PREVIOUS = 2,
    STORE_VERSION = 3,
    STORE_BYTES_LEGACY = 24,
    STORE_BYTES_PREVIOUS = 36,
    STORE_BYTES = 44,
    FLAG_MUTED = 1,
    FLAG_AGC = 2,
    FLAG_NOISE = 4,
    FLAG_NATURAL = 1,
};

static const char *STORE_NAMESPACE = "diy_voice";
static const char *STORE_KEY = "settings";

_Static_assert(sizeof(float) == sizeof(uint32_t) && FLT_RADIX == 2 &&
               FLT_MANT_DIG == 24 && FLT_MAX_EXP == 128,
               "Settings storage requires IEEE-754 binary32 floats");

static void write_u16(uint8_t *bytes, uint16_t value)
{
    bytes[0] = (uint8_t)value;
    bytes[1] = (uint8_t)(value >> 8);
}

static uint16_t read_u16(const uint8_t *bytes)
{
    return (uint16_t)bytes[0] | ((uint16_t)bytes[1] << 8);
}

static void write_float(uint8_t *bytes, float value)
{
    uint32_t bits;
    memcpy(&bits, &value, sizeof(bits));
    for (unsigned i = 0; i < sizeof(bits); ++i) {
        bytes[i] = (uint8_t)(bits >> (8 * i));
    }
}

static float read_float(const uint8_t *bytes)
{
    uint32_t bits = 0;
    for (unsigned i = 0; i < sizeof(bits); ++i) {
        bits |= (uint32_t)bytes[i] << (8 * i);
    }
    float value;
    memcpy(&value, &bits, sizeof(value));
    return value;
}

static int read_signed_byte(uint8_t byte)
{
    return byte < 128 ? (int)byte : (int)byte - 256;
}

static esp_err_t validate_settings(const voice_settings_t *settings, float max_pitch,
                                   int *pitch_tenths)
{
    if (settings == NULL || (unsigned)settings->mode >= VOICE_MODE_COUNT ||
        !isfinite(settings->gain) || settings->gain < 0.0f || settings->gain > 16.0f ||
        !isfinite(settings->robot_mix) || settings->robot_mix < 0.0f ||
        settings->robot_mix > 1.0f || !isfinite(settings->pitch_semitones) ||
        settings->pitch_semitones < -max_pitch || settings->pitch_semitones > max_pitch ||
        (unsigned)settings->tone_mode > 4 || !isfinite(settings->echo_mix) ||
        settings->echo_mix < 0.0f || settings->echo_mix > 0.65f ||
        !isfinite(settings->tremolo_mix) || settings->tremolo_mix < 0.0f ||
        settings->tremolo_mix > 0.35f || !isfinite(settings->formant_semitones) ||
        settings->formant_semitones < -6.0f || settings->formant_semitones > 6.0f) {
        return ESP_ERR_INVALID_ARG;
    }
    const mic_processing_config_t *processing = &settings->processing;
    if (processing->agc_target_dbfs < MIC_PROCESSING_AGC_TARGET_MIN_DBFS ||
        processing->agc_target_dbfs > MIC_PROCESSING_AGC_TARGET_MAX_DBFS ||
        processing->agc_max_gain_db < MIC_PROCESSING_AGC_MAX_GAIN_MIN_DB ||
        processing->agc_max_gain_db > MIC_PROCESSING_AGC_MAX_GAIN_MAX_DB ||
        processing->noise_threshold_dbfs < MIC_PROCESSING_NOISE_THRESHOLD_MIN_DBFS ||
        processing->noise_threshold_dbfs > MIC_PROCESSING_NOISE_THRESHOLD_MAX_DBFS ||
        processing->noise_attenuation_db < MIC_PROCESSING_NOISE_ATTENUATION_MIN_DB ||
        processing->noise_attenuation_db > MIC_PROCESSING_NOISE_ATTENUATION_MAX_DB) {
        return ESP_ERR_INVALID_ARG;
    }
    const float pitch = settings->pitch_semitones;
    const int tenths = (int)(pitch * 10.0f + (pitch >= 0.0f ? 0.5f : -0.5f));
    const float canonical = (float)tenths * 0.1f;
    const float tolerance = 2.0f * FLT_EPSILON * (fabsf(pitch) + 1.0f);
    if (fabsf(pitch - canonical) > tolerance ||
        (settings->mode == VOICE_DRY && tenths != 0) ||
        (settings->mode == VOICE_LOW && tenths != -40) ||
        (settings->mode == VOICE_HIGH && tenths != 40)) {
        return ESP_ERR_INVALID_ARG;
    }
    const float formant = settings->formant_semitones;
    const int formant_tenths = (int)(formant * 10.0f + (formant >= 0.0f ? 0.5f : -0.5f));
    const float formant_canonical = (float)formant_tenths * 0.1f;
    const float formant_tolerance = 2.0f * FLT_EPSILON * (fabsf(formant) + 1.0f);
    if (fabsf(formant - formant_canonical) > formant_tolerance) {
        return ESP_ERR_INVALID_ARG;
    }
    *pitch_tenths = tenths;
    return ESP_OK;
}

esp_err_t settings_store_save(const voice_settings_t *settings)
{
    int pitch_tenths;
    esp_err_t error = validate_settings(settings, 24.0f, &pitch_tenths);
    if (error != ESP_OK) {
        return error;
    }

    /* Shared offsets: magic[0..3], version[4..5], size[6..7], mode[8], flags[9],
     * pitch tenths[10..11], gain[12..15], robot mix[16..19], processing[20..23].
     * v2 adds tone mode[24..25], zero reserved[26..27], echo[28..31], tremolo[32..35].
     * v3 adds natural flag bit 0[36], zero reserved[37..39], formant[40..43].
     * All multi-byte values are little-endian. No C struct representation is saved.
     */
    uint8_t blob[STORE_BYTES] = {'D', 'V', 'C', 'S'};
    write_u16(blob + 4, STORE_VERSION);
    write_u16(blob + 6, STORE_BYTES);
    blob[8] = (uint8_t)settings->mode;
    blob[9] = (settings->muted ? FLAG_MUTED : 0) |
              (settings->processing.agc_enabled ? FLAG_AGC : 0) |
              (settings->processing.noise_enabled ? FLAG_NOISE : 0);
    write_u16(blob + 10, (uint16_t)pitch_tenths);
    write_float(blob + 12, settings->gain);
    write_float(blob + 16, settings->robot_mix);
    blob[20] = (uint8_t)settings->processing.agc_target_dbfs;
    blob[21] = (uint8_t)settings->processing.agc_max_gain_db;
    blob[22] = (uint8_t)settings->processing.noise_threshold_dbfs;
    blob[23] = (uint8_t)settings->processing.noise_attenuation_db;
    write_u16(blob + 24, (uint16_t)settings->tone_mode);
    write_float(blob + 28, settings->echo_mix);
    write_float(blob + 32, settings->tremolo_mix);
    blob[36] = settings->natural_voice ? FLAG_NATURAL : 0;
    write_float(blob + 40, settings->formant_semitones);

    nvs_handle_t handle;
    error = nvs_open(STORE_NAMESPACE, NVS_READWRITE, &handle);
    if (error != ESP_OK) {
        return error;
    }
    error = nvs_set_blob(handle, STORE_KEY, blob, sizeof(blob));
    if (error == ESP_OK) {
        error = nvs_commit(handle);
    }
    nvs_close(handle);
    return error;
}

esp_err_t settings_store_load(voice_settings_t *settings)
{
    if (settings == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    nvs_handle_t handle;
    esp_err_t error = nvs_open(STORE_NAMESPACE, NVS_READONLY, &handle);
    if (error != ESP_OK) {
        return error;
    }
    size_t length = 0;
    error = nvs_get_blob(handle, STORE_KEY, NULL, &length);
    if (error == ESP_OK && length != STORE_BYTES_LEGACY &&
        length != STORE_BYTES_PREVIOUS && length != STORE_BYTES) {
        error = ESP_ERR_INVALID_ARG;
    }
    uint8_t blob[STORE_BYTES];
    const size_t expected_length = length;
    if (error == ESP_OK) {
        error = nvs_get_blob(handle, STORE_KEY, blob, &length);
        if (error == ESP_ERR_NVS_INVALID_LENGTH ||
            (error == ESP_OK && length != expected_length)) {
            error = ESP_ERR_INVALID_ARG;
        }
    }
    nvs_close(handle);
    if (error != ESP_OK) {
        return error;
    }
    if (memcmp(blob, "DVCS", 4) != 0) {
        return ESP_ERR_INVALID_ARG;
    }
    const unsigned version = read_u16(blob + 4);
    if (version != STORE_VERSION_LEGACY && version != STORE_VERSION_PREVIOUS &&
        version != STORE_VERSION) {
        return ESP_ERR_INVALID_VERSION;
    }
    const bool legacy = version == STORE_VERSION_LEGACY;
    const bool has_natural = version == STORE_VERSION;
    const size_t format_length = legacy ? STORE_BYTES_LEGACY :
                                 has_natural ? STORE_BYTES : STORE_BYTES_PREVIOUS;
    if (length != format_length || read_u16(blob + 6) != format_length ||
        (blob[9] & ~(FLAG_MUTED | FLAG_AGC | FLAG_NOISE)) != 0 ||
        (!legacy && (blob[26] != 0 || blob[27] != 0)) ||
        (has_natural && ((blob[36] & ~FLAG_NATURAL) != 0 ||
                         blob[37] != 0 || blob[38] != 0 || blob[39] != 0))) {
        return ESP_ERR_INVALID_ARG;
    }

    const unsigned encoded_pitch = read_u16(blob + 10);
    const int pitch_tenths = encoded_pitch < 32768 ? (int)encoded_pitch
                                                  : (int)encoded_pitch - 65536;
    voice_settings_t decoded = {
        .mode = (voice_mode_t)blob[8],
        .muted = (blob[9] & FLAG_MUTED) != 0,
        .pitch_semitones = (float)pitch_tenths * 0.1f,
        .gain = read_float(blob + 12),
        .robot_mix = read_float(blob + 16),
        .tone_mode = legacy ? 0 : (int)read_u16(blob + 24),
        .echo_mix = legacy ? 0.0f : read_float(blob + 28),
        .tremolo_mix = legacy ? 0.0f : read_float(blob + 32),
        .formant_semitones = has_natural ? read_float(blob + 40) : 0.0f,
        .natural_voice = has_natural && (blob[36] & FLAG_NATURAL) != 0,
        .processing = {
            .agc_enabled = (blob[9] & FLAG_AGC) != 0,
            .noise_enabled = (blob[9] & FLAG_NOISE) != 0,
            .agc_target_dbfs = read_signed_byte(blob[20]),
            .agc_max_gain_db = blob[21],
            .noise_threshold_dbfs = read_signed_byte(blob[22]),
            .noise_attenuation_db = blob[23],
        },
        .revision = settings->revision,
    };
    int validated_pitch;
    const float max_pitch = legacy ? 6.0f : has_natural ? 24.0f : 12.0f;
    error = validate_settings(&decoded, max_pitch, &validated_pitch);
    if (error == ESP_OK) {
        *settings = decoded;
    }
    return error;
}
