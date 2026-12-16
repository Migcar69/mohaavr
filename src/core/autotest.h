// Prove automatiche senza visore: script di input a fotogrammi e screenshot periodici.
//
// Script di input ([test] input_file = input.txt, accanto alla dll), una riga per pressione:
//     <fotogramma> <tasto> [fotogrammi tenuto premuto, predefinito 6]
//     # commento
//     <fotogramma> CLICK [x y]    clic sinistro nel punto x,y del backbuffer o, senza x y, dove sta il
//                                 cursore (giochi con mouse DirectInput relativo: usare MOVE)  RCLICK = destro
//     <fotogramma> MOUSE x y      sposta il cursore li'      <fotogramma> MOVE dx dy   movimento relativo
//     WAIT draws N [F]            aspetta F fotogrammi di fila (predef. 30) con almeno N draw; poi i
//                                 numeri dello script ripartono da 0 (i caricamenti non spostano i tempi)
//     <fotogramma> CAPTURE        cattura il fotogramma (CAPTURESTEPS = passo passo)
//     <fotogramma> EXIT           chiude il gioco
//     <fotogramma> HEAD yaw pitch [x y z]   testa finta del backend preview (gradi, metri): prove della VR
//                                 in piu' direzioni nello stesso avvio
//   tasti: ESC, RETURN/ENTER, SPACE, UP, DOWN, LEFT, RIGHT, TAB, F1..F12, A..Z, 0..9, 0x.. (codice VK)
//   I tasti vanno al gioco con SendInput (codici di scansione: li legge anche DirectInput) SOLO se la
//   finestra in primo piano e' del gioco: altrimenti la pressione viene saltata e scritta nel log.
//
// Screenshot periodici: [test] screenshot_every = N  ->  pcvr_shots\<fotogramma>.bmp
#pragma once
#include <d3d9.h>

namespace pcvr::autotest {
void load();                               // legge lo script (dopo load_config)
void on_frame(IDirect3DDevice9* dev, HWND window, unsigned draws_last_frame);  // dopo ogni Present
void before_present(IDirect3DDevice9* dev);   // screenshot periodici (prima del Present: backbuffer valido)
bool screenshot(IDirect3DDevice9* dev, const char* path);
}
