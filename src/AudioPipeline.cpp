// AudioPipeline.cpp — I2S microphone, ring buffer, and HPF DSP pipeline.

#include "AudioPipeline.h"
#include "AudioHistory.h"
#include "AppState.h"
#include "RuntimeSettings.h"

#include <Arduino.h>
#include <math.h>
#include "driver/i2s.h"
#include "esp_idf_version.h"
#if defined(M5STICKC_PLUS_PDM) && M5STICKC_PLUS_PDM
#include <Wire.h>
#include "PcmConversion.h"
#endif
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/ringbuf.h"

// ------------------------------------------------------------
// Logging (compile-time): honour the global LOG_LEVEL macro
// ------------------------------------------------------------
#ifndef LOG_LEVEL
#define LOG_LEVEL 2
#endif

#if LOG_LEVEL >= 3
#define LOGD(fmt, ...) Serial.printf("[D] " fmt, ##__VA_ARGS__)
#else
#define LOGD(...) do {} while (0)
#endif

#if LOG_LEVEL >= 2
#define LOGI(fmt, ...) Serial.printf("[I] " fmt, ##__VA_ARGS__)
#define LOGW(fmt, ...) Serial.printf("[W] " fmt, ##__VA_ARGS__)
#else
#define LOGI(...) do {} while (0)
#define LOGW(...) do {} while (0)
#endif

#if LOG_LEVEL >= 1
#define LOGE(fmt, ...) Serial.printf("[E] " fmt, ##__VA_ARGS__)
#else
#define LOGE(...) do {} while (0)
#endif

// ------------------------------------------------------------
// Compile-time configuration (mirrors main.cpp defaults)
// ------------------------------------------------------------
#ifndef SAMPLE_RATE_HZ
#define SAMPLE_RATE_HZ 48000
#endif
#ifndef CONVERT_SHIFT
#define CONVERT_SHIFT 11
#endif
#ifndef HPF_ENABLE
#define HPF_ENABLE 1
#endif
#ifndef HPF_CUTOFF_HZ
#define HPF_CUTOFF_HZ 100
#endif
#ifndef CHUNK_FRAMES
#define CHUNK_FRAMES 1024
#endif
#ifndef RB_CAPACITY_BYTES
// Default ring buffer: 256 KB — large enough for ~1.3 s at 48 kHz / 16-bit mono
// or ~2.7 s at 24 kHz / 16-bit mono.  The expanded buffer absorbs Wi-Fi hiccups
// and reduces drop counts that cause BirdNET-Go to restart the stream.
#define RB_CAPACITY_BYTES (256 * 1024)
#endif
#ifndef USE_RIGHT_CHANNEL
#define USE_RIGHT_CHANNEL 1
#endif
#ifndef PI_F
#define PI_F 3.14159265358979323846f
#endif

#ifndef PIN_I2S_WS
#define PIN_I2S_WS 25
#endif
#ifndef PIN_I2S_SCK
#define PIN_I2S_SCK 33
#endif
#ifndef PIN_I2S_SD
#define PIN_I2S_SD 32
#endif
#ifndef I2S_PORT_NUM
#define I2S_PORT_NUM 0
#endif
#ifndef DMA_BUF_COUNT_CFG
#define DMA_BUF_COUNT_CFG 4
#endif

// ------------------------------------------------------------
// Internal constants
// ------------------------------------------------------------
static const i2s_port_t I2S_PORT        = (i2s_port_t)I2S_PORT_NUM;
#if defined(M5STICKC_PLUS_PDM) && M5STICKC_PLUS_PDM
using InputSample = int16_t;
static const int BITS_PER_SAMPLE = 16;
#else
using InputSample = int32_t;
static const int BITS_PER_SAMPLE = 32;
#endif
static const int BYTES_PER_SAMPLE_IN    = BITS_PER_SAMPLE / 8;
static const int DMA_BUF_COUNT          = DMA_BUF_COUNT_CFG;
#if defined(M5STICKC_PLUS_PDM) && M5STICKC_PLUS_PDM
static const int DMA_BUF_LEN = 256;
#else
static const int DMA_BUF_LEN = 1024;
#endif
static const size_t RINGBUF_CAPACITY    = RB_CAPACITY_BYTES;

