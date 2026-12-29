#include "stereo.h"
#include "backend.h"
#include "vrmath.h"
#include "config.h"
#include "imagefile.h"
#include "postfx.h"
#include "d3d9_hooks.h"
#include "log.h"
#include "../game/game.h"
#include <windows.h>
#include <d3dcompiler.h>
#include <map>
#include <vector>

namespace pcvr::stereo {

using namespace pcvr::vm;
using vr::Backend;
using vr::EyeView;
using vr::HandState;

namespace {

struct Target2D {
    IDirect3DTexture9* tex = nullptr;
    IDirect3DSurface9* surf = nullptr;
    HANDLE share = nullptr;
    int w = 0, h = 0;
    void release() {
        if (surf) surf->Release();
        if (tex) tex->Release();
        surf = nullptr; tex = nullptr; share = nullptr; w = h = 0;
    }
};

struct State {
    Backend* backend = nullptr;
    bool ex = false;
    IDirect3DDevice9* dev = nullptr;
    HWND hwnd = nullptr;
    Target2D eye[2], hud, screen, bg;
    Target2D hud_out, screen_out;    // HUD e schermo dopo postfx (gamma): quelli letti dal visore
    // i due occhi affiancati in un solo render target (sinistro | destro): fra un occhio e l'altro cambia
    // solo il viewport; a fine fotogramma le due meta' vanno in eye[0] / eye[1] (quelle lette dal visore)
    Target2D both;
    IDirect3DSurface9* both_ds = nullptr;
    // occhi lasciati montati fra un draw 3D e l'altro ([vr] keep_eye_target): il device ha "both" come target ma per
    // il gioco e' ancora il backbuffer (lazy_rt / lazy_ds: quelli veri, da rimettere con end_lazy prima di Clear,
    // Present, draw 2D, letture del gioco). Toglie due cambi di render target per draw (lavoro del driver).
    bool lazy = false;
    IDirect3DSurface9* lazy_rt = nullptr;
    IDirect3DSurface9* lazy_ds = nullptr;
    // viste in piu' (game::extra_view: mirino di un'arma, binocolo...): fino a due, ognuna una texture quadrata con
    // la sua profondita' (stesso lato e campo)
    Target2D xv[2];
    IDirect3DSurface9* xv_ds[2] = {};
    int xv_n = 0;                    // in questo fotogramma (0 = nessuna)
    int xv_frames = 0;               // fotogrammi con la vista in piu' (prova PCVR_XV_OCC)
    float xv_tan = 0.1f;
    Mat4 xv_view[2], xv_total[2];    // corpo -> telecamera della vista; telecamera del gioco -> vista (B * V)
    IDirect3DQuery9* flush_query = nullptr;
    // fotogramma
    bool open = false, active = false;
    void* backbuffer = nullptr;      // solo per confronto
    int bb_w = 0, bb_h = 0;
    int draw_index = 0, draws3d = 0, bg_draws = 0;
    bool bg_pending = false;
    EyeView views[2];
    HandState hands[2];              // controller (spazio del backend, come views)
    bool have_hands = false;
    bool test_hand[2] = {false, false};   // mani finte delle prove (gia' ricentrate)
    HandState test_hands[2];
    Mat4 eye_view[2];                // E: spazio della testa (corpo) -> spazio dell'occhio
    Mat4 eye_total[2];               // B * E: spazio della telecamera del gioco -> occhio (B = game::body_transform)
    // ricentro
    bool have_ref = false, recenter_req = true, recenter_keep_h = false;
    float ref_yaw = 0;
    Vec3 ref_pos;
    Vec3 shift_acc;          // spostamenti del riferimento dall'ultimo ricentro (spazio ricentrato; mani finte)
    float screen_yaw = 0;    // schermo virtuale (screen_follow = 2): fissato quando compare
    Vec3 screen_pos;
    bool screen_shown = false, screen_latch = true;
    float cur_screen_yaw = 0;   // posa dello schermo dell'ultimo fotogramma (per screen_pose)
    Vec3 cur_screen_pos;
    // registro WVP (shader)
    int wvp_reg = -1;
    std::map<int, int> wvp_votes;
    int wvp_vote_total = 0;
    // dump
    std::string dump_prefix;
    bool recenter_key_down = false;
    unsigned frames = 0;
} S;

bool create_target(IDirect3DDevice9* dev, Target2D& t, int w, int h) {
    HANDLE* sh = S.ex ? &t.share : nullptr;
    HRESULT hr = dev->CreateTexture(w, h, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &t.tex, sh);
    if (FAILED(hr)) { logf("vr: CreateTexture %dx%d fallita 0x%08X", w, h, (unsigned)hr); return false; }
    t.tex->GetSurfaceLevel(0, &t.surf);
    t.w = w; t.h = h;
    return true;
}

void release_all() {
    for (int e = 0; e < 2; e++) S.eye[e].release();
    S.both.release();
    if (S.both_ds) { S.both_ds->Release(); S.both_ds = nullptr; }
    for (int i = 0; i < 2; i++) {
        S.xv[i].release();
        if (S.xv_ds[i]) { S.xv_ds[i]->Release(); S.xv_ds[i] = nullptr; }
    }
    S.hud.release();
    S.screen.release();
    S.hud_out.release();
    S.screen_out.release();
    S.bg.release();
    if (S.flush_query) { S.flush_query->Release(); S.flush_query = nullptr; }
}

bool ensure_resources(IDirect3DDevice9* dev) {
    int ew, eh;
    S.backend->eye_size(ew, eh);
    if (S.eye[0].tex && S.eye[0].w == ew && S.eye[0].h == eh && S.hud.w == S.bb_w && S.hud.h == S.bb_h) return true;
    release_all();
    bool ok = true;
    for (int e = 0; e < 2 && ok; e++) ok = create_target(dev, S.eye[e], ew, eh);
    ok = ok && create_target(dev, S.both, 2 * ew, eh) &&
         SUCCEEDED(dev->CreateDepthStencilSurface(2 * ew, eh, D3DFMT_D24S8, D3DMULTISAMPLE_NONE, 0, TRUE, &S.both_ds, nullptr));
    ok = ok && create_target(dev, S.hud, S.bb_w, S.bb_h) && create_target(dev, S.screen, S.bb_w, S.bb_h) &&
         create_target(dev, S.bg, S.bb_w, S.bb_h) && create_target(dev, S.hud_out, S.bb_w, S.bb_h) &&
         create_target(dev, S.screen_out, S.bb_w, S.bb_h);
    dev->CreateQuery(D3DQUERYTYPE_EVENT, &S.flush_query);
    logf("vr: risorse create: occhi %dx%d, HUD/schermo %dx%d, condivise=%d: %s", ew, eh, S.bb_w, S.bb_h, S.ex, ok ? "ok" : "ERRORE");
    if (!ok) release_all();
    return ok;
}

static int g_lazy_restores = 0, g_lazy_drops = 0;   // prova (PCVR_PROF_LOG)
static bool keep_eyes_on() {
    static int on = -1;
    if (on < 0) { const char* e = getenv("PCVR_KEEP_EYES"); on = e ? atoi(e) : (cfg().vr_keep_eye_target ? 1 : 0); }
    return on == 1;
}
static void drop_lazy() {
    if (S.lazy_rt) S.lazy_rt->Release();
    if (S.lazy_ds) S.lazy_ds->Release();
    S.lazy_rt = S.lazy_ds = nullptr;
    S.lazy = false;
}
// rimette il target vero del gioco se c'erano gli occhi lasciati montati (viewport del gioco invariato)
void lazy_restore(IDirect3DDevice9* dev) {
    if (!S.lazy || !dev) return;
    IDirect3DSurface9* cur = nullptr;
    dev->GetRenderTarget(0, &cur);
    if (cur == S.both.surf) {
        D3DVIEWPORT9 vp;
        dev->GetViewport(&vp);
        dev->SetRenderTarget(0, S.lazy_rt);
        dev->SetDepthStencilSurface(S.lazy_ds);
        dev->SetViewport(&vp);
    }
    if (cur) cur->Release();
    g_lazy_restores++;
    drop_lazy();
}

// Disegna con un altro render target / depth / viewport e poi rimette tutto com'era. keep (draw degli occhi): alla
// fine restano montati gli occhi (S.lazy) col viewport del gioco
struct TargetScope {
    IDirect3DDevice9* dev;
    IDirect3DSurface9* rt = nullptr;
    IDirect3DSurface9* ds = nullptr;
    D3DVIEWPORT9 vp;
    bool keep = false;
    TargetScope(IDirect3DDevice9* d) : dev(d) {
        dev->GetRenderTarget(0, &rt);
        dev->GetDepthStencilSurface(&ds);
        dev->GetViewport(&vp);
    }
    ~TargetScope() {
        if (keep && S.both.surf && (S.lazy ? rt == S.both.surf : rt == S.backbuffer)) {
            IDirect3DSurface9* cur = nullptr;
            dev->GetRenderTarget(0, &cur);
            if (cur != S.both.surf) { dev->SetRenderTarget(0, S.both.surf); dev->SetDepthStencilSurface(S.both_ds); }
            if (cur) cur->Release();
            dev->SetViewport(&vp);
            if (S.lazy) { if (rt) rt->Release(); if (ds) ds->Release(); }
            else { S.lazy = true; S.lazy_rt = rt; S.lazy_ds = ds; }   // i riferimenti passano a S
            return;
        }
        dev->SetRenderTarget(0, rt);
        dev->SetDepthStencilSurface(ds);
        dev->SetViewport(&vp);
        if (rt) rt->Release();
        if (ds) ds->Release();
    }
};

// depth: 0 = come il gioco, 1 = mondo (dietro alla fetta dell'abitacolo), 2 = abitacolo (fetta davanti)
void set_target(IDirect3DDevice9* dev, IDirect3DSurface9* rt, IDirect3DSurface9* ds, const D3DVIEWPORT9& game_vp, int w, int h, int depth = 0) {
    dev->SetRenderTarget(0, rt);  // SetRenderTarget rimette il viewport a tutto il target
    dev->SetDepthStencilSurface(ds);
    D3DVIEWPORT9 vp = game_vp;
    float slice = cfg().vr_cockpit_depth;
    if (slice > 0 && depth) {
        float z0 = game_vp.MinZ, z1 = game_vp.MaxZ;
        float zs = z0 + (z1 - z0) * slice;
        if (depth == 1) vp.MinZ = zs;
        else vp.MaxZ = zs;
    }
    if (w != S.bb_w || h != S.bb_h) {
        float sx = (float)w / S.bb_w, sy = (float)h / S.bb_h;
        vp.X = (DWORD)(game_vp.X * sx + 0.5f);
        vp.Y = (DWORD)(game_vp.Y * sy + 0.5f);
        vp.Width = (DWORD)(game_vp.Width * sx + 0.5f);
        vp.Height = (DWORD)(game_vp.Height * sy + 0.5f);
    }
    dev->SetViewport(&vp);
}

// occhio e (0 = sinistro, 1 = destro) nella sua meta' del target affiancato. Il target si imposta solo se
// non e' gia' quello (fra i due occhi dello stesso draw cambia solo il viewport)
void set_eye(IDirect3DDevice9* dev, int e, const D3DVIEWPORT9& game_vp, int depth) {
    int ew = S.eye[0].w, eh = S.eye[0].h;
    IDirect3DSurface9* cur = nullptr;
    dev->GetRenderTarget(0, &cur);
    bool bound = cur == S.both.surf;
    if (cur) cur->Release();
    if (!bound) {
        dev->SetRenderTarget(0, S.both.surf);
        dev->SetDepthStencilSurface(S.both_ds);
    }
    D3DVIEWPORT9 v = game_vp;
    float slice = cfg().vr_cockpit_depth;
    if (slice > 0 && depth) {
        float zs = game_vp.MinZ + (game_vp.MaxZ - game_vp.MinZ) * slice;
        if (depth == 1) v.MinZ = zs; else v.MaxZ = zs;
    }
    float sx = (float)ew / S.bb_w, sy = (float)eh / S.bb_h;
    v.X = (DWORD)(game_vp.X * sx + 0.5f) + e * ew;
    v.Y = (DWORD)(game_vp.Y * sy + 0.5f);
    v.Width = (DWORD)(game_vp.Width * sx + 0.5f);
    v.Height = (DWORD)(game_vp.Height * sy + 0.5f);
    dev->SetViewport(&v);
}

// meta' affiancate -> texture degli occhi lette dal visore, con gamma/luminosita' ([vr] gamma...) e
// vignettatura di comfort (quanta la dice il modulo del gioco) attorno al centro ottico di ogni occhio
void copy_eyes(IDirect3DDevice9* dev) {
    const Config& c = cfg();
    float vig = game::vignette();
    for (int e = 0; e < 2; e++) {
        RECT r = {e * S.eye[0].w, 0, (e + 1) * S.eye[0].w, S.eye[0].h};
        postfx::Params p;
        p.gamma = c.vr_gamma; p.gain = c.vr_brightness; p.lift = c.vr_black_lift;
        p.vignette = vig; p.vig_radius = c.vr_vignette_radius;
        const EyeView& v = S.views[e];
        if (v.tr > v.tl && v.tu > v.td) { p.cx = -v.tl / (v.tr - v.tl); p.cy = v.tu / (v.tu - v.td); }
        if (!postfx::apply(dev, S.both.tex, &r, S.eye[e].surf, nullptr, p))
            dev->StretchRect(S.both.surf, &r, S.eye[e].surf, nullptr, D3DTEXF_NONE);
    }
}

void clear_target(IDirect3DDevice9* dev, IDirect3DSurface9* rt, IDirect3DSurface9* ds, DWORD flags, D3DCOLOR c, float z, DWORD st) {
    TargetScope scope(dev);
    dev->SetRenderTarget(0, rt);
    dev->SetDepthStencilSurface(ds);
    dev->Clear(0, nullptr, flags, c, z, st);
}

void update_recenter_key() {
    int k = cfg().vr_recenter_key;
    bool down = k && (GetAsyncKeyState(k) & 0x8000);
    if (down && !S.recenter_key_down) recenter();
    S.recenter_key_down = down;
}

// vista in piu': il modulo la chiede dopo on_frame_begin; texture e profondita' create alla prima richiesta
void begin_extra_view(IDirect3DDevice9* dev) {
    S.xv_n = 0;
    game::ExtraView v{};
    if (!game::extra_view(v) || v.size < 16 || v.size > 4096 || !(v.tan_half > 0)) return;
    int n = v.count >= 2 ? 2 : 1;
    for (int i = 0; i < n; i++) {
        Target2D& t = S.xv[i];
        if (t.tex && t.w != v.size) { t.release(); if (S.xv_ds[i]) { S.xv_ds[i]->Release(); S.xv_ds[i] = nullptr; } }
        if (!t.tex) {
            bool ok = create_target(dev, t, v.size, v.size) &&
                      SUCCEEDED(dev->CreateDepthStencilSurface(v.size, v.size, D3DFMT_D24S8, D3DMULTISAMPLE_NONE, 0, TRUE, &S.xv_ds[i], nullptr));
            logf("vr: vista in piu' %d (mirino) %dx%d: %s", i + 1, v.size, v.size, ok ? "ok" : "ERRORE");
            if (!ok) { t.release(); if (S.xv_ds[i]) { S.xv_ds[i]->Release(); S.xv_ds[i] = nullptr; } if (i == 0) return; n = 1; break; }
        }
    }
    for (int i = 0; i < n; i++) {
        S.xv_view[i] = Mat4::from(i ? v.view2 : v.view);
        S.xv_total[i] = S.xv_view[i];
        clear_target(dev, S.xv[i].surf, S.xv_ds[i], D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL, 0xFF000000, 1.0f, 0);
    }
    S.xv_tan = v.tan_half;
    S.xv_n = n;
    S.xv_frames++;
}

// prova (PCVR_PROF_LOG, lamiere che tremolano a 42 fps, utente 22/12): dove va il tempo di un fotogramma
static double prof_ms() { static LARGE_INTEGER f{}; LARGE_INTEGER c; if (!f.QuadPart) QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c); return c.QuadPart * 1000.0 / f.QuadPart; }
static struct { double pre = 0, after = 0, hud = 0, inner = 0, draw = 0, eyes = 0, classify = 0, present = 0, begin = 0, last = 0, total = 0; int frames = 0, draws = 0; } PR;
static bool prof_on() { static int on = -1; if (on < 0) on = getenv("PCVR_PROF_LOG") ? 1 : 0; return on == 1; }
struct ProfScope { double* acc; double t0; ProfScope(double* a) : acc(prof_on() ? a : nullptr), t0(acc ? prof_ms() : 0) {} ~ProfScope() { if (acc) *acc += prof_ms() - t0; } };
static void begin_frame_impl(IDirect3DDevice9* dev);
void begin_frame(IDirect3DDevice9* dev) { ProfScope ps(&PR.begin); begin_frame_impl(dev); }
static void begin_frame_impl(IDirect3DDevice9* dev) {
    S.open = true;
    S.active = false;
    S.draw_index = S.draws3d = S.bg_draws = 0;
    S.bg_pending = false;
    IDirect3DSurface9* bb = nullptr;
    if (FAILED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb))) return;
    D3DSURFACE_DESC d;
    bb->GetDesc(&d);
    S.backbuffer = bb;
    S.bb_w = (int)d.Width;
    S.bb_h = (int)d.Height;
    bb->Release();
    update_recenter_key();
    if (!S.backend->begin_frame(S.views)) return;
    if (!ensure_resources(dev)) return;
    S.have_hands = S.backend->hands(S.hands);
    // ricentro del sistema (SteamVR "Reset View", visore): il nostro riferimento vecchio girerebbe il mondo di quanto e'
    // cambiato il suo; si ricentra subito e di nuovo dopo mezzo secondo (il cambio vale da un istante indicato dal runtime)
    {
        static int again = 0;
        if (S.backend->take_space_changed()) { S.recenter_req = true; again = 45; }
        else if (again > 0 && --again == 0) S.recenter_req = true;
    }

    // testa di riferimento (ricentro): posizione e imbardata a meta' tra gli occhi
    Vec3 c{(S.views[0].p.x + S.views[1].p.x) / 2, (S.views[0].p.y + S.views[1].p.y) / 2, (S.views[0].p.z + S.views[1].p.z) / 2};
    if (!S.have_ref && !S.backend->recenter_at_start()) {
        S.have_ref = true;
        S.recenter_req = false;
    }
    if (S.recenter_req || !S.have_ref) {
        if (S.recenter_keep_h && S.have_ref) c.y = S.ref_pos.y;   // altezza di prima (arma fissa presa da chinati)
        S.recenter_keep_h = false;
        S.ref_yaw = yaw_of(S.views[0].q);
        S.ref_pos = c;
        S.shift_acc = Vec3{0, 0, 0};
        S.have_ref = true;
        S.recenter_req = false;
        logf("vr: ricentrato (imbardata %.1f gradi, posizione %.3f %.3f %.3f)", S.ref_yaw * 57.29578f, c.x, c.y, c.z);
        S.screen_latch = true;   // lo schermo, se aperto, torna davanti
    }
    Quat ref_inv = quat_axis(0, 1, 0, -S.ref_yaw);
    float upm = cfg().vr_units_per_meter;
    for (int e = 0; e < 2; e++) {
        Quat q = qmul(ref_inv, S.views[e].q);
        Vec3 d0{S.views[e].p.x - S.ref_pos.x, S.views[e].p.y - S.ref_pos.y, S.views[e].p.z - S.ref_pos.z};
        Vec3 p = qrot(ref_inv, d0);
        p.x *= upm; p.y *= upm; p.z *= upm;
        S.eye_view[e] = pose_inverse(q, p);
        S.eye_total[e] = S.eye_view[e];
    }
    clear_target(dev, S.both.surf, S.both_ds, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL, 0xFF000000, 1.0f, 0);
    // HUD: colore premoltiplicato (0) e, nel canale alfa, la TRASPARENZA del pannello (1 = si vede il mondo);
    // postfx la inverte per il visore. Vedi hud_draw.
    clear_target(dev, S.hud.surf, nullptr, D3DCLEAR_TARGET, 0xFF000000, 1.0f, 0);
    S.active = true;
    game::on_frame_begin(dev);
    begin_extra_view(dev);
}

