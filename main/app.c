#include "speaker.h"
#include "dsp.h"
#include <stdio.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <string.h>
#include "esp_log.h"
#include "esp_system.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"

// All persisted settings are range checked, including after firmware upgrades.
enum { VOL, MAIN, SUB, MUTE, MMUTE, SMUTE, GAIN, SGAIN, XO, HP, INV, COUNT };
static const struct { const char *name; int min,max,initial; } fields[COUNT] = {
    {"vol",-80,0,-24}, {"main",-30,0,0}, {"sub",-30,0,0},
    {"mute",0,1,0}, {"mmute",0,1,0}, {"smute",0,1,0},
    {"gain",-15,0,-12}, {"sgain",-15,0,-6},
    {"xo",0,1000,100}, {"hp",0,1,1}, {"inv",0,1,0},
};
static atomic_int cfg[COUNT];
static atomic_uint rate=44100, requested, clocked, phone=127, drops, gaps, epoch;
static atomic_bool playing, ready, retry;
static atomic_int fault;
// Tenths of a percent, both cores packed into a single coherent snapshot.
static atomic_uint load_pair=UINT32_MAX;
static void sample_cpu(void)
{
    static uint32_t prev, idle[2];
    static bool started;
    uint32_t now=portGET_RUN_TIME_COUNTER_VALUE(), elapsed=now-prev;
    if (started && elapsed<2000000) return;
    unsigned packed=0;
    for (int i=0;i<2;i++) {
        uint32_t count=ulTaskGetIdleRunTimeCounterForCore(i), delta=count-idle[i];
        idle[i]=count;
        if (started && delta<elapsed)
            packed|=(unsigned)(((uint64_t)(elapsed-delta)*1000+elapsed/2)/elapsed)<<(16*i);
    }
    if (started) load_pair=packed;
    prev=now;
    started=true;
}
static atomic_uint input_peak, bass_peak, paired_blocks;
static atomic_uint reason, recoveries;
static atomic_bool dma_retry;
static atomic_bool prompt_enabled;
// Freeze the measured 0x4c=48, 0x54=0c/00 prompt settings. Drain the music
// FIFO while announcing, but never play music through the prompt gain.
static atomic_bool isolate_music, dma_quiet;
enum { VOICE_DB=-12, VOICE_MAIN=-6, VOICE_SUB=0 };
// Direct taps were confirmed on this board. Allow saved software override.
static atomic_uint prefer_tas=EQ_DIRECT, using_tas;
static atomic_bool verified_direct=true;
static const char *eq_name(unsigned p)
{
    static const char *const names[]={"ESP","TAS-half","TAS-full","probe"};
    return names[p];
}
static atomic_int applied_xo=-1, applied_hp=-1;
static unsigned policy;
static const char *const policies[]={"auto","SBC","AAC","aptX","aptX-HD","aptX-LL","LDAC"};
// Community SEP order: SBC, AAC, aptX, HD, LL, LDAC. Never remove SBC.
int blmusic_accept_codec(int index) { return !policy || !index || policy==(unsigned)index+1; }
static void measure_peak(atomic_uint *peak, const int32_t *samples, size_t n)
{
    unsigned max=0;
    for (size_t i=0;i<n;i++) {
        unsigned a=abs(peak==&bass_peak ? samples[i]/256 : samples[i]);
        if (a>max) max=a;
    }
    // One producer, supervisor only resets to zero.
    if (max>atomic_load(peak)) atomic_store(peak,max);
}
static StreamBufferHandle_t pcm;
static unsigned capacity;
static atomic_uint water_min=UINT32_MAX, water_max, waits, target_frames;
#if CONFIG_BT_A2DP_APTX_DECODER
extern unsigned blmusic_aptx_phase_errors(void);
extern unsigned blmusic_media_drops(void);
#else
static unsigned blmusic_aptx_phase_errors(void) { return 0; }
static unsigned blmusic_media_drops(void) { return 0; }
#endif
static nvs_handle_t storage;
static const char *TAG="speaker";

