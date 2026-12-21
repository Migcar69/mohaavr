// Collegamento fra QindieGL (third_party/QindieGL: OpenGL 1.x -> Direct3D 9, GPLv3) e pcvr_core.
// QindieGL e' modificato in pochi punti marcati "PCVR:" (vedi third_party/QindieGL/PCVR_PATCH.md):
//  - DllMain chiama pcvr_gl_init (config, log, agganci di compatibilita' del nucleo);
//  - Direct3D 9 viene da pcvr_gl_create_d3d9: d3d9 di sistema, D3D9Ex con la VR, agganciata dal nucleo;
//  - le impostazioni (prima nel registro) vengono da pcvr.ini [opengl];
//  - QindieGL.log va accanto a pcvr.log.
#include <windows.h>
#include <d3d9.h>
#include <string>
#include <cstring>
#include "d3d9_hooks.h"
#include "log.h"
#include "config.h"

static HMODULE g_self = nullptr;
static std::string g_ini, g_log;

int pcvr_gl_last_positions(const float (**xyz)[3]);   // QindieGL, d3d_array.cpp

void pcvr_gl_init(HANDLE h) {
    g_self = (HMODULE)h;
    // la DLL resta caricata fino all'uscita: con vid_restart (opzioni video cambiate dal menu) il gioco la scaricava e
    // ricaricava, e sessione VR, texture degli occhi e device restavano aperti: memoria video esaurita e crash
    // (tests\tank10, aa_vidrestart2) o OpenXR che non ripartiva. Ora il gioco ricrea solo il contesto/device.
    HMODULE pin = nullptr;
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, (LPCSTR)&pcvr_gl_init, &pin);
    pcvr::gl_last_positions = pcvr_gl_last_positions;
    pcvr::init(g_self);
    g_ini = pcvr::cfg().ini_path;
    char v[16] = {};
    GetPrivateProfileStringA("opengl", "log", "1", v, sizeof(v), g_ini.c_str());
    if (v[0] == '1') g_log = pcvr::cfg().work_dir + "QindieGL.log";
}

// DLL scaricata (FreeLibrary: il gioco la ricarica, a volte a un altro indirizzo): via gli agganci nel codice del gioco
namespace game { void unhook(); }
void pcvr_gl_detach() { game::unhook(); }

const char* pcvr_gl_log_path() { return g_log.empty() ? nullptr : g_log.c_str(); }

IDirect3D9* pcvr_gl_create_d3d9() {
    pcvr::init(g_self);
    pcvr::logf("opengl: QindieGL crea Direct3D 9");
    HMODULE d3d9 = pcvr::load_real_d3d9();
    if (!d3d9) return nullptr;
    IDirect3D9* d3d = nullptr;
    if (pcvr::cfg().vr_enabled) {
        auto ex = (HRESULT(WINAPI*)(UINT, IDirect3D9Ex**))GetProcAddress(d3d9, "Direct3DCreate9Ex");
        IDirect3D9Ex* e = nullptr;
        if (ex && SUCCEEDED(ex(D3D_SDK_VERSION, &e))) d3d = e;
        pcvr::logf("Direct3DCreate9Ex (per la VR): %s", d3d ? "ok" : "FALLITA (VR senza texture condivise)");
    }
    if (!d3d) {
        auto c = (IDirect3D9*(WINAPI*)(UINT))GetProcAddress(d3d9, "Direct3DCreate9");
        if (!c) { pcvr::logf("Direct3DCreate9 non trovata"); return nullptr; }
        d3d = c(D3D_SDK_VERSION);
    }
    if (!d3d) { pcvr::logf("Direct3DCreate9 fallita"); return nullptr; }
    return pcvr::hook_d3d9(d3d);
}

// Valori consigliati da QindieGL-setup.reg (con il registro vuoto QindieGL spegnerebbe anche il multitexture).
// pcvr.ini [opengl] li sostituisce: chiave = nome (es. ProjectionFix = 0, GL_EXT_texture_env_combine = 0).
DWORD pcvr_gl_setting(const char* key, const char* section, DWORD def) {
    DWORD v = def;
    if (!_stricmp(section, "Settings")) {
        if (!_stricmp(key, "ProjectionFix") || !_stricmp(key, "TexCoordFix") || !_stricmp(key, "UseSSE")) v = 1;
        else if (!_stricmp(key, "MultiSample")) v = 0;
    } else if (!_stricmp(section, "Extensions")) {
        v = (!_stricmp(key, "GL_CHS_mipmap_texture3D") || !_stricmp(key, "GL_EXT_stencil_two_side")) ? 0 : 1;
    }
    char buf[64] = {};
    GetPrivateProfileStringA("opengl", key, "", buf, sizeof(buf), g_ini.c_str());
    char* c = strchr(buf, ';');
    if (c) *c = 0;
    if (buf[0] && buf[0] != ' ') v = (DWORD)strtoul(buf, nullptr, 0);
    return v;
}