#if USE_RIGHT_CHANNEL
static const i2s_channel_fmt_t I2S_CHAN_FMT = I2S_CHANNEL_FMT_ONLY_RIGHT;
#else
static const i2s_channel_fmt_t I2S_CHAN_FMT = I2S_CHANNEL_FMT_ONLY_LEFT;
#endif

// ------------------------------------------------------------
// HPF state (module-private)
// ------------------------------------------------------------
static bool    s_hpf_enabled    = (HPF_ENABLE != 0);
static int16_t s_hpf_prev_x_i16 = 0;
static int32_t s_hpf_prev_y_i32 = 0;
static int32_t s_hpf_a_q15      = 0;

// ------------------------------------------------------------
// Audio metrics (module-private, updated by producer task)
// ------------------------------------------------------------
static volatile int16_t  s_peak_level        = 0;
static volatile int16_t  s_peak_hold         = 0;
static volatile uint32_t s_clip_count        = 0;
static volatile bool     s_clipped_last_block = false;
static volatile uint32_t s_i2s_error_count   = 0;
static volatile uint32_t s_rb_drop_count     = 0;

// ------------------------------------------------------------
// I2S producer task
// ------------------------------------------------------------
// Active convert_shift and sample rate used by the running producer task.
// Set once during audioPipeline_init(); read-only after that.
static volatile int s_active_convert_shift = CONVERT_SHIFT;
static volatile int s_active_sample_rate_hz = SAMPLE_RATE_HZ;
static volatile size_t s_active_ringbuf_capacity = 0;
static AudioHistory s_history;
static int16_t* s_historyStorage = nullptr;
static portMUX_TYPE s_historyLock = portMUX_INITIALIZER_UNLOCKED;
static portMUX_TYPE s_filterLock = portMUX_INITIALIZER_UNLOCKED;
static volatile bool s_producerStop = false;
static volatile uint32_t s_produced=0,s_lastProduced=0,s_rms=0;
uint64_t audioPipeline_liveCursor() {
    portENTER_CRITICAL(&s_historyLock);
    uint64_t pos=s_history.end();
    portEXIT_CRITICAL(&s_historyLock);
    return pos;
}
size_t audioPipeline_read(uint64_t& cursor, int16_t* output, size_t frames, uint16_t maxLagMs, uint64_t& skipped) {
    portENTER_CRITICAL(&s_historyLock);
    size_t n=s_history.read(cursor, output, frames, (size_t)s_active_sample_rate_hz*maxLagMs/1000, skipped);
    s_rb_drop_count += (uint32_t)skipped;
    portEXIT_CRITICAL(&s_historyLock);
    return n;
}

static void i2sProducerTask(void* /*arg*/) {
    const size_t frames_per_chunk = CHUNK_FRAMES;
    const int convert_shift = s_active_convert_shift;
    // One producer task owns these; reuse across audio restarts instead
    // of leaking task-owned heap allocations when the task is deleted.
    static InputSample input[CHUNK_FRAMES];
    static int16_t out16[CHUNK_FRAMES];

    while (!s_producerStop) {
        size_t bytes_read = 0;
        esp_err_t err = i2s_read(I2S_PORT, (void*)input,
                                 frames_per_chunk * BYTES_PER_SAMPLE_IN,
                                 &bytes_read, pdMS_TO_TICKS(100));
        if (err != ESP_OK || bytes_read == 0) {
            s_i2s_error_count++;
            vTaskDelay(pdMS_TO_TICKS(1));
            continue;
        }

        size_t frames = bytes_read / BYTES_PER_SAMPLE_IN;
        for (size_t i = 0; i < frames; ++i) {
#if defined(M5STICKC_PLUS_PDM) && M5STICKC_PLUS_PDM
            out16[i] = pcm16FromPdm(input[i], convert_shift);
#else
            int32_t s = input[i];
            s >>= convert_shift;
            if (s >  32767) s =  32767;
            if (s < -32768) s = -32768;
            out16[i] = (int16_t)s;
#endif
        }

        // --- Metrics: scan converted PCM-16 samples (post-convert, pre-HPF).
        // HPF is applied later in StreamServer before transmission; metrics
        // therefore reflect the raw mic signal after bit-shift conversion.
        bool clipped = false;
        int16_t blockPeak = 0;
        uint64_t energy=0;
        for (size_t i = 0; i < frames; ++i) {
            energy+=(int64_t)out16[i]*out16[i];
            int16_t abs_s = out16[i] < 0 ? (out16[i] == -32768 ? 32767 : -out16[i]) : out16[i];
            if (abs_s > blockPeak) blockPeak = abs_s;
            if (abs_s > s_peak_hold)   s_peak_hold  = abs_s;
            if (abs_s == 32767) {
                s_clip_count++;
                clipped = true;
            }
        }
        s_rms=frames?(uint32_t)sqrtf((float)(energy/frames)):0;
        s_peak_level = blockPeak;
        s_clipped_last_block = clipped;

        // Filter once before publishing; all clients receive the same PCM.
        audioPipeline_applyHPF(out16, frames);
        portENTER_CRITICAL(&s_historyLock);
        s_history.write(out16, frames);
        s_produced+=(uint32_t)frames;s_lastProduced=millis();
        portEXIT_CRITICAL(&s_historyLock);
    }
    g_i2s_task = nullptr;
    vTaskDelete(nullptr);
}

