/* Steady carriers removal.
 *
 * Electronics near the antenna often put a steady carrier near 1090 Mhz, for
 * instance the 109th harmonic of a 10 Mhz reference clock. We only look at the
 * magnitude of the samples, where such a carrier adds to the noise of every
 * sample, so weak messages are lost.
 *
 * About once per second a spectrum of the quiet samples tells where the
 * carriers are. Then the amplitude and phase of each carrier is measured over
 * half a millisecond at a time, and the carrier is subtracted. A Mode S
 * message is at most 120 microseconds, and is stronger than the samples we
 * measure, so it retains its shape.
 *
 * This file is released under the same BSD license of dump1090. */

#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "carriers.h"

#define FFT_LEN 65536           /* 30 Hz per bin at 2 Mhz. */
#define SEARCH_EVERY 15         /* Buffers between searches, about 1 second. */
#define MAX_CARRIERS 8
#define PIECE 1000              /* Samples in half a millisecond. */
#define MIN_RATIO 100           /* Carrier power, relative to the bins around. */
#define NEAR 12                 /* A carrier is wide up to this many bins... */
#define FAR 44                  /* ... and is compared with those up to here. */
#define TWOPI 6.283185307179586

static double carrier[MAX_CARRIERS];    /* Frequency, in turns per sample. */
static int carriers = 0;

/* In place FFT of FFT_LEN complex numbers. 'w' has the first half turn. */
static void fft(float *x, const float *w) {
    int i, j = 0, k, half, bit;

    for (i = 1; i < FFT_LEN; i++) {
        for (bit = FFT_LEN/2; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) {
            float re = x[2*i], im = x[2*i+1];
            x[2*i] = x[2*j]; x[2*i+1] = x[2*j+1];
            x[2*j] = re; x[2*j+1] = im;
        }
    }
    for (half = 1; half < FFT_LEN; half *= 2) {
        for (i = 0; i < FFT_LEN; i += 2*half) {
            for (k = 0; k < half; k++) {
                float *a = x+2*(i+k), *b = a+2*half;
                const float *t = w+2*(k*(FFT_LEN/2/half));
                float re = b[0]*t[0]-b[1]*t[1], im = b[0]*t[1]+b[1]*t[0];
                b[0] = a[0]-re; b[1] = a[1]-im;
                a[0] += re; a[1] += im;
            }
        }
    }
}

/* Fill carrier[] with the frequencies of the steady carriers in 'iq', the
 * strongest first. Samples with a power over 'limit' are ignored. */
static void findCarriers(const float *iq, int len, float limit) {
    static float x[FFT_LEN*2], w[FFT_LEN], power[FFT_LEN], ratio[FFT_LEN];
    static double sum[FFT_LEN+1];
    const int mask = FFT_LEN-1;
    int i, j, start;

    for (i = 0; i < FFT_LEN/2; i++) {
        w[2*i] = cos(TWOPI*i/FFT_LEN);
        w[2*i+1] = -sin(TWOPI*i/FFT_LEN);
    }
    memset(power,0,sizeof(power));
    for (start = 0; start+FFT_LEN <= len; start += FFT_LEN) {
        for (i = 0; i < FFT_LEN; i++) {
            float re = iq[2*(start+i)], im = iq[2*(start+i)+1];
            float hann = re*re+im*im < limit ? 1-cos(TWOPI*i/FFT_LEN) : 0;
            x[2*i] = re*hann;
            x[2*i+1] = im*hann;
        }
        fft(x,w);
        for (i = 0; i < FFT_LEN; i++)
            power[i] += x[2*i]*x[2*i]+x[2*i+1]*x[2*i+1];
    }

    /* Power of each bin relative to the average of the bins on both sides. */
    for (i = 0; i < FFT_LEN; i++) sum[i+1] = sum[i]+power[i];
    memset(ratio,0,sizeof(ratio));
    for (i = FAR; i < FFT_LEN-FAR; i++) {
        double around = sum[i-NEAR]-sum[i-FAR]+sum[i+FAR+1]-sum[i+NEAR+1];
        ratio[i] = around > 0 ? power[i]*2*(FAR-NEAR)/around : 0;
    }
    /* The bins around 0 Hz are at both ends of the spectrum. */
    for (i = -FAR; i < FAR; i++) {
        double around = 0;
        for (j = NEAR+1; j <= FAR; j++)
            around += power[(i-j)&mask]+power[(i+j)&mask];
        ratio[i&mask] = around > 0 ? power[i&mask]*2*(FAR-NEAR)/around : 0;
    }

    for (carriers = 0; carriers < MAX_CARRIERS; carriers++) {
        int best = 0;
        for (i = 1; i < FFT_LEN; i++) if (ratio[i] > ratio[best]) best = i;
        if (ratio[best] < MIN_RATIO) break;

        /* The top is between the bins: use a parabola over the logarithms. */
        double l = log(power[(best-1)&mask]+1e-9);
        double c = log(power[best]+1e-9);
        double r = log(power[(best+1)&mask]+1e-9);
        double bend = l-2*c+r;
        carrier[carriers] = (best+(bend < 0 ? (l-r)/bend/2 : 0))/FFT_LEN;
        for (i = -NEAR; i <= NEAR; i++) ratio[(best+i)&mask] = 0;
    }
}

