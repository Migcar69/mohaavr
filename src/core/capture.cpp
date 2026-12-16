#include "capture.h"
#include "config.h"
#include "imagefile.h"
#include "log.h"
#include <windows.h>
#include <cstdio>
#include <string>
#include <vector>
#include <set>
#include <map>

namespace pcvr::capture {

namespace {

struct State {
    bool pending = false, pending_steps = false;
    bool active = false, steps = false;
    unsigned frame = 0;
    std::string dir;
    FILE* json = nullptr;
    FILE* geom = nullptr;
    long geom_size = 0;
    int draw_index = 0, event_count = 0, step_count = 0;
    std::set<void*> textures_done;
    std::string textures_json;   // elenco delle texture, scritto alla fine
    IDirect3DSurface9* tmp_rt = nullptr;    // copia non multicampionata del backbuffer
    IDirect3DSurface9* tmp_sys = nullptr;   // copia in memoria di sistema
    DWORD t0 = 0;
} S;

std::string hex(const void* p) {
    char b[16];
    snprintf(b, sizeof(b), "0x%08X", (unsigned)(uintptr_t)p);
    return b;
}

void release_tmp() {
    if (S.tmp_rt) { S.tmp_rt->Release(); S.tmp_rt = nullptr; }
    if (S.tmp_sys) { S.tmp_sys->Release(); S.tmp_sys = nullptr; }
}

void close_files() {
    if (S.json) { fclose(S.json); S.json = nullptr; }
    if (S.geom) { fclose(S.geom); S.geom = nullptr; }
    release_tmp();
    S.active = false;
}

// Aggiunge un blocco binario a geometry.bin e ne ritorna la posizione.
long geom_write(const void* p, size_t n) {
    long off = S.geom_size;
    fwrite(p, 1, n, S.geom);
    S.geom_size += (long)n;
    return off;
}

void event_begin() {
    fputs(S.event_count++ ? ",\n  " : "\n  ", S.json);
}

void write_matrix(const char* name, const D3DMATRIX& m) {
    fprintf(S.json, ",\"%s\":[", name);
    for (int i = 0; i < 16; i++) fprintf(S.json, i ? ",%.9g" : "%.9g", (&m._11)[i]);
    fputc(']', S.json);
}

// Legge il contenuto di una superficie (render target, backbuffer o texture) in BGRA.
bool read_surface(IDirect3DDevice9* dev, IDirect3DSurface9* src, std::vector<uint32_t>& px, int& w, int& h, bool cache) {
    D3DSURFACE_DESC d;
    if (FAILED(src->GetDesc(&d))) return false;
    if (d.Pool == D3DPOOL_SYSTEMMEM || d.Pool == D3DPOOL_MANAGED || (d.Usage & D3DUSAGE_DYNAMIC)) return surface_to_bgra(src, px, w, h);
    if (!(d.Usage & D3DUSAGE_RENDERTARGET)) return false;

    IDirect3DSurface9* rt = src;
    IDirect3DSurface9* tmp_rt = cache ? S.tmp_rt : nullptr;
    IDirect3DSurface9* sys = cache ? S.tmp_sys : nullptr;
    if (d.MultiSampleType != D3DMULTISAMPLE_NONE) {
        if (!tmp_rt && FAILED(dev->CreateRenderTarget(d.Width, d.Height, d.Format, D3DMULTISAMPLE_NONE, 0, FALSE, &tmp_rt, nullptr)))
            return false;
        if (FAILED(dev->StretchRect(src, nullptr, tmp_rt, nullptr, D3DTEXF_NONE))) { if (!cache) tmp_rt->Release(); return false; }
        rt = tmp_rt;
    }
    if (!sys && FAILED(dev->CreateOffscreenPlainSurface(d.Width, d.Height, d.Format, D3DPOOL_SYSTEMMEM, &sys, nullptr))) {
        if (tmp_rt && !cache) tmp_rt->Release();
        return false;
    }
    bool ok = SUCCEEDED(dev->GetRenderTargetData(rt, sys)) && surface_to_bgra(sys, px, w, h);
    if (cache) { S.tmp_rt = tmp_rt; S.tmp_sys = sys; }
    else { sys->Release(); if (tmp_rt) tmp_rt->Release(); }
    return ok;
}

bool screenshot(IDirect3DDevice9* dev, const std::string& path, int scale) {
    IDirect3DSurface9* bb = nullptr;
    if (FAILED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb))) return false;
    std::vector<uint32_t> px;
    int w = 0, h = 0;
    bool ok = read_surface(dev, bb, px, w, h, true);
    bb->Release();
    if (ok) {
        for (auto& p : px) p |= 0xFF000000u;  // l'alfa del backbuffer non conta
        ok = write_bmp(path, px.data(), w, h, scale);
    }
    return ok;
}

