#include "es8311_input_board.h"

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "driver/i2s_std.h"
#include "esp_check.h"
#include "esp_codec_dev.h"
#include "esp_codec_dev_defaults.h"
#include "esp_log.h"
#include "esp_idf_version.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_heap_caps.h"

static const char *TAG = "audio_feedback";

/* Optional hook the app sets to start the boot animation right as playback
 * begins, so the boot sound and animation stay in sync. */
void (*g_boot_cue_start_hook)(void) = NULL;

#define FEEDBACK_SAMPLE_RATE 16000
#define FEEDBACK_CHANNELS 2
#define FEEDBACK_CHUNK_FRAMES 512
#define FEEDBACK_DURATION_SEC 2.60f
#define FEEDBACK_TWO_PI 6.283185307179586f

static int s_cue_volume_percent = 100;  /* 0..100, applies to record/short cues */

static i2s_chan_handle_t s_tx_handle;
static esp_codec_dev_handle_t s_codec;
static const audio_codec_ctrl_if_t *s_ctrl_if;
static const audio_codec_data_if_t *s_data_if;
static const audio_codec_gpio_if_t *s_gpio_if;
static const audio_codec_if_t *s_codec_if;

/* Fast attack + smooth exponential decay, for a gentle bell-like note. */
static float note_env(float t, float start, float attack, float decay)
{
    if (t < start) {
        return 0.0f;
    }
    const float dt = t - start;
    return fminf(1.0f, dt / attack) * expf(-decay * dt);
}

/* A short, clean rising arpeggio (G5 -> C6 -> E6). Pure sine tones kept well
 * above the tiny speaker's low-frequency resonance, so it chimes instead of
 * buzzing like the old 110/220 Hz drone. */
static int16_t feedback_sample(float t)
{
    static const struct { float freq; float start; float amp; } kNotes[] = {
        { 783.99f, 0.00f, 0.16f },  /* G5 */
        { 1046.50f, 0.90f, 0.15f }, /* C6 */
        { 1318.51f, 1.80f, 0.14f }, /* E6 (final, rings out) */
    };
    float sample = 0.0f;
    for (size_t i = 0; i < sizeof(kNotes) / sizeof(kNotes[0]); ++i) {
        const float e = note_env(t, kNotes[i].start, 0.020f, 1.5f);
        if (e <= 0.0f) {
            continue;
        }
        sample += kNotes[i].amp * e * sinf(FEEDBACK_TWO_PI * kNotes[i].freq * t);
        /* A touch of octave shimmer for warmth, still gentle on the speaker. */
        sample += kNotes[i].amp * 0.12f * e *
                  sinf(FEEDBACK_TWO_PI * kNotes[i].freq * 2.0f * t);
    }

    /* Gentle global fade-out so the tail ends cleanly instead of being cut. */
    const float fade_len = 0.50f;
    const float fade_start = FEEDBACK_DURATION_SEC - fade_len;
    if (t > fade_start) {
        float fade = (FEEDBACK_DURATION_SEC - t) / fade_len;
        if (fade < 0.0f) {
            fade = 0.0f;
        }
        sample *= fade;
    }

    if (sample > 1.0f) {
        sample = 1.0f;
    } else if (sample < -1.0f) {
        sample = -1.0f;
    }
    return (int16_t)(sample * 32767.0f);
}

