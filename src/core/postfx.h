// Ritocco finale delle immagini (D3D9): rampa di gamma del gioco, gamma/luminosita' nostre, vignettatura.
//  - in finestra la rampa di gamma che il gioco imposta (IDirectDrawGammaControl, IDirect3DDevice9::SetGammaRamp)
//    non ha effetto: la applichiamo noi al backbuffer prima del Present ([display] game_gamma = 1);
//  - in VR occhi, HUD e schermo virtuale passano da qui ([vr] gamma, brightness) e gli occhi possono avere
//    una vignettatura (comfort: il modulo del gioco dice quanto, es. mentre il giocatore si muove).
#pragma once
#include <d3d9.h>
#include <windows.h>

namespace pcvr::postfx {

void set_game_ramp(const WORD ramp[3][256]);   // dal proxy (ddraw SetGammaRamp, d3d9 SetGammaRamp)
bool has_game_ramp();
void on_reset();                               // libera le risorse D3DPOOL_DEFAULT

struct Params {
    bool game_ramp = true;    // applica la rampa del gioco
    float gamma = 1.0f;       // > 1 schiarisce i toni scuri: c' = c^(1/gamma)
    float gain = 1.0f;        // moltiplica il colore
    float lift = 0.0f;        // alza il nero: c' = lift + c * (1 - lift)
    float vignette = 0.0f;    // 0 = niente, 1 = tutto il bordo nero
    float vig_radius = 0.6f;  // raggio libero (frazione del semi-lato) dal centro ottico
    float cx = 0.5f, cy = 0.5f;   // centro ottico nella regione di destinazione (0..1)
    bool keep_alpha = false;  // HUD: l'alpha resta quella della sorgente
    bool invert_alpha = false;   // con keep_alpha: alpha = 1 - sorgente (HUD: trasparenza -> copertura)
};

// src (texture, regione src_rect o tutta) -> dst (superficie render target, regione dst_rect o tutta).
// Salva e rimette lo stato del device. false se lo shader non e' disponibile (allora fa StretchRect).
bool apply(IDirect3DDevice9* dev, IDirect3DTexture9* src, const RECT* src_rect, IDirect3DSurface9* dst, const RECT* dst_rect, const Params& p);

// Rampa del gioco sul backbuffer in finestra (prima del Present)
void apply_window(IDirect3DDevice9* dev);

} // namespace pcvr::postfx
