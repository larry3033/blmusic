#include <assert.h>
#include <stdio.h>
#include "../main/tas_biquad.h"
#include "../main/dsp.h"

static double response(const uint8_t *bytes, double w, int scale)
{
    double c[5];
    for(int i=0;i<5;i++) {
        uint32_t q=0;
        for(int j=0;j<4;j++) q=(q<<8)|bytes[4*i+j];
        c[i]=(int32_t)q/134217728.0;
    }
    c[1]*=scale; c[3]*=scale;
    assert(fabs(c[4])<1 && 1-c[3]-c[4]>0 && 1+c[3]-c[4]>0);
    double nr=c[0]+c[1]*cos(w)+c[2]*cos(2*w);
    double ni=c[1]*sin(w)+c[2]*sin(2*w);
    double dr=1-c[3]*cos(w)-c[4]*cos(2*w);
    double di=c[3]*sin(w)+c[4]*sin(2*w);
    return (nr*nr+ni*ni)/(dr*dr+di*di); // two cascaded sections
}

int main(void)
{
    const unsigned fs[]={44100,48000,88200,96000};
    uint8_t b[20];
    assert(!tas_section(96000,1,0,0,true,b));
    assert(tas_section(48000,0,1,1,true,b) && b[0]==8 && response(b,1,1)==1);
    tas_probe(b);
    assert(response(b,0,1)==0 && response(b,0,2)==0.25);
    assert(tas_section(48000,500,0,0,false,b) && response(b,0,1)<0.00002);
    double worst=0;
    for(int scale=1;scale<=2;scale++)
    for(int i=0;i<4;i++) for(int fc=20;fc<=1000;fc++) for(int hp=0;hp<=1;hp++) {
        assert(tas_section(fs[i],fc,hp,0,scale==1,b));
        double w=6.283185307179586*fc/fs[i];
        double error=fabs(20*log10(response(b,w,scale)*2));
        if(error>worst) worst=error;
        assert(error<0.1);
        assert(response(b,hp?0:3.141592653589793,scale)<1e-10);
        assert(fabs(response(b,hp?3.141592653589793:0,scale)-1)<1e-6);
    }
    processor_t p;
    processor_init(&p,96000,500,1,0);
    int32_t lr[]={0,4000000,123,-123}, sub[4];
    route_tas(&p,lr,sub,2,0);
    assert(lr[0]==0 && lr[1]==4000000*256 && sub[0]==2000000*256 && sub[1]==sub[0] && !sub[2]);
    printf("15696 filters PASS, worst cutoff error %.6f dB; stereo/mono routing PASS\n",worst);
}
