#include "a2dp_sink.h"

#include <stdlib.h>
#include <string.h>
#include "esp_err.h"
#include "esp_log.h"
#include "esp_bt.h"
#include "esp_bt_main.h"

// Vendor codec identifiers
#define A2DP_LDAC_VENDOR_ID             0x0000012D
#define A2DP_LDAC_CODEC_ID              0x00AA
#define A2DP_LDAC_SAMPLING_FREQ_MASK    0x3F
#define A2DP_LDAC_SAMPLING_FREQ_44100   0x20
#define A2DP_LDAC_SAMPLING_FREQ_48000   0x10
#define A2DP_LDAC_SAMPLING_FREQ_88200   0x08
#define A2DP_LDAC_SAMPLING_FREQ_96000   0x04
#define A2DP_LDAC_SAMPLING_FREQ_176400  0x02
#define A2DP_LDAC_SAMPLING_FREQ_192000  0x01
#define A2DP_LDAC_CHANNEL_MODE_MASK     0x07
#define A2DP_LDAC_CHANNEL_MODE_MONO     0x04

#define A2DP_APTX_VENDOR_ID             0x0000004F
#define A2DP_APTX_CODEC_ID              0x0001
#define A2DP_APTX_HD_VENDOR_ID          0x000000D7
#define A2DP_APTX_HD_CODEC_ID           0x0024
#define A2DP_APTX_LL_VENDOR_ID          0x0000000A
#define A2DP_APTX_LL_CODEC_ID           0x0002

#define A2DP_OPUS_ANDROID_VENDOR_ID     0x000000E0
#define A2DP_OPUS_ANDROID_CODEC_ID      0x0001
#define A2DP_OPUS_PIPEWIRE_VENDOR_ID    0x000005F1
#define A2DP_OPUS_PIPEWIRE_CODEC_ID     0x1005

A2DPSink *A2DPSink::s_instance = nullptr;

struct bt_app_msg_t {
    uint16_t sig;
    uint16_t event;
    void *param;
    void (*cb)(uint16_t event, void *param);
};

A2DPSink::A2DPSink() {
    s_instance = this;
    _lock_init(&m_volumeLock);
}

A2DPSink::~A2DPSink() {
    if (m_taskHandle) {
        vTaskDelete(m_taskHandle);
        m_taskHandle = nullptr;
    }
    if (m_taskQueue) {
        vQueueDelete(m_taskQueue);
        m_taskQueue = nullptr;
    }
    _lock_close(&m_volumeLock);
}

void A2DPSink::gap_cb_trampoline(esp_bt_gap_cb_event_t e, esp_bt_gap_cb_param_t *p) {
    if (s_instance) s_instance->gap_cb(e, p);
}
void A2DPSink::a2d_cb_trampoline(esp_a2d_cb_event_t e, esp_a2d_cb_param_t *p) {
    if (s_instance) s_instance->a2d_cb(e, p);
}
void A2DPSink::rc_ct_cb_trampoline(esp_avrc_ct_cb_event_t e, esp_avrc_ct_cb_param_t *p) {
    if (s_instance) s_instance->rc_ct_cb(e, p);
}
void A2DPSink::rc_tg_cb_trampoline(esp_avrc_tg_cb_event_t e, esp_avrc_tg_cb_param_t *p) {
    if (s_instance) s_instance->rc_tg_cb(e, p);
}
void A2DPSink::data_cb_trampoline(const uint8_t *data, uint32_t len) {
    if (s_instance) s_instance->data_cb(data, len);
}
void A2DPSink::app_task_trampoline(void *arg) {
    if (s_instance) s_instance->app_task(arg);
}

void A2DPSink::set_initial_volume(uint8_t volume) {
    if (volume > 127) volume = 127;
    _lock_acquire(&m_volumeLock);
    m_volume = volume;
    _lock_release(&m_volumeLock);
}

