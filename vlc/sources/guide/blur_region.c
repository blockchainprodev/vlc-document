/*****************************************************************************
 * blur_region.c : Region blur video filter for VLC 3.0.21
 *
 * Simple, thread-safe implementation that blurs user-defined rectangles.
 * Supports I420 (YUV420 planar). Box blur (kernel radius configurable).
 *
 * Note: This is a focused, practical module example. For production:
 *  - add format negotiation,
 *  - add chroma subsampling correctness for all formats,
 *  - optimize blur (integral image or separable kernel),
 *  - add CLI/UI bindings to add/remove regions.
 *****************************************************************************/

#include <vlc_common.h>
#include <vlc_plugin.h>
#include <vlc_filter.h>
#include <vlc_picture.h>
#include <vlc_codec.h>
#include <vlc_threads.h>
#include <stdlib.h>
#include <string.h>

/* Module descriptor */
static int  Create(filter_t *);
static void Destroy(filter_t *);
static picture_t *Filter(filter_t *, picture_t *);

vlc_module_begin()
    set_shortname("RegionBlur")
    set_description("Region Blur Video Filter")
    set_capability("video filter", 0)
    set_callbacks(Create, Destroy)
    add_integer("blur-radius", 4, "Blur radius", "Box blur radius in pixels", false)
    add_integer("blur-max-regions", 8, "Maximum blur regions", "Maximum number of blur regions to remember", false)
vlc_module_end()

/* Maximum number of regions allowed by default (can be overridden by config) */
#define DEFAULT_MAX_REGIONS 8
#define DEFAULT_BLUR_RADIUS 4

typedef struct blur_region_t {
    int x, y, w, h;   /* rectangle in luma coordinates */
    int radius;       /* box blur radius (in pixels) */
} blur_region_t;

typedef struct {
    vlc_mutex_t lock;
    blur_region_t *regions;
    int region_count;
    int max_regions;
    int default_radius;
} blur_sys_t;

/* Public-ish helpers (internal to module): add / clear */
static void blur_AddRegion(filter_t *f, blur_region_t r);
static void blur_ClearRegions(filter_t *f);

/* Low-level blurring helpers */
static void blur_plane_box_naive(uint8_t *plane, int pitch,
                                 int full_w, int full_h,
                                 int rx, int ry, int rw, int rh,
                                 int radius);

/* Implementation */

static int Create(filter_t *f)
{
    blur_sys_t *sys;

    /* allocate sys */
    sys = calloc(1, sizeof(*sys));
    if (!sys)
        return VLC_ENOMEM;

    vlc_mutex_init(&sys->lock);

    /* read config */
    sys->default_radius = var_InheritInteger(f, "blur-radius");
    if (sys->default_radius < 1)
        sys->default_radius = DEFAULT_BLUR_RADIUS;

    sys->max_regions = var_InheritInteger(f, "blur-max-regions");
    if (sys->max_regions < 1)
        sys->max_regions = DEFAULT_MAX_REGIONS;

    sys->regions = calloc(sys->max_regions, sizeof(blur_region_t));
    if (!sys->regions) {
        vlc_mutex_destroy(&sys->lock);
        free(sys);
        return VLC_ENOMEM;
    }
    sys->region_count = 0;

    f->p_sys = sys;
    f->pf_video_filter = Filter;

    msg_Dbg(f, "RegionBlur filter created (max_regions=%d, radius=%d)",
            sys->max_regions, sys->default_radius);

    return VLC_SUCCESS;
}

static void Destroy(filter_t *f)
{
    blur_sys_t *sys = f->p_sys;
    if (!sys) return;

    msg_Dbg(f, "Destroying RegionBlur filter");

    vlc_mutex_lock(&sys->lock);
    free(sys->regions);
    sys->regions = NULL;
    sys->region_count = 0;
    vlc_mutex_unlock(&sys->lock);

    vlc_mutex_destroy(&sys->lock);
    free(sys);
    f->p_sys = NULL;
}

/* Public helpers (callable by other modules or future UI) */

static void blur_AddRegion(filter_t *f, blur_region_t r)
{
    blur_sys_t *sys = f->p_sys;
    if (!sys) return;

    vlc_mutex_lock(&sys->lock);
    if (sys->region_count < sys->max_regions) {
        /* clamp non-negative sizes */
        if (r.w <= 0 || r.h <= 0) {
            vlc_mutex_unlock(&sys->lock);
            return;
        }
        if (r.radius <= 0) r.radius = sys->default_radius;
        sys->regions[sys->region_count++] = r;
        msg_Dbg(f, "Added blur region %d: x=%d y=%d w=%d h=%d r=%d",
                sys->region_count-1, r.x, r.y, r.w, r.h, r.radius);
    } else {
        msg_Warn(f, "Maximum blur regions reached (%d)", sys->max_regions);
    }
    vlc_mutex_unlock(&sys->lock);
}

static void blur_ClearRegions(filter_t *f)
{
    blur_sys_t *sys = f->p_sys;
    if (!sys) return;
    vlc_mutex_lock(&sys->lock);
    sys->region_count = 0;
    vlc_mutex_unlock(&sys->lock);
}

