// filter_metal.mm  -- Zero-copy version using CVPixelBuffer + CVMetalTextureCache
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <MetalKit/MetalKit.h>
#import <CoreVideo/CoreVideo.h>
#import <CoreMedia/CoreMedia.h>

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
    CVMetalTextureCacheRef textureCache;
    uint32_t radius;
    float *weights;
    size_t weights_count;
};

static bool metal_init(filter_t *p_filter, struct filter_sys_t *sys);
static void metal_cleanup(struct filter_sys_t *sys);
static void compute_gaussian_weights(struct filter_sys_t *sys, uint32_t radius, float sigma);

/* Helpers to wrap picture_t data into CVPixelBuffer without copy (RGBA single-plane) */
static CVPixelBufferRef CVPixelBufferCreateWithVLCBytes(picture_t *pic) {
    // We expect pic->p[0] to be single-plane RGBA bytes: p_pixels, i_pitch, i_lines
    void *base = pic->p[0].p_pixels;
    size_t bytesPerRow = pic->p[0].i_pitch;
    size_t width = pic->p[0].i_visible_pitch ? (pic->p[0].i_visible_pitch / 4) : (bytesPerRow / 4);
    size_t height = pic->p[0].i_lines ? pic->p[0].i_lines : 0;
    if (!base || width == 0 || height == 0) return NULL;

    // Pixel format: assume BGRA or RGBA; you must align this with VLC pipeline's actual output.
    OSType pixelFormat = kCVPixelFormatType_32BGRA; // change to RGBA if necessary

    // Provide a no-op release callback because VLC owns the memory (we must not free it here).
    void (^noRelease)(void) = ^{
        // nothing
    };

    CVReturn err = CVPixelBufferCreateWithBytes(
        kCFAllocatorDefault,
        (size_t)width,
        (size_t)height,
        pixelFormat,
        base,
        bytesPerRow,
        NULL,   // release callback: NULL -> we must ensure memory stays valid for lifetime of CVPixelBuffer
        NULL,   // release context
        NULL,   // pixel buffer attributes
        (CVPixelBufferRef *)NULL);

    // The above convenience call is not present on all platforms; use this safer route:
    CVPixelBufferRef pb = NULL;
    CFMutableDictionaryRef emptyAttr = CFDictionaryCreateMutable(kCFAllocatorDefault, 0,
                                                                 &kCFTypeDictionaryKeyCallBacks,
                                                                 &kCFTypeDictionaryValueCallBacks);
    err = CVPixelBufferCreateWithBytes(kCFAllocatorDefault,
                                      (size_t)width,
                                      (size_t)height,
                                      pixelFormat,
                                      base,
                                      bytesPerRow,
                                      /*releaseCallback*/ NULL,
                                      /*releaseRefCon*/ NULL,
                                      emptyAttr,
                                      &pb);
    if (emptyAttr) CFRelease(emptyAttr);
    if (err != kCVReturnSuccess) {
        return NULL;
    }
    return pb;
}

/* Create a CVMetal-backed MTLTexture from CVPixelBuffer using the cache */
static id<MTLTexture> CreateMTLTextureFromCVPixelBuffer(struct filter_sys_t *sys, CVPixelBufferRef pb) {
    if (!sys->textureCache) return nil;
    OSType fmt = CVPixelBufferGetPixelFormatType(pb);

    MTLPixelFormat mtlFormat = MTLPixelFormatBGRA8Unorm;
    if (fmt == kCVPixelFormatType_32BGRA) mtlFormat = MTLPixelFormatBGRA8Unorm;
    else if (fmt == kCVPixelFormatType_32RGBA) mtlFormat = MTLPixelFormatRGBA8Unorm;
    else {
        // unsupported; bail
        return nil;
    }

    size_t width = CVPixelBufferGetWidth(pb);
    size_t height = CVPixelBufferGetHeight(pb);

    CVMetalTextureRef cvTex = NULL;
    CVReturn r = CVMetalTextureCacheCreateTextureFromImage(kCFAllocatorDefault,
                                                           sys->textureCache,
                                                           pb,
                                                           NULL,
                                                           mtlFormat,
                                                           (size_t)width,
                                                           (size_t)height,
                                                           0,
                                                           &cvTex);
    if (r != kCVReturnSuccess || !cvTex) return nil;

    id<MTLTexture> tex = CVMetalTextureGetTexture(cvTex);
    // keep cvTex alive until we release it
    if (cvTex) CFRelease(cvTex);
    return tex;
}

// API used by filter_metal.c
struct filter_sys_t* metal_filter_sys_create(filter_t *p_filter)
{
    struct filter_sys_t *sys = (struct filter_sys_t*)malloc(sizeof(*sys));
    if (!sys) return NULL;
    memset(sys, 0, sizeof(*sys));

