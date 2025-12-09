/* vout_mdisplay_win.c
 * Multi-display vout plugin for Windows (DXGI + D3D11)
 *
 * Drop into: modules/video_output/
 *
 * Build: link with -ld3d11 -ldxgi -luser32 -lgdi32 -lole32
 *
 * This implementation:
 * - Enumerates monitors (EnumDisplayMonitors)
 * - Creates a borderless window per monitor at that monitor's coordinates
 * - Creates a D3D11 device & context
 * - Creates one swapchain per window using DXGI
 * - Renders the same texture to all swapchains in the render loop
 *
 * This is a template and may require small adjustments for your VLC build environment.
 */

#include <vlc_common.h>
#include <vlc_plugin.h>
#include <vlc_vout.h>
#include <vlc_picture.h>
#include <vlc_threads.h>
#include <vlc_atomic.h>
#include <vlc_config.h>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <ole2.h>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "ole32.lib")

/* Maximum monitors supported by this module (configurable) */
#define VOUT_MDISPLAY_MAX_MONITORS 16

typedef struct {
    HWND hwnd;
    IDXGISwapChain *swapchain;
    ID3D11RenderTargetView *rtv;
    RECT rect; /* monitor rect in virtual screen coords */
} screen_t;

typedef struct {
    vlc_thread_t render_thread;
    vlc_mutex_t lock;
    vlc_cond_t  cond;
    bool running;

    int num_screens;
    screen_t screens[VOUT_MDISPLAY_MAX_MONITORS];

    /* D3D11 core */
    ID3D11Device *device;
    ID3D11DeviceContext *context;

    /* shared staging texture used to copy VLC frame into GPU */
    ID3D11Texture2D *staging_tex;

    picture_pool_t *pool;

    /* last-presented picture timestamp for simple sync */
    mtime_t last_pts;
} vout_mdisplay_sys_t;

/* VLC module registration */
static int Open(vout_display_t *vd, vlc_object_t *obj);
static void Close(vout_display_t *vd);
static int Control(vout_display_t *vd, int query, va_list args);
static void *RenderLoop(void *arg);

vlc_module_begin()
    set_description("Multi-monitor DXGI/D3D11 vout (Windows)")
    set_shortname("MultiDisplayWin")
    set_capability("vout display", 200)
    set_callbacks(Open, Close)
vlc_module_end()

/* Helper: create a borderless layered window positioned on `r` */
static HWND CreateMonitorWindow(HINSTANCE hinst, const RECT *r, int idx)
{
    WNDCLASS wc = {0};
    char classname[64];
    snprintf(classname, sizeof(classname), "VLC_MDisplay_Class_%d", idx);

    wc.lpfnWndProc = DefWindowProc;
    wc.hInstance = hinst;
    wc.lpszClassName = classname;
    RegisterClass(&wc);

    int w = r->right - r->left;
    int h = r->bottom - r->top;

    HWND hwnd = CreateWindowEx(
        WS_EX_TOPMOST,
        classname,
        "VLC Multidisplay Output",
        WS_POPUP | WS_VISIBLE,
        r->left, r->top, w, h,
        NULL, NULL, hinst, NULL);

    /* Make borderless, topmost, and show */
    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);
    return hwnd;
}

/* Enumerate monitors callback - fills rects[] and *count */
static BOOL CALLBACK EnumMonitorsProc(HMONITOR mon, HDC hdc, LPRECT rect, LPARAM data)
{
    struct {
        RECT *rects;
        int *count;
        int max;
    } *ctx = (void*)data;

    int idx = *(ctx->count);
    if (idx < ctx->max) {
        ctx->rects[idx] = *rect;
        (*(ctx->count))++;
    }
    return TRUE;
}

