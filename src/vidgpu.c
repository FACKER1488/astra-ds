/* vidgpu.c — показ чужой трансляции силами GPU (только -DASTRA_VIDEO, Windows).
 *
 * Зачем: старый путь забирал каждый декодированный кадр с GPU в системную память
 * (av_hwframe_transfer_data ~6-18 мс на 1440p), раскладывал NV12 в I420, копировал в слот
 * показа, масштабировал stb в BGRA (~14-20 мс) и рисовал GDI StretchDIBits. На 60 к/с это
 * больше ядра CPU. Discord делает это шейдером/VideoProcessor на GPU, почти не трогая CPU.
 *
 * Здесь: декодер отдаёт D3D11-текстуру (NV12/P010), ID3D11VideoProcessor масштабирует и
 * переводит её в BGRA прямо в backbuffer композиционного swapchain'а, Present отдаёт кадр
 * DWM. Кадр не покидает GPU; CPU только командует. Swapchain показывается через
 * DirectComposition (vidgpu_dc.cpp) поверх области видео — без дочернего окна и без
 * перерисовки GDI: визуал всегда выше сетки, а под ним остаётся актуальная картинка окна.
 *
 * Потоки (всё, что трогает визуал/DComp/swapchain, — только главный поток):
 *   главный  — vidgpu_begin/area/hide/close: создать swapchain, поставить/снять визуал;
 *   декодер  — vidgpu_frame (Blt+Present), vidgpu_reset (перед освобождением устройства).
 * Общий мьютекс VG.mu. Любая ошибка D3D/DXGI выключает GPU-показ (off): вызывающий
 * (viddec.c) со следующего кадра идёт старым CPU-путём, просмотр не ломается.
 *
 * Память: 3 буфера BGRA по размеру области (обычно ~5 МБ на 1552x873); на скрытой области
 * swapchain освобождается, CPU-буфера BGRA и слотов показа I420 в GPU-пути нет.
 */
#if defined(ASTRA_VIDEO) && defined(_WIN32)

#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#include <windows.h>
#include <d3d11.h>
#include <d3d11_1.h>
#include <dxgi1_2.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <libavutil/frame.h>
#include <libavutil/pixfmt.h>
#include "mc.h"
#include "golive.h"
#include "gui.h"
#include "plat.h"

void win_log(const char *fmt, ...);

/* ---- C-интерфейс vidgpu_dc.cpp (DirectComposition, только главный поток) ---- */
typedef struct VgDc VgDc;
VgDc *vgdc_new(void *hwnd);
int vgdc_set(VgDc *d, void *swapchain, int x, int y, int w, int h);
void vgdc_hide(VgDc *d);
void vgdc_drop(VgDc *d);                        /* снять содержимое и отпустить swapchain, визуал оставить */
void vgdc_free(VgDc *d);

typedef struct {
    PlatMutex *mu;

    bool active;                                 /* идёт просмотр крупного вида (vidgpu_begin) */
    bool ready;                                  /* в swapchain уже есть показанный GPU-кадр */
    int ax, ay, aw, ah;                          /* область видео, клиентские пиксели */
    bool dc_hidden;

    /* устройство декодера (публикует поток декодера, AddRef) */
    ID3D11Device *dev;
    ID3D11DeviceContext *ctx;
    IDXGIDevice *dxd;
    IDXGIFactory2 *fac;

    /* композиционный swapchain + визуал (главный поток) */
    IDXGISwapChain1 *swap;
    ID3D11Device *swap_dev;                      /* с каким устройством создан swap */
    int sw, sh;
    VgDc *dc;

    /* видеопроцессор (поток декодера) */
    ID3D11VideoDevice *vdev;
    ID3D11VideoContext *vctx;
    ID3D11VideoContext1 *vctx1;
    ID3D11VideoProcessorEnumerator *venum;
    ID3D11VideoProcessor *vp;
    ID3D11VideoProcessorOutputView *out;
    int iw, ih, ibits;
    int ow, oh;
    ID3D11Texture2D *intex;                      /* чей input view закэширован (не наш ref) */
    UINT islice;
    ID3D11VideoProcessorInputView *in;

    atomic_bool off;                             /* GPU-показ выключен (ошибка) */
    bool off_logged;
    bool nowait_bad;

    /* замер Blt/Present, мс */
    i64 acc, pacc; int n, mx, pmx, skip;
} VidGpu;
static VidGpu VG;

