/*
 * Custom 64x64 procedural pixel-art avatar: Cyber Black Cat (赛博小黑猫)
 * for LCKFB SZPI ESP32-S3 Muse Gadget.
 */

#include "muse_pixel.h"
#include "esp_attr.h"

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define W MUSE_PX_W
#define H MUSE_PX_H
#define TAU 6.2831853f

enum {
    C_BG = 0,
    C_SHADOW,
    C_OUT,       /* deep outline */
    C_FUR_D,     /* obsidian shadow */
    C_FUR_M,     /* obsidian mid */
    C_FUR_L,     /* obsidian highlight */
    C_FUR_H,     /* specular sheen */
    C_RIM,       /* mode-tinted cyber rim */
    C_EAR_IN,    /* neon inner ear */
    C_EYE_G0,    /* bright neon eye core */
    C_EYE_G1,    /* neon eye mid */
    C_EYE_G2,    /* neon eye deep */
    C_PUPIL,     /* vertical cat slit */
    C_SHINE,     /* white catchlight */
    C_NOSE,      /* cute pink nose */
    C_MOUTH,     /* dark mouth interior */
    C_TONGUE,    /* pink tongue */
    C_BLUSH,     /* cheek blush */
    C_WHISKER,   /* silver-cyan whiskers */
    C_COLLAR,    /* cyber collar band */
    C_GEM,       /* collar glowing core */
    C_HEART,     /* happy pet heart */
    C_SPK0,      /* bright sparkle / aura */
    C_SPK1,      /* dim sparkle / aura */
    C_COUNT,
};

typedef struct {
    uint32_t g0;   /* brightest neon */
    uint32_t g1;   /* mid neon */
    uint32_t g2;   /* deep neon */
    uint32_t acc;  /* UI accent */
} neon_scheme_t;

static const neon_scheme_t SCHEMES[MUSE_MODE_COUNT] = {
    [MUSE_MODE_BOOT]      = { 0xe8f4ff, 0x7cc4ff, 0x3b6dff, 0x80c8ff },
    [MUSE_MODE_IDLE]      = { 0xe0ffff, 0x38f2ff, 0x1680c8, 0x38f2ff }, /* cyber cyan */
    [MUSE_MODE_LISTENING] = { 0xdcffff, 0x00e5ff, 0x0078d4, 0x00e5ff }, /* bright electric cyan */
    [MUSE_MODE_THINKING]  = { 0xffdcff, 0xe066ff, 0x7b2cbf, 0xe066ff }, /* neon violet */
    [MUSE_MODE_SPEAKING]  = { 0xd8fff0, 0x34f5a8, 0x12946a, 0x34f5a8 }, /* neon mint */
    [MUSE_MODE_ERROR]     = { 0xffd6d6, 0xff4d6d, 0xa4133c, 0xff4d6d }, /* neon crimson */
    [MUSE_MODE_OFF]       = { 0xc8c4ff, 0x7a70c8, 0x3d3580, 0x7a70c8 }, /* sleepy lavender */
};

static const neon_scheme_t WORKING_SCHEME = {
    0xfff3d6, 0xffb703, 0xc85a17, 0xffb703
};

static uint32_t s_background = 0x000000;
EXT_RAM_BSS_ATTR static uint8_t s_fb[W * H];
static uint16_t s_pal[C_COUNT];
static uint16_t s_pal_dim[C_COUNT];

/* Smoothly blended live neon RGB */
static float s_cur[3][3];
static bool s_cur_init;

/* Blink & gaze state */
static float s_last_t;
static float s_blink_timer = 2.4f;
static float s_blink_pos = 1.0f; /* >=1: not blinking */
static float s_gaze_x;
static float s_gaze_target;
static float s_gaze_timer = 1.8f;

/* Scaling map (same fast contract as default muse_pixel.c) */
#define MAP_MAX 480
EXT_RAM_BSS_ATTR static uint8_t s_map[MAP_MAX];
static int s_size;

