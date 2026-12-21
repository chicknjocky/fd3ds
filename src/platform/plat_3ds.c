/* 3DS platform + citro2d renderer. Sound is in snd_3ds.c. */
#include <3ds.h>
#include <citro2d.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <sys/iosupport.h>
#include <sys/stat.h>
#include "../fp.h"
#include "../game/ui.h"

#define USE_VRAM 0   /* textures live in the GPU's own memory when there is room; set 0 if the picture looks wrong */
#define DIR3DS "sdmc:/3ds/fpdc"
#define OX ((400 - SCREEN_W) / 2.0f)   /* crop 426 -> 400 */
u32 __stacksize__ = 256 * 1024;
static C3D_RenderTarget *top;
/* the game printf()s every animation: send that nowhere, and show only our own stats and real errors */
static const devoptab_t *con_dev;
static ssize_t nul_write(struct _reent *r, void *fd, const char *s, size_t n) { (void)r; (void)fd; (void)s; return n; }
static devoptab_t nul_dev = { .name = "nul", .structSize = 0, .write_r = nul_write };
static char ring[6][100]; static int ring_n;
static void con_on(void) { devoptab_list[STD_OUT] = con_dev; }
static void con_off(void) { devoptab_list[STD_OUT] = &nul_dev; devoptab_list[STD_ERR] = &nul_dev; }
static void show_ring(void) { for (int i = 0; i < 6; i++) { const char *l = ring[(ring_n + i) % 6]; if (*l) printf("%s", l); } }
static uint64_t wait_us, nquad, nup;   /* profiling: time blocked on the GPU, sprites drawn */
int demo_letterbox = -1, demo_char = -1;   /* test-disc overrides game.c expects; unused here */

void plat_init(void) {
    gfxInitDefault();
    consoleInit(GFX_BOTTOM, NULL);
    con_dev = devoptab_list[STD_OUT];
    con_off();
    C3D_Init(C3D_DEFAULT_CMDBUF_SIZE);
    C2D_Init(8192);
    C2D_Prepare();
    C2D_SetTintMode(C2D_TintMult);
    top = C2D_CreateScreenTarget(GFX_TOP, GFX_LEFT);
    mkdir(DIR3DS, 0777);
}
void plat_log(const char *fmt, ...) {
    char b[100]; va_list a; va_start(a, fmt); vsnprintf(b, sizeof b, fmt, a); va_end(a);
    if (strstr(b, "TEXFAIL") || strstr(b, "BLANK") || strstr(b, "DRAW") || strstr(b, "missing") || strstr(b, "no sound") || strstr(b, "out of"))
        snprintf(ring[ring_n++ % 6], sizeof ring[0], "%.98s", b);
}
uint64_t plat_time_us(void) { return (uint64_t)(svcGetSystemTick() / CPU_TICKS_PER_USEC); }
void plat_poll_input(input_t *in) {
    static uint32_t prev;
    hidScanInput();
    u32 k = hidKeysHeld(); uint32_t h = 0;
    static const struct { u32 key; uint32_t btn; } map[] = {
        { KEY_LEFT, BTN_LEFT }, { KEY_RIGHT, BTN_RIGHT }, { KEY_UP, BTN_UP }, { KEY_DOWN, BTN_DOWN },
        { KEY_B, BTN_JUMP }, { KEY_A, BTN_ATTACK }, { KEY_Y, BTN_SPECIAL }, { KEY_X, BTN_GUARD },
        { KEY_START, BTN_START }, { KEY_L, BTN_LT }, { KEY_R, BTN_RT } };
    for (unsigned i = 0; i < sizeof map / sizeof *map; i++) if (k & map[i].key) h |= map[i].btn;
    in->held = h; in->pressed = h & ~prev; in->released = prev & ~h; prev = h;
}
void *plat_alloc_aligned(size_t n) { return malloc(n ? n : 1); }
void *plat_read_raw(const char *name, size_t *size) {
    char p[512]; snprintf(p, sizeof p, DIR3DS "/%s", name);
    FILE *f = fopen(p, "rb");
    if (!f) { plat_log("missing %s\n", p); return NULL; }
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    void *d = malloc(n > 0 ? n : 1);
    if (d && n > 0 && fread(d, 1, n, f) != (size_t)n) { free(d); d = NULL; }
    fclose(f);
    if (d) *size = n;
    return d;
}
void *plat_load_file(const char *name, size_t *size) {
    int found; void *d = pack_load(name, size, &found);
    return (d || found) ? d : plat_read_raw(name, size);
}
const char *plat_start_level(void) { return NULL; }
void plat_quit(void) { C2D_Fini(); C3D_Fini(); gfxExit(); exit(0); }
int plat_vmu_lcd(const uint8_t b[192]) { (void)b; return 0; }
int plat_save_write(const void *d, size_t n) {
    FILE *f = fopen(DIR3DS "/save.bin", "wb"); if (!f) return -1;
    size_t w = fwrite(d, 1, n, f); fclose(f); return w == n ? 0 : -1;
}
int plat_save_read(void *d, size_t max) {
    FILE *f = fopen(DIR3DS "/save.bin", "rb"); if (!f) return -1;
    int n = fread(d, 1, max, f); fclose(f); return n;
}