static INIT_ONCE vg_once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK vg_once_cb(PINIT_ONCE o, PVOID p, PVOID *c) {
    (void)o; (void)p; (void)c;
    VG.mu = mutex_new();
    return VG.mu != NULL;
}
static bool vg_mu(void) {
    return InitOnceExecuteOnce(&vg_once, vg_once_cb, NULL, NULL) && VG.mu != NULL;
}

static void vg_rel(void **pp) {
    IUnknown *o = (IUnknown *)*pp;
    if (o) o->lpVtbl->Release(o);
    *pp = NULL;
}
static HRESULT vg_qi(void *obj, const IID *id, void **out) {
    return ((IUnknown *)obj)->lpVtbl->QueryInterface((IUnknown *)obj, id, out);
}

static void vg_colors(void) {
    int hd = VG.ih >= 720 || VG.iw >= 1280;
    if (VG.vctx1) {                              /* точное цветовое пространство (Win10): HD — BT.709 */
        ID3D11VideoContext1_VideoProcessorSetStreamColorSpace1(VG.vctx1, VG.vp, 0,
            hd ? DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709 : DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P601);
        ID3D11VideoContext1_VideoProcessorSetOutputColorSpace1(VG.vctx1, VG.vp, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
        return;
    }
    D3D11_VIDEO_PROCESSOR_COLOR_SPACE cs;
    memset(&cs, 0, sizeof cs);
    cs.YCbCr_Matrix = hd ? 1 : 0;                /* 1 — BT.709 */
    cs.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
    ID3D11VideoContext_VideoProcessorSetStreamColorSpace(VG.vctx, VG.vp, 0, &cs);
    D3D11_VIDEO_PROCESSOR_COLOR_SPACE oc;
    memset(&oc, 0, sizeof oc);                   /* RGB full, матрица не важна */
    ID3D11VideoContext_VideoProcessorSetOutputColorSpace(VG.vctx, VG.vp, &oc);
}

/* Освободить всё, что принадлежит потоку декодера (swapchain/визуал не трогаем). */
static void vg_down_locked(void) {
    vg_rel((void **)&VG.in); VG.intex = NULL; VG.islice = 0;
    vg_rel((void **)&VG.out);
    vg_rel((void **)&VG.vp);
    vg_rel((void **)&VG.venum);
    vg_rel((void **)&VG.vctx1);
    vg_rel((void **)&VG.vctx);
    vg_rel((void **)&VG.vdev);
    VG.iw = VG.ih = VG.ibits = 0;
    VG.ow = VG.oh = 0;
}

/* Отпустить буферы swapchain и наши view (визуал не трогаем — вызывать только главному потоку
 * либо там, где визуал уже снят). Под mu. */
static void vg_swap_down_locked(void) {
    vg_rel((void **)&VG.in); VG.intex = NULL; VG.islice = 0;
    vg_rel((void **)&VG.out);
    vg_rel((void **)&VG.swap);
    vg_rel((void **)&VG.swap_dev);
    VG.sw = VG.sh = 0;
    VG.ready = false;
}

static bool vg_fail_locked(const char *what, HRESULT hr) {
    atomic_store(&VG.off, true);
    if (!VG.off_logged) {
        VG.off_logged = true;
        win_log("wv gpu off: %s hr=0x%08lx", what, (unsigned long)hr);
    }
    vg_down_locked();
    vg_rel((void **)&VG.dev);
    vg_rel((void **)&VG.dxd);
    vg_rel((void **)&VG.fac);
    VG.ctx = NULL;
    vg_swap_down_locked();                       /* визуал снимет главный поток */
    return false;
}

/* Опубликовать устройство декодера (поток декодера; AddRef на время GPU-показа). */
static bool vg_pub_dev_locked(void *devp, void *ctxp) {
    ID3D11Device *dev = (ID3D11Device *)devp;
    ID3D11DeviceContext *ctx = (ID3D11DeviceContext *)ctxp;
    if (!dev || !ctx) return false;
    if (VG.dev == dev && VG.ctx == ctx && VG.vdev && VG.vctx) return true;
    vg_down_locked();
    vg_rel((void **)&VG.dev);
    vg_rel((void **)&VG.dxd);
    vg_rel((void **)&VG.fac);
    VG.dev = dev;
    ((IUnknown *)dev)->lpVtbl->AddRef((IUnknown *)dev);
    VG.ctx = ctx;
    HRESULT hr = vg_qi(dev, &IID_ID3D11VideoDevice, (void **)&VG.vdev);
    if (SUCCEEDED(hr)) hr = vg_qi(ctx, &IID_ID3D11VideoContext, (void **)&VG.vctx);
    if (SUCCEEDED(hr)) vg_qi(ctx, &IID_ID3D11VideoContext1, (void **)&VG.vctx1);   /* Win8.1: может не быть */
    if (SUCCEEDED(hr)) hr = vg_qi(dev, &IID_IDXGIDevice, (void **)&VG.dxd);
    if (SUCCEEDED(hr)) {
        IDXGIAdapter *ad = NULL;
        hr = IDXGIDevice_GetAdapter(VG.dxd, &ad);
        if (SUCCEEDED(hr)) {
            hr = IDXGIAdapter_GetParent(ad, &IID_IDXGIFactory2, (void **)&VG.fac);
            ad->lpVtbl->Release(ad);
        }
    }
    if (FAILED(hr)) return vg_fail_locked("D3D11 device", hr);
    return true;
}

/* Пересобрать видеопроцессор под вход/выход (поток декодера, под mu). */
static bool vg_vp_locked(int inw, int inh, int bits, int outw, int outh) {
    vg_rel((void **)&VG.out);
    vg_rel((void **)&VG.in); VG.intex = NULL; VG.islice = 0;
    vg_rel((void **)&VG.vp);
    vg_rel((void **)&VG.venum);
    VG.iw = inw; VG.ih = inh; VG.ibits = bits;
    VG.ow = outw; VG.oh = outh;

    D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd;
    memset(&cd, 0, sizeof cd);
    cd.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    cd.InputWidth = (UINT)inw;
    cd.InputHeight = (UINT)inh;
    cd.OutputWidth = (UINT)outw;
    cd.OutputHeight = (UINT)outh;
    cd.InputFrameRate.Numerator = 60; cd.InputFrameRate.Denominator = 1;
    cd.OutputFrameRate.Numerator = 60; cd.OutputFrameRate.Denominator = 1;
    cd.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
    HRESULT hr = ID3D11VideoDevice_CreateVideoProcessorEnumerator(VG.vdev, &cd, &VG.venum);
    if (FAILED(hr)) return vg_fail_locked("CreateVideoProcessorEnumerator", hr);

    UINT sup = 0;
    DXGI_FORMAT ifmt = bits == 10 ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12;
    hr = ID3D11VideoProcessorEnumerator_CheckVideoProcessorFormat(VG.venum, ifmt, &sup);
    if (FAILED(hr) || !(sup & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT))
        return vg_fail_locked("вход 10/8 бит", hr);
    hr = ID3D11VideoProcessorEnumerator_CheckVideoProcessorFormat(VG.venum, DXGI_FORMAT_B8G8R8A8_UNORM, &sup);
    if (FAILED(hr) || !(sup & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT))
        return vg_fail_locked("выход BGRA", hr);

    hr = ID3D11VideoDevice_CreateVideoProcessor(VG.vdev, VG.venum, 0, &VG.vp);
    if (FAILED(hr)) return vg_fail_locked("CreateVideoProcessor", hr);

    ID3D11VideoContext_VideoProcessorSetStreamFrameFormat(VG.vctx, VG.vp, 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
    RECT src = { 0, 0, inw, inh };
    ID3D11VideoContext_VideoProcessorSetStreamSourceRect(VG.vctx, VG.vp, 0, TRUE, &src);
    int dw, dh;                                  /* вписать с пропорциями, поля — чёрные */
    if ((i64)inw * outh > (i64)inh * outw) { dw = outw; dh = (int)((i64)inh * outw / inw); }
    else { dh = outh; dw = (int)((i64)inw * outh / inh); }
    if (dw < 1) dw = 1;
    if (dh < 1) dh = 1;
    int dx = (outw - dw) / 2, dy = (outh - dh) / 2;
    RECT dst = { dx, dy, dx + dw, dy + dh };
    ID3D11VideoContext_VideoProcessorSetStreamDestRect(VG.vctx, VG.vp, 0, TRUE, &dst);
    ID3D11VideoContext_VideoProcessorSetOutputTargetRect(VG.vctx, VG.vp, FALSE, NULL);
    D3D11_VIDEO_COLOR bg;
    memset(&bg, 0, sizeof bg);
    bg.RGBA.A = 1.0f;
    ID3D11VideoContext_VideoProcessorSetOutputBackgroundColor(VG.vctx, VG.vp, FALSE, &bg);
    vg_colors();
    return true;
}

/* Создать/подогнать swapchain под область (только главный поток, под mu). */
static bool vg_swap_locked(int w, int h) {
    if (!VG.dev) return false;
    if (!VG.fac) return vg_fail_locked("нет IDXGIFactory2", E_FAIL);
    if (VG.swap && VG.swap_dev == VG.dev && VG.sw == w && VG.sh == h) return true;
    if (VG.swap) vg_swap_down_locked();
    DXGI_SWAP_CHAIN_DESC1 sd;
    memset(&sd, 0, sizeof sd);
    sd.Width = (UINT)w;
    sd.Height = (UINT)h;
    sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = 3;                          /* запас: Present(0) не должен будить декодер */
    sd.Scaling = DXGI_SCALING_STRETCH;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    sd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    HRESULT hr = IDXGIFactory2_CreateSwapChainForComposition(VG.fac, (IUnknown *)VG.dev, &sd, NULL, &VG.swap);
    if (FAILED(hr)) return vg_fail_locked("CreateSwapChainForComposition", hr);
    VG.swap_dev = VG.dev;
    ((IUnknown *)VG.dev)->lpVtbl->AddRef((IUnknown *)VG.dev);
    VG.sw = w; VG.sh = h;
    win_log("wv gpu: swapchain %dx%d x3 (~%d МБ)", w, h, (int)((i64)w * h * 4 * 3 >> 20));
    return true;
}

/* ======================= поток декодера ======================= */

/* Аварийный откат без правки кода: ASTRA_GPU=0 — старый путь (кадр в системную память,
 * stb+GDI). Проверяется один раз; не путать с VG.off (тот сбрасывается в vidgpu_reset). */
static bool vg_env_off(void) {
    static atomic_int st = ATOMIC_VAR_INIT(-1);
    int v = atomic_load(&st);
    if (v < 0) {
        const char *e = getenv("ASTRA_GPU");
        v = e && e[0] == '0' && !e[1];
        if (v) win_log("wv gpu off: ASTRA_GPU=0 (старый путь показа)");
        atomic_store(&st, v);
    }
    return v != 0;
}

bool vidgpu_ok(void) { return !vg_env_off() && !atomic_load(&VG.off); }

bool vidgpu_frame(const void *hwframe, void *device, void *context, int w, int h, int bits) {
    const AVFrame *f = (const AVFrame *)hwframe;
    if (!f || !device || !context || w < 2 || h < 2 || (bits != 8 && bits != 10)) return false;
    if (vg_env_off()) return false;
    if (f->format != AV_PIX_FMT_D3D11) return false;
    ID3D11Texture2D *tex = (ID3D11Texture2D *)(uintptr_t)f->data[0];
    if (!tex) return false;
    UINT slice = (UINT)(uintptr_t)f->data[1];
    if (atomic_load(&VG.off) || !vg_mu()) return false;

    mutex_lock(VG.mu);
    if (atomic_load(&VG.off)) { mutex_unlock(VG.mu); return false; }
    if (!VG.active) { mutex_unlock(VG.mu); return true; }   /* просмотр закончился: кадр не нужен */
    if (!vg_pub_dev_locked(device, context)) { mutex_unlock(VG.mu); return false; }
    if (VG.swap && VG.swap_dev != VG.dev) {                  /* swapchain старого устройства: главный поток пересоздаст */
        mutex_unlock(VG.mu);
        return true;
    }
    if (!VG.swap || VG.sw != VG.aw || VG.sh != VG.ah || VG.aw < 2 || VG.ah < 2) {
        /* главный поток ещё не создал swapchain (окно не заявило область): кадр пропускаем,
         * это не ошибка — следующий покажем. */
        mutex_unlock(VG.mu);
        return true;
    }
    if (!VG.vp || VG.iw != w || VG.ih != h || VG.ibits != bits || VG.ow != (int)VG.sw || VG.oh != (int)VG.sh) {
        if (!vg_vp_locked(w, h, bits, (int)VG.sw, (int)VG.sh)) { mutex_unlock(VG.mu); return false; }
    }
    if (!VG.out) {
        ID3D11Texture2D *bb = NULL;
        HRESULT hr = IDXGISwapChain_GetBuffer((IDXGISwapChain *)VG.swap, 0, &IID_ID3D11Texture2D, (void **)&bb);
        if (SUCCEEDED(hr)) {
            D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC od;
            memset(&od, 0, sizeof od);
            od.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
            od.Texture2D.MipSlice = 0;
            hr = ID3D11VideoDevice_CreateVideoProcessorOutputView(VG.vdev, (ID3D11Resource *)bb, VG.venum, &od, &VG.out);
            bb->lpVtbl->Release(bb);
        }
        if (FAILED(hr)) { vg_fail_locked("output view", hr); mutex_unlock(VG.mu); return false; }
    }
    if (!VG.in || VG.intex != tex || VG.islice != slice) {
        vg_rel((void **)&VG.in);
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC iv;
        memset(&iv, 0, sizeof iv);
        iv.FourCC = 0;                           /* NV12/P010: FOURCC не нужен */
        iv.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        iv.Texture2D.ArraySlice = slice;
        HRESULT hr = ID3D11VideoDevice_CreateVideoProcessorInputView(VG.vdev, (ID3D11Resource *)tex, VG.venum, &iv, &VG.in);
        if (FAILED(hr)) { vg_fail_locked("input view", hr); mutex_unlock(VG.mu); return false; }
        VG.intex = tex;
        VG.islice = slice;
    }

    D3D11_VIDEO_PROCESSOR_STREAM st;
    memset(&st, 0, sizeof st);
    st.Enable = TRUE;
    st.OutputIndex = 0;
    st.pInputSurface = VG.in;
    i64 t0 = now_ms();
    HRESULT hr = ID3D11VideoContext_VideoProcessorBlt(VG.vctx, VG.vp, VG.out, 0, 1, &st);
    i64 t1 = now_ms();
    if (SUCCEEDED(hr)) {
        if (!VG.nowait_bad) {
            hr = IDXGISwapChain1_Present(VG.swap, 0, DXGI_PRESENT_DO_NOT_WAIT);
            if (hr == E_INVALIDARG) {            /* старый драйвер не знает DO_NOT_WAIT */
                VG.nowait_bad = true;
                win_log("wv gpu: Present DO_NOT_WAIT не поддержан, обычный Present");
                hr = IDXGISwapChain1_Present(VG.swap, 0, 0);
            }
        } else {
            hr = IDXGISwapChain1_Present(VG.swap, 0, 0);
        }
    }
    i64 t2 = now_ms();
    if (FAILED(hr) && hr != DXGI_ERROR_WAS_STILL_DRAWING) {
        vg_fail_locked("Present", hr);
        mutex_unlock(VG.mu);
        return false;
    }
    if (hr == DXGI_ERROR_WAS_STILL_DRAWING) VG.skip++;
    if (SUCCEEDED(hr)) {
        if (!VG.ready) win_log("wv gpu: первый кадр %dx%d -> %dx%d %db", w, h, (int)VG.sw, (int)VG.sh, bits);
        VG.ready = true;                         /* кадр в swapchain; WAS_STILL_DRAWING — показываем прошлый */
    }
    VG.acc += t1 - t0;
    VG.pacc += t2 - t1;
    if (t1 - t0 > VG.mx) VG.mx = (int)(t1 - t0);
    if (t2 - t1 > VG.pmx) VG.pmx = (int)(t2 - t1);
    if (++VG.n >= 120) {
        win_log("wv gpu: blt avg=%.1f max=%d | present avg=%.1f max=%d skip=%d | %dx%d->%dx%d %db",
                (double)VG.acc / VG.n, VG.mx, (double)VG.pacc / VG.n, VG.pmx, VG.skip,
                w, h, (int)VG.sw, (int)VG.sh, bits);
        VG.acc = VG.pacc = 0;
        VG.mx = VG.pmx = 0;
        VG.n = 0;
        VG.skip = 0;
    }
    mutex_unlock(VG.mu);
    return true;
}

/* Перед освобождением устройства декодера: наши view/processor держат его ресурсы. */
void vidgpu_reset(void) {
    if (!vg_mu()) return;
    mutex_lock(VG.mu);
    vg_down_locked();
    vg_rel((void **)&VG.dev);
    vg_rel((void **)&VG.dxd);
    vg_rel((void **)&VG.fac);
    VG.ctx = NULL;
    atomic_store(&VG.off, false);
    VG.off_logged = false;
    mutex_unlock(VG.mu);
}

/* ======================= главный поток ======================= */

void vidgpu_begin(void) {
    if (!vg_mu()) return;
    mutex_lock(VG.mu);
    VG.off_logged = false;
    VG.active = !vg_env_off();
    mutex_unlock(VG.mu);
}

void vidgpu_area(int x, int y, int w, int h) {
    if (!vg_mu()) return;
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    mutex_lock(VG.mu);
    if (!VG.active || w < 2 || h < 2) {
        /* просмотр закончился/область скрыта: снять визуал и освободить 3 буфера BGRA */
        if (VG.dc) { vgdc_drop(VG.dc); VG.dc_hidden = true; }
        vg_swap_down_locked();
        VG.ax = VG.ay = VG.aw = VG.ah = 0;
        mutex_unlock(VG.mu);
        return;
    }
    VG.ax = x; VG.ay = y; VG.aw = w; VG.ah = h;
    if (VG.swap && VG.dev && VG.swap_dev != VG.dev) {   /* сменился декодер — старый swapchain не годится */
        if (VG.dc) { vgdc_drop(VG.dc); VG.dc_hidden = true; }
        vg_swap_down_locked();
    }
    if (!VG.dev || !VG.ready) {                  /* нет устройства/первого кадра — показывать нечего */
        if (VG.dc && !VG.dc_hidden) { vgdc_hide(VG.dc); VG.dc_hidden = true; }
        if (VG.dev) vg_swap_locked(w, h);         /* swapchain готовим заранее: первый кадр не ждёт */
        mutex_unlock(VG.mu);
        return;
    }
    if (!vg_swap_locked(w, h)) { mutex_unlock(VG.mu); return; }
    if (!VG.dc) {
        VG.dc = vgdc_new(gb_video_parent());
        if (!VG.dc) { vg_fail_locked("DirectComposition", E_FAIL); mutex_unlock(VG.mu); return; }
        VG.dc_hidden = true;
        win_log("wv gpu: визуал %dx%d @ %d,%d", w, h, x, y);
    }
    if (!vgdc_set(VG.dc, VG.swap, x, y, w, h)) {
        vg_fail_locked("DComp Commit", E_FAIL);
        mutex_unlock(VG.mu);
        return;
    }
    VG.dc_hidden = false;
    mutex_unlock(VG.mu);
}

/* Кадр пошёл в растр окна (камера или софт-декод): визуал GPU больше не актуален, пока не придёт
 * новый GPU-кадр. Вызывается из потока показа/приёма — DComp отсюда не трогаем. */
void vidgpu_put_cpu(void) {
    if (!vg_mu()) return;
    mutex_lock(VG.mu);
    VG.ready = false;
    mutex_unlock(VG.mu);
}

void vidgpu_hide(void) {
    if (!vg_mu()) return;
    mutex_lock(VG.mu);
    VG.ready = false;                            /* визуал снимает главный поток в vidgpu_area */
    mutex_unlock(VG.mu);
}

void vidgpu_close(void) {
    if (!vg_mu()) return;
    mutex_lock(VG.mu);
    VG.active = false;
    VG.ready = false;
    vg_swap_down_locked();                       /* наши refs; содержимое визуала снимет vidgpu_area */
    vg_down_locked();
    vg_rel((void **)&VG.dev);
    vg_rel((void **)&VG.dxd);
    vg_rel((void **)&VG.fac);
    VG.ctx = NULL;
    VG.ax = VG.ay = VG.aw = VG.ah = 0;
    atomic_store(&VG.off, false);
    VG.off_logged = false;
    mutex_unlock(VG.mu);
}

size_t vidgpu_bytes(void) {
    if (!vg_mu()) return 0;
    mutex_lock(VG.mu);
    size_t n = VG.swap && VG.sw > 0 && VG.sh > 0 ? (size_t)VG.sw * (size_t)VG.sh * 4 * 3 : 0;
    mutex_unlock(VG.mu);
    return n;
}

#else /* не Windows или обычная сборка без ASTRA_VIDEO: GPU-показ недоступен, старый путь работает как раньше */

size_t vidgpu_bytes(void) { return 0; }
bool vidgpu_ok(void) { return false; }
void vidgpu_begin(void) {}
void vidgpu_area(int x, int y, int w, int h) { (void)x; (void)y; (void)w; (void)h; }
void vidgpu_hide(void) {}
void vidgpu_put_cpu(void) {}
void vidgpu_close(void) {}
bool vidgpu_frame(const void *hwframe, void *device, void *context, int w, int h, int bits) {
    (void)hwframe; (void)device; (void)context; (void)w; (void)h; (void)bits;
    return false;
}
void vidgpu_reset(void) {}

#endif /* ASTRA_VIDEO && _WIN32 */
