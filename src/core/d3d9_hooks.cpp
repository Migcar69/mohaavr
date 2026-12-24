#include "d3d9_hooks.h"
#include "d3d9_vtbl.h"
#include "vtable.h"
#include "crash.h"
#include "config.h"
#include "capture.h"
#include "compat.h"
#include "dinput_hooks.h"
#include "autotest.h"
#include "../vr/stereo.h"
#include "imagefile.h"
#include "postfx.h"
#include "../game/game.h"
#include "log.h"
#include <windows.h>
#include <mmsystem.h>
#include <string>
#pragma comment(lib, "winmm.lib")

namespace pcvr {

int (*gl_last_positions)(const float (**xyz)[3]) = nullptr;


namespace {

IDirect3DDevice9* g_device = nullptr;
HWND g_window = nullptr;

// --- funzioni originali
typedef HRESULT(STDMETHODCALLTYPE* PFN_CreateDevice)(IDirect3D9*, UINT, D3DDEVTYPE, HWND, DWORD, D3DPRESENT_PARAMETERS*, IDirect3DDevice9**);
typedef HRESULT(STDMETHODCALLTYPE* PFN_Reset)(IDirect3DDevice9*, D3DPRESENT_PARAMETERS*);
typedef HRESULT(STDMETHODCALLTYPE* PFN_Present)(IDirect3DDevice9*, const RECT*, const RECT*, HWND, const RGNDATA*);
typedef HRESULT(STDMETHODCALLTYPE* PFN_BeginScene)(IDirect3DDevice9*);
typedef HRESULT(STDMETHODCALLTYPE* PFN_Clear)(IDirect3DDevice9*, DWORD, const D3DRECT*, DWORD, D3DCOLOR, float, DWORD);
typedef HRESULT(STDMETHODCALLTYPE* PFN_DrawPrimitive)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, UINT);
typedef HRESULT(STDMETHODCALLTYPE* PFN_DrawIndexedPrimitive)(IDirect3DDevice9*, D3DPRIMITIVETYPE, INT, UINT, UINT, UINT, UINT);
typedef HRESULT(STDMETHODCALLTYPE* PFN_DrawPrimitiveUP)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, const void*, UINT);
typedef HRESULT(STDMETHODCALLTYPE* PFN_DrawIndexedPrimitiveUP)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, UINT, UINT, const void*, D3DFORMAT, const void*, UINT);

typedef HRESULT(STDMETHODCALLTYPE* PFN_CreateTexture)(IDirect3DDevice9*, UINT, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL, IDirect3DTexture9**, HANDLE*);
typedef HRESULT(STDMETHODCALLTYPE* PFN_CreateVolumeTexture)(IDirect3DDevice9*, UINT, UINT, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL, IDirect3DVolumeTexture9**, HANDLE*);
typedef HRESULT(STDMETHODCALLTYPE* PFN_CreateCubeTexture)(IDirect3DDevice9*, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL, IDirect3DCubeTexture9**, HANDLE*);
typedef HRESULT(STDMETHODCALLTYPE* PFN_CreateVertexBuffer)(IDirect3DDevice9*, UINT, DWORD, DWORD, D3DPOOL, IDirect3DVertexBuffer9**, HANDLE*);
typedef HRESULT(STDMETHODCALLTYPE* PFN_CreateIndexBuffer)(IDirect3DDevice9*, UINT, DWORD, D3DFORMAT, D3DPOOL, IDirect3DIndexBuffer9**, HANDLE*);
PFN_CreateTexture o_CreateTexture;
PFN_CreateVolumeTexture o_CreateVolumeTexture;
PFN_CreateCubeTexture o_CreateCubeTexture;
PFN_CreateVertexBuffer o_CreateVertexBuffer;
PFN_CreateIndexBuffer o_CreateIndexBuffer;

PFN_CreateDevice o_CreateDevice;
PFN_Reset o_Reset;
PFN_Present o_Present;
PFN_BeginScene o_BeginScene;
PFN_Clear o_Clear;
PFN_DrawPrimitive o_DrawPrimitive;
PFN_DrawIndexedPrimitive o_DrawIndexedPrimitive;
PFN_DrawPrimitiveUP o_DrawPrimitiveUP;
PFN_DrawIndexedPrimitiveUP o_DrawIndexedPrimitiveUP;