void phone_volume(uint8_t v) { phone = v & 127; }
void audio_rate(unsigned hz)
{
    if (atomic_exchange(&rate,hz)!=hz) ++epoch;
}
void audio_stream(bool active)
{
    playing=active;
    if (!active) ++epoch;
}
void audio_pcm(const uint8_t *data, size_t len)
{
    // Dedicated decoder worker, never the BT controller. Bound backpressure
    // and only submit complete stereo frames, including across ring wrap.
    if (!len || len%6 || fault) return;
    playing=true;
    unsigned gen=epoch;
    if (xStreamBufferSpacesAvailable(pcm)<len && ready && rate==clocked) {
        ++waits;
        for (unsigned i=0;i<6 && xStreamBufferSpacesAvailable(pcm)<len;i++) {
            vTaskDelay(1);
            if (fault || gen!=epoch || !playing || !ready) return;
        }
    }
    if (xStreamBufferSpacesAvailable(pcm)<len) { ++drops; return; }
    xStreamBufferSend(pcm,data,len,0);
}

static void render(void *arg)
{
    static int32_t lr[256], sub[256];
    static uint8_t packed[768];
    processor_t dsp={0};
    unsigned hz=0, seen=0, target=0;
    bool primed=false, dsp_live=false;
    unsigned silent_frames=0;
    float music_level=0;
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
            silent_frames=0;
            music_level=0;
            dma_quiet=false;
            primed=false;
            dsp_live=false;
            target=0;
        }
        if (!hz) { vTaskDelay(2); continue; }
        if (seen!=epoch || !playing) {
            seen=epoch;
            while (xStreamBufferReceive(pcm,packed,sizeof(packed),0)) {}
            primed=false;
            target=0;
        }
        size_t n=xStreamBufferBytesAvailable(pcm);
        if (!target) {
            // Roughly 60 ms at 48 kHz; leave room for decoder bursts at 96 kHz.
            bool ll=!strcmp(bluetooth_codec(),"aptX-LL");
            target=hz*(ll?24:60)/1000*6;
            if (target>capacity*3/5) target=capacity*3/5;
            target_frames=target/6;
        }
        if (!primed && n>=target && ready && playing && hz==rate) {
            primed=true;
        }
        if (primed) {
            if (n/6<water_min) water_min=n/6;
            if (n/6>water_max) water_max=n/6;
            if (n<sizeof(packed)) {
                ++gaps; primed=false;
                unsigned ceiling=capacity*7/10;
                target+=hz/100*6;
                if (target>ceiling) target=ceiling;
                target_frames=target/6;
            }
        }
        bool music=primed && ready && hz==rate;
        if (music) {
            xStreamBufferReceive(pcm,packed,sizeof(packed),0);
            for (int i=0;i<256;i++) {
                const uint8_t *p=packed+3*i;
                lr[i]=p[0]+256*p[1]+65536*(int8_t)p[2];
            }
            measure_peak(&input_peak,lr,256);
        } else memset(lr,0,sizeof(lr));
        bool isolated=isolate_music;
        if (!music) music_level=0;
        if (isolated && music_level==0) {
            music=false;
            memset(lr,0,sizeof(lr));
        }
        if (music && (isolated || music_level<1.f)) {
            float step=1.f/(hz*0.015f);
            for (int i=0;i<256;i+=2) {
                music_level=isolated ? fmaxf(0,music_level-step) : fminf(1,music_level+step);
                lr[i]=(int32_t)(lr[i]*music_level);
                lr[i+1]=(int32_t)(lr[i+1]*music_level);
            }
        }
        bool voice=voice_mix(lr,128,hz,isolated && ready && prompt_enabled && hz==rate);
        if (music || voice) {
            if (!dsp_live) processor_init(&dsp,hz,cfg[XO],cfg[HP],cfg[INV]);
            dsp_live=true;
            unsigned path=using_tas;
            if (path==EQ_MANUAL || path==EQ_DIRECT) route_tas(&dsp,lr,sub,128,cfg[INV]);
            else process(&dsp,lr,sub,128,cfg[XO],cfg[HP],cfg[INV]);
            measure_peak(&bass_peak,sub,256);
        } else {
            dsp_live=false;
            memset(sub,0,sizeof(sub));
        }
        esp_err_t e=output_write(lr,sub,128);
        if (!isolated || music || voice || e!=ESP_OK) silent_frames=0;
        else if (silent_frames<2048) silent_frames+=128;
        dma_quiet=silent_frames>=2048;
        if (e==ESP_OK) ++paired_blocks;
        if (e!=ESP_OK) {
            if (!fault) { reason=1; dma_retry=(e==ESP_ERR_TIMEOUT); fault=e; }
            while (requested) vTaskDelay(1);
        }
    }
}