uint8_t A2DPSink::get_volume() {
    _lock_acquire(&m_volumeLock);
    uint8_t v = m_volume;
    _lock_release(&m_volumeLock);
    return v;
}

void A2DPSink::start(const char *deviceName, int taskCore) {
    m_deviceName = deviceName ? deviceName : "ESP32-WROVER-DAC";

    // Headless audio sink: Just-Works SSP pairing + legacy PIN fallback.
    esp_bt_io_cap_t iocap = ESP_BT_IO_CAP_NONE;
    esp_bt_gap_set_security_param(ESP_BT_SP_IOCAP_MODE, &iocap, sizeof(uint8_t));

    esp_bt_pin_code_t pinCode = {'1', '2', '3', '4'};
    esp_bt_gap_set_pin(ESP_BT_PIN_TYPE_FIXED, 4, pinCode);

    m_taskQueue = xQueueCreate(20, sizeof(bt_app_msg_t));
    if (!m_taskQueue) {
        ESP_LOGE(TAG, "Failed to create BT app queue");
        return;
    }

    if (xTaskCreatePinnedToCore(app_task_trampoline, "btAppTask", 3072, this,
                                configMAX_PRIORITIES - 3, &m_taskHandle, taskCore) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create btAppTask");
        vQueueDelete(m_taskQueue);
        m_taskQueue = nullptr;
        return;
    }

    dispatch([](uint16_t e, void *p) {
        if (s_instance) s_instance->handle_stack_init(e, p);
    }, 0, nullptr, 0);
}

bool A2DPSink::dispatch(void (*cb)(uint16_t, void *), uint16_t event, void *param, int paramLen) {
    if (!m_taskQueue) return false;
    bt_app_msg_t msg = {};
    msg.sig = APP_SIG_WORK_DISPATCH;
    msg.event = event;
    msg.cb = cb;
    if (paramLen > 0 && param != nullptr) {
        msg.param = malloc((size_t)paramLen);
        if (!msg.param) return false;
        memcpy(msg.param, param, (size_t)paramLen);
    }
    if (xQueueSend(m_taskQueue, &msg, portMAX_DELAY) != pdPASS) {
        free(msg.param);
        return false;
    }
    return true;
}

void A2DPSink::app_task(void *arg) {
    bt_app_msg_t msg;
    while (true) {
        if (xQueueReceive(m_taskQueue, &msg, portMAX_DELAY) == pdPASS) {
            if (msg.sig == APP_SIG_WORK_DISPATCH && msg.cb) {
                msg.cb(msg.event, msg.param);
                free(msg.param);
            }
        }
    }
}

void A2DPSink::handle_stack_init(uint16_t /*event*/, void * /*p_param*/) {
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_bt_gap_set_device_name(m_deviceName.c_str()));
    esp_bt_gap_register_callback(gap_cb_trampoline);

    esp_avrc_ct_register_callback(rc_ct_cb_trampoline);
    esp_avrc_ct_init();

    esp_avrc_tg_register_callback(rc_tg_cb_trampoline);
    esp_avrc_tg_init();

    esp_avrc_rn_evt_cap_mask_t evtSet = {};
    esp_avrc_rn_evt_bit_mask_operation(ESP_AVRC_BIT_MASK_OP_SET, &evtSet, ESP_AVRC_RN_VOLUME_CHANGE);
    esp_avrc_tg_set_rn_evt_cap(&evtSet);

    esp_a2d_register_callback(a2d_cb_trampoline);
    esp_a2d_sink_init();
    esp_a2d_sink_register_data_callback(data_cb_trampoline);

    esp_err_t err = esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_GENERAL_DISCOVERABLE);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "set_scan_mode failed: %s", esp_err_to_name(err));
    } else {
        ESP_LOGI(TAG, "Bluetooth Classic A2DP Sink ready as '%s'", m_deviceName.c_str());
    }
}