// --- statistiche
unsigned g_draws_frame = 0, g_draws_period = 0, g_frames_period = 0, g_scenes_frame = 0;
DWORD g_period_start = 0;
bool g_key_down = false;

const char* swap_name(D3DSWAPEFFECT s) {
    switch (s) {
    case D3DSWAPEFFECT_DISCARD: return "DISCARD";
    case D3DSWAPEFFECT_FLIP: return "FLIP";
    case D3DSWAPEFFECT_COPY: return "COPY";
    default: return "?";
    }
}

void log_pp(const char* what, const D3DPRESENT_PARAMETERS& p) {
    logf("%s: %ux%u %s x%u buffer, %s, swap %s, finestra=%d, refresh=%u, intervallo=0x%X, depth=%d (%s), flags=0x%X, hwnd=%p, ms=%d",
         what, p.BackBufferWidth, p.BackBufferHeight, format_name(p.BackBufferFormat), p.BackBufferCount,
         p.EnableAutoDepthStencil ? "auto depth" : "senza depth", swap_name(p.SwapEffect), p.Windowed,
         p.FullScreen_RefreshRateInHz, p.PresentationInterval, p.EnableAutoDepthStencil,
         format_name(p.AutoDepthStencilFormat), p.Flags, p.hDeviceWindow, (int)p.MultiSampleType);
}

// Rende la finestra del gioco una finestra normale con l'area client grande quanto il backbuffer.
void fix_window(HWND hwnd, UINT w, UINT h) {
    if (!hwnd || !w || !h) return;
    LONG style = GetWindowLongW(hwnd, GWL_STYLE);
    LONG ex = GetWindowLongW(hwnd, GWL_EXSTYLE);
    if (cfg().window_border) style = (style & ~WS_POPUP) | WS_OVERLAPPEDWINDOW;
    ex &= ~WS_EX_TOPMOST;
    SetWindowLongW(hwnd, GWL_STYLE, style);
    SetWindowLongW(hwnd, GWL_EXSTYLE, ex);
    RECT r = {0, 0, (LONG)w, (LONG)h};
    AdjustWindowRectEx(&r, (DWORD)style, GetMenu(hwnd) != nullptr, (DWORD)ex);
    int ww = r.right - r.left, wh = r.bottom - r.top;
    RECT wa;
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
    int x = wa.left + ((wa.right - wa.left) - ww) / 2, y = wa.top + ((wa.bottom - wa.top) - wh) / 2;
    if (x < wa.left) x = wa.left;
    if (y < wa.top) y = wa.top;
    SetWindowPos(hwnd, HWND_NOTOPMOST, x, y, ww, wh, SWP_FRAMECHANGED | SWP_SHOWWINDOW);
}

// [display] always_active = 1: molti giochi vecchi si fermano (niente piu' fotogrammi) quando la finestra perde il
// primo piano. In VR la finestra puo' perderlo (dashboard di SteamVR, altre finestre), e nelle prove automatiche
// basta usare il PC. Togliamo al gioco i messaggi di disattivazione: per lui la finestra resta sempre attiva.
WNDPROC g_game_wndproc = nullptr;
LRESULT CALLBACK active_wndproc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (getenv("PCVR_LOG_SYSMSG")) {   // prove: chi mette la finestra in modalita' menu di sistema
        static int n = 0;
        if ((m == WM_SYSCOMMAND || m == WM_SYSKEYDOWN || m == WM_SYSKEYUP || m == WM_ENTERMENULOOP || m == WM_SYSCHAR ||
             m == WM_INITMENU || m == WM_NCLBUTTONDOWN || m == WM_ENTERSIZEMOVE) && n++ < 50)
            logf("finestra: messaggio 0x%X wParam 0x%X lParam 0x%X", m, (unsigned)w, (unsigned)l);
    }
    // con la VR il tasto del ricentro ([vr] recenter_key, F9) e' nostro: non arriva al gioco (in MOHAA F9 = caricamento
    // rapido della partita)
    if ((m == WM_KEYDOWN || m == WM_KEYUP || m == WM_SYSKEYDOWN || m == WM_SYSKEYUP) && cfg().vr_enabled &&
        cfg().vr_recenter_key && (int)w == cfg().vr_recenter_key)
        return 0;
    switch (m) {
    case WM_ACTIVATEAPP: if (!w) return 0; break;
    case WM_ACTIVATE: if (LOWORD(w) == WA_INACTIVE) return 0; break;
    case WM_NCACTIVATE: if (!w) return DefWindowProcW(h, m, TRUE, l); break;
    case WM_KILLFOCUS: return 0;
    }
    return CallWindowProcW(g_game_wndproc, h, m, w, l);
}
void keep_active(HWND hwnd) {
    if (!cfg().always_active || !hwnd || g_game_wndproc) return;
    g_game_wndproc = (WNDPROC)SetWindowLongPtrW(hwnd, GWLP_WNDPROC, (LONG_PTR)active_wndproc);
    logf("always_active: la finestra %p resta attiva per il gioco anche senza il primo piano%s", hwnd,
         g_game_wndproc ? "" : " (NON RIUSCITO)");
}

