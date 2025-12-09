/*****************************************************************************
 * blur_region.c : Region blur video filter for VLC 3.0.21
 *
 * Fast, thread-safe implementation:
 *  - Integral-image (SAT) box blur (fast for large radii)
 *  - Optional separable Gaussian blur (high quality for small radii)
 *  - Mode selectable via 'blur-mode' ("box" or "gaussian")
 *  - I420 / YV12 planar support only (YUV420)
 *
 * Notes:
 *  - For best performance, building the SAT once per frame is done here.
 *  - For production you may add format negotiation, RGB support, and UI bindings.
 *****************************************************************************/

#include <vlc_common.h>
#include <vlc_plugin.h>
#include <vlc_filter.h>
#include <vlc_picture.h>
#include <vlc_codec.h>
#include <vlc_threads.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

/* Module descriptor */
static int  Create(filter_t *);
static void Destroy(filter_t *);
static picture_t *Filter(filter_t *, picture_t *);

vlc_module_begin()
    set_shortname("RegionBlur")
    set_description("Region Blur Video Filter (box or gaussian)")
    set_capability("video filter", 0)
    set_callbacks(Create, Destroy)
    add_string("blur-mode", "box", "Blur mode", "box or gaussian", false)
    add_integer("blur-radius", 4, "Blur radius", "Box blur radius in pixels (or gaussian radius)", false)
    add_integer("blur-max-regions", 8, "Maximum blur regions", "Maximum number of blur regions to remember", false)
vlc_module_end()

#define DEFAULT_MAX_REGIONS 8
#define DEFAULT_BLUR_RADIUS 4

typedef struct blur_region_t {
    int x, y, w, h;   /* rectangle in luma coordinates */
    int radius;       /* radius in pixels */
} blur_region_t;

typedef struct {
    vlc_mutex_t lock;

    blur_region_t *regions;
    int region_count;
    int max_regions;
    int default_radius;

    /* Per-frame scratch buffers (allocated and freed inside Filter per frame)
       but we keep pointers in sys to allow easier future reuse. */
    uint32_t *sat; /* summed-area table (width+1)*(height+1) */
    int sat_w, sat_h;

    uint8_t *tmp_region_buf; /* temporary buffer for region result */
    size_t tmp_region_buf_size;

    char mode_buf[16]; /* store blur-mode value */
} blur_sys_t;

/* helpers to add/clear regions (callable from other modules/UI when plumbing added) */
static void blur_AddRegion(filter_t *f, blur_region_t r);
static void blur_ClearRegions(filter_t *f);

/* SAT / integral image helpers (build once per plane per frame) */
static uint32_t *build_sat(const uint8_t *plane, int pitch, int w, int h);
static void free_sat(uint32_t *sat);

/* Box blur using SAT (reads sat and writes into tmp buffer) */
static int integral_box_blur_region_from_sat(const uint32_t *sat, int sat_w,
                                             uint8_t *out_buf, int out_stride,
                                             int full_w, int full_h,
                                             int rx, int ry, int rw, int rh,
                                             int radius);

/* Separable gaussian blur (naive) on region */
static void separable_gaussian_plane(uint8_t *plane, int pitch, int w, int h,
                                     int rx, int ry, int rw, int rh, int radius);

/* Utility to ensure tmp buffer capacity */
static int ensure_tmp_buf(blur_sys_t *sys, size_t bytes);

/* Implementation */