#if defined(M5STICKC_PLUS_PDM) && M5STICKC_PLUS_PDM
// AXP192 GPIO0/LDOIO0 supplies the SPM1423. Only configure this rail;
// leave battery charging, CPU supply, display and other PMU settings alone.
// This is AXP192 register GPIO0, not ESP32 GPIO0 (the PDM clock).
static bool axpUpdate(uint8_t reg, uint8_t mask, uint8_t value) {
    Wire1.beginTransmission(0x34);
    Wire1.write(reg);
    if (Wire1.endTransmission(false) != 0) return false;
    if (Wire1.requestFrom(uint8_t(0x34), uint8_t(1)) != 1) return false;
    uint8_t next = (uint8_t(Wire1.read()) & ~mask) | (value & mask);
    Wire1.beginTransmission(0x34);
    Wire1.write(reg);
    Wire1.write(next);
    return Wire1.endTransmission() == 0;
}

static bool enableStickMicPower() {
    static bool busReady = false;
    if (!busReady) {
        busReady = Wire1.begin(21, 22, 100000);
        if (!busReady) return false;
    }
    // Same 3.3 V LDOIO0 setting as M5Stack's official StickC-Plus library.
    if (!axpUpdate(0x91, 0xF0, 0xF0)) return false;
    if (!axpUpdate(0x90, 0x07, 0x02)) return false;
    delay(30);
    LOGI("[PMIC] AXP192 microphone rail enabled\n");
    return true;
}
#endif

// ------------------------------------------------------------
// Public API
// ------------------------------------------------------------
bool audioPipeline_init() {
    // --- Resolve sample rate from runtime audio profile ---
    // If the runtime profile has been configured, honour it; otherwise fall back
    // to the compile-time SAMPLE_RATE_HZ constant.
    const int sample_rate_hz = audioProfile_sampleRateHz(g_runtime_settings.audio_profile);
    s_active_sample_rate_hz  = sample_rate_hz;
    s_active_convert_shift   = (int)g_runtime_settings.convert_shift;

#if defined(M5STICKC_PLUS_PDM) && M5STICKC_PLUS_PDM
    if (!enableStickMicPower()) {
        LOGE("[PMIC] Unable to enable AXP192 microphone rail\n");
        return false;
    }
#endif
    // --- I2S driver ---
    i2s_config_t cfg = {};
#if defined(M5STICKC_PLUS_PDM) && M5STICKC_PLUS_PDM
    cfg.mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_RX | I2S_MODE_PDM);
#else
    cfg.mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_RX);
#endif
    cfg.sample_rate         = (uint32_t)sample_rate_hz;
    cfg.bits_per_sample     = (i2s_bits_per_sample_t)BITS_PER_SAMPLE;
    cfg.channel_format      = I2S_CHAN_FMT;
    cfg.communication_format = I2S_COMM_FORMAT_STAND_I2S;
    cfg.intr_alloc_flags    = ESP_INTR_FLAG_LEVEL1;
    cfg.dma_buf_count       = DMA_BUF_COUNT;
    cfg.dma_buf_len         = DMA_BUF_LEN;
    cfg.use_apll            = false;
    cfg.tx_desc_auto_clear  = false;
    cfg.fixed_mclk          = 0;

    if (i2s_driver_install(I2S_PORT, &cfg, 0, NULL) != ESP_OK) {
        LOGE("[I2S] driver install failed\n");
        return false;
    }

    i2s_pin_config_t pins = {};
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(4, 4, 0)
    pins.mck_io_num    = I2S_PIN_NO_CHANGE;