// Applica windowed=1: ritorna true se ha cambiato qualcosa.
bool apply_windowed(D3DPRESENT_PARAMETERS* p, HWND focus) {
    if (!cfg().windowed || p->Windowed) return false;
    p->Windowed = TRUE;
    p->FullScreen_RefreshRateInHz = 0;
    UINT pi = p->PresentationInterval;
    if (pi != D3DPRESENT_INTERVAL_DEFAULT && pi != D3DPRESENT_INTERVAL_ONE && pi != D3DPRESENT_INTERVAL_IMMEDIATE)
        p->PresentationInterval = D3DPRESENT_INTERVAL_DEFAULT;
    fix_window(p->hDeviceWindow ? p->hDeviceWindow : focus, p->BackBufferWidth, p->BackBufferHeight);
    return true;
}

// [display] fps_limit: aspetta prima del Present (attesa precisa: Sleep fino a 2 ms dalla scadenza, poi giro a vuoto)
void limit_fps() {
    int lim = cfg().fps_limit;
    if (lim <= 0) return;
    static LARGE_INTEGER freq{}, next{};
    if (!freq.QuadPart) { QueryPerformanceFrequency(&freq); timeBeginPeriod(1); }
    LONGLONG period = freq.QuadPart / lim;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (!next.QuadPart || now.QuadPart - next.QuadPart > period * 4) next.QuadPart = now.QuadPart;  // primo o in ritardo
    while (now.QuadPart < next.QuadPart) {
        LONGLONG left_ms = (next.QuadPart - now.QuadPart) * 1000 / freq.QuadPart;
        if (left_ms > 2) Sleep((DWORD)(left_ms - 2));
        QueryPerformanceCounter(&now);
    }
    next.QuadPart += period;
}

// --- device
HRESULT STDMETHODCALLTYPE hk_Reset(IDirect3DDevice9* d, D3DPRESENT_PARAMETERS* p) {
    capture::on_reset();
    stereo::on_reset();
    postfx::on_reset();
    if (p) {
        log_pp("Reset (richiesto dal gioco)", *p);
        if (apply_windowed(p, nullptr)) log_pp("Reset (in finestra)", *p);
    }
    HRESULT hr = o_Reset(d, p);
    logf("Reset -> 0x%08X", (unsigned)hr);
    return hr;
}