static int Create(filter_t *f)
{
    blur_sys_t *sys = calloc(1, sizeof(*sys));
    if (!sys) return VLC_ENOMEM;

    vlc_mutex_init(&sys->lock);

    sys->default_radius = var_InheritInteger(f, "blur-radius");
    if (sys->default_radius < 1) sys->default_radius = DEFAULT_BLUR_RADIUS;

    sys->max_regions = var_InheritInteger(f, "blur-max-regions");
    if (sys->max_regions < 1) sys->max_regions = DEFAULT_MAX_REGIONS;

    const char *mode = var_InheritString(f, "blur-mode");
    if (mode) {
        strncpy(sys->mode_buf, mode, sizeof(sys->mode_buf)-1);
        free((void*)mode);
    } else {
        strcpy(sys->mode_buf, "box");
    }

    sys->regions = calloc((size_t)sys->max_regions, sizeof(blur_region_t));
    if (!sys->regions) {
        vlc_mutex_destroy(&sys->lock);
        free(sys);
        return VLC_ENOMEM;
    }
    sys->region_count = 0;

    sys->sat = NULL;
    sys->sat_w = sys->sat_h = 0;
    sys->tmp_region_buf = NULL;
    sys->tmp_region_buf_size = 0;

    f->p_sys = sys;
    f->pf_video_filter = Filter;

    msg_Dbg(f, "RegionBlur created: mode=%s max_regions=%d radius=%d",
            sys->mode_buf, sys->max_regions, sys->default_radius);

    return VLC_SUCCESS;
}

static void Destroy(filter_t *f)
{
    blur_sys_t *sys = f->p_sys;
    if (!sys) return;

    msg_Dbg(f, "Destroying RegionBlur");

    vlc_mutex_lock(&sys->lock);
    if (sys->regions) free(sys->regions);
    sys->regions = NULL;
    sys->region_count = 0;

    if (sys->sat) { free_sat(sys->sat); sys->sat = NULL; }
    if (sys->tmp_region_buf) { free(sys->tmp_region_buf); sys->tmp_region_buf = NULL; sys->tmp_region_buf_size = 0; }

    vlc_mutex_unlock(&sys->lock);

    vlc_mutex_destroy(&sys->lock);
    free(sys);
    f->p_sys = NULL;
}

