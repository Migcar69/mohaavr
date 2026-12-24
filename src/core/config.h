// Configurazione del proxy: pcvr.ini accanto alla DLL (o il file indicato da PCVR_INI).
#pragma once
#include <string>
#include <vector>

namespace pcvr {

struct Config {
    // --- finestra / device
    bool windowed = true;            // forza la modalita' finestra (niente cambi di risoluzione sul desktop)
    bool window_border = true;       // in finestra: bordo e titolo, area client = backbuffer
    bool strip_pure_device = true;   // toglie D3DCREATE_PUREDEVICE: serve per leggere lo stato (Get*)
    std::string d3d9_dll;            // d3d9.dll da usare sotto (vuoto = quella di sistema)
    bool dpi_aware = true;           // il processo dichiara i DPI (niente scala di finestra e mouse da Windows)
    bool hook_inline = false;        // [display] hook_mode = inline: aggancia le funzioni di d3d9 invece delle vtable
    bool always_active = false;      // la finestra del gioco resta "attiva" per il gioco anche senza primo piano
    int fps_limit = 0;              // fotogrammi al secondo massimi (0 = nessun limite): i motori vecchi
                                     // (Unreal 1...) sbagliano tempi e fisica a centinaia di fps
    bool game_gamma = true;          // rampa di gamma del gioco applicata da noi in finestra (vedi postfx.h)
    float window_gamma = 1.0f;       // gamma in piu' sulla finestra del PC (1 = com'e')

    // --- cattura dei fotogrammi (capframe)
    int capture_key = 0x7A;          // VK_F11: cattura il prossimo fotogramma
    int capture_steps_key = 0;       // tasto per la cattura "passo passo" (0 = Shift + capture_key)
    int capture_at_frame = -1;       // cattura automatica al fotogramma N (-1 = mai)
    std::vector<int> capture_frames; // at_frame puo' essere una lista: 400, 3000, 6000
    bool capture_steps = false;      // anche per capture_at_frame: screenshot dopo ogni draw
    int capture_steps_scale = 2;     // riduzione degli screenshot dei passi (1 = piena risoluzione)
    int capture_steps_max = 3000;    // limite di screenshot dei passi in un fotogramma
    bool capture_vertices = true;    // salva vertici e indici di ogni draw
    bool capture_textures = true;    // salva le texture usate (una volta ciascuna)
    std::string capture_dir;         // vuoto = <cartella della DLL>\pcvr_captures

    // --- compatibilita' (vedi compat.h)
    bool registry_redirect = true;   // HKLM\... cercata prima in HKCU\Software\PCVRMODTOOL\HKLM\...
    bool log_registry = true;        // chiavi e valori HKLM letti dal gioco
    bool log_files = false;          // file aperti dal gioco

    // --- input (vedi dinput_hooks.h)
    bool log_dinput = false;         // DirectInput: dispositivi, formato dati, letture

