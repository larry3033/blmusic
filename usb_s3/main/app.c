#include "speaker.h"
#include "dsp.h"
#include <stdio.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <string.h>
#include "esp_log.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

// All persisted settings are range checked, including after firmware upgrades.
enum { VOL, MAIN, SUB, MUTE, MMUTE, SMUTE, GAIN, SGAIN, XO, HP, INV, COUNT };
static const struct { const char *name; int min,max,initial; } fields[COUNT] = {
    {"vol",-80,0,-24}, {"main",-30,0,0}, {"sub",-30,0,-3},
    {"mute",0,1,0}, {"mmute",0,1,0}, {"smute",0,1,0},
    {"gain",-15,0,-12}, {"sgain",-15,0,-12},
    {"xo",40,250,100}, {"hp",0,1,1}, {"inv",0,1,0},
};
static atomic_int cfg[COUNT];
static atomic_uint requested, clocked, gaps, epoch;
static atomic_int usbvol;
static atomic_bool usbmute;
static atomic_bool playing, ready, retry;
static atomic_int fault;
static nvs_handle_t storage;
static const char *TAG="speaker";

void host_volume(int db, bool mute)
{
    usbvol=db;
    usbmute=mute;
}
void audio_stream(bool active)
{
    playing=active;
    if (!active) ++epoch;
}

static void render(void *arg)
{
    int16_t lr[256], sub[256];
    crossover_t dsp;
    unsigned hz=0, seen=0;
    int last_xo=0, last_hp=0;
    bool primed=false;
    for (;;) {
        unsigned next=requested;
        if (next!=hz) {
            if (hz) output_stop();
            hz=0;
            if (next) {
                esp_err_t e=output_start(next);
                if (e!=ESP_OK) { fault=e; vTaskDelay(20); continue; }
                hz=next;
            }
            clocked=hz;
            primed=false;
            last_xo=0;
        }
        if (!hz) { vTaskDelay(2); continue; }
        if (seen!=epoch || !playing) {
            seen=epoch;
            primed=false;
            last_xo=0;
        }
        int xo=cfg[XO], hp=cfg[HP];
        if (xo!=last_xo || hp!=last_hp) {
            crossover_init(&dsp,hz,xo);
            last_xo=xo; last_hp=hp;
        }
        bool was_primed=primed;
        if (playing && usb_read_block(lr,&primed) && ready) {
            process(&dsp,lr,sub,128,hp,cfg[INV]);
        } else {
            if (was_primed && !primed) { ++gaps; last_xo=0; }
            memset(lr,0,sizeof(lr)); memset(sub,0,sizeof(sub));
        }
        esp_err_t e=output_write(lr,sub,128);
        if (e!=ESP_OK) { fault=e; vTaskDelay(5); }
    }
}

// The control task shuts the amps down BEFORE asking render to stop clocks.
// I2C delays never stall DMA servicing, even during a gain change.
static void supervise(void *arg)
{
    unsigned current=0, polls=0;
    int reported=0;
    int old_db[2]={0}, old_mute[2]={0};
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(10));
        unsigned target=48000;
        bool restart=atomic_exchange(&retry,false);
        if (restart || fault || target!=current) {
            if (fault && fault!=reported) {
                reported=fault;
                ESP_LOGE(TAG,"Audio halted: %s. Check wiring, then send retry",esp_err_to_name(reported));
            }
            if (current || requested) {
                ready=false;
                amp_stop();
                requested=0;
                while (clocked) vTaskDelay(2);
                current=0;
            }
            if (restart) { fault=0; reported=0; ++epoch; }
            if (fault) continue;
            requested=target;
            while (clocked!=target && !fault) vTaskDelay(2);
            if (fault) continue;
            current=target;
            esp_err_t e=amp_start();
            if (e!=ESP_OK) { fault=e; ESP_LOGE(TAG,"amp_start: %s",esp_err_to_name(e)); continue; }
            ESP_LOGI(TAG,"I2S %u Hz, both amplifiers initialized",current);
        }
        int attenuation=usbvol;
        bool check=++polls>=100;
        if (check) polls=0;
        for (int i=0;i<2;i++) {
            int db=cfg[VOL]+cfg[MAIN+i]+attenuation;
            if (db < -100) db=-100;
            bool mute=!playing || usbmute || cfg[MUTE] || cfg[MMUTE+i];
            esp_err_t e=amp_gain(i,cfg[GAIN+i]);
            if (!e && (!ready || old_db[i]!=db || old_mute[i]!=mute)) e=amp_set(i,db,mute);
            old_db[i]=db; old_mute[i]=mute;
            if (!e && check) {
                uint8_t b;
                e=amp_read(i,2,&b);
                if (!e && b!=(i?4:0)) e=ESP_ERR_INVALID_RESPONSE;
                for (int r=0x70;!e && r<=0x72;r++) {
                    e=amp_read(i,r,&b);
                    if (!e && b) {
                        ESP_LOGE(TAG,"ch%d fault %02x=%02x",i,r,b);
                        e=ESP_ERR_INVALID_STATE;
                    }
                }
            }
            if (e) { fault=e; break; }
        }
        ready=!fault;
    }
}

