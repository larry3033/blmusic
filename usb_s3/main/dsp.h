#pragma once
#include <stdint.h>
#include <math.h>

// Linkwitz-Riley 4: two identical Butterworth sections per output.
typedef struct { float b0,b1,b2,a1,a2; } coeff_t;
typedef struct { float z1,z2; } memory_t;
typedef struct {
    coeff_t lo, hi;
    memory_t state[3][2];
} crossover_t;

static inline void crossover_init(crossover_t *d, unsigned rate, int hz)
{
    float k = tanf(3.14159265f * hz / rate);
    float n = 1.f / (1.f + 1.41421356f*k + k*k);
    float a1 = 2.f*(k*k-1.f)*n, a2 = (1.f-1.41421356f*k+k*k)*n;
    float l = k*k*n;
    *d = (crossover_t){.lo={l,2*l,l,a1,a2}, .hi={n,-2*n,n,a1,a2}};
}

static inline float filter(float x, const coeff_t *c, memory_t *s)
{
    for (int j=0; j<2; j++,s++) {
        float y = c->b0*x + s->z1;
        s->z1 = c->b1*x - c->a1*y + s->z2;
        s->z2 = c->b2*x - c->a2*y;
        x = y;
    }
    return x;
}

static inline int16_t clip16(float x)
{
    return x > 32767 ? 32767 : x < -32768 ? -32768 : (int16_t)x;
}

static inline void process(crossover_t *d, int16_t *lr, int16_t *bass, int frames, int hp, int reverse)
{
    for (int i=0; i<frames*2; i+=2) {
        float left=lr[i], right=lr[i+1];
        float mono = filter((left+right)*0.5f, &d->lo, d->state[2]);
        bass[i] = bass[i+1] = clip16(reverse ? -mono : mono);
        if (hp) {
            lr[i] = clip16(filter(left, &d->hi, d->state[0]));
            lr[i+1] = clip16(filter(right, &d->hi, d->state[1]));
        }
    }
}
