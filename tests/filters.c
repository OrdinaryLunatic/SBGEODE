/* Compiled after the driver's actual filter and resampler definitions. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

static int16_t src[4096], dst[4096], reference[4096];

static void split(int rate, int hq, int channels)
{
    MAIN_RSHQ = hq;
    MAIN_ResampleReset();
    int n = MAIN_ResampleNeed(1000, rate, 48000);
    assert(MAIN_ResampleStream(reference, 4096, 1000, src, n, channels, rate, 48000) == 1000);
    MAIN_ResampleReset();
    int used = 0, out = 0;
    for (int i = 0; out < 1000; ++i) {
        int want = (i * 29) % 289 + 1;
        if (want > 1000-out) want = 1000-out;
        int need = MAIN_ResampleNeed(want, rate, 48000);
        assert(used + need <= n);
        int got = MAIN_ResampleStream(dst+out*channels, want*channels, want,
                                      src+used*channels, need, channels, rate, 48000);
        assert(got == want);
        used += need;
        out += got;
    }
    assert(used == n && !memcmp(reference, dst, 1000*channels*sizeof(*dst)));
}

static void duration(int rate, int hq)
{
    MAIN_RSHQ = hq;
    MAIN_ResampleReset();
    const int periods = 100000;  /* 600 seconds of 6 ms output */
    int used = 0;
    for (int i = 0; i < periods; ++i) {
        int n = MAIN_ResampleNeed(288, rate, 48000);
        assert(n >= 0 && n <= 2048);
        assert(MAIN_ResampleStream(dst, 576, 288, src, n, 1, rate, 48000)==288);
        used += n;
    }
    int expected = (int)(((int64_t)periods*288-1)*rate/48000) + 1 + (hq ? 3 : 0);
    printf("%d Hz, HQ=%d, 600 s, consumed %d, expected %d, delta %+d\n",
           rate, hq, used, expected, used-expected);
    assert(abs(used-expected) <= 1);
}

int main(void)
{
    MAIN_Resample_Build();
    MAIN_LPF_Build(48000);
    for (int i = 0; i < 4096; ++i) src[i] = (int16_t)(i*4133+17);
    int rates[] = {1,100,4000,8000,11025,22050,32000,44100,47900,48000,65535};
    for (int hq = 0; hq < 2; ++hq) {
        for (unsigned i = 0; i < sizeof(rates)/sizeof(rates[0]); ++i)
            for (int c = 1; c <= 2; ++c) split(rates[i], hq, c);
        duration(11025, hq);
        duration(44100, hq);
    }
    for (int v = -100000; v <= 100000; ++v)
        assert(MAIN_Sat16(v) == (v < -32768 ? -32768 : v > 32767 ? 32767 : v));
    for (int rate = 4000; rate <= MAIN_LPF_MAXRATE; rate += 250) {
        MAIN_LPFRate = 0;
        for (int i = 0; i < 2048; ++i) {
            dst[i*2] = (i & 1) ? -32768 : 32767;
            dst[i*2+1] = 0;
        }
        MAIN_LPF_Process(dst, 2048, rate);
        for (int i = 0; i < 2048; ++i) {
            assert(dst[i*2+1] == 0);
            if (i > 1800) assert(abs(dst[i*2]) < 128);
        }
    }
    puts("PASS chunk invariance, filter rejection, channel isolation, saturation");
}