// Salva la texture (livello 0) la prima volta che compare nel fotogramma.
void dump_texture(IDirect3DDevice9* dev, IDirect3DBaseTexture9* bt) {
    if (S.textures_done.count(bt)) return;
    S.textures_done.insert(bt);
    std::string id = hex(bt);
    char entry[512];
    D3DRESOURCETYPE type = bt->GetType();
    if (type != D3DRTYPE_TEXTURE) {
        snprintf(entry, sizeof(entry), "\"%s\":{\"type\":%d,\"note\":\"non 2D (cube/volume): non salvata\"}", id.c_str(), (int)type);
    } else {
        auto* t = static_cast<IDirect3DTexture9*>(bt);
        D3DSURFACE_DESC d = {};
        t->GetLevelDesc(0, &d);
        std::string file, note;
        if (cfg().capture_textures) {
            if (is_dxt(d.Format) && (d.Pool == D3DPOOL_MANAGED || d.Pool == D3DPOOL_SYSTEMMEM || (d.Usage & D3DUSAGE_DYNAMIC))) {
                D3DLOCKED_RECT lr;
                if (SUCCEEDED(t->LockRect(0, &lr, nullptr, D3DLOCK_READONLY))) {
                    file = "textures/" + id + ".dds";
                    write_dds_dxt(S.dir + "\\" + file, d.Format, (int)d.Width, (int)d.Height, (const uint8_t*)lr.pBits, lr.Pitch);
                    t->UnlockRect(0);
                } else note = "lock fallito";
            } else {
                IDirect3DSurface9* s = nullptr;
                std::vector<uint32_t> px;
                int w = 0, h = 0;
                if (SUCCEEDED(t->GetSurfaceLevel(0, &s))) {
                    if (read_surface(dev, s, px, w, h, false)) {
                        file = "textures/" + id + ".bmp";
                        write_bmp(S.dir + "\\" + file, px.data(), w, h);
                    } else note = d.Pool == D3DPOOL_DEFAULT ? "pool DEFAULT non leggibile" : "formato non gestito";
                    s->Release();
                }
            }
        }
        snprintf(entry, sizeof(entry),
                 "\"%s\":{\"w\":%u,\"h\":%u,\"levels\":%u,\"format\":\"%s\",\"pool\":%d,\"usage\":%u,\"file\":\"%s\",\"note\":\"%s\"}",
                 id.c_str(), d.Width, d.Height, t->GetLevelCount(), format_name(d.Format), (int)d.Pool, (unsigned)d.Usage,
                 file.c_str(), note.c_str());
    }
    if (!S.textures_json.empty()) S.textures_json += ",\n  ";
    S.textures_json += entry;
}

