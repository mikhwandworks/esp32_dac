#pragma once

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "app_config.h"
#include "i2s_output.h"

/**
 * Split-core Q1.31 stereo audio pipeline:
 *  - Core 1 (A2DP decoder task): converts 16/24/32-bit decoded PCM into Q1.31
 *    stereo frames and pushes them into an internal SRAM ring buffer, applying
 *    backpressure so fast sources (e.g., LDAC) throttle cleanly via L2CAP.
 *  - Core 0 (audio_render task): pops chunks, applies smooth click-free AVRCP
 *    volume scaling, and writes 32-bit stereo frames to I2S DMA.
 */
class AudioPipeline {
public:
    AudioPipeline() = default;

    ~AudioPipeline() {
        if (m_outBuf) heap_caps_free(m_outBuf);
        if (m_ringBuf) heap_caps_free(m_ringBuf);
        if (m_ringMutex) vSemaphoreDelete(m_ringMutex);
    }

    bool init() {
        m_ringMutex = xSemaphoreCreateMutex();
        if (!m_ringMutex) {
            ESP_LOGE(TAG, "Failed to create ring mutex");
            return false;
        }

        const size_t outBytes = sizeof(int32_t) * APP_AUDIO_RENDER_FRAMES * 2;
        m_outBuf = static_cast<int32_t *>(heap_caps_malloc(outBytes, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
        if (!m_outBuf) {
            m_outBuf = static_cast<int32_t *>(heap_caps_malloc(outBytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        }
        if (!m_outBuf) {
            ESP_LOGE(TAG, "Failed to allocate render buffer (%u bytes)", (unsigned)outBytes);
            return false;
        }

        m_ringFrameCount = APP_AUDIO_RING_FRAMES;
        const size_t ringBytes = m_ringFrameCount * 2 * sizeof(int32_t);
        m_ringBuf = static_cast<int32_t *>(heap_caps_malloc(ringBytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        if (!m_ringBuf) {
            ESP_LOGE(TAG, "Failed to allocate Q1.31 ring buffer (%u bytes)", (unsigned)ringBytes);
            return false;
        }
        memset(m_ringBuf, 0, ringBytes);

        setVolume(APP_AUDIO_INITIAL_VOLUME);
        m_currentGainQ16 = __atomic_load_n(&m_targetGainQ16, __ATOMIC_ACQUIRE);

        ESP_LOGI(TAG, "Audio ring initialized: %u frames (%u KB internal SRAM), initial vol=%u",
                 (unsigned)m_ringFrameCount, (unsigned)(ringBytes / 1024),
                 (unsigned)APP_AUDIO_INITIAL_VOLUME);
        return true;
    }

    void setRenderTaskHandle(TaskHandle_t task) {
        m_renderTask = task;
    }

    void setVolume(uint8_t volume) {
        if (volume > 127) volume = 127;
        m_volume = volume;
#ifdef CONFIG_AUDIO_VOLUME_CURVE_PERCEPTUAL
        // Quadratic curve: fine quiet steps on sensitive earbuds, unity at 127.
        uint32_t sq = (uint32_t)volume * (uint32_t)volume;
        uint32_t gain = (sq * 65536u + 8064u) / (127u * 127u);
        if (volume > 0 && gain == 0) gain = 1;
#else
        uint32_t gain = ((uint32_t)volume * 65536u) / 127u;
#endif
        if (gain > 65536u) gain = 65536u;
        __atomic_store_n(&m_targetGainQ16, gain, __ATOMIC_RELEASE);
    }

    uint8_t getVolume() const { return m_volume; }

    // Called from Core 1 A2DP decoder task context.
    void enqueueFromBt(const uint8_t *data, uint32_t len, uint8_t bits, uint8_t channels) {
        if (!m_ringBuf || len == 0) return;

        const uint32_t bytesPerSample = (bits <= 16) ? 2u : ((bits <= 24) ? 3u : 4u);
        const uint32_t ch = channels ? channels : 2u;
        const uint32_t bytesPerFrame = bytesPerSample * ch;
        if (bytesPerFrame == 0) return;

        // Backpressure: pause briefly in the decoder task when ring >= 50% full
        // so Bluedroid's Rx queue applies L2CAP flow control to the phone.
        if (__atomic_load_n(&m_audioActive, __ATOMIC_ACQUIRE)) {
            const uint32_t watermark = getCapacityFrames() >> 1;
            uint32_t spins = 0;
            while (getFillFrames() >= watermark && spins < kMaxBackpressureSpins) {
                if (m_renderTask) xTaskNotifyGive(m_renderTask);
                vTaskDelay(1);
                spins++;
            }
        }

        const uint8_t *ptr = data;
        uint32_t remaining = len;
        bool pushedAny = false;

        xSemaphoreTake(m_ringMutex, portMAX_DELAY);
        while (remaining >= bytesPerFrame) {
            const uint32_t nextWrite = (m_writeIdx + 1) % m_ringFrameCount;
            if (nextWrite == m_readIdx) {
                m_dropCount++;
                break;
            }

            const int32_t left = loadQ31(ptr, bytesPerSample);
            const int32_t right = (ch == 1) ? left : loadQ31(ptr + bytesPerSample, bytesPerSample);
            const uint32_t idx = m_writeIdx * 2;
            m_ringBuf[idx + 0] = left;
            m_ringBuf[idx + 1] = right;
            m_writeIdx = nextWrite;
            pushedAny = true;

            ptr += bytesPerFrame;
            remaining -= bytesPerFrame;
        }
        xSemaphoreGive(m_ringMutex);

        if (pushedAny && m_renderTask) {
            xTaskNotifyGive(m_renderTask);
        }
    }

    // Called from Core 0 audio_render task context.
    bool renderAvailable(I2SOutput &i2s) {
        if (!m_outBuf || !m_ringBuf) return false;

        uint32_t frames = 0;

        xSemaphoreTake(m_ringMutex, portMAX_DELAY);
        const uint32_t available = unlockedFillFrames();
        const uint32_t cap = getCapacityFrames();
        uint32_t prebufferTarget = cap >> 1;
        if (prebufferTarget < APP_AUDIO_RENDER_FRAMES) {
            prebufferTarget = APP_AUDIO_RENDER_FRAMES;
        }

        const bool active = __atomic_load_n(&m_audioActive, __ATOMIC_ACQUIRE);
        if (!active && available < prebufferTarget) {
            xSemaphoreGive(m_ringMutex);
            return false;
        }

        if (available < APP_AUDIO_RENDER_FRAMES) {
            if (active && available == 0) {
                m_underrunCount++;
            }
            xSemaphoreGive(m_ringMutex);
            return false;
        }

        frames = APP_AUDIO_RENDER_FRAMES;
        for (uint32_t i = 0; i < frames; i++) {
            const uint32_t idx = ((m_readIdx + i) % m_ringFrameCount) * 2;
            m_outBuf[i * 2 + 0] = m_ringBuf[idx + 0];
            m_outBuf[i * 2 + 1] = m_ringBuf[idx + 1];
        }
        m_readIdx = (m_readIdx + frames) % m_ringFrameCount;
        __atomic_store_n(&m_audioActive, true, __ATOMIC_RELEASE);
        xSemaphoreGive(m_ringMutex);

        // Apply click-free ramped AVRCP volume in Q1.31 integer math.
        const uint32_t targetGain = __atomic_load_n(&m_targetGainQ16, __ATOMIC_ACQUIRE);
        uint32_t gain = m_currentGainQ16;

        if (gain != 65536u || targetGain != 65536u) {
            for (uint32_t i = 0; i < frames; i++) {
                if (gain < targetGain) {
                    uint32_t diff = targetGain - gain;
                    gain += (diff > kGainRampStep) ? kGainRampStep : diff;
                } else if (gain > targetGain) {
                    uint32_t diff = gain - targetGain;
                    gain -= (diff > kGainRampStep) ? kGainRampStep : diff;
                }

                if (gain != 65536u) {
                    m_outBuf[i * 2 + 0] = (int32_t)(((int64_t)m_outBuf[i * 2 + 0] * (int64_t)gain) >> 16);
                    m_outBuf[i * 2 + 1] = (int32_t)(((int64_t)m_outBuf[i * 2 + 1] * (int64_t)gain) >> 16);
                }
            }
            m_currentGainQ16 = gain;
        }

        i2s.write(m_outBuf, frames * 2u * sizeof(int32_t));
        return true;
    }

    void clear() {
        if (!m_ringMutex) return;
        xSemaphoreTake(m_ringMutex, portMAX_DELAY);
        m_readIdx = 0;
        m_writeIdx = 0;
        __atomic_store_n(&m_audioActive, false, __ATOMIC_RELEASE);
        xSemaphoreGive(m_ringMutex);
    }

    uint32_t getFillFrames() const {
        if (!m_ringMutex) return 0;
        xSemaphoreTake(m_ringMutex, portMAX_DELAY);
        uint32_t fill = unlockedFillFrames();
        xSemaphoreGive(m_ringMutex);
        return fill;
    }

    uint32_t getCapacityFrames() const { return m_ringFrameCount ? (m_ringFrameCount - 1) : 0; }
    uint32_t getDropCount() const { return m_dropCount; }
    uint32_t getUnderrunCount() const { return m_underrunCount; }

private:
    static constexpr const char *TAG = "AudioPipe";
    static constexpr uint32_t kMaxBackpressureSpins = 30;
    static constexpr uint32_t kGainRampStep = 64;

    uint32_t unlockedFillFrames() const {
        return (m_writeIdx >= m_readIdx)
                   ? (m_writeIdx - m_readIdx)
                   : (m_ringFrameCount - m_readIdx + m_writeIdx);
    }

    static int32_t IRAM_ATTR loadQ31(const uint8_t *p, uint32_t bytesPerSample) {
        if (bytesPerSample == 2) {
            int16_t v = (int16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
            return ((int32_t)v) << 16;
        }
        if (bytesPerSample == 3) {
            int32_t v = ((int32_t)p[0]) | ((int32_t)p[1] << 8) | ((int32_t)p[2] << 16);
            v = (v << 8) >> 8;
            return v << 8;
        }
        uint32_t v = ((uint32_t)p[0]) | ((uint32_t)p[1] << 8) |
                     ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
        return (int32_t)v;
    }

    int32_t *m_outBuf = nullptr;
    int32_t *m_ringBuf = nullptr;
    uint32_t m_ringFrameCount = 0;
    SemaphoreHandle_t m_ringMutex = nullptr;

    uint32_t m_writeIdx = 0;
    uint32_t m_readIdx = 0;
    uint32_t m_dropCount = 0;
    uint32_t m_underrunCount = 0;

    volatile bool m_audioActive = false;
    volatile uint32_t m_targetGainQ16 = 65536u;
    uint32_t m_currentGainQ16 = 65536u;
    uint8_t m_volume = 127;

    TaskHandle_t m_renderTask = nullptr;
};
