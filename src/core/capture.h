// capframe: registra un fotogramma intero (ogni draw con il suo stato, vertici, texture, screenshot)
// in <capture_dir>\frame_<N>\ per analizzarlo con tools\capview.py.
#pragma once
#include <d3d9.h>
#include <string>

namespace pcvr::capture {

enum class DrawKind { Prim, Indexed, PrimUP, IndexedUP };

struct DrawCall {
    DrawKind kind = DrawKind::Prim;
    D3DPRIMITIVETYPE type = D3DPT_TRIANGLELIST;
    UINT prim_count = 0;
    INT base_vertex = 0;       // DrawIndexedPrimitive
    UINT start_vertex = 0;     // DrawPrimitive
    UINT min_index = 0;        // indicizzati
    UINT num_vertices = 0;     // indicizzati
    UINT start_index = 0;      // DrawIndexedPrimitive
    const void* up_vertices = nullptr;
    UINT up_stride = 0;
    const void* up_indices = nullptr;
    D3DFORMAT up_index_fmt = D3DFMT_INDEX16;
};

void request(bool steps);                 // cattura il prossimo fotogramma
bool active();
std::string dir();                        // cartella della cattura in corso
void on_present(IDirect3DDevice9* dev);   // prima del Present vero: chiude la cattura in corso
void after_present(IDirect3DDevice9* dev);// dopo il Present: apre la cattura richiesta
void on_draw(IDirect3DDevice9* dev, const DrawCall& dc);
void after_draw(IDirect3DDevice9* dev);
void on_clear(IDirect3DDevice9* dev, DWORD count, const D3DRECT* rects, DWORD flags, D3DCOLOR color, float z, DWORD stencil);
void on_reset();                          // un Reset annulla la cattura in corso

UINT vertex_count(D3DPRIMITIVETYPE t, UINT prims);

} // namespace pcvr::capture