/* Add region (thread-safe). If radius==0 use default radius. */
static void blur_AddRegion(filter_t *f, blur_region_t r)
{
    blur_sys_t *sys = f->p_sys;
    if (!sys) return;

    vlc_mutex_lock(&sys->lock);
    if (sys->region_count < sys->max_regions) {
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

/* Build summed-area table for an 8-bit plane.
   Returns pointer to (w+1)*(h+1) uint32_t table or NULL on error.
   Caller must free with free_sat(). */
static uint32_t *build_sat(const uint8_t *plane, int pitch, int w, int h)
{
    if (!plane || w <= 0 || h <= 0) return NULL;

    /* SAT dimensions: (w+1) x (h+1) */
    int sat_w = w + 1;
    int sat_h = h + 1;
    size_t elems = (size_t)sat_w * (size_t)sat_h;
    uint32_t *sat = malloc(elems * sizeof(uint32_t));
    if (!sat) return NULL;

    /* zero first row */
    for (int x = 0; x < sat_w; ++x) sat[x] = 0;

    for (int y = 1; y < sat_h; ++y) {
        uint32_t row_sum = 0;
        const uint8_t *line = plane + (y-1) * pitch;
        sat[y * sat_w + 0] = 0;
        for (int x = 1; x < sat_w; ++x) {
            row_sum += line[x-1];
            sat[y * sat_w + x] = sat[(y-1) * sat_w + x] + row_sum;
        }
    }

    return sat;
}

static void free_sat(uint32_t *sat)
{
    free(sat);
}

/* Compute box-blurred region using previously-built SAT.
   Writes result into out_buf laid out row-major with stride out_stride == rw (we'll use rw).
   Returns 0 on success, non-zero on failure.
*/
static int integral_box_blur_region_from_sat(const uint32_t *sat, int sat_w,
                                             uint8_t *out_buf, int out_stride,
                                             int full_w, int full_h,
                                             int rx, int ry, int rw, int rh,
                                             int radius)
{
    if (!sat || !out_buf || rw <= 0 || rh <= 0) return -1;
    if (radius < 0) radius = 0;

    /* For each output pixel at (xx,yy) within region, compute the summed-area sum over
       [src_x0..src_x1] x [src_y0..src_y1], clamped to plane. sat indexing offset by +1.
    */
    int sat_width = sat_w; /* equals full_w + 1 */
    for (int yy = 0; yy < rh; ++yy) {
        int dst_y = ry + yy;
        for (int xx = 0; xx < rw; ++xx) {
            int dst_x = rx + xx;

            int sx0 = dst_x - radius;
            int sy0 = dst_y - radius;
            int sx1 = dst_x + radius;
            int sy1 = dst_y + radius;

            if (sx0 < 0) sx0 = 0;
            if (sy0 < 0) sy0 = 0;
            if (sx1 >= full_w) sx1 = full_w - 1;
            if (sy1 >= full_h) sy1 = full_h - 1;

            /* SAT coords +1 */
            int ax = sx0;
            int ay = sy0;
            int bx = sx1 + 1;
            int by = sy0;
            int cx = sx0;
            int cy = sy1 + 1;
            int dx = sx1 + 1;
            int dy = sy1 + 1;

            uint32_t A = sat[ay * sat_width + ax];
            uint32_t B = sat[by * sat_width + bx];
            uint32_t C = sat[cy * sat_width + cx];
            uint32_t D = sat[dy * sat_width + dx];

            uint32_t sum = D + A - B - C;
            uint32_t area = (uint32_t)(sx1 - sx0 + 1) * (uint32_t)(sy1 - sy0 + 1);
            uint8_t val = (uint8_t)(sum / area);
            out_buf[yy * out_stride + xx] = val;
        }
    }

    return 0;
}

/* Gaussian helpers: build 1D kernel (float normalized) */
static float *gaussian_kernel(int radius, int *ksize_out)
{
    if (radius <= 0) return NULL;
    int ksize = 2 * radius + 1;
    float sigma = (radius > 0) ? (radius / 2.0f) : 0.5f;
    float *k = malloc(ksize * sizeof(float));
    if (!k) return NULL;
    float sum = 0.0f;
    for (int i = -radius; i <= radius; ++i) {
        float v = expf(-(i*i)/(2.0f*sigma*sigma));
        k[i + radius] = v;
        sum += v;
    }
    for (int i = 0; i < ksize; ++i) k[i] /= sum;
    *ksize_out = ksize;
    return k;
}

/* Naive separable gaussian on region (allocates small tmp buffer of size rw*rh) */
static void separable_gaussian_plane(uint8_t *plane, int pitch, int w, int h,
                                     int rx, int ry, int rw, int rh, int radius)
{
    if (radius <= 0) return;
    if (rx < 0) { rw += rx; rx = 0; }
    if (ry < 0) { rh += ry; ry = 0; }
    if (rx + rw > w) rw = w - rx;
    if (ry + rh > h) rh = h - ry;
    if (rw <= 0 || rh <= 0) return;

    int ksize;
    float *kernel = gaussian_kernel(radius, &ksize);
    if (!kernel) return;

    uint8_t *tmp = malloc((size_t)rw * (size_t)rh);
    if (!tmp) { free(kernel); return; }

    /* Horizontal pass */
    for (int yy = 0; yy < rh; ++yy) {
        for (int xx = 0; xx < rw; ++xx) {
            float sum = 0.0f;
            for (int k = 0; k < ksize; ++k) {
                int sx = rx + xx + (k - radius);
                if (sx < 0) sx = 0;
                if (sx >= w) sx = w - 1;
                sum += kernel[k] * plane[(ry + yy) * pitch + sx];
            }
            tmp[yy * rw + xx] = (uint8_t)sum;
        }
    }

    /* Vertical pass: write back */
    for (int yy = 0; yy < rh; ++yy) {
        for (int xx = 0; xx < rw; ++xx) {
            float sum = 0.0f;
            for (int k = 0; k < ksize; ++k) {
                int sy = ry + yy + (k - radius);
                if (sy < 0) sy = 0;
                if (sy >= h) sy = h - 1;
                sum += kernel[k] * tmp[(sy - ry) * rw + xx];
            }
            plane[(ry + yy) * pitch + (rx + xx)] = (uint8_t)sum;
        }
    }

    free(tmp);
    free(kernel);
}

/* Ensure tmp_region_buf has at least bytes bytes; return 0 success, non-zero on failure */
static int ensure_tmp_buf(blur_sys_t *sys, size_t bytes)
{
    if (sys->tmp_region_buf_size >= bytes) return 0;
    uint8_t *newb = realloc(sys->tmp_region_buf, bytes);
    if (!newb) return -1;
    sys->tmp_region_buf = newb;
    sys->tmp_region_buf_size = bytes;
    return 0;
}

/* Filter: called per-frame. Build SAT once per plane and apply regions.
   Only supports I420/YV12 (Y plane index 0, U index 1, V index 2).
*/
static picture_t *Filter(filter_t *f, picture_t *pic)
{
    blur_sys_t *sys = f->p_sys;
    if (!sys || !pic) return pic;

    /* Only operate on I420 / YV12 planar */
    if (f->fmt_in.video.i_chroma != VLC_CODEC_I420 &&
        f->fmt_in.video.i_chroma != VLC_CODEC_YV12) {
        return pic;
    }

    /* Get visible sizes/pitches */
    int y_w = pic->p[0].i_visible_width ? pic->p[0].i_visible_width : pic->p[0].i_pitch;
    int y_h = pic->p[0].i_visible_height ? pic->p[0].i_visible_height : pic->p[0].i_lines;
    int y_pitch = pic->p[0].i_pitch;

    int u_w = pic->p[1].i_visible_width ? pic->p[1].i_visible_width : pic->p[1].i_pitch;
    int u_h = pic->p[1].i_visible_height ? pic->p[1].i_visible_height : pic->p[1].i_lines;
    int u_pitch = pic->p[1].i_pitch;

    /* Copy regions under lock to local array */
    blur_region_t local_regions[32];
    int local_count = 0;

    vlc_mutex_lock(&sys->lock);
    if (sys->region_count <= (int)ARRAY_SIZE(local_regions)) {
        local_count = sys->region_count;
        for (int i = 0; i < local_count; ++i) local_regions[i] = sys->regions[i];
    } else {
        /* If too many regions, cap copy to local buffer size */
        local_count = ARRAY_SIZE(local_regions);
        for (int i = 0; i < local_count; ++i) local_regions[i] = sys->regions[i];
        msg_Warn(f, "Region list larger than temporary buffer; truncating copy");
    }
    /* read current mode & default radius under lock */
    char mode_local[16];
    strncpy(mode_local, sys->mode_buf, sizeof(mode_local)-1);
    mode_local[sizeof(mode_local)-1] = '\0';
    int default_radius = sys->default_radius;
    vlc_mutex_unlock(&sys->lock);

    if (local_count == 0) return pic; /* nothing to do */

    /* Build SAT for Y plane once per frame */
    if (sys->sat) { free_sat(sys->sat); sys->sat = NULL; sys->sat_w = sys->sat_h = 0; }
    sys->sat = build_sat(pic->p[0].p_pixels, y_pitch, y_w, y_h);
    if (!sys->sat) {
        msg_Err(f, "Failed to build SAT for Y plane; skipping blur");
        return pic;
    }
    sys->sat_w = y_w + 1;
    sys->sat_h = y_h + 1;

    /* Process each region */
    for (int i = 0; i < local_count; ++i) {
        blur_region_t r = local_regions[i];
        if (r.w <= 0 || r.h <= 0) continue;
        if (r.radius <= 0) r.radius = default_radius;

        /* Clamp region to luma bounds */
        if (r.x < 0) { r.w += r.x; r.x = 0; }
        if (r.y < 0) { r.h += r.y; r.y = 0; }
        if (r.x >= y_w || r.y >= y_h) continue;
        if (r.x + r.w > y_w) r.w = y_w - r.x;
        if (r.y + r.h > y_h) r.h = y_h - r.y;
        if (r.w <= 0 || r.h <= 0) continue;

        /* Prepare tmp buffer for Y region */
        size_t y_region_bytes = (size_t)r.w * (size_t)r.h;
        if (ensure_tmp_buf(sys, y_region_bytes) != 0) {
            msg_Err(f, "Out of tmp buffer memory; skipping region");
            continue;
        }
        uint8_t *y_tmp = sys->tmp_region_buf;

        if (strcmp(mode_local, "gaussian") == 0) {
            /* Apply gaussian directly in-place on Y plane (needs no SAT) */
            separable_gaussian_plane(pic->p[0].p_pixels, y_pitch, y_w, y_h, r.x, r.y, r.w, r.h, r.radius);
        } else {
            /* Default: box via SAT. Fill y_tmp, then write back */
            if (integral_box_blur_region_from_sat(sys->sat, sys->sat_w,
                                                  y_tmp, r.w, y_w, y_h,
                                                  r.x, r.y, r.w, r.h, r.radius) != 0) {
                msg_Err(f, "integral box blur failed for Y region; skipping");
            } else {
                /* copy y_tmp into Y plane */
                for (int yy = 0; yy < r.h; ++yy) {
                    uint8_t *dst = pic->p[0].p_pixels + (r.y + yy) * y_pitch + r.x;
                    memcpy(dst, y_tmp + (size_t)yy * r.w, (size_t)r.w);
                }
            }
        }

        /* Chroma planes: map region to subsampled coords */
        int cx = r.x / 2;
        int cy = r.y / 2;
        int cw = (r.w + 1) / 2;
        int ch = (r.h + 1) / 2;
        int chroma_radius = (r.radius + 1) / 2;
        if (chroma_radius < 1) chroma_radius = 1;

        /* U plane */
        size_t u_region_bytes = (size_t)cw * (size_t)ch;
        if (ensure_tmp_buf(sys, u_region_bytes) != 0) {
            msg_Err(f, "Out of tmp buffer memory; skipping chroma region");
            continue;
        }
        uint8_t *u_tmp = sys->tmp_region_buf;

        if (strcmp(mode_local, "gaussian") == 0) {
            separable_gaussian_plane(pic->p[1].p_pixels, u_pitch, u_w, u_h, cx, cy, cw, ch, chroma_radius);
            separable_gaussian_plane(pic->p[2].p_pixels, pic->p[2].i_pitch, pic->p[2].i_visible_width, pic->p[2].i_visible_height, cx, cy, cw, ch, chroma_radius);
        } else {
            /* Build SAT for chroma plane on the fly */
            uint32_t *sat_u = build_sat(pic->p[1].p_pixels, u_pitch, u_w, u_h);
            if (sat_u) {
                if (integral_box_blur_region_from_sat(sat_u, u_w + 1, u_tmp, cw, u_w, u_h, cx, cy, cw, ch, chroma_radius) == 0) {
                    for (int yy = 0; yy < ch; ++yy) {
                        uint8_t *dst = pic->p[1].p_pixels + (cy + yy) * u_pitch + cx;
                        memcpy(dst, u_tmp + (size_t)yy * cw, (size_t)cw);
                    }
                } else {
                    msg_Err(f, "integral box blur failed for U region");
                }
                free_sat(sat_u);
            } else {
                msg_Err(f, "Failed to build SAT for U plane; skipping U blur");
            }

            /* V plane */
            uint32_t *sat_v = build_sat(pic->p[2].p_pixels, pic->p[2].i_pitch, pic->p[2].i_visible_width, pic->p[2].i_visible_height);
            if (sat_v) {
                if (integral_box_blur_region_from_sat(sat_v, pic->p[2].i_visible_width + 1, u_tmp, cw, pic->p[2].i_visible_width, pic->p[2].i_visible_height, cx, cy, cw, ch, chroma_radius) == 0) {
                    for (int yy = 0; yy < ch; ++yy) {
                        uint8_t *dst = pic->p[2].p_pixels + (cy + yy) * pic->p[2].i_pitch + cx;
                        memcpy(dst, u_tmp + (size_t)yy * cw, (size_t)cw);
                    }
                } else {
                    msg_Err(f, "integral box blur failed for V region");
                }
                free_sat(sat_v);
            } else {
                msg_Err(f, "Failed to build SAT for V plane; skipping V blur");
            }
        } /* chroma finish */
    } /* regions loop */

    /* free SAT for Y plane (we rebuild next frame) */
    if (sys->sat) { free_sat(sys->sat); sys->sat = NULL; sys->sat_w = sys->sat_h = 0; }

    return pic;
}