/* Filter: runs per-frame */
static picture_t *Filter(filter_t *f, picture_t *pic)
{
    blur_sys_t *sys = f->p_sys;
    if (!sys || !pic)
        return pic;

    /* Only operate on I420 (YUV420 planar). If other formats are used,
       you'd extend format negotiation in Create(). */
    if (f->fmt_in.video.i_chroma != VLC_CODEC_I420 &&
        f->fmt_in.video.i_chroma != VLC_CODEC_YV12)
    {
        /* Not supported: pass-through */
        return pic;
    }

    const int full_w = pic->p[0].i_visible_pitch ? pic->p[0].i_visible_pitch : pic->p[0].i_pitch;
    const int luma_w = pic->p[0].i_visible_width ? pic->p[0].i_visible_width : pic->p[0].i_lines;
    const int luma_h = pic->p[0].i_visible_height ? pic->p[0].i_visible_height : pic->p[0].i_lines;

    /* We'll read region list inside the lock but process while unlocked
       to reduce contention; make a local copy. */
    blur_region_t local_regions[32];
    int local_count = 0;
    if (sys->max_regions > (int)ARRAY_SIZE(local_regions))
        local_count = 0; /* fall back to locking per region if too large */

    vlc_mutex_lock(&sys->lock);
    if (sys->region_count <= (int)ARRAY_SIZE(local_regions)) {
        local_count = sys->region_count;
        for (int i = 0; i < local_count; ++i)
            local_regions[i] = sys->regions[i];
    } else {
        /* copy as many as the local buffer allows */
        local_count = ARRAY_SIZE(local_regions);
        for (int i = 0; i < local_count; ++i)
            local_regions[i] = sys->regions[i];
        msg_Warn(f, "Region list larger than temporary buffer; truncating copy");
    }
    vlc_mutex_unlock(&sys->lock);

    /* If no regions: fast path */
    if (local_count == 0)
        return pic;

    /* For each region, clamp to frame bounds and blur Y, U, V appropriately.
       I420 layout:
           p[0] : Y plane, pitch p[0].i_pitch, size luma_w x luma_h
           p[1] : U plane, pitch p[1].i_pitch, size (luma_w/2) x (luma_h/2)
           p[2] : V plane, pitch p[2].i_pitch, size (luma_w/2) x (luma_h/2)
    */

    for (int i = 0; i < local_count; ++i) {
        blur_region_t r = local_regions[i];

        /* clamp rectangle to frame */
        if (r.x < 0) { r.w += r.x; r.x = 0; }
        if (r.y < 0) { r.h += r.y; r.y = 0; }
        if (r.x + r.w > pic->p[0].i_visible_width)
            r.w = pic->p[0].i_visible_width - r.x;
        if (r.y + r.h > pic->p[0].i_visible_height)
            r.h = pic->p[0].i_visible_height - r.y;
        if (r.w <= 0 || r.h <= 0) continue;

        /* Luma (Y) */
        blur_plane_box_naive(pic->p[0].p_pixels,
                             pic->p[0].i_pitch,
                             pic->p[0].i_visible_width,
                             pic->p[0].i_visible_height,
                             r.x, r.y, r.w, r.h,
                             r.radius);

        /* Chroma: subsampled by 2 (I420). Compute corresponding coordinates */
        int cx = r.x / 2;
        int cy = r.y / 2;
        int cw = (r.w + 1) / 2;
        int ch = (r.h + 1) / 2;
        int chroma_radius = (r.radius + 1) / 2;
        if (chroma_radius < 1) chroma_radius = 1;

        blur_plane_box_naive(pic->p[1].p_pixels,
                             pic->p[1].i_pitch,
                             pic->p[1].i_visible_width,
                             pic->p[1].i_visible_height,
                             cx, cy, cw, ch, chroma_radius);

        blur_plane_box_naive(pic->p[2].p_pixels,
                             pic->p[2].i_pitch,
                             pic->p[2].i_visible_width,
                             pic->p[2].i_visible_height,
                             cx, cy, cw, ch, chroma_radius);
    }

    return pic;
}

/* Naive box blur on a rectangular sub-region (writes back into the plane).
   plane: pointer to start of plane
   pitch: bytes per line (i_pitch)
   full_w/full_h: full plane width/height (visible)
   rx,ry,rw,rh: rectangle to blur (in plane coordinates)
   radius: kernel radius (box kernel of size (2*radius+1)^2)
*/
static void blur_plane_box_naive(uint8_t *plane, int pitch,
                                 int full_w, int full_h,
                                 int rx, int ry, int rw, int rh,
                                 int radius)
{
    if (radius <= 0) return;

    /* Bound check (safety) */
    if (rx < 0) rx = 0;
    if (ry < 0) ry = 0;
    if (rx + rw > full_w) rw = full_w - rx;
    if (ry + rh > full_h) rh = full_h - ry;
    if (rw <= 0 || rh <= 0) return;

    const int ksize = 2*radius + 1;
    const int area = ksize * ksize;

    /* Temporary buffer to store blurred region (one byte per pixel) */
    uint8_t *tmp = malloc((size_t)rw * (size_t)rh);
    if (!tmp) return; /* out of memory -> skip blur */

    for (int yy = 0; yy < rh; ++yy) {
        for (int xx = 0; xx < rw; ++xx) {
            int sum = 0;
            int count = 0;

            int src_x0 = rx + xx - radius;
            int src_y0 = ry + yy - radius;
            int src_x1 = rx + xx + radius;
            int src_y1 = ry + yy + radius;

            if (src_x0 < 0) src_x0 = 0;
            if (src_y0 < 0) src_y0 = 0;
            if (src_x1 >= full_w) src_x1 = full_w - 1;
            if (src_y1 >= full_h) src_y1 = full_h - 1;

            for (int sy = src_y0; sy <= src_y1; ++sy) {
                uint8_t *line = plane + sy * pitch;
                for (int sx = src_x0; sx <= src_x1; ++sx) {
                    sum += line[sx];
                    ++count;
                }
            }

            tmp[yy * rw + xx] = (uint8_t)(sum / count);
        }
    }

    /* Write back tmp into plane */
    for (int yy = 0; yy < rh; ++yy) {
        uint8_t *dst_line = plane + (ry + yy) * pitch;
        memcpy(dst_line + rx, tmp + yy * rw, rw);
    }

    free(tmp);
}

/* End of file */