static esp_err_t init_output(const es8311_input_board_t *config, uint32_t sample_rate,
                             bool small_dma)
{
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(config->i2s_port, I2S_ROLE_MASTER);
    chan_cfg.auto_clear = true;
    /* Boot cue needs a large DMA buffer to survive bring-up; short record cues
     * use a small one because internal RAM is already tight by then. */
    chan_cfg.dma_desc_num = small_dma ? 3 : 8;
    chan_cfg.dma_frame_num = small_dma ? 256 : 1024;
    ESP_RETURN_ON_ERROR(i2s_new_channel(&chan_cfg, &s_tx_handle, NULL),
                        TAG, "create i2s tx channel");

    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(sample_rate),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT,
                                                        I2S_SLOT_MODE_STEREO),
        .gpio_cfg = config->pins,
    };
    std_cfg.clk_cfg.mclk_multiple = I2S_MCLK_MULTIPLE_256;

    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_tx_handle, &std_cfg),
                        TAG, "init i2s tx");
    ESP_RETURN_ON_ERROR(i2s_channel_enable(s_tx_handle), TAG, "enable i2s tx");

    audio_codec_i2c_cfg_t i2c_cfg = {
        .port = config->i2c_port,
        .addr = ES8311_CODEC_DEFAULT_ADDR,
        .bus_handle = config->bus,
    };
    s_ctrl_if = audio_codec_new_i2c_ctrl(&i2c_cfg);
    ESP_RETURN_ON_FALSE(s_ctrl_if != NULL, ESP_ERR_NO_MEM, TAG, "create codec i2c ctrl");

    audio_codec_i2s_cfg_t i2s_cfg = {
        .port = config->i2s_port,
        .rx_handle = NULL,
        .tx_handle = s_tx_handle,
    };
    s_data_if = audio_codec_new_i2s_data(&i2s_cfg);
    ESP_RETURN_ON_FALSE(s_data_if != NULL, ESP_ERR_NO_MEM, TAG, "create codec i2s data");

    s_gpio_if = audio_codec_new_gpio();
    ESP_RETURN_ON_FALSE(s_gpio_if != NULL, ESP_ERR_NO_MEM, TAG, "create codec gpio");

    es8311_codec_cfg_t es8311_cfg = {
        .ctrl_if = s_ctrl_if,
        .gpio_if = s_gpio_if,
        .codec_mode = ESP_CODEC_DEV_WORK_MODE_DAC,
        .pa_pin = -1,
        .pa_reverted = false,
        .master_mode = false,
        .use_mclk = true,
        .digital_mic = false,
        .invert_mclk = false,
        .invert_sclk = false,
        .hw_gain = {
            .pa_voltage = 5.0,
            .codec_dac_voltage = 3.3,
        },
    };
    s_codec_if = es8311_codec_new(&es8311_cfg);
    ESP_RETURN_ON_FALSE(s_codec_if != NULL, ESP_ERR_NO_MEM, TAG, "create es8311 dac");

    esp_codec_dev_cfg_t dev_cfg = {
        .dev_type = ESP_CODEC_DEV_TYPE_OUT,
        .codec_if = s_codec_if,
        .data_if = s_data_if,
    };
    s_codec = esp_codec_dev_new(&dev_cfg);
    ESP_RETURN_ON_FALSE(s_codec != NULL, ESP_ERR_NO_MEM, TAG, "create codec dev");

    esp_codec_dev_sample_info_t sample_cfg = {
        .bits_per_sample = I2S_DATA_BIT_WIDTH_16BIT,
        .channel = FEEDBACK_CHANNELS,
        .channel_mask = 0,
        .sample_rate = sample_rate,
        .mclk_multiple = 0,
    };
    ESP_RETURN_ON_FALSE(esp_codec_dev_open(s_codec, &sample_cfg) == ESP_CODEC_DEV_OK,
                        ESP_FAIL, TAG, "open dac");
    ESP_RETURN_ON_FALSE(esp_codec_dev_set_out_vol(s_codec, 70.0f) == ESP_CODEC_DEV_OK,
                        ESP_FAIL, TAG, "set dac volume");
    return ESP_OK;
}

