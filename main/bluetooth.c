#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "esp_bt.h"
#include "esp_bt_main.h"
#include "esp_gap_bt_api.h"
#include "esp_a2dp_api.h"
#include "esp_avrc_api.h"
#include "esp_spp_api.h"
#include "esp_log.h"
#include "speaker.h"

#define DEVICE_NAME "ESP32-BLMusic"
static const char *TAG = "bluetooth";
enum { OFF, SBC, AAC, APTX, APTX_HD, APTX_LL, LDAC, SINGLE=16, TWICE=32, WIDE=64 };
static atomic_uint format;
const char *bluetooth_codec(void)
{
    static const char *const names[]={"none","SBC","AAC","aptX","aptX-HD","aptX-LL","LDAC"};
    return names[format & 15];
}

static unsigned select_codec(const esp_a2d_mcc_t *m, unsigned *hz)
{
    if (m->type==ESP_A2D_MCT_SBC) {
        const esp_a2d_cie_sbc_t *s=&m->cie.sbc_info;
        unsigned flags=s->ch_mode==ESP_A2D_SBC_CIE_CH_MODE_MONO ? SINGLE : 0;
        switch (s->samp_freq) {
        case ESP_A2D_SBC_CIE_SF_16K: *hz=32000; flags|=TWICE; break;
        case ESP_A2D_SBC_CIE_SF_32K: *hz=32000; break;
        case ESP_A2D_SBC_CIE_SF_44K: *hz=44100; break;
        case ESP_A2D_SBC_CIE_SF_48K: *hz=48000; break;
        default: return OFF;
        }
        return SBC|flags;
    }
#if CONFIG_BT_A2DP_AAC_DECODER
    if (m->type==ESP_A2D_MCT_M24) {
        const esp_a2d_cie_m24_t *a=&m->cie.m24_info;
        if (a->samp_freq1==ESP_A2D_M24_CIE_SF1_44K && !a->samp_freq2) *hz=44100;
        else if (a->samp_freq2==ESP_A2D_M24_CIE_SF2_48K && !a->samp_freq1) *hz=48000;
        else return OFF;
        if (a->ch==ESP_A2D_M24_CIE_CH_1) return AAC|SINGLE;
        return a->ch==ESP_A2D_M24_CIE_CH_2 ? AAC : OFF;
    }
#endif
#if CONFIG_BT_A2DP_LDAC_DECODER
    if (m->type==ESP_A2D_MCT_NON_A2DP && !memcmp(m->cie.ldac,"\x2d\x01\x00\x00\xaa\x00",6)) {
        const uint8_t *v=m->cie.ldac;
        switch (v[6]&63) {
        case 32: *hz=44100; break;
        case 16: *hz=48000; break;
        case 8: *hz=88200; break;
        case 4: *hz=96000; break;
        default: return OFF;
        }
        return LDAC|((v[7]&7)==4 ? SINGLE : 0);
    }
#endif
#if CONFIG_BT_A2DP_APTX_DECODER
    if (m->type==ESP_A2D_MCT_NON_A2DP) {
        const uint8_t *v=m->cie.aptx;
        unsigned id;
        if (v[1] || v[2] || v[3] || v[5]) return OFF;
        if (v[0]==0x4f && v[4]==1) id=APTX;
        else if (v[0]==0xd7 && v[4]==0x24) id=APTX_HD;
        else if (v[0]==0x0a && v[4]==2) id=APTX_LL;
        else return OFF;
        if ((v[6]&0xf0)==0x20) *hz=44100;
        else if ((v[6]&0xf0)==0x10) *hz=48000;
        else return OFF;
        return id|WIDE;
    }
#endif
    return OFF;
}

static void gap_event(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t *p)
{
    switch (event) {
    case ESP_BT_GAP_CFM_REQ_EVT:
        esp_bt_gap_ssp_confirm_reply(p->cfm_req.bda, true);
        break;
    case ESP_BT_GAP_PIN_REQ_EVT: {
        esp_bt_pin_code_t pin = {'1', '2', '3', '4'};
        esp_bt_gap_pin_reply(p->pin_req.bda, !p->pin_req.min_16_digit, 4, pin);
        break;
    }
    case ESP_BT_GAP_AUTH_CMPL_EVT:
        ESP_LOGI(TAG, "Pairing status: %d", p->auth_cmpl.stat);
        break;
    default:
        break;
    }
}