/* ---- renderer: paletted textures are expanded to 16-bit on first draw ---- */
#define MAXTEX 192
static struct { C3D_Tex tex; int used, ready, vram, w, h, fmt, grp; uint8_t *src; uint32_t gen; } T[MAXTEX];
static uint16_t pals[4][256]; static uint32_t palgen[4];

static int pot(int n) { int p = 8; while (p < n) p <<= 1; return p; }
static uint8_t MX[64], MY[64];            /* position inside an 8x8 Morton tile */
int r_init(void) {
    for (int j = 0; j < 64; j++) { MX[j] = (j & 1) | ((j >> 2) & 1) << 1 | ((j >> 4) & 1) << 2; MY[j] = ((j >> 1) & 1) | ((j >> 3) & 1) << 1 | ((j >> 5) & 1) << 2; }
    return 0;
}
int r_tex_load(tex_t *t, const void *data, size_t size) {
    const uint8_t *d = data; uint16_t h[6]; int s = 0;
    if (size < 16 || memcmp(d, "FPTX", 4)) return -1;
    memcpy(h, d + 4, 12);
    while (s < MAXTEX && T[s].used) s++;
    int w = h[0], ht = h[1], fmt = h[2];
    size_t bytes = fmt == 3 ? (size_t)w * ht / 2 : (size_t)w * ht * (fmt == 1 ? 1 : 2);
    if (s == MAXTEX || w > 1024 || ht > 1024 || bytes + 16 > size) { plat_log("TEXFAIL slot %d %dx%d fmt %d size %u/%u\n", s, w, ht, fmt, (unsigned)bytes + 16, (unsigned)size); return -1; }
    GPU_TEXCOLOR gf = fmt == 4 ? GPU_RGBA4 : GPU_RGBA5551;
    T[s].vram = USE_VRAM && C3D_TexInitVRAM(&T[s].tex, pot(w), pot(ht), gf);
    if (!T[s].vram && !C3D_TexInit(&T[s].tex, pot(w), pot(ht), gf)) { plat_log("out of texture memory\n"); return -1; }
    T[s].src = malloc(bytes);
    if (!T[s].src) { C3D_TexDelete(&T[s].tex); return -1; }
    memcpy(T[s].src, d + 16, bytes);
    C3D_TexSetFilter(&T[s].tex, GPU_NEAREST, GPU_NEAREST);
    T[s].used = 1; T[s].ready = 0; T[s].w = w; T[s].h = ht; T[s].fmt = fmt; T[s].grp = h[5];
    t->id = s; t->w = w; t->h = ht; t->srcw = h[3]; t->srch = h[4];
    return 0;
}
static uint64_t up_us, up_n;              /* profiling: time spent converting textures */
static void upload(int s) {
    int w = T[s].w, h = T[s].h, fmt = T[s].fmt, tw = T[s].tex.width;
    int bank = fmt == 3 ? (T[s].grp / 16) & 3 : T[s].grp & 3;
    int pal = fmt == 1 || fmt == 3;
    if (T[s].ready && (!pal || T[s].gen == palgen[bank])) return;
    uint64_t t0 = plat_time_us();
    size_t tbytes = (size_t)tw * T[s].tex.height * 2;
    uint16_t *out = T[s].vram ? linearAlloc(tbytes) : T[s].tex.data;     /* VRAM can't be written by the CPU: convert in linear memory, then DMA it over */
    if (!out) return;
    const uint8_t *src = T[s].src; const uint16_t *src16 = (const uint16_t *)src;
    uint16_t lut[256]; const uint16_t *pb = pals[bank];
    if (fmt == 1) for (int i = 0; i < 256; i++) lut[i] = (uint16_t)(pb[i] << 1 | pb[i] >> 15);
    if (fmt == 3) { lut[0] = 0; for (int v = 1; v < 16; v++) { uint16_t c = pb[(T[s].grp % 16) * 16 + v]; lut[v] = (uint16_t)(c << 1 | c >> 15); } }
    for (int by = 0; by < h; by += 8) for (int bx = 0; bx < w; bx += 8) {
        uint16_t *blk = out + by * tw + bx * 8;
        for (int j = 0; j < 64; j++) {
            int x = bx + MX[j], y = by + MY[j]; uint16_t c = 0;
            if (x < w && y < h) {
                int i = y * w + x;
                if (fmt == 1) c = lut[src[i]];
                else if (fmt == 3) c = lut[(src[i >> 1] >> ((i & 1) * 4)) & 15];
                else if (fmt == 4) { uint16_t k = src16[i]; c = (uint16_t)(k << 4 | k >> 12); }
                else { uint16_t k = src16[i]; c = (uint16_t)(k << 1 | k >> 15); }
            }
            blk[j] = c;
        }
    }
    if (!T[s].vram) C3D_TexFlush(&T[s].tex);
    if (pal && !T[s].ready) {   /* diagnostic: a sheet whose palette makes it fully see-through */
        int seen = 0;
        for (int i = 0; i < tw * T[s].tex.height && !seen; i++) seen = out[i] & 1;
        if (!seen) plat_log("BLANK tex %dx%d fmt %d grp %d bank %d\n", w, h, fmt, T[s].grp, bank);
    }
    if (T[s].vram) {
        GSPGPU_FlushDataCache(out, tbytes);
        C3D_TexLoadImage(&T[s].tex, out, GPU_TEXFACE_2D, 0);
        gspWaitForDMA();
        linearFree(out);
    }
    T[s].ready = 1; T[s].gen = palgen[bank];
    up_us += plat_time_us() - t0; up_n++;
}
int r_tex_alive(const tex_t *t) { return t && t->id >= 0 && t->id < MAXTEX && T[t->id].used; }
static void drop(int s) { if (T[s].used) { C3D_TexDelete(&T[s].tex); free(T[s].src); T[s].used = 0; } }
void r_tex_free(tex_t *t) { if (r_tex_alive(t)) drop(t->id); t->id = -1; }
void r_reset(void) { C3D_FrameSync(); for (int i = 0; i < MAXTEX; i++) drop(i); }
int r_pal_load(const void *data, size_t size) {
    const uint8_t *d = data; uint16_t g;
    if (size < 520 || memcmp(d, "FPPL", 4)) return -1;
    memcpy(&g, d + 4, 2); if (g > 3) return -1;
    if (!memcmp(pals[g], d + 8, 512)) return 0;     /* same palette again: nothing to redo */
    memcpy(pals[g], d + 8, 512); palgen[g]++; return 0;
}
void r_begin(void) {
    uint64_t w0 = plat_time_us();
    C3D_FrameBegin(C3D_FRAME_SYNCDRAW);
    wait_us += plat_time_us() - w0;
    C2D_TargetClear(top, C2D_Color32(0, 0, 0, 255));
    C2D_SceneBegin(top);
}
void r_end(void) { C3D_FrameEnd(0); }
static u32 col(uint32_t c) { return C2D_Color32((c >> 16) & 255, (c >> 8) & 255, c & 255, c >> 24); }
static void blend(GPU_BLENDFACTOR s, GPU_BLENDFACTOR d) { C2D_Flush(); C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, s, d, s, d); }
static int additive;
void r_set_additive(int on) { if (on != additive) { additive = on; blend(GPU_SRC_ALPHA, on ? GPU_ONE : GPU_ONE_MINUS_SRC_ALPHA); } }
void r_set_invert(int on) { (void)on; }      /* TODO */
void r_set_letterbox(int on) { (void)on; }
static float sc = 1.f, xsc = 1.f;
void r_set_scale(float s) { sc = s; }
float r_get_scale(void) { return sc; }
void r_set_xscale(float s) { xsc = s; }
float r_get_xscale(void) { return xsc; }