#endif
    pins.bck_io_num    = PIN_I2S_SCK;
    pins.ws_io_num     = PIN_I2S_WS;
    pins.data_out_num  = I2S_PIN_NO_CHANGE;
    pins.data_in_num   = PIN_I2S_SD;

    if (i2s_set_pin(I2S_PORT, &pins) != ESP_OK) {
        LOGE("[I2S] set pin failed\n");
        i2s_driver_uninstall(I2S_PORT);
        return false;
    }

    i2s_zero_dma_buffer(I2S_PORT);
#if defined(M5STICKC_PLUS_PDM) && M5STICKC_PLUS_PDM
    // 64x PDM clock: 1.536 MHz at 24 kHz; 3.072 MHz at 48 kHz.
    if (i2s_set_pdm_rx_down_sample(I2S_PORT, I2S_PDM_DSR_8S) != ESP_OK) {
        LOGE("[I2S] PDM decimation setup failed\n");
        i2s_driver_uninstall(I2S_PORT);
        return false;
    }
#endif
    if (i2s_set_clk(I2S_PORT, (uint32_t)sample_rate_hz,
                (i2s_bits_per_sample_t)BITS_PER_SAMPLE, I2S_CHANNEL_MONO) != ESP_OK) {
        LOGE("[I2S] clock setup failed\n");
        i2s_driver_uninstall(I2S_PORT);
        return false;
    }

    LOGI("[I2S] init ok: %d Hz (%s), %d-bit, mono, WS=%d, SCK=%d, SD=%d\n",
         sample_rate_hz,
         audioProfile_name(g_runtime_settings.audio_profile),
         BITS_PER_SAMPLE, PIN_I2S_WS, PIN_I2S_SCK, PIN_I2S_SD);
    g_i2s_ok = true;

    // --- Ring buffer ---
    // Prefer the configured capacity, but fall back to smaller buffers on
    // RAM-constrained ESP32 variants instead of failing the whole pipeline.
    static const size_t kFallbackCaps[] = {
        RINGBUF_CAPACITY,
#if defined(M5STICKC_PLUS_PDM) && M5STICKC_PLUS_PDM
        48 * 1024,
        32 * 1024,
        16 * 1024,
        8 * 1024,
#else
        192 * 1024,
        128 * 1024,
        96 * 1024,
        64 * 1024,
#endif
    };
    s_active_ringbuf_capacity = 0;
    for (size_t i = 0; i < (sizeof(kFallbackCaps) / sizeof(kFallbackCaps[0])); ++i) {
        size_t cap = kFallbackCaps[i];
        if (s_active_ringbuf_capacity == cap) continue;  // skip duplicates
        s_historyStorage = (int16_t*)malloc(cap);
        if (s_historyStorage) {
            s_active_ringbuf_capacity = cap;
            break;
        }
    }
    if (!s_historyStorage) {
        LOGE("[RB] create failed at all candidate capacities\n");
        i2s_driver_uninstall(I2S_PORT);
        g_i2s_ok = false;
        return false;
    }
    s_history.reset(s_historyStorage, s_active_ringbuf_capacity / sizeof(int16_t));
    s_producerStop = false;
    s_lastProduced=millis();
    g_rb_ok = true;

    // --- HPF coefficients ---
    const float fs = (float)sample_rate_hz;
    const float fc = (float)g_runtime_settings.hpf_cutoff_hz;
    float R = expf(-2.0f * PI_F * fc / fs);
    float aq = R * 32768.0f;
    if (aq < 0.0f)     aq = 0.0f;
    if (aq > 32767.0f) aq = 32767.0f;
    s_hpf_a_q15 = (int32_t)lrintf(aq);
    LOGI("[HPF] %s, fc=%d Hz, R=%.6f (a_q15=%ld)\n",
         s_hpf_enabled ? "ENABLED" : "disabled",
         (int)g_runtime_settings.hpf_cutoff_hz, R, (long)s_hpf_a_q15);

    s_hpf_enabled = g_runtime_settings.hpf_enabled;
    s_hpf_prev_x_i16=0; s_hpf_prev_y_i32=0;
    if (xTaskCreatePinnedToCore(i2sProducerTask, "i2s_producer",
                            6144, nullptr, 5, &g_i2s_task, 0) != pdPASS) {
        LOGE("[RB] producer task creation failed\n");
        audioPipeline_stop();
        return false;
    }
    LOGI("[RB] created %u bytes, producer task started\n",
         (unsigned)s_active_ringbuf_capacity);

    LOGI("[AP] profile=%s sample_rate=%d convert_shift=%d\n",
         audioProfile_name(g_runtime_settings.audio_profile),
         s_active_sample_rate_hz, s_active_convert_shift);

    return true;
}

