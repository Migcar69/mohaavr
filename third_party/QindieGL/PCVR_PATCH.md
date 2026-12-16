# QindieGL in PCVRMODTOOL

Origine: https://github.com/crystice-softworks/QindieGL, commit `6236e2d` (19/11/2016), licenza **GPLv3**
(`LICENSE`): la `opengl32.dll` che ne esce (con pcvr_core) è GPLv3.

Copiati: `code/`, `LICENSE`, `README.md`, `msvc/opengl32.def` (la def usata è `src/proxy_opengl/opengl32.def`, uguale
più l'export `PCVR_Version`). Non usati: progetto msvc, binari.

Modifiche (cercare `PCVR:` nel codice):
- `d3d_wrapper.hpp`: dichiarazioni delle funzioni di collegamento (`src/proxy_opengl/opengl_entry.cpp`);
- `d3d_wrapper.cpp`: `DllMain` chiama `pcvr_gl_init` (config e log del nucleo); `QindieGL.log` va accanto a `pcvr.log`
  (`[opengl] log = 0` lo spegne) ed è aperto in condivisione (leggibile a gioco aperto);
- `d3d_pixels.cpp`: `glDrawPixels` senza `WINAPI` (bug di QindieGL: cdecl invece di stdcall, stack sbilanciato al
  ritorno; MOHAA andava in crash saltando a 0x80E0). Disegnare i pixel resta non implementato.
- `d3d_global.cpp`: Direct3D 9 da `pcvr_gl_create_d3d9` (d3d9 di sistema, D3D9Ex con la VR, agganciata dal nucleo)
  invece di `LoadLibrary("d3d9.dll")`; `D3DGlobal_GetRegistryValue` legge `pcvr.ini [opengl]` con i valori di
  `QindieGL-setup.reg` come predefiniti (niente registro).

- `d3d_global.cpp` (`wglSwapBuffers`): sempre `IDirect3DDevice9::Present` (senza vsync usava la swap chain, che il
  nucleo non aggancia: nessun fotogramma visto).
- `d3d_global.cpp` (`wglCreateContext`): `pcvr_gl_backbuffer_size` sull'area client (su Windows 10 esce qualche
  pixel più piccola della risoluzione del gioco: viewport con Y negativa, schermo nero; il backbuffer prende la
  risoluzione standard più vicina se mancano al massimo 16 pixel).
- `d3d_global.cpp` (`SetupPresentParams`): `PresentationInterval = IMMEDIATE` (il predefinito aspettava il vsync:
  MOHAA a 30 fps); il ritmo lo danno il visore o `[display] fps_limit`.

- `d3d_array.cpp` (`D3DVABuffer::Lock`): copia delle posizioni (fino a 4096 vertici: anche i modelli delle armi; la funzione ne restituisce al massimo tante) dell'ultimo riempimento del vertex
  buffer, lette dal modulo del gioco con `pcvr_gl_last_positions` (`pcvr::gl_last_positions`, impostato in
  `opengl_entry.cpp`): MOHAA, billboard degli alberi da girare verso la testa.

D3DX e dxerr (DirectX SDK) sostituiti da `src/proxy_opengl/compat/d3dx9.h` e `dxerr9.h`.
