#include <string.h>

#include "nvs.h"
#include "settings_store.h"

#define EXPORT __declspec(dllexport)

static unsigned char committed[128];
static unsigned char pending[128];
static size_t committed_size;
static size_t pending_size;
static int namespace_present;
static int blob_present;
static int counters[5]; /* opens, closes, gets, sets, commits */
static int open_error;
static int set_error;
static int commit_error;
static int get_failure_call;
static size_t resize_on_read;

EXPORT void test_mock_reset(void)
{
    memset(committed, 0, sizeof(committed));
    memset(pending, 0, sizeof(pending));
    memset(counters, 0, sizeof(counters));
    committed_size = pending_size = 0;
    namespace_present = blob_present = 0;
    open_error = set_error = commit_error = get_failure_call = 0;
    resize_on_read = 0;
}

EXPORT void test_mock_empty_namespace(void)
{
    namespace_present = 1;
}

EXPORT void test_mock_put(const void *bytes, size_t length)
{
    memcpy(committed, bytes, length);
    committed_size = length;
    namespace_present = blob_present = 1;
}

EXPORT size_t test_mock_copy(void *bytes, size_t capacity)
{
    memcpy(bytes, committed, committed_size < capacity ? committed_size : capacity);
    return committed_size;
}

EXPORT int test_mock_counter(unsigned index)
{
    return index < 5 ? counters[index] : -1;
}

EXPORT void test_mock_failures(int opening, int setting, int committing, int get_call)
{
    open_error = opening;
    set_error = setting;
    commit_error = committing;
    get_failure_call = get_call;
}

EXPORT void test_mock_resize_on_read(size_t length)
{
    resize_on_read = length;
}

esp_err_t nvs_open(const char *name, nvs_open_mode_t mode, nvs_handle_t *handle)
{
    if (strcmp(name, "diy_voice") != 0) return ESP_ERR_INVALID_ARG;
    if (open_error) return open_error;
    if (mode == NVS_READONLY && !namespace_present) return ESP_ERR_NVS_NOT_FOUND;
    namespace_present = 1;
    ++counters[0];
    *handle = 1;
    return ESP_OK;
}

esp_err_t nvs_get_blob(nvs_handle_t handle, const char *key, void *out, size_t *length)
{
    if (handle != 1 || strcmp(key, "settings") != 0) return ESP_ERR_INVALID_ARG;
    ++counters[2];
    if (counters[2] == get_failure_call) return ESP_FAIL;
    if (!blob_present) return ESP_ERR_NVS_NOT_FOUND;
    if (out == NULL) {
        *length = committed_size;
        return ESP_OK;
    }
    if (resize_on_read) {
        committed_size = resize_on_read;
        resize_on_read = 0;
    }
    if (*length < committed_size) {
        *length = committed_size;
        return ESP_ERR_NVS_INVALID_LENGTH;
    }
    memcpy(out, committed, committed_size);
    *length = committed_size;
    return ESP_OK;
}

esp_err_t nvs_set_blob(nvs_handle_t handle, const char *key, const void *bytes, size_t length)
{
    if (handle != 1 || strcmp(key, "settings") != 0 || length > sizeof(pending)) {
        return ESP_ERR_INVALID_ARG;
    }
    ++counters[3];
    if (set_error) return set_error;
    memcpy(pending, bytes, length);
    pending_size = length;
    return ESP_OK;
}

esp_err_t nvs_commit(nvs_handle_t handle)
{
    if (handle != 1) return ESP_ERR_INVALID_ARG;
    ++counters[4];
    if (commit_error) return commit_error;
    memcpy(committed, pending, pending_size);
    committed_size = pending_size;
    blob_present = 1;
    return ESP_OK;
}

void nvs_close(nvs_handle_t handle)
{
    if (handle == 1) ++counters[1];
    pending_size = 0;
}

EXPORT esp_err_t test_save(const voice_settings_t *settings)
{
    return settings_store_save(settings);
}

EXPORT esp_err_t test_load(voice_settings_t *settings)
{
    return settings_store_load(settings);
}

EXPORT size_t test_settings_size(void)
{
    return sizeof(voice_settings_t);
}

EXPORT size_t test_settings_offset(unsigned field)
{
    switch (field) {
    case 0: return offsetof(voice_settings_t, formant_semitones);
    case 1: return offsetof(voice_settings_t, natural_voice);
    case 2: return offsetof(voice_settings_t, processing);
    default: return (size_t)-1;
    }
}