bool is_backbuffer_target(IDirect3DDevice9* dev) {
    IDirect3DSurface9* rt = nullptr;
    dev->GetRenderTarget(0, &rt);
    if (S.lazy && rt != S.both.surf) { g_lazy_drops++; drop_lazy(); }   // qualcuno ha cambiato target: gli occhi non sono piu' montati
    bool r = rt && (rt == S.backbuffer || (S.lazy && rt == S.both.surf));
    if (rt) rt->Release();
    return r;
}

std::map<IDirect3DVertexDeclaration9*, bool> g_decl_pret;  // cache: GetDeclaration a ogni draw costa
bool pretransformed(IDirect3DDevice9* dev) {
    IDirect3DVertexDeclaration9* decl = nullptr;
    dev->GetVertexDeclaration(&decl);
    if (!decl) {
        DWORD fvf = 0;
        dev->GetFVF(&fvf);
        return (fvf & D3DFVF_POSITION_MASK) == D3DFVF_XYZRHW;
    }
    auto it = g_decl_pret.find(decl);
    if (it != g_decl_pret.end()) { decl->Release(); return it->second; }
    D3DVERTEXELEMENT9 el[MAXD3DDECLLENGTH + 1];
    UINT n = MAXD3DDECLLENGTH + 1;
    bool r = false;
    if (SUCCEEDED(decl->GetDeclaration(el, &n)))
        for (UINT i = 0; i + 1 < n; i++)
            if (el[i].Usage == D3DDECLUSAGE_POSITIONT) r = true;
    if (g_decl_pret.size() > 4096) g_decl_pret.clear();  // dichiarazioni rilasciate e ricreate: indirizzi riusati
    g_decl_pret[decl] = r;
    decl->Release();
    return r;
}