// copia da memoria che potrebbe non essere leggibile (buffer bloccati del driver): false se la lettura fallisce
bool safe_copy(void* dst, const void* src, size_t n) {
    __try {
        memcpy(dst, src, n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void write_geometry(IDirect3DDevice9* dev, const DrawCall& dc) {
    UINT vcount = vertex_count(dc.type, dc.prim_count);
    const bool indexed = dc.kind == DrawKind::Indexed || dc.kind == DrawKind::IndexedUP;
    std::string err;

    // --- vertici (stream 0)
    UINT stride = 0, first = 0, count = 0;
    std::vector<uint8_t> vdata;
    if (dc.kind == DrawKind::PrimUP || dc.kind == DrawKind::IndexedUP) {
        stride = dc.up_stride;
        first = indexed ? dc.min_index : 0;
        count = indexed ? dc.num_vertices : vcount;
        const uint8_t* p = (const uint8_t*)dc.up_vertices + (size_t)first * stride;
        vdata.assign(p, p + (size_t)count * stride);
    } else {
        IDirect3DVertexBuffer9* vb = nullptr;
        UINT off = 0;
        dev->GetStreamSource(0, &vb, &off, &stride);
        if (!vb) err = "nessun vertex buffer sullo stream 0";
        else {
            if (indexed) { first = (UINT)(dc.base_vertex + (INT)dc.min_index); count = dc.num_vertices; }
            else { first = dc.start_vertex; count = vcount; }
            D3DVERTEXBUFFER_DESC vd;
            vb->GetDesc(&vd);
            UINT start = off + first * stride, size = count * stride;
            if (start + size > vd.Size) { err = "intervallo fuori dal vertex buffer"; size = start < vd.Size ? vd.Size - start : 0; }
            void* p = nullptr;
            if (size && SUCCEEDED(vb->Lock(start, size, &p, D3DLOCK_READONLY))) {
                // buffer DYNAMIC/WRITEONLY (D3D9Ex): il driver puo' dare un puntatore che non si legge tutto
                // (MOHAA con QindieGL: crash qui). Copia protetta: se fallisce niente vertici per questo draw.
                vdata.resize(size);
                if (!safe_copy(vdata.data(), p, size)) { vdata.clear(); err = "vertex buffer non leggibile (solo scrittura)"; }
                vb->Unlock();
            } else if (size) err = "lock del vertex buffer fallito";
            vb->Release();
        }
    }
    long voff = vdata.empty() ? -1 : geom_write(vdata.data(), vdata.size());
    fprintf(S.json, ",\"stride\":%u,\"first_vertex\":%u,\"vcount\":%u,\"voff\":%ld", stride, first, (UINT)(stride ? vdata.size() / stride : 0), voff);

    // --- indici
    if (indexed) {
        UINT icount = vcount, isize = 2;
        std::vector<uint8_t> idata;
        if (dc.kind == DrawKind::IndexedUP) {
            isize = dc.up_index_fmt == D3DFMT_INDEX32 ? 4 : 2;
            const uint8_t* p = (const uint8_t*)dc.up_indices;
            idata.assign(p, p + (size_t)icount * isize);
        } else {
            IDirect3DIndexBuffer9* ib = nullptr;
            dev->GetIndices(&ib);
            if (!ib) err = "nessun index buffer";
            else {
                D3DINDEXBUFFER_DESC id;
                ib->GetDesc(&id);
                isize = id.Format == D3DFMT_INDEX32 ? 4 : 2;
                UINT start = dc.start_index * isize, size = icount * isize;
                void* p = nullptr;
                if (start + size <= id.Size && SUCCEEDED(ib->Lock(start, size, &p, D3DLOCK_READONLY))) {
                    idata.resize(size);
                    if (!safe_copy(idata.data(), p, size)) { idata.clear(); err = "index buffer non leggibile (solo scrittura)"; }
                    ib->Unlock();
                } else err = "lock dell'index buffer fallito";
                ib->Release();
            }
        }
        long ioff = idata.empty() ? -1 : geom_write(idata.data(), idata.size());
        // gli indici sono relativi a base_vertex; vertice dell'indice i = (base_vertex + i) - first_vertex
        fprintf(S.json, ",\"isize\":%u,\"icount\":%u,\"ioff\":%ld", isize, (UINT)(idata.size() / isize), ioff);
    }
    if (!err.empty()) fprintf(S.json, ",\"geom_error\":\"%s\"", err.c_str());
}

} // namespace

UINT vertex_count(D3DPRIMITIVETYPE t, UINT n) {
    switch (t) {
    case D3DPT_POINTLIST: return n;
    case D3DPT_LINELIST: return n * 2;
    case D3DPT_LINESTRIP: return n + 1;
    case D3DPT_TRIANGLELIST: return n * 3;
    case D3DPT_TRIANGLESTRIP:
    case D3DPT_TRIANGLEFAN: return n + 2;
    default: return 0;
    }
}

void request(bool steps) {
    if (S.active || S.pending) return;
    S.pending = true;
    S.pending_steps = steps;
}

bool active() { return S.active; }
std::string dir() { return S.dir; }

void after_present(IDirect3DDevice9* dev) {
    if (!S.pending) return;
    S.pending = false;
    const Config& c = cfg();
    S.frame = g_frame;
    char name[64];
    snprintf(name, sizeof(name), "frame_%06u", S.frame);
    CreateDirectoryA(c.capture_dir.c_str(), nullptr);
    S.dir = c.capture_dir + "\\" + name;
    CreateDirectoryA(S.dir.c_str(), nullptr);
    CreateDirectoryA((S.dir + "\\textures").c_str(), nullptr);
    S.steps = S.pending_steps;
    if (S.steps) CreateDirectoryA((S.dir + "\\steps").c_str(), nullptr);
    S.json = fopen((S.dir + "\\frame.json").c_str(), "w");
    S.geom = fopen((S.dir + "\\geometry.bin").c_str(), "wb");
    if (!S.json || !S.geom) {
        logf("capframe: impossibile creare %s", S.dir.c_str());
        close_files();
        return;
    }
    S.geom_size = 0;
    S.draw_index = S.event_count = S.step_count = 0;
    S.textures_done.clear();
    S.textures_json.clear();
    S.t0 = GetTickCount();

    D3DSURFACE_DESC bd = {};
    IDirect3DSurface9* bb = nullptr;
    if (SUCCEEDED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb))) { bb->GetDesc(&bd); bb->Release(); }
    fprintf(S.json, "{\"tool\":\"pcvrmodtool capframe\",\"version\":1,\"frame\":%u,\"steps\":%s,\"steps_scale\":%d,\n"
                    "\"backbuffer\":{\"w\":%u,\"h\":%u,\"format\":\"%s\",\"multisample\":%d,\"id\":\"%s\"},\n\"events\":[",
            S.frame, S.steps ? "true" : "false", c.capture_steps_scale, bd.Width, bd.Height, format_name(bd.Format),
            (int)bd.MultiSampleType, hex(bb).c_str());
    S.active = true;
    logf("capframe: cattura del fotogramma %u in %s%s", S.frame, S.dir.c_str(), S.steps ? " (passo passo)" : "");
}