// Marcatore: tools\deploy.py lo usa per riconoscere la nostra opengl32.dll.
extern "C" const char* WINAPI PCVR_Version() { return "PCVRMODTOOL opengl32 proxy 0.1 (QindieGL)"; }

// QindieGL usa D3DX solo per copiare superfici e volumi (conversioni di formato): da d3dx9_43.dll di Windows
static FARPROC d3dx(const char* name) {
    static HMODULE dx = LoadLibraryA("d3dx9_43.dll");
    if (!dx) {
        static bool said = false;
        if (!said) pcvr::logf("opengl: d3dx9_43.dll non trovata (%s non disponibile)", name);
        said = true;
        return nullptr;
    }
    return GetProcAddress(dx, name);
}
HRESULT WINAPI D3DXLoadSurfaceFromSurface(IDirect3DSurface9* dst, const PALETTEENTRY* dpal, const RECT* drect,
                                          IDirect3DSurface9* src, const PALETTEENTRY* spal, const RECT* srect,
                                          DWORD filter, D3DCOLOR key) {
    typedef HRESULT(WINAPI * F)(IDirect3DSurface9*, const PALETTEENTRY*, const RECT*, IDirect3DSurface9*,
                                const PALETTEENTRY*, const RECT*, DWORD, D3DCOLOR);
    static F f = (F)d3dx("D3DXLoadSurfaceFromSurface");
    return f ? f(dst, dpal, drect, src, spal, srect, filter, key) : E_NOTIMPL;
}
HRESULT WINAPI D3DXLoadVolumeFromVolume(IDirect3DVolume9* dst, const PALETTEENTRY* dpal, const D3DBOX* dbox,
                                        IDirect3DVolume9* src, const PALETTEENTRY* spal, const D3DBOX* sbox,
                                        DWORD filter, D3DCOLOR key) {
    typedef HRESULT(WINAPI * F)(IDirect3DVolume9*, const PALETTEENTRY*, const D3DBOX*, IDirect3DVolume9*,
                                const PALETTEENTRY*, const D3DBOX*, DWORD, D3DCOLOR);
    static F f = (F)d3dx("D3DXLoadVolumeFromVolume");
    return f ? f(dst, dpal, dbox, src, spal, sbox, filter, key) : E_NOTIMPL;
}

// I giochi OpenGL in finestra creano la finestra calcolando i bordi a modo loro; su Windows 10 l'area client esce
// spesso un po' piu' piccola della risoluzione del gioco (MOHAA: 800x591 invece di 800x600) e la finestra non si
// lascia ridimensionare. In OpenGL non si nota, ma QindieGL fa il backbuffer grande come l'area client e il
// glViewport(0,0,800,600) del gioco diventa un viewport D3D con Y negativa (rifiutato: schermo nero). Se l'area client
// e' poco piu' piccola di una risoluzione standard, il backbuffer si fa di quella (Present lo adatta alla finestra).
void pcvr_gl_backbuffer_size(RECT* client) {
    static const int modes[][2] = {{640, 480}, {800, 600}, {1024, 768}, {1152, 864}, {1280, 720}, {1280, 768},
                                   {1280, 800}, {1280, 960}, {1280, 1024}, {1360, 768}, {1366, 768}, {1440, 900},
                                   {1600, 900}, {1600, 1200}, {1680, 1050}, {1920, 1080}, {1920, 1200}};
    LONG w = client->right - client->left, h = client->bottom - client->top;
    for (auto& m : modes) {
        int dw = m[0] - w, dh = m[1] - h;
        if (dw < 0 || dh < 0 || dw > 16 || dh > 16 || (dw == 0 && dh == 0)) continue;
        client->right = client->left + m[0];
        client->bottom = client->top + m[1];
        pcvr::logf("opengl: area client %ldx%ld: backbuffer %dx%d (risoluzione del gioco)", w, h, m[0], m[1]);
        return;
    }
}