// Un draw 2D che scrive lo z-buffer fa parte della scena (cielo, sfondo), l'HUD di solito no
bool writes_depth(IDirect3DDevice9* dev) {
    DWORD z = 0, zw = 0;
    dev->GetRenderState(D3DRS_ZENABLE, &z);
    dev->GetRenderState(D3DRS_ZWRITEENABLE, &zw);
    return z && zw;
}

// 4 costanti a partire da c[r]: clip = M . (x y z 1). Prospettiva: riga z ~ q * riga w.
// strict (ricerca del registro tra costanti qualsiasi): riga w ~ versore, cioe' World senza scala.
// Con il registro gia' noto la World puo' avere una scala (billboard con la dimensione nella matrice:
// fumo e fuoco di Aces of WWI hanno |riga w| = 9,8): conta solo la forma.
bool perspective_rows(const float* c, bool strict = false) {
    const float* w = c + 12;
    float n2 = w[0] * w[0] + w[1] * w[1] + w[2] * w[2];
    if (strict ? (n2 < 0.25f || n2 > 4.0f) : n2 < 1e-8f) return false;
    float q = (c[8] * w[0] + c[9] * w[1] + c[10] * w[2]) / n2;
    if (q < 0.5f || q > 3.0f) return false;
    float tol = 1e-3f * (1 + fabsf(c[8]) + fabsf(c[9]) + fabsf(c[10]));
    return fabsf(c[8] - q * w[0]) < tol && fabsf(c[9] - q * w[1]) < tol && fabsf(c[10] - q * w[2]) < tol;
}

int find_wvp(IDirect3DDevice9* dev, float* consts /*96*4*/) {
    if (cfg().vr_shader_wvp >= 0) return cfg().vr_shader_wvp;
    if (S.wvp_reg >= 0) return S.wvp_reg;
    if (FAILED(dev->GetVertexShaderConstantF(0, consts, 96))) return -1;
    // ogni draw vota TUTTI i registri che sembrano una prospettiva (non solo il primo): la WVP vera la
    // hanno tutti i draw 3D, altri registri solo alcuni (es. Aces of WWI in volo: c2-c5 in 219 draw su 300).
    // Si decide solo se un registro ha almeno il 95% dei voti, altrimenti si ricomincia.
    int first = -1;
    for (int r = 0; r <= 92; r++)
        if (perspective_rows(consts + r * 4, true)) {
            S.wvp_votes[r]++;
            if (first < 0) first = r;
        }
    if (first < 0) return -1;
    if (++S.wvp_vote_total >= 300) {
        int best = -1, bn = 0;
        for (auto& kv : S.wvp_votes) if (kv.second > bn) { best = kv.first; bn = kv.second; }
        if (bn * 100 >= S.wvp_vote_total * 95) {
            S.wvp_reg = best;
            logf("vr: WorldViewProj dei vertex shader in c%d-c%d (trovata da sola: %d draw su %d)", best, best + 3, bn, S.wvp_vote_total);
            return best;
        }
        logf("vr: WorldViewProj non sicura (c%d in %d draw su %d): ricomincio a contare (o imposta [vr] shader_wvp)", best, bn, S.wvp_vote_total);
        S.wvp_votes.clear();
        S.wvp_vote_total = 0;
    }
    // non ancora deciso: il registro con piu' voti finora tra quelli di questo draw
    int pick = first, pn = 0;
    for (int r = first; r <= 92; r++) {
        auto it = S.wvp_votes.find(r);
        if (it != S.wvp_votes.end() && it->second > pn && perspective_rows(consts + r * 4, true)) { pick = r; pn = it->second; }
    }
    return pick;
}

// Matrice di un draw 3D con shader per l'occhio: M' = Pe * E * Pg^-1 * M (forma a colonne: clip = M v)
// near/far dell'abitacolo (EyesNear): q, r della proiezione sinistrorsa
void cockpit_qr(float& q, float& r) {
    float upm = cfg().vr_units_per_meter;
    float n = cfg().vr_cockpit_near * upm, f = cfg().vr_cockpit_far * upm;
    q = f / (f - n);
    r = -n * f / (f - n);
}

void eye_wvp(const float* m /*16, righe = registri*/, int e, float* out, bool near_obj) {
    // P del gioco dalla WVP (se WorldView e' rigida): xs, ys, q, r
    const float* w = m + 12;
    float n2 = w[0] * w[0] + w[1] * w[1] + w[2] * w[2];
    float xs = sqrtf(m[0] * m[0] + m[1] * m[1] + m[2] * m[2]) / sqrtf(n2);
    float ys = sqrtf(m[4] * m[4] + m[5] * m[5] + m[6] * m[6]) / sqrtf(n2);
    float q = (m[8] * w[0] + m[9] * w[1] + m[10] * w[2]) / n2;
    float r = m[11] - q * m[15];
    // WV (righe) = Pg^-1 * M:  x = clip.x/xs, y = clip.y/ys, z = clip.w, w = (clip.z - q clip.w)/r
    float wv[16];
    for (int j = 0; j < 4; j++) {
        wv[0 * 4 + j] = m[0 * 4 + j] / xs;
        wv[1 * 4 + j] = m[1 * 4 + j] / ys;
        wv[2 * 4 + j] = m[3 * 4 + j];
        wv[3 * 4 + j] = (m[2 * 4 + j] - q * m[3 * 4 + j]) / r;
    }
    // occhio: Pe * E, in forma a colonne = trasposta della forma a righe (E * Pe)
    const EyeView& v = S.views[e];
    float q2 = q, r2 = r;
    if (near_obj) cockpit_qr(q2, r2);
    Mat4 pe = projection_tangents(v.tl, v.tr, v.td, v.tu, q2, r2);
    Mat4 col = (S.eye_total[e] * pe).transposed();
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++) {
            float s = 0;
            for (int k = 0; k < 4; k++) s += col.m[i][k] * wv[k * 4 + j];
            out[i * 4 + j] = s;
        }
}

void notify_eye(const game::DrawInfo& di, int e, float q, float r, int pass = 0) {
    game::EyeInfo ei{};
    ei.eye = e;
    ei.pass = pass;
    memcpy(ei.eye_view, S.eye_total[e].m, sizeof(ei.eye_view));
    const EyeView& v = S.views[e];
    Mat4 pe = projection_tangents(v.tl, v.tr, v.td, v.tu, q, r);
    memcpy(ei.proj, pe.m, sizeof(ei.proj));
    game::on_eye(di, ei);
}