void A2DPSink::gap_cb(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t *param) {
    switch (event) {
    case ESP_BT_GAP_AUTH_CMPL_EVT:
        if (param->auth_cmpl.stat == ESP_BT_STATUS_SUCCESS) {
            ESP_LOGI(TAG, "Paired/authenticated with: %s", param->auth_cmpl.device_name);
        } else {
            ESP_LOGE(TAG, "Authentication failed, status=%d", param->auth_cmpl.stat);
        }
        break;
    case ESP_BT_GAP_CFM_REQ_EVT:
        esp_bt_gap_ssp_confirm_reply(param->cfm_req.bda, true);
        break;
    case ESP_BT_GAP_PIN_REQ_EVT: {
        esp_bt_pin_code_t pinCode = {'1', '2', '3', '4'};
        esp_bt_gap_pin_reply(param->pin_req.bda, true, 4, pinCode);
        break;
    }
    default:
        break;
    }
}

void A2DPSink::a2d_cb(esp_a2d_cb_event_t event, esp_a2d_cb_param_t *param) {
    dispatch([](uint16_t e, void *p) {
        if (s_instance) s_instance->handle_a2d_evt(e, p);
    }, (uint16_t)event, param, sizeof(esp_a2d_cb_param_t));
}

void A2DPSink::handle_a2d_evt(uint16_t event, void *p_param) {
    auto *a2d = static_cast<esp_a2d_cb_param_t *>(p_param);

    switch (event) {
    case ESP_A2D_CONNECTION_STATE_EVT: {
        const esp_a2d_connection_state_t state = a2d->conn_stat.state;
        const uint8_t *bda = a2d->conn_stat.remote_bda;
        ESP_LOGI(TAG, "A2DP connection state=%d [%02x:%02x:%02x:%02x:%02x:%02x]",
                 (int)state, bda[0], bda[1], bda[2], bda[3], bda[4], bda[5]);

        if (state == ESP_A2D_CONNECTION_STATE_DISCONNECTED) {
            esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_GENERAL_DISCOVERABLE);
        } else if (state == ESP_A2D_CONNECTION_STATE_CONNECTED) {
            esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_NON_DISCOVERABLE);
        }

        if (m_connStateCb) m_connStateCb(state);
        break;
    }
    case ESP_A2D_AUDIO_STATE_EVT:
        if (m_audioStateCb) m_audioStateCb(a2d->audio_stat.state);
        break;

    case ESP_A2D_AUDIO_CFG_EVT: {
        const esp_a2d_mcc_t *mcc = &a2d->audio_cfg.mcc;
        const char *codecName = "Unknown";
        uint32_t sr = 44100;
        uint8_t bits = 16;
        uint8_t ch = 2;

        if (mcc->type == ESP_A2D_MCT_SBC) {
            codecName = "SBC";
            if (mcc->cie.sbc_info.samp_freq & ESP_A2D_SBC_CIE_SF_16K) sr = 16000;
            else if (mcc->cie.sbc_info.samp_freq & ESP_A2D_SBC_CIE_SF_32K) sr = 32000;
            else if (mcc->cie.sbc_info.samp_freq & ESP_A2D_SBC_CIE_SF_44K) sr = 44100;
            else if (mcc->cie.sbc_info.samp_freq & ESP_A2D_SBC_CIE_SF_48K) sr = 48000;
            if (mcc->cie.sbc_info.ch_mode == ESP_A2D_SBC_CIE_CH_MODE_MONO) ch = 1;
        } else if (mcc->type == ESP_A2D_MCT_M24) {
            codecName = "AAC";
            const esp_a2d_cie_m24_t &aac = mcc->cie.m24_info;
            uint16_t sfBits = ((uint16_t)aac.samp_freq1 << 4) | (aac.samp_freq2 & 0x0F);
            if (sfBits & 0x800) sr = 8000;
            else if (sfBits & 0x400) sr = 11025;
            else if (sfBits & 0x200) sr = 12000;
            else if (sfBits & 0x100) sr = 16000;
            else if (sfBits & 0x080) sr = 22050;
            else if (sfBits & 0x040) sr = 24000;
            else if (sfBits & 0x020) sr = 32000;
            else if (sfBits & 0x010) sr = 44100;
            else if (sfBits & 0x008) sr = 48000;
            else if (sfBits & 0x004) sr = 64000;
            else if (sfBits & 0x002) sr = 88200;
            else if (sfBits & 0x001) sr = 96000;
            if ((aac.ch & ESP_A2D_M24_CIE_CH_1) && !(aac.ch & ESP_A2D_M24_CIE_CH_2)) {
                ch = 1;
            }
            bits = 16;
        } else if (mcc->type == ESP_A2D_MCT_NON_A2DP) {
            const uint8_t *raw = mcc->cie.ldac;
            uint32_t vendorId = (uint32_t)raw[0] | ((uint32_t)raw[1] << 8) |
                                ((uint32_t)raw[2] << 16) | ((uint32_t)raw[3] << 24);
            uint16_t codecId = (uint16_t)raw[4] | ((uint16_t)raw[5] << 8);

            if (vendorId == A2DP_LDAC_VENDOR_ID && codecId == A2DP_LDAC_CODEC_ID) {
                codecName = "LDAC";
                uint8_t srBits = raw[6] & A2DP_LDAC_SAMPLING_FREQ_MASK;
                if (srBits & A2DP_LDAC_SAMPLING_FREQ_44100) sr = 44100;
                else if (srBits & A2DP_LDAC_SAMPLING_FREQ_48000) sr = 48000;
                else if (srBits & A2DP_LDAC_SAMPLING_FREQ_88200) sr = 88200;
                else if (srBits & A2DP_LDAC_SAMPLING_FREQ_96000) sr = 96000;
                else if (srBits & A2DP_LDAC_SAMPLING_FREQ_176400) sr = 176400;
                else if (srBits & A2DP_LDAC_SAMPLING_FREQ_192000) sr = 192000;
                if ((raw[7] & A2DP_LDAC_CHANNEL_MODE_MASK) == A2DP_LDAC_CHANNEL_MODE_MONO) ch = 1;
                bits = 24;
            } else if (vendorId == A2DP_APTX_VENDOR_ID && codecId == A2DP_APTX_CODEC_ID) {
                codecName = "aptX";
                if (raw[6] & 0x20) sr = 44100;
                else if (raw[6] & 0x10) sr = 48000;
                if ((raw[6] & 0x0F) == 0x01) ch = 1;
                bits = 32;
            } else if (vendorId == A2DP_APTX_HD_VENDOR_ID && codecId == A2DP_APTX_HD_CODEC_ID) {
                codecName = "aptX-HD";
                if (raw[6] & 0x20) sr = 44100;
                else if (raw[6] & 0x10) sr = 48000;
                if ((raw[6] & 0x0F) == 0x01) ch = 1;
                bits = 32;
            } else if (vendorId == A2DP_APTX_LL_VENDOR_ID && codecId == A2DP_APTX_LL_CODEC_ID) {
                codecName = "aptX-LL";
                if (raw[6] & 0x20) sr = 44100;
                else sr = 48000;
                bits = 32;
            } else if (vendorId == A2DP_OPUS_ANDROID_VENDOR_ID && codecId == A2DP_OPUS_ANDROID_CODEC_ID) {
                codecName = "Opus (Android)";
                sr = 48000;
                bits = 16;
                ch = ((raw[6] & 0x07) == 0x01) ? 1 : 2;
            } else if (vendorId == A2DP_OPUS_PIPEWIRE_VENDOR_ID && codecId == A2DP_OPUS_PIPEWIRE_CODEC_ID) {
                codecName = "Opus (05)";
                sr = 48000;
                bits = 16;
                ch = (raw[6] == 1) ? 1 : 2;
            } else {
                codecName = "Vendor";
                sr = 48000;
                bits = 32;
                ESP_LOGW(TAG, "Unknown vendor codec vendorId=0x%08lX codecId=0x%04X",
                         (unsigned long)vendorId, (unsigned)codecId);
            }
        }

        if (m_codecConfigCb) m_codecConfigCb(codecName, sr, bits, ch);
        break;
    }

    case ESP_A2D_SNK_GET_DELAY_VALUE_EVT:
        // Report 150 ms extra sink delay (1/10 ms units) for LDAC jitter headroom.
        esp_a2d_sink_set_delay_value(a2d->a2d_get_delay_value_stat.delay_value + 1500);
        break;

    default:
        break;
    }
}