// The control task shuts the amps down BEFORE asking render to stop clocks.
// I2C delays never stall DMA servicing, even during a gain change.
static void supervise(void *arg)
{
    unsigned current=0, polls=0, offline=0;
    int reported=0;
    int old_db[2]={0}, old_mute[2]={0};
    bool unsupported=false;
    bool voice_gain=false;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(10));
        sample_cpu();
        unsigned target=rate;
        int xo=cfg[XO], hp=cfg[HP];
        // 32 kHz DSP conversion is not specified for the reset flow. Avoid
        // extreme low-frequency Q5.27 rounding and preserve xo=0 semantics.
        unsigned want_tas=prefer_tas;
        if (unsupported || xo<20 || (target!=44100 && target!=48000 && target!=88200 && target!=96000))
            want_tas=EQ_SOFT;
        bool restart=atomic_exchange(&retry,false);
        if (restart || fault || target!=current || want_tas!=using_tas) {
            if (fault && fault!=reported) {
                reported=fault;
                ESP_LOGE(TAG,"Audio halted: %s. Check wiring, then send retry",esp_err_to_name(reported));
            }
            if (current || requested) {
                ready=false;
                prompt_enabled=false;
                voice_gain=false;
                amp_stop();
                requested=0;
                while (clocked) vTaskDelay(2);
                current=0;
                using_tas=false;
                applied_xo=applied_hp=-1;
            }
            bool transport=atomic_exchange(&dma_retry,false);
            if (transport && !restart && recoveries<2 && reason==1) { ++recoveries; restart=true; }
            if (restart) { fault=0; reported=0; ++epoch; }
            if (fault) {
                if (++offline>=200) { offline=0; ESP_LOGE(TAG,"halted=%s reason=%06x dma=%u codec=%s",esp_err_to_name(fault),(unsigned)reason,output_overflows(),bluetooth_codec()); }
                continue;
            }
            requested=target;
            while (clocked!=target && !fault) vTaskDelay(2);
            if (fault) continue;
            current=target;
            esp_err_t e=amp_start(current,xo,hp,want_tas);
            if (want_tas && e==ESP_ERR_NOT_SUPPORTED) {
                // No partial EQ may survive a mode change: amp_start cycles PDN.
                ESP_LOGW(TAG,"Unexpected DSP profile; restoring software LR4");
                unsupported=true;
                want_tas=false;
                e=amp_start(current,xo,hp,false);
            }
            if (e!=ESP_OK) { reason=2; fault=e; ESP_LOGE(TAG,"amp_start: %s",esp_err_to_name(e)); continue; }
            using_tas=want_tas;
            applied_xo=xo; applied_hp=hp;
            ESP_LOGI(TAG,"I2S %u Hz, LR4=%s xo=%d hp=%d",current,eq_name(using_tas),xo,hp);
        } else if (using_tas && (xo!=applied_xo || hp!=applied_hp)) {
            // Keep draining PCM and feeding DMA while the chips are muted.
            esp_err_t e=amp_retune(current,xo,hp);
            if (e!=ESP_OK) { ready=false; reason=5; fault=e; continue; }
            old_mute[0]=old_mute[1]=1;
            applied_xo=xo; applied_hp=hp;
        } else if (!using_tas) {
            applied_xo=xo; applied_hp=hp;
        }
        unsigned v=phone;
        bool prompt=voice_requested();
        if (prompt) isolate_music=true;
        // Change the amplifier settings only after both DMA rings contain
        // silence. Keep output isolated until the music gains are restored.
        if (isolate_music && dma_quiet) voice_gain=prompt;
        int attenuation=v ? (int)roundf(20.f*log10f(v/127.f)) : -100;
        bool check=++polls>=100;
        if (check) polls=0;
        for (int i=0;i<2;i++) {
            int db=cfg[VOL]+cfg[MAIN+i]+attenuation;
            if (voice_gain) db=VOICE_DB;
            if ((using_tas==EQ_PROBE || (using_tas==EQ_DIRECT && !verified_direct)) && db>-36) db=-36;
            if (db < -100) db=-100;
            bool mute=(!playing && !voice_gain) || !v || cfg[MUTE] || cfg[MMUTE+i];
            int gain=voice_gain ? (i?VOICE_SUB:VOICE_MAIN) : cfg[GAIN+i];
            esp_err_t e=amp_gain(i,gain);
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
                        reason=((0x60u+i)<<16)|(r<<8)|b;
                        e=ESP_ERR_INVALID_STATE;
                    }
                }
            }
            if (e) { if (reason<0x600000) reason=3+i; dma_retry=false; fault=e; break; }
        }
        prompt_enabled=voice_gain && prompt && !fault;
        if (!voice_gain && !prompt && !fault && isolate_music) {
            vTaskDelay(pdMS_TO_TICKS(20)); // allow the DAC volume ramp to settle
            isolate_music=false;
        }
        ready=!fault;
        if (check && ready) {
            unsigned load=load_pair;
            unsigned low=atomic_exchange(&water_min,UINT32_MAX);
            ESP_LOGI(TAG,"stream=%d phone=%u peak(in/sub)=%u/%u paired=%u gap=%u drop=%u cpu0/1(0.1%%)=%d/%d heap=%u codec=%s hz=%u fifoFrames=%u..%u target=%u wait=%u dma=%u mediaErr=%u phase=%u lr4=%s",
                     (int)playing,(unsigned)phone,atomic_exchange(&input_peak,0),atomic_exchange(&bass_peak,0),
                     atomic_exchange(&paired_blocks,0),(unsigned)gaps,(unsigned)drops,
                     load==UINT32_MAX?-1:(int)(load&65535),load==UINT32_MAX?-1:(int)(load>>16),
                     (unsigned)esp_get_free_heap_size(),bluetooth_codec(),current,
                     low==UINT32_MAX?0:low,atomic_exchange(&water_max,0),(unsigned)target_frames,
                     (unsigned)waits,output_overflows(),blmusic_media_drops(),blmusic_aptx_phase_errors(),eq_name(using_tas));
        }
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
        if (!strcmp(key,"tas")) {
            if (strlen(val)!=1 || *val<'0' || *val>'3') ANSWER("ERR tas 0..3");
            if (*val=='2' && !verified_direct && (using_tas!=EQ_PROBE || !ready)) ANSWER("ERR run probe first");
            prefer_tas=*val-'0';
            ANSWER("OK tas=%s",val);
        }
        if (!strcmp(key,"verified") && !strcmp(val,"1")) {
            if (!ready || using_tas!=EQ_DIRECT || prefer_tas!=EQ_DIRECT || cfg[VOL]>-36) ANSWER("ERR select direct and vol <= -36");
            verified_direct=true;
            ANSWER("OK verified=1");
        }