void draw_eyes_fixed(IDirect3DDevice9* dev, const game::DrawInfo& di, const std::function<HRESULT()>& redraw, const D3DVIEWPORT9& vp, bool near_obj) {
    D3DMATRIX view, proj;
    dev->GetTransform(D3DTS_VIEW, &view);
    dev->GetTransform(D3DTS_PROJECTION, &proj);
    float q = proj._33, r = proj._43;
    // proiezione destrorsa (OpenGL, e D3D "RH": _34 = -1, la telecamera guarda verso -z): si passa allo spazio
    // sinistrorso degli occhi (z -> -z) prima di applicare l'occhio; near/far restano gli stessi (q cambia segno)
    Mat4 flip = Mat4::identity();
    if (proj._34 < 0) {
        flip.m[2][2] = -1;
        q = -q;
    }
    if (near_obj) cockpit_qr(q, r);
    int passes = (std::max)(1, (std::min)(4, game::eye_passes(di)));
    for (int e = 0; e < 2; e++) {
        Mat4 v2 = Mat4::from(&view._11) * flip * S.eye_total[e];
        const EyeView& ev = S.views[e];
        Mat4 p2 = projection_tangents(ev.tl, ev.tr, ev.td, ev.tu, q, r);
        dev->SetTransform(D3DTS_VIEW, (const D3DMATRIX*)v2.m);
        dev->SetTransform(D3DTS_PROJECTION, (const D3DMATRIX*)p2.m);
        for (int p = 0; p < passes; p++) {
            if (p) {   // on_eye puo' aver cambiato la vista nella passata prima
                dev->SetTransform(D3DTS_VIEW, (const D3DMATRIX*)v2.m);
                dev->SetTransform(D3DTS_PROJECTION, (const D3DMATRIX*)p2.m);
            }
            notify_eye(di, e, q, r, p);
            if (!p) set_eye(dev, e, vp, near_obj ? 2 : 1);
            static const bool nofog = getenv("PCVR_NOFOG") != nullptr;   // prova: nebbia spenta negli occhi
            DWORD fog = 0;
            if (nofog) { dev->GetRenderState(D3DRS_FOGENABLE, &fog); dev->SetRenderState(D3DRS_FOGENABLE, FALSE); }
            redraw();
            if (nofog) dev->SetRenderState(D3DRS_FOGENABLE, fog);
        }
    }
    // vista in piu' (solo il mondo: niente arma in prima persona / abitacolo)
    for (int i = 0; i < S.xv_n && !near_obj; i++) {
        Mat4 v2 = Mat4::from(&view._11) * flip * S.xv_total[i];
        float t = S.xv_tan;
        Mat4 p2 = projection_tangents(-t, t, -t, t, q, r);
        dev->SetTransform(D3DTS_VIEW, (const D3DMATRIX*)v2.m);
        dev->SetTransform(D3DTS_PROJECTION, (const D3DMATRIX*)p2.m);
        game::EyeInfo ei{};
        ei.eye = 2 + i;
        memcpy(ei.eye_view, S.xv_total[i].m, sizeof(ei.eye_view));
        memcpy(ei.proj, p2.m, sizeof(ei.proj));
        game::on_eye(di, ei);
        set_target(dev, S.xv[i].surf, S.xv_ds[i], vp, S.xv[i].w, S.xv[i].h, 0);
        static const bool xnofog = getenv("PCVR_XV_NOFOG") != nullptr;   // prova: nebbia spenta nel mirino
        DWORD xfog = 0;
        if (xnofog) { dev->GetRenderState(D3DRS_FOGENABLE, &xfog); dev->SetRenderState(D3DRS_FOGENABLE, FALSE); }
        static const bool xocc = getenv("PCVR_XV_OCC") != nullptr;   // prova: pixel scritti nel mirino da ogni draw
        IDirect3DQuery9* oq = nullptr;
        if (xocc && S.xv_frames == 600 && SUCCEEDED(dev->CreateQuery(D3DQUERYTYPE_OCCLUSION, &oq))) oq->Issue(D3DISSUE_BEGIN);
        redraw();
        if (oq) {
            oq->Issue(D3DISSUE_END);
            DWORD px = 0;
            while (oq->GetData(&px, sizeof px, D3DGETDATA_FLUSH) == S_FALSE) {}
            oq->Release();
            DWORD zf = 0, ze = 0, zw = 0, fe = 0;
            dev->GetRenderState(D3DRS_ZFUNC, &zf); dev->GetRenderState(D3DRS_ZENABLE, &ze);
            dev->GetRenderState(D3DRS_ZWRITEENABLE, &zw); dev->GetRenderState(D3DRS_FOGENABLE, &fe);
            if (px) logf("vr: (prova) mirino: draw %d (%u vertici): %lu pixel, z %lu/%lu/%lu, nebbia %lu, vp z %.2f-%.2f", di.index, di.verts, px, ze, zw, zf, fe, vp.MinZ, vp.MaxZ);
        }
        if (xnofog) dev->SetRenderState(D3DRS_FOGENABLE, xfog);
    }
    dev->SetTransform(D3DTS_VIEW, &view);
    dev->SetTransform(D3DTS_PROJECTION, &proj);
}

void draw_eyes_shader(IDirect3DDevice9* dev, const game::DrawInfo& di, int reg, const std::function<HRESULT()>& redraw, const D3DVIEWPORT9& vp, bool near_obj) {
    float m[16], m2[16];
    dev->GetVertexShaderConstantF(reg, m, 4);
    for (int e = 0; e < 2; e++) {
        eye_wvp(m, e, m2, near_obj);
        dev->SetVertexShaderConstantF(reg, m2, 4);
        {
            const float* w = m + 12;
            float n2 = w[0] * w[0] + w[1] * w[1] + w[2] * w[2];
            float q = (m[8] * w[0] + m[9] * w[1] + m[10] * w[2]) / n2, r = m[11] - q * m[15];
            if (near_obj) cockpit_qr(q, r);
            notify_eye(di, e, q, r);
        }
        set_eye(dev, e, vp, near_obj ? 2 : 1);
        redraw();
    }
    dev->SetVertexShaderConstantF(reg, m, 4);
}

// ---------------------------------------------------------------------------------------------------------
// Vertici gia' proiettati dal gioco (XYZRHW): il vertex shader li riporta nello spazio della telecamera del
// gioco (w = 1/rhw; x, y dalla posizione a schermo con il FOV del gioco) e li proietta per l'occhio.
// Il clipping lo fa l'hardware nello spazio dell'occhio; la profondita' e' quella dell'occhio.
const char* PRET_HLSL = R"(
float4 M0 : register(c0); float4 M1 : register(c1); float4 M2 : register(c2); float4 M3 : register(c3);
float4 P : register(c4);   // centro x, y; 1/fx, 1/fy (pixel)
float4 Q : register(c5);   // fattore di profondita'
struct VI {
    float4 p : POSITION;
#if DIFF
    float4 d : COLOR0;
#endif
#if SPEC
    float4 s : COLOR1;
#endif
#if NT > 0
    float4 t0 : TEXCOORD0;
#endif
#if NT > 1
    float4 t1 : TEXCOORD1;
#endif
#if NT > 2
    float4 t2 : TEXCOORD2;
#endif
#if NT > 3
    float4 t3 : TEXCOORD3;
#endif
};
struct VO {
    float4 p : POSITION; float4 d : COLOR0; float4 s : COLOR1; float f : FOG;
#if NT > 0
    float4 t0 : TEXCOORD0;
#endif
#if NT > 1
    float4 t1 : TEXCOORD1;
#endif
#if NT > 2
    float4 t2 : TEXCOORD2;
#endif
#if NT > 3
    float4 t3 : TEXCOORD3;
#endif
};
VO main(VI i) {
    VO o;
    float w = Q.x / i.p.w;
    float4 v = float4((i.p.x - P.x) * P.z * w, -(i.p.y - P.y) * P.w * w, w, 1);
    o.p = float4(dot(M0, v), dot(M1, v), dot(M2, v), dot(M3, v));
#if DIFF
    o.d = i.d;
#else
    o.d = 1;
#endif
#if SPEC
    o.s = i.s; o.f = i.s.a;
#else
    o.s = 0; o.f = 1;
#endif
#if NT > 0
    o.t0 = i.t0;
#endif
#if NT > 1
    o.t1 = i.t1;
#endif
#if NT > 2
    o.t2 = i.t2;
#endif
#if NT > 3
    o.t3 = i.t3;
#endif
    return o;
}
)";

struct PretShader { IDirect3DVertexDeclaration9* decl = nullptr; IDirect3DVertexShader9* vs = nullptr; bool failed = false; };
std::map<DWORD, PretShader> g_pret;
pD3DCompile g_compile = nullptr;

PretShader* pret_shader(IDirect3DDevice9* dev, DWORD fvf) {
    PretShader& s = g_pret[fvf];
    if (s.vs || s.failed) return s.vs ? &s : nullptr;
    s.failed = true;
    if ((fvf & D3DFVF_POSITION_MASK) != D3DFVF_XYZRHW) return nullptr;
    UINT nt = (fvf & D3DFVF_TEXCOUNT_MASK) >> D3DFVF_TEXCOUNT_SHIFT;
    if (nt > 4) { logf("vr: FVF 0x%X con %u coordinate di texture: non riproiettato", (unsigned)fvf, nt); return nullptr; }
    // dichiarazione dei vertici equivalente all'FVF, con la posizione come POSITION (non POSITIONT)
    std::vector<D3DVERTEXELEMENT9> el;
    WORD off = 0;
    el.push_back({0, off, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0}); off += 16;
    if (fvf & D3DFVF_DIFFUSE) { el.push_back({0, off, D3DDECLTYPE_D3DCOLOR, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_COLOR, 0}); off += 4; }
    if (fvf & D3DFVF_SPECULAR) { el.push_back({0, off, D3DDECLTYPE_D3DCOLOR, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_COLOR, 1}); off += 4; }
    for (UINT t = 0; t < nt; t++) {
        BYTE type = D3DDECLTYPE_FLOAT2; WORD size = 8;
        switch ((fvf >> (16 + 2 * t)) & 3) {
        case 1: type = D3DDECLTYPE_FLOAT3; size = 12; break;
        case 2: type = D3DDECLTYPE_FLOAT4; size = 16; break;
        case 3: type = D3DDECLTYPE_FLOAT1; size = 4; break;
        }
        el.push_back({0, off, type, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, (BYTE)t});
        off += size;
    }
    el.push_back(D3DDECL_END());
    if (!g_compile) {
        HMODULE dc = LoadLibraryA("d3dcompiler_47.dll");
        g_compile = dc ? (pD3DCompile)GetProcAddress(dc, "D3DCompile") : nullptr;
        if (!g_compile) { logf("vr: d3dcompiler_47.dll non trovata: niente stereo per i vertici XYZRHW"); return nullptr; }
    }
    char nts[4];
    sprintf(nts, "%u", nt);
    D3D_SHADER_MACRO defs[] = {{"DIFF", (fvf & D3DFVF_DIFFUSE) ? "1" : "0"}, {"SPEC", (fvf & D3DFVF_SPECULAR) ? "1" : "0"},
                               {"NT", nts}, {nullptr, nullptr}};
    ID3DBlob *code = nullptr, *err = nullptr;
    HRESULT hr = g_compile(PRET_HLSL, strlen(PRET_HLSL), "pret", defs, nullptr, "main", "vs_2_0", 0, 0, &code, &err);
    if (FAILED(hr)) {
        logf("vr: shader XYZRHW non compilato: %s", err ? (const char*)err->GetBufferPointer() : "?");
        if (err) err->Release();
        return nullptr;
    }
    if (err) err->Release();
    bool ok = SUCCEEDED(dev->CreateVertexDeclaration(el.data(), &s.decl)) &&
              SUCCEEDED(dev->CreateVertexShader((const DWORD*)code->GetBufferPointer(), &s.vs));
    code->Release();
    if (!ok) { logf("vr: shader XYZRHW: creazione fallita (FVF 0x%X)", (unsigned)fvf); return nullptr; }
    s.failed = false;
    logf("vr: shader di riproiezione per i vertici XYZRHW (FVF 0x%X) pronto", (unsigned)fvf);
    return &s;
}