HRESULT STDMETHODCALLTYPE hk_Present(IDirect3DDevice9* d, const RECT* src, const RECT* dst, HWND wnd, const RGNDATA* dirty) {
    stereo::end_lazy(d);
    game::before_present(d);    // il modulo puo' ancora disegnare nel fotogramma (puntatore dei menu...)
    if (capture::active() && stereo::enabled()) stereo::request_dump(capture::dir() + "\\vr");
    capture::on_present(d);
    autotest::before_present(d);
    stereo::on_present(d);
    postfx::apply_window(d);    // la rampa di gamma del gioco in finestra (dopo la VR: lo schermo virtuale la applica da se')
    game::on_present(d);        // anche senza VR (pad, letture della memoria del gioco)
    limit_fps();
    HRESULT hr = o_Present(d, src, dst, wnd, dirty);
    g_frame++;

    const Config& c = cfg();
    g_frames_period++;
    g_draws_period += g_draws_frame;
    DWORD now = GetTickCount();
    if (!g_period_start) g_period_start = now;
    if (c.log_every_seconds > 0 && now - g_period_start >= (DWORD)c.log_every_seconds * 1000) {
        float secs = (now - g_period_start) / 1000.0f;
        logf("%.1f fps, %u draw per fotogramma (ultimo: %u draw, %u scene)", g_frames_period / secs,
             g_draws_period / g_frames_period, g_draws_frame, g_scenes_frame);
        g_period_start = now;
        g_frames_period = g_draws_period = 0;
    }
    unsigned draws_last = g_draws_frame;
    g_draws_frame = g_scenes_frame = 0;

    // cattura: tasto (Shift = passo passo) o fotogramma fissato
    bool down = c.capture_key && (GetAsyncKeyState(c.capture_key) & 0x8000);
    bool steps_down = c.capture_steps_key && (GetAsyncKeyState(c.capture_steps_key) & 0x8000);
    if ((down || steps_down) && !g_key_down) {
        bool shift = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
        capture::request(steps_down || (shift && !c.capture_steps_key));
    }
    g_key_down = down || steps_down;
    for (int f : c.capture_frames)
        if (g_frame == (unsigned)f) capture::request(c.capture_steps);
    capture::after_present(d);
    autotest::on_frame(d, g_window, draws_last);

    if (c.exit_after_frame >= 0 && g_frame >= (unsigned)c.exit_after_frame) {
        logf("exit_after_frame=%d raggiunto: chiudo il processo", c.exit_after_frame);
        TerminateProcess(GetCurrentProcess(), 0);
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE hk_BeginScene(IDirect3DDevice9* d) {
    g_scenes_frame++;
    return o_BeginScene(d);
}

HRESULT STDMETHODCALLTYPE hk_Clear(IDirect3DDevice9* d, DWORD n, const D3DRECT* r, DWORD f, D3DCOLOR c, float z, DWORD s) {
    stereo::end_lazy(d);
    capture::on_clear(d, n, r, f, c, z, s);
    stereo::on_clear(d, n, r, f, c, z, s);
    return o_Clear(d, n, r, f, c, z, s);
}

// Ogni draw: statistiche, cattura (se attiva), stereo (se la VR e' attiva), poi il draw del gioco.
template <class F>
HRESULT do_draw(IDirect3DDevice9* d, const capture::DrawCall& dc, F original) {
    g_draws_frame++;
    bool cap = capture::active();
    if (!cap && !stereo::enabled()) return original();
    if (cap) { stereo::end_lazy(d); capture::on_draw(d, dc); }
    bool in_eyes = stereo::enabled() && stereo::on_draw(d, dc, original);
    // specchio sul desktop spento: il mondo 3D va solo negli occhi (meno lavoro per la CPU); in cattura si disegna.
    // Finche' i draw 3D non superano vr_min_3d_draws il fotogramma puo' ancora finire sullo schermo virtuale, che e'
    // la copia del backbuffer: quei draw vanno anche li' (Undying: il testo del diario passa per 3D, 5 draw; senza,
    // nel visore il libro era vuoto e sul monitor il testo c'era solo nei fotogrammi catturati)
    if (in_eyes && !cfg().vr_mirror && !cap && stereo::frame_draws3d() > cfg().vr_min_3d_draws) return D3D_OK;
    stereo::end_lazy(d);   // il draw nella finestra va nel backbuffer vero
    HRESULT hr = original();
    if (cap) capture::after_draw(d);
    return hr;
}

HRESULT STDMETHODCALLTYPE hk_DrawPrimitive(IDirect3DDevice9* d, D3DPRIMITIVETYPE t, UINT sv, UINT pc) {
    capture::DrawCall dc;
    dc.kind = capture::DrawKind::Prim;
    dc.type = t; dc.start_vertex = sv; dc.prim_count = pc;
    return do_draw(d, dc, [&] { return o_DrawPrimitive(d, t, sv, pc); });
}

HRESULT STDMETHODCALLTYPE hk_DrawIndexedPrimitive(IDirect3DDevice9* d, D3DPRIMITIVETYPE t, INT bv, UINT mi, UINT nv, UINT si, UINT pc) {
    capture::DrawCall dc;
    dc.kind = capture::DrawKind::Indexed;
    dc.type = t; dc.base_vertex = bv; dc.min_index = mi; dc.num_vertices = nv; dc.start_index = si; dc.prim_count = pc;
    return do_draw(d, dc, [&] { return o_DrawIndexedPrimitive(d, t, bv, mi, nv, si, pc); });
}

HRESULT STDMETHODCALLTYPE hk_DrawPrimitiveUP(IDirect3DDevice9* d, D3DPRIMITIVETYPE t, UINT pc, const void* v, UINT stride) {
    capture::DrawCall dc;
    dc.kind = capture::DrawKind::PrimUP;
    dc.type = t; dc.prim_count = pc; dc.up_vertices = v; dc.up_stride = stride;
    return do_draw(d, dc, [&] { return o_DrawPrimitiveUP(d, t, pc, v, stride); });
}

HRESULT STDMETHODCALLTYPE hk_DrawIndexedPrimitiveUP(IDirect3DDevice9* d, D3DPRIMITIVETYPE t, UINT mi, UINT nv, UINT pc,
                                                    const void* idx, D3DFORMAT ifmt, const void* v, UINT stride) {
    capture::DrawCall dc;
    dc.kind = capture::DrawKind::IndexedUP;
    dc.type = t; dc.min_index = mi; dc.num_vertices = nv; dc.prim_count = pc;
    dc.up_indices = idx; dc.up_index_fmt = ifmt; dc.up_vertices = v; dc.up_stride = stride;
    return do_draw(d, dc, [&] { return o_DrawIndexedPrimitiveUP(d, t, mi, nv, pc, idx, ifmt, v, stride); });
}

// --- D3D9Ex (serve alla VR per condividere le texture con OpenXR) non accetta D3DPOOL_MANAGED:
// le risorse managed diventano DEFAULT; le texture anche DYNAMIC, cosi' restano bloccabili (Lock).
bool g_ex = false;
unsigned g_pool_remaps = 0;
void remap_pool(D3DPOOL& pool, DWORD& usage, bool texture) {
    if (!g_ex || pool != D3DPOOL_MANAGED) return;
    pool = D3DPOOL_DEFAULT;
    if (texture && !(usage & (D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL))) usage |= D3DUSAGE_DYNAMIC;
    if (g_pool_remaps++ == 0) logf("D3D9Ex: le risorse D3DPOOL_MANAGED vengono create in D3DPOOL_DEFAULT (texture DYNAMIC)");
}

HRESULT STDMETHODCALLTYPE hk_CreateTexture(IDirect3DDevice9* d, UINT w, UINT h, UINT l, DWORD u, D3DFORMAT f, D3DPOOL p, IDirect3DTexture9** o, HANDLE* sh) {
    remap_pool(p, u, true);
    HRESULT hr = o_CreateTexture(d, w, h, l, u, f, p, o, sh);
    if (FAILED(hr) && g_ex && (u & D3DUSAGE_DYNAMIC)) logf("CreateTexture %ux%u %s DYNAMIC fallita 0x%08X", w, h, format_name(f), (unsigned)hr);
    return hr;
}
HRESULT STDMETHODCALLTYPE hk_CreateVolumeTexture(IDirect3DDevice9* d, UINT w, UINT h, UINT dp, UINT l, DWORD u, D3DFORMAT f, D3DPOOL p, IDirect3DVolumeTexture9** o, HANDLE* sh) {
    remap_pool(p, u, true);
    return o_CreateVolumeTexture(d, w, h, dp, l, u, f, p, o, sh);
}
HRESULT STDMETHODCALLTYPE hk_CreateCubeTexture(IDirect3DDevice9* d, UINT e, UINT l, DWORD u, D3DFORMAT f, D3DPOOL p, IDirect3DCubeTexture9** o, HANDLE* sh) {
    remap_pool(p, u, true);
    return o_CreateCubeTexture(d, e, l, u, f, p, o, sh);
}
HRESULT STDMETHODCALLTYPE hk_CreateVertexBuffer(IDirect3DDevice9* d, UINT len, DWORD u, DWORD fvf, D3DPOOL p, IDirect3DVertexBuffer9** o, HANDLE* sh) {
    remap_pool(p, u, false);
    return o_CreateVertexBuffer(d, len, u, fvf, p, o, sh);
}
HRESULT STDMETHODCALLTYPE hk_CreateIndexBuffer(IDirect3DDevice9* d, UINT len, DWORD u, D3DFORMAT f, D3DPOOL p, IDirect3DIndexBuffer9** o, HANDLE* sh) {
    remap_pool(p, u, false);
    return o_CreateIndexBuffer(d, len, u, f, p, o, sh);
}

void hook_device(IDirect3DDevice9* d) {
    const D3D9DevIdx& x = g_d3d9dev_idx;
    bool ok = true;
    ok &= hook_method(d, x.Reset, (void*)hk_Reset, (void**)&o_Reset);
    ok &= hook_method(d, x.Present, (void*)hk_Present, (void**)&o_Present);
    ok &= hook_method(d, x.BeginScene, (void*)hk_BeginScene, (void**)&o_BeginScene);
    ok &= hook_method(d, x.Clear, (void*)hk_Clear, (void**)&o_Clear);
    ok &= hook_method(d, x.DrawPrimitive, (void*)hk_DrawPrimitive, (void**)&o_DrawPrimitive);
    ok &= hook_method(d, x.DrawIndexedPrimitive, (void*)hk_DrawIndexedPrimitive, (void**)&o_DrawIndexedPrimitive);
    ok &= hook_method(d, x.DrawPrimitiveUP, (void*)hk_DrawPrimitiveUP, (void**)&o_DrawPrimitiveUP);
    ok &= hook_method(d, x.DrawIndexedPrimitiveUP, (void*)hk_DrawIndexedPrimitiveUP, (void**)&o_DrawIndexedPrimitiveUP);
    ok &= hook_method(d, x.CreateTexture, (void*)hk_CreateTexture, (void**)&o_CreateTexture);
    ok &= hook_method(d, x.CreateVolumeTexture, (void*)hk_CreateVolumeTexture, (void**)&o_CreateVolumeTexture);
    ok &= hook_method(d, x.CreateCubeTexture, (void*)hk_CreateCubeTexture, (void**)&o_CreateCubeTexture);
    ok &= hook_method(d, x.CreateVertexBuffer, (void*)hk_CreateVertexBuffer, (void**)&o_CreateVertexBuffer);
    ok &= hook_method(d, x.CreateIndexBuffer, (void*)hk_CreateIndexBuffer, (void**)&o_CreateIndexBuffer);
    logf("device %p agganciato%s (indici vtable: Present=%d DrawPrimitive=%d DrawIndexedPrimitive=%d)", d,
         ok ? "" : " CON ERRORI", x.Present, x.DrawPrimitive, x.DrawIndexedPrimitive);
}

// --- IDirect3D9
HRESULT STDMETHODCALLTYPE hk_CreateDevice(IDirect3D9* self, UINT adapter, D3DDEVTYPE type, HWND focus, DWORD flags,
                                          D3DPRESENT_PARAMETERS* p, IDirect3DDevice9** out) {
    logf("CreateDevice: adattatore %u, tipo %d, finestra %p, flags 0x%X", adapter, (int)type, focus, (unsigned)flags);
    if (!p) return o_CreateDevice(self, adapter, type, focus, flags, p, out);
    log_pp("CreateDevice (richiesto dal gioco)", *p);
    if (cfg().strip_pure_device && (flags & D3DCREATE_PUREDEVICE)) {
        flags &= ~D3DCREATE_PUREDEVICE;
        logf("CreateDevice: tolto D3DCREATE_PUREDEVICE");
    }
    D3DPRESENT_PARAMETERS original = *p;
    bool changed = apply_windowed(p, focus);
    if (changed) log_pp("CreateDevice (in finestra)", *p);
    IDirect3D9Ex* ex = nullptr;
    if (cfg().vr_enabled) self->QueryInterface(__uuidof(IDirect3D9Ex), (void**)&ex);
    auto create = [&]() -> HRESULT {
        if (!ex) return o_CreateDevice(self, adapter, type, focus, flags, p, out);
        // D3D9Ex: a schermo intero servirebbe la modalita' video; in VR il gioco sta in finestra
        D3DDISPLAYMODEEX mode = {sizeof(mode), p->BackBufferWidth, p->BackBufferHeight, p->FullScreen_RefreshRateInHz,
                                 p->BackBufferFormat, D3DSCANLINEORDERING_PROGRESSIVE};
        IDirect3DDevice9Ex* dex = nullptr;
        HRESULT r = ex->CreateDeviceEx(adapter, type, focus, flags, p, p->Windowed ? nullptr : &mode, &dex);
        if (SUCCEEDED(r)) *out = dex;
        return r;
    };
    HRESULT hr = create();
    if (FAILED(hr) && changed) {
        // in finestra il formato del backbuffer deve essere compatibile con il desktop
        p->BackBufferFormat = D3DFMT_UNKNOWN;
        logf("CreateDevice fallito (0x%08X): riprovo con il formato del desktop", (unsigned)hr);
        hr = create();
    }
    if (FAILED(hr) && changed) {
        logf("CreateDevice in finestra fallito (0x%08X): riprovo con i parametri del gioco", (unsigned)hr);
        *p = original;
        hr = create();
    }
    logf("CreateDevice%s -> 0x%08X, device %p", ex ? "Ex (D3D9Ex per la VR)" : "", (unsigned)hr, out ? *out : nullptr);
    if (SUCCEEDED(hr) && out && *out) {
        g_device = *out;
        g_window = p->hDeviceWindow ? p->hDeviceWindow : focus;
        g_ex = ex != nullptr;
        keep_active(g_window);
        hook_device(*out);
        stereo::on_device_created(*out, g_ex, self, adapter, g_window);
    }
    if (ex) ex->Release();
    return hr;
}

} // namespace

void init(void* module) {
    static bool done = false;
    if (done) return;
    done = true;
    load_config(module);
    const Config& c = cfg();
    log_open((c.work_dir + "pcvr.log").c_str());
    char exe[MAX_PATH] = {};
    GetModuleFileNameA(nullptr, exe, MAX_PATH);
    logf("PCVRMODTOOL proxy, compilato il %s %s", __DATE__, __TIME__);
    logf("gioco: %s", exe);
    logf("ini: %s%s", c.ini_path.c_str(), GetFileAttributesA(c.ini_path.c_str()) == INVALID_FILE_ATTRIBUTES ? " (non trovato: valori predefiniti)" : "");
    logf("windowed=%d window_border=%d strip_pure_device=%d capture_key=0x%X capture_at_frame=%d (%zu) steps=%d exit_after_frame=%d",
         c.windowed, c.window_border, c.strip_pure_device, c.capture_key, c.capture_at_frame, c.capture_frames.size(), c.capture_steps, c.exit_after_frame);
    logf("catture in %s", c.capture_dir.c_str());
    // I giochi vecchi non dichiarano i DPI: con lo schermo scalato Windows ingrandisce (sfoca) la finestra e
    // scala le coordinate del mouse (i MOVE degli script finiscono altrove). Gli installer (GOG) mettono la
    // compatibilita' HIGHDPIAWARE sul percorso dell'exe: una copia altrove la perde. Lo facciamo noi.
    if (c.dpi_aware) {
        typedef BOOL(WINAPI * SetDPIAware_t)();
        auto f = (SetDPIAware_t)GetProcAddress(GetModuleHandleA("user32.dll"), "SetProcessDPIAware");
        logf("dpi_aware: SetProcessDPIAware %s", f && f() ? "ok" : "non riuscito");
    }
    crash::install();
    compat::install(GetModuleHandleA(nullptr));
    dinput::install(GetModuleHandleA(nullptr));
    autotest::load();
    game::init_process();   // modulo del gioco: agganci che servono anche senza VR (pad...)
}

HMODULE load_real_d3d9() {
    static HMODULE h = nullptr;
    if (h) return h;
    std::string path = cfg().d3d9_dll;
    if (path.empty()) {
        char sys[MAX_PATH];
        GetSystemDirectoryA(sys, MAX_PATH);
        path = std::string(sys) + "\\d3d9.dll";
    } else if (path.find(':') == std::string::npos) {
        path = cfg().module_dir + path;  // percorso relativo alla cartella del gioco
    }
    h = LoadLibraryA(path.c_str());
    logf("d3d9 vera: %s %s", path.c_str(), h ? "caricata" : "NON TROVATA");
    return h;
}

IDirect3D9* hook_d3d9(IDirect3D9* d3d) {
    if (d3d) hook_method(d3d, g_d3d9_idx.CreateDevice, (void*)hk_CreateDevice, (void**)&o_CreateDevice);
    return d3d;
}

IDirect3DDevice9* current_device() { return g_device; }

HRESULT raw_draw_up(IDirect3DDevice9* dev, D3DPRIMITIVETYPE type, UINT count, const void* data, UINT stride) {
    return o_DrawPrimitiveUP ? o_DrawPrimitiveUP(dev, type, count, data, stride) : dev->DrawPrimitiveUP(type, count, data, stride);
}

} // namespace pcvr