static void quad(int s, int u, int v, int uw, int vh, C2D_DrawParams *p, int flip, uint32_t argb) {
    nquad++;
    upload(s);
    float tw = T[s].tex.width, th = T[s].tex.height;
    Tex3DS_SubTexture st = { uw, vh, u / tw, 1 - v / th, (u + uw) / tw, 1 - (v + vh) / th };
    if (flip) { float l = st.left; st.left = st.right; st.right = l; }
    C2D_ImageTint tint; C2D_PlainImageTint(&tint, col(argb), 1.0f);
    C2D_DrawImage((C2D_Image){ &T[s].tex, &st }, p, &tint);
}
void r_sprite(const tex_t *t, int u, int v, int uw, int vh, float x, float y, float w, float h, int flip, uint32_t argb) {
    if (t && !r_tex_alive(t)) { static int told; if (told++ < 8) plat_log("DRAW dead tex id %d\n", t->id); }
    if (!r_tex_alive(t) || w <= 0 || h <= 0 || x + OX >= 400 || x + w + OX <= 0 || y >= 240 || y + h <= 0) return;
    C2D_DrawParams p = { { x + OX, y, w, h }, { 0, 0 }, 0, 0 };
    quad(t->id, u, v, uw, vh, &p, flip, argb);
}
void r_sprite_rot(const tex_t *t, int u, int v, int uw, int vh, float px, float py, float hx, float hy, float angle, int flip, uint32_t argb) {
    if (!r_tex_alive(t)) return;
    if (flip) hx = uw - 1 - hx;
    C2D_DrawParams p = { { px + OX, py, uw * sc * xsc, vh * sc }, { hx * sc * xsc, hy * sc }, 0, -angle * 0.017453293f };
    quad(t->id, u, v, uw, vh, &p, flip, argb);
}
void r_rect(float x, float y, float w, float h, uint32_t argb) { C2D_DrawRectSolid(x + OX, y, 0, w, h, col(argb)); }
void r_tint(float x, float y, float w, float h, uint32_t rgb) {
    blend(GPU_ZERO, GPU_ONE_MINUS_SRC_COLOR);
    r_rect(x, y, w, h, rgb | 0xff000000u);
    blend(GPU_SRC_ALPHA, additive ? GPU_ONE : GPU_ONE_MINUS_SRC_ALPHA);
}
void r_fade(float a) { if (a > 0) r_rect(-OX, 0, 400, 240, (uint32_t)((a > 1 ? 1 : a) * 255) << 24); }

