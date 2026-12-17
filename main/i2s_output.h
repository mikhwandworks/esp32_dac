#pragma once

#include <stdint.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "driver/i2s_std.h"
#include "driver/i2s_common.h"
#include "esp_log.h"
#include "app_config.h"

/**
 * Manages ESP32 I2S master output for a PCM5102A DAC (32-bit stereo Philips I2S,
 * no external MCLK needed because PCM5102A generates its clock from BCK).
 */
class I2SOutput {
public:
    I2SOutput() = default;

    ~I2SOutput() {
        if (m_txHandle) {
            i2s_channel_disable(m_txHandle);
            i2s_del_channel(m_txHandle);
        }
        if (m_mutex) {
            vSemaphoreDelete(m_mutex);
        }
    }

    esp_err_t init(uint32_t sampleRate) {
        if (m_initialized) return ESP_OK;

        m_mutex = xSemaphoreCreateMutex();
        if (!m_mutex) {
            ESP_LOGE(TAG, "Failed to create I2S mutex");
            return ESP_ERR_NO_MEM;
        }

        i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(APP_I2S_PORT, I2S_ROLE_MASTER);
        chan_cfg.auto_clear = true;
        // Small DMA bridge; jitter buffering lives in the Q1.31 software ring.
        chan_cfg.dma_desc_num = 3;
        chan_cfg.dma_frame_num = 128;

        esp_err_t err = i2s_new_channel(&chan_cfg, &m_txHandle, nullptr);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "i2s_new_channel failed: %s", esp_err_to_name(err));
            return err;
        }

        i2s_std_clk_config_t clk_cfg = makeClockConfig(sampleRate, true);
        i2s_std_config_t std_cfg = {
            .clk_cfg = clk_cfg,
            .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_STEREO),
            .gpio_cfg = {
                .mclk = I2S_GPIO_UNUSED,
                .bclk = (gpio_num_t)APP_I2S_BCK_PIN,
                .ws   = (gpio_num_t)APP_I2S_LRCK_PIN,
                .dout = (gpio_num_t)APP_I2S_DATA_PIN,
                .din  = I2S_GPIO_UNUSED,
                .invert_flags = { .mclk_inv = false, .bclk_inv = false, .ws_inv = false },
            },
        };

        err = i2s_channel_init_std_mode(m_txHandle, &std_cfg);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "I2S APLL init failed (%s), falling back to default clock", esp_err_to_name(err));
            std_cfg.clk_cfg = makeClockConfig(sampleRate, false);
            err = i2s_channel_init_std_mode(m_txHandle, &std_cfg);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "i2s_channel_init_std_mode failed: %s", esp_err_to_name(err));
                i2s_del_channel(m_txHandle);
                m_txHandle = nullptr;
                return err;
            }
            m_usingApll = false;
        } else {
            m_usingApll = true;
        }

        err = i2s_channel_enable(m_txHandle);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "i2s_channel_enable failed: %s", esp_err_to_name(err));
            i2s_del_channel(m_txHandle);
            m_txHandle = nullptr;
            return err;
        }

        m_initialized = true;
        m_sampleRate = sampleRate;
        ESP_LOGI(TAG, "I2S initialized (%s): %u Hz, 32-bit stereo, BCK=%d LRCK=%d DATA=%d",
                 m_usingApll ? "APLL" : "PLL", (unsigned)sampleRate,
                 APP_I2S_BCK_PIN, APP_I2S_LRCK_PIN, APP_I2S_DATA_PIN);
        return ESP_OK;
    }

    void updateClock(uint32_t sampleRate) {
        if (!m_initialized || !m_txHandle) return;
        if (sampleRate == 0) sampleRate = APP_I2S_DEFAULT_SR;
        if (m_sampleRate == sampleRate) return;

        lock();
        m_reconfig = true;

        i2s_channel_disable(m_txHandle);

        i2s_std_clk_config_t clk_cfg = makeClockConfig(sampleRate, true);
        esp_err_t err = i2s_channel_reconfig_std_clock(m_txHandle, &clk_cfg);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "I2S APLL clock update failed (%s), falling back to default clock",
                     esp_err_to_name(err));
            clk_cfg = makeClockConfig(sampleRate, false);
            err = i2s_channel_reconfig_std_clock(m_txHandle, &clk_cfg);
            if (err == ESP_OK) {
                m_usingApll = false;
            }
        } else {
            m_usingApll = true;
        }

        if (err == ESP_OK) {
            m_sampleRate = sampleRate;
            ESP_LOGI(TAG, "I2S %s clock updated: %u Hz",
                     m_usingApll ? "APLL" : "PLL", (unsigned)sampleRate);
        } else {
            ESP_LOGE(TAG, "i2s_channel_reconfig_std_clock failed: %s", esp_err_to_name(err));
        }

        i2s_channel_enable(m_txHandle);
        zeroDmaLocked();
        m_reconfig = false;
        unlock();
    }

    void zeroDMA() {
        if (!m_initialized || !m_txHandle) return;
        lock();
        zeroDmaLocked();
        unlock();
    }

    size_t write(const void *data, size_t bytes) {
        if (!m_initialized || m_reconfig || !m_txHandle) return 0;

        const uint8_t *ptr = static_cast<const uint8_t *>(data);
        size_t remaining = bytes;
        size_t totalWritten = 0;

        lock();
        while (remaining > 0 && !m_reconfig) {
            size_t written = 0;
            esp_err_t err = i2s_channel_write(m_txHandle, ptr, remaining, &written, pdMS_TO_TICKS(50));
            if (err != ESP_OK && err != ESP_ERR_TIMEOUT) {
                break;
            }
            totalWritten += written;
            if (written == 0) break;
            ptr += written;
            remaining -= written;
        }
        unlock();
        return totalWritten;
    }

    uint32_t getSampleRate() const { return m_sampleRate; }

private:
    static constexpr const char *TAG = "I2S";

    static i2s_std_clk_config_t makeClockConfig(uint32_t sampleRate, bool useApll) {
        i2s_std_clk_config_t cfg = I2S_STD_CLK_DEFAULT_CONFIG(sampleRate);
        if (useApll) {
            cfg.clk_src = I2S_CLK_SRC_APLL;
        }
        cfg.mclk_multiple = I2S_MCLK_MULTIPLE_256;
        return cfg;
    }

    void zeroDmaLocked() {
        uint8_t silence[512];
        memset(silence, 0, sizeof(silence));
        size_t written = 0;
        i2s_channel_write(m_txHandle, silence, sizeof(silence), &written, 0);
        i2s_channel_disable(m_txHandle);
        i2s_channel_enable(m_txHandle);
    }

    void lock() {
        if (m_mutex) xSemaphoreTake(m_mutex, portMAX_DELAY);
    }

    void unlock() {
        if (m_mutex) xSemaphoreGive(m_mutex);
    }

    bool m_initialized = false;
    uint32_t m_sampleRate = 0;
    volatile bool m_reconfig = false;
    bool m_usingApll = false;
    SemaphoreHandle_t m_mutex = nullptr;
    i2s_chan_handle_t m_txHandle = nullptr;
};