static void a2dp_event(esp_a2d_cb_event_t event, esp_a2d_cb_param_t *p)
{
    switch (event) {
    case ESP_A2D_AUDIO_CFG_EVT: {
        unsigned hz=0;
        unsigned next=select_codec(&p->audio_cfg.mcc,&hz);
        if (atomic_exchange(&format,OFF)!=next) audio_stream(false);
        if (!next) { ESP_LOGE(TAG,"Unsupported stream configuration"); break; }
        audio_rate(hz);
        format=next;
        ESP_LOGI(TAG,"%s: output %u Hz, %s",bluetooth_codec(),hz,(next&SINGLE)?"mono":"stereo");
        break;
    }
    case ESP_A2D_AUDIO_STATE_EVT:
        audio_stream(p->audio_stat.state == ESP_A2D_AUDIO_STATE_STARTED);
        break;
    case ESP_A2D_CONNECTION_STATE_EVT:
        ESP_LOGI(TAG, "A2DP state: %d", p->conn_stat.state);
        // Leave GAP connectable so SPP can open during playback.
        if (p->conn_stat.state == ESP_A2D_CONNECTION_STATE_CONNECTED) voice_link(true);
        if (p->conn_stat.state == ESP_A2D_CONNECTION_STATE_DISCONNECTED) {
            format=OFF; audio_stream(false); voice_link(false);
        }
        break;
    default:
        break;
    }
}

// SBC/AAC: S16. Community freeaptx: left-aligned S24 in S32LE.
static void decoded_pcm(const uint8_t *data, uint32_t len)
{
    const unsigned fmt=format;
    if (!fmt) return;
    const bool single = fmt&SINGLE, twice = fmt&TWICE;
    // Store packed S24LE to keep full precision without doubling ring memory.
    const unsigned bytes=(fmt&WIDE)?4:((fmt&15)==LDAC?3:2);
    if (bytes==3 && !single) { audio_pcm(data,len); return; }
    const unsigned stride=bytes*(single?1:2);
    uint8_t stereo[768];
    while (len >= stride) {
        size_t n = 0;
        while (len >= stride && n < sizeof(stereo)) {
            for (unsigned ch=0;ch<2;ch++) {
                const uint8_t *s=data+(single?0:ch*bytes);
                stereo[n++]=bytes==2?0:s[bytes-3];
                stereo[n++]=s[bytes-2];
                stereo[n++]=s[bytes-1];
            }
            if (twice) {
                memcpy(stereo+n,stereo+n-6,6);
                n+=6;
            }
            data += stride;
            len -= stride;
        }
        audio_pcm(stereo,n);
    }
}

static void avrc_event(esp_avrc_tg_cb_event_t event, esp_avrc_tg_cb_param_t *p)
{
    static uint8_t volume = 127;
    static bool subscribed;
    if (event==ESP_AVRC_TG_CONNECTION_STATE_EVT) subscribed=false;
    if (event == ESP_AVRC_TG_SET_ABSOLUTE_VOLUME_CMD_EVT) {
        uint8_t old=volume;
        volume = p->set_abs_vol.volume & 0x7f;
        phone_volume(volume);
        ESP_LOGI(TAG,"AVRCP volume=%u",volume);
        if (subscribed && old!=volume) {
            esp_avrc_rn_param_t response={.volume=volume};
            if (esp_avrc_tg_send_rn_rsp(ESP_AVRC_RN_VOLUME_CHANGE,ESP_AVRC_RN_RSP_CHANGED,&response)==ESP_OK) subscribed=false;
        }
    } else if (event == ESP_AVRC_TG_REGISTER_NOTIFICATION_EVT &&
               p->reg_ntf.event_id == ESP_AVRC_RN_VOLUME_CHANGE) {
        esp_avrc_rn_param_t response = {.volume = volume};
        subscribed=esp_avrc_tg_send_rn_rsp(ESP_AVRC_RN_VOLUME_CHANGE, ESP_AVRC_RN_RSP_INTERIM, &response)==ESP_OK;
    }
}

// Only one serial client. A generation number disambiguates reused RFCOMM handles.
typedef struct {
    uint32_t generation, handle;
    char line[128];
} request_t;
static QueueHandle_t requests;
static TaskHandle_t worker;
static atomic_uint generation;
static atomic_bool writing, congested;
static request_t rx;
static size_t used;
static bool invalid, connected;

static void receive_byte(uint8_t ch)
{
    if (ch == '\r' || ch == '\n') {
        if (used || invalid) {
            // Empty queued string denotes a rejected line, never execute a prefix.
            rx.line[invalid ? 0 : used] = '\0';
            if (xQueueSend(requests, &rx, 0) != pdTRUE) ESP_LOGW(TAG, "SPP command queue full");
        }
        used = 0;
        invalid = false;
    } else if (!ch || used == sizeof(rx.line) - 1) {
        invalid = true;
    } else if (!invalid) {
        rx.line[used++] = (char)ch;
    }
}

static void control_task(void *arg)
{
    request_t req;
    char reply[ESP_SPP_MAX_MTU + 1];
    for (;;) {
        xQueueReceive(requests, &req, portMAX_DELAY);
        while (req.generation == generation && (writing || congested)) {
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        }
        if (req.generation != generation) continue;
        reply[0] = '\0';
        if (req.line[0]) command(req.line, reply, sizeof(reply) - 2);
        else strcpy(reply, "ERR invalid line");
        size_t n = strnlen(reply, sizeof(reply) - 3);
        while (n && (reply[n - 1] == '\r' || reply[n - 1] == '\n')) --n;
        reply[n++] = '\r';
        reply[n++] = '\n';
        writing = true;
        if (req.generation != generation || esp_spp_write(req.handle, n, (uint8_t *)reply) != ESP_OK) {
            writing = false;
        }
    }
}