// z e rhw dei vertici di un draw UP con XYZRHW (la posizione e' all'inizio del vertice)
void pret_stats(const capture::DrawCall& dc, game::DrawInfo& di) {
    di.pret_known = false;
    if (!dc.up_vertices || dc.up_stride < 16) return;
    UINT first = 0, n = 0;
    if (dc.kind == capture::DrawKind::PrimUP) n = capture::vertex_count(dc.type, dc.prim_count);
    else if (dc.kind == capture::DrawKind::IndexedUP) { first = dc.min_index; n = dc.num_vertices; }
    if (!n) return;
    const BYTE* v = (const BYTE*)dc.up_vertices + (size_t)first * dc.up_stride;
    di.up_vertices = v;
    di.up_stride = dc.up_stride;
    di.up_count = n;
    float zmin = 1e30f, zmax = -1e30f, rmin = 1e30f, rmax = -1e30f, xmin = 1e30f, xmax = -1e30f, ymin = 1e30f, ymax = -1e30f;
    for (UINT i = 0; i < n; i++, v += dc.up_stride) {
        const float* p = (const float*)v;
        xmin = (std::min)(xmin, p[0]); xmax = (std::max)(xmax, p[0]);
        ymin = (std::min)(ymin, p[1]); ymax = (std::max)(ymax, p[1]);
        zmin = (std::min)(zmin, p[2]); zmax = (std::max)(zmax, p[2]);
        rmin = (std::min)(rmin, p[3]); rmax = (std::max)(rmax, p[3]);
    }
    di.pret_known = true;
    di.z_min = zmin; di.z_max = zmax; di.rhw_min = rmin; di.rhw_max = rmax;
    di.x_min = xmin; di.x_max = xmax; di.y_min = ymin; di.y_max = ymax;
}

void draw_eyes_pret(IDirect3DDevice9* dev, const game::DrawInfo& di, const std::function<HRESULT()>& redraw, const D3DVIEWPORT9& vp, bool near_obj) {
    DWORD fvf = 0;
    dev->GetFVF(&fvf);
    PretShader* sh = pret_shader(dev, fvf);
    if (!sh) return;
    IDirect3DVertexDeclaration9* old_decl = nullptr;
    dev->GetVertexDeclaration(&old_decl);
    IDirect3DVertexShader9* old_vs = nullptr;
    dev->GetVertexShader(&old_vs);
    float old_c[24];
    dev->GetVertexShaderConstantF(0, old_c, 6);
    DWORD clip = TRUE;
    dev->GetRenderState(D3DRS_CLIPPING, &clip);
    dev->SetRenderState(D3DRS_CLIPPING, TRUE);
    dev->SetVertexDeclaration(sh->decl);
    dev->SetVertexShader(sh->vs);

    const Config& c = cfg();
    float upm = c.vr_units_per_meter;
    float n = c.vr_pret_near * upm, f = c.vr_pret_far * upm;
    float q = f / (f - n), r = -n * f / (f - n);
    if (near_obj) cockpit_qr(q, r);
    // proiezione del gioco: centro del viewport e focale dal FOV orizzontale (pixel quadrati)
    float fx = (vp.Width * 0.5f) / tanf(c.vr_pret_fov * 0.5f * 3.14159265f / 180.0f);
    float pc[8] = {vp.X + vp.Width * 0.5f, vp.Y + vp.Height * 0.5f, 1.0f / fx, 1.0f / fx, game::depth_scale(di), 0, 0, 0};
    dev->SetVertexShaderConstantF(4, pc, 2);
    for (int e = 0; e < 2; e++) {
        const EyeView& ev = S.views[e];
        Mat4 m = S.eye_total[e] * projection_tangents(ev.tl, ev.tr, ev.td, ev.tu, q, r);
        float cols[16];
        for (int i = 0; i < 4; i++)
            for (int j = 0; j < 4; j++) cols[i * 4 + j] = m.m[j][i];
        dev->SetVertexShaderConstantF(0, cols, 4);
        notify_eye(di, e, q, r);
        set_eye(dev, e, vp, near_obj ? 2 : 1);
        redraw();
    }
    dev->SetVertexShaderConstantF(0, old_c, 6);
    dev->SetRenderState(D3DRS_CLIPPING, clip);
    dev->SetVertexShader(old_vs);
    if (fvf) dev->SetFVF(fvf);
    else dev->SetVertexDeclaration(old_decl);
    if (old_vs) old_vs->Release();
    if (old_decl) old_decl->Release();
}

void flush_background(IDirect3DDevice9* dev) {
    if (!S.bg_pending) return;
    S.bg_pending = false;
    for (int e = 0; e < 2; e++) {
        RECT r = {e * S.eye[0].w, 0, (e + 1) * S.eye[0].w, S.eye[0].h};
        dev->StretchRect(S.bg.surf, nullptr, S.both.surf, &r, D3DTEXF_LINEAR);
    }
}

// Draw 2D sul pannello HUD. Il colore si fonde come nel gioco; il canale alfa tiene la trasparenza T del pannello
// (quanto del mondo dietro resta visibile) e la moltiplica per il fattore di destinazione del draw, come il gioco
// fa con lo schermo: risultato = C + mondo * T, esatto per i fattori ONE / ZERO / SRCALPHA / INVSRCALPHA.
// Prima si fondeva anche l'alfa con gli stati del gioco: un draw "neutro" a tutto schermo (Unreal: nero, ONE /
// SRCALPHA, il lampeggio dello schermo dopo un colpo) rendeva opaco e nero tutto il pannello. I fattori a colore
// (SRCCOLOR, INVSRCCOLOR: glow, modulazione) lasciano T com'e': luce aggiunta, niente riquadri neri.
void hud_draw(IDirect3DDevice9* dev, const std::function<HRESULT()>& redraw) {
    DWORD blend, sb, db, sep, sba, dba, opa, cw;
    dev->GetRenderState(D3DRS_ALPHABLENDENABLE, &blend);
    dev->GetRenderState(D3DRS_SRCBLEND, &sb);
    dev->GetRenderState(D3DRS_DESTBLEND, &db);
    dev->GetRenderState(D3DRS_SEPARATEALPHABLENDENABLE, &sep);
    dev->GetRenderState(D3DRS_SRCBLENDALPHA, &sba);
    dev->GetRenderState(D3DRS_DESTBLENDALPHA, &dba);
    dev->GetRenderState(D3DRS_BLENDOPALPHA, &opa);
    dev->GetRenderState(D3DRS_COLORWRITEENABLE, &cw);
    DWORD t_factor;
    if (!blend) {   // opaco: colore com'e', pannello opaco
        dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_ONE);
        dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_ZERO);
        t_factor = D3DBLEND_ZERO;
    } else {
        switch (db) {
        case D3DBLEND_ZERO: case D3DBLEND_ONE: case D3DBLEND_SRCALPHA: case D3DBLEND_INVSRCALPHA: t_factor = db; break;
        default: t_factor = D3DBLEND_ONE; break;   // fattori a colore o di destinazione: trasparenza invariata
        }
    }
    dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
    dev->SetRenderState(D3DRS_SEPARATEALPHABLENDENABLE, TRUE);
    dev->SetRenderState(D3DRS_SRCBLENDALPHA, D3DBLEND_ZERO);
    dev->SetRenderState(D3DRS_DESTBLENDALPHA, t_factor);
    dev->SetRenderState(D3DRS_BLENDOPALPHA, D3DBLENDOP_ADD);
    dev->SetRenderState(D3DRS_COLORWRITEENABLE, cw | D3DCOLORWRITEENABLE_ALPHA);
    redraw();
    dev->SetRenderState(D3DRS_ALPHABLENDENABLE, blend);
    dev->SetRenderState(D3DRS_SRCBLEND, sb);
    dev->SetRenderState(D3DRS_DESTBLEND, db);
    dev->SetRenderState(D3DRS_SEPARATEALPHABLENDENABLE, sep);
    dev->SetRenderState(D3DRS_SRCBLENDALPHA, sba);
    dev->SetRenderState(D3DRS_DESTBLENDALPHA, dba);
    dev->SetRenderState(D3DRS_BLENDOPALPHA, opa);
    dev->SetRenderState(D3DRS_COLORWRITEENABLE, cw);
}

void save_target(IDirect3DDevice9* dev, Target2D& t, const std::string& path) {
    if (!t.surf) return;
    IDirect3DSurface9* sys = nullptr;
    if (FAILED(dev->CreateOffscreenPlainSurface(t.w, t.h, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &sys, nullptr))) return;
    if (SUCCEEDED(dev->GetRenderTargetData(t.surf, sys))) {
        std::vector<uint32_t> px;
        int w, h;
        if (surface_to_bgra(sys, px, w, h)) {
            write_bmp(path, px.data(), w, h);
            // pannelli con trasparenza (HUD): anche l'alfa, in grigi (nero = trasparente), nel file *_alpha.bmp
            if (path.find("hud") != std::string::npos) {
                std::vector<uint32_t> a(px.size());
                for (size_t i = 0; i < px.size(); i++) { uint32_t v = px[i] >> 24; a[i] = 0xFF000000u | (v << 16) | (v << 8) | v; }
                std::string ap = path;
                size_t dot = ap.rfind('.');
                ap.insert(dot == std::string::npos ? ap.size() : dot, "_alpha");
                write_bmp(ap, a.data(), w, h);
            }
        }
    }
    sys->Release();
}

} // namespace

bool enabled() { return S.backend != nullptr; }
int frame_draws3d() { return S.draws3d; }