void on_present(IDirect3DDevice9* dev) {
    if (!S.active) return;
    screenshot(dev, S.dir + "\\final.bmp", 1);
    fprintf(S.json, "\n],\n\"draws\":%d,\n\"textures\":{\n  %s\n}}\n", S.draw_index, S.textures_json.c_str());
    logf("capframe: fotogramma %u salvato: %d draw, %d texture, %ld byte di geometria, %d passi, %u ms",
         S.frame, S.draw_index, (int)S.textures_done.size(), S.geom_size, S.step_count, GetTickCount() - S.t0);
    close_files();
}

void on_reset() {
    if (S.active) {
        logf("capframe: Reset del device durante la cattura: cattura annullata (%s incompleta)", S.dir.c_str());
        close_files();
    }
    release_tmp();
}

void on_clear(IDirect3DDevice9* dev, DWORD count, const D3DRECT* rects, DWORD flags, D3DCOLOR color, float z, DWORD stencil) {
    if (!S.active) return;
    IDirect3DSurface9* rt = nullptr;
    dev->GetRenderTarget(0, &rt);
    event_begin();
    fprintf(S.json, "{\"ev\":\"clear\",\"before_draw\":%d,\"flags\":%u,\"color\":\"0x%08X\",\"z\":%g,\"stencil\":%u,\"rects\":%u,\"rt\":\"%s\"}",
            S.draw_index, (unsigned)flags, (unsigned)color, z, (unsigned)stencil, (unsigned)count, hex(rt).c_str());
    if (rt) rt->Release();
}

