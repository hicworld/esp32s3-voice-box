#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <math.h>

#include "driver/i2s_std.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "sdkconfig.h"
#include "usb_device_uac.h"
#include "voice_effect.h"
#include "natural_voice.h"
#include "mic_dc_filter.h"
#include "web_control.h"
#include "wifi_provision.h"

enum {
    SAMPLE_RATE = 48000,
    MIC_FRAMES = SAMPLE_RATE * CONFIG_UAC_MIC_INTERVAL_MS / 1000,
    I2S_SLOTS = 2,
};

static const char *TAG = "diy_voice";
static i2s_chan_handle_t mic_rx;
static int32_t raw_i2s[MIC_FRAMES * I2S_SLOTS];
static int16_t pcm[MIC_FRAMES];
static float gained_pcm[MIC_FRAMES];
static float current_gain = 8.0f;
static float current_mute_gain = 1.0f;
static float limiter_gain = 1.0f;

static void init_microphone(void)
{
    i2s_chan_config_t channel = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_AUTO, I2S_ROLE_MASTER);
    channel.dma_desc_num = 4;
    channel.dma_frame_num = 240;
    ESP_ERROR_CHECK(i2s_new_channel(&channel, NULL, &mic_rx));

    // INMP441 needs two 32-bit Philips slots even with only one mic.
    const i2s_std_config_t standard = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(SAMPLE_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(
            I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = GPIO_NUM_13,
            .ws = GPIO_NUM_14,
            .dout = I2S_GPIO_UNUSED,
            .din = GPIO_NUM_15,
        },
    };
    ESP_ERROR_CHECK(i2s_channel_init_std_mode(mic_rx, &standard));
    ESP_ERROR_CHECK(i2s_channel_enable(mic_rx));
}

// Espressif calls this from its microphone task once per audio block.
static esp_err_t usb_microphone_read(uint8_t *buffer, size_t len, size_t *bytes_read,
                                    void *context)
{
    (void)context;
    const size_t frames = len / sizeof(pcm[0]);
    if (frames == 0 || frames > MIC_FRAMES || len % sizeof(pcm[0]) != 0) {
        return ESP_ERR_INVALID_SIZE;
    }

    const voice_settings_t settings = web_control_get_settings();
    size_t raw_bytes = 0;
    esp_err_t err = i2s_channel_read(mic_rx, raw_i2s,
                                    frames * I2S_SLOTS * sizeof(raw_i2s[0]),
                                    &raw_bytes, 20);
    const size_t captured = raw_bytes / (I2S_SLOTS * sizeof(raw_i2s[0]));
    const int64_t dsp_start = esp_timer_get_time();
    bool input_clipped = false;
    for (size_t i = 0; i < frames; ++i) {
        // L/R is wired low, so the left slot contains the signed sample.
        const int32_t sample = i < captured ? raw_i2s[i * I2S_SLOTS] >> 16 : 0;
        input_clipped = input_clipped || sample >= 32760 || sample <= -32760;
        pcm[i] = (int16_t)sample;
    }

    // Remove sensor DC/subsonic drift before gain, independently of the soft gate.
    mic_dc_filter_run(pcm, frames);
    // Apply the optional 80 Hz high-pass, soft gate and AGC.
    mic_processing_set(&settings.processing);
    mic_processing_run(pcm, frames);
    natural_voice_process(pcm, frames, settings.pitch_semitones,
                          settings.formant_semitones, settings.natural_voice);
    voice_effect_process_full(pcm, frames,
                              settings.natural_voice ? 0.0f : settings.pitch_semitones,
                              settings.robot_mix,
                              settings.tone_mode, settings.echo_mix, settings.tremolo_mix);

    const float gain_step = (settings.gain - current_gain) / (float)frames;
    float block_peak = 0.0f;
    for (size_t i = 0; i < frames; ++i) {
        current_gain += gain_step;
        gained_pcm[i] = (float)pcm[i] * current_gain;
        block_peak = fmaxf(block_peak, fabsf(gained_pcm[i]));
    }
    current_gain = settings.gain;
    const float required_gain = block_peak > 29204.0f ? 29204.0f / block_peak : 1.0f;
    if (required_gain < limiter_gain) {
        limiter_gain = required_gain;
    } else {
        limiter_gain = fminf(required_gain, limiter_gain + 0.02f);
    }
    const float mute_target = settings.muted ? 0.0f : 1.0f;
    const float mute_step = (mute_target - current_mute_gain) / (float)frames;
    float peak = 0.0f;
    float usb_energy = 0.0f;
    for (size_t i = 0; i < frames; ++i) {
        current_mute_gain += mute_step;
        current_mute_gain = fminf(1.0f, fmaxf(0.0f, current_mute_gain));
        pcm[i] = (int16_t)(gained_pcm[i] * limiter_gain * current_mute_gain);
        usb_energy += (float)pcm[i] * (float)pcm[i];
        peak = fmaxf(peak, fabsf((float)pcm[i]) / 32768.0f);
    }
    current_mute_gain = mute_target;
    const voice_audio_report_t report = {
        .peak = peak,
        .clipped = input_clipped || limiter_gain < 0.999f,
        .capture_error = err != ESP_OK || captured != frames,
        .processing = mic_processing_get_stats(),
        .limiter_gain_db = 20.0f * log10f(limiter_gain),
        .dsp_us = (uint32_t)(esp_timer_get_time() - dsp_start),
        .usb_dbfs = usb_energy > 0.0f ? fmaxf(-96.0f,
            10.0f * log10f(usb_energy / ((float)frames * 32768.0f * 32768.0f))) : -96.0f,
        .natural = natural_voice_get_stats(),
    };
    web_control_report_audio(&settings, &report);
    memcpy(buffer, pcm, len);
    *bytes_read = len;
    return ESP_OK;
}

void app_main(void)
{
    const esp_err_t settings_error = web_control_init_settings();
    if (settings_error != ESP_OK) {
        ESP_LOGE(TAG, "Settings initialization failed: %s", esp_err_to_name(settings_error));
    }
    const voice_settings_t boot_settings = web_control_get_settings();
    current_gain = boot_settings.gain;
    current_mute_gain = boot_settings.muted ? 0.0f : 1.0f;
    mic_dc_filter_reset();
    mic_processing_reset();
    voice_effect_reset();
    natural_voice_reset();
    init_microphone();

    uac_device_config_t usb = {
        .input_cb = usb_microphone_read,
    };
    ESP_ERROR_CHECK(uac_device_init(&usb));
    ESP_LOGI(TAG, "USB microphone ready.");
    const esp_err_t provision_error = wifi_provision_start();
    if (provision_error != ESP_OK) {
        ESP_LOGE(TAG, "UART Wi-Fi provisioning startup failed: %s", esp_err_to_name(provision_error));
    }
    esp_err_t err = web_control_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Web control startup failed: %s", esp_err_to_name(err));
    }
}