static inline float clampf(float v, float lo, float hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

static inline int iround(float v)
{
    return (int)(v >= 0 ? v + 0.5f : v - 0.5f);
}

static inline uint16_t rgb565(int r, int g, int b)
{
    r = r < 0 ? 0 : (r > 255 ? 255 : r);
    g = g < 0 ? 0 : (g > 255 ? 255 : g);
    b = b < 0 ? 0 : (b > 255 ? 255 : b);
    return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}

static inline uint16_t hex565(uint32_t c)
{
    return rgb565((c >> 16) & 0xFF, (c >> 8) & 0xFF, c & 0xFF);
}

static inline uint16_t dim565(uint32_t c)
{
    int r = (((c >> 16) & 0xFF) * 224) >> 8;
    int g = (((c >> 8) & 0xFF) * 224) >> 8;
    int b = ((c & 0xFF) * 224) >> 8;
    return rgb565(r, g, b);
}

static void set_pal_hex(int idx, uint32_t c)
{
    s_pal[idx] = hex565(c);
    s_pal_dim[idx] = dim565(c);
}

static uint32_t mix_hex(uint32_t a, uint32_t b, float f)
{
    int ar = (a >> 16) & 0xFF, ag = (a >> 8) & 0xFF, ab = a & 0xFF;
    int br = (b >> 16) & 0xFF, bg = (b >> 8) & 0xFF, bb = b & 0xFF;
    int r = iround(ar + (br - ar) * f);
    int g = iround(ag + (bg - ag) * f);
    int bl = iround(ab + (bb - ab) * f);
    return (uint32_t)((r << 16) | (g << 8) | bl);
}

static void px(int x, int y, uint8_t c)
{
    if ((unsigned)x < W && (unsigned)y < H) {
        s_fb[y * W + x] = c;
    }
}

static void fill_ellipse(float cx, float cy, float rx, float ry, uint8_t c)
{
    int x0 = iround(cx - rx - 1), x1 = iround(cx + rx + 1);
    int y0 = iround(cy - ry - 1), y1 = iround(cy + ry + 1);
    float inv_rx2 = 1.0f / (rx * rx);
    float inv_ry2 = 1.0f / (ry * ry);
    for (int y = y0; y <= y1; y++) {
        float dy = (y + 0.5f) - cy;
        float dy2 = dy * dy * inv_ry2;
        if (dy2 > 1.0f) continue;
        for (int x = x0; x <= x1; x++) {
            float dx = (x + 0.5f) - cx;
            if (dx * dx * inv_rx2 + dy2 <= 1.0f) {
                px(x, y, c);
            }
        }
    }
}

static void fill_tri(float x0, float y0, float x1, float y1, float x2, float y2, uint8_t c)
{
    int minx = iround(fminf(x0, fminf(x1, x2))) - 1;
    int maxx = iround(fmaxf(x0, fmaxf(x1, x2))) + 1;
    int miny = iround(fminf(y0, fminf(y1, y2))) - 1;
    int maxy = iround(fmaxf(y0, fmaxf(y1, y2))) + 1;
    float area = (x1 - x0) * (y2 - y0) - (y1 - y0) * (x2 - x0);
    if (fabsf(area) < 1e-4f) return;
    float sgn = area > 0 ? 1.0f : -1.0f;
    for (int y = miny; y <= maxy; y++) {
        float py = y + 0.5f;
        for (int x = minx; x <= maxx; x++) {
            float pxv = x + 0.5f;
            float e0 = ((x1 - x0) * (py - y0) - (y1 - y0) * (pxv - x0)) * sgn;
            float e1 = ((x2 - x1) * (py - y1) - (y2 - y1) * (pxv - x1)) * sgn;
            float e2 = ((x0 - x2) * (py - y2) - (y0 - y2) * (pxv - x2)) * sgn;
            if (e0 >= 0 && e1 >= 0 && e2 >= 0) {
                px(x, y, c);
            }
        }
    }
}

static void draw_line(int x0, int y0, int x1, int y1, uint8_t c)
{
    int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
    int dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    for (;;) {
        px(x0, y0, c);
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

static void draw_heart(int cx, int cy, uint8_t c)
{
    px(cx - 1, cy - 1, c); px(cx + 1, cy - 1, c);
    px(cx - 2, cy, c);     px(cx - 1, cy, c); px(cx, cy, c); px(cx + 1, cy, c); px(cx + 2, cy, c);
    px(cx - 1, cy + 1, c); px(cx, cy + 1, c); px(cx + 1, cy + 1, c);
    px(cx, cy + 2, c);
}

static void draw_sparkle(int cx, int cy, bool big, uint8_t c0, uint8_t c1)
{
    px(cx, cy, c0);
    if (big) {
        px(cx - 1, cy, c1); px(cx + 1, cy, c1);
        px(cx, cy - 1, c1); px(cx, cy + 1, c1);
    }
}

static void draw_z(int x, int y, uint8_t c)
{
    px(x, y, c);     px(x + 1, y, c);     px(x + 2, y, c);
    px(x + 1, y + 1, c);
    px(x, y + 2, c); px(x + 1, y + 2, c); px(x + 2, y + 2, c);
}

static void update_palette(const muse_pose_t *p, float dt)
{
    muse_mode_t m = p->mode < MUSE_MODE_COUNT ? p->mode : MUSE_MODE_IDLE;
    const neon_scheme_t *sc = (m == MUSE_MODE_THINKING && p->working > 0.5f)
                                  ? &WORKING_SCHEME
                                  : &SCHEMES[m];
    uint32_t targets[3] = { sc->g0, sc->g1, sc->g2 };
    float alpha = s_cur_init ? clampf(dt * 8.0f, 0.0f, 1.0f) : 1.0f;
    s_cur_init = true;
    uint32_t live[3];
    for (int i = 0; i < 3; i++) {
        float tr = (float)((targets[i] >> 16) & 0xFF);
        float tg = (float)((targets[i] >> 8) & 0xFF);
        float tb = (float)(targets[i] & 0xFF);
        s_cur[i][0] += (tr - s_cur[i][0]) * alpha;
        s_cur[i][1] += (tg - s_cur[i][1]) * alpha;
        s_cur[i][2] += (tb - s_cur[i][2]) * alpha;
        live[i] = (uint32_t)((iround(s_cur[i][0]) << 16) |
                             (iround(s_cur[i][1]) << 8) |
                             iround(s_cur[i][2]));
    }

    set_pal_hex(C_BG, s_background);
    set_pal_hex(C_SHADOW, mix_hex(s_background, 0x080614, 0.7f));
    set_pal_hex(C_OUT, 0x090812);
    set_pal_hex(C_FUR_D, 0x161426);
    set_pal_hex(C_FUR_M, 0x24213b);
    set_pal_hex(C_FUR_L, 0x353154);
    set_pal_hex(C_FUR_H, 0x4f4a78);
    set_pal_hex(C_RIM, mix_hex(0x353154, live[1], 0.55f));
    set_pal_hex(C_EAR_IN, mix_hex(0x281838, live[1], 0.65f));
    set_pal_hex(C_EYE_G0, live[0]);
    set_pal_hex(C_EYE_G1, live[1]);
    set_pal_hex(C_EYE_G2, live[2]);
    set_pal_hex(C_PUPIL, 0x0b0a14);
    set_pal_hex(C_SHINE, 0xffffff);
    set_pal_hex(C_NOSE, 0xff7aa8);
    set_pal_hex(C_MOUTH, 0x180a18);
    set_pal_hex(C_TONGUE, 0xff5d8f);
    set_pal_hex(C_BLUSH, 0xff6b9d);
    set_pal_hex(C_WHISKER, mix_hex(0x8892b0, live[0], 0.35f));
    set_pal_hex(C_COLLAR, mix_hex(0x221b38, live[2], 0.60f));
    set_pal_hex(C_GEM, live[0]);
    set_pal_hex(C_HEART, 0xff4f8b);
    set_pal_hex(C_SPK0, live[0]);
    set_pal_hex(C_SPK1, live[1]);
}

/* Draw one glowing cyber cat eye at (ex, ey). */
static void draw_cat_eye(int ex, int ey, float open, int style, int gx, int gy)
{
    /* style: 0=normal, 1=happy (^ ^), 2=wide, 3=X (error), 4=sleep (u u) */
    if (style == 1) {
        /* Cute happy curved ^ eye */
        px(ex - 3, ey + 1, C_EYE_G1);
        px(ex - 2, ey,     C_EYE_G0);
        px(ex - 1, ey - 1, C_EYE_G0);
        px(ex,     ey - 1, C_EYE_G0);
        px(ex + 1, ey - 1, C_EYE_G0);
        px(ex + 2, ey,     C_EYE_G0);
        px(ex + 3, ey + 1, C_EYE_G1);
        return;
    }
    if (style == 3) {
        /* Error X eye */
        for (int d = -2; d <= 2; d++) {
            px(ex + d, ey + d, C_EYE_G0);
            px(ex + d, ey - d, C_EYE_G0);
        }
        return;
    }
    if (style == 4 || open < 0.18f) {
        /* Closed / sleeping gentle curve */
        px(ex - 3, ey,     C_EYE_G2);
        px(ex - 2, ey + 1, C_EYE_G1);
        px(ex - 1, ey + 1, C_EYE_G1);
        px(ex,     ey + 1, C_EYE_G1);
        px(ex + 1, ey + 1, C_EYE_G1);
        px(ex + 2, ey + 1, C_EYE_G1);
        px(ex + 3, ey,     C_EYE_G2);
        return;
    }

    int half_h = style == 2 ? 3 : 2;
    if (open < 0.6f) half_h = 1;
    int half_w = 3;

    for (int dy = -half_h; dy <= half_h; dy++) {
        for (int dx = -half_w; dx <= half_w; dx++) {
            /* Round off corners */
            if (abs(dx) == half_w && abs(dy) == half_h) continue;
            uint8_t col = (dy == -half_h) ? C_EYE_G0 : (dy == half_h ? C_EYE_G2 : C_EYE_G1);
            px(ex + dx, ey + dy, col);
        }
    }
    /* Vertical cat slit pupil */
    int px_c = ex + gx;
    int py_c = ey + gy;
    int slit_h = half_h >= 2 ? half_h - 1 : 0;
    for (int dy = -slit_h; dy <= slit_h; dy++) {
        px(px_c, py_c + dy, C_PUPIL);
        if (style == 2) {
            px(px_c + (gx >= 0 ? -1 : 1), py_c + dy, C_PUPIL);
        }
    }
    /* Crisp catchlight */
    px(ex - 1, ey - half_h + (half_h >= 2 ? 1 : 0), C_SHINE);
    if (half_h >= 2) {
        px(ex + 2, ey + 1, C_EYE_G0);
    }
}

/* Add a crisp 1px dark outline around non-background silhouette pixels. */
static void add_outline(void)
{
    EXT_RAM_BSS_ATTR static uint8_t mask[W * H];
    for (int i = 0; i < W * H; i++) {
        uint8_t c = s_fb[i];
        mask[i] = (c == C_FUR_D || c == C_FUR_M || c == C_FUR_L || c == C_FUR_H ||
                   c == C_RIM || c == C_EAR_IN || c == C_COLLAR || c == C_GEM) ? 1 : 0;
    }
    for (int y = 1; y < H - 1; y++) {
        for (int x = 1; x < W - 1; x++) {
            if (mask[y * W + x]) continue;
            if (s_fb[y * W + x] != C_BG && s_fb[y * W + x] != C_SHADOW) continue;
            if (mask[(y - 1) * W + x] || mask[(y + 1) * W + x] ||
                mask[y * W + (x - 1)] || mask[y * W + (x + 1)]) {
                s_fb[y * W + x] = C_OUT;
            }
        }
    }
}

uint32_t muse_pixel_cat_accent(muse_mode_t mode)
{
    return SCHEMES[mode < MUSE_MODE_COUNT ? mode : MUSE_MODE_IDLE].acc;
}

uint32_t muse_pixel_cat_working_accent(void)
{
    return WORKING_SCHEME.acc;
}

void muse_pixel_cat_set_background(uint32_t rgb)
{
    s_background = rgb & 0xFFFFFF;
}

void muse_pixel_cat_render(const muse_pose_t *p)
{
    float t = p->t;
    float dt = t - s_last_t;
    if (dt < 0.0f || dt > 0.25f) dt = 0.033f;
    s_last_t = t;

    update_palette(p, dt);
    memset(s_fb, C_BG, sizeof(s_fb));

    muse_mode_t mode = p->mode < MUSE_MODE_COUNT ? p->mode : MUSE_MODE_IDLE;
    float level = clampf(p->level, 0.0f, 1.0f);
    float happy = clampf(p->happy, 0.0f, 1.0f);
    bool working = (mode == MUSE_MODE_THINKING && p->working > 0.5f);

    /* Update blink & subtle gaze */
    s_blink_timer -= dt;
    if (s_blink_timer <= 0.0f) {
        s_blink_pos = 0.0f;
        s_blink_timer = 2.6f + 1.8f * (0.5f + 0.5f * sinf(t * 1.7f));
    }
    if (s_blink_pos < 1.0f) {
        s_blink_pos += dt * 5.5f;
    }
    float blink_open = 1.0f;
    if (s_blink_pos < 1.0f) {
        blink_open = fabsf(s_blink_pos * 2.0f - 1.0f);
    }

    s_gaze_timer -= dt;
    if (s_gaze_timer <= 0.0f) {
        float r = sinf(t * 3.1f) * cosf(t * 1.9f);
        s_gaze_target = (r > 0.35f) ? 1.0f : (r < -0.35f ? -1.0f : 0.0f);
        s_gaze_timer = 1.6f + 1.4f * fabsf(sinf(t * 0.9f));
    }
    s_gaze_x += (s_gaze_target - s_gaze_x) * clampf(dt * 6.0f, 0.0f, 1.0f);

    /* Breathing bob + bounce on speaking/happy */
    float bob = sinf(t * 2.2f) * 1.1f;
    if (mode == MUSE_MODE_SPEAKING) {
        bob += sinf(t * 10.0f) * (0.4f + level * 1.6f);
    } else if (happy > 0.1f) {
        bob -= fabsf(sinf(t * 7.5f)) * happy * 2.4f;
    } else if (mode == MUSE_MODE_OFF) {
        bob = 2.0f + sinf(t * 1.2f) * 0.6f;
    }

    float cx = 32.0f;
    float cy = 28.5f + bob;

    /* 1. Ground shadow */
    fill_ellipse(cx, 56.5f, 15.0f - bob * 0.4f, 2.5f, C_SHADOW);

    /* 2. Animated cyber tail (right side) */
    float tail_sway = sinf(t * (mode == MUSE_MODE_LISTENING ? 5.0f : 2.6f)) * 2.8f;
    float tx0 = cx + 11.0f, ty0 = 51.0f + bob * 0.4f;
    float tx1 = cx + 19.0f + tail_sway * 0.5f, ty1 = 46.0f + bob * 0.3f;
    float tx2 = cx + 21.0f + tail_sway, ty2 = 38.0f + bob * 0.2f;
    for (int i = 0; i <= 14; i++) {
        float u = (float)i / 14.0f;
        float inv = 1.0f - u;
        float tx = inv * inv * tx0 + 2 * inv * u * tx1 + u * u * tx2;
        float ty = inv * inv * ty0 + 2 * inv * u * ty1 + u * u * ty2;
        uint8_t tc = (i >= 11) ? C_EYE_G1 : (i >= 9 ? C_RIM : C_FUR_M);
        fill_ellipse(tx, ty, 2.1f, 2.1f, tc);
    }
    px(iround(tx2), iround(ty2), C_EYE_G0);

    /* 3. Sitting body */
    fill_ellipse(cx, 48.0f + bob * 0.5f, 13.5f, 8.5f, C_FUR_D);
    fill_ellipse(cx - 1.0f, 46.8f + bob * 0.5f, 11.2f, 6.8f, C_FUR_M);
    fill_ellipse(cx - 2.5f, 45.5f + bob * 0.5f, 6.5f, 3.8f, C_FUR_L);

    /* Cute little front paws */
    fill_ellipse(cx - 5.5f, 54.0f + bob * 0.4f, 3.2f, 2.2f, C_FUR_L);
    fill_ellipse(cx + 5.5f, 54.0f + bob * 0.4f, 3.2f, 2.2f, C_FUR_L);

    /* 4. Pointy cat ears (perk up in LISTENING, occasional twitch in IDLE) */
    float ear_lift = (mode == MUSE_MODE_LISTENING) ? 2.2f : (level * 1.4f);
    float l_twitch = (fmodf(t, 5.7f) < 0.18f) ? 1.8f : 0.0f;
    float r_twitch = (fmodf(t + 2.5f, 6.3f) < 0.18f) ? 1.8f : 0.0f;

    /* Left ear */
    fill_tri(cx - 15.5f, cy - 6.0f,
             cx - 14.0f - l_twitch, cy - 19.5f - ear_lift,
             cx - 5.0f, cy - 12.0f, C_FUR_M);
    fill_tri(cx - 13.5f, cy - 7.5f,
             cx - 13.0f - l_twitch * 0.8f, cy - 16.5f - ear_lift * 0.8f,
             cx - 7.2f, cy - 11.2f, C_EAR_IN);
    px(iround(cx - 13.0f - l_twitch * 0.8f), iround(cy - 15.5f - ear_lift * 0.8f), C_EYE_G0);

    /* Right ear */
    fill_tri(cx + 15.5f, cy - 6.0f,
             cx + 14.0f + r_twitch, cy - 19.5f - ear_lift,
             cx + 5.0f, cy - 12.0f, C_FUR_M);
    fill_tri(cx + 13.5f, cy - 7.5f,
             cx + 13.0f + r_twitch * 0.8f, cy - 16.5f - ear_lift * 0.8f,
             cx + 7.2f, cy - 11.2f, C_EAR_IN);
    px(iround(cx + 13.0f + r_twitch * 0.8f), iround(cy - 15.5f - ear_lift * 0.8f), C_EYE_G0);

    /* 5. Plump round cat head with 3D shading + cyber neon top rim */
    fill_ellipse(cx, cy, 17.5f, 14.2f, C_RIM);
    fill_ellipse(cx, cy + 1.0f, 16.8f, 13.4f, C_FUR_D);
    fill_ellipse(cx - 0.5f, cy + 0.2f, 15.5f, 12.2f, C_FUR_M);
    fill_ellipse(cx - 2.0f, cy - 2.0f, 11.5f, 8.2f, C_FUR_L);
    fill_ellipse(cx - 4.0f, cy - 5.5f, 5.5f, 2.8f, C_FUR_H);

    /* Forehead cyber-stripe marks */
    int fy = iround(cy - 9.5f);
    px(iround(cx), fy, C_EYE_G1);
    px(iround(cx), fy + 1, C_EYE_G0);
    px(iround(cx - 3), fy + 1, C_RIM);
    px(iround(cx + 3), fy + 1, C_RIM);

    /* 6. Cyber collar + glowing core gem */
    int col_y = iround(cy + 13.0f);
    for (int dx = -9; dx <= 9; dx++) {
        int dy = (abs(dx) > 6) ? -1 : 0;
        px(iround(cx) + dx, col_y + dy, C_COLLAR);
        px(iround(cx) + dx, col_y + dy + 1, C_COLLAR);
    }
    /* Glowing bell/gem */
    int gx_c = iround(cx), gy_c = col_y + 1;
    px(gx_c - 1, gy_c, C_EYE_G1); px(gx_c, gy_c, C_GEM);     px(gx_c + 1, gy_c, C_EYE_G1);
    px(gx_c - 1, gy_c + 1, C_EYE_G2); px(gx_c, gy_c + 1, C_EYE_G0); px(gx_c + 1, gy_c + 1, C_EYE_G2);

    /* 7. Crisp 1px outline around body/head/ears */
    add_outline();

    /* 8. Expressive neon cat eyes */
    int eye_y = iround(cy + 0.5f);
    int eye_dx = 7;
    int eye_style = 0;
    float eye_open = blink_open;
    int gx = iround(s_gaze_x);
    int gy = 0;

    if (mode == MUSE_MODE_LISTENING) {
        eye_style = 2; /* wide attentive */
        gx = 0;
    } else if (mode == MUSE_MODE_THINKING) {
        gx = 1;
        gy = -1;
    } else if (mode == MUSE_MODE_ERROR) {
        eye_style = 3;
    } else if (mode == MUSE_MODE_OFF) {
        eye_style = 4;
    } else if (mode == MUSE_MODE_SPEAKING && level > 0.55f) {
        eye_style = 2;
    }
    if (happy > 0.2f && mode != MUSE_MODE_ERROR) {
        eye_style = 1;
    }

    draw_cat_eye(iround(cx) - eye_dx, eye_y, eye_open, eye_style, gx, gy);
    draw_cat_eye(iround(cx) + eye_dx, eye_y, eye_open, eye_style, gx, gy);

    /* 9. Cheek blush (always soft, brighter when happy or speaking) */
    int bl_y = eye_y + 4;
    if (happy > 0.15f || mode == MUSE_MODE_SPEAKING || mode == MUSE_MODE_IDLE) {
        px(iround(cx) - 11, bl_y, C_BLUSH);
        px(iround(cx) - 10, bl_y, C_BLUSH);
        px(iround(cx) + 10, bl_y, C_BLUSH);
        px(iround(cx) + 11, bl_y, C_BLUSH);
        if (happy > 0.2f) {
            px(iround(cx) - 12, bl_y, C_BLUSH);
            px(iround(cx) + 12, bl_y, C_BLUSH);
        }
    }

    /* 10. Cute pink nose + audio-reactive cat mouth */
    int nx = iround(cx), ny = eye_y + 4;
    px(nx - 1, ny, C_NOSE); px(nx, ny, C_NOSE); px(nx + 1, ny, C_NOSE);
    px(nx, ny + 1, C_NOSE);

    int my = ny + 2;
    if (mode == MUSE_MODE_SPEAKING && level > 0.08f) {
        /* Open mouth synced to audio level */
        int mh = level > 0.45f ? 3 : 2;
        int mw = level > 0.35f ? 3 : 2;
        for (int dy = 0; dy <= mh; dy++) {
            for (int dx = -mw; dx <= mw; dx++) {
                if (abs(dx) == mw && (dy == 0 || dy == mh)) continue;
                px(nx + dx, my + dy, (dy >= mh - 1 && abs(dx) <= 1) ? C_TONGUE : C_MOUTH);
            }
        }
    } else if (happy > 0.2f) {
        /* Big happy cat grin :3 */
        px(nx - 3, my,     C_WHISKER);
        px(nx - 2, my + 1, C_WHISKER);
        px(nx - 1, my + 1, C_WHISKER);
        px(nx,     my,     C_WHISKER);
        px(nx + 1, my + 1, C_WHISKER);
        px(nx + 2, my + 1, C_WHISKER);
        px(nx + 3, my,     C_WHISKER);
        px(nx,     my + 2, C_TONGUE);
    } else if (mode == MUSE_MODE_ERROR) {
        /* Wavy concerned mouth */
        px(nx - 2, my + 1, C_WHISKER);
        px(nx - 1, my,     C_WHISKER);
        px(nx,     my + 1, C_WHISKER);
        px(nx + 1, my,     C_WHISKER);
        px(nx + 2, my + 1, C_WHISKER);
    } else {
        /* Classic cute cat 'w' mouth */
        px(nx - 2, my,     C_WHISKER);
        px(nx - 1, my + 1, C_WHISKER);
        px(nx,     my,     C_WHISKER);
        px(nx + 1, my + 1, C_WHISKER);
        px(nx + 2, my,     C_WHISKER);
    }

    /* 11. Whiskers (left & right) */
    int wy = eye_y + 3;
    draw_line(iround(cx) - 14, wy,     iround(cx) - 20, wy - 1, C_WHISKER);
    draw_line(iround(cx) - 14, wy + 2, iround(cx) - 20, wy + 3, C_WHISKER);
    draw_line(iround(cx) + 14, wy,     iround(cx) + 20, wy - 1, C_WHISKER);
    draw_line(iround(cx) + 14, wy + 2, iround(cx) + 20, wy + 3, C_WHISKER);

    /* 12. Mode-specific cyber HUD effects */
    if (mode == MUSE_MODE_LISTENING || mode == MUSE_MODE_SPEAKING) {
        /* Pulsing side sound bars */
        int bars = 1 + iround(level * 4.0f);
        for (int b = 0; b < 3; b++) {
            float phase = sinf(t * 8.0f + b * 1.1f);
            int h = 1 + (b < bars ? (int)(1.5f + fabsf(phase) * (1.0f + level * 4.0f)) : 0);
            int lx = 6 + b * 2;
            int rx = W - 7 - b * 2;
            for (int dy = -h; dy <= h; dy++) {
                uint8_t sc = (abs(dy) <= 1) ? C_SPK0 : C_SPK1;
                px(lx, iround(cy) + dy, sc);
                px(rx, iround(cy) + dy, sc);
            }
        }
    } else if (mode == MUSE_MODE_THINKING) {
        /* Orbiting neon thought dots above head */
        for (int i = 0; i < 3; i++) {
            float ang = t * (working ? 4.8f : 3.0f) + i * (TAU / 3.0f);
            int dx = iround(cx + 15.0f + cosf(ang) * 4.5f);
            int dy = iround(cy - 17.0f + sinf(ang) * 2.5f);
            draw_sparkle(dx, dy, i == 0, C_SPK0, C_SPK1);
        }
    } else if (mode == MUSE_MODE_OFF) {
        /* Floating sleepy Zzz */
        float zphase = fmodf(t * 0.7f, 1.0f);
        draw_z(iround(cx + 14 + zphase * 5), iround(cy - 14 - zphase * 6), C_SPK0);
        float zphase2 = fmodf(t * 0.7f + 0.5f, 1.0f);
        draw_z(iround(cx + 18 + zphase2 * 4), iround(cy - 10 - zphase2 * 5), C_SPK1);
    } else if (mode == MUSE_MODE_IDLE || mode == MUSE_MODE_BOOT) {
        /* Gentle floating cyber sparkles */
        float s1 = sinf(t * 2.1f);
        float s2 = cosf(t * 1.7f);
        draw_sparkle(10, iround(14 + s1 * 2.5f), s1 > 0.2f, C_SPK0, C_SPK1);
        draw_sparkle(53, iround(17 + s2 * 2.5f), s2 > 0.2f, C_SPK0, C_SPK1);
    }

    if (happy > 0.1f) {
        float h1 = fmodf(t * 1.2f, 1.0f);
        draw_heart(iround(cx - 12), iround(cy - 15 - h1 * 7.0f), C_HEART);
        draw_heart(iround(cx + 12), iround(cy - 17 - fmodf(t * 1.2f + 0.5f, 1.0f) * 6.0f), C_HEART);
    }
}

void muse_pixel_cat_set_size(int px_size)
{
    s_size = px_size < MAP_MAX ? px_size : MAP_MAX;
    bool grid = s_size >= 3 * W;
    for (int i = 0; i < s_size; i++) {
        int cell = i * W / s_size;
        bool edge = grid && (i + 1) * W / s_size != cell;
        s_map[i] = (uint8_t)(cell | (edge ? 0x80 : 0));
    }
}

void muse_pixel_cat_scale(uint16_t *dst, int stride_px, int x0, int x1, int y0, int y1)
{
    int n = x1 - x0 + 1;
    const uint8_t *xmap = &s_map[x0];
    const uint16_t *prev = NULL;
    uint8_t prev_m = 0;
    for (int y = y0; y <= y1; y++, dst += stride_px) {
        uint8_t m = s_map[y];
        if (prev && m == prev_m) {
            memcpy(dst, prev, (size_t)n * sizeof(uint16_t));
            continue;
        }
        const uint8_t *row = &s_fb[(m & 0x7f) * W];
        if (m & 0x80) {
            for (int i = 0; i < n; i++) {
                dst[i] = s_pal_dim[row[xmap[i] & 0x7f]];
            }
        } else {
            for (int i = 0; i < n; i++) {
                uint8_t xm = xmap[i];
                dst[i] = (xm & 0x80) ? s_pal_dim[row[xm & 0x7f]] : s_pal[row[xm]];
            }
        }
        prev = dst;
        prev_m = m;
    }
}