/* Subtract a single carrier, and update its frequency for the next call. */
static void removeCarrier(float *iq, int len, float limit, double *freq) {
    static float turn[PIECE*2];
    float amp[len/PIECE+2][2]; /* Amplitude and phase in every piece. */
    int pieces = len/PIECE, p, i;
    double re = 0, im = 0;

    for (i = 0; i < PIECE; i++) {
        turn[2*i] = cos(TWOPI**freq*i);
        turn[2*i+1] = sin(TWOPI**freq*i);
    }
    for (p = 0; p < pieces; p++) {
        float *x = iq+2*p*PIECE, a = 0, b = 0, used = 1;
        double angle = TWOPI*fmod(*freq*PIECE*p,1), c = cos(angle), s = sin(angle);
        for (i = 0; i < PIECE; i++) {
            float quiet = x[2*i]*x[2*i]+x[2*i+1]*x[2*i+1] < limit ? 1 : 0;
            a += quiet*(x[2*i]*turn[2*i]+x[2*i+1]*turn[2*i+1]);
            b += quiet*(x[2*i+1]*turn[2*i]-x[2*i]*turn[2*i+1]);
            used += quiet;
        }
        amp[p+1][0] = (a*c+b*s)/used;
        amp[p+1][1] = (b*c-a*s)/used;
    }
    memcpy(amp[0],amp[1],sizeof(amp[0]));
    memcpy(amp[pieces+1],amp[pieces],sizeof(amp[0]));

    /* Subtract it. The amplitude goes in a straight line from the border with
     * the previous piece to the border with the next one. The samples after
     * the last whole piece continue with the last value. */
    for (p = 0; p*PIECE < len; p++) {
        int q = p < pieces ? p+1 : pieces, n = len-p*PIECE;
        float *x = iq+2*p*PIECE;
        double angle = TWOPI*fmod(*freq*PIECE*p,1), c = cos(angle), s = sin(angle);
        float a0 = (amp[q-1][0]+amp[q][0])/2, a1 = (amp[q][0]+amp[q+1][0])/2;
        float b0 = (amp[q-1][1]+amp[q][1])/2, b1 = (amp[q][1]+amp[q+1][1])/2;
        if (p == pieces) a0 = a1, b0 = b1;
        /* From the carrier at the start of the buffer to the one here. */
        float a = a0*c-b0*s, b = a0*s+b0*c;
        float da = ((a1-a0)*c-(b1-b0)*s)/PIECE, db = ((a1-a0)*s+(b1-b0)*c)/PIECE;
        if (n > PIECE) n = PIECE;
        for (i = 0; i < n; i++) {
            float u = a+da*i, v = b+db*i;
            x[2*i] -= u*turn[2*i]-v*turn[2*i+1];
            x[2*i+1] -= u*turn[2*i+1]+v*turn[2*i];
        }
        /* How much the phase advanced since the previous piece. */
        if (p && p < pieces) {
            re += amp[p][0]*amp[p+1][0]+amp[p][1]*amp[p+1][1];
            im += amp[p][0]*amp[p+1][1]-amp[p][1]*amp[p+1][0];
        }
    }
    if (re != 0 || im != 0) *freq += atan2(im,re)/TWOPI/PIECE;
}

static int compareFloats(const void *a, const void *b) {
    float x = *(const float*)a, y = *(const float*)b;
    return (x > y)-(x < y);
}

/* Remove the steady carriers from 'len' I/Q samples, in place. */
void removeCarriers(float *iq, int len) {
    static int calls = 0;
    float power[1024], limit;
    int j;

    if (len < PIECE) return;

    /* Samples 3.5 times higher than the median are likely part of messages. */
    for (j = 0; j < 1024; j++) {
        const float *x = iq+2*(int)((long long)len*j/1024);
        power[j] = x[0]*x[0]+x[1]*x[1];
    }
    qsort(power,1024,sizeof(float),compareFloats);
    limit = power[512]*3.5*3.5;

    if (calls++ % SEARCH_EVERY == 0) findCarriers(iq,len,limit);
    for (j = 0; j < carriers; j++) removeCarrier(iq,len,limit,&carrier[j]);
}
