#include "postfx.h"
#include "d3d9_hooks.h"
#include "config.h"
#include "log.h"
#include <d3dcompiler.h>
#include <cstring>

namespace pcvr::postfx {

namespace {

WORD g_ramp[3][256];
bool g_has_ramp = false, g_ramp_identity = true, g_ramp_dirty = false;
IDirect3DTexture9* g_lut = nullptr;
IDirect3DPixelShader9* g_ps = nullptr;
IDirect3DStateBlock9* g_sb = nullptr;
IDirect3DTexture9* g_tmp = nullptr;   // copia del backbuffer (finestra)
int g_tmp_w = 0, g_tmp_h = 0;
bool g_failed = false;
IDirect3DDevice9* g_dev = nullptr;

const char* PS_HLSL = R"(
sampler2D S : register(s0);
sampler2D L : register(s1);
float4 A : register(c0);   // x rampa del gioco, y 1/gamma, z guadagno, w nero alzato
float4 B : register(c1);   // x vignettatura, y raggio libero, z, w centro ottico (0..1)
float4 C : register(c2);   // x alpha della sorgente, y alpha invertita
float4 main(float2 uv : TEXCOORD0, float2 q : TEXCOORD1) : COLOR {
    float4 c = tex2D(S, uv);
    float3 r = saturate(c.rgb);
    if (A.x > 0.5) {
        float3 t = r * (255.0 / 256.0) + 0.5 / 256.0;
        r = float3(tex2D(L, float2(t.r, 0.5)).r, tex2D(L, float2(t.g, 0.5)).g, tex2D(L, float2(t.b, 0.5)).b);
    }
    r = pow(max(r, 0.00001), A.y) * A.z;
    r = A.w + r * (1 - A.w);
    if (B.x > 0) {
        float2 d = (q - B.zw) * 2;
        float v = saturate((length(d) - B.y) / max(1.0 - B.y, 0.001));
        r *= 1 - B.x * v * v * (3 - 2 * v);
    }
    float a = C.y > 0.5 ? 1 - c.a : c.a;
    return float4(r, C.x > 0.5 ? a : 1);
}
)";

bool ensure(IDirect3DDevice9* dev) {
    if (g_failed) return false;
    if (g_dev != dev) {  // device nuovo (non dovrebbe succedere): si ricomincia
        on_reset();
        if (g_ps) { g_ps->Release(); g_ps = nullptr; }
        g_dev = dev;
    }
    if (!g_ps) {
        HMODULE dc = LoadLibraryA("d3dcompiler_47.dll");
        auto compile = dc ? (pD3DCompile)GetProcAddress(dc, "D3DCompile") : nullptr;
        if (!compile) { logf("postfx: d3dcompiler_47.dll non trovata: niente gamma"); g_failed = true; return false; }
        ID3DBlob *code = nullptr, *err = nullptr;
        if (FAILED(compile(PS_HLSL, strlen(PS_HLSL), "postfx", nullptr, nullptr, "main", "ps_2_0", 0, 0, &code, &err))) {
            logf("postfx: shader non compilato: %s", err ? (const char*)err->GetBufferPointer() : "?");
            if (err) err->Release();
            g_failed = true;
            return false;
        }
        if (err) err->Release();
        HRESULT hr = dev->CreatePixelShader((const DWORD*)code->GetBufferPointer(), &g_ps);
        code->Release();
        if (FAILED(hr)) { logf("postfx: CreatePixelShader 0x%08X", (unsigned)hr); g_failed = true; return false; }
    }
    if (!g_sb && FAILED(dev->CreateStateBlock(D3DSBT_ALL, &g_sb))) { g_sb = nullptr; return false; }
    if (!g_lut) {
        if (FAILED(dev->CreateTexture(256, 1, 1, D3DUSAGE_DYNAMIC, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &g_lut, nullptr))) {
            logf("postfx: texture della rampa non creata");
            g_failed = true;
            return false;
        }
        g_ramp_dirty = true;
    }
    if (g_ramp_dirty) {
        D3DLOCKED_RECT lr;
        if (SUCCEEDED(g_lut->LockRect(0, &lr, nullptr, D3DLOCK_DISCARD))) {
            DWORD* px = (DWORD*)lr.pBits;
            for (int i = 0; i < 256; i++) {
                DWORD r = g_has_ramp ? g_ramp[0][i] >> 8 : i, g = g_has_ramp ? g_ramp[1][i] >> 8 : i, b = g_has_ramp ? g_ramp[2][i] >> 8 : i;
                px[i] = 0xFF000000u | (r << 16) | (g << 8) | b;
            }
            g_lut->UnlockRect(0);
            g_ramp_dirty = false;
        }
    }
    return true;
}

} // namespace

void set_game_ramp(const WORD ramp[3][256]) {
    bool changed = memcmp(g_ramp, ramp, sizeof(g_ramp)) != 0 || !g_has_ramp;
    memcpy(g_ramp, ramp, sizeof(g_ramp));
    g_has_ramp = true;
    if (!changed) return;
    g_ramp_dirty = true;
    g_ramp_identity = true;
    for (int c = 0; c < 3; c++)
        for (int i = 0; i < 256; i++)
            if (abs((int)(ramp[c][i] >> 8) - i) > 1) g_ramp_identity = false;
    logf("postfx: rampa di gamma del gioco: R 0/64/128/192/255 -> %u/%u/%u/%u/%u%s", ramp[0][0] >> 8, ramp[0][64] >> 8,
         ramp[0][128] >> 8, ramp[0][192] >> 8, ramp[0][255] >> 8, g_ramp_identity ? " (identita')" : "");
}

bool has_game_ramp() { return g_has_ramp && !g_ramp_identity; }