void A2DPSink::data_cb(const uint8_t *data, uint32_t len) {
    if (m_streamReader) m_streamReader(data, len);
}

void A2DPSink::rc_ct_cb(esp_avrc_ct_cb_event_t event, esp_avrc_ct_cb_param_t *param) {
    dispatch([](uint16_t e, void *p) {
        if (s_instance) s_instance->handle_avrc_ct_evt(e, p);
    }, (uint16_t)event, param, sizeof(esp_avrc_ct_cb_param_t));
}

void A2DPSink::handle_avrc_ct_evt(uint16_t event, void *p_param) {
    auto *rc = static_cast<esp_avrc_ct_cb_param_t *>(p_param);
    switch (event) {
    case ESP_AVRC_CT_CONNECTION_STATE_EVT:
        if (rc->conn_stat.connected) {
            esp_avrc_ct_send_get_rn_capabilities_cmd(0);
        } else {
            m_peerRnCap.bits = 0;
        }
        break;
    case ESP_AVRC_CT_GET_RN_CAPABILITIES_RSP_EVT:
        m_peerRnCap.bits = rc->get_rn_caps_rsp.evt_set.bits;
        break;
    default:
        break;
    }
}

void A2DPSink::rc_tg_cb(esp_avrc_tg_cb_event_t event, esp_avrc_tg_cb_param_t *param) {
    dispatch([](uint16_t e, void *p) {
        if (s_instance) s_instance->handle_avrc_tg_evt(e, p);
    }, (uint16_t)event, param, sizeof(esp_avrc_tg_cb_param_t));
}

