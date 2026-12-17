#pragma once

#include <stdint.h>
#include <string>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_a2dp_api.h"
#include "esp_avrc_api.h"
#include "esp_gap_bt_api.h"
#include "sys/lock.h"

using a2dp_stream_reader_cb = void (*)(const uint8_t *data, uint32_t len);
using a2dp_connection_state_cb = void (*)(esp_a2d_connection_state_t state);
using a2dp_audio_state_cb = void (*)(esp_a2d_audio_state_t state);
using a2dp_codec_config_cb = void (*)(const char *codecName, uint32_t rate, uint8_t bps, uint8_t channels);
using a2dp_volume_change_cb = void (*)(uint8_t volume);

/**
 * Minimal Classic Bluetooth A2DP Sink + AVRCP wrapper using ESP-IDF Bluedroid
 * with extended codec support (LDAC, aptX-HD, aptX, aptX-LL, AAC, Opus, SBC).
 */
class A2DPSink {
public:
    A2DPSink();
    ~A2DPSink();

    void start(const char *deviceName, int taskCore = 1);

    void set_stream_reader(a2dp_stream_reader_cb cb) { m_streamReader = cb; }
    void set_codec_config_callback(a2dp_codec_config_cb cb) { m_codecConfigCb = cb; }
    void set_on_connection_state_changed(a2dp_connection_state_cb cb) { m_connStateCb = cb; }
    void set_on_audio_state_changed(a2dp_audio_state_cb cb) { m_audioStateCb = cb; }
    void set_on_volume_change(a2dp_volume_change_cb cb) { m_volumeCb = cb; }

    void set_initial_volume(uint8_t volume);
    uint8_t get_volume();

private:
    static constexpr const char *TAG = "A2DPSink";
    static constexpr uint16_t APP_SIG_WORK_DISPATCH = 0x01;

    static A2DPSink *s_instance;

    static void gap_cb_trampoline(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t *param);
    static void a2d_cb_trampoline(esp_a2d_cb_event_t event, esp_a2d_cb_param_t *param);
    static void rc_ct_cb_trampoline(esp_avrc_ct_cb_event_t event, esp_avrc_ct_cb_param_t *param);
    static void rc_tg_cb_trampoline(esp_avrc_tg_cb_event_t event, esp_avrc_tg_cb_param_t *param);
    static void data_cb_trampoline(const uint8_t *data, uint32_t len);
    static void app_task_trampoline(void *arg);

    void gap_cb(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t *param);
    void a2d_cb(esp_a2d_cb_event_t event, esp_a2d_cb_param_t *param);
    void rc_ct_cb(esp_avrc_ct_cb_event_t event, esp_avrc_ct_cb_param_t *param);
    void rc_tg_cb(esp_avrc_tg_cb_event_t event, esp_avrc_tg_cb_param_t *param);
    void data_cb(const uint8_t *data, uint32_t len);
    void app_task(void *arg);

    void handle_stack_init(uint16_t event, void *p_param);
    void handle_a2d_evt(uint16_t event, void *p_param);
    void handle_avrc_ct_evt(uint16_t event, void *p_param);
    void handle_avrc_tg_evt(uint16_t event, void *p_param);
    void handle_volume_from_controller(uint8_t volume);

    bool dispatch(void (*cb)(uint16_t, void *), uint16_t event, void *param, int paramLen);

    std::string m_deviceName;
    QueueHandle_t m_taskQueue = nullptr;
    TaskHandle_t m_taskHandle = nullptr;

    _lock_t m_volumeLock;
    uint8_t m_volume = 80;
    bool m_volumeNotify = false;
    esp_avrc_rn_evt_cap_mask_t m_peerRnCap = {0};

    a2dp_stream_reader_cb m_streamReader = nullptr;
    a2dp_codec_config_cb m_codecConfigCb = nullptr;
    a2dp_connection_state_cb m_connStateCb = nullptr;
    a2dp_audio_state_cb m_audioStateCb = nullptr;
    a2dp_volume_change_cb m_volumeCb = nullptr;
};