void on_device_created(IDirect3DDevice9* dev, bool ex, IDirect3D9* d3d, UINT adapter, HWND hwnd) {
    const Config& c = cfg();
    if (!c.vr_enabled) return;
    S.dev = dev;
    S.ex = ex;
    S.hwnd = hwnd;
    game::init();
    logf("vr: modulo di gioco: %s", game::name());
    // grafica del gioco ricreata (opzioni video cambiate dal menu: vid_restart). Prima si creava un secondo OpenXR con
    // il primo ancora aperto: xrCreateInstance -10 (limite) e la VR non tornava piu' (issue 2 e 3 su GitHub, 20/12/2026).
    // Ora la sessione resta quella di prima; si rifanno solo le texture condivise, col device nuovo.
    if (S.backend) {
        release_all();
        S.backend->forget_shared();
        S.open = false;
        logf("vr: grafica del gioco ricreata: backend %s tenuto, texture rifatte", S.backend->name());
        return;
    }
    if (c.vr_backend == "openxr") {
        LUID luid = {};
        IDirect3D9Ex* d3dex = nullptr;
        if (ex && SUCCEEDED(d3d->QueryInterface(__uuidof(IDirect3D9Ex), (void**)&d3dex))) {
            d3dex->GetAdapterLUID(adapter, &luid);
            d3dex->Release();
        }
        if (!ex) logf("vr: ATTENZIONE: device non D3D9Ex, OpenXR non puo' ricevere le immagini");
        else S.backend = vr::create_openxr(luid);
        if (!S.backend) logf("vr: OpenXR non disponibile: il gioco continua senza VR");
    } else {
        S.backend = vr::create_preview();
    }
    if (S.backend) logf("vr: backend %s attivo", S.backend->name());
}

void on_reset() {
    drop_lazy();
    release_all();
    if (S.backend) S.backend->forget_shared();
    S.open = false;
}

void recenter(bool keep_height) { S.recenter_req = true; S.recenter_keep_h = keep_height; }

bool reference(float& yaw, float pos[3]) {
    if (!S.have_ref) return false;
    yaw = S.ref_yaw;
    pos[0] = S.ref_pos.x; pos[1] = S.ref_pos.y; pos[2] = S.ref_pos.z;
    return true;
}

// sposta il riferimento in orizzontale di (dx, dz) metri nello spazio ricentrato: testa e mani risultano spostate di
// -(dx, dz). Per il "passi veri" del gioco: il personaggio ha raggiunto la testa, la testa torna al centro.
void shift_reference(float dx, float dz) {
    if (!S.have_ref) return;
    Vec3 v = qrot(quat_axis(0, 1, 0, S.ref_yaw), Vec3{dx, 0, dz});
    S.ref_pos.x += v.x; S.ref_pos.z += v.z;
    S.shift_acc.x += dx; S.shift_acc.z += dz;
}

bool head_pose(float q[4], float p[3]) {
    if (!S.backend || !S.have_ref) return false;
    Quat ref_inv = quat_axis(0, 1, 0, -S.ref_yaw);
    Quat h = qmul(ref_inv, S.views[0].q);   // gli occhi hanno lo stesso orientamento (salvo visori inclinati: basta il primo)
    Vec3 c{(S.views[0].p.x + S.views[1].p.x) / 2 - S.ref_pos.x, (S.views[0].p.y + S.views[1].p.y) / 2 - S.ref_pos.y,
           (S.views[0].p.z + S.views[1].p.z) / 2 - S.ref_pos.z};
    Vec3 r = qrot(ref_inv, c);
    q[0] = h.x; q[1] = h.y; q[2] = h.z; q[3] = h.w;
    p[0] = r.x; p[1] = r.y; p[2] = r.z;
    return true;
}

bool exit_requested() { return S.backend && S.backend->exit_requested(); }

// mancini ([vr] left_handed): per il gioco la mano 1 ("destra", quella dell'arma) e' il controller sinistro e viceversa;
// grilletto, impugnatura e vibrazioni vanno con la mano. Levette (con il loro click) e A/B/X/Y vanno con la mano solo se
// chiesto (left_handed_swap_sticks / _buttons, opzioni separate: di solito i mancini vogliono solo l'arma a sinistra).
// Il tasto Menu resta quello del controller sinistro (sul destro dei Touch non c'e'). L'HUD su un controller usa i
// controller veri (hand_phys).
static int phys(int h) { return cfg().vr_left_handed && (h == 0 || h == 1) ? 1 - h : h; }
static bool hand_phys(int h, HandInfo& out);

void haptic(int hand, float amplitude, float seconds) {
    if (S.backend) S.backend->haptic(phys(hand), amplitude, seconds);
}

bool hand(int h, HandInfo& out) {
    if (!hand_phys(phys(h), out)) return false;
    if (phys(h) != h) {
        HandInfo o;
        bool have = hand_phys(h, o);
        bool m = have && o.menu;   // Menu dal controller sinistro vero
        out.menu = h == 0 ? (m || out.menu) : false;
        if (have && !cfg().vr_lh_swap_sticks) { out.stick_x = o.stick_x; out.stick_y = o.stick_y; out.stick_click = o.stick_click; }
        if (have && !cfg().vr_lh_swap_buttons) { out.primary = o.primary; out.secondary = o.secondary; }
    }
    return true;
}

static bool hand_phys(int h, HandInfo& out) {
    out = HandInfo{};
    if (h < 0 || h > 1) return false;
    HandState st;
    if (S.test_hand[h]) {
        st = S.test_hands[h];
        st.p.x -= S.shift_acc.x; st.p.z -= S.shift_acc.z;   // come le mani vere dopo shift_reference
        static const char* gt = getenv("PCVR_GRIP_TEST");   // (prova) palmo finto "x y z" rispetto alla mira
        if (gt && sscanf(gt, "%f %f %f", &st.gp.x, &st.gp.y, &st.gp.z) == 3) st.grip_ok = true;
    } else {
        if (!S.backend || !S.have_ref || !S.have_hands) return false;
        st = S.hands[h];
        // nello spazio della testa ricentrata
        Quat ref_inv = quat_axis(0, 1, 0, -S.ref_yaw);
        st.q = qmul(ref_inv, st.q);
        st.p = qrot(ref_inv, Vec3{st.p.x - S.ref_pos.x, st.p.y - S.ref_pos.y, st.p.z - S.ref_pos.z});
    }
    out.tracked = st.active;
    out.q[0] = st.q.x; out.q[1] = st.q.y; out.q[2] = st.q.z; out.q[3] = st.q.w;
    out.p[0] = st.p.x; out.p[1] = st.p.y; out.p[2] = st.p.z;
    out.stick_x = st.stick_x; out.stick_y = st.stick_y; out.trigger = st.trigger; out.squeeze = st.squeeze;
    out.primary = st.primary; out.secondary = st.secondary; out.stick_click = st.stick_click; out.menu = st.menu;
    out.grip_ok = st.grip_ok; out.gp[0] = st.gp.x; out.gp[1] = st.gp.y; out.gp[2] = st.gp.z;
    return true;
}

bool screen_pose(float& yaw, float pos[3]) {
    if (!S.backend || !S.have_ref) { yaw = 0; pos[0] = pos[1] = pos[2] = 0; return false; }
    yaw = S.cur_screen_yaw - S.ref_yaw;
    Vec3 p = qrot(quat_axis(0, 1, 0, -S.ref_yaw), Vec3{S.cur_screen_pos.x - S.ref_pos.x, S.cur_screen_pos.y - S.ref_pos.y,
                                                       S.cur_screen_pos.z - S.ref_pos.z});
    pos[0] = p.x; pos[1] = p.y; pos[2] = p.z;
    return true;
}

void test_hand(int h, const HandInfo* in) {
    if (h < 0 || h > 1) return;
    S.test_hand[h] = in != nullptr;
    if (!in) return;
    HandState& t = S.test_hands[h];
    t = HandState{};
    t.active = in->tracked;
    t.q = Quat{in->q[0], in->q[1], in->q[2], in->q[3]};
    t.p = Vec3{in->p[0], in->p[1], in->p[2]};
    t.stick_x = in->stick_x; t.stick_y = in->stick_y; t.trigger = in->trigger; t.squeeze = in->squeeze;
    t.primary = in->primary; t.secondary = in->secondary; t.stick_click = in->stick_click; t.menu = in->menu;
}

void request_dump(const std::string& prefix) { S.dump_prefix = prefix; }
IDirect3DTexture9* extra_view_texture(int i) { return S.active && i >= 0 && i < S.xv_n ? S.xv[i].tex : nullptr; }

void on_clear(IDirect3DDevice9* dev, DWORD count, const D3DRECT*, DWORD flags, D3DCOLOR color, float z, DWORD stencil) {
    if (!S.backend) return;
    lazy_restore(dev);   // il Clear vero del gioco va nel backbuffer
    if (!S.open) begin_frame(dev);
    if (!S.active || !is_backbuffer_target(dev) || count != 0) return;
    game::on_clear(flags);
    clear_target(dev, S.both.surf, S.both_ds, flags, color, z, stencil);
    if (flags & D3DCLEAR_TARGET) clear_target(dev, S.bg.surf, nullptr, D3DCLEAR_TARGET, color, 1.0f, 0);
    // anche le viste in piu' (mirino), col colore del gioco: con la nebbia (Spearhead, mappe innevate) dove non c'e'
    // geometria lo sfondo e' il colore della nebbia del Clear, e il mirino lo aveva nero (save dell'utente 24/12,
    // tests\sh_nero1)
    for (int i = 0; i < S.xv_n; i++) clear_target(dev, S.xv[i].surf, S.xv_ds[i], flags, color, z, stencil);
}

