#pragma once
#include <stdint.h>
#include <math.h>

// Linkwitz-Riley 4: two identical Butterworth sections per output.
// State-variable sections avoid cancellation in biquad coefficients near 1 Hz.
typedef struct { float z1,z2; } memory_t;
typedef struct {
    float g, norm;
    memory_t state[3][2];
} crossover_t;

static inline void crossover_init(crossover_t *d, unsigned rate, int hz)
{
    float k = tanf(3.14159265f * hz / rate);
    float n = 1.f / (1.f + 1.41421356f*k + k*k);
    *d = (crossover_t){.g=k, .norm=n};
}

static inline float filter(float x, const crossover_t *d, memory_t *s, int high)
{
    for (int j=0; j<2; j++,s++) {
        float h = (x - (1.41421356f+d->g)*s->z1 - s->z2)*d->norm;
        float b = s->z1 + d->g*h;
        float l = s->z2 + d->g*b;
        s->z1 = b + d->g*h;
        s->z2 = l + d->g*b;
        x = high ? h : l;
    }
    return x;
}

typedef struct {
    crossover_t filters;
    int xo, hp, reverse;
} path_t;
typedef struct {
    path_t active, next;
    unsigned rate, remaining, duration;
    float step, release, gain, polarity;
} processor_t;
typedef struct { float l,r,b; } frame_t;

static inline void processor_init(processor_t *p, unsigned rate, int xo, int hp, int reverse)
{
    *p=(processor_t){.rate=rate,.duration=rate/40,.gain=1.f,.polarity=reverse?-1.f:1.f,
                     .release=1.f/(0.12f*rate),.active={.xo=xo,.hp=hp,.reverse=reverse}};
    p->step=1.f/p->duration;
    crossover_init(&p->active.filters,rate,xo);
}

static inline frame_t split_frame(path_t *path, float left, float right)
{
    crossover_t *d=&path->filters;
    float mono=filter((left+right)*0.5f,d,d->state[2],0);
    if (path->hp) {
        left=filter(left,d,d->state[0],1);
        right=filter(right,d,d->state[1],1);
    }
    return (frame_t){left,right,path->reverse ? -mono : mono};
}

static inline int32_t quantize(float x)
{
    int32_t v=x>=8388607.f ? 8388607 : x<=-8388608.f ? -8388608 : (int32_t)(x+(x<0 ? -0.5f : 0.5f));
    return v*256;
}

// Hardware EQ uses full-band inputs. PBTL takes only the left I2S slot, so
// matrix the channels before transmission. Limit *before* the TAS filters.
static inline void route_tas(processor_t *p,int32_t *lr,int32_t *bass,int frames,int reverse)
{
    const float target=reverse ? -1.f : 1.f;
    for (int i=0;i<frames*2;i+=2) {
        float l=lr[i], r=lr[i+1];
        float peak=fmaxf(fabsf(l),fabsf(r));
        p->gain+=(1.f-p->gain)*p->release;
        if (peak*p->gain>8388607.f) p->gain=8388607.f/peak;
        if (p->polarity<target) p->polarity=fminf(target,p->polarity+2*p->step);
        if (p->polarity>target) p->polarity=fmaxf(target,p->polarity-2*p->step);
        bass[i]=bass[i+1]=quantize((l+r)*0.5f*p->polarity*p->gain);
        lr[i]=quantize(l*p->gain);
        lr[i+1]=quantize(r*p->gain);
    }
}

static inline void process(processor_t *p, int32_t *lr, int32_t *bass, int frames, int xo, int hp, int reverse)
{
    // Finish a 25 ms crossfade before accepting the latest slider setting.
    if (!p->remaining && (xo!=p->active.xo || hp!=p->active.hp || reverse!=p->active.reverse)) {
        p->next=(path_t){.xo=xo,.hp=hp,.reverse=reverse};
        crossover_init(&p->next.filters,p->rate,xo);
        if (xo==p->active.xo) {
            p->next.filters=p->active.filters;
            if (!p->active.hp && hp)
                for (int i=0;i<2;i++) for (int j=0;j<2;j++) p->next.filters.state[i][j]=(memory_t){0};
        }
        p->remaining=p->duration;
    }
    for (int i=0;i<frames*2;i+=2) {
        frame_t a=split_frame(&p->active,lr[i],lr[i+1]);
        if (p->remaining) {
            frame_t b=split_frame(&p->next,lr[i],lr[i+1]);
            float t=1.f-(--p->remaining)*p->step;
            a.l+=(b.l-a.l)*t; a.r+=(b.r-a.r)*t; a.b+=(b.b-a.b)*t;
            if (!p->remaining) p->active=p->next;
        }
        // Linked peak guard: unity below full scale, 120 ms release after overshoot.
        float peak=fabsf(a.l);
        if (fabsf(a.r)>peak) peak=fabsf(a.r);
        if (fabsf(a.b)>peak) peak=fabsf(a.b);
        if (p->gain<1.f) {
            p->gain+=(1.f-p->gain)*p->release;
            if (p->gain>0.9998f) p->gain=1.f;
        }
        if (peak*p->gain>8388607.f) p->gain=8388607.f/peak;
        lr[i]=quantize(a.l*p->gain);
        lr[i+1]=quantize(a.r*p->gain);
        bass[i]=bass[i+1]=quantize(a.b*p->gain);
    }
}