static void deinit_output(void)
{
    if (s_codec) {
        esp_codec_dev_close(s_codec);
        esp_codec_dev_delete(s_codec);
        s_codec = NULL;
    }
    if (s_codec_if) {
        audio_codec_delete_codec_if(s_codec_if);
        s_codec_if = NULL;
    }
    if (s_data_if) {
        audio_codec_delete_data_if(s_data_if);
        s_data_if = NULL;
    }
    if (s_gpio_if) {
        audio_codec_delete_gpio_if(s_gpio_if);
        s_gpio_if = NULL;
    }
    if (s_ctrl_if) {
        audio_codec_delete_ctrl_if(s_ctrl_if);
        s_ctrl_if = NULL;
    }
    if (s_tx_handle) {
#if ESP_IDF_VERSION_MAJOR >= 6
        i2s_chan_info_t info;
        if (i2s_channel_get_info(s_tx_handle, &info) == ESP_OK && info.is_enabled) {
            i2s_channel_disable(s_tx_handle);
        }
#else
        esp_err_t err = i2s_channel_disable(s_tx_handle);
        if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
            ESP_LOGW(TAG, "I2S disable failed: %s", esp_err_to_name(err));
        }
#endif
        i2s_del_channel(s_tx_handle);
        s_tx_handle = NULL;
    }
}

/* Dedicated one-shot playback task pinned to core 1 so the I2S DMA keeps being
 * fed while LVGL renders the boot animation on core 0. Playback from a
 * pre-rendered PCM buffer is pure memcpy (no sinf in the feed loop). */
typedef struct {
    const int16_t *pcm;
    size_t frames;
    SemaphoreHandle_t done;
    bool ok;
} pcm_job_t;

static int16_t s_chunk[FEEDBACK_CHUNK_FRAMES * FEEDBACK_CHANNELS];

static void pcm_play_task(void *arg)
{
    pcm_job_t *job = (pcm_job_t *)arg;
    job->ok = true;
    size_t off = 0;
    const size_t bytes_per_frame = FEEDBACK_CHANNELS * sizeof(int16_t);
    while (off < job->frames) {
        size_t n = job->frames - off;
        if (n > FEEDBACK_CHUNK_FRAMES) {
            n = FEEDBACK_CHUNK_FRAMES;
        }
        memcpy(s_chunk, job->pcm + off * FEEDBACK_CHANNELS, n * bytes_per_frame);
        /* Write straight to the I2S TX channel and block until every byte is
         * queued (portMAX_DELAY). esp_codec_dev_write used a bounded timeout and
         * aborted as soon as the DMA ring filled, which cut the cue at ~0.6s. */
        size_t written = 0;
        const esp_err_t werr = i2s_channel_write(s_tx_handle, s_chunk,
                                                 n * bytes_per_frame, &written,
                                                 portMAX_DELAY);
        if (werr != ESP_OK || written == 0) {
            job->ok = false;
            break;
        }
        off += written / bytes_per_frame;
    }
    xSemaphoreGive(job->done);
    vTaskDelete(NULL);
}

static esp_err_t play_pcm_ex(const int16_t *pcm, size_t frames, uint32_t sample_rate,
                             int drain_override_ms, bool boot_hook, bool small_dma)
{
    const es8311_input_board_t config = board_es8311_input_config();
    if (config.speaker_enable == NULL) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    esp_err_t err = init_output(&config, sample_rate, small_dma);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "init_output failed: %s", esp_err_to_name(err));
        deinit_output();
        return err;
    }
    err = config.speaker_enable(true);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "speaker_enable failed: %s", esp_err_to_name(err));
        deinit_output();
        return err;
    }
    vTaskDelay(pdMS_TO_TICKS(25));
    if (boot_hook && g_boot_cue_start_hook) {
        g_boot_cue_start_hook();
    }

    SemaphoreHandle_t done = xSemaphoreCreateBinary();
    if (!done) {
        (void)config.speaker_enable(false);
        deinit_output();
        return ESP_ERR_NO_MEM;
    }
    pcm_job_t job = { .pcm = pcm, .frames = frames, .done = done, .ok = false };
    if (xTaskCreatePinnedToCore(pcm_play_task, "sfx_out", 4096, &job, 6, NULL, 1) != pdPASS) {
        vSemaphoreDelete(done);
        (void)config.speaker_enable(false);
        deinit_output();
        return ESP_ERR_NO_MEM;
    }
    xSemaphoreTake(done, portMAX_DELAY);
    vSemaphoreDelete(done);

    /* Let the I2S DMA queue finish playing. The DMA holds ~(8 * 1024) frames,
     * so cutting right after the write loop drops up to ~0.5s of the tail. */
    const int drain_ms = (drain_override_ms >= 0)
                             ? drain_override_ms
                             : (int)((8 * 1024) * 1000 / (sample_rate > 0 ? sample_rate : 16000)) + 120;
    vTaskDelay(pdMS_TO_TICKS(drain_ms));
    (void)config.speaker_enable(false);
    deinit_output();
    return job.ok ? err : ESP_FAIL;
}