static void restore(bool defaults)
{
    int saved[COUNT]; size_t len=sizeof(saved);
    bool ok=!defaults && nvs_get_blob(storage,"params1",saved,&len)==ESP_OK && len==sizeof(saved);
    for (int i=0;ok && i<COUNT;i++) ok=saved[i]>=fields[i].min && saved[i]<=fields[i].max;
    for (int i=0;i<COUNT;i++) cfg[i]=ok?saved[i]:fields[i].initial;
}

void command(const char *line,char *reply,size_t cap)
{
    char buf[128], *ctx=NULL;
    strlcpy(buf,line,sizeof(buf));
    char *key=strtok_r(buf," \t",&ctx), *val=strtok_r(NULL," \t",&ctx);
    #define ANSWER(...) do { snprintf(reply,cap,__VA_ARGS__); return; } while (0)
    if (!key || strtok_r(NULL," \t",&ctx)) ANSWER("ERR syntax");
    if (val) {
        for (int i=0;i<COUNT;i++) if (!strcmp(key,fields[i].name)) {
            char *end;
            long x=strtol(val,&end,10);
            if (*end || x<fields[i].min || x>fields[i].max) ANSWER("ERR %s %d..%d",key,fields[i].min,fields[i].max);
            cfg[i]=(int)x;
            ANSWER("OK %s=%ld",key,x);
        }
    } else if (!strcmp(key,"status")) {
        size_t pos=snprintf(reply,cap,"ready=%d error=%s hz=%u stream=%d usbvol=%d usbmute=%d gap=%u",
            (int)ready,esp_err_to_name(fault),(unsigned)clocked,(int)playing,(int)usbvol,(int)usbmute,(unsigned)gaps);
        for (int i=0;i<COUNT && pos<cap;i++) pos+=snprintf(reply+pos,cap-pos," %s=%d",fields[i].name,(int)cfg[i]);
        return;
    } else if (!strcmp(key,"save")) {
        int saved[COUNT];
        for (int i=0;i<COUNT;i++) saved[i]=cfg[i];
        esp_err_t e=nvs_set_blob(storage,"params1",saved,sizeof(saved));
        if (!e) e=nvs_commit(storage);
        ANSWER("%s",e?esp_err_to_name(e):"OK saved");
    } else if (!strcmp(key,"defaults")) { restore(true); ANSWER("OK defaults"); }
    else if (!strcmp(key,"retry")) { retry=true; ANSWER("OK restarting"); }
    else if (!strcmp(key,"regs")) {
        const uint8_t regs[]={2,3,0x33,0x37,0x38,0x4c,0x54,0x5e,0x68,0x70,0x71,0x72};
        size_t pos=0;
        for (int i=0;i<2 && pos<cap;i++) {
            pos+=snprintf(reply+pos,cap-pos,"%s%02x:",i?" | ":"",0x60+i);
            for (int j=0;j<sizeof(regs) && pos<cap;j++) {
                uint8_t b;
                if (amp_read(i,regs[j],&b)) ANSWER("ERR amp offline");
                pos+=snprintf(reply+pos,cap-pos," %02x=%02x",regs[j],b);
            }
        }
        return;
    } else if (!strcmp(key,"help")) ANSWER("status regs save defaults retry | vol -80..0 | main/sub -30..0 | gain/sgain -15..0 | xo 40..250 | hp/inv/mute/mmute/smute 0/1");
    ANSWER("ERR send help");
}

void app_main(void)
{
    ESP_ERROR_CHECK(amp_init());
    ESP_ERROR_CHECK(nvs_flash_init());
    ESP_ERROR_CHECK(nvs_open("blmusic",NVS_READWRITE,&storage));
    restore(false);
    usb_start();
    if (xTaskCreatePinnedToCore(render,"render",4608,NULL,17,NULL,1)!=pdPASS ||
        xTaskCreate(supervise,"amp_ctl",4096,NULL,6,NULL)!=pdPASS) ESP_ERROR_CHECK(ESP_ERR_NO_MEM);
}