void on_draw(IDirect3DDevice9* dev, const DrawCall& dc) {
    if (!S.active) return;
    static const char* kinds[] = {"DrawPrimitive", "DrawIndexedPrimitive", "DrawPrimitiveUP", "DrawIndexedPrimitiveUP"};
    static const char* prims[] = {"?", "points", "lines", "linestrip", "triangles", "tristrip", "trifan"};
    event_begin();
    fprintf(S.json, "{\"ev\":\"draw\",\"i\":%d,\"call\":\"%s\",\"prim\":\"%s\",\"prims\":%u,\"base_vertex\":%d,\"start_vertex\":%u,"
                    "\"min_index\":%u,\"num_vertices\":%u,\"start_index\":%u",
            S.draw_index, kinds[(int)dc.kind], (dc.type >= 1 && dc.type <= 6) ? prims[dc.type] : "?", dc.prim_count,
            dc.base_vertex, dc.start_vertex, dc.min_index, dc.num_vertices, dc.start_index);

    // formato dei vertici
    DWORD fvf = 0;
    dev->GetFVF(&fvf);
    fprintf(S.json, ",\"fvf\":\"0x%X\"", (unsigned)fvf);
    IDirect3DVertexDeclaration9* decl = nullptr;
    dev->GetVertexDeclaration(&decl);
    if (decl) {
        D3DVERTEXELEMENT9 el[MAXD3DDECLLENGTH + 1];
        UINT n = MAXD3DDECLLENGTH + 1;
        if (SUCCEEDED(decl->GetDeclaration(el, &n))) {
            fputs(",\"decl\":[", S.json);
            for (UINT i = 0; i + 1 < n; i++)  // l'ultimo e' D3DDECL_END
                fprintf(S.json, "%s[%u,%u,%u,%u,%u]", i ? "," : "", el[i].Stream, el[i].Offset, el[i].Type, el[i].Usage, el[i].UsageIndex);
            fputc(']', S.json);
        }
        decl->Release();
    }
    IDirect3DVertexShader9* vs = nullptr;
    IDirect3DPixelShader9* ps = nullptr;
    dev->GetVertexShader(&vs);
    dev->GetPixelShader(&ps);
    fprintf(S.json, ",\"vs\":\"%s\",\"ps\":\"%s\"", vs ? hex(vs).c_str() : "", ps ? hex(ps).c_str() : "");
    if (vs) {
        // costanti del vertex shader (le prime 96, quelle di vs_1_1): li' dentro ci sono le matrici
        float c[96 * 4];
        if (SUCCEEDED(dev->GetVertexShaderConstantF(0, c, 96)))
            fprintf(S.json, ",\"vsc_off\":%ld", geom_write(c, sizeof(c)));
        vs->Release();
    }
    if (ps) ps->Release();

    // trasformazioni e viewport
    D3DMATRIX m;
    if (SUCCEEDED(dev->GetTransform(D3DTS_WORLD, &m))) write_matrix("world", m);
    if (SUCCEEDED(dev->GetTransform(D3DTS_VIEW, &m))) write_matrix("view", m);
    if (SUCCEEDED(dev->GetTransform(D3DTS_PROJECTION, &m))) write_matrix("proj", m);
    D3DVIEWPORT9 vp = {};
    dev->GetViewport(&vp);
    fprintf(S.json, ",\"viewport\":[%u,%u,%u,%u,%g,%g]", vp.X, vp.Y, vp.Width, vp.Height, vp.MinZ, vp.MaxZ);

    // render target
    IDirect3DSurface9* rt = nullptr;
    dev->GetRenderTarget(0, &rt);
    if (rt) {
        D3DSURFACE_DESC d;
        rt->GetDesc(&d);
        fprintf(S.json, ",\"rt\":{\"id\":\"%s\",\"w\":%u,\"h\":%u,\"format\":\"%s\"}", hex(rt).c_str(), d.Width, d.Height, format_name(d.Format));
        rt->Release();
    }

    // stati di rendering che servono per capire cosa si sta disegnando
    static const struct { D3DRENDERSTATETYPE s; const char* n; } rs[] = {
        {D3DRS_ZENABLE, "zenable"}, {D3DRS_ZWRITEENABLE, "zwrite"}, {D3DRS_ZFUNC, "zfunc"},
        {D3DRS_ALPHABLENDENABLE, "blend"}, {D3DRS_SRCBLEND, "srcblend"}, {D3DRS_DESTBLEND, "destblend"},
        {D3DRS_ALPHATESTENABLE, "alphatest"}, {D3DRS_ALPHAREF, "alpharef"}, {D3DRS_CULLMODE, "cull"},
        {D3DRS_LIGHTING, "lighting"}, {D3DRS_FOGENABLE, "fog"}, {D3DRS_FOGCOLOR, "fogcolor"},
        {D3DRS_FOGVERTEXMODE, "fogvmode"}, {D3DRS_FOGTABLEMODE, "fogtmode"}, {D3DRS_FOGSTART, "fogstart"},
        {D3DRS_FOGEND, "fogend"}, {D3DRS_FILLMODE, "fill"}, {D3DRS_DEPTHBIAS, "depthbias"},
        {D3DRS_STENCILENABLE, "stencil"}, {D3DRS_COLORWRITEENABLE, "colorwrite"}, {D3DRS_TEXTUREFACTOR, "tfactor"},
    };
    fputs(",\"rs\":{", S.json);
    for (size_t i = 0; i < sizeof(rs) / sizeof(rs[0]); i++) {
        DWORD v = 0;
        dev->GetRenderState(rs[i].s, &v);
        if (rs[i].s == D3DRS_FOGSTART || rs[i].s == D3DRS_FOGEND)
            fprintf(S.json, "%s\"%s\":%g", i ? "," : "", rs[i].n, *(float*)&v);
        else
            fprintf(S.json, "%s\"%s\":%u", i ? "," : "", rs[i].n, (unsigned)v);
    }
    fputc('}', S.json);
    {   // scissor e piani di taglio (stanza bianca in m2l2a: rettangolo netto negli occhi)
        DWORD sc = 0, cp = 0;
        RECT r{};
        dev->GetRenderState(D3DRS_SCISSORTESTENABLE, &sc);
        dev->GetRenderState(D3DRS_CLIPPLANEENABLE, &cp);
        dev->GetScissorRect(&r);
        fprintf(S.json, ",\"scissor\":[%u,%ld,%ld,%ld,%ld],\"clipplanes\":%u", (unsigned)sc, r.left, r.top, r.right, r.bottom, (unsigned)cp);
    }

    // texture e operazioni degli stadi
    fputs(",\"tex\":[", S.json);
    int last_stage = 0;
    for (int st = 0; st < 4; st++) {
        DWORD op = 0;
        dev->GetTextureStageState(st, D3DTSS_COLOROP, &op);
        if (op == D3DTOP_DISABLE) break;
        IDirect3DBaseTexture9* t = nullptr;
        dev->GetTexture(st, &t);
        DWORD tci = 0, ttf = 0;
        dev->GetTextureStageState(st, D3DTSS_TEXCOORDINDEX, &tci);
        dev->GetTextureStageState(st, D3DTSS_TEXTURETRANSFORMFLAGS, &ttf);
        fprintf(S.json, "%s{\"stage\":%d,\"id\":\"%s\",\"colorop\":%u,\"texcoordindex\":%u,\"ttf\":%u}",
                st ? "," : "", st, t ? hex(t).c_str() : "", (unsigned)op, (unsigned)tci, (unsigned)ttf);
        if (t) { dump_texture(dev, t); t->Release(); }
        last_stage = st;
    }
    (void)last_stage;
    fputc(']', S.json);

    if (cfg().capture_vertices) write_geometry(dev, dc);
    fputc('}', S.json);
}

void after_draw(IDirect3DDevice9* dev) {
    if (!S.active) return;
    int i = S.draw_index++;
    if (!S.steps || S.step_count >= cfg().capture_steps_max) return;
    // screenshot solo se il draw e' andato nel backbuffer
    IDirect3DSurface9* rt = nullptr;
    IDirect3DSurface9* bb = nullptr;
    dev->GetRenderTarget(0, &rt);
    dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb);
    bool to_bb = rt && rt == bb;
    if (rt) rt->Release();
    if (bb) bb->Release();
    if (!to_bb) return;
    char name[64];
    snprintf(name, sizeof(name), "\\steps\\%05d.bmp", i);
    if (screenshot(dev, S.dir + name, cfg().capture_steps_scale)) S.step_count++;
}

} // namespace pcvr::capture