#if CONFIG_BT_A2DP_LDAC_DECODER
        if (!strcmp(key,"codec")) {
            for (unsigned i=0;i<sizeof(policies)/sizeof(*policies);i++) if (!strcmp(val,policies[i])) {
                esp_err_t err=nvs_set_u8(storage,"codec",i);
                if (!err) err=nvs_commit(storage);
                if (err) ANSWER("ERR %s",esp_err_to_name(err));
                ANSWER("OK codec=%s",val);
            }
            ANSWER("ERR codec");
        }
#endif
        for (int i=0;i<COUNT;i++) if (!strcmp(key,fields[i].name)) {
            char *end;
            long x=strtol(val,&end,10);
            if (*end || x<fields[i].min || x>fields[i].max) ANSWER("ERR %s %d..%d",key,fields[i].min,fields[i].max);
            cfg[i]=(int)x;
            ANSWER("OK %s=%ld",key,x);
        }
    } else if (!strcmp(key,"status")) {
        size_t pos=snprintf(reply,cap,"ready=%d error=%s hz=%u stream=%d phone=%u drop=%u gap=%u xo_max=1000 codec=%s",
            (int)ready,esp_err_to_name(fault),(unsigned)clocked,(int)playing,(unsigned)phone,(unsigned)drops,(unsigned)gaps,bluetooth_codec());
        for (int i=0;i<COUNT && pos<cap;i++) pos+=snprintf(reply+pos,cap-pos," %s=%d",fields[i].name,(int)cfg[i]);
        unsigned load=load_pair;
        if (pos<cap) pos+=snprintf(reply+pos,cap-pos," bits=24 pcm_bytes=%u dma=%u recoveries=%u reason=%06x",capacity,output_overflows(),(unsigned)recoveries,(unsigned)reason);
        if (pos<cap) pos+=snprintf(reply+pos,cap-pos," tas=%u lr4=%s applied_xo=%d applied_hp=%d verified=%d",(unsigned)prefer_tas,!ready?"off":eq_name(using_tas),(int)applied_xo,(int)applied_hp,(int)verified_direct);
#if CONFIG_BT_A2DP_LDAC_DECODER
        if (pos<cap) pos+=snprintf(reply+pos,cap-pos," policy=%s fifo=%u target=%u wait=%u mediaErr=%u phase=%u",policies[policy],(unsigned)xStreamBufferBytesAvailable(pcm)/6,(unsigned)target_frames,(unsigned)waits,blmusic_media_drops(),blmusic_aptx_phase_errors());
#endif
        if (pos<cap && load!=UINT32_MAX)
            snprintf(reply+pos,cap-pos," cpu0_x10=%u cpu1_x10=%u heap=%u",load&65535,load>>16,(unsigned)esp_get_free_heap_size());
        return;
    } else if (!strcmp(key,"save")) {
        unsigned profile=prefer_tas;
        if (profile==EQ_PROBE || (profile==EQ_DIRECT && !verified_direct)) ANSWER("ERR test profile");
        int saved[COUNT];
        for (int i=0;i<COUNT;i++) saved[i]=cfg[i];
        esp_err_t e=nvs_set_blob(storage,"params1",saved,sizeof(saved));
        if (!e) e=nvs_set_u8(storage,"eq_v3",profile);
        if (!e) e=nvs_commit(storage);
        ANSWER("%s",e?esp_err_to_name(e):"OK saved");
    } else if (!strcmp(key,"defaults")) { prefer_tas=EQ_DIRECT; verified_direct=true; restore(true); ANSWER("OK defaults"); }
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
    } else if (!strcmp(key,"help")) ANSWER("status regs save defaults retry | vol -80..0 | main/sub -30..0 | gain/sgain -15..0 | xo 0..1000 | tas 0=ESP 1=half 2=full 3=probe | verified 1 | hp/inv/mute/mmute/smute 0/1");
    ANSWER("ERR send help");
}

