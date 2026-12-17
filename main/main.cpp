/*
 * Minimal ESP32-WROVER + PCM5102A Bluetooth A2DP Receiver
 * Supports LDAC, aptX-HD, aptX, aptX-LL, AAC, Opus, and SBC.
 */

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_bt.h"
#include "esp_bt_main.h"
#include "esp_log.h"
#include "nvs_flash.h"

#include "app_config.h"
#include "a2dp_sink.h"
#include "audio_pipeline.h"
#include "i2s_output.h"

static const char *TAG = "Main";

static I2SOutput     g_i2s;
static AudioPipeline g_pipeline;
static A2DPSink      g_a2dp;
static TaskHandle_t  g_renderTask = nullptr;

static volatile uint8_t g_bitsPerSample = 16;
static volatile uint8_t g_channels = 2;
static volatile bool    g_reconfiguring = false;

static void audioRenderTask(void * /*arg*/) {
    const TickType_t waitTicks = pdMS_TO_TICKS(10) ? pdMS_TO_TICKS(10) : 1;

    while (true) {
        ulTaskNotifyTake(pdTRUE, waitTicks);

        uint32_t chunks = 0;
        while (g_pipeline.renderAvailable(g_i2s)) {
            if (++chunks >= 16) {
                taskYIELD();
                chunks = 0;
            }
        }
    }
}

static void onCodecConfig(const char *codecName, uint32_t rate, uint8_t bps, uint8_t channels) {
    ESP_LOGI(TAG, "Codec configured: %s | %u Hz | %u-bit | %u ch",
             codecName, (unsigned)rate, (unsigned)bps, (unsigned)channels);

    g_reconfiguring = true;
    g_pipeline.clear();

    g_bitsPerSample = bps ? bps : 16;
    g_channels = channels ? channels : 2;
    g_i2s.updateClock(rate);

    g_reconfiguring = false;
}

static void onStreamData(const uint8_t *data, uint32_t len) {
    if (g_reconfiguring) return;
    g_pipeline.enqueueFromBt(data, len, g_bitsPerSample, g_channels);
}

static void onConnectionState(esp_a2d_connection_state_t state) {
    if (state == ESP_A2D_CONNECTION_STATE_DISCONNECTED) {
        ESP_LOGI(TAG, "Phone disconnected");
        g_pipeline.clear();
        g_i2s.zeroDMA();
    } else if (state == ESP_A2D_CONNECTION_STATE_CONNECTED) {
        ESP_LOGI(TAG, "Phone connected");
    }
}

static void onAudioState(esp_a2d_audio_state_t state) {
    if (state == ESP_A2D_AUDIO_STATE_SUSPEND) {
        ESP_LOGI(TAG, "Audio stream suspended");
        g_pipeline.clear();
        g_i2s.zeroDMA();
    } else if (state == ESP_A2D_AUDIO_STATE_STARTED) {
        ESP_LOGI(TAG, "Audio stream started");
    }
}

static void onVolumeChange(uint8_t volume) {
    g_pipeline.setVolume(volume);
    ESP_LOGI(TAG, "Volume: %u / 127", (unsigned)volume);
}

extern "C" void app_main(void) {
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ESP_ERROR_CHECK(nvs_flash_init());
    }

    ESP_LOGI(TAG, "Starting ESP32-WROVER + PCM5102A A2DP Sink...");

    if (g_i2s.init(APP_I2S_DEFAULT_SR) != ESP_OK) {
        ESP_LOGE(TAG, "I2S initialization failed");
        return;
    }

    if (!g_pipeline.init()) {
        ESP_LOGE(TAG, "Audio pipeline initialization failed");
        return;
    }

    if (xTaskCreatePinnedToCore(audioRenderTask, "audio_render", 4096, nullptr,
                                configMAX_PRIORITIES - 2, &g_renderTask, 0) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create audio_render task");
        return;
    }
    g_pipeline.setRenderTaskHandle(g_renderTask);

    // Classic Bluetooth only: free BLE controller memory to maximize SRAM headroom.
    ESP_ERROR_CHECK(esp_bt_controller_mem_release(ESP_BT_MODE_BLE));

    esp_bt_controller_config_t btCfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_bt_controller_init(&btCfg));
    ESP_ERROR_CHECK(esp_bt_controller_enable(ESP_BT_MODE_CLASSIC_BT));

    esp_bluedroid_config_t bluedroidCfg = BT_BLUEDROID_INIT_CONFIG_DEFAULT();
    bluedroidCfg.ssp_en = true;
    ESP_ERROR_CHECK(esp_bluedroid_init_with_cfg(&bluedroidCfg));
    ESP_ERROR_CHECK(esp_bluedroid_enable());

    g_a2dp.set_initial_volume(APP_AUDIO_INITIAL_VOLUME);
    g_a2dp.set_stream_reader(onStreamData);
    g_a2dp.set_codec_config_callback(onCodecConfig);
    g_a2dp.set_on_connection_state_changed(onConnectionState);
    g_a2dp.set_on_audio_state_changed(onAudioState);
    g_a2dp.set_on_volume_change(onVolumeChange);

    g_a2dp.start(APP_BT_DEVICE_NAME, 1);

    ESP_LOGI(TAG, "Ready. Pair with '%s' from your phone and play music.", APP_BT_DEVICE_NAME);
}
