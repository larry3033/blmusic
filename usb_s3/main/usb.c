#include "speaker.h"
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_private/usb_phy.h"
#include "esp_mac.h"
#include "tusb.h"

// UAC2 AC=0, AS=1; CDC control=2, data=3. No USB serial/JTAG console.
enum { INPUT=1, VOLUME=2, SPEAKER=3, CLOCK_ID=4, RATE=48000 };
static const tusb_desc_device_t device={
    .bLength=sizeof(tusb_desc_device_t), .bDescriptorType=TUSB_DESC_DEVICE,
    .bcdUSB=0x0200, .bDeviceClass=0xef, .bDeviceSubClass=2, .bDeviceProtocol=1,
    .bMaxPacketSize0=64, .idVendor=0x303a, .idProduct=0x4011, .bcdDevice=0x0100,
    .iManufacturer=1, .iProduct=2, .iSerialNumber=3, .bNumConfigurations=1,
};
#define TOTAL_LEN (TUD_CONFIG_DESC_LEN + CFG_TUD_AUDIO_FUNC_1_DESC_LEN + TUD_CDC_DESC_LEN)
static const uint8_t config[]={
    TUD_CONFIG_DESCRIPTOR(1,4,0,TOTAL_LEN,TUSB_DESC_CONFIG_ATT_SELF_POWERED,100),
    TUD_AUDIO_DESC_IAD(0,2,2),
    TUD_AUDIO_DESC_STD_AC(0,0,2),
    TUD_AUDIO_DESC_CS_AC(0x0200,AUDIO_FUNC_DESKTOP_SPEAKER,
        TUD_AUDIO_DESC_CLK_SRC_LEN+TUD_AUDIO_DESC_INPUT_TERM_LEN+
        TUD_AUDIO_DESC_FEATURE_UNIT_TWO_CHANNEL_LEN+TUD_AUDIO_DESC_OUTPUT_TERM_LEN,0),
    TUD_AUDIO_DESC_CLK_SRC(CLOCK_ID,AUDIO_CLOCK_SOURCE_ATT_INT_FIX_CLK,1,0,0),
    TUD_AUDIO_DESC_INPUT_TERM(INPUT,AUDIO_TERM_TYPE_USB_STREAMING,0,CLOCK_ID,2,3,0,0,0),
    // Master mute and volume are read/write; no per-channel controls.
    TUD_AUDIO_DESC_FEATURE_UNIT_TWO_CHANNEL(VOLUME,INPUT,0x0f,0,0,0),
    TUD_AUDIO_DESC_OUTPUT_TERM(SPEAKER,AUDIO_TERM_TYPE_OUT_DESKTOP_SPEAKER,0,VOLUME,CLOCK_ID,0,2),
    TUD_AUDIO_DESC_STD_AS_INT(1,0,0,0),
    TUD_AUDIO_DESC_STD_AS_INT(1,1,2,0),
    TUD_AUDIO_DESC_CS_AS_INT(INPUT,0,AUDIO_FORMAT_TYPE_I,AUDIO_DATA_FORMAT_TYPE_I_PCM,2,3,0),
    TUD_AUDIO_DESC_TYPE_I_FORMAT(2,16),
    TUD_AUDIO_DESC_STD_AS_ISO_EP(0x01,0x05,CFG_TUD_AUDIO_FUNC_1_EP_OUT_SZ_MAX,1),
    TUD_AUDIO_DESC_CS_AS_ISO_EP(0,0,0,0),
    TUD_AUDIO_DESC_STD_AS_ISO_FB_EP(0x81,4,1),
    TUD_CDC_DESCRIPTOR(2,4,0x82,8,0x03,0x83,64),
};
_Static_assert(sizeof(config)==TOTAL_LEN,"USB descriptor length");
static char serial_id[13];
uint8_t const *tud_descriptor_device_cb(void) { return (const uint8_t *)&device; }
uint8_t const *tud_descriptor_configuration_cb(uint8_t index) { return index ? NULL : config; }
uint16_t const *tud_descriptor_string_cb(uint8_t index, uint16_t lang)
{
    static uint16_t buf[33];
    const char *names[]={NULL,"BLMusic","BLMusic USB 2.1",serial_id,"BLMusic Control"};
    if (index>=TU_ARRAY_SIZE(names)) return NULL;
    size_t n=1;
    if (!index) buf[1]=0x0409;
    else {
        n=strnlen(names[index],32);
        for (size_t i=0;i<n;i++) buf[i+1]=names[index][i];
    }
    buf[0]=(TUSB_DESC_STRING<<8)|(2*n+2);
    return buf;
}

