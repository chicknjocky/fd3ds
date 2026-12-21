/* 3DS sound: ndsp. The game's AICA ADPCM is decoded in software (the 3DS DSP can't play it). */
#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../fp.h"
#include "android/aica_adpcm.h"

#define DIR3DS "sdmc:/3ds/fpdc"
#define MAXSFX 256
#define SFX_CH 16              /* channels 1..16: effects, 17..23: loops, 0: music */
#define MFRAMES 4096
#define MBUFS 4

static struct { int16_t *pcm; int n, rate; } S[MAXSFX];
static ndspWaveBuf wb[24];
static int chs[24], nextch, ok, loopused[24];

static void mix(int ch, int vol, int pan) {
    float m[12] = { 0 }, v = vol / 255.0f, p = pan / 255.0f;
    m[0] = v * (p < 0.5f ? 1 : (1 - p) * 2);
    m[1] = v * (p > 0.5f ? 1 : p * 2);
    ndspChnSetMix(ch, m);
}
static void setup(int ch, int fmt, int rate) {
    ndspChnReset(ch);
    ndspChnSetInterp(ch, NDSP_INTERP_LINEAR);
    ndspChnSetFormat(ch, fmt);
    ndspChnSetRate(ch, rate);
}
static void start(int ch, int h, int vol, int pan, int rate, int loop) {
    setup(ch, NDSP_FORMAT_MONO_PCM16, rate);
    mix(ch, vol, pan);
    memset(&wb[ch], 0, sizeof wb[ch]);
    wb[ch].data_pcm16 = S[h].pcm; wb[ch].nsamples = S[h].n; wb[ch].looping = loop;
    chs[ch] = h;
    ndspChnWaveBufAdd(ch, &wb[ch]);
}
static int valid(int h) { return ok && h >= 0 && h < MAXSFX && S[h].pcm; }

int snd_load(const char *name) {
    size_t size; int h = 0;
    if (!ok) return -1;
    while (h < MAXSFX && S[h].pcm) h++;
    if (h == MAXSFX) return -1;
    uint8_t *f = plat_load_file(name, &size);
    if (!f) return -1;
    size_t o = 12; uint32_t len = 0, rate = 22050; const uint8_t *data = NULL;
    while (o + 8 <= size) {
        memcpy(&len, f + o + 4, 4);
        if (len > size - o - 8) len = size - o - 8;
        if (!memcmp(f + o, "fmt ", 4) && len >= 8) memcpy(&rate, f + o + 12, 4);
        if (!memcmp(f + o, "data", 4)) { data = f + o + 8; break; }
        o += 8 + len + (len & 1);
    }
    if (data && len && (S[h].pcm = linearAlloc(len * 4))) {
        aica_decode_mono(data, len, S[h].pcm);
        S[h].n = len * 2; S[h].rate = rate;
        DSP_FlushDataCache(S[h].pcm, len * 4);
    } else h = -1;
    free(f);
    return h;
}
void snd_unload(int h) {
    if (!valid(h)) return;
    for (int c = 1; c < 24; c++) if (chs[c] == h) ndspChnWaveBufClear(c);
    linearFree(S[h].pcm); S[h].pcm = NULL;
}
int snd_mem_free_kb(void) { return (int)(linearSpaceFree() / 1024); }
void snd_play(int h, int vol, int pan) {
    if (!valid(h)) return;
    int ch = 1 + nextch; nextch = (nextch + 1) % SFX_CH;
    start(ch, h, vol, pan, S[h].rate, 0);
}
int snd_loop_start(int h, int vol, int freq) {
    if (!valid(h)) return -1;
    for (int c = 1 + SFX_CH; c < 24; c++) if (!loopused[c]) { loopused[c] = 1; start(c, h, vol, 128, freq, 1); return c; }
    return -1;
}
void snd_loop_set(int c, int vol, int freq) { if (ok && c > SFX_CH && c < 24) { ndspChnSetRate(c, freq); mix(c, vol, 128); } }
void snd_loop_end(int c) { if (ok && c > SFX_CH && c < 24) { ndspChnWaveBufClear(c); loopused[c] = 0; } }
void snd_stop_all(void) { if (ok) for (int c = 1; c < 24; c++) { ndspChnWaveBufClear(c); loopused[c] = 0; } }