void app_main(void)
{
    ESP_ERROR_CHECK(amp_init());
    ESP_ERROR_CHECK(nvs_flash_init());
    ESP_ERROR_CHECK(nvs_open("blmusic",NVS_READWRITE,&storage));
    restore(false);
    uint8_t tas;
    if (nvs_get_u8(storage,"eq_v3",&tas)==ESP_OK && tas<=EQ_DIRECT) {
        prefer_tas=tas;
    }
    uint8_t saved_policy=0;
    if (nvs_get_u8(storage,"codec",&saved_policy)==ESP_OK && saved_policy<sizeof(policies)/sizeof(*policies)) policy=saved_policy;
    capacity=48*1024;
    pcm=xStreamBufferCreate(capacity,1);
    if (!pcm) { capacity=42*1024; pcm=xStreamBufferCreate(capacity,1); }
    if (!pcm) { capacity=30720; pcm=xStreamBufferCreate(capacity,1); }
    if (pcm) ESP_LOGI(TAG,"PCM buffer: %u KiB (%u stereo frames)",capacity/1024,capacity/6);
    if (!pcm || xTaskCreatePinnedToCore(render,"render",4608,NULL,configMAX_PRIORITIES-2,NULL,1)!=pdPASS ||
        xTaskCreatePinnedToCore(supervise,"amp_ctl",4608,NULL,6,NULL,0)!=pdPASS) ESP_ERROR_CHECK(ESP_ERR_NO_MEM);
    bluetooth_start();
}