static bool on_draw_impl(IDirect3DDevice9* dev, const capture::DrawCall& dc, const std::function<HRESULT()>& redraw);
bool on_draw(IDirect3DDevice9* dev, const capture::DrawCall& dc, const std::function<HRESULT()>& redraw) {
    ProfScope ps(&PR.draw);
    if (prof_on()) PR.draws++;
    return on_draw_impl(dev, dc, redraw);
}
static bool on_draw_impl(IDirect3DDevice9* dev, const capture::DrawCall& dc, const std::function<HRESULT()>& redraw) {
    if (!S.backend) return false;
    if (!S.open) begin_frame(dev);
    if (!S.active || !is_backbuffer_target(dev)) return false;
    double pre_t0 = prof_on() ? prof_ms() : 0;
    static const bool filter_log = getenv("PCVR_FILTER_LOG") != nullptr;
    if (filter_log) {   // prova (lamiere che tremolano, utente 22/12): filtri delle texture dei draw
        static std::map<unsigned, int> hist; static int nd = 0;
        DWORD mn = 0, mp = 0, an = 0, mg = 0; float lb = 0;
        dev->GetSamplerState(0, D3DSAMP_MINFILTER, &mn); dev->GetSamplerState(0, D3DSAMP_MIPFILTER, &mp);
        dev->GetSamplerState(0, D3DSAMP_MAXANISOTROPY, &an); dev->GetSamplerState(0, D3DSAMP_MAGFILTER, &mg);
        DWORD lbd = 0; dev->GetSamplerState(0, D3DSAMP_MIPMAPLODBIAS, &lbd); memcpy(&lb, &lbd, 4);
        hist[(mn << 24) | (mp << 16) | (mg << 8) | (an & 0xFF)]++;
        if (++nd % 20000 == 0) {
            std::string t;
            for (auto& kv : hist) { char b[64]; snprintf(b, sizeof b, " min%u mip%u mag%u aniso%u: %d;", kv.first >> 24, (kv.first >> 16) & 0xFF, (kv.first >> 8) & 0xFF, kv.first & 0xFF, kv.second); t += b; }
            logf("vr: (prova) filtri delle texture (stadio 0, lod bias %.2f):%s", lb, t.c_str());
            hist.clear();
        }
    }

    game::DrawInfo di{};
    di.dev = dev;
    di.index = S.draw_index++;
    di.pretransformed = pretransformed(dev);
    di.wvp_register = -1;
    di.draws_3d_so_far = S.draws3d;
    di.prims = dc.prim_count;
    di.verts = dc.num_vertices;
    IDirect3DVertexShader9* vs = nullptr;
    dev->GetVertexShader(&vs);
    di.shader = vs != nullptr;
    if (vs) vs->Release();
    bool pret3d = false;
    if (!di.pretransformed && dc.up_vertices) {   // draw UP qualsiasi: vertici per il modulo (dissolvenze 2D a tutto schermo)
        UINT first = 0, n = 0;
        if (dc.kind == capture::DrawKind::PrimUP) n = capture::vertex_count(dc.type, dc.prim_count);
        else if (dc.kind == capture::DrawKind::IndexedUP) { first = dc.min_index; n = dc.num_vertices; }
        if (n) {
            di.up_vertices = (const BYTE*)dc.up_vertices + (size_t)first * dc.up_stride;
            di.up_stride = dc.up_stride;
            di.up_count = n;
        }
    }
    if (di.pretransformed) {
        pret_stats(dc, di);
        pret3d = cfg().vr_pret && !di.shader && di.pret_known && di.z_max > cfg().vr_pret_2d_z;
    } else {
        if (di.shader) {
            static float consts[96 * 4];
            int reg = find_wvp(dev, consts);
            if (reg >= 0) {
                float m[16];
                dev->GetVertexShaderConstantF(reg, m, 4);
                di.perspective = perspective_rows(m);
                di.wvp_register = reg;
            }
        } else {
            D3DMATRIX p;
            dev->GetTransform(D3DTS_PROJECTION, &p);
            di.perspective = fabsf(p._34) > 1e-6f && fabsf(p._44) < 1e-6f;
        }
    }

    if (prof_on()) PR.pre += prof_ms() - pre_t0;
    if (!di.perspective) lazy_restore(dev);   // 2D: classify e i pannelli guardano il target vero
    game::Target t;
    { ProfScope pc(&PR.classify); t = game::classify(di); }
    if (t == game::Target::Auto) {
        if (di.perspective || pret3d) t = game::Target::Eyes;
        else if (cfg().vr_background_2d && (S.draws3d == 0 || writes_depth(dev))) t = game::Target::Background;
        else t = game::Target::Hud;
    }
    if (t == game::Target::Skip) return false;
    {   // prova (PCVR_SKIP_EYES=a-b): i draw a..b del fotogramma non vanno negli occhi (ricerca per bisezione)
        static int sk_a = -1, sk_b = -2;
        static bool sk_read = false;
        if (!sk_read) { sk_read = true; if (const char* e = getenv("PCVR_SKIP_EYES")) sscanf(e, "%d-%d", &sk_a, &sk_b); }
        if ((t == game::Target::Eyes || t == game::Target::EyesNear) && (int)di.index >= sk_a && (int)di.index <= sk_b) return false;
    }
    bool eyes = t == game::Target::Eyes || t == game::Target::EyesNear;

    ProfScope pa(&PR.after);
    if (!eyes) lazy_restore(dev);
    D3DVIEWPORT9 vp;
    dev->GetViewport(&vp);
    TargetScope scope(dev);
    scope.keep = eyes && keep_eyes_on();
    ProfScope pin(&PR.inner);
    switch (t) {
    case game::Target::Eyes:
    case game::Target::EyesNear: {
        bool near_obj = t == game::Target::EyesNear;
        flush_background(dev);
        S.draws3d++;
        {
            float b[16];
            Mat4 body = game::body_transform(b) ? Mat4::from(b) : Mat4::identity();
            for (int e = 0; e < 2; e++) S.eye_total[e] = body * S.eye_view[e];
            for (int i = 0; i < 2; i++) S.xv_total[i] = body * S.xv_view[i];
        }
        ProfScope pe(&PR.eyes);
        if (di.pretransformed && cfg().vr_pret && !di.shader) draw_eyes_pret(dev, di, redraw, vp, near_obj);
        else if (di.perspective && !di.shader) draw_eyes_fixed(dev, di, redraw, vp, near_obj);
        else if (di.perspective) draw_eyes_shader(dev, di, di.wvp_register, redraw, vp, near_obj);
        else for (int e = 0; e < 2; e++) {  // forzato dal modulo: il modulo lo corregge in on_eye
            notify_eye(di, e, 1.0f, 0.0f);
            set_eye(dev, e, vp, near_obj ? 2 : 1);
            redraw();
        }
        game::after_eyes(di);
        break;
    }
    case game::Target::Background:
        set_target(dev, S.bg.surf, nullptr, vp, S.bg.w, S.bg.h);
        redraw();
        S.bg_pending = true;
        S.bg_draws++;
        break;
    default:  // Hud
        ProfScope ph(&PR.hud);
        set_target(dev, S.hud.surf, nullptr, vp, S.hud.w, S.hud.h);
        hud_draw(dev, redraw);
        break;
    }
    return eyes;
}

// [vr] hud_attach: il pannello HUD (gia' passato da postfx: colore premoltiplicato, alfa = copertura) disegnato negli
// occhi come un rettangolo attaccato a un controller, sopra al mondo. false = controller non tracciato (pannello normale).
bool draw_hud_on_hand(IDirect3DDevice9* dev) {
    const Config& c = cfg();
    if (c.vr_hud_attach == 0 || !S.hud_out.tex) return false;
    HandInfo h;
    if (!hand_phys(c.vr_hud_attach == 1 ? 0 : 1, h) || !h.tracked) return false;
    float upm = c.vr_units_per_meter;
    Quat q{h.q[0], h.q[1], h.q[2], h.q[3]};
    Quat qt = qmul(q, quat_axis(1, 0, 0, c.vr_hud_hand_tilt * 0.0174533f));
    Vec3 ctr = qrot(q, Vec3{c.vr_hud_hand_offset[0], c.vr_hud_hand_offset[1], c.vr_hud_hand_offset[2]});
    ctr = Vec3{h.p[0] + ctr.x, h.p[1] + ctr.y, h.p[2] + ctr.z};
    Vec3 rx = qrot(qt, Vec3{1, 0, 0}), uy = qrot(qt, Vec3{0, 1, 0});
    float w = c.vr_hud_hand_width, hh = w * S.hud_out.h / (float)(S.hud_out.w ? S.hud_out.w : 1);
    struct V { float x, y, z, u, v; };
    V v[4];
    const float cu[4] = {0, 1, 0, 1}, cv[4] = {0, 0, 1, 1};
    for (int i = 0; i < 4; i++) {
        float a = (cu[i] - 0.5f) * w, b = (0.5f - cv[i]) * hh;
        v[i] = {(ctr.x + rx.x * a + uy.x * b) * upm, (ctr.y + rx.y * a + uy.y * b) * upm, (ctr.z + rx.z * a + uy.z * b) * upm, cu[i], cv[i]};
    }
    TargetScope scope(dev);
    IDirect3DStateBlock9* sb = nullptr;
    if (FAILED(dev->CreateStateBlock(D3DSBT_ALL, &sb))) return false;
    float n = c.vr_pret_near * upm, fa = c.vr_pret_far * upm;
    float q2 = fa / (fa - n), r2 = -n * fa / (fa - n);
    D3DVIEWPORT9 full{0, 0, (DWORD)S.bb_w, (DWORD)S.bb_h, 0.0f, 1.0f};
    D3DMATRIX I = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    dev->SetVertexShader(nullptr);
    dev->SetPixelShader(nullptr);
    dev->SetFVF(D3DFVF_XYZ | D3DFVF_TEX1);
    dev->SetTexture(0, S.hud_out.tex);
    dev->SetTexture(1, nullptr);
    dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
    dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
    dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
    dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
    dev->SetTextureStageState(0, D3DTSS_TEXCOORDINDEX, 0);
    dev->SetTextureStageState(0, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
    dev->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
    dev->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
    dev->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
    dev->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
    dev->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
    dev->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
    dev->SetRenderState(D3DRS_ZENABLE, FALSE);
    dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
    dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_ONE);
    dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
    dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    dev->SetRenderState(D3DRS_FOGENABLE, FALSE);
    dev->SetRenderState(D3DRS_LIGHTING, FALSE);
    dev->SetRenderState(D3DRS_STENCILENABLE, FALSE);
    dev->SetRenderState(D3DRS_CLIPPING, TRUE);
    dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
    dev->SetTransform(D3DTS_WORLD, &I);
    for (int e = 0; e < 2; e++) {
        set_eye(dev, e, full, 0);
        const EyeView& ev = S.views[e];
        Mat4 pe = projection_tangents(ev.tl, ev.tr, ev.td, ev.tu, q2, r2);
        dev->SetTransform(D3DTS_VIEW, (const D3DMATRIX*)S.eye_view[e].m);
        dev->SetTransform(D3DTS_PROJECTION, (const D3DMATRIX*)pe.m);
        pcvr::raw_draw_up(dev, D3DPT_TRIANGLESTRIP, 2, v, sizeof(V));
    }
    sb->Apply();
    sb->Release();
    return true;
}