// The render task consumes TinyUSB's FIFO directly at the I2S clock rate.
// A second software queue here would hide the actual drift from feedback.
bool usb_read_block(int16_t *lr, bool *primed)
{
    unsigned n=tud_audio_available();
    if (!*primed && n<CFG_TUD_AUDIO_FUNC_1_EP_OUT_SW_BUF_SZ/2) return false;
    *primed=n>=512 && tud_audio_read(lr,512)==512;
    return *primed;
}
void tud_audio_feedback_params_cb(uint8_t id,uint8_t alt,audio_feedback_params_t *p)
{
    p->method=AUDIO_FEEDBACK_METHOD_FIFO_COUNT;
    p->sample_freq=RATE;
}
static bool streaming;
bool tud_audio_set_itf_cb(uint8_t port,const tusb_control_request_t *r)
{
    if (r->wIndex==1) { streaming=r->wValue==1; audio_stream(streaming); }
    return true;
}
void tud_umount_cb(void) { streaming=false; audio_stream(false); }
void tud_suspend_cb(bool wake) { audio_stream(false); }
void tud_resume_cb(void) { audio_stream(streaming); }

// UAC2 volume uses signed 1/256 dB. The host can only attenuate the local level.
static int16_t volume;
static uint8_t muted;
bool tud_audio_set_req_entity_cb(uint8_t port,const tusb_control_request_t *r,uint8_t *data)
{
    if (r->wIndex!=(VOLUME<<8) || r->bRequest!=AUDIO_CS_REQ_CUR) return false;
    if (r->wValue==0x100 && r->wLength==1) muted=!!data[0];
    else if (r->wValue==0x200 && r->wLength==2) {
        int16_t db=(int16_t)tu_unaligned_read16(data);
        if (db>0 || db< -80*256) return false;
        volume=db;
    } else return false;
    host_volume((volume-128)/256,muted);
    return true;
}
bool tud_audio_get_req_entity_cb(uint8_t port,const tusb_control_request_t *r)
{
    uint32_t freq=RATE;
    uint8_t range[]={1,0,U32_TO_U8S_LE(RATE),U32_TO_U8S_LE(RATE),0,0,0,0};
    int16_t levels[]={1,-80*256,0,256};
    #define RETURN_VALUE(x) return tud_audio_buffer_and_schedule_control_xfer(port,r,&(x),sizeof(x))
    if (r->wIndex==(CLOCK_ID<<8) && r->wValue==0x100) {
        if (r->bRequest==AUDIO_CS_REQ_CUR) RETURN_VALUE(freq);
        if (r->bRequest==AUDIO_CS_REQ_RANGE) RETURN_VALUE(range);
    } else if (r->wIndex==(VOLUME<<8)) {
        if (r->wValue==0x100 && r->bRequest==AUDIO_CS_REQ_CUR) RETURN_VALUE(muted);
        if (r->wValue==0x200 && r->bRequest==AUDIO_CS_REQ_CUR) RETURN_VALUE(volume);
        if (r->wValue==0x200 && r->bRequest==AUDIO_CS_REQ_RANGE) RETURN_VALUE(levels);
    }
    return false;
}

static void control_task(void *arg)
{
    char line[128], reply[512];
    size_t n=0;
    bool invalid=false;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(4));
        if (!tud_cdc_connected()) { n=0; invalid=false; continue; }
        while (tud_cdc_available() && tud_cdc_write_available()>=sizeof(reply)) {
            int ch=tud_cdc_read_char();
            if (ch<0) break;
            if (ch=='\r' || ch=='\n') {
                if (!n && !invalid) continue;
                line[n]=0;
                if (invalid) strcpy(reply,"ERR invalid line");
                else command(line,reply,sizeof(reply)-2);
                strcat(reply,"\r\n");
                tud_cdc_write_str(reply);
                tud_cdc_write_flush();
                n=0; invalid=false;
            } else if (n==sizeof(line)-1 || !ch) invalid=true;
            else line[n++]=(char)ch;
        }
    }
}
static void usb_task(void *arg) { for (;;) tud_task(); }
void usb_start(void)
{
    uint8_t mac[6];
    ESP_ERROR_CHECK(esp_efuse_mac_get_default(mac));
    for (int i=0;i<6;i++) snprintf(serial_id+2*i,3,"%02X",mac[i]);
    static usb_phy_handle_t phy;
    usb_phy_config_t cfg={.controller=USB_PHY_CTRL_OTG,.target=USB_PHY_TARGET_INT,
        .otg_mode=USB_OTG_MODE_DEVICE,.otg_speed=USB_PHY_SPEED_FULL};
    ESP_ERROR_CHECK(usb_new_phy(&cfg,&phy));
    const tusb_rhport_init_t init={.role=TUSB_ROLE_DEVICE,.speed=TUSB_SPEED_FULL};
    ESP_ERROR_CHECK(tusb_init(0,&init) ? ESP_OK : ESP_FAIL);
    if (xTaskCreatePinnedToCore(usb_task,"usb",5120,NULL,18,NULL,0)!=pdPASS ||
        xTaskCreate(control_task,"cdc",5120,NULL,4,NULL)!=pdPASS) ESP_ERROR_CHECK(ESP_ERR_NO_MEM);
}