    sys->radius = 7;
    sys->weights = NULL;
    sys->weights_count = 0;
    sys->textureCache = NULL;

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

/* Main per-frame processing: wrap pixels in CVPixelBuffer -> CVMetalTexture -> compute blur -> blit result back */
picture_t* metal_filter_process(struct filter_sys_t *sys, picture_t *p_pic)
{
    if (!sys || !p_pic) return p_pic;

    // 1) Create CVPixelBuffer that wraps the picture bytes (no copy)
    CVPixelBufferRef pb = CVPixelBufferCreateWithVLCBytes(p_pic);
    if (!pb) {
        msg_Err(NULL, "filter_metal: failed to create CVPixelBuffer wrapper");
        return p_pic;
    }

    // 2) Create MTLTexture from CVPixelBuffer using CVMetalTextureCache (zero-copy)
    id<MTLTexture> srcTex = CreateMTLTextureFromCVPixelBuffer(sys, pb);
    if (!srcTex) {
        msg_Err(NULL, "filter_metal: failed to create MTL texture from CVPixelBuffer");
        CFRelease(pb);
        return p_pic;
    }

    // 3) Ensure tmp_texture matches size / pixel format
    uint32_t w = (uint32_t)srcTex.width;
    uint32_t h = (uint32_t)srcTex.height;
    if (!sys->tmp_texture || sys->tmp_texture.width != w || sys->tmp_texture.height != h) {
        MTLTextureDescriptor *tmpDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:srcTex.pixelFormat width:w height:h mipmapped:NO];
        tmpDesc.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget;
        sys->tmp_texture = [sys->device newTextureWithDescriptor:tmpDesc];
    }

    // 4) Prepare weights buffer if not present
    if (sys->weights_count == 0) {
        compute_gaussian_weights(sys, sys->radius, sys->radius * 0.5f);
    }
    id<MTLBuffer> weightBuf = [sys->device newBufferWithBytes:sys->weights length:sys->weights_count * sizeof(float) options:MTLResourceStorageModeShared];

    // 5) Encode compute commands: horiz -> vertical into tmp_texture -> dst (tmp or src)
    id<MTLCommandBuffer> cmd = [sys->queue commandBuffer];

    id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
    // horizontal pass: srcTex -> tmp_texture
    [enc setComputePipelineState:sys->pipe_blur_h];
    [enc setTexture:srcTex atIndex:0];
    [enc setTexture:sys->tmp_texture atIndex:1];
    [enc setBuffer:weightBuf offset:0 atIndex:0];
    struct { uint32_t width; uint32_t height; uint32_t radius; } params = { w, h, sys->radius };
    id<MTLBuffer> paramBuf = [sys->device newBufferWithBytes:&params length:sizeof(params) options:MTLResourceStorageModeShared];
    [enc setBuffer:paramBuf offset:0 atIndex:1];

    MTLSize gridSize = MTLSizeMake(w, h, 1);
    // choose a reasonable threadgroup size
    MTLSize threadsPerGroup = MTLSizeMake(16, 8, 1);
    [enc dispatchThreads:gridSize threadsPerThreadgroup:threadsPerGroup];

    // vertical pass: tmp_texture -> tmp_texture2 (we'll write back to src via blit)
    [enc setComputePipelineState:sys->pipe_blur_v];
    [enc setTexture:sys->tmp_texture atIndex:0];
    // reuse srcTex as destination is tricky — we will write to a second temp (reuse srcTex is possible but safer to write into src via blit copy)
    // Create an intermediate texture for the vertical pass (reuse tmp_texture if we ping-pong; for simplicity create another texture)
    // Here we reuse sys->tmp_texture for vertical read and srcTex for vertical write using a separate texture created as tempDest
    MTLTextureDescriptor *destDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:srcTex.pixelFormat width:w height:h mipmapped:NO];
    destDesc.usage = MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
    id<MTLTexture> tempDest = [sys->device newTextureWithDescriptor:destDesc];

    [enc setTexture:sys->tmp_texture atIndex:0];
    [enc setTexture:tempDest atIndex:1];
    [enc setBuffer:weightBuf offset:0 atIndex:0];
    [enc setBuffer:paramBuf offset:0 atIndex:1];
    [enc dispatchThreads:gridSize threadsPerThreadgroup:threadsPerGroup];

    [enc endEncoding];

    // 6) Blit copy tempDest -> srcTex (CV-backed) to write results into the CVPixelBuffer memory (zero-copy)
    id<MTLBlitCommandEncoder> blit = [cmd blitCommandEncoder];
    if (blit) {
        MTLOrigin origin = {0,0,0};
        MTLSize size = { w, h, 1 };
        [blit copyFromTexture:tempDest sourceSlice:0 sourceLevel:0 sourceOrigin:origin sourceSize:size toTexture:srcTex destinationSlice:0 destinationLevel:0 destinationOrigin:origin];
        [blit endEncoding];
    }

    [cmd commit];
    [cmd waitUntilCompleted];

    // cleanup
    [weightBuf release];
    [paramBuf release];
    [tempDest release];

    // release CVPixelBuffer wrapper
    CFRelease(pb);

    // we wrote the blurred pixels into the original picture memory (via CVPixelBuffer-backed srcTex)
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
        msg_Err(p_filter, "Failed to create Metal command queue");
        return false;
    }

    // create CVMetalTextureCache
    CVReturn r = CVMetalTextureCacheCreate(kCFAllocatorDefault, NULL, sys->device, NULL, &sys->textureCache);
    if (r != kCVReturnSuccess || !sys->textureCache) {
        msg_Err(p_filter, "Failed to create CVMetalTextureCache");
        return false;
    }

    // load shaders.metal from path (adjust to your install)
    NSString *path = @"/usr/local/share/vlc/modules/video_filter/metal/shaders.metal"; // change to installed path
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
    if (sys->textureCache) { CFRelease(sys->textureCache); sys->textureCache = NULL; }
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