void on_reset() {
    if (g_sb) { g_sb->Release(); g_sb = nullptr; }
    if (g_lut) { g_lut->Release(); g_lut = nullptr; }
    if (g_tmp) { g_tmp->Release(); g_tmp = nullptr; }
    g_tmp_w = g_tmp_h = 0;
}

bool apply(IDirect3DDevice9* dev, IDirect3DTexture9* src, const RECT* sr, IDirect3DSurface9* dst, const RECT* dr, const Params& p) {
    if (!ensure(dev)) return false;
    D3DSURFACE_DESC sd, dd;
    src->GetLevelDesc(0, &sd);
    dst->GetDesc(&dd);
    RECT s = sr ? *sr : RECT{0, 0, (LONG)sd.Width, (LONG)sd.Height};
    RECT d = dr ? *dr : RECT{0, 0, (LONG)dd.Width, (LONG)dd.Height};

    g_sb->Capture();
    IDirect3DSurface9 *old_rt = nullptr, *old_ds = nullptr;
    dev->GetRenderTarget(0, &old_rt);
    dev->GetDepthStencilSurface(&old_ds);
    D3DVIEWPORT9 old_vp;
    dev->GetViewport(&old_vp);

    dev->SetRenderTarget(0, dst);
    dev->SetDepthStencilSurface(nullptr);
    D3DVIEWPORT9 vp = {(DWORD)d.left, (DWORD)d.top, (DWORD)(d.right - d.left), (DWORD)(d.bottom - d.top), 0, 1};
    dev->SetViewport(&vp);
    dev->SetVertexShader(nullptr);
    dev->SetPixelShader(g_ps);
    dev->SetFVF(D3DFVF_XYZRHW | D3DFVF_TEX2);
    dev->SetRenderState(D3DRS_ZENABLE, FALSE);
    dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
    dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    dev->SetRenderState(D3DRS_FOGENABLE, FALSE);
    dev->SetRenderState(D3DRS_STENCILENABLE, FALSE);
    dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
    dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
    dev->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
    dev->SetRenderState(D3DRS_FILLMODE, D3DFILL_SOLID);
    dev->SetTexture(0, src);
    dev->SetTexture(1, g_lut);
    for (int i = 0; i < 2; i++) {
        dev->SetSamplerState(i, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
        dev->SetSamplerState(i, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
        dev->SetSamplerState(i, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
        dev->SetSamplerState(i, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
        dev->SetSamplerState(i, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
        dev->SetSamplerState(i, D3DSAMP_SRGBTEXTURE, FALSE);
        // coordinate di texture del quad come sono: il gioco puo' lasciare una matrice di texture o una generazione
        // automatica (Vietcong, menu principale: lo schermo virtuale diventava un solo colore)
        dev->SetTextureStageState(i, D3DTSS_TEXCOORDINDEX, i);
        dev->SetTextureStageState(i, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
    }
    float c[12] = {(p.game_ramp && has_game_ramp()) ? 1.0f : 0.0f, 1.0f / (p.gamma > 0.05f ? p.gamma : 0.05f), p.gain, p.lift,
                   p.vignette, p.vig_radius, p.cx, p.cy,
                   p.keep_alpha ? 1.0f : 0.0f, p.invert_alpha ? 1.0f : 0.0f, 0, 0};
    dev->SetPixelShaderConstantF(0, c, 3);
    float w = (float)(d.right - d.left), h = (float)(d.bottom - d.top);
    float u0 = (float)s.left / sd.Width, v0 = (float)s.top / sd.Height, u1 = (float)s.right / sd.Width, v1 = (float)s.bottom / sd.Height;
    float x0 = d.left - 0.5f, y0 = d.top - 0.5f, x1 = x0 + w, y1 = y0 + h;
    float quad[4][8] = {{x0, y0, 0, 1, u0, v0, 0, 0}, {x1, y0, 0, 1, u1, v0, 1, 0}, {x0, y1, 0, 1, u0, v1, 0, 1}, {x1, y1, 0, 1, u1, v1, 1, 1}};
    raw_draw_up(dev, D3DPT_TRIANGLESTRIP, 2, quad, sizeof(quad[0]));
    dev->SetTexture(0, nullptr);
    dev->SetTexture(1, nullptr);

    g_sb->Apply();
    dev->SetRenderTarget(0, old_rt);
    dev->SetDepthStencilSurface(old_ds);
    dev->SetViewport(&old_vp);
    if (old_rt) old_rt->Release();
    if (old_ds) old_ds->Release();
    return true;
}

void apply_window(IDirect3DDevice9* dev) {
    if (!cfg().game_gamma || !has_game_ramp()) return;
    IDirect3DSurface9* bb = nullptr;
    if (FAILED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb))) return;
    D3DSURFACE_DESC d;
    bb->GetDesc(&d);
    if (!g_tmp || g_tmp_w != (int)d.Width || g_tmp_h != (int)d.Height) {
        if (g_tmp) g_tmp->Release();
        g_tmp = nullptr;
        if (FAILED(dev->CreateTexture(d.Width, d.Height, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &g_tmp, nullptr))) {
            bb->Release();
            return;
        }
        g_tmp_w = d.Width; g_tmp_h = d.Height;
    }
    IDirect3DSurface9* t = nullptr;
    g_tmp->GetSurfaceLevel(0, &t);
    if (SUCCEEDED(dev->StretchRect(bb, nullptr, t, nullptr, D3DTEXF_NONE))) {
        Params p;
        p.gamma = cfg().window_gamma;
        apply(dev, g_tmp, nullptr, bb, nullptr, p);
    }
    t->Release();
    bb->Release();
}

} // namespace pcvr::postfx