static esp_err_t play_pcm(const int16_t *pcm, size_t frames, uint32_t sample_rate)
{
    return play_pcm_ex(pcm, frames, sample_rate, -1, true, false);
}

esp_err_t es8311_input_play_pcm(const int16_t *pcm, size_t frames, uint32_t sample_rate)
{
    return play_pcm_ex(pcm, frames, sample_rate, -1, false, false);
}

esp_err_t es8311_input_play_boot(void)
{
    const int total_frames = (int)(FEEDBACK_SAMPLE_RATE * FEEDBACK_DURATION_SEC);
    const size_t bytes = (size_t)total_frames * FEEDBACK_CHANNELS * sizeof(int16_t);
    int16_t *pcm = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!pcm) {
        pcm = heap_caps_malloc(bytes, MALLOC_CAP_8BIT);
    }
    if (!pcm) {
        return ESP_ERR_NO_MEM;
    }
    /* Pre-render the cue once. */
    for (int i = 0; i < total_frames; ++i) {
        const int16_t v = feedback_sample((float)i / (float)FEEDBACK_SAMPLE_RATE);
        pcm[i * FEEDBACK_CHANNELS] = v;
        pcm[i * FEEDBACK_CHANNELS + 1] = v;
    }
    const esp_err_t err = play_pcm(pcm, (size_t)total_frames, FEEDBACK_SAMPLE_RATE);
    heap_caps_free(pcm);
    return err;
}

/* Short record start/stop cues. Start = rising C6->E6, stop = falling E6->C6.
 * Two clean sine notes with quick attack and soft tail; short drain because the
 * cue itself is only ~0.2 s. */
static esp_err_t play_two_note_cue(float f1, float f2, float duration_sec)
{
    if (s_cue_volume_percent <= 0) return ESP_OK;
    const float vol = (float)s_cue_volume_percent / 100.0f;
    const int total_frames = (int)(FEEDBACK_SAMPLE_RATE * duration_sec);
    if (total_frames <= 0) return ESP_ERR_INVALID_ARG;
    const size_t bytes = (size_t)total_frames * FEEDBACK_CHANNELS * sizeof(int16_t);
    int16_t *pcm = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!pcm) pcm = heap_caps_malloc(bytes, MALLOC_CAP_8BIT);
    if (!pcm) {
        ESP_LOGW(TAG, "record cue pcm alloc failed: %u bytes", (unsigned)bytes);
        return ESP_ERR_NO_MEM;
    }
    const float fade_len = 0.04f;
    const float fade_start = duration_sec - fade_len;
    for (int i = 0; i < total_frames; ++i) {
        const float t = (float)i / (float)FEEDBACK_SAMPLE_RATE;
        float s = 0.0f;
        s += (0.18f * vol) * note_env(t, 0.0f, 0.006f, 16.0f) * sinf(FEEDBACK_TWO_PI * f1 * t);
        s += (0.18f * vol) * note_env(t, 0.060f, 0.006f, 16.0f) * sinf(FEEDBACK_TWO_PI * f2 * t);
        if (t > fade_start) {
            float f = (duration_sec - t) / fade_len;
            if (f < 0.0f) f = 0.0f;
            s *= f;
        }
        if (s > 1.0f) s = 1.0f; else if (s < -1.0f) s = -1.0f;
        const int16_t v = (int16_t)(s * 32767.0f);
        pcm[i * FEEDBACK_CHANNELS] = v;
        pcm[i * FEEDBACK_CHANNELS + 1] = v;
    }
    const int drain_ms = (int)(duration_sec * 1000.0f) + 40;
    const esp_err_t err = play_pcm_ex(pcm, (size_t)total_frames, FEEDBACK_SAMPLE_RATE, drain_ms, false, true);
    heap_caps_free(pcm);
    return err;
}