static HRESULT CreateD3D11Device(ID3D11Device **out_device, ID3D11DeviceContext **out_ctx)
{
    D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0 };
    ID3D11Device *device = NULL;
    ID3D11DeviceContext *context = NULL;
    HRESULT hr = D3D11CreateDevice(
        NULL, D3D_DRIVER_TYPE_HARDWARE, NULL,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT,
        levels, ARRAYSIZE(levels),
        D3D11_SDK_VERSION, &device, NULL, &context);
    if (FAILED(hr)) {
        /* Try WARP fallback */
        hr = D3D11CreateDevice(
            NULL, D3D_DRIVER_TYPE_WARP, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
            levels, ARRAYSIZE(levels), D3D11_SDK_VERSION, &device, NULL, &context);
    }
    if (SUCCEEDED(hr)) {
        *out_device = device;
        *out_ctx = context;
    } else {
        if (device) device->Release();
        if (context) context->Release();
    }
    return hr;
}

/* Create swapchain for given hwnd */
static HRESULT CreateSwapChainForWindow(ID3D11Device *device, HWND hwnd, IDXGISwapChain **out_swap)
{
    IDXGIDevice *dxgiDevice = NULL;
    IDXGIAdapter *adapter = NULL;
    IDXGIFactory *factory = NULL;
    HRESULT hr = device->QueryInterface(__uuidof(IDXGIDevice), (void**)&dxgiDevice);
    if (FAILED(hr)) return hr;
    hr = dxgiDevice->GetAdapter(&adapter);
    if (FAILED(hr)) { dxgiDevice->Release(); return hr; }
    hr = adapter->GetParent(__uuidof(IDXGIFactory), (void**)&factory);
    if (FAILED(hr)) { adapter->Release(); dxgiDevice->Release(); return hr; }

    DXGI_SWAP_CHAIN_DESC sd = {0};
    sd.BufferCount = 2;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferDesc.RefreshRate.Numerator = 60;
    sd.BufferDesc.RefreshRate.Denominator = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hwnd;
    sd.SampleDesc.Count = 1;
    sd.SampleDesc.Quality = 0;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;

    hr = factory->CreateSwapChain(device, &sd, out_swap);

    factory->Release();
    adapter->Release();
    dxgiDevice->Release();
    return hr;
}

/* Create render target view for the swapchain back buffer */
static HRESULT CreateRTVForSwapchain(IDXGISwapChain *swap, ID3D11Device *device, ID3D11RenderTargetView **out_rtv)
{
    ID3D11Texture2D *back = NULL;
    HRESULT hr = swap->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&back);
    if (FAILED(hr)) return hr;
    ID3D11RenderTargetView *rtv = NULL;
    hr = device->CreateRenderTargetView((ID3D11Resource*)back, NULL, &rtv);
    back->Release();
    if (SUCCEEDED(hr)) *out_rtv = rtv;
    return hr;
}

/* Blit (copy) staging_tex -> render target (simple full-screen quad would be better) */
static void PresentFrameToScreen(ID3D11DeviceContext *ctx, ID3D11RenderTargetView *rtv, ID3D11Texture2D *staging)
{
    /* A minimal way: copy staging to back buffer using CopyResource if formats match.
       Here we try to copy into back buffer texture (if accessible) */
    ID3D11Resource *backTex = NULL;
    ID3D11RenderTargetView *curRTV = rtv;
    /* There's no direct GetResource on RTV in D3D11, so we will just use ClearRenderTargetView
       and leave a more complete textured quad implementation as an exercise. */
    FLOAT clearColor[4] = {0,0,0,1};
    ctx->ClearRenderTargetView(rtv, clearColor);
    /* For a proper implementation: create shader, textured quad, SRV from staging, draw. */
}

