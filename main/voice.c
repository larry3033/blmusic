#include "speaker.h"
#include <stdatomic.h>

// Mono signed 16-bit LE, 48 kHz. Keep samples in flash, not the music FIFO.
#define CLIP(name) extern const uint8_t name##_start[] asm("_binary_" #name "_pcm_start"); \
                   extern const uint8_t name##_end[] asm("_binary_" #name "_pcm_end")
CLIP(boot);
CLIP(connected);
CLIP(disconnected);
enum { NONE, BOOT, CONNECTED, DISCONNECTED };
static atomic_uint pending;
static atomic_bool requested=true;

void voice_link(bool connected_now)
{
    // A2DP callback only. Ignore failed connections and duplicate events.
    static bool linked;
    if (linked==connected_now) return;
    linked=connected_now;
    pending=linked ? CONNECTED : DISCONNECTED;
}

bool voice_requested(void) { return requested || pending!=NONE; }

static inline int sample(const uint8_t *p)
{
    return (int16_t)(p[0] | ((unsigned)p[1]<<8));
}

bool voice_mix(int32_t *lr, unsigned frames, unsigned hz, bool enabled)
{
    static const uint8_t *const begin[]={NULL,boot_start,connected_start,disconnected_start};
    static const uint8_t *const end[]={NULL,boot_end,connected_end,disconnected_end};
    static unsigned clip=BOOT, index, frac, last_hz, tail;
    static float duck;
    if (!enabled) return false;
    if (last_hz!=hz) {
        if (last_hz) frac=(uint64_t)frac*hz/last_hz;
        last_hz=hz;
    }
    if (!clip) {
        clip=atomic_exchange(&pending,NONE);
        if (clip) { index=frac=tail=0; requested=true; }
    }
    if (!clip && !tail) { requested=false; return false; }
    const float delta=1.f/(0.015f*hz);
    const float inv=1.f/hz;
    const unsigned count=clip ? (unsigned)(end[clip]-begin[clip])/2 : 0;
    for (unsigned i=0;i<frames;i++) {
        float voice=0;
        if (clip) {
            const uint8_t *p=begin[clip]+2*index;
            int a=sample(p), b=index+1<count ? sample(p+2) : a;
            // -12 dB relative to full-scale music, before master volume.
            voice=(a+(b-a)*(frac*inv))*64.f;
            if (duck<1.f) { duck+=delta; if (duck>1.f) duck=1.f; }
            frac+=48000;
            while (frac>=hz) { frac-=hz; ++index; }
            if (index>=count) { clip=NONE; tail=hz/20; }
        } else {
            if (tail) --tail;
            if (duck>0.f) { duck-=delta; if (duck<0.f) duck=0.f; }
        }
        float gain=1.f-0.8f*duck;
        lr[2*i]=(int32_t)(lr[2*i]*gain+voice);
        lr[2*i+1]=(int32_t)(lr[2*i+1]*gain+voice);
    }
    return true;
}
