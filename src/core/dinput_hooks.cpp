#define DIRECTINPUT_VERSION 0x0800
#include "dinput_hooks.h"
#include "config.h"
#include "iat.h"
#include "log.h"
#include "vtable.h"
#include <dinput.h>
#include <map>
#include <mutex>
#include <string>

namespace pcvr::dinput {

namespace {

std::mutex g_mtx;
struct DevInfo {
    DevKind kind = DevKind::Unknown;
    std::string name;
    unsigned state_calls = 0, data_calls = 0;
    DWORD format_size = 0;
};
std::map<void*, DevInfo> g_devs;

typedef HRESULT(WINAPI* PFN_DI8Create)(HINSTANCE, DWORD, REFIID, LPVOID*, LPUNKNOWN);
PFN_DI8Create o_DirectInput8Create;

// IDirectInput8A
typedef HRESULT(STDMETHODCALLTYPE* PFN_CreateDevice)(IDirectInput8A*, REFGUID, LPDIRECTINPUTDEVICE8A*, LPUNKNOWN);
typedef HRESULT(STDMETHODCALLTYPE* PFN_EnumDevices)(IDirectInput8A*, DWORD, LPDIENUMDEVICESCALLBACKA, LPVOID, DWORD);
typedef HRESULT(STDMETHODCALLTYPE* PFN_EnumBySem)(IDirectInput8A*, LPCSTR, LPDIACTIONFORMATA, LPDIENUMDEVICESBYSEMANTICSCBA, LPVOID, DWORD);
PFN_CreateDevice o_CreateDevice;
PFN_EnumDevices o_EnumDevices;
PFN_EnumBySem o_EnumBySem;
// IDirectInputDevice8A
typedef HRESULT(STDMETHODCALLTYPE* PFN_SetDataFormat)(IDirectInputDevice8A*, LPCDIDATAFORMAT);
typedef HRESULT(STDMETHODCALLTYPE* PFN_GetDeviceState)(IDirectInputDevice8A*, DWORD, LPVOID);
typedef HRESULT(STDMETHODCALLTYPE* PFN_GetDeviceData)(IDirectInputDevice8A*, DWORD, LPDIDEVICEOBJECTDATA, LPDWORD, DWORD);
typedef HRESULT(STDMETHODCALLTYPE* PFN_SetProperty)(IDirectInputDevice8A*, REFGUID, LPCDIPROPHEADER);
typedef HRESULT(STDMETHODCALLTYPE* PFN_SetCoop)(IDirectInputDevice8A*, HWND, DWORD);
typedef HRESULT(STDMETHODCALLTYPE* PFN_BuildActionMap)(IDirectInputDevice8A*, LPDIACTIONFORMATA, LPCSTR, DWORD);
typedef HRESULT(STDMETHODCALLTYPE* PFN_SetActionMap)(IDirectInputDevice8A*, LPDIACTIONFORMATA, LPCSTR, DWORD);
typedef HRESULT(STDMETHODCALLTYPE* PFN_EnumObjects)(IDirectInputDevice8A*, LPDIENUMDEVICEOBJECTSCALLBACKA, LPVOID, DWORD);
PFN_SetDataFormat o_SetDataFormat;
PFN_GetDeviceState o_GetDeviceState;
PFN_GetDeviceData o_GetDeviceData;
PFN_SetProperty o_SetProperty;
PFN_SetCoop o_SetCoop;
PFN_BuildActionMap o_BuildActionMap;
PFN_SetActionMap o_SetActionMap;
PFN_EnumObjects o_EnumObjects;

bool logging() { return cfg().log_dinput; }

DevInfo* info_of(void* d) {
    auto it = g_devs.find(d);
    return it == g_devs.end() ? nullptr : &it->second;
}

std::string guid_str(REFGUID g) {
    char b[64];
    snprintf(b, sizeof(b), "%08lX-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X", g.Data1, g.Data2, g.Data3, g.Data4[0],
             g.Data4[1], g.Data4[2], g.Data4[3], g.Data4[4], g.Data4[5], g.Data4[6], g.Data4[7]);
    return b;
}

const char* devtype_name(DWORD t) {
    switch (GET_DIDEVICE_TYPE(t)) {
    case DI8DEVTYPE_KEYBOARD: return "tastiera";
    case DI8DEVTYPE_MOUSE: return "mouse";
    case DI8DEVTYPE_JOYSTICK: return "joystick";
    case DI8DEVTYPE_GAMEPAD: return "gamepad";
    case DI8DEVTYPE_DRIVING: return "volante";
    case DI8DEVTYPE_FLIGHT: return "cloche";
    case DI8DEVTYPE_1STPERSON: return "1stperson";
    case DI8DEVTYPE_SUPPLEMENTAL: return "supplementare";
    default: return "altro";
    }
}

struct EnumCtx { LPDIENUMDEVICESCALLBACKA cb; LPVOID ref; int n; };
BOOL CALLBACK enum_cb(LPCDIDEVICEINSTANCEA di, LPVOID p) {
    auto* c = (EnumCtx*)p;
    c->n++;
    logf("dinput:   dispositivo %d: '%s' (%s, tipo 0x%X) %s", c->n, di->tszProductName, devtype_name(di->dwDevType),
         di->dwDevType, guid_str(di->guidInstance).c_str());
    BOOL r = c->cb(di, c->ref);
    logf("dinput:     il gioco risponde %s", r == DIENUM_CONTINUE ? "CONTINUA" : "STOP");
    return r;
}

HRESULT STDMETHODCALLTYPE hk_EnumDevices(IDirectInput8A* self, DWORD type, LPDIENUMDEVICESCALLBACKA cb, LPVOID ref, DWORD flags) {
    if (!logging()) return o_EnumDevices(self, type, cb, ref, flags);
    logf("dinput: EnumDevices(classe 0x%X, flags 0x%X)", type, flags);
    EnumCtx c{cb, ref, 0};
    HRESULT hr = o_EnumDevices(self, type, enum_cb, &c, flags);
    logf("dinput: EnumDevices -> 0x%08X, %d dispositivi", (unsigned)hr, c.n);
    return hr;
}

void hook_device(IDirectInputDevice8A* d);
void register_device(IDirectInputDevice8A* d, const DIDEVICEINSTANCEA& di);

struct SemCtx { LPDIENUMDEVICESBYSEMANTICSCBA cb; LPVOID ref; int n; };
BOOL CALLBACK sem_cb(LPCDIDEVICEINSTANCEA di, LPDIRECTINPUTDEVICE8A dev, DWORD flags, DWORD remaining, LPVOID p) {
    auto* c = (SemCtx*)p;
    c->n++;
    if (logging())
        logf("dinput:   dispositivo %d: '%s' (%s, tipo 0x%X) flags 0x%X (%s), ne restano %u", c->n, di->tszProductName,
             devtype_name(di->dwDevType), di->dwDevType, flags,
             (flags & DIEDBS_MAPPEDPRI1) ? "azioni prioritarie mappate" : (flags & DIEDBS_MAPPEDPRI2) ? "azioni secondarie mappate" : "nessuna azione mappata",
             remaining);
    if (dev) {
        register_device(dev, *di);
        hook_device(dev);
    }
    BOOL r = c->cb(di, dev, flags, remaining, c->ref);
    if (logging()) logf("dinput:     il gioco risponde %s", r == DIENUM_CONTINUE ? "CONTINUA" : "STOP");
    return r;
}

HRESULT STDMETHODCALLTYPE hk_EnumBySem(IDirectInput8A* self, LPCSTR user, LPDIACTIONFORMATA af, LPDIENUMDEVICESBYSEMANTICSCBA cb, LPVOID ref, DWORD flags) {
    if (logging()) {
        logf("dinput: EnumDevicesBySemantics(utente '%s', genere 0x%X, %u azioni, flags 0x%X, mappa '%s')", user ? user : "", af ? af->dwGenre : 0,
             af ? af->dwNumActions : 0, flags, af ? af->tszActionMap : "");
        if (af)
            for (DWORD k = 0; k < af->dwNumActions; k++) {
                const DIACTIONA& a = af->rgoAction[k];
                logf("dinput:   azione %u: app 0x%X semantica 0x%08X flags 0x%X '%s'", k, (unsigned)a.uAppData, a.dwSemantic, a.dwFlags,
                     a.lptszActionName ? a.lptszActionName : "");
            }
    }
    SemCtx c{cb, ref, 0};
    HRESULT hr = o_EnumBySem(self, user, af, sem_cb, &c, flags);
    if (logging()) logf("dinput: EnumDevicesBySemantics -> 0x%08X, %d dispositivi", (unsigned)hr, c.n);
    return hr;
}

void register_device(IDirectInputDevice8A* d, const DIDEVICEINSTANCEA& di) {
    DevInfo info;
    info.name = di.tszProductName;
    switch (GET_DIDEVICE_TYPE(di.dwDevType)) {
    case DI8DEVTYPE_KEYBOARD: info.kind = DevKind::Keyboard; break;
    case DI8DEVTYPE_MOUSE: info.kind = DevKind::Mouse; break;
    default: info.kind = DevKind::Joystick; break;
    }
    std::lock_guard<std::mutex> l(g_mtx);
    if (!g_devs.count(d)) g_devs[d] = info;
}

HRESULT STDMETHODCALLTYPE hk_CreateDevice(IDirectInput8A* self, REFGUID g, LPDIRECTINPUTDEVICE8A* out, LPUNKNOWN u) {
    HRESULT hr = o_CreateDevice(self, g, out, u);
    if (SUCCEEDED(hr) && out && *out) {
        DIDEVICEINSTANCEA di = {sizeof(di)};
        (*out)->GetDeviceInfo(&di);
        register_device(*out, di);
        if (logging()) logf("dinput: CreateDevice %s -> '%s' (%s) %p", guid_str(g).c_str(), di.tszProductName, devtype_name(di.dwDevType), *out);
        hook_device(*out);
    } else if (logging()) {
        logf("dinput: CreateDevice %s -> 0x%08X", guid_str(g).c_str(), (unsigned)hr);
    }
    return hr;
}


// --- metodi dei dispositivi. Le vtable A e W (IDirectInputDevice8A / 8W) sono diverse: originali separati (W = 1).
// Vietcong usa IDirectInput8W. Le mappe di azioni (29, 30) si registrano solo per A (stringhe A nel log).
HRESULT after_set_format(void* d, LPCDIDATAFORMAT f, HRESULT hr) {
    std::lock_guard<std::mutex> l(g_mtx);
    if (DevInfo* i = info_of(d)) {
        i->format_size = f ? f->dwDataSize : 0;
        if (logging()) {
            logf("dinput: SetDataFormat '%s': %u byte, %u oggetti, flags 0x%X -> 0x%08X", i->name.c_str(), f ? f->dwDataSize : 0,
                 f ? f->dwNumObjs : 0, f ? f->dwFlags : 0, (unsigned)hr);
            if (f && i->kind == DevKind::Joystick)
                for (DWORD k = 0; k < f->dwNumObjs; k++) {
                    const DIOBJECTDATAFORMAT& o = f->rgodf[k];
                    logf("dinput:   oggetto %u: guid %s ofs %u tipo 0x%X flags 0x%X", k, o.pguid ? guid_str(*o.pguid).c_str() : "-",
                         o.dwOfs, o.dwType, o.dwFlags);
                }
        }
    }
    return hr;
}

void after_set_property(void* d, REFGUID p, LPCDIPROPHEADER h, HRESULT hr) {
    if (!logging()) return;
    std::lock_guard<std::mutex> l(g_mtx);
    DevInfo* i = info_of(d);
    int id = (int)(INT_PTR)&p;  // le proprieta' predefinite sono MAKEDIPROP(n): puntatori piccoli
    long v1 = 0, v2 = 0;
    if (h && h->dwSize >= sizeof(DIPROPDWORD)) v1 = (long)((const DIPROPDWORD*)h)->dwData;
    if (h && h->dwSize >= sizeof(DIPROPRANGE)) { v1 = ((const DIPROPRANGE*)h)->lMin; v2 = ((const DIPROPRANGE*)h)->lMax; }
    logf("dinput: SetProperty '%s' prop %d oggetto 0x%X (%s) valori %ld %ld -> 0x%08X", i ? i->name.c_str() : "?", id,
         h ? h->dwObj : 0, h && h->dwHow == DIPH_BYOFFSET ? "offset" : h && h->dwHow == DIPH_DEVICE ? "dispositivo" : "id", v1, v2,
         (unsigned)hr);
}

void after_set_coop(void* d, DWORD f, HRESULT hr) {
    if (!logging()) return;
    std::lock_guard<std::mutex> l(g_mtx);
    DevInfo* i = info_of(d);
    logf("dinput: SetCooperativeLevel '%s' flags 0x%X -> 0x%08X", i ? i->name.c_str() : "?", f, (unsigned)hr);
}

Filter g_filter;

HRESULT after_get_state(void* d, DWORD size, LPVOID data, HRESULT hr) {
    DevKind kind = DevKind::Unknown;
    {
        std::lock_guard<std::mutex> l(g_mtx);
        DevInfo* i = info_of(d);
        if (i) {
            kind = i->kind;
            if (logging() && i->state_calls++ < 3) logf("dinput: GetDeviceState '%s' %u byte -> 0x%08X", i->name.c_str(), size, (unsigned)hr);
        }
    }
    if (g_filter.state && data) hr = g_filter.state(kind, size, data, hr);
    return hr;
}

HRESULT after_get_data(void* d, DWORD size, LPDIDEVICEOBJECTDATA od, LPDWORD n, DWORD flags, DWORD capacity, HRESULT hr) {
    DevKind kind = DevKind::Unknown;
    {
        std::lock_guard<std::mutex> l(g_mtx);
        DevInfo* i = info_of(d);
        if (i) {
            kind = i->kind;
            if (logging() && i->data_calls++ < 3)
                logf("dinput: GetDeviceData '%s' -> 0x%08X, %u eventi (spazio %u, flags 0x%X)", i->name.c_str(), (unsigned)hr, n ? *n : 0, capacity, flags);
        }
    }
    if (g_filter.data && n) hr = g_filter.data(kind, size, od, n, capacity, flags, hr);
    return hr;
}

template <int W> struct DevHooks {
    static PFN_SetDataFormat o_fmt;
    static PFN_GetDeviceState o_state;
    static PFN_GetDeviceData o_data;
    static PFN_SetProperty o_prop;
    static PFN_SetCoop o_coop;
    static HRESULT STDMETHODCALLTYPE fmt(IDirectInputDevice8A* d, LPCDIDATAFORMAT f) { return after_set_format(d, f, o_fmt(d, f)); }
    static HRESULT STDMETHODCALLTYPE prop(IDirectInputDevice8A* d, REFGUID p, LPCDIPROPHEADER h) {
        HRESULT hr = o_prop(d, p, h);
        after_set_property(d, p, h, hr);
        return hr;
    }
    static HRESULT STDMETHODCALLTYPE coop(IDirectInputDevice8A* d, HWND w, DWORD f) {
        HRESULT hr = o_coop(d, w, f);
        after_set_coop(d, f, hr);
        return hr;
    }
    static HRESULT STDMETHODCALLTYPE state(IDirectInputDevice8A* d, DWORD size, LPVOID data) { return after_get_state(d, size, data, o_state(d, size, data)); }
    static HRESULT STDMETHODCALLTYPE data(IDirectInputDevice8A* d, DWORD size, LPDIDEVICEOBJECTDATA od, LPDWORD n, DWORD flags) {
        DWORD cap = n ? *n : 0;
        return after_get_data(d, size, od, n, flags, cap, o_data(d, size, od, n, flags));
    }
    static void hook(void* d) {
        hook_vtable(d, 6, (void*)prop, (void**)&o_prop);
        hook_vtable(d, 9, (void*)state, (void**)&o_state);
        hook_vtable(d, 10, (void*)data, (void**)&o_data);
        hook_vtable(d, 11, (void*)fmt, (void**)&o_fmt);
        hook_vtable(d, 13, (void*)coop, (void**)&o_coop);
    }
};
template <int W> PFN_SetDataFormat DevHooks<W>::o_fmt;
template <int W> PFN_GetDeviceState DevHooks<W>::o_state;
template <int W> PFN_GetDeviceData DevHooks<W>::o_data;
template <int W> PFN_SetProperty DevHooks<W>::o_prop;
template <int W> PFN_SetCoop DevHooks<W>::o_coop;

HRESULT STDMETHODCALLTYPE hk_BuildActionMap(IDirectInputDevice8A* d, LPDIACTIONFORMATA af, LPCSTR user, DWORD flags) {
    HRESULT hr = o_BuildActionMap(d, af, user, flags);
    if (logging() && af) {
        logf("dinput: BuildActionMap utente '%s' genere 0x%X %u azioni -> 0x%08X", user ? user : "", af->dwGenre, af->dwNumActions, (unsigned)hr);
        for (DWORD k = 0; k < af->dwNumActions; k++) {
            const DIACTIONA& a = af->rgoAction[k];
            logf("dinput:   azione %u app 0x%X semantica 0x%X oggetto 0x%X how 0x%X '%s'", k, (unsigned)a.uAppData, a.dwSemantic, a.dwObjID,
                 a.dwHow, a.lptszActionName ? a.lptszActionName : "");
        }
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE hk_SetActionMap(IDirectInputDevice8A* d, LPDIACTIONFORMATA af, LPCSTR user, DWORD flags) {
    HRESULT hr = o_SetActionMap(d, af, user, flags);
    if (logging()) logf("dinput: SetActionMap utente '%s' -> 0x%08X", user ? user : "", (unsigned)hr);
    return hr;
}

void hook_device(IDirectInputDevice8A* d) {
    DevHooks<0>::hook(d);
    hook_vtable(d, 29, (void*)hk_BuildActionMap, (void**)&o_BuildActionMap);
    hook_vtable(d, 30, (void*)hk_SetActionMap, (void**)&o_SetActionMap);
}

// --- IDirectInput8W
typedef HRESULT(STDMETHODCALLTYPE* PFN_CreateDeviceW)(IDirectInput8W*, REFGUID, LPDIRECTINPUTDEVICE8W*, LPUNKNOWN);
typedef HRESULT(STDMETHODCALLTYPE* PFN_EnumDevicesW)(IDirectInput8W*, DWORD, LPDIENUMDEVICESCALLBACKW, LPVOID, DWORD);
PFN_CreateDeviceW o_CreateDeviceW;
PFN_EnumDevicesW o_EnumDevicesW;

std::string narrow(const wchar_t* w) {
    char b[MAX_PATH] = {};
    WideCharToMultiByte(CP_ACP, 0, w, -1, b, sizeof(b) - 1, nullptr, nullptr);
    return b;
}

void register_device_w(void* d, const DIDEVICEINSTANCEW& di) {
    DIDEVICEINSTANCEA a = {sizeof(a)};
    a.dwDevType = di.dwDevType;
    std::string n = narrow(di.tszProductName);
    strncpy(a.tszProductName, n.c_str(), MAX_PATH - 1);
    register_device((IDirectInputDevice8A*)d, a);
}

HRESULT STDMETHODCALLTYPE hk_CreateDeviceW(IDirectInput8W* self, REFGUID g, LPDIRECTINPUTDEVICE8W* out, LPUNKNOWN u) {
    HRESULT hr = o_CreateDeviceW(self, g, out, u);
    if (SUCCEEDED(hr) && out && *out) {
        DIDEVICEINSTANCEW di = {sizeof(di)};
        (*out)->GetDeviceInfo(&di);
        register_device_w(*out, di);
        if (logging())
            logf("dinput: CreateDevice (W) %s -> '%s' (%s) %p", guid_str(g).c_str(), narrow(di.tszProductName).c_str(), devtype_name(di.dwDevType), *out);
        DevHooks<1>::hook(*out);
    } else if (logging()) {
        logf("dinput: CreateDevice (W) %s -> 0x%08X", guid_str(g).c_str(), (unsigned)hr);
    }
    return hr;
}

struct EnumCtxW { LPDIENUMDEVICESCALLBACKW cb; LPVOID ref; int n; };
BOOL CALLBACK enum_cb_w(LPCDIDEVICEINSTANCEW di, LPVOID p) {
    auto* c = (EnumCtxW*)p;
    c->n++;
    logf("dinput:   dispositivo %d: '%s' (%s, tipo 0x%X) %s", c->n, narrow(di->tszProductName).c_str(), devtype_name(di->dwDevType),
         di->dwDevType, guid_str(di->guidInstance).c_str());
    BOOL r = c->cb(di, c->ref);
    logf("dinput:     il gioco risponde %s", r == DIENUM_CONTINUE ? "CONTINUA" : "STOP");
    return r;
}

HRESULT STDMETHODCALLTYPE hk_EnumDevicesW(IDirectInput8W* self, DWORD type, LPDIENUMDEVICESCALLBACKW cb, LPVOID ref, DWORD flags) {
    if (!logging()) return o_EnumDevicesW(self, type, cb, ref, flags);
    logf("dinput: EnumDevices (W) (classe 0x%X, flags 0x%X)", type, flags);
    EnumCtxW c{cb, ref, 0};
    HRESULT hr = o_EnumDevicesW(self, type, enum_cb_w, &c, flags);
    logf("dinput: EnumDevices (W) -> 0x%08X, %d dispositivi", (unsigned)hr, c.n);
    return hr;
}

HRESULT WINAPI hk_DirectInput8Create(HINSTANCE inst, DWORD ver, REFIID riid, LPVOID* out, LPUNKNOWN u) {
    HRESULT hr = o_DirectInput8Create(inst, ver, riid, out, u);
    bool ansi = riid == IID_IDirectInput8A;
    logf("dinput: DirectInput8Create(versione 0x%X, %s) -> 0x%08X", ver, ansi ? "IDirectInput8A" : "IDirectInput8W", (unsigned)hr);
    if (SUCCEEDED(hr) && out && *out && riid == IID_IDirectInput8W) {
        auto* di = (IDirectInput8W*)*out;
        hook_vtable(di, 3, (void*)hk_CreateDeviceW, (void**)&o_CreateDeviceW);
        hook_vtable(di, 4, (void*)hk_EnumDevicesW, (void**)&o_EnumDevicesW);
    }
    if (SUCCEEDED(hr) && out && *out && ansi) {
        auto* di = (IDirectInput8A*)*out;
        hook_vtable(di, 3, (void*)hk_CreateDevice, (void**)&o_CreateDevice);
        hook_vtable(di, 4, (void*)hk_EnumDevices, (void**)&o_EnumDevices);
        hook_vtable(di, 9, (void*)hk_EnumBySem, (void**)&o_EnumBySem);
    }
    return hr;
}

}  // namespace

void set_filter(const Filter& f) { g_filter = f; }

void install(HMODULE exe) {
    if (hook_iat(exe, "dinput8.dll", "DirectInput8Create", (void*)hk_DirectInput8Create, (void**)&o_DirectInput8Create)) {
        logf("dinput: DirectInput8Create agganciata nell'exe (log=%d)", cfg().log_dinput);
        return;
    }
    // l'exe non la importa: la usa una DLL del gioco (Vietcong: LOGS.DLL, caricata dopo di noi). Si aggancia la
    // funzione stessa in dinput8.dll: vale per chiunque la chiami.
    if (getenv("PCVR_NO_DI_INLINE")) { logf("dinput: (prova) aggancio inline disattivato"); return; }
    HMODULE di = LoadLibraryA("dinput8.dll");
    void* f = di ? (void*)GetProcAddress(di, "DirectInput8Create") : nullptr;
    if (f && hook_code(f, (void*)hk_DirectInput8Create, (void**)&o_DirectInput8Create))
        logf("dinput: DirectInput8Create agganciata in dinput8.dll (inline; log=%d)", cfg().log_dinput);
    else
        logf("dinput: DirectInput8Create non agganciata");
}

}  // namespace pcvr::dinput