void A2DPSink::handle_avrc_tg_evt(uint16_t event, void *p_param) {
    auto *rc = static_cast<esp_avrc_tg_cb_param_t *>(p_param);
    switch (event) {
    case ESP_AVRC_TG_SET_ABSOLUTE_VOLUME_CMD_EVT:
        handle_volume_from_controller(rc->set_abs_vol.volume);
        break;
    case ESP_AVRC_TG_REGISTER_NOTIFICATION_EVT:
        if (rc->reg_ntf.event_id == ESP_AVRC_RN_VOLUME_CHANGE) {
            m_volumeNotify = true;
            esp_avrc_rn_param_t rnParam = {};
            rnParam.volume = get_volume();
            esp_avrc_tg_send_rn_rsp(ESP_AVRC_RN_VOLUME_CHANGE, ESP_AVRC_RN_RSP_INTERIM, &rnParam);
        }
        break;
    default:
        break;
    }
}

void A2DPSink::handle_volume_from_controller(uint8_t volume) {
    if (volume > 127) volume = 127;
    _lock_acquire(&m_volumeLock);
    m_volume = volume;
    _lock_release(&m_volumeLock);

    if (m_volumeCb) m_volumeCb(volume);

    if (m_volumeNotify) {
        esp_avrc_rn_param_t rnParam = {};
        rnParam.volume = volume;
        esp_avrc_tg_send_rn_rsp(ESP_AVRC_RN_VOLUME_CHANGE, ESP_AVRC_RN_RSP_CHANGED, &rnParam);
        m_volumeNotify = false;
    }
}
