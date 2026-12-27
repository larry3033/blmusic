#include <assert.h>
#include <stdio.h>
#include "../main/dsp.h"

static void measure(int rate, int xo, int hz, int sign)
{
    crossover_t dsp;
    crossover_init(&dsp,rate,xo);
    double in=0, hi=0, lo=0;
    for(int n=0;n<rate;n++) {
        int16_t x=(int16_t)(16000*sin(6.283185307179586*n*hz/rate));
        int16_t lr[]={x,sign*x}, bass[2];
        process(&dsp,lr,bass,1,1,0);
        assert(bass[0]==bass[1]);
        if (sign<0) assert(!bass[0]);
        if (n>=rate/2) {
            in+=x*x; hi+=lr[0]*lr[0]; lo+=bass[0]*bass[0];
        }
    }
    double expected=1/(1+pow((double)hz/xo,4));
    assert(fabs(sqrt(hi/in)-(1-expected))<0.015);
    if(sign>0) assert(fabs(sqrt(lo/in)-expected)<0.015);
}
int main(void)
{
    int rates[]={32000,44100,48000}, cross[]={40,100,250};
    for(int i=0;i<3;i++) for(int j=0;j<3;j++) {
        int f=cross[j];
        measure(rates[i],f,f,1); measure(rates[i],f,f/4,1);
        measure(rates[i],f,f*4,1); measure(rates[i],f,f,-1);
    }
    crossover_t d; crossover_init(&d,48000,100);
    int16_t lr[]={-32768,-32768}, sub[2];
    for(int i=0;i<48000;i++) process(&d,lr,sub,1,0,1);
    assert(lr[0]==-32768 && sub[0]>32500 && sub[1]==sub[0]);
    puts("PASS: LR4 response, mono cancellation, inversion and full-scale bypass");
}
