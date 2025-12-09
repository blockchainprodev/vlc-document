// filter_metal.mm
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <MetalKit/MetalKit.h>

#include <vlc_common.h>
#include <vlc_plugin.h>
#include <vlc_filter.h>

#include <math.h>

struct filter_sys_t {
    id<MTLDevice> device;
    id<MTLCommandQueue> queue;
    id<MTLLibrary> library;
    id<MTLComputePipelineState> pipe_blur_h;
    id<MTLComputePipelineState> pipe_blur_v;
    id<MTLTexture> tmp_texture; // temp for separable pass
    uint32_t width;
    uint32_t height;
    uint32_t radius;
    float *weights; // CPU-side gaussian weights
    size_t weights_count;
};

// Forward declarations
static bool metal_init(filter_t *p_filter, struct filter_sys_t *sys);
static void metal_cleanup(struct filter_sys_t *sys);
static void compute_gaussian_weights(struct filter_sys_t *sys, uint32_t radius, float sigma);

// API used by C wrapper
struct filter_sys_t* metal_filter_sys_create(filter_t *p_filter)
{
    struct filter_sys_t *sys = (struct filter_sys_t*)malloc(sizeof(*sys));
    if (!sys) return NULL;
    memset(sys, 0, sizeof(*sys));

    // default radius
    sys->radius = 7;
    sys->weights = NULL;
    sys->weights_count = 0;

    if (!metal_init(p_filter, sys)) {
        metal_cleanup(sys);
        free(sys);
        return NULL;
    }
    return sys;
}

void metal_filter_sys_destroy(struct filter_sys_t *sys)
{
    if (!sys) return;
    metal_cleanup(sys);
    free(sys);
}

static inline uint32_t pic_width(filter_t *p_filter) {
    return p_filter->fmt_in.video.i_visible_width ? p_filter->fmt_in.video.i_visible_width
                                                   : p_filter->fmt_in.video.i_width;
}
static inline uint32_t pic_height(filter_t *p_filter) {
    return p_filter->fmt_in.video.i_visible_height ? p_filter->fmt_in.video.i_visible_height
                                                    : p_filter->fmt_in.video.i_height;
}

/* This function is called per-frame by VLC's filter pipeline.
   For simplicity this implementation assumes incoming picture is RGBA / RV32
   (32bpp) and stored in picture->p[0].p_pixels with i_pitch. */
picture_t* metal_filter_process(struct filter_sys_t *sys, picture_t *p_pic)
{
    if (!sys || !p_pic) return p_pic;

    // create MTLTexture from picture bytes (upload)
    // Pixel format: assume BGRA8Unorm or RGBA8Unorm depending on platform
    // We'll treat the data as RGBA8888 (adjust if you use BGRA)
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                    width:p_pic->p[0].i_visible_pitch / 4 // careful: use width, below I'll compute correctly
                                                                                   height: p_pic->p[0].i_lines
                                                                                mipmapped:NO];
    // Instead compute width/height from filter_sys stored or picture meta
    // For safety, compute width/height from picture fields:
    uint32_t w = p_pic->p[0].i_visible_pitch ? (p_pic->p[0].i_visible_pitch / 4) : sys->width;
    uint32_t h = p_pic->p[0].i_lines ? p_pic->p[0].i_lines : sys->height;

    desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                               width:w
                                                              height:h
                                                           mipmapped:NO];
    id<MTLTexture> srcTex = [sys->device newTextureWithDescriptor:desc];
    if (!srcTex) return p_pic;

    // Upload: Use replaceRegion for each row
    MTLRegion region = MTLRegionMake2D(0, 0, w, h);
    // picture pixel pointer
    uint8_t *pixels = p_pic->p[0].p_pixels;
    size_t pitch = p_pic->p[0].i_pitch;

    // Metal expects tightly-packed data if we pass bytes pointer -> we need to copy row-by-row into a contiguous buffer
    // To keep code short, create a single contiguous buffer and fill rows
    size_t bufSize = (size_t)w * h * 4;
    uint8_t *tmpBuf = (uint8_t*)malloc(bufSize);
    if (!tmpBuf) { [srcTex release]; return p_pic; }

    // Copy rows
    for (uint32_t row = 0; row < h; ++row) {
        uint8_t *srcRow = pixels + row * pitch;
        uint8_t *dstRow = tmpBuf + (size_t)row * w * 4;
        memcpy(dstRow, srcRow, w * 4);
    }

    [srcTex replaceRegion:region mipmapLevel:0 withBytes:tmpBuf bytesPerRow:w * 4];
    free(tmpBuf);

    // Ensure tmp texture exists
    if (!sys->tmp_texture || sys->tmp_texture.width != w || sys->tmp_texture.height != h) {
        MTLTextureDescriptor *tmpDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                             width:w height:h mipmapped:NO];
        sys->tmp_texture = [sys->device newTextureWithDescriptor:tmpDesc];
    }

    // Encode compute pass: horizontal then vertical
    id<MTLCommandBuffer> cmd = [sys->queue commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];

    // Prepare weights buffer
    if (sys->weights_count == 0) {
        compute_gaussian_weights(sys, sys->radius, sys->radius * 0.5f);
    }
    id<MTLBuffer> weightBuf = [sys->device newBufferWithBytes:sys->weights length:sys->weights_count * sizeof(float) options:MTLResourceStorageModeShared];

    // Blur horizontal
    [enc setComputePipelineState:sys->pipe_blur_h];
    [enc setTexture:srcTex atIndex:0];
    [enc setTexture:sys->tmp_texture atIndex:1];
    [enc setBuffer:weightBuf offset:0 atIndex:0];

    // params buffer
    struct { uint32_t width,height,radius; } params = { w, h, sys->radius };
    id<MTLBuffer> paramBuf = [sys->device newBufferWithBytes:&params length:sizeof(params) options:MTLResourceStorageModeShared];
    [enc setBuffer:paramBuf offset:0 atIndex:1];

    MTLSize gridSize = MTLSizeMake(w, h, 1);
    NSUInteger threadGroupWidth = sys->pipe_blur_h.maxTotalThreadsPerThreadgroup > 0 ? 16 : 8;
    MTLSize threadgroupSize = MTLSizeMake(threadGroupWidth, 8, 1);
    [enc dispatchThreads:gridSize threadsPerThreadgroup:threadgroupSize];

    // Blur vertical
    [enc setComputePipelineState:sys->pipe_blur_v];
    [enc setTexture:sys->tmp_texture atIndex:0];
    [enc setTexture:srcTex atIndex:1]; // write back to srcTex
    [enc setBuffer:weightBuf offset:0 atIndex:0];
    [enc setBuffer:paramBuf offset:0 atIndex:1];
    [enc dispatchThreads:gridSize threadsPerThreadgroup:threadgroupSize];

    [enc endEncoding];
    [cmd commit];
    [cmd waitUntilCompleted];

    // Read back: write blurred pixels back into picture -> replace original pixels
    // getBytes
    void *outBuf = malloc((size_t)w * h * 4);
    [srcTex getBytes:outBuf bytesPerRow:w * 4 fromRegion:region mipmapLevel:0];

    // Copy back into picture lines
    for (uint32_t row = 0; row < h; ++row) {
        uint8_t *dstRow = p_pic->p[0].p_pixels + row * pitch;
        uint8_t *srcRow = (uint8_t*)outBuf + (size_t)row * w * 4;
        memcpy(dstRow, srcRow, w * 4);
    }
    free(outBuf);

    // release allocated Metal objects
    [weightBuf release];
    [paramBuf release];
    [srcTex release];

    return p_pic;
}