esp_err_t es8311_input_play_record_start(void)
{
    return play_two_note_cue(1046.50f, 1318.51f, 0.22f);  /* C6 -> E6 */
}

esp_err_t es8311_input_play_record_stop(void)
{
    return play_two_note_cue(1318.51f, 1046.50f, 0.20f);  /* E6 -> C6 */
}

static esp_err_t play_single_note_cue(float freq, float duration_sec, float amp)
{
    if (s_cue_volume_percent <= 0) return ESP_OK;
    amp *= (float)s_cue_volume_percent / 100.0f;
    const int total_frames = (int)(FEEDBACK_SAMPLE_RATE * duration_sec);
    if (total_frames <= 0) return ESP_ERR_INVALID_ARG;
    const size_t bytes = (size_t)total_frames * FEEDBACK_CHANNELS * sizeof(int16_t);
    int16_t *pcm = heap_caps_malloc(bytes, MALLOC_CAP_8BIT);
    if (!pcm) return ESP_ERR_NO_MEM;
    const float fade_len = 0.03f;
    const float fade_start = duration_sec - fade_len;
    for (int i = 0; i < total_frames; ++i) {
        const float t = (float)i / (float)FEEDBACK_SAMPLE_RATE;
        float s = amp * note_env(t, 0.0f, 0.004f, 26.0f) * sinf(FEEDBACK_TWO_PI * freq * t);
        if (t > fade_start) {
            float f = (duration_sec - t) / fade_len;
            if (f < 0.0f) f = 0.0f;
            s *= f;
        }
        if (s > 1.0f) s = 1.0f; else if (s < -1.0f) s = -1.0f;
        const int16_t v = (int16_t)(s * 32767.0f);
        pcm[i * FEEDBACK_CHANNELS] = v;
        pcm[i * FEEDBACK_CHANNELS + 1] = v;
    }
    const int drain_ms = (int)(duration_sec * 1000.0f) + 30;
    const esp_err_t err = play_pcm_ex(pcm, (size_t)total_frames, FEEDBACK_SAMPLE_RATE, drain_ms, false, true);
    heap_caps_free(pcm);
    return err;
}

/* kind: 1 mouse_on, 2 mouse_off, 3 calibrated, 4 shake_ok, 5 shake_empty, 6 error */
esp_err_t es8311_input_set_cue_volume(uint8_t percent)
{
    s_cue_volume_percent = percent > 100 ? 100 : percent;
    return ESP_OK;
}

esp_err_t es8311_input_play_cue(uint8_t kind)
{
    switch (kind) {
    case 1: return play_two_note_cue(1046.50f, 1318.51f, 0.18f);  /* up */
    case 2: return play_two_note_cue(1318.51f, 1046.50f, 0.18f);  /* down */
    case 3: return play_single_note_cue(1318.51f, 0.10f, 0.16f);  /* ding */
    case 4: return play_single_note_cue(2093.00f, 0.12f, 0.24f);  /* clear tick */
    case 5: return play_single_note_cue(440.00f, 0.12f, 0.22f);   /* low tick */
    case 6: return play_two_note_cue(440.00f, 329.63f, 0.20f);    /* error down */
    case 7: return play_two_note_cue(1318.51f, 1567.98f, 0.18f);  /* polish done up */
    default: return ESP_ERR_INVALID_ARG;
    }
}
