/* vidgpu_dc.cpp — DirectComposition: показать swapchain трансляции поверх области окна.
 *
 * Зачем отдельный файл на C++: в dcomp.h перегруженные SetOffsetX/SetClip описаны так, что
 * в C они дают повторяющиеся поля структуры; C++ компилятор разбирает перегрузки сам.
 * Снаружи — узкий C-интерфейс (extern "C"), все вызовы DirectComposition идут из главного
 * потока (создание/смещение/скрытие визуала), поток декодера только Present'ит swapchain.
 *
 * Визуал — прямоугольник в клиентских пикселях окна; содержимое — композиционный swapchain
 * ровно того же размера, поэтому картинка не растягивается и не вылезает за область.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <dcomp.h>
#include <dxgi1_2.h>
#include <new>

struct VgDc {
    IDCompositionDevice *dev;
    IDCompositionTarget *target;
    IDCompositionVisual *vis;
    IDCompositionRectangleClip *clip;
    IDXGISwapChain1 *swap;                   /* своя ссылка на содержимое */
    int x, y, w, h;
    bool shown;
};

static void vgdc_release(VgDc *d) {
    if (!d) return;
    if (d->swap) { d->swap->Release(); d->swap = NULL; }
    if (d->clip) { d->clip->Release(); d->clip = NULL; }
    if (d->vis) { d->vis->Release(); d->vis = NULL; }
    if (d->target) { d->target->Release(); d->target = NULL; }
    if (d->dev) { d->dev->Release(); d->dev = NULL; }
}

extern "C" {

VgDc *vgdc_new(void *hwnd) {
    if (!hwnd) return NULL;
    VgDc *d = new (std::nothrow) VgDc();
    if (!d) return NULL;
    HRESULT hr = DCompositionCreateDevice(NULL, __uuidof(IDCompositionDevice), (void **)&d->dev);
    if (SUCCEEDED(hr)) hr = d->dev->CreateTargetForHwnd((HWND)hwnd, TRUE, &d->target);
    if (SUCCEEDED(hr)) hr = d->dev->CreateVisual(&d->vis);
    if (SUCCEEDED(hr)) hr = d->target->SetRoot(d->vis);
    if (SUCCEEDED(hr)) hr = d->dev->CreateRectangleClip(&d->clip);
    if (SUCCEEDED(hr)) hr = d->vis->SetClip(d->clip);
    if (SUCCEEDED(hr)) hr = d->dev->Commit();
    if (FAILED(hr)) { vgdc_release(d); delete d; return NULL; }
    return d;
}

int vgdc_set(VgDc *d, void *swapchain, int x, int y, int w, int h) {
    if (!d || !swapchain || w < 1 || h < 1) return 0;
    IDXGISwapChain1 *s = (IDXGISwapChain1 *)swapchain;
    if (d->swap == s && d->shown && d->x == x && d->y == y && d->w == w && d->h == h) return 1;
    if (d->swap != s) {
        s->AddRef();
        if (d->shown) d->vis->SetContent(NULL);
        if (d->swap) d->swap->Release();
        d->swap = s;
        d->vis->SetContent(s);
    } else if (!d->shown) {
        d->vis->SetContent(s);
    }
    d->vis->SetOffsetX((float)x);
    d->vis->SetOffsetY((float)y);
    d->clip->SetLeft(0.0f);
    d->clip->SetTop(0.0f);
    d->clip->SetRight((float)w);
    d->clip->SetBottom((float)h);
    HRESULT hr = d->dev->Commit();
    if (FAILED(hr)) return 0;
    d->x = x; d->y = y; d->w = w; d->h = h;
    d->shown = true;
    return 1;
}

void vgdc_hide(VgDc *d) {
    if (!d || !d->shown) return;
    d->vis->SetContent(NULL);
    d->dev->Commit();
    d->shown = false;
    d->x = d->y = d->w = d->h = 0;
}

/* Снять содержимое и отпустить свою ссылку на swapchain (визуал остаётся жить). */
void vgdc_drop(VgDc *d) {
    if (!d) return;
    if (d->shown) {
        d->vis->SetContent(NULL);
        d->dev->Commit();
        d->shown = false;
        d->x = d->y = d->w = d->h = 0;
    }
    if (d->swap) { d->swap->Release(); d->swap = NULL; }
}

void vgdc_free(VgDc *d) {
    if (!d) return;
    if (d->shown) vgdc_hide(d);
    vgdc_release(d);
    delete d;
}

} /* extern "C" */