int main(void) {
    plat_init();
    r_init(); snd_init_fp();
    if (game_init() < 0) {
        con_on(); show_ring(); printf("DATA MISSING in " DIR3DS "\nSTART to exit\n"); fflush(stdout);
        while (aptMainLoop()) { hidScanInput(); if (hidKeysDown() & KEY_START) break; gspWaitForVBlank(); }
        plat_quit();
    }
    input_t in; uint64_t t = plat_time_us(), upd = 0, drw = 0; int frames = 0;
    while (aptMainLoop()) {
        plat_poll_input(&in);
        uint64_t a = plat_time_us();
        static uint64_t lastit;
        int ticks = (lastit && a - lastit > 24000) ? 2 : 1;     /* last frame took 2+ refreshes: catch the game up so it doesn't run in slow motion */
        lastit = a; nup += ticks;
        game_update(&in);
        if (ticks == 2) { input_t in2 = in; in2.pressed = in2.released = 0; game_update(&in2); }   /* a button press counts once */
        uint64_t b = plat_time_us();
        game_draw();
        uint64_t c = plat_time_us();
        upd += b - a; drw += c - b;
        if (++frames == 60) {
            double sec = (double)(c - t) / 1e6;
            con_on(); consoleClear();
            printf("fps %.1f game %.1f/60  linear free %lu KB\n", 60 / sec, nup / sec, (unsigned long)(linearSpaceFree() / 1024));
            printf("ms/frame: update %.1f draw %.1f (gpu wait %.1f)\n", upd / 60e3, drw / 60e3, wait_us / 60e3);
            printf("sprites/frame %lu  tex conversions/frame %.1f (%.1f ms)\n", (unsigned long)(nquad / 60), up_n / 60.0, up_us / 60e3);
            up_us = up_n = nup = 0;
            { static const char *nm[] = { "par", "plat", "player", "layers", "obj", "gimmick", "cam", "res", "draw" };
              for (int i = 0; i <= PS_DRAW; i++) { printf("%s %.1f%s", nm[i], prof_acc[i] / 60e3, i == 3 ? "\n" : "  "); }
              printf("\n");
              for (int i = 0; i < PS_N; i++) prof_acc[i] = prof_max[i] = 0; }
            show_ring(); fflush(stdout); con_off();
            t = c; frames = 0; upd = drw = wait_us = nquad = 0;
        }
    }
    plat_quit();
    return 0;
}