    // --- VR (vedi src/vr/stereo.h)
    bool vr_enabled = false;
    std::string vr_backend = "openxr";   // openxr | preview
    float vr_render_scale = 1.0f;        // risoluzione degli occhi rispetto a quella consigliata dal visore
    float vr_units_per_meter = 1.0f;     // unita' del gioco in un metro (scala del mondo)
    int vr_shader_wvp = -1;              // registro WorldViewProj dei vertex shader (-1 = trovalo da solo)
    int vr_min_3d_draws = 1;             // sotto questo numero di draw 3D il fotogramma va sullo schermo virtuale
    bool vr_background_2d = true;        // i draw 2D prima del primo 3D sono lo sfondo (dietro al mondo)
    float vr_hud_distance = 1.0f, vr_hud_width = 1.0f, vr_hud_down = 0.1f;      // metri
    bool vr_left_handed = false; // mancini: arma nella mano sinistra (mani, grilletti, impugnature e vibrazioni scambiati)
    bool vr_keep_eye_target = false; // occhi lasciati montati fra i draw 3D (meno cambi di render target)
    bool vr_lh_swap_sticks = false;  // mancini: scambia anche le levette (no = sinistra cammina, destra gira)
    bool vr_lh_swap_buttons = false; // mancini: scambia anche A/B/X/Y (no = restano ai controller veri)
    int vr_hud_attach = 0;       // pannello HUD: 0 davanti alla testa, 1 sul controller sinistro, 2 sul destro (disegnato negli occhi)
    float vr_hud_hand_width = 0.22f;                    // metri
    float vr_hud_hand_offset[3] = {0.0f, 0.09f, 0.0f};  // centro del pannello nello spazio del controller (x destra, y su, z avanti)
    float vr_hud_hand_tilt = -30.0f;                    // gradi: pannello inclinato verso chi guarda
    bool vr_hud_follow = true;   // il pannello HUD gira 1:1 con la testa (imbardata) invece di restare dove si e' ricentrato
    int vr_screen_follow = 2;   // schermo virtuale (menu, filmati): 0 fermo dove ci si e' ricentrati, 1 gira 1:1 con la
                                // testa, 2 compare davanti a dove si guarda quando si apre e poi resta fermo
    float vr_screen_distance = 2.0f, vr_screen_width = 2.4f;
    int vr_recenter_key = 0x78;          // F9
    // immagini nel visore (vedi postfx.h): rampa del gioco + gamma (>1 schiarisce i toni scuri), guadagno, nero alzato
    float vr_gamma = 1.0f, vr_brightness = 1.0f, vr_black_lift = 0.0f;
    float vr_vignette_radius = 0.55f;    // vignettatura di comfort (quanta la decide il modulo): raggio libero
    // abitacolo (draw EyesNear del modulo di gioco): near/far propri (metri) e fetta di profondita' riservata
    bool vr_mirror = true;               // il mondo 3D anche nella finestra del gioco (0 = solo nel visore: piu' veloce)
    float vr_cockpit_near = 0.05f, vr_cockpit_far = 50.0f, vr_cockpit_depth = 0.0f;
    // vertici gia' proiettati dal gioco (XYZRHW): ricostruiti in 3D con il FOV del gioco e riproiettati per
    // ogni occhio (vertex shader). Per i motori che fanno da soli trasformazione e proiezione (Unreal 1...)
    bool vr_pret = false;
    float vr_pret_fov = 90.0f;           // FOV orizzontale del gioco (gradi)
    float vr_pret_near = 0.05f, vr_pret_far = 5000.0f;   // metri, per la proiezione degli occhi
    float vr_pret_2d_z = 0.0f;           // draw con z <= questo in tutti i vertici = 2D (HUD, menu)
    // backend preview (senza visore)
    int preview_eye_w = 1024, preview_eye_h = 1024;
    float preview_fov = 100, preview_ipd = 0.064f;
    float preview_yaw = 0, preview_pitch = 0, preview_x = 0, preview_y = 0, preview_z = 0;

    // --- prove automatiche
    int exit_after_frame = -1;       // chiude il gioco dopo N fotogrammi (-1 = mai)
    int log_every_seconds = 5;
    std::string input_file;          // script di tasti a fotogrammi (vedi autotest.h)
    bool input_take_focus = true;    // lo script di input porta in primo piano la finestra del gioco
    int screenshot_every = 0;        // screenshot ogni N fotogrammi in pcvr_shots (0 = mai)       // riga di statistica nel log (fps, draw per fotogramma)
    bool log_crashes = true;         // errori gravi (accessi a memoria non valida) nel log con modulo+offset

    std::string ini_path;            // file letto (per il log)
    std::string module_dir;          // cartella della DLL (con \ finale)
    std::string work_dir;            // cartella dei risultati (log, catture, screenshot, input_file relativo):
                                     // quella di pcvr.ini (con PCVR_INI = la cartella di prova)
};

Config& cfg();
void load_config(void* module_handle);
int parse_key(const std::string& s);

} // namespace pcvr