// ===========================================================
// Metal initialization/cleanup + helper weight generator
// ===========================================================
static bool metal_init(filter_t *p_filter, struct filter_sys_t *sys)
{
    sys->device = MTLCreateSystemDefaultDevice();
    if (!sys->device) {
        msg_Err(p_filter, "Metal device not available");
        return false;
    }
    sys->queue = [sys->device newCommandQueue];
    if (!sys->queue) {
        msg_Err(p_filter, "Failed to create command queue");
        return false;
    }

    // Load shader from bundle path; for simplicity we assume shaders.metal lives next to the module
    NSString *path = @"/usr/local/share/vlc/modules/video_filter/metal/shaders.metal"; // adjust path in your build
    NSError *err = nil;
    NSString *src = [NSString stringWithContentsOfFile:path encoding:NSUTF8StringEncoding error:&err];
    if (!src) {
        msg_Err(p_filter, "Failed to load shaders.metal: %s", err.localizedDescription.UTF8String);
        return false;
    }

    sys->library = [sys->device newLibraryWithSource:src options:nil error:&err];
    if (!sys->library) {
        msg_Err(p_filter, "Failed to compile Metal library: %s", err.localizedDescription.UTF8String);
        return false;
    }

    id<MTLFunction> f_h = [sys->library newFunctionWithName:@"gaussian_blur_horiz"];
    id<MTLFunction> f_v = [sys->library newFunctionWithName:@"gaussian_blur_vert"];
    NSError *pErr = nil;
    sys->pipe_blur_h = [sys->device newComputePipelineStateWithFunction:f_h error:&pErr];
    if (pErr) { msg_Err(p_filter, "pipe_h error: %s", pErr.localizedDescription.UTF8String); return false; }
    sys->pipe_blur_v = [sys->device newComputePipelineStateWithFunction:f_v error:&pErr];
    if (pErr) { msg_Err(p_filter, "pipe_v error: %s", pErr.localizedDescription.UTF8String); return false; }

    // set default sizes from filter fmt if available
    sys->width = pic_width(p_filter);
    sys->height = pic_height(p_filter);

    return true;
}

static void metal_cleanup(struct filter_sys_t *sys)
{
    if (!sys) return;
    if (sys->weights) free(sys->weights);
    if (sys->tmp_texture) [sys->tmp_texture release];
    if (sys->pipe_blur_h) [sys->pipe_blur_h release];
    if (sys->pipe_blur_v) [sys->pipe_blur_v release];
    if (sys->library) [sys->library release];
    if (sys->queue) [sys->queue release];
    // device should not be released (system-managed)
}

static void compute_gaussian_weights(struct filter_sys_t *sys, uint32_t radius, float sigma)
{
    int r = (int)radius;
    int n = 2*r + 1;
    if (sys->weights) free(sys->weights);
    sys->weights = (float*)malloc(n * sizeof(float));
    sys->weights_count = n;

    float sum = 0.0f;
    float s2 = 2.0f * sigma * sigma;
    for (int i = -r; i <= r; ++i) {
        float v = expf(- (i*i) / s2);
        sys->weights[i + r] = v;
        sum += v;
    }
    for (int i = 0; i < n; ++i) sys->weights[i] /= sum;
}