static void spp_event(esp_spp_cb_event_t event, esp_spp_cb_param_t *p)
{
    switch (event) {
    case ESP_SPP_INIT_EVT:
        if (p->init.status == ESP_SPP_SUCCESS) {
            ESP_ERROR_CHECK(esp_spp_start_srv(ESP_SPP_SEC_AUTHENTICATE | ESP_SPP_SEC_ENCRYPT,
                                              ESP_SPP_ROLE_SLAVE, 0, "BLMusic Control"));
        } else ESP_LOGE(TAG, "SPP init failed: %d", p->init.status);
        break;
    case ESP_SPP_START_EVT:
        if (p->start.status == ESP_SPP_SUCCESS) ESP_LOGI(TAG, "SPP channel %u", p->start.scn);
        else ESP_LOGE(TAG, "SPP start failed: %d", p->start.status);
        break;
    case ESP_SPP_SRV_OPEN_EVT:
        if (p->srv_open.status != ESP_SPP_SUCCESS) break;
        if (connected) {
            esp_spp_disconnect(p->srv_open.handle);
            break;
        }
        connected = true;
        rx.handle = p->srv_open.handle;
        rx.generation = generation;
        used = 0;
        invalid = false;
        break;
    case ESP_SPP_DATA_IND_EVT:
        if (connected && p->data_ind.handle == rx.handle) {
            for (size_t i = 0; i < p->data_ind.len; ++i) receive_byte(p->data_ind.data[i]);
        }
        break;
    case ESP_SPP_WRITE_EVT:
        if (p->write.handle == rx.handle && connected) {
            congested = p->write.cong;
            writing = false;
            xTaskNotifyGive(worker);
        }
        break;
    case ESP_SPP_CONG_EVT:
        if (p->cong.handle == rx.handle && connected) {
            congested = p->cong.cong;
            xTaskNotifyGive(worker);
        }
        break;
    case ESP_SPP_CLOSE_EVT:
        if (p->close.handle == rx.handle && connected) {
            connected = false;
            ++generation;
            writing = false;
            congested = false;
            xTaskNotifyGive(worker);
        }
        break;
    default:
        break;
    }
}

void bluetooth_start(void)
{
    ESP_ERROR_CHECK(esp_bt_controller_mem_release(ESP_BT_MODE_BLE));
    esp_bt_controller_config_t controller = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_bt_controller_init(&controller));
    ESP_ERROR_CHECK(esp_bt_controller_enable(ESP_BT_MODE_CLASSIC_BT));
    esp_bluedroid_config_t host = BT_BLUEDROID_INIT_CONFIG_DEFAULT();
    host.ssp_en = true;
    ESP_ERROR_CHECK(esp_bluedroid_init_with_cfg(&host));
    ESP_ERROR_CHECK(esp_bluedroid_enable());
    ESP_ERROR_CHECK(esp_bt_gap_register_callback(gap_event));
    ESP_ERROR_CHECK(esp_bt_gap_set_device_name(DEVICE_NAME));
    uint8_t io = ESP_BT_IO_CAP_NONE;
    ESP_ERROR_CHECK(esp_bt_gap_set_security_param(ESP_BT_SP_IOCAP_MODE, &io, sizeof(io)));
    esp_bt_pin_code_t pin = {0};
    ESP_ERROR_CHECK(esp_bt_gap_set_pin(ESP_BT_PIN_TYPE_VARIABLE, 0, pin));

    ESP_ERROR_CHECK(esp_avrc_tg_register_callback(avrc_event));
    ESP_ERROR_CHECK(esp_avrc_tg_init());
    esp_avrc_rn_evt_cap_mask_t events = {0};
    esp_avrc_rn_evt_bit_mask_operation(ESP_AVRC_BIT_MASK_OP_SET, &events, ESP_AVRC_RN_VOLUME_CHANGE);
    ESP_ERROR_CHECK(esp_avrc_tg_set_rn_evt_cap(&events));
    ESP_ERROR_CHECK(esp_a2d_register_callback(a2dp_event));
    ESP_ERROR_CHECK(esp_a2d_sink_init());
    ESP_ERROR_CHECK(esp_a2d_sink_register_data_callback(decoded_pcm));

    requests = xQueueCreate(12, sizeof(request_t));
    if (!requests || xTaskCreate(control_task, "spp_cmd", 5120, NULL, 4, &worker) != pdPASS) {
        ESP_ERROR_CHECK(ESP_ERR_NO_MEM);
    }
    ESP_ERROR_CHECK(esp_spp_register_callback(spp_event));
    esp_spp_cfg_t spp = {.mode = ESP_SPP_MODE_CB, .enable_l2cap_ertm = true};
    ESP_ERROR_CHECK(esp_spp_enhanced_init(&spp));
    ESP_ERROR_CHECK(esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_GENERAL_DISCOVERABLE));
    ESP_LOGI(TAG, "Discoverable as " DEVICE_NAME);
}
