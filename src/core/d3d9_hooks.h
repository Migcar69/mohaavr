// Aggancio generico di Direct3D 9. Il proxy d3d8 (via d3d8to9) e il futuro proxy d3d9 passano di qui.
#pragma once
#include <d3d9.h>

namespace pcvr {

// Da chiamare una volta all'avvio della DLL (config + log).
void init(void* module_handle);

// Carica la d3d9.dll vera (quella di sistema o cfg().d3d9_dll). nullptr se non riesce.
HMODULE load_real_d3d9();

// Aggancia un IDirect3D9 appena creato: CreateDevice passera' da noi.
IDirect3D9* hook_d3d9(IDirect3D9* d3d);

IDirect3DDevice9* current_device();

// Draw nostri (postfx, sovrapposizioni): chiamano la funzione originale, senza passare da cattura e stereo
HRESULT raw_draw_up(IDirect3DDevice9* dev, D3DPRIMITIVETYPE type, UINT count, const void* data, UINT stride);

// Proxy OpenGL (QindieGL): posizioni dei vertici (x y z, spazio del modello) dell'ultimo riempimento del vertex buffer,
// cioe' del draw in corso; restituisce quanti sono (anche se piu' del massimo copiato, 64) o 0. nullptr negli altri proxy.
extern int (*gl_last_positions)(const float (**xyz)[3]);
// come sopra: coordinate (s t) della prima texture attiva, dopo texgen; 0 se nessuna texture

} // namespace pcvr