/* ---- music: streamed on its own thread so level loading doesn't cut it off ---- */
static LightLock lock;
static Thread thread;
static volatile int running;
static FILE *mf;
static char mname[64];
static ndspWaveBuf mb[MBUFS];
static int16_t *mpcm;
static int hist[2], step[2], once, eof, paused, serial, mvol = 255;

static void fill(void) {
    static uint8_t in[MFRAMES];
    for (int i = 0; i < MBUFS && mf && !eof; i++) {
        if (mb[i].status != NDSP_WBUF_DONE && mb[i].status != NDSP_WBUF_FREE) continue;
        int n = fread(in, 1, MFRAMES, mf);
        if (n <= 0) {
            if (once) { eof = 1; break; }
            fseek(mf, 0, SEEK_SET); hist[0] = hist[1] = 0; step[0] = step[1] = 127;
            n = fread(in, 1, MFRAMES, mf);
            if (n <= 0) break;
        }
        int16_t *out = mpcm + i * MFRAMES * 2;
        aica_decode_stereo(in, n, out, hist, step);
        DSP_FlushDataCache(out, n * 4);
        mb[i].data_pcm16 = out; mb[i].nsamples = n;
        ndspChnWaveBufAdd(0, &mb[i]);
    }
}
static void music_thread(void *arg) {
    (void)arg;
    while (running) {
        LightLock_Lock(&lock); if (!paused) fill(); LightLock_Unlock(&lock);
        svcSleepThread(10 * 1000 * 1000LL);
    }
}
static void stop_locked(void) {
    ndspChnWaveBufClear(0);
    if (mf) { fclose(mf); mf = NULL; }
    memset(mb, 0, sizeof mb);
    mname[0] = 0; once = eof = paused = 0;
}
static int play(const char *name, int single) {
    if (!ok) return 0;
    LightLock_Lock(&lock);
    if (mf && !single && !eof && !strcmp(mname, name)) { LightLock_Unlock(&lock); return 0; }
    stop_locked();
    char p[256]; snprintf(p, sizeof p, DIR3DS "/%s", name);
    mf = fopen(p, "rb");
    if (mf) {
        snprintf(mname, sizeof mname, "%s", name);
        once = single; serial++;
        hist[0] = hist[1] = 0; step[0] = step[1] = 127;
        setup(0, NDSP_FORMAT_STEREO_PCM16, 32000);
        mix(0, mvol, 128);
        ndspChnSetMix(0, (float[12]){ mvol / 255.0f, mvol / 255.0f });
        fill();
    } else plat_log("music missing %s\n", p);
    int r = mf ? 0 : -1;
    LightLock_Unlock(&lock);
    return r;
}
int  music_play(const char *n) { return play(n, 0); }
int  music_play_once(const char *n) { return play(n, 1); }
int  music_active(void) {
    if (!mf || paused) return 0;
    if (!eof) return 1;
    for (int i = 0; i < MBUFS; i++) if (mb[i].status == NDSP_WBUF_QUEUED || mb[i].status == NDSP_WBUF_PLAYING) return 1;
    return 0;
}
void music_update(void) {}
void music_stop(void) { if (ok) { LightLock_Lock(&lock); stop_locked(); LightLock_Unlock(&lock); } }
void music_volume(int pct) { mvol = pct * 255 / 100; if (ok) ndspChnSetMix(0, (float[12]){ mvol / 255.0f, mvol / 255.0f }); }
int  music_serial(void) { return serial; }
void music_pause(void) { if (ok) { paused = 1; ndspChnSetPaused(0, true); } }
void music_resume(void) { if (ok) { paused = 0; ndspChnSetPaused(0, false); } }

static void shutdown_snd(void) {
    running = 0;
    if (thread) { threadJoin(thread, U64_MAX); threadFree(thread); }
    if (ok) { ok = 0; ndspExit(); }
}
void snd_init_fp(void) {
    if (R_FAILED(ndspInit())) { plat_log("no sound: DSP firmware (sdmc:/3ds/dspfirm.cdc) not found\n"); return; }
    ok = 1;
    ndspSetOutputMode(NDSP_OUTPUT_STEREO);
    LightLock_Init(&lock);
    mpcm = linearAlloc(MBUFS * MFRAMES * 4);
    if (!mpcm) { ok = 0; ndspExit(); return; }
    s32 prio = 0x30; svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    running = 1;
    thread = threadCreate(music_thread, NULL, 16 * 1024, prio - 1, -2, false);
    atexit(shutdown_snd);
}