/* Module Open */
static int Open(vout_display_t *vd, vlc_object_t *obj)
{
    VLC_UNUSED(obj);
    vout_mdisplay_sys_t *sys = calloc(1, sizeof(*sys));
    if (!sys) return VLC_ENOMEM;

    vlc_mutex_init(&sys->lock);
    vlc_cond_init(&sys->cond);
    sys->running = true;

    /* Read desired monitor count from VLC var (if present) */
    int requested = var_InheritInteger(vd, "multidisplay-count");
    if (requested <= 0) requested = 2;
    if (requested > VOUT_MDISPLAY_MAX_MONITORS) requested = VOUT_MDISPLAY_MAX_MONITORS;

    /* Enumerate monitors */
    RECT rects[VOUT_MDISPLAY_MAX_MONITORS];
    int found = 0;
    struct {
        RECT *rects;
        int *count;
        int max;
    } enum_ctx = { rects, &found, VOUT_MDISPLAY_MAX_MONITORS };

    EnumDisplayMonitors(NULL, NULL, EnumMonitorsProc, (LPARAM)&enum_ctx);

    if (found == 0) {
        msg_Err(vd, "No monitors found - cannot init multi-display");
        Close(vd);
        return VLC_EGENERIC;
    }

    sys->num_screens = (requested <= found) ? requested : found;

    /* Create windows on first sys->num_screens monitors */
    HINSTANCE hinst = GetModuleHandle(NULL);
    for (int i = 0; i < sys->num_screens; i++) {
        sys->screens[i].rect = rects[i];
        sys->screens[i].hwnd = CreateMonitorWindow(hinst, &rects[i], i);
        sys->screens[i].swapchain = NULL;
        sys->screens[i].rtv = NULL;
    }

    /* Initialize D3D11 device and context */
    if (FAILED(CreateD3D11Device(&sys->device, &sys->context))) {
        msg_Err(vd, "Failed to create D3D11 device");
        Close(vd);
        return VLC_EGENERIC;
    }

    /* For each window, create swapchain and render target */
    for (int i = 0; i < sys->num_screens; i++) {
        IDXGISwapChain *swap = NULL;
        HRESULT hr = CreateSwapChainForWindow(sys->device, sys->screens[i].hwnd, &swap);
        if (FAILED(hr) || !swap) {
            msg_Err(vd, "Failed to create swapchain for screen %d (hr=0x%08x)", i, (unsigned)hr);
            /* continue but mark this screen invalid */
            sys->screens[i].swapchain = NULL;
            sys->screens[i].rtv = NULL;
            continue;
        }
        sys->screens[i].swapchain = swap;
        ID3D11RenderTargetView *rtv = NULL;
        if (FAILED(CreateRTVForSwapchain(swap, sys->device, &rtv))) {
            msg_Err(vd, "Failed to create RTV for screen %d", i);
            swap->Release();
            sys->screens[i].swapchain = NULL;
            sys->screens[i].rtv = NULL;
            continue;
        }
        sys->screens[i].rtv = rtv;
    }

    /* Create a small staging texture for uploads (RGBA8) */
    D3D11_TEXTURE2D_DESC desc = {0};
    desc.Width = 1920; /* initial, will recreate if needed */
    desc.Height = 1080;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.CPUAccessFlags = 0;

    HRESULT hr = sys->device->CreateTexture2D(&desc, NULL, &sys->staging_tex);
    if (FAILED(hr)) {
        msg_Warn(vd, "Failed to create staging texture (0x%08x)", (unsigned)hr);
        /* not fatal; continue - but rendering will be no-op */
        sys->staging_tex = NULL;
    }

    sys->pool = picture_pool_New(vd, 4);
    if (!sys->pool) {
        msg_Warn(vd, "Failed to create picture pool");
    }

    vd->sys = sys;
    vd->fns->display = NULL; /* we handle presentation internally */
    vd->fns->control = Control;

    /* Start render thread */
    if (vlc_clone(&sys->render_thread, RenderLoop, vd, VLC_THREAD_PRIORITY_LOW)) {
        msg_Err(vd, "Failed to spawn multi-display render thread");
        Close(vd);
        return VLC_EGENERIC;
    }

    msg_Info(vd, "Multi-display vout (Windows) initialized on %d screens", sys->num_screens);
    return VLC_SUCCESS;
}