static void on_present_impl(IDirect3DDevice9* dev);
void on_present(IDirect3DDevice9* dev) {
    if (prof_on()) {
        double t = prof_ms();
        if (PR.last > 0) PR.total += t - PR.last;
        PR.last = t;
        if (++PR.frames >= 300) {
            double k = 1.0 / PR.frames;
            logf("vr: (prova) tempi per fotogramma: totale %.2f ms; draw %.2f (prima %.2f, classifica %.2f, occhi %.2f, hud %.2f, target salva/rimetti %.2f; %d draw; occhi smontati %d, persi %d), invio %.2f, inizio %.2f, resto (gioco) %.2f",
                 PR.total * k, PR.draw * k, PR.pre * k, PR.classify * k, PR.eyes * k, PR.hud * k, (PR.after - PR.inner) * k, (int)(PR.draws * k), (int)(g_lazy_restores * k), (int)(g_lazy_drops * k), PR.present * k, PR.begin * k,
                 (PR.total - PR.draw - PR.present - PR.begin) * k);
            double l = PR.last; PR = {}; PR.last = l; g_lazy_restores = g_lazy_drops = 0;
        }
    }
    ProfScope ps(&PR.present);
    on_present_impl(dev);
}
static void on_present_impl(IDirect3DDevice9* dev) {
    lazy_restore(dev);
    if (!S.backend) return;
    if (!S.open) begin_frame(dev);
    S.open = false;
    if (!S.active) {
        // il runtime non vuole immagini (visore in pausa, app non visibile): il fotogramma va chiuso lo stesso
        vr::FrameSubmit none{};
        S.backend->end_frame(none);
        return;
    }
    S.frames++;
    vr::FrameSubmit f{};
    f.is3d = S.draws3d >= cfg().vr_min_3d_draws;
    if (getenv("PCVR_LOG_DRAWS3D")) logf("vr: (prova) %d draw 3D", S.draws3d);
    if (!f.is3d) {
        // menu / filmato: il fotogramma intero va sullo schermo virtuale
        IDirect3DSurface9* bb = nullptr;
        if (SUCCEEDED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb))) {
            dev->StretchRect(bb, nullptr, S.screen.surf, nullptr, D3DTEXF_NONE);
            bb->Release();
        }
    } else {
        flush_background(dev);
        // aggiunte del modulo (es. laser) negli occhi, con la profondita' del mondo
        TargetScope scope(dev);
        const Config& c = cfg();
        float upm = c.vr_units_per_meter, n = c.vr_pret_near * upm, fa = c.vr_pret_far * upm;
        float q = fa / (fa - n), r = -n * fa / (fa - n);
        D3DVIEWPORT9 full{0, 0, (DWORD)S.bb_w, (DWORD)S.bb_h, 0.0f, 1.0f};
        for (int e = 0; e < 2; e++) {
            set_eye(dev, e, full, 1);
            const EyeView& ev = S.views[e];
            Mat4 pe = projection_tangents(ev.tl, ev.tr, ev.td, ev.tu, q, r);
            game::draw_eye_extras(dev, e, &S.eye_view[e].m[0][0], &pe.m[0][0]);
        }
    }
    {
        postfx::Params p;   // HUD: solo la rampa del gioco (le icone sono gia' chiare), alpha com'e'
        p.keep_alpha = true;
        p.invert_alpha = true;   // da trasparenza del pannello a copertura (alfa premoltiplicato per il visore)
        if (!postfx::apply(dev, S.hud.tex, nullptr, S.hud_out.surf, nullptr, p)) dev->StretchRect(S.hud.surf, nullptr, S.hud_out.surf, nullptr, D3DTEXF_NONE);
    }
    f.hud_in_eyes = f.is3d && draw_hud_on_hand(dev);
    copy_eyes(dev);
    {
        const Config& c = cfg();
        if (!f.is3d) {
            postfx::Params ps;
            ps.gamma = c.vr_gamma; ps.gain = c.vr_brightness; ps.lift = c.vr_black_lift;
            if (!postfx::apply(dev, S.screen.tex, nullptr, S.screen_out.surf, nullptr, ps)) dev->StretchRect(S.screen.surf, nullptr, S.screen_out.surf, nullptr, D3DTEXF_NONE);
        }
    }
    // il visore legge le texture da un altro device: aspettiamo che la GPU abbia finito
    // (a tempo, massimo 50 ms: se scade il visore riceve un'immagine non finita o vecchia con la posa nuova = tremolio
    // girando la testa; lo si scrive nel log)
    if (S.flush_query) {
        S.flush_query->Issue(D3DISSUE_END);
        LARGE_INTEGER t0, t1, fq;
        QueryPerformanceCounter(&t0);
        QueryPerformanceFrequency(&fq);
        bool done = false;
        double ms = 0;
        for (;;) {
            HRESULT hr = S.flush_query->GetData(nullptr, 0, D3DGETDATA_FLUSH);
            QueryPerformanceCounter(&t1);
            ms = (t1.QuadPart - t0.QuadPart) * 1000.0 / fq.QuadPart;
            if (hr != S_FALSE) { done = hr == S_OK; break; }
            if (ms > 50) break;
        }
        static int timeouts = 0, frames = 0;
        static double sum = 0, mx = 0;
        frames++; sum += ms; if (ms > mx) mx = ms;
        if (!done && (timeouts++ < 5 || timeouts % 500 == 0))
            logf("vr: la GPU non ha finito gli occhi in tempo (%.1f ms, %d volte)", ms, timeouts);
        if (frames >= 900) {
            logf("vr: attesa della GPU prima dell'invio: media %.2f ms, massima %.2f ms, scaduta %d volte", sum / frames, mx, timeouts);
            frames = 0; sum = 0; mx = 0;
        }
    }
    f.eye[0] = S.eye[0].share;
    f.eye[1] = S.eye[1].share;
    f.hud = S.hud_out.share;
    f.screen = S.screen_out.share;
    f.eye_w = S.eye[0].w;
    f.eye_h = S.eye[0].h;
    f.bb_w = S.bb_w;
    f.bb_h = S.bb_h;
    f.ref_yaw = S.ref_yaw;
    f.ref_pos = S.ref_pos;
    {   // pannelli che girano 1:1 con la testa (solo imbardata) e ne seguono la posizione
        float hy = yaw_of(S.views[0].q);
        Vec3 hp{(S.views[0].p.x + S.views[1].p.x) / 2, (S.views[0].p.y + S.views[1].p.y) / 2, (S.views[0].p.z + S.views[1].p.z) / 2};
        f.hud_yaw = cfg().vr_hud_follow ? hy : S.ref_yaw;
        f.hud_pos = cfg().vr_hud_follow ? hp : S.ref_pos;
        // schermo: con screen_follow = 2 si fissa davanti alla testa quando compare (o dopo un ricentro)
        if (!f.is3d && (!S.screen_shown || S.screen_latch)) {
            S.screen_yaw = hy;
            S.screen_pos = hp;
            logf("vr: schermo virtuale davanti alla testa (imbardata %.1f gradi)", hy * 57.29578f);
        }
        if (S.screen_shown == f.is3d) {
            static int n = 0;
            if (n++ < 200) logf("vr: fotogramma %s (%d draw 3D)", f.is3d ? "3D" : "sullo schermo virtuale", S.draws3d);
        }
        S.screen_shown = !f.is3d;
        S.screen_latch = false;
        int sf = cfg().vr_screen_follow;
        f.screen_yaw = sf == 1 ? hy : sf == 2 ? S.screen_yaw : S.ref_yaw;
        f.screen_pos = sf == 1 ? hp : sf == 2 ? S.screen_pos : S.ref_pos;
        S.cur_screen_yaw = f.screen_yaw;
        S.cur_screen_pos = f.screen_pos;
    }
    if (!S.dump_prefix.empty()) {
        save_target(dev, S.eye[0], S.dump_prefix + "_eyeL.bmp");
        save_target(dev, S.eye[1], S.dump_prefix + "_eyeR.bmp");
        save_target(dev, S.hud_out, S.dump_prefix + "_hud.bmp");
        if (S.xv_n >= 1) save_target(dev, S.xv[0], S.dump_prefix + "_extra.bmp");
        if (S.xv_n >= 2) save_target(dev, S.xv[1], S.dump_prefix + "_extra2.bmp");
        if (!f.is3d) save_target(dev, S.screen_out, S.dump_prefix + "_screen.bmp");
        logf("vr: salvate le immagini %s_* (3D=%d, %d draw 3D, %d di sfondo)", S.dump_prefix.c_str(), f.is3d, S.draws3d, S.bg_draws);
        logf("vr: pannelli: HUD a imbardata %.1f gradi, schermo a %.1f gradi (ricentro %.1f)", f.hud_yaw * 57.29578f,
             f.screen_yaw * 57.29578f, f.ref_yaw * 57.29578f);
        S.dump_prefix.clear();
    }
    S.backend->end_frame(f);
}

} // namespace pcvr::stereo

namespace pcvr::stereo { void end_lazy(IDirect3DDevice9* dev) { lazy_restore(dev); } }
// QindieGL (glReadPixels, glCopyTexSubImage): legge il render target corrente, deve essere quello vero del gioco
extern "C" void pcvr_end_lazy_rt() { pcvr::stereo::end_lazy(pcvr::stereo::S.dev); }