void audioPipeline_stop() {
    s_producerStop=true;
    uint32_t started=millis();
    while (g_i2s_task) {
        if(millis()-started>2000){LOGE("I2S producer stuck during stop; rebooting\n");ESP.restart();return;}
        delay(10);
    }
    portENTER_CRITICAL(&s_historyLock);
    s_history.reset(nullptr,0);
    portEXIT_CRITICAL(&s_historyLock);
    free(s_historyStorage);
    s_historyStorage=nullptr;
    if (g_i2s_ok)   { i2s_driver_uninstall(I2S_PORT); g_i2s_ok = false; }
    g_rb_ok = false;
}

void audioPipeline_applyHPF(int16_t* buf, size_t frames) {
    portENTER_CRITICAL(&s_filterLock);
    if (!s_hpf_enabled) { portEXIT_CRITICAL(&s_filterLock); return; }
    for (size_t i = 0; i < frames; ++i) {
        int16_t x  = buf[i];
        int32_t yi = (int32_t)x
                   - (int32_t)s_hpf_prev_x_i16
                   + (int32_t)(((int64_t)s_hpf_a_q15 * s_hpf_prev_y_i32) >> 15);
        s_hpf_prev_x_i16 = x;
        s_hpf_prev_y_i32 = yi;
        if (yi >  32767) yi =  32767;
        if (yi < -32768) yi = -32768;
        buf[i] = (int16_t)yi;
    }
    portEXIT_CRITICAL(&s_filterLock);
}

AudioMetrics audioPipeline_getMetrics() {
    AudioMetrics m;
    m.peak_level         = s_peak_level;
    m.peak_hold          = s_peak_hold;
    m.clip_count         = s_clip_count;
    m.clipped_last_block = s_clipped_last_block;
    m.i2s_error_count    = s_i2s_error_count;
    m.rb_drop_count      = s_rb_drop_count;
    m.rms_level=s_rms;m.produced_samples=s_produced;m.last_produced_ms=s_lastProduced;
    return m;
}

void audioPipeline_resetPeakHold() {
    s_peak_hold = 0;
}

int audioPipeline_getActiveConvertShift() {
    return s_active_convert_shift;
}

int audioPipeline_getActiveSampleRateHz() {
    return s_active_sample_rate_hz;
}

size_t audioPipeline_getRingBufCapacityBytes() {
    return s_active_ringbuf_capacity ? s_active_ringbuf_capacity : RINGBUF_CAPACITY;
}

void audioPipeline_setHpfConfig(bool enabled, int cutoff_hz) {
    // Recompute Q15 coefficient for new cutoff
    const float fs = (float)s_active_sample_rate_hz;
    const float fc = (float)cutoff_hz;
    float R = expf(-2.0f * PI_F * fc / fs);
    float aq = R * 32768.0f;
    if (aq < 0.0f)     aq = 0.0f;
    if (aq > 32767.0f) aq = 32767.0f;
    portENTER_CRITICAL(&s_filterLock);
    s_hpf_enabled = enabled;
    s_hpf_a_q15 = (int32_t)lrintf(aq);
    // Reset filter state to avoid transient glitch
    s_hpf_prev_x_i16 = 0;
    s_hpf_prev_y_i32 = 0;
    portEXIT_CRITICAL(&s_filterLock);
    LOGI("[HPF] updated: %s, fc=%d Hz (a_q15=%ld)\n",
         s_hpf_enabled ? "ENABLED" : "disabled", cutoff_hz, (long)s_hpf_a_q15);
}
