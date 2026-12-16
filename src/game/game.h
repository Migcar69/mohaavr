// Modulo del gioco: TUTTA la conoscenza specifica di un gioco sta qui (come src/game in psxvr).
// Il nucleo (src/core, src/vr) resta generico. Nel template e' vuoto: ogni funzione ha un comportamento
// predefinito ragionevole; una mod la riempie dopo aver studiato il gioco con capframe/capview/memscan.
#pragma once
#include <d3d9.h>

namespace game {

// Dove va un draw in VR
enum class Target {
    Auto,        // decide il nucleo (vedi stereo.cpp: 3D -> occhi, 2D -> HUD, 2D di sfondo -> sfondo)
    Eyes,        // mondo 3D: ridisegnato per i due occhi con la testa
    EyesNear,    // oggetti vicinissimi agli occhi (abitacolo, aereo del giocatore): come Eyes ma con near/far
                 // propri ([vr] cockpit_near/far) e una fetta di profondita' davanti al mondo ([vr] cockpit_depth)
    Hud,         // pannello HUD davanti al giocatore
    Background,  // sfondo 2D (cielo dipinto ecc.): copiato dietro al mondo, uguale per i due occhi
    Skip,        // non disegnarlo in VR (resta sul desktop)
};

struct DrawInfo {
    IDirect3DDevice9* dev;
    int index;             // numero del draw nel fotogramma
    bool pretransformed;   // vertici gia' trasformati (XYZRHW / POSITIONT)
    bool shader;           // vertex shader attivo
    bool perspective;      // matrice di proiezione prospettica (funzioni fisse o WVP nel registro trovato)
    int wvp_register;      // registro WVP usato (shader), -1 se nessuno
    int draws_3d_so_far;   // draw 3D gia' visti in questo fotogramma
    unsigned prims;        // primitive del draw
    unsigned verts;        // vertici usati (draw indicizzati: NumVertices; altrimenti 0)
    // vertici gia' trasformati (XYZRHW) dei draw "UP": intervallo di z (0..1) e rhw (1/profondita').
    // Con [vr] pretransformed = 1 un draw con z_max > pretransformed_2d_z e' mondo 3D (motori che
    // proiettano da soli: Unreal 1, molti giochi DirectDraw/D3D 5-7), altrimenti 2D.
    bool pret_known;       // valori sotto letti (false: draw non UP o non XYZRHW)
    float z_min, z_max, rhw_min, rhw_max;
    float x_min, x_max, y_min, y_max;   // riquadro a schermo dei vertici XYZRHW (pixel)
    const void* up_vertices;            // draw "UP": vertici (posizione all'inizio), passo e quanti
    unsigned up_stride, up_count;
};

// Per ogni occhio, prima di ridisegnare un draw Eyes: eye_view e' la matrice (righe, convenzione D3D
// v' = v * M) dallo spazio della telecamera del gioco allo spazio dell'occhio, in unita' del gioco.
// Serve ai draw che il nucleo non sa correggere da solo (es. un cielo in coordinate schermo che usa una
// rotazione in altre costanti: il modulo la ruota con la testa). Quello che cambia lo rimette in after_eyes.
struct EyeInfo {
    int eye;               // 0 sinistro, 1 destro
    float eye_view[16];    // comprende body_transform
    float proj[16];        // proiezione dell'occhio (righe, D3D) con near/far del gioco
    int pass;              // passata del draw (0..eye_passes-1; solo funzioni fisse)
};

// Trasformazione del "corpo": matrice (righe, convenzione D3D v' = v * M) dallo spazio della telecamera del
// gioco allo spazio dove sta la testa ricentrata. Serve quando la telecamera del gioco non e' dove deve stare
// il giocatore (es. telecamera esterna dietro all'aereo: il corpo e' il pilota dentro l'aereo).
// Chiamata prima di ogni draw ridisegnato per gli occhi; false = identita' (predefinito).
bool body_transform(float m[16]);

// Draw XYZRHW ricostruiti in 3D ([vr] pretransformed = 1): fattore sulla profondita' (1 = com'e').
// Esempio: il cielo di Unreal e' disegnato dalla "sky zone", a pochi metri: con un fattore grande va
// all'infinito (niente parallasse).
float depth_scale(const DrawInfo& d);

const char* name();                       // nome del gioco (per il log)
void init_process();                      // all'avvio del proxy, anche senza VR (agganci di input: pad...)
void init();                              // VR: alla creazione del device
void unhook();                            // DLL scaricata: rimette il codice del gioco agganciato com'era
Target classify(const DrawInfo& d);       // predefinito: Auto
void on_eye(const DrawInfo& d, const EyeInfo& e);   // predefinito: niente
void after_eyes(const DrawInfo& d);                  // predefinito: niente
// Quante volte ridisegnare il draw per ogni occhio (funzioni fisse): on_eye riceve la passata e puo' cambiare
// trasformazione e piani di ritaglio (es. parti dello stesso modello con pose diverse). Predefinito: 1.
int eye_passes(const DrawInfo& d);
void on_frame_begin(IDirect3DDevice9* dev);   // VR: primo Clear/draw del fotogramma
void before_present(IDirect3DDevice9* dev);   // ogni Present, PRIMA di cattura e VR: il modulo puo' ancora disegnare nel
                                              // backbuffer (es. il puntatore dei menu, che finisce anche sullo schermo virtuale)
void on_present(IDirect3DDevice9* dev);       // ogni Present, anche senza VR
void on_clear(DWORD flags);                   // VR: Clear completo del backbuffer (D3DCLEAR_*): divide il fotogramma in passate
float vignette();                             // VR: vignettatura di comfort per questo fotogramma (0 = niente, 1 = massima)
void script_command(const char* cmd);         // prove automatiche: riga "<fotogramma> GAME <testo>" dello script
// VR: dopo il mondo di ogni occhio, prima della copia al visore: il modulo puo' disegnare qualcosa di suo (laser,
// segni...) con le funzioni fisse. Bersaglio = l'occhio, con la sua profondita' (stessa proiezione del mondo).
// view: spazio del corpo (testa ricentrata, unita' del gioco) -> occhio; proj: proiezione dell'occhio. Righe, D3D.
// Il modulo rimette gli stati che cambia.
void draw_eye_extras(IDirect3DDevice9* dev, int eye, const float view[16], const float proj[16]);

// Vista in piu' (mirino di un'arma, specchietto...): chiesta a ogni fotogramma dopo on_frame_begin. Il nucleo
// ridisegna anche da questa telecamera i draw Eyes (non EyesNear) con le funzioni fisse, in una texture quadrata
// (stereo::extra_view_texture(), da mostrare in draw_eye_extras). on_eye arriva con eye = 2.
// view: spazio del corpo (testa ricentrata, unita' del gioco) -> telecamera (righe, D3D, z avanti);
// tan_half = tangente del mezzo campo visivo; size = lato in pixel. false = nessuna (predefinito).
// count = 2: anche una seconda vista (view2, stesso campo e lato; binocolo: una per occhio), texture
// stereo::extra_view_texture(1), on_eye con eye = 3.
struct ExtraView { float view[16]; float tan_half; int size; int count; float view2[16]; };
bool extra_view(ExtraView& v);

} // namespace game
