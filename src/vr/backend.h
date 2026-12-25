// Backend della VR: da' le pose degli occhi e riceve le immagini a fine fotogramma.
//  - preview: niente visore, testa finta da pcvr.ini; salva le immagini degli occhi (prove senza visore)
//  - openxr:  visore vero (SteamVR, Oculus...) tramite OpenXR + D3D11, texture condivise con D3D9Ex
#pragma once
#include <windows.h>
#include <string>
#include "vrmath.h"

namespace pcvr::vr {

struct EyeView {
    vm::Quat q;          // orientamento dell'occhio (Direct3D, sinistrorso), rispetto allo spazio di riferimento
    vm::Vec3 p;          // posizione in metri
    float tl, tr, td, tu;  // tangenti del campo visivo (sinistra/giu' negative)
};

struct FrameSubmit {
    bool is3d;                 // il fotogramma ha il mondo 3D (altrimenti: schermo virtuale)
    HANDLE eye[2];             // texture condivise (D3D9Ex) degli occhi
    HANDLE hud, screen;        // pannello HUD, schermo virtuale (dimensioni del backbuffer)
    int eye_w, eye_h, bb_w, bb_h;
    float ref_yaw;             // testa ricentrata (Direct3D): i pannelli si mettono davanti a lei
    vm::Vec3 ref_pos;
    bool hud_in_eyes;          // HUD gia' disegnato negli occhi (attaccato a un controller): niente pannello
    float hud_yaw;             // pannello HUD: davanti a questa imbardata e posizione ([vr] hud_follow: la testa, 1:1)
    vm::Vec3 hud_pos;
    float screen_yaw;          // schermo virtuale (menu, filmati): idem ([vr] screen_follow)
    vm::Vec3 screen_pos;
};

// Controller tracciato (una mano). Posa "aim" (raggio di puntamento) nello spazio di riferimento, come EyeView.
struct HandState {
    bool active = false;          // posa valida in questo fotogramma
    vm::Quat q; vm::Vec3 p;       // posa di mira: z avanti lungo il raggio
    float stick_x = 0, stick_y = 0, trigger = 0, squeeze = 0;   // levetta -1..1 (y su), grilletto e impugnatura 0..1
    bool primary = false, secondary = false, stick_click = false, menu = false;   // A/X (Croce/Quadrato), B/Y, levetta, menu
    bool grip_ok = false; vm::Vec3 gp;   // posa "grip" (palmo) rispetto alla posa di mira, nel suo spazio (z avanti)
};

class Backend {
public:
    virtual ~Backend() {}
    virtual const char* name() const = 0;
    virtual bool needs_shared_textures() const = 0;
    virtual bool recenter_at_start() const { return true; }  // la preview no: la sua posa e' gia' relativa al gioco
    virtual void eye_size(int& w, int& h) = 0;
    // inizio fotogramma: false = in questo fotogramma la VR non disegna (sessione non attiva...)
    virtual bool begin_frame(EyeView out[2]) = 0;
    virtual void end_frame(const FrameSubmit& f) = 0;
    // controller (dopo begin_frame): false = il backend non ne ha
    virtual bool hands(HandState out[2]) { (void)out; return false; }
    // vibrazione del controller (0 sinistro, 1 destro): intensita' 0..1, durata in secondi
    virtual void haptic(int hand, float amplitude, float seconds) { (void)hand; (void)amplitude; (void)seconds; }
    virtual void shutdown() {}
    // le texture condivise di prima non valgono piu' (device D3D9 ricreato o resettato): da riaprire
    virtual void forget_shared() {}
    // il runtime ha chiesto di chiudere l'app (SteamVR chiuso: sessione EXITING / LOSS_PENDING)
    virtual bool exit_requested() const { return false; }
    // il runtime ha cambiato il riferimento (ricentro di SteamVR / del sistema): true una volta per ogni cambio
    virtual bool take_space_changed() { return false; }
};

Backend* create_preview();
Backend* create_openxr(LUID adapter);   // nullptr se OpenXR non parte (motivo nel log)

} // namespace pcvr::vr
