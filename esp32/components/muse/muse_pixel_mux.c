/*
 * Runtime zero-reboot dual-avatar dispatcher for LCKFB SZPI ESP32-S3:
 *   skin 0 -> Classic Muse (upstream esp32/avatar/muse_pixel.c)
 *   skin 1 -> Cyber Black Cat (muse_pixel_cybercat.c)
 */

#include "muse_pixel.h"
#include "muse_settings.h"

/* Compile upstream Classic Muse renderer with prefixed public entry points. */
#define muse_pixel_accent          muse_pixel_classic_accent
#define muse_pixel_working_accent  muse_pixel_classic_working_accent
#define muse_pixel_render          muse_pixel_classic_render
#define muse_pixel_set_size        muse_pixel_classic_set_size
#define muse_pixel_scale           muse_pixel_classic_scale
#define muse_pixel_set_background  muse_pixel_classic_set_background
#include "../../avatar/muse_pixel.c"
#undef muse_pixel_accent
#undef muse_pixel_working_accent
#undef muse_pixel_render
#undef muse_pixel_set_size
#undef muse_pixel_scale
#undef muse_pixel_set_background

/* Cyber Black Cat renderer entry points (muse_pixel_cybercat.c). */
uint32_t muse_pixel_cat_accent(muse_mode_t mode);
uint32_t muse_pixel_cat_working_accent(void);
void muse_pixel_cat_render(const muse_pose_t *pose);
void muse_pixel_cat_set_size(int px);
void muse_pixel_cat_scale(uint16_t *dst, int stride_px, int x0, int x1, int y0, int y1);
void muse_pixel_cat_set_background(uint32_t rgb);

uint32_t muse_pixel_accent(muse_mode_t mode)
{
    return muse_settings_avatar_skin() ? muse_pixel_cat_accent(mode)
                                       : muse_pixel_classic_accent(mode);
}

uint32_t muse_pixel_working_accent(void)
{
    return muse_settings_avatar_skin() ? muse_pixel_cat_working_accent()
                                       : muse_pixel_classic_working_accent();
}

void muse_pixel_set_background(uint32_t rgb)
{
    muse_pixel_classic_set_background(rgb);
    muse_pixel_cat_set_background(rgb);
}

void muse_pixel_set_size(int px)
{
    muse_pixel_classic_set_size(px);
    muse_pixel_cat_set_size(px);
}

void muse_pixel_render(const muse_pose_t *pose)
{
    if (muse_settings_avatar_skin()) {
        muse_pixel_cat_render(pose);
    } else {
        muse_pixel_classic_render(pose);
    }
}

void muse_pixel_scale(uint16_t *dst, int stride_px, int x0, int x1, int y0, int y1)
{
    if (muse_settings_avatar_skin()) {
        muse_pixel_cat_scale(dst, stride_px, x0, x1, y0, y1);
    } else {
        muse_pixel_classic_scale(dst, stride_px, x0, x1, y0, y1);
    }
}
