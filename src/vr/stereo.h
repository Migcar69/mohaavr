// Stereo generico per D3D9 (e D3D8 via d3d8to9): ogni draw 3D del gioco viene ridisegnato per i due
// occhi con la testa inserita tra view e projection; i draw 2D finiscono su un pannello HUD; i fotogrammi
// senza 3D (menu, filmati) su uno schermo virtuale. Il gioco continua a disegnare normalmente nella sua
// finestra (specchio sul desktop).
//
// Come si modifica la vista di un draw 3D:
//  - funzioni fisse: VIEW' = VIEW * E(occhio), PROJECTION' = P(occhio) con near/far del gioco
//  - vertex shader:  WVP' = P(occhio) * E * P(gioco)^-1 * WVP  (WVP nelle costanti, registro trovato da solo
//    o [vr] shader_wvp); P(gioco) si ricava dalla WVP stessa
// E = inversa della posa dell'occhio rispetto alla testa ricentrata, in unita' del gioco (units_per_meter).
#pragma once
#include <d3d9.h>
#include <functional>
#include <string>
#include "capture.h"

namespace pcvr::stereo {

bool enabled();
int frame_draws3d();   // draw 3D gia' mandati negli occhi in questo fotogramma
void on_device_created(IDirect3DDevice9* dev, bool ex, IDirect3D9* d3d, UINT adapter, HWND hwnd);
void on_reset();                         // prima del Reset del device: libera le risorse D3DPOOL_DEFAULT
void on_clear(IDirect3DDevice9* dev, DWORD count, const D3DRECT* rects, DWORD flags, D3DCOLOR color, float z, DWORD stencil);
// true = il draw e' andato negli occhi (con [vr] mirror = 0 il draw originale nella finestra si salta)
bool on_draw(IDirect3DDevice9* dev, const capture::DrawCall& dc, const std::function<HRESULT()>& redraw);
void on_present(IDirect3DDevice9* dev);
// rimette il render target vero del gioco se la VR aveva lasciato montati gli occhi ([vr] keep_eye_target)
void end_lazy(IDirect3DDevice9* dev);  // prima del Present vero: consegna il fotogramma al visore
void request_dump(const std::string& path_prefix);  // salva occhi/HUD/schermo del prossimo fotogramma (BMP)
void recenter(bool keep_height = false);   // keep_height: solo imbardata e orizzontale, l'altezza resta
// sposta il riferimento in orizzontale (metri, spazio ricentrato): testa e mani risultano spostate di -(dx, dz)
void shift_reference(float dx, float dz);
// riferimento attuale: spazio ricentrato = rotazione di -yaw (radianti, attorno a y) di (grezzo - pos). false = nessuno
bool reference(float& yaw, float pos[3]);
// vista in piu' i (0 o 1) di questo fotogramma (game::extra_view), da usare in game::draw_eye_extras; nullptr = nessuna
IDirect3DTexture9* extra_view_texture(int i = 0);
// posa della testa ricentrata dell'ultimo fotogramma (Direct3D sinistrorso: x destra, y su, z avanti; metri)
bool head_pose(float q[4], float p[3]);
// vibrazione del controller (0 sinistro, 1 destro): intensita' 0..1, durata in secondi
void haptic(int hand, float amplitude, float seconds);
// controller (0 sinistro, 1 destro) nello spazio della testa ricentrata, come head_pose. Posa di mira: z avanti.
// false = niente controller (preview senza mani finte, backend senza input).
struct HandInfo {
    bool tracked = false;
    float q[4] = {0, 0, 0, 1}, p[3] = {0, 0, 0};
    float stick_x = 0, stick_y = 0, trigger = 0, squeeze = 0;
    bool primary = false, secondary = false, stick_click = false, menu = false;
    bool grip_ok = false; float gp[3] = {0, 0, 0};   // palmo (posa grip) rispetto al controller (posa di mira), metri, z avanti
};
bool hand(int h, HandInfo& out);
// il runtime VR ha chiesto di chiudere (SteamVR chiuso): il gioco dovrebbe uscire da solo, pulito
bool exit_requested();
void test_hand(int h, const HandInfo* in);
// schermo virtuale (menu): imbardata (radianti) e posizione della testa davanti a cui sta, nello spazio ricentrato
// delle mani; il centro dello schermo e' a screen_distance davanti
bool screen_pose(float& yaw, float pos[3]);   // prove: mano finta (nullptr = togli)

} // namespace pcvr::stereo