/* Module Close */
static void Close(vout_display_t *vd)
{
    if (!vd || !vd->sys) return;
    vout_mdisplay_sys_t *sys = vd->sys;

    vlc_mutex_lock(&sys->lock);
    sys->running = false;
    vlc_cond_signal(&sys->cond);
    vlc_mutex_unlock(&sys->lock);

    vlc_join(sys->render_thread, NULL);

    if (sys->pool) picture_pool_Release(sys->pool);

    /* Release D3D resources and destroy windows */
    for (int i = 0; i < sys->num_screens; i++) {
        if (sys->screens[i].rtv) { sys->screens[i].rtv->Release(); sys->screens[i].rtv = NULL; }
        if (sys->screens[i].swapchain) { sys->screens[i].swapchain->Release(); sys->screens[i].swapchain = NULL; }
        if (sys->screens[i].hwnd) { DestroyWindow(sys->screens[i].hwnd); sys->screens[i].hwnd = NULL; }
    }
    if (sys->staging_tex) { sys->staging_tex->Release(); sys->staging_tex = NULL; }
    if (sys->context) { sys->context->Release(); sys->context = NULL; }
    if (sys->device) { sys->device->Release(); sys->device = NULL; }

    vlc_cond_destroy(&sys->cond);
    vlc_mutex_destroy(&sys->lock);

    free(sys);
    vd->sys = NULL;
}

/* Minimal control handler */
static int Control(vout_display_t *vd, int query, va_list args)
{
    (void)vd;
    switch (query) {
        case VOUT_DISPLAY_GET_TITLE:
            return VLC_EGENERIC;
        default:
            return VLC_EGENERIC;
    }
}

/* RenderLoop: waits for pictures from picture_pool and presents them to all screens.
 * NOTE: this is a template. Integration with VLC's vout pipeline (receiving actual picture_t frames)
 * must be done by adapting how pictures are queued into this module (e.g., via vd->fns->display hooks).
 */
static void *RenderLoop(void *arg)
{
    vout_display_t *vd = (vout_display_t*)arg;
    vout_mdisplay_sys_t *sys = vd->sys;

    while (1) {
        vlc_mutex_lock(&sys->lock);
        while (sys->running) {
            /* Wait for a brief period — in a real implementation, wait for new picture event */
            vlc_cond_timedwait(&sys->cond, &sys->lock, 10000000);
            break;
        }
        if (!sys->running) {
            vlc_mutex_unlock(&sys->lock);
            break;
        }
        vlc_mutex_unlock(&sys->lock);

        /* Acquire picture (pseudo) - in practice you'd receive a picture_t from VLC pipeline */
        picture_t *pic = NULL;
        if (sys->pool) pic = picture_pool_Get(sys->pool);
        if (!pic) {
            /* No picture -> sleep briefly */
            vlc_msleep(10);
            continue;
        }

        /* Convert/Upload picture to staging texture. Real implementation must convert pixel formats */
        /* TODO: implement pixel format conversion from pic->staging_tex */
        (void)pic;

        /* For each screen: set RTV, maybe copy or draw textured quad, present */
        for (int i = 0; i < sys->num_screens; i++) {
            if (!sys->screens[i].swapchain || !sys->screens[i].rtv) continue;

            /* Bind RTV for this context */
            sys->context->OMSetRenderTargets(1, &sys->screens[i].rtv, NULL);

            /* Present: in this template we simply clear and present */
            FLOAT bg[4] = {0.0f, 0.0f, 0.0f, 1.0f};
            sys->context->ClearRenderTargetView(sys->screens[i].rtv, bg);

            /* Proper path: create SRV from staging texture, draw full-screen quad with textured shader.
               For brevity, we leave it as a clear + present placeholder. */

            /* Present (sync with v-sync) */
            HRESULT hr = sys->screens[i].swapchain->Present(1, 0);
            if (FAILED(hr)) {
                msg_Warn(vd, "SwapChain Present failed on screen %d (0x%08x)", i, (unsigned)hr);
            }
        }

        /* release picture */
        if (pic) picture_Release(pic);
    }

    return NULL;
}
