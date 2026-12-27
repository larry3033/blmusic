#pragma once
#include <math.h>
#include <stdbool.h>
#include <stdint.h>

// Signed Q5.27. SLUUDB4 Table 3-1 assumes doubled middle taps; the
// alternate TAS5828M implementation (TI E2E 1688835) uses direct taps.
// Two identical second-order Butterworth sections form one LR4 branch.
static inline bool tas_section(unsigned fs, unsigned fc, bool high, bool bypass, bool direct,
                               uint8_t data[20])
{
    const int32_t one=1<<27;
    int32_t c[5]={one,0,0,0,0};
    if (!bypass) {
        if (fc<20 || fc>1000 || fs<32000 || fs>96000) return false;
        double k=tan(3.14159265358979323846*fc/fs);
        double n=1.0/(1.0+1.4142135623730951*k+k*k);
        int scale=direct ? 1 : 2;
        c[3]=(int32_t)lround((2.0/scale)*(1.0-k*k)*n*one);
        c[4]=(int32_t)lround((1.4142135623730951*k-1.0-k*k)*n*one);
        // Preserve unity DC on the LP branch after fixed-point rounding.
        const int32_t dc=one-scale*c[3]-c[4], ny=one+scale*c[3]-c[4];
        if (dc<=0 || ny<=0 || c[4]<=-one || c[4]>=one) return false;
        int32_t gain=high ? ny : dc;
        c[0]=c[2]=(gain+2)/4;
        c[1]=(high ? -c[0] : c[0])*(2/scale);
        if (!high) c[2]+=gain-4*c[0];
    }
    for (int i=0;i<5;i++) for (int j=0;j<4;j++)
        data[4*i+j]=(uint8_t)((uint32_t)c[i]>>(24-8*j));
    return true;
}

// Feed-forward only: 0.5 - 0.5 z^-1. Bass nearly vanishes for direct
// middle taps; doubled taps retain ~-6 dB. Never exercise unknown feedback.
static inline void tas_probe(uint8_t data[20])
{
    for (int i=0;i<20;i++) data[i]=0;
    data[0]=0x04; data[4]=0xfc;
}
