// Modulo di Medal of Honor: Allied Assault (EA 2002, versione GOG "War Chest"; id Tech 3 modificato, OpenGL tradotto
// in Direct3D 9 da QindieGL). Vedi docs/giochi/MOHAA.md. Impostazioni in pcvr.ini, sezioni [mohaa] e [comandi].
//
// Come disegna il gioco (catture tests\vr4, tests\arma*): funzioni fisse, modelview nella WORLD (VIEW = identita'),
// proiezione destrorsa (OpenGL), coordinate del mondo di Quake 3 (Z in alto, 1 unita' ~ 1 pollice).
//   cielo : draw prospettici con il viewport a profondita' 0.999..1 (skybox attorno alla telecamera)
//   mondo : draw prospettici con profondita' 0..1; per il BSP la WORLD e' la matrice di vista del gioco
//   arma  : draw prospettici con profondita' 0..0.3 (RF_DEPTHHACK di Quake 3): modello in prima persona
//   2D    : proiezione ortografica, un viewport per ogni "widget" dell'interfaccia (mirino: 16x16 al centro)
// Cosa fa il modulo:
//   - cielo all'infinito (solo la rotazione della testa);
//   - arma nella mano destra (o davanti agli occhi con aim = levetta), sempre davanti al mondo (EyesNear);
//   - mira con la mano: ogni fotogramma scrive gli angoli di vista del client (cl.viewangles in MOHAA.exe) perche' la
//     vista del gioco (da cui parte il colpo) punti al punto a crosshair_distance lungo la canna; body_transform toglie
//     dagli occhi la rotazione della vista del gioco rispetto al corpo (il mondo resta fermo, la testa e' libera);
//   - comandi: azioni = comandi della console del gioco (Cbuf_AddText: "+attackprimary", "reload"...), movimento
//     analogico scritto nei pulsanti del client (in_forward/in_back/in_moveleft/in_moveright: frazione del fotogramma),
//     direzione presa dalla testa, dal controller sinistro o dall'arma;
//   - mirino nostro nel mondo (punto lungo la canna) al posto di quello del gioco;
//   - r_nocull: niente culling del gioco per direzione di vista (la testa guarda dove il gioco non guarda).
#include "game.h"
#include "config.h"
#include "log.h"
#include "d3d9_hooks.h"
#include "capture.h"
#include "../vr/stereo.h"
#include "../vr/vrmath.h"
#include "pk3.h"
#include <algorithm>
#include <windows.h>
#include <wincodec.h>
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <unordered_set>
#include <vector>
#include <array>
#include <cstdlib>
#include <unordered_map>
#include <mutex>
#include <thread>
#include <atomic>

// variabili d'ambiente delle prove (PCVR_..._LOG...): lette una volta sola e poi dalla cache (per nome, puntatore
// della stringa). getenv della CRT prende un lock e scorre tutto l'ambiente: chiamato a ogni draw era il 5% del tempo
// del thread che disegna (tests\perf3, profilo a campioni in m3l3)
static __declspec(noinline) const char* env_cached(const char* name) {
    thread_local std::unordered_map<const char*, const char*> cache;
    auto it = cache.find(name);
    if (it != cache.end()) return it->second;
    const char* v = ::getenv(name);
    cache.emplace(name, v);
    return v;
}
#define getenv(name) env_cached(name)

namespace game {

using pcvr::cfg;
using pcvr::logf;
namespace vm = pcvr::vm;
namespace st = pcvr::stereo;

bool binoc_in_hand();   // binocolo in mano (sotto, fuori dallo spazio anonimo)
bool binoc_on();        // binocolo disegnato nella mano sinistra in questo fotogramma
void binoc_adjust_update(float stick_y, float dt);   // taratura degli oculari (sotto)
void binoc_aim(pcvr::vm::Vec3& o, pcvr::vm::Vec3& d);   // centro e asse del binocolo (corpo, metri)
// selezione rapida delle armi (definite piu' avanti, fuori dallo spazio anonimo)
void wheel_toggle();
void wpn_diff_probe();
void tank_probe();
void sh_inv_probe();
void ent_probe(const DrawInfo& d);   // (prova) entita' del draw, PCVR_ENT_PROBE
int fp_entity_kind();                 // entita' del draw in prima persona: 1 braccia, 2 arma, 0 non letta
void bone_probe();                    // ossa delle braccia in prima persona: prova (PCVR_BONE_PROBE) e IK ([mohaa] arm_ik)
void arms_draw_seen(const DrawInfo& d); // draw delle braccia: trasformazione del modello (per l'IK del fotogramma dopo)
int g_fp_weapon_frame = -100;          // ultimo fotogramma con un'arma vera attaccata alle braccia (entita' figlia, fp_entity_kind 2)
int g_arms_ik_any = -1;               // fotogramma in cui l'IK ha piegato le braccia (spalle sul corpo: manica non nascosta)
int g_arm_ik_frame = -1;              // fotogramma in cui il braccio sinistro e' stato piegato verso il controller
void inv_names_probe();
void inv_bad_probe();
void veh_health_watch();
bool g_calib_panel = true;      // pannello della calibrazione visibile (Y lo accende e spegne)
bool g_calib_stick = false;     // levetta destra presa dalla calibrazione in questo fotogramma (niente rotazione)
ULONGLONG g_calib_loaded = 0;   // livello caricato nella sessione di calibrazione (per i comandi qualche secondo dopo)
bool mem_readable(const void* p, size_t n);
struct InvOffs;
const InvOffs& inv_offs();
uintptr_t inv_globals();
int inv_raw(const BYTE* out[64], const BYTE** act);
bool calib_equip_weapon();
bool game_cstr(const BYTE* e, int off, char* b, int n);
bool pistol_in_hand_now();
bool wheel_update(bool grip);
void wheel_close(const char* why);
void wheel_release();
void wheel_preload(IDirect3DDevice9* dev);

namespace {

const float DEG = 57.2957795f, RAD = 0.0174532925f;

float wrap180(float a) {
    if (!std::isfinite(a)) return 0;
    if (fabsf(a) > 720) a = fmodf(a, 360.0f);   // con valori enormi il ciclo non finiva (tests\mgy5)
    while (a > 180) a -= 360;
    while (a < -180) a += 360;
    return a;
}

// ------------------------------------------------------------------------------------------------------------
// [mohaa] e [comandi] in pcvr.ini
std::string ini_raw(const char* sec, const char* key, const char* def) {
    char buf[512];
    GetPrivateProfileStringA(sec, key, def, buf, sizeof(buf), cfg().ini_path.c_str());
    std::string v = buf;
    size_t c = v.find(';');
    if (c != std::string::npos) v = v.substr(0, c);
    while (!v.empty() && isspace((unsigned char)v.back())) v.pop_back();
    size_t i = 0;
    while (i < v.size() && isspace((unsigned char)v[i])) i++;
    return v.substr(i);
}
std::string ini(const char* key, const char* def = "") { return ini_raw("mohaa", key, def); }
float ini_f(const char* sec, const char* key, float def) {
    std::string v = ini_raw(sec, key, "");
    return v.empty() ? def : (float)atof(v.c_str());
}

struct Cfg {
    bool sky_infinite = true;
    bool terrain_nocull = true;  // cono e dettaglio del terreno dalla testa VR (ter_head_apply), non dalla vista del gioco
    bool unarmed_head = true;            // senza arma in mano la vista del gioco segue la testa (scale, "usa")
    int two_hands = 1;                   // armi lunghe: 1 = a una mano la canna scende (serve la sinistra), 0 = anche una mano
    bool scope = true;                   // mirino del fucile da cecchino: la scena ingrandita nell'oculare
    float scope_zoom = 4.0f;             // ingrandimento
    float scope_radius_cm = 2.0f;        // raggio del vetro dell'oculare (il modello del gioco: ~1,7 cm)
    float scope_eye_cm = 25.0f;          // l'immagine si disegna solo con un occhio entro questa distanza dall'oculare
    int scope_size = 512;                // lato della texture (pixel)
    // mirino come la maschera antigas (richiesta dell'utente 28/12): 0 = sul fucile, 1 = lente davanti all'occhio
    // sinistro, 2 = destro (attaccata al visore, l'altro occhio vede normale) con l'oculare vicino a quell'occhio
    int scope_view = 0;
    float scope_lens_fov = 25.0f;        // raggio della lente (gradi)
    float scope_lens_cm = 12.0f;         // la lente compare con l'oculare entro questa distanza dall'occhio scelto
    bool auto_reload = true;             // false: col caricatore vuoto l'arma non si ricarica da sola (tasto di ricarica)
    bool pistol_hide_left = true;        // pistola in mano: braccio sinistro del gioco non disegnato (sta a lato)
    bool tank_hand = true;               // carro armato: torretta col controller destro, levetta sinistra guida
    float tank_eye_drop = 0;             // carro armato: occhi piu' in basso della telecamera del gioco (unita'), solo la testa fuori
    float tank_ready_buzz = 0.7f;        // carro armato: vibrazione del controller destro quando il cannone ha ricaricato (0 = no)
    bool binoculars = true;              // binocolo: modello del gioco nella mano sinistra, immagine negli oculari
    bool screen_fade = true;             // dissolvenze a tutto schermo del gioco (fadeout/fadein, nero di fine livello) su tutta la vista, non sul pannello HUD
    float gasmask_fov = 30.0f;           // maschera antigas attaccata al visore: raggio di una lente (gradi; a 45 il bordo era fuori dal campo del visore); 0 = pannello HUD come il gioco
    float binoc_scale = 0.0f;            // grandezza del binocolo (1 = come il modello del gioco; 0 = oculari all'IPD)
    float binoc_ipd_ratio = 1.0f;        // oculari a (IPD del visore x questo): il binocolo non sta sugli occhi
    bool binoc_adjust = false;           // taratura: binocolo in mano, levetta destra su/giu' = oculari piu' larghi/stretti
    float binoc_pitch = 60.0f;           // binocolo girato in giu' rispetto alla mano (gradi)
    // binocolo come la maschera antigas (richiesta dell'utente 28/12): con gli oculari vicino agli occhi ogni occhio vede
    // una lente attaccata al visore, centrata davanti a se', con l'immagine del suo obiettivo; fuori nero
    float binoc_lens_fov = 22.0f;        // raggio della lente (gradi; la maschera antigas 30); 0 = oculari sul modello
    float binoc_lens_cm = 15.0f;         // lenti solo con un oculare entro questa distanza da un occhio
    float binoc_hold[3] = {-5.0f, 3.0f, -2.0f};   // punto del modello (cm) che sta nella mano: tubo sinistro
    bool auto_muzzle = true;             // armi non in tabella: bocca della canna imparata dai vertici del modello
    bool aim_continuous = true;          // scarto vista-cl aggiornato a ogni fotogramma (ritardo imparato)
    bool trigger_hold = true;            // mano ferma mentre si preme il grilletto
    bool barrel_rest = true;             // laser e mira sulla canna a riposo (non segue rinculo e ricarica)
    bool no_spread = true;               // niente dispersione dei colpi del giocatore (in memoria, gamex86.dll)
    bool same_speed = true;              // stessa velocita' in tutte le direzioni (in memoria, gamex86.dll)
    bool grenade_throw = true;           // granata lanciata col braccio: parte dalla mano con la velocita' del gesto
    float melee_swing = 2.5f;            // colpo col calcio della pistola: velocita' della mano (m/s) che lo fa partire; 0 = no
    float grenade_gain = 2.0f;           // velocita' della mano moltiplicata (col controller il braccio va piu' piano)
    bool roomscale = true;               // passi veri: il personaggio cammina fin dove e' la testa
    bool shot_from_hand = true;          // il colpo parte dalla bocca dell'arma VR (non dal soldato del gioco)
    bool use_touch = true;               // "usa" col braccio teso: verso la mano destra (tocchi la porta e stringi)
    float grip_roll = 0;                 // gradi: rollio della mano destra attorno alla canna (taratura: tara_rollio)
    float aim_hide_hold = 0.6f;          // levetta sinistra tenuta (s): laser e puntino spenti/accesi; 0 = mai
    float use_touch_reach = 0.40f;       // mano a piu' di tanti metri dalla testa = braccio teso
    float aim_deadzone = 0.0f;           // zona morta della rotazione della mano destra (gradi; 0 = spenta)
    float scope_stabilize = 1.0f;        // mirino: filtro del tremolio della mano (Hz di taglio da fermi; 0 = spento)
    int trigger_hold_ms = 60;            // dopo lo sparo la mira resta ferma al massimo tanto (prima 300: il laser si
                                         // bloccava sul punto del colpo, prova dell'utente)
    bool arm_split = false;              // a due mani il braccio destro disegnato resta con la mano vera, il resto col fucile
    bool ctrl_marker = false;            // (prova) crocetta sul controller destro: assi x rosso, y verde, z blu (avanti)
    bool arms_orig_tex = true;           // mani e maniche con le texture originali anche coi pack di texture (zzzz_2xp1)
    bool arm_ik = true;                  // braccia del gioco piegate verso i controller (ossa riscritte); opzioni VR "Arms"
    bool arm_shoulder = true;            // arm_ik: spalle ferme sul corpo (0 = dove le mette il modello, rigide con l'arma)
    float arm_shoulder_w = 0.18f;        // spalle: metri di lato dalla testa,
    float arm_shoulder_drop = 0.22f;     //   sotto la testa,
    float arm_shoulder_back = 0.06f;     //   dietro la testa
    bool weapon_bob = false;             // oscillazione dell'arma camminando (vm_sway_*, vm_offset_vel_*): false = tolta
    float sleeve_hide = 25.0f;           // arma puntata in giu' di piu' di tanti gradi: manica nascosta (0 = mai)
    bool laser_adjust = false;           // sessione di regolazione: levetta destra su/giu' = laser piu' su/giu' (parallelo)
    bool calib_save = true;              // la calibrazione scrive i valori in pcvr.ini (utente 26/12: "attiva il salvataggio
                                         // delle calibrazioni"); calib_save = 0: solo in memoria fino all'uscita (prova)
    bool calib = false;                  // calibrazione delle armi (PCVR_CALIB=1 dal .bat, o calib = 1): posizione e rotazioni dell'arma, partenza e inclinazioni del laser
    bool mg_hands = true;                // mitragliatrici fisse: cubi gialli delle maniglie, si sale/scende e si mira con le mani
    float mg_zone[4] = {0.80f, 0.10f, -0.05f, 0.12f}; // maniglie: dietro il perno, di lato, in su, lato del cubo (metri)
    float mg_laser[2] = {0.0f, 0.10f};   // laser della mitragliatrice: avanti e in su dal perno (metri)
    bool mg_jeep_stick = false;
    bool mg_jeep_rifle = false;          // .30 della jeep come un fucile (modo facile, l'utente 25/12): niente postazione          // .30 della jeep: l'anello attorno a te gira con la levetta sinistra (false: col visore)
    float mg_jeep_speed = 90;            // gradi al secondo con la levetta sinistra tutta spinta
    bool recenter_on_load = true;        // ricentro quando compare un livello o un salvataggio caricato
    bool sprites = true;                 // billboard (alberi lontani) girati verso la testa invece che verso la vista del gioco
    bool eye_comp = true;                // toglie lo spostamento della telecamera del gioco con la mira (occhi del modello)
    bool nocull = true;                  // r_nocull 1: il gioco non scarta quello che e' fuori dalla sua vista
    bool cull_head = true;               // il gioco scarta con un cono attorno alla testa (non nocull): meno draw
    std::string crosshair = "laser";     // laser | punto | gioco | no
    float crosshair_distance = 20;       // metri (mira con la mano: il gioco mira al punto a questa distanza sulla canna)
    float crosshair_size = 0.25f;        // gradi (raggio del punto)
    float laser_beam = 0.6f;             // laser: opacita' del raggio (0 = solo il punto)
    bool aim_hand = true;                // mano | levetta
    float grip[3] = {4.4f, -7.8f, 4.2f}; // armi sconosciute: mano destra nello spazio della vista del gioco (unita' del gioco)
    float grip_pitch = 0;                // gradi: canna del modello inclinata (+ = in su), da togliere
    bool sh_turret_head_yaw = true;      // Spearhead, arma fissa di un mezzo: rotazione dal visore, alzo dalla mano
    bool sh_turret_invert = true;        // Spearhead, arma fissa di un mezzo (cannone di t1l1): alto/basso della mano invertito
    float weapon_pitch_down = 20;        // gradi: laser e canna di tutte le armi piu' in giu' della posa "aim" (come RealRTCWXR; 0 = come la 0.8)
    float weapon_scale = 1;
    // comandi
    bool controllers = true;
    std::string turn = "scatti";         // scatti | continua
    float snap_deg = 30, turn_speed = 120, pitch_speed = 90;
    std::string move_dir = "testa";      // testa | mano_sinistra | arma
    float deadzone = 0.15f, run_threshold = 0.7f;
    std::string walk_cmd = "+speed";     // tenuto quando la levetta e' poco inclinata (camminare)
    bool walk_when_held = true;          // il comando sopra fa camminare quando e' tenuto (MOHAA: corsa predefinita)
    float vignette_move = 0.0f, vignette_turn = 0.0f;
    float recenter_hold = 0.8f;
    std::string r_stick_tap = "savegame quick";   // levetta destra premuta e lasciata prima di recenter_hold
    bool log_input = false;
} C;

// ------------------------------------------------------------------------------------------------------------
// MOHAA.exe (GOG, base 0x400000): indirizzi trovati con tools\pe_xref.py (vedi docs/giochi/MOHAA.md). Ogni
// indirizzo si usa solo se i byte del codice attorno sono quelli attesi (un exe diverso spegne la funzione).
struct KButton { int down[2]; unsigned downtime, msec; int active, wasPressed; };
struct CVar { const char* name; char* string; char* reset; char* latched; int flags, modified, modcount; float value; int integer; };

namespace eng {
// Indirizzi del motore per versione: Allied Assault (MOHAA.exe GOG) e Spearhead (moh_spearhead.exe), trovati con
// tools\port_sig.py / port_func.py (stesso motore ricompilato: vedi docs/giochi/MOHAA.md, "Spearhead"). Ogni firma
// si controlla prima dell'uso; con un exe diverso da entrambi le funzioni restano spente.
struct ExeAddrs {
    const char* name;
    uintptr_t cbuf; const char* cbuf_sig;
    uintptr_t queevent; const char* queevent_sig;
    uintptr_t va_site1; const char* va_sig1; uintptr_t va_site2; const char* va_sig2; uintptr_t viewangles;
    uintptr_t km_site[4]; const char* km_sig[4];          // push in_forward, in_back, in_moveright, in_moveleft
    uintptr_t k_forward, k_back, k_right, k_left;
    uintptr_t fm_site; const char* fm_sig; uintptr_t frame_msec;
    uintptr_t nc_site1; const char* nc_sig1; uintptr_t nc_site2; const char* nc_sig2; uintptr_t r_nocull;
    uintptr_t cu_site1; const char* cu_sig1; uintptr_t cu_site2; const char* cu_sig2; uintptr_t cursor;
    uintptr_t ter_site1; const char* ter_sig1; uintptr_t ter_site2; const char* ter_sig2; uintptr_t ter_site3; const char* ter_sig3; uintptr_t ter_cull;
    uintptr_t nodecull_site; const char* nodecull_sig;    // + 8 = i byte cambiati
    uintptr_t data_lo, data_size;                         // .data/.bss dell'exe
    uintptr_t vf_known;                                   // backEnd.or.modelMatrix (memoria VF)
    uintptr_t backend_view;                               // backEnd.viewParms.world.modelMatrix
    uintptr_t view_origin;                                // tr.viewParms.or.origin
    uintptr_t frustum, vp_origin;                         // tr.viewParms.frustum, tr.viewParms.or.origin (R_SetupFrustum)
    uintptr_t fr_site; BYTE fr_orig[5]; uintptr_t fr_var;   // mov eax,[fr_var] subito dopo i 4 piani
    bool terrain_hook;                                    // (non piu' usato: agganci del terreno in TerAddrs)
    uintptr_t ce_site; const char* ce_sig;                // RB_RenderDrawSurfList: ... mov [currentEntity],eax; push eax
    uintptr_t cur_entity, ent_base;                       // backEnd.currentEntity, backEnd.refdef.entities
};
const ExeAddrs AA = {
    "Allied Assault",
    0x44BF80, "8B54240456578BFA83C9FF",
    0x482640, "8B0D448FCC008B152077CC00",
    0x434276, "D91D180B1001", 0x4342B9, "D91D140B1001", 0x1100B14,
    {0x4343B0, 0x4343CB, 0x434336, 0x434353}, {"68E06F2F01", "68C0702F01", "68A0702F01", "6840702F01"},
    0x12F6FE0, 0x12F70C0, 0x12F70A0, 0x12F7040,
    0x433D36, "8B15D86F2F01", 0x12F6FD8,
    0x48E527, "68F09A5500", 0x48E541, "A3B46C3E01", 0x13E6CB4,
    0x434428, "8B0DECFD0F01", 0x434438, "8B15F0FD0F01", 0x10FFDEC,
    0x4D637D, "6848405600", 0x4D6399, "A3DC762F01", 0x4D37F5, "A1DC762F01", 0x12F76DC,
    0x4C0198, "8B15D0453101F7DA1BD283E21083C20FE853000000",
    0x541000, 0xEA716C,
    0x137F53C, 0x137F394, 0x131474C,
    0x1314544, 0x13143C4,
    0x49BC47, {0xA1, 0x80, 0x46, 0x31, 0x01}, 0x1314680,
    true,
    0x49968B, "8D04508D04808D04C1A3B0F53701508B9040010000", 0x137F5B0, 0x137F260,
};
const ExeAddrs SH = {
    "Spearhead",
    0x45A1C0, "8B54240456578BFA83C9FF",
    0x4939C0, "8B0D04CEE7008B15E0B5E700",
    0x43FB16, "D91D7C9A3F01", 0x43FB59, "D91D789A3F01", 0x13F9A78,
    {0x43FC50, 0x43FC6B, 0x43FBD6, 0x43FBF3}, {"68C0FF5E01", "68A0005F01", "6880005F01", "6820005F01"},
    0x15EFFC0, 0x15F00A0, 0x15F0080, 0x15F0020,
    0x43F5F6, "8B15B8FF5E01", 0x15EFFB8,
    0x49FCD1, "68585E5700", 0x49FCE4, "A3D00C6E01", 0x16E0CD0,
    0x43FCC8, "8B0D508D3F01", 0x43FCD8, "8B15548D3F01", 0x13F8D50,
    0x4EB26D, "6860085800", 0x4EB289, "A3BC065F01", 0, "", 0x15F06BC,
    0x4D4A8A, "8B15B4D56001F7DA1BD283E21083C20FE861000000",
    0x55B000, 0x1187174,
    0x1678530, 0x167837C, 0x160D734,
    0x160D528, 0x160D3A4,
    0x4ADAA5, {0xA1, 0xB0, 0xD4, 0x60, 0x01}, 0x160D4B0,
    false,
    0x4AAFAB, "8D04508D04808D04C1A3A4856701508B9040010000", 0x16785A4, 0x1678240,
};
const ExeAddrs* X = nullptr;   // la versione riconosciuta (nullptr = nessuna)
uintptr_t g_fr_var = 0, g_fr_ret = 0;   // per fr_head_stub
bool is_spearhead() { return X == &SH; }

bool ok = false;
void (*Cbuf_AddText)(const char*) = nullptr;
void (*Sys_QueEvent)(int time, int type, int value, int value2, int ptrLength, void* ptr) = nullptr;   // SE_KEY 1, SE_MOUSE 3
const int SE_KEY = 1, SE_MOUSE = 3, K_MOUSE1 = 181;
float* viewangles = nullptr;          // cl.viewangles: [0] beccheggio (+ = in giu'), [1] imbardata (+ = a sinistra), [2] rollio
KButton *k_forward = nullptr, *k_back = nullptr, *k_left = nullptr, *k_right = nullptr;
int* frame_msec = nullptr;
CVar** r_nocull = nullptr;
int* cursor = nullptr;
bool nodecull_ok = false;
uintptr_t cur_entity = 0;   // backEnd.currentEntity (0 = codice non come atteso: braccia dal numero di vertici)
CVar** ter_cull = nullptr;   // cvar ter_cull (registrato a 0x4D637D, letto da 0x4D37F5)   // codice di R_RecursiveWorldNode come atteso (vedi world_node_cull)

// Il gioco scarta i nodi della mappa (BSP: superfici, modelli statici) fuori dal suo frustum, che segue la mira e non
// la testa: in R_AddWorldSurfaces (0x4C01A8: call R_RecursiveWorldNode con planeBits 0x0F/0x1F in edx) r_nocull non
// conta. Con nocull = 1 i planeBits diventano 0 (xor edx,edx): niente scarto per frustum dei nodi. Solo in memoria,
// sul processo in esecuzione; l'exe sul disco non cambia. false = byte diversi (altra versione): non si tocca.
bool world_node_cull(bool cull) {
    if (!nodecull_ok) return false;
    BYTE* a = (BYTE*)(X->nodecull_site + 8);
    static const BYTE orig[8] = {0x1B, 0xD2, 0x83, 0xE2, 0x10, 0x83, 0xC2, 0x0F};
    static const BYTE none[8] = {0x31, 0xD2, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90};
    DWORD old;
    if (!VirtualProtect(a, 8, PAGE_EXECUTE_READWRITE, &old)) return false;
    memcpy(a, cull ? orig : none, 8);
    VirtualProtect(a, 8, old, &old);
    FlushInstructionCache(GetCurrentProcess(), a, 8);
    return true;
}                // posizione del mouse del client/menu (pixel del backbuffer): x, y

// Dispersione dei colpi del giocatore ([mohaa] no_spread = 1, chiesto dall'utente): nel codice di sparo delle armi
// (gamex86.dll, Weapon::Shoot, firetype bullet) la dispersione (bulletspread min/max interpolati con la velocita',
// per firespreadmult...) si calcola solo se il proprietario dell'arma e' un client: "je" a 0x3116987B (RVA 0x16987B)
// che la salta per gli altri (nemici: dispersione 0 qui, la loro precisione e' altrove). Diventa un salto sempre:
// dispersione 0 per il giocatore con tutte le armi a proiettile. Solo in memoria, controllata a ogni fotogramma.
// Byte diversi (altra versione): non si tocca.
// Stessa velocita' in tutte le direzioni ([mohaa] same_speed = 1, richiesta dell'utente 16/12): il gioco muove il
// soldato rispetto alla sua vista, che in VR e' la mira della mano destra; camminando verso dove guardi con l'arma
// puntata di lato o indietro per il gioco andavi di lato / indietro, piu' piano (tests\velocita1: avanti 245 unita'/s,
// di lato 175, indietro 157). Nel movimento del giocatore (gamex86.dll, PM_CmdScale 0x310991A0 e il calcolo della
// direzione voluta dopo) indietro e' moltiplicato per 0.8 (0x311A3540) e di lato per 0.85 (0x311A353C), due volte
// (0.64 e 0.72: quello misurato). Le due costanti (usate solo li', 5 volte ciascuna) diventano 1.0. Solo in memoria,
// controllata a ogni fotogramma (gamex86.dll si ricarica); se i byte sono altri non si tocca.
bool g_same_speed_on = false;   // le costanti sono a 1.0 adesso (verificato a ogni fotogramma)
bool same_speed_on() { return g_same_speed_on; }
int same_speed_patch() {   // 1 = applicata ora, 0 = niente da fare, -1 = codice diverso
    static int bad_logged = 0;
    HMODULE g = GetModuleHandleA("gamex86.dll");
    g_same_speed_on = false;
    if (!g) return 0;
    // Spearhead (mainta\gamex86.dll): le stesse due costanti a RVA 0x1D5CF4, usate 5 volte ciascuna nel movimento
    // (0xE1C9F-0xE2B0A); fmul dword ptr [0.8] a 0xE1CA1. Senza, camminando con l'arma puntata indietro si andava piu'
    // piano (utente 28/12: "se cammino tenendo il fucile puntato contro di me vado piu' piano")
    const bool sh = is_spearhead();
    BYTE* a = (BYTE*)g + (sh ? 0x1D5CF4 : 0x1A353C);
    static const BYTE orig[8] = {0x9A, 0x99, 0x59, 0x3F, 0xCD, 0xCC, 0x4C, 0x3F};   // 0.85f, 0.8f
    static const BYTE one[8] = {0x00, 0x00, 0x80, 0x3F, 0x00, 0x00, 0x80, 0x3F};    // 1.0f, 1.0f
    __try {
        if (memcmp(a, one, 8) == 0) { g_same_speed_on = true; return 0; }
        // il codice che le usa: fmul dword ptr [0.8] in PM_CmdScale (RVA 0x991C1)
        const BYTE* c = (const BYTE*)g + (sh ? 0xE1CA1 : 0x991C1);
        DWORD ref = (DWORD)(a + 4);
        if (memcmp(a, orig, 8) != 0 || c[0] != 0xD8 || c[1] != 0x0D || memcmp(c + 2, &ref, 4) != 0)
            return bad_logged++ ? 0 : -1;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return bad_logged++ ? 0 : -1; }
    DWORD old;
    if (!VirtualProtect(a, 8, PAGE_READWRITE, &old)) return -1;
    memcpy(a, one, 8);
    VirtualProtect(a, 8, old, &old);
    g_same_speed_on = true;
    return 1;
}

int no_spread_patch() {   // 1 = applicata ora, 0 = niente da fare, -1 = codice diverso
    // a ogni fotogramma: il gioco ricarica gamex86.dll a ogni caricamento (anche del salvataggio rapido), spesso allo
    // stesso indirizzo, e la modifica sparisce (prima si guardava solo se cambiava l'indirizzo: dopo il primo
    // caricamento la dispersione tornava)
    static int bad_logged = 0;
    HMODULE g = GetModuleHandleA("gamex86.dll");
    if (!g) return 0;
    // Spearhead: stesso salto in Weapon::Shoot a 0x31192F33 (RVA 0x192F33, stessi byte; prima non si applicava:
    // "dispersione NON tolta", SVT 40 a 92 m senza colpire, 29/12)
    BYTE* a = (BYTE*)g + (is_spearhead() ? 0x192F33 : 0x16987B);
    static const BYTE orig[6] = {0x0F, 0x84, 0xC6, 0x01, 0x00, 0x00};   // je +0x1C6 (-> 0x31169A47)
    static const BYTE jmp[6] = {0xE9, 0xC7, 0x01, 0x00, 0x00, 0x90};    // jmp +0x1C7 (stesso bersaglio), nop
    __try {
        if (memcmp(a, jmp, 6) == 0) return 0;   // gia' fatto
        if (memcmp(a, orig, 6) != 0) return bad_logged++ ? 0 : -1;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return bad_logged++ ? 0 : -1; }
    DWORD old;
    if (!VirtualProtect(a, 6, PAGE_EXECUTE_READWRITE, &old)) return -1;
    memcpy(a, jmp, 6);
    VirtualProtect(a, 6, old, &old);
    FlushInstructionCache(GetCurrentProcess(), a, 6);
    if (getenv("PCVR_FWD_VIEW")) {   // prova: Weapon::GetMuzzlePosition usa sempre la direzione della vista
        BYTE* b = (BYTE*)g + 0x168C1C;
        if (b[0] == 0x74 && b[1] == 0x58 && VirtualProtect(b, 2, PAGE_EXECUTE_READWRITE, &old)) {
            b[0] = 0x90; b[1] = 0x90;
            VirtualProtect(b, 2, old, &old);
            FlushInstructionCache(GetCurrentProcess(), b, 2);
            logf("mohaa: (prova) direzione del colpo dalla vista forzata");
        }
    }
    return 1;
}

// Ricarica manuale (opzione "Reload: manual", richiesta dell'utente 14-12). La condizione RELOAD dello stato del torso
// (global/mike_torso.st; CondReload a gamex86 0x3112CEC0) e' vera se Weapon::ShouldReload (0x3116CBF0) e ci sono
// munizioni. ShouldReload: Weapon+0x4C8 ("deve ricaricare": lo mette il comando reload e anche l'ultimo colpo) oppure
// caricatore (+0x554) con 0 colpi (+0x55C) e munizioni di riserva (0x3116A580, thiscall con modo 0). Azzerare solo
// +0x4C8 non bastava (tests\autoric4: ricarica partita lo stesso dal caricatore vuoto). La funzione diventa un salto a
// should_reload_hook: per le armi del giocatore (Entity+0x3F0 = giocatore), granate escluse, con la ricarica manuale
// risponde 0 finche' la mod non ha mandato "reload" da meno di 1,5 s; altrimenti fa quello che faceva il gioco.
ULONGLONG reload_t = 0;   // ultimo "reload" mandato dalla mod (ricarica manuale)
int __fastcall should_reload_hook(BYTE* w) {
    HMODULE g = GetModuleHandleA("gamex86.dll");
    __try {
        bool block = false;
        if (!C.auto_reload && GetTickCount64() - reload_t >= 1500) {
            const BYTE* gl = (const BYTE*)g + 0x215718;
            const BYTE* ge = *(const BYTE* const*)(gl + 0x90);
            const BYTE* pl = ge ? *(const BYTE* const*)(ge + 0x308) : nullptr;
            if (pl && *(const BYTE* const*)(w + 0x3F0) == pl) {
                const BYTE* sd = *(const BYTE* const*)(w + 0x4D4);
                const char* t = sd ? *(const char* const*)sd : nullptr;
                block = !(t && !_stricmp(t, "grenade"));
            }
        }
        if (*(const int*)(w + 0x4C8)) return block ? 0 : 1;
        if (*(const int*)(w + 0x554) && !*(const int*)(w + 0x55C)) {
            if (block) return 0;
            typedef int(__thiscall * AmmoAvail)(BYTE*, int);
            return ((AmmoAvail)((BYTE*)g + 0x16A580))(w, 0) ? 1 : 0;
        }
        return 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}

int reload_patch() {   // 1 = applicata ora, 0 = niente da fare, -1 = codice diverso
    static int bad_logged = 0;
    HMODULE g = GetModuleHandleA("gamex86.dll");
    if (!g) return 0;
    BYTE* a = (BYTE*)g + 0x16CBF0;
    static const BYTE orig[6] = {0x8B, 0x81, 0xC8, 0x04, 0x00, 0x00};   // mov eax, [ecx+0x4C8]
    BYTE jmp[6] = {0xE9, 0, 0, 0, 0, 0x90};
    int32_t rel = (int32_t)((BYTE*)&should_reload_hook - (a + 5));
    memcpy(jmp + 1, &rel, 4);
    __try {
        if (memcmp(a, jmp, 6) == 0) return 0;
        if (memcmp(a, orig, 6) != 0) return bad_logged++ ? 0 : -1;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return bad_logged++ ? 0 : -1; }
    DWORD old;
    if (!VirtualProtect(a, 6, PAGE_EXECUTE_READWRITE, &old)) return -1;
    memcpy(a, jmp, 6);
    VirtualProtect(a, 6, old, &old);
    FlushInstructionCache(GetCurrentProcess(), a, 6);
    return 1;
}

bool bytes_at(uintptr_t a, const char* hex) {
    const BYTE* p = (const BYTE*)a;
    for (const char* h = hex; h[0] && h[1]; h += 2) {
        unsigned v;
        sscanf(h, "%2x", &v);
        if (*p++ != (BYTE)v) return false;
    }
    return true;
}


bool sig_ok(uintptr_t a, const char* hex) { return a && hex && hex[0] && bytes_at(a, hex); }

void init() {
    HMODULE exe = GetModuleHandleW(nullptr);
    if ((uintptr_t)exe != 0x400000) { logf("mohaa: exe a %p, non a 0x400000: niente accesso al motore", exe); return; }
    __try {
        // versione: Cbuf_AddText e Sys_QueEvent dove li mette ciascuna
#ifdef PCVR_AA_ONLY
        // release di Allied Assault (CMake PCVR_AA_ONLY): Spearhead non ancora pronto, non riconosciuto (e la VR spenta
        // in config.cpp)
        for (const ExeAddrs* e : {&AA})
#else
        for (const ExeAddrs* e : {&AA, &SH})
#endif
            if (sig_ok(e->cbuf, e->cbuf_sig) && sig_ok(e->queevent, e->queevent_sig)) { X = e; break; }
        if (!X) { logf("mohaa: exe non riconosciuto (ne' Allied Assault ne' Spearhead): niente accesso al motore"); return; }
        const ExeAddrs& e = *X;
        // Cbuf_AddText(const char*): mov edx,[esp+4]; push esi; push edi; mov edi,edx; or ecx,-1
        bool cb = sig_ok(e.cbuf, e.cbuf_sig);
        // CL_AdjustAngles: fstp [cl.viewangles+4] / [cl.viewangles]
        bool va = sig_ok(e.va_site1, e.va_sig1) && sig_ok(e.va_site2, e.va_sig2);
        // CL_KeyMove: push in_forward / in_back, in_moveright / in_moveleft
        bool km = true;
        for (int i = 0; i < 4; i++) km = km && sig_ok(e.km_site[i], e.km_sig[i]);
        // CL_KeyState: frame_msec
        bool fm = sig_ok(e.fm_site, e.fm_sig);
        // r_nocull = ri.Cvar_Get(...) in R_Register
        bool nc = sig_ok(e.nc_site1, e.nc_sig1) && sig_ok(e.nc_site2, e.nc_sig2);
        // Sys_QueEvent: mov ecx,[eventHead]; mov edx,[eventTail]
        bool qe = sig_ok(e.queevent, e.queevent_sig);
        // funzione che legge la posizione del mouse del client: mov ecx,[cursore] ... mov edx,[cursore+4]
        bool cu = sig_ok(e.cu_site1, e.cu_sig1) && sig_ok(e.cu_site2, e.cu_sig2);
        if (cu) cursor = (int*)e.cursor;
        if (sig_ok(e.ter_site1, e.ter_sig1) && sig_ok(e.ter_site2, e.ter_sig2) && (!e.ter_site3 || sig_ok(e.ter_site3, e.ter_sig3)))
            ter_cull = (CVar**)e.ter_cull;
        nodecull_ok = sig_ok(e.nodecull_site, e.nodecull_sig);
        if (sig_ok(e.ce_site, e.ce_sig)) cur_entity = e.cur_entity;
        if (cb) Cbuf_AddText = (void (*)(const char*))e.cbuf;
        if (qe) Sys_QueEvent = (void (*)(int, int, int, int, int, void*))e.queevent;
        if (va) viewangles = (float*)e.viewangles;
        if (km) {
            k_forward = (KButton*)e.k_forward; k_back = (KButton*)e.k_back;
            k_right = (KButton*)e.k_right; k_left = (KButton*)e.k_left;
        }
        if (fm) frame_msec = (int*)e.frame_msec;
        if (nc) r_nocull = (CVar**)e.r_nocull;
        g_fr_var = e.fr_var; g_fr_ret = e.fr_site + 5;
        ok = cb && va;
        logf("mohaa: motore (%s): Cbuf_AddText %d, Sys_QueEvent %d, cl.viewangles %d, pulsanti di movimento %d, frame_msec %d, r_nocull %d, cursore %d, ter_cull %d, nodi %d, entita' del draw %d",
             e.name, cb, qe, va, km, fm, nc, cu, ter_cull != nullptr, nodecull_ok, cur_entity != 0);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        logf("mohaa: motore non riconosciuto (eccezione leggendo l'exe)");
    }
}

void key(int k, bool down) {
    if (Sys_QueEvent) Sys_QueEvent(0, SE_KEY, k, down ? 1 : 0, 0, nullptr);
}
void mouse(int dx, int dy) {
    if (Sys_QueEvent && (dx || dy)) Sys_QueEvent(0, SE_MOUSE, dx, dy, 0, nullptr);
}

void cmd(const char* text) {
    if (!Cbuf_AddText) return;
    if (!strncmp(text, "reload", 6)) reload_t = GetTickCount64();
    std::string s = text;
    if (s.empty() || s.back() != '\n') s += '\n';
    Cbuf_AddText(s.c_str());
}
}  // namespace eng

// ------------------------------------------------------------------------------------------------------------
// Vista del gioco. La WORLD dei draw del BSP e' la matrice di vista (Quake 3 -> telecamera OpenGL). Si cerca una volta
// (dopo i primi fotogrammi in partita) dove il renderer tiene questa matrice nella memoria dell'exe
// (backEnd.viewParms.world.modelMatrix): da li' ogni draw sa la vista del fotogramma corrente.
struct ViewFinder {
    std::vector<vm::Mat4> frame_worlds;   // WORLD dei draw del mondo nel fotogramma
    std::vector<uintptr_t> cand;
    std::vector<unsigned> hits;
    unsigned frames_checked = 0, world_draws = 0;
    uintptr_t addr = 0;
    int scans = 0;
    bool known_tried = false;
} VF;

vm::Mat4 g_view = vm::Mat4::identity();   // vista del gioco (mondo -> telecamera OpenGL) del fotogramma corrente
bool g_have_view = false;
vm::Mat4 g_last_mode = vm::Mat4::identity();
bool g_have_mode = false;

bool same12(const float* a, const float* b) { return memcmp(a, b, 12 * sizeof(float)) == 0; }

int scan_floats(const float* want, uintptr_t* out, int max) {
    // .data/.bss dell'exe
    if (!eng::X) return 0;
    uintptr_t lo = eng::X->data_lo, hi = eng::X->data_lo + eng::X->data_size + 1;
    int n = 0;
    __try {
        for (uintptr_t a = lo; a + 64 <= hi && n < max; a += 4)
            if (*(const float*)a == want[0] && same12((const float*)a, want)) out[n++] = a;
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return n;
}

// prove: coppie (a, b) consecutive, come int o come float (bit 0 dell'indirizzo = float)
int find_pairs(float a, float b, uintptr_t* out, int max) {
    if (!eng::X) return 0;
    uintptr_t lo = eng::X->data_lo, hi = eng::X->data_lo + eng::X->data_size + 1;
    int n = 0, ia = (int)a, ib = (int)b;
    __try {
        for (uintptr_t p = lo; p + 8 <= hi && n < max; p += 4) {
            const int* q = (const int*)p;
            const float* f = (const float*)p;
            if (q[0] == ia && q[1] == ib && (ia || ib)) out[n++] = p;
            else if (f[0] == a && f[1] == b && (a != 0 || b != 0)) out[n++] = p | 1;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return n;
}

// prove: istantanea della memoria dei dati e confronto (posti che cambiano di dx, con il successivo di dy)
std::vector<BYTE> g_snap;
int diff_scan(const BYTE* old, float dx, float dy, uintptr_t* out, int max) {
    if (!eng::X) return 0;
    uintptr_t lo = eng::X->data_lo, hi = eng::X->data_lo + eng::X->data_size + 1;
    int n = 0;
    __try {
        for (uintptr_t p = lo; p + 8 <= hi && n < max; p += 4) {
            const int* q = (const int*)p; const int* o = (const int*)(old + (p - lo));
            const float* f = (const float*)p; const float* of = (const float*)(old + (p - lo));
            if (q[0] - o[0] == (int)dx && q[1] - o[1] == (int)dy && (dx != 0 || dy != 0)) out[n++] = p;
            else if (fabsf((f[0] - of[0]) - dx) < 0.01f && fabsf((f[1] - of[1]) - dy) < 0.01f && (dx != 0 || dy != 0) &&
                     fabsf(f[0]) < 1e6f && fabsf(f[1]) < 1e6f) out[n++] = p | 1;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return n;
}
bool copy_region(BYTE* dst) {
    if (!eng::X) return false;
    __try { memcpy(dst, (const void*)eng::X->data_lo, eng::X->data_size); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
void static_snap(bool take, float dx, float dy) {
    if (take) {
        if (!eng::X) return;
        g_snap.resize(eng::X->data_size);
        logf("mohaa: (prova) istantanea della memoria %s", copy_region(g_snap.data()) ? "presa" : "fallita");
        return;
    }
    if (g_snap.empty()) return;
    uintptr_t out[64];
    int n = diff_scan(g_snap.data(), dx, dy, out, 64);
    std::string l;
    for (int i = 0; i < n; i++) { char t[24]; sprintf(t, " %08X%s", (unsigned)(out[i] & ~1u), (out[i] & 1) ? "f" : "i"); l += t; }
    logf("mohaa: (prova) cambiati di %.1f %.1f: %d posti:%s", dx, dy, n, l.c_str());
}

// Indirizzo trovato in tutte le prove (m1l1, m1l2a, m2l1, m5l1a): backEnd.viewParms.world.modelMatrix. Si prova
// per primo (confermato dai draw del mondo come i posti trovati con la ricerca).
#define VF_KNOWN (eng::X ? eng::X->vf_known : 0x137F53C)

void vf_seed_known() {
    VF.cand.assign(1, VF_KNOWN);
    VF.hits.assign(1, 0);
    VF.frames_checked = 0;
    VF.world_draws = 0;
    logf("mohaa: matrice di vista: provo l'indirizzo noto %08X", (unsigned)VF_KNOWN);
}

void vf_scan(const std::vector<vm::Mat4>& ms) {
    VF.cand.clear();
    VF.hits.clear();
    VF.scans++;
    uintptr_t found[32];
    int n = 0;
    for (const auto& m : ms) n += scan_floats(&m.m[0][0], found + n, 32 - n);
    VF.cand.assign(found, found + n);
    VF.hits.assign(VF.cand.size(), 0);
    VF.frames_checked = 0;
    VF.world_draws = 0;
    std::string s;
    for (auto a : VF.cand) { char b[16]; sprintf(b, " %08X", (unsigned)a); s += b; }
    if (VF.scans <= 5 || VF.scans % 50 == 0)
        logf("mohaa: matrice di vista cercata nella memoria dell'exe (%d matrici, ricerca %d): %d posti%s", (int)ms.size(),
             VF.scans, (int)VF.cand.size(), s.c_str());
}

// matrice di vista corrente dalla memoria (se trovata)
bool vf_read(vm::Mat4& out) {
    if (!VF.addr) return false;
    memcpy(out.m, (const void*)VF.addr, sizeof(out.m));
    return true;
}

// dalla vista: avanti/destra/su nel mondo di Quake 3; imbardata e beccheggio come gli angoli del gioco (gradi)
struct ViewAxes { vm::Vec3 f, r, u; float yaw, pitch; };
ViewAxes axes_of(const vm::Mat4& w) {
    ViewAxes a;
    a.r = {w.m[0][0], w.m[1][0], w.m[2][0]};
    a.u = {w.m[0][1], w.m[1][1], w.m[2][1]};
    a.f = {-w.m[0][2], -w.m[1][2], -w.m[2][2]};
    a.yaw = atan2f(a.f.y, a.f.x) * DEG;
    a.pitch = -asinf((std::max)(-1.0f, (std::min)(1.0f, a.f.z))) * DEG;
    return a;
}
float dot(const vm::Vec3& a, const vm::Vec3& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }

// ------------------------------------------------------------------------------------------------------------
// Corpo e mira con la mano. Il corpo ha un'imbardata nel mondo del gioco (gradi di Quake 3, + = a sinistra), che cambia
// solo con la levetta destra. body_transform porta lo spazio della telecamera del gioco (sinistrorso) nello spazio del
// corpo: cosi' negli occhi il mondo e' fermo qualunque cosa faccia la vista del gioco (mira, rinculo, inclinazione).
struct Aim {
    bool init = false;
    float body_yaw = 0;           // gradi, mondo del gioco
    bool active = false;          // body_transform attiva in questo fotogramma
    float tgt_yaw = 0, tgt_pitch = 0;   // direzione voluta nel mondo del gioco (gradi)
    bool have_tgt = false;
    int big_turn = 0;             // fotogrammi di fila con la vista del gioco a piu' di 60 gradi dalla mira
    bool head_aim = false;        // vista del gioco dalla testa (nessuna arma in mano)
    int no_follow = 0;            // fotogrammi in cui la vista del gioco non segue la mira (telecamera del gioco)
    int tgt_jump = 0;             // fotogrammi di tolleranza dopo un salto della mira voluta
    int frames_2d = 0;            // fotogrammi senza mondo di fila
    float hand_pitch_dbg = 0;     // (prova) beccheggio voluto dalla mano prima dell'inversione del cannone
} A;
bool mg_mounted();   // sulla mitragliatrice fissa (sotto)
bool mg_cine();      // ... del mezzo, durante una scena con un'altra telecamera
bool tank_on();      // alla guida del carro armato (sotto)
extern bool g_sh_turret; // Spearhead: seduti su un'arma fissa di un mezzo (cannone antiaereo di t1l1)
// Spearhead: arma fissa a terra presa per la maniglia (cubo): da quando si stringe la maniglia si resta esattamente
// dove si era, qualunque cosa faccia la telecamera del gioco (corpo fermo nel mondo in g_sh_anchor)
extern bool g_sh_ground_mount;
extern int g_sh_drop;   // fotogrammi in cui l'arma a terra lasciata va giu' prima della discesa
extern vm::Vec3 g_sh_anchor;
void tank_reset();
void tank_pos_log();
void tank_write_aim();
bool tank_eye_off(float view_yaw, vm::Vec3& o);
void mg_write_aim();
bool mg_aim_direct();
void mg_body_offset(vm::Mat4& b, const vm::Mat4& view);

vm::Mat4 body_from_view(const vm::Mat4& view) {
    ViewAxes a = axes_of(view);
    float y = A.body_yaw * RAD;
    vm::Vec3 fb{cosf(y), sinf(y), 0}, rb{sinf(y), -cosf(y), 0}, ub{0, 0, 1};
    const vm::Vec3* ca[3] = {&a.r, &a.u, &a.f};   // assi della telecamera sinistrorsa (x destra, y su, z avanti)
    const vm::Vec3* ba[3] = {&rb, &ub, &fb};
    vm::Mat4 b = vm::Mat4::identity();
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) b.m[i][j] = dot(*ca[i], *ba[j]);
    return b;
}

// posizione della telecamera nel mondo da una matrice di vista: -t * R^T
vm::Vec3 cam_pos(const vm::Mat4& v) {
    float p[3] = {0, 0, 0};
    for (int k = 0; k < 3; k++) for (int j = 0; j < 3; j++) p[k] -= v.m[3][j] * v.m[k][j];
    return {p[0], p[1], p[2]};
}
vm::Vec3 g_last_cam;
int g_noweapon = 0;   // fotogrammi 3D di fila senza il modello dell'arma
bool g_view_vf = false;   // g_view di questo fotogramma letta dalla memoria del renderer (non ripiego)
// la vista in memoria corrisponde ai draw del mondo dell'ultimo fotogramma (all'inizio del training resta un valore
// vecchio finche' la vista non cambia: allora si usa la matrice piu' frequente fra i draw)
bool g_vf_trusted = true;
bool g_vf_match = false;  // ... e in questo fotogramma
int g_vf_n = 0, g_mode_n = 0;   // draw del mondo con la vista in memoria / con la matrice piu' frequente
bool g_have_last_cam = false;
// vista dalla memoria al primo draw 3D: quando si viene colpiti (seminterrato di m1l2a, nemico che spara) in quel
// momento la memoria ha ancora l'orientamento di un modello (telecamera "a" 480 95 5 con il giocatore a 1902 4106
// -430; a fine fotogramma la memoria e' di nuovo giusta). Presa per vista, cambiava lo scarto vista-cl di 90 gradi:
// cl.viewangles girato, mira sospesa e corpo reinizializzato ogni 2 s mentre ti sparano (tests\hit4). Lontana dalla
// telecamera dell'ultimo fotogramma: si usa il ripiego (vista del fotogramma prima); a fine fotogramma la vista si
// prende dalla memoria se corrisponde ai draw del mondo (caricamenti, salti: un fotogramma di ripiego). Un controllo
// al primo draw del mondo non serve: la memoria ha la matrice del draw in corso, modello compreso
// Telecamera vera del fotogramma: tr.viewParms.or.origin del renderer (MOHAA.exe 0x131474C, letta anche dalla
// preparazione del terreno a 0x4D3648). Una matrice e' la vista solo se la sua telecamera e' li' (entro 4 unita').
// Serve perche' i pezzi di mappa mossi come entita' senza rotazione (bunker di m3l1b: 269 draw con origine 1696 -1268
// 320) hanno come WORLD la vista traslata: uguale alla memoria al loro draw e anche la piu' frequente. Presa per vista,
// l'orientamento era giusto ma la telecamera era a 50 m: niente cubi gialli alle mitragliatrici (prova dell'utente
// 13/12/2026, tests\mgcubi1..4), testa nel mondo, colpo dalla mano e passi veri spostati.
bool view_origin(vm::Vec3& o) {
    __try {
        if (!eng::X) return false;
        const float* f = (const float*)eng::X->view_origin;
        if (!std::isfinite(f[0]) || !std::isfinite(f[1]) || !std::isfinite(f[2])) return false;
        if (f[0] == 0 && f[1] == 0 && f[2] == 0) return false;
        o = vm::Vec3{f[0], f[1], f[2]};
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
// 1 = la telecamera di m e' quella vera, 0 = no, -1 = non si sa (telecamera vera non leggibile)
int view_is_camera(const vm::Mat4& m) {
    vm::Vec3 o;
    if (!view_origin(o)) return -1;
    vm::Vec3 c = cam_pos(m);
    float dx = c.x - o.x, dy = c.y - o.y, dz = c.z - o.z;
    return dx * dx + dy * dy + dz * dz < 4.0f * 4.0f ? 1 : 0;
}
bool vf_read_view(vm::Mat4& m) {
    if (!vf_read(m)) return false;
    int vc = view_is_camera(m);
    if (vc >= 0) return vc == 1;
    if (!g_have_last_cam) return true;
    vm::Vec3 c = cam_pos(m);
    float dx = c.x - g_last_cam.x, dy = c.y - g_last_cam.y, dz = c.z - g_last_cam.z;
    return dx * dx + dy * dy + dz * dz < 128.0f * 128.0f;
}
// Vista del fotogramma dal backend del renderer: backEnd.viewParms.world.modelMatrix (0x137F394; la matrice del BSP sta
// anche in tr.viewParms.world.modelMatrix 0x131447C e, al draw del BSP, nella memoria VF 0x137F53C = backEnd.or:
// ricerca in tests\ruote10; 0x1314804 dedotto dall'origine 0x131474C era sbagliato). E' ferma per tutta la scena, mentre la memoria
// VF al primo draw ha ancora la matrice del modello in disegno: col ripiego (vista del fotogramma prima) i modelli
// disegnati prima del BSP avevano negli occhi una vista diversa dai draw dopo. Camion Opel di m4l2 (prova dell'utente
// 13/12/2026, tests\ruote1..8): il draw 0 e' tutte le ruote con una texture chiara 16x16, ridisegnate subito dopo
// con le texture vere (stessi vertici e matrici): nel 2D le vere le coprono (profondita' uguale), negli occhi i bordi
// bianchi spuntavano fuori. Usata solo se nei fotogrammi prima era uguale alla WORLD del BSP (g_bev_ok).
int g_bev_ok = 0;
bool bev_read(vm::Mat4& m) {
    if (!eng::X) return false;
    __try { memcpy(m.m, (const void*)eng::X->backend_view, sizeof(m.m)); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    for (int i = 0; i < 16; i++) if (!std::isfinite((&m.m[0][0])[i])) return false;
    return true;
}
// vista per il primo draw 3D del fotogramma: backend (se confermato), memoria VF, ripiego
void view_fallback();
extern int g_frame_no;
extern bool g_portal_now;
// Cielo a portale (Spearhead t1l1): i primi draw sono della miniatura e la vista del backend e' quella del portale
// (telecamera altrove). Il ripiego era la vista del fotogramma prima: col paracadute che oscilla e la vista del gioco
// che segue la testa, la miniatura (campi, strada) traballava rispetto al mondo vero (alberi), anche a testa ferma
// (prova dell'utente 18/12/2026). La vista vera di questo fotogramma ha la stessa rotazione del portale e la
// telecamera in tr.viewParms.or.origin: la si ricostruisce subito.
bool g_portal_view = false;
int g_portal_view_chk = 0;
bool portal_frame_view(vm::Mat4& m) {
    vm::Vec3 o;
    static const bool off = (getenv)("PCVR_NO_PORTAL_VIEW") != nullptr;   // prova: comportamento di prima
    if (off || !g_portal_now || !bev_read(m) || !view_origin(o)) return false;
    for (int j = 0; j < 3; j++) m.m[3][j] = -(o.x * m.m[0][j] + o.y * m.m[1][j] + o.z * m.m[2][j]);
    return view_is_camera(m) == 1;
}
void take_frame_view() {
    vm::Mat4 m;
    if (getenv("PCVR_VIEW_LOG") && g_frame_no % 30 == 0) {   // prova: telecamera vera, backend e memoria al primo draw
        vm::Vec3 o{}, cb{}, cv{};
        bool ho = view_origin(o), hb = bev_read(m);
        if (hb) cb = cam_pos(m);
        vm::Mat4 v; bool hv = vf_read(v);
        if (hv) cv = cam_pos(v);
        logf("mohaa: (prova) primo draw: origine vera %d %.1f %.1f %.1f, backend %d %.1f %.1f %.1f (%d), memoria %d %.1f %.1f %.1f (%d), bev_ok %d",
             ho, o.x, o.y, o.z, hb, cb.x, cb.y, cb.z, hb ? view_is_camera(m) : -2, hv, cv.x, cv.y, cv.z, hv ? view_is_camera(v) : -2, g_bev_ok);
    }
    g_portal_view = false;
    if (g_bev_ok > 0 && bev_read(m) && view_is_camera(m) == 1) { g_view = m; g_have_view = true; g_view_vf = true; return; }
    if (portal_frame_view(m)) { g_view = m; g_have_view = true; g_view_vf = true; g_portal_view = true; g_portal_view_chk = 0; return; }
    if (g_vf_trusted && vf_read_view(m)) { g_view = m; g_have_view = true; g_view_vf = true; return; }
    view_fallback();
}
// a un draw del BSP con la vista vera (WORLD = memoria VF, telecamera vera): il backend e' uguale?
extern int g_frame_no;
void bev_check(const vm::Mat4& W) {
    static int last_frame = -1, said = 0;
    if (last_frame == g_frame_no) return;
    vm::Mat4 m, b;
    if (!vf_read(m) || !same12(&m.m[0][0], &W.m[0][0]) || view_is_camera(m) != 1) return;
    last_frame = g_frame_no;
    bool eq = bev_read(b) && same12(&b.m[0][0], &W.m[0][0]);
    if (eq) { if (g_bev_ok < 1000) g_bev_ok++; if (g_bev_ok == 1 && said++ < 3) logf("mohaa: vista del backend (0x137F394) = vista del BSP: usata dal primo draw"); }
    else { if (g_bev_ok > 0 && said++ < 6) logf("mohaa: vista del backend diversa da quella del BSP: non usata"); g_bev_ok = 0; }
}

// Ripiego quando la memoria al primo draw non e' la vista (ha la matrice del modello in disegno): la vista confermata
// del fotogramma prima, non la matrice piu' frequente. Stanza di m2l2a (prova dell'utente 12/12/2026, tests\bianco*):
// primo draw un modello e matrice piu' frequente quella di un modello in scala 0,008 (19 draw contro i 13 del BSP):
// occhi fuori dalla stanza, tutto del colore della nebbia. La piu' frequente resta l'ultimo ripiego.
vm::Mat4 g_prev_view = vm::Mat4::identity();
bool g_have_prev_view = false;
void view_fallback() {
    if (g_have_prev_view) g_view = g_prev_view;
    else if (g_have_mode) g_view = g_last_mode;
    else return;
    g_have_view = true;
}

// La telecamera del gioco sta sugli occhi del modello del soldato, che si piega con la mira: abbassando la mira va
// avanti, alzandola indietro (tests\posa2, training, in piedi: unita' rispetto alla mira orizzontale, lungo la
// direzione orizzontale della vista e in su). Con la mira della mano il mondo si muoveva con la mano: si tolgono questi
// spostamenti, cosi' l'origine del corpo resta ferma.
struct EyeShift { float pitch, fwd, up; };
const EyeShift g_eye_shift[] = {
    {-90, -9.6f, -3.0f}, {-78.86f, -8.7f, -2.4f}, {-68.8f, -7.7f, -1.8f}, {-58.77f, -6.7f, -1.3f}, {-48.77f, -5.6f, -0.9f},
    {-38.81f, -4.5f, -0.6f}, {-28.89f, -3.4f, -0.3f}, {-19.0f, -2.3f, -0.1f}, {-9.14f, -1.2f, 0}, {0.7f, 0, 0},
    {10.52f, 2.3f, -0.1f}, {20.32f, 4.5f, -0.3f}, {30.12f, 6.7f, -0.7f}, {39.9f, 8.9f, -1.2f}, {49.7f, 11.0f, -1.9f},
    {59.5f, 13.1f, -2.8f}, {69.31f, 15.1f, -3.7f}, {79.14f, 17.0f, -4.9f}, {90, 19.0f, -6.3f}};

// accovacciati lo spostamento e' circa il 59% (tests\posa4); la scala passa da 1 a 0.59 in ~0.3 s, come la telecamera
float g_eye_scale = 1;
const float EYE_SCALE_CROUCH = 0.59f;

void eye_shift(float pitch, float& fwd, float& up) {
    const int n = sizeof(g_eye_shift) / sizeof(g_eye_shift[0]);
    if (pitch <= g_eye_shift[0].pitch) { fwd = g_eye_shift[0].fwd; up = g_eye_shift[0].up; return; }
    for (int i = 1; i < n; i++) {
        if (pitch <= g_eye_shift[i].pitch) {
            const EyeShift &a = g_eye_shift[i - 1], &b = g_eye_shift[i];
            float t = (pitch - a.pitch) / (b.pitch - a.pitch);
            fwd = a.fwd + (b.fwd - a.fwd) * t;
            up = a.up + (b.up - a.up) * t;
            return;
        }
    }
    fwd = g_eye_shift[n - 1].fwd; up = g_eye_shift[n - 1].up;
}

// dallo spazio della telecamera del gioco allo spazio del corpo, con lo spostamento degli occhi del modello tolto
vm::Mat4 body_full(const vm::Mat4& view) {
    vm::Mat4 b = body_from_view(view);
    // scena con un'altra telecamera da saliti sulla jeep (collinetta di t2l2: il camion visto dal basso che salta dal
    // burrone, telecamera a 60 gradi verso l'alto): anche il beccheggio della telecamera del gioco davanti a te
    // (l'utente 25/12: "il gioco direziona lo sguardo del giocatore dove dovrebbe guardare"); occhi sulla telecamera
    if (mg_cine()) {
        ViewAxes a = axes_of(view);
        float y = A.body_yaw * RAD, p = a.pitch * RAD;
        vm::Vec3 fb{cosf(p) * cosf(y), cosf(p) * sinf(y), -sinf(p)}, rb{sinf(y), -cosf(y), 0};
        vm::Vec3 ub{sinf(p) * cosf(y), sinf(p) * sinf(y), cosf(p)};
        const vm::Vec3* ca[3] = {&a.r, &a.u, &a.f};
        const vm::Vec3* ba[3] = {&rb, &ub, &fb};
        for (int i = 0; i < 3; i++)
            for (int j = 0; j < 3; j++) b.m[i][j] = dot(*ca[i], *ba[j]);
        return b;
    }
    // sulla mitragliatrice la telecamera gira attorno al perno (niente spostamento degli occhi del modello) e il corpo
    // e' spostato in modo che le maniglie restino nelle mani al momento della salita
    if (mg_mounted()) { mg_body_offset(b, view); return b; }
    if (g_sh_ground_mount) {   // corpo fermo nel mondo: la telecamera del gioco sta dove la mette l'arma, tu resti li'
        float y = A.body_yaw * RAD;
        vm::Vec3 fb{cosf(y), sinf(y), 0}, rb{sinf(y), -cosf(y), 0};
        vm::Vec3 cp = cam_pos(view), d{cp.x - g_sh_anchor.x, cp.y - g_sh_anchor.y, cp.z - g_sh_anchor.z};
        b.m[3][0] = dot(d, rb); b.m[3][1] = d.z; b.m[3][2] = dot(d, fb);
        return b;
    }
    ViewAxes a = axes_of(view);
    if (tank_on()) {
        // carro: la telecamera del gioco sta 79 unita' (2 m) davanti al perno della torretta e gira con lei (tests\tank3:
        // 1,3 m di lato fra torretta a 70 e a 31 gradi). Gli occhi vanno sul perno, al centro della torretta
        vm::Vec3 o;
        if (tank_eye_off(a.yaw, o)) {
            float y = A.body_yaw * RAD;
            vm::Vec3 fb{cosf(y), sinf(y), 0}, rb{sinf(y), -cosf(y), 0};
            b.m[3][0] = dot(o, rb); b.m[3][1] = o.z; b.m[3][2] = dot(o, fb);
        }
        return b;
    }
    if (!C.eye_comp) return b;
    float fwd = 0, up = 0;
    eye_shift(a.pitch, fwd, up);
    fwd *= g_eye_scale; up *= g_eye_scale;
    float y = A.body_yaw * RAD, vy = a.yaw * RAD;
    vm::Vec3 fb{cosf(y), sinf(y), 0}, rb{sinf(y), -cosf(y), 0};
    vm::Vec3 o{cosf(vy) * fwd, sinf(vy) * fwd, up};   // spostamento della telecamera nel mondo
    // un punto alla telecamera finisce a +o nello spazio del corpo (l'origine del corpo e' la telecamera senza spostamento)
    b.m[3][0] = dot(o, rb); b.m[3][1] = o.z; b.m[3][2] = dot(o, fb);
    return b;
}

int g_walk_frame = -100000;   // ultimo fotogramma con la levetta del movimento inclinata (posa di corsa dell'arma)
// inversa di una trasformazione rigida (rotazione + traslazione, vettori riga)
vm::Mat4 rigid_inverse(const vm::Mat4& m) {
    vm::Mat4 r = vm::Mat4::identity();
    for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) r.m[i][j] = m.m[j][i];
    for (int j = 0; j < 3; j++) r.m[3][j] = -(m.m[3][0] * r.m[0][j] + m.m[3][1] * r.m[1][j] + m.m[3][2] * r.m[2][j]);
    return r;
}

// ------------------------------------------------------------------------------------------------------------
// Fotogramma (classificazione dei draw)
struct Frame {
    int sky = 0, world = 0, weapon = 0, cross = 0, hud = 0, sprites = 0, portal = 0;
} F, F_last;
// Cielo a portale (Spearhead t1l1, lancio col paracadute; prova dell'utente 18/12/2026, tests\sh_para1..4): terreno,
// paracadutisti e aerei lontani sono una scena in miniatura disegnata prima del mondo da un'altra telecamera (7326
// 7441 7120 mentre il giocatore e' a -4174 5476 1866; si muove circa 1/85 del giocatore), poi il gioco pulisce solo la
// profondita' e disegna il mondo vero. Con la testa e la distanza fra gli occhi in unita' del mondo vero la miniatura
// era vicina e si spostava muovendo la testa. Come il cielo: solo la rotazione della testa. I draw 3D prima di una
// pulizia della profondita' a meta' fotogramma (vista nel fotogramma prima) sono del portale.
bool g_portal_prev = false, g_portal_now = false;
// Sotto il giocatore ci sono anche pezzi del terreno vero (scala 1): con la miniatura ferma all'infinito i due
// scivolavano uno sull'altro muovendo la testa (tests\sh_para6). La miniatura si muove con la testa nella sua scala:
// rapporto fra lo spostamento della telecamera del portale (vista del backend al primo draw del portale) e quello
// della telecamera vera (tr.viewParms.or.origin), misurato mentre il giocatore si muove (paracadute: circa 1/81).
bool g_draw_portal = false;
float g_portal_scale = 0;   // 0 = non misurata: solo rotazione
int g_portal_scale_frame = -1;
vm::Vec3 g_portal_ref_p{}, g_portal_ref_m{};
bool g_portal_have_ref = false;
enum class Kind { Other, Sky, World, Weapon, Sprite } g_kind = Kind::Other;
// entita' traslate disegnate nel fotogramma (modello = WORLD * inversa della vista, senza rotazione): posizione
// disegnata della piattaforma sotto i piedi (carrozza del treno), per i passi veri; e prova PCVR_CAM_LOG
struct CamEnt { pcvr::vm::Vec3 p; int n; };
std::vector<CamEnt> g_cam_ents;
const bool g_cam_log_on = getenv("PCVR_CAM_LOG") != nullptr;
bool g_collect_ents = false;                    // passi veri su una piattaforma: raccogliere le entita' disegnate

// Billboard (alberi lontani, "deformVertexes autosprite2"): il motore gira ogni quadrato attorno al suo asse lungo
// perche' resti parallelo alla vista del gioco (che segue la mano). Riconosciuti dai vertici (QindieGL:
// pcvr::gl_last_positions): 4 vertici, normale = avanti del gioco senza la componente lungo l'asse. Per ogni occhio
// si gira il quadrato attorno al suo asse verso l'occhio (draw_eyes: WORLD cambiata, rimessa in after_eyes).
struct SpriteDraw {
    vm::Vec3 ctr, axis, fp;     // spazio della telecamera del gioco (OpenGL): centro, asse lungo, avanti del gioco
    D3DMATRIX world;            // WORLD del gioco
} g_spr;
vm::Vec3 v3add(const vm::Vec3& a, const vm::Vec3& b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
vm::Vec3 v3sub(const vm::Vec3& a, const vm::Vec3& b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
vm::Vec3 v3cross(const vm::Vec3& a, const vm::Vec3& b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
float v3len(const vm::Vec3& a) { return sqrtf(a.x * a.x + a.y * a.y + a.z * a.z); }
vm::Vec3 v3scale(const vm::Vec3& a, float k) { return {a.x * k, a.y * k, a.z * k}; }

bool sprite_check(const vm::Mat4& W, const float (*xyz)[3]) {
    vm::Vec3 c[4];
    for (int i = 0; i < 4; i++) {
        const float* p = xyz[i];
        for (int j = 0; j < 3; j++) (&c[i].x)[j] = p[0] * W.m[0][j] + p[1] * W.m[1][j] + p[2] * W.m[2][j] + W.m[3][j];
    }
    vm::Vec3 e01 = v3sub(c[1], c[0]), e12 = v3sub(c[2], c[1]);
    // quadrato: lati opposti uguali
    if (v3len(v3sub(v3sub(c[2], c[3]), e01)) > 0.01f * v3len(e01) + 0.01f) return false;
    vm::Vec3 n = v3cross(e01, e12);
    float ln = v3len(n);
    if (ln < 1e-3f) return false;
    n = v3scale(n, 1 / ln);
    const vm::Vec3 fwd{0, 0, -1};
    vm::Vec3 cand[2] = {e12, e01};
    if (v3len(e01) > v3len(e12)) { cand[0] = e01; cand[1] = e12; }   // prima il lato piu' lungo (come Quake 3)
    for (const vm::Vec3& e : cand) {
        vm::Vec3 a = v3scale(e, 1 / v3len(e));
        vm::Vec3 fp = v3sub(fwd, v3scale(a, dot(fwd, a)));
        float lf = v3len(fp);
        if (lf < 0.2f) continue;
        fp = v3scale(fp, 1 / lf);
        if (fabsf(dot(n, fp)) > 0.9995f) {
            g_spr.axis = a;
            g_spr.fp = fp;
            g_spr.ctr = v3scale(vm::Vec3{c[0].x + c[1].x + c[2].x + c[3].x, c[0].y + c[1].y + c[2].y + c[3].y,
                                         c[0].z + c[1].z + c[2].z + c[3].z}, 0.25f);
            return true;
        }
    }
    return false;
}
// Un quadrato qualsiasi (porta di m4l3: un lato per draw, 4 vertici, entita' con la sua WORLD) passa sprite_check
// quando per caso e' parallelo alla vista del gioco, cioe' secondo dove punta l'arma: veniva girato verso l'occhio e la
// porta si inclinava (prova dell'utente 13/12/2026, tests\porte7). Un billboard vero ha i vertici rifatti dal motore
// a ogni vista (deformVertexes) e passa sempre; i vertici di un modello restano uguali. Vertici che una volta non
// sono passati: mai piu' billboard (fino a 8192 quadrati, poi si ricomincia).
std::unordered_set<uint64_t> g_not_sprite;
uint64_t quad_key(const float (*xyz)[3]) {
    uint64_t h = 1469598103934665603ull;
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 3; j++) { uint32_t u; memcpy(&u, &xyz[i][j], 4); h = (h ^ u) * 1099511628211ull; }
    return h;
}
// Particelle (bolle d'aria nell'acqua di m3l1a, utente 16/12; tests\bolle2): piu' quadrati in un draw, ognuno parallelo
// al piano della telecamera del gioco (Quake 3: RB_AddQuadStamp con gli assi della vista). La telecamera del gioco
// segue la mano: le bolle erano girate verso l'arma e dalla testa si vedevano di sbieco. Riconosciute dai vertici
// (gruppi di 4 consecutivi, parallelogrammi, normale lungo z della telecamera); in on_eye (occhio sinistro, prima del
// primo ridisegno) ogni quadrato e' rifatto nel vertex buffer rivolto verso l'occhio, con lo stesso centro e lati.
struct PartDraw { bool on = false; int n = 0; vm::Mat4 W; } g_part;
std::unordered_set<uint64_t> g_not_part;
// Fumo di Spearhead (fumogeno verde nel fienile di t1l1, utente 18/12/2026, tests\sh_fumo1): quadrati gia' nelle
// coordinate del mondo (WORLD = vista del BSP), rifatti dal gioco a ogni fotogramma sugli assi della sua vista, che
// segue il visore: il fumo girava col visore. Ammessi anche con WORLD = vista, ma i vertici rifatti cambiano quando la
// vista gira: gli stessi vertici in due fotogrammi = geometria ferma della mappa (vetri, decalcomanie), mai particelle.
std::unordered_set<uint64_t> g_wpart_prev, g_wpart_cur;
int g_wpart_frame = -1;
uint64_t quad_key(const float (*xyz)[3]);
// tol: coseno minimo fra la normale e l'asse z della telecamera. Nelle coordinate del mondo 0.999999: i quadrati
// rifatti sugli assi della vista sono di fronte entro 1e-11 (fumo di Spearhead, sbuffi di m6l2a), un pezzo di mappa
// lo sarebbe solo per caso (tests\aa_orizz2)
bool particle_check(const vm::Mat4& W, const float (*xyz)[3], int n, float tol = 0.999f) {
    if (n < 4 || n % 4 != 0) return false;
    for (int q = 0; q < n; q += 4) {
        vm::Vec3 c[4];
        for (int i = 0; i < 4; i++) {
            const float* p = xyz[q + i];
            for (int j = 0; j < 3; j++) (&c[i].x)[j] = p[0] * W.m[0][j] + p[1] * W.m[1][j] + p[2] * W.m[2][j] + W.m[3][j];
        }
        // parallelogramma con i vertici in qualunque ordine (QindieGL: 0 1 3 2): il vertice opposto a 0 e' quello con
        // c0 + ck = somma degli altri due
        float s = (std::max)(v3len(v3sub(c[1], c[0])), (std::max)(v3len(v3sub(c[2], c[0])), v3len(v3sub(c[3], c[0]))));
        if (s < 1e-3f) return false;
        int opp = -1;
        for (int k = 1; k < 4; k++) {
            int a1 = k == 1 ? 2 : 1, a2 = 6 - k - a1;
            if (v3len(v3sub(v3add(c[0], c[k]), v3add(c[a1], c[a2]))) <= 0.01f * s + 0.01f) { opp = k; break; }
        }
        if (opp < 0) return false;
        int a1 = opp == 1 ? 2 : 1, a2 = 6 - opp - a1;
        vm::Vec3 nn = v3cross(v3sub(c[a1], c[0]), v3sub(c[a2], c[0]));
        float ln = v3len(nn);
        if (ln < 1e-6f || fabsf(nn.z) / ln < tol) return false;
    }
    return true;
}
// rifa i quadrati nel vertex buffer (posizioni = primi 3 float di ogni vertice, come in QindieGL) verso l'occhio
// eye (spazio della telecamera del gioco, OpenGL) con su = up dell'occhio
void particle_face(IDirect3DDevice9* dev, const vm::Vec3& eye, const vm::Vec3& up) {
    IDirect3DVertexBuffer9* vb = nullptr;
    UINT off = 0, stride = 0;
    if (FAILED(dev->GetStreamSource(0, &vb, &off, &stride)) || !vb) return;
    const float (*xyz)[3] = nullptr;
    int n = pcvr::gl_last_positions(&xyz);
    BYTE* p = nullptr;
    // inversa della parte 3x3 di WORLD (non sempre rigida: il bagliore lontano di m3l1a ha scala 14, e con la sola
    // trasposta diventava enorme e bianco, tests\omaha_bianco4)
    const vm::Mat4& W = g_part.W;
    float a00 = W.m[0][0], a01 = W.m[0][1], a02 = W.m[0][2], a10 = W.m[1][0], a11 = W.m[1][1], a12 = W.m[1][2],
          a20 = W.m[2][0], a21 = W.m[2][1], a22 = W.m[2][2];
    float det = a00 * (a11 * a22 - a12 * a21) - a01 * (a10 * a22 - a12 * a20) + a02 * (a10 * a21 - a11 * a20);
    if (fabsf(det) < 1e-9f) { vb->Release(); return; }
    float id = 1 / det;
    float inv[3][3] = {{(a11 * a22 - a12 * a21) * id, (a02 * a21 - a01 * a22) * id, (a01 * a12 - a02 * a11) * id},
                       {(a12 * a20 - a10 * a22) * id, (a00 * a22 - a02 * a20) * id, (a02 * a10 - a00 * a12) * id},
                       {(a10 * a21 - a11 * a20) * id, (a01 * a20 - a00 * a21) * id, (a00 * a11 - a01 * a10) * id}};
    if (n == g_part.n && stride >= 12 && SUCCEEDED(vb->Lock(off, (UINT)n * stride, (void**)&p, D3DLOCK_NOOVERWRITE))) {
        auto to_cam = [&](const float* v) {
            vm::Vec3 r;
            for (int j = 0; j < 3; j++) (&r.x)[j] = v[0] * W.m[0][j] + v[1] * W.m[1][j] + v[2] * W.m[2][j] + W.m[3][j];
            return r;
        };
        for (int q = 0; q < n; q += 4) {
            vm::Vec3 c[4], ctr{0, 0, 0};
            for (int i = 0; i < 4; i++) { c[i] = to_cam(xyz[q + i]); ctr = v3add(ctr, v3scale(c[i], 0.25f)); }
            vm::Vec3 f = v3sub(eye, ctr);
            float lf = v3len(f);
            if (lf < 1e-3f) continue;
            f = v3scale(f, 1 / lf);
            vm::Vec3 r = v3cross(up, f);
            float lr = v3len(r);
            if (lr < 1e-3f) continue;
            r = v3scale(r, 1 / lr);
            vm::Vec3 u = v3cross(f, r);
            for (int i = 0; i < 4; i++) {
                // offset dal centro nel piano della telecamera del gioco (x destra, y su) -> sugli assi verso l'occhio
                vm::Vec3 o = v3sub(c[i], ctr);
                vm::Vec3 w = v3add(ctr, v3add(v3scale(r, o.x), v3scale(u, o.y)));
                w = v3sub(w, vm::Vec3{W.m[3][0], W.m[3][1], W.m[3][2]});
                float* dst = (float*)(p + (size_t)(q + i) * stride);
                // riga per matrice (v' = v * M): modello = (telecamera - traslazione) * inversa
                for (int j = 0; j < 3; j++) dst[j] = w.x * inv[0][j] + w.y * inv[1][j] + w.z * inv[2][j];
            }
        }
        vb->Unlock();
    }
    vb->Release();
}
bool sprite_check_known(const vm::Mat4& W, const float (*xyz)[3]) {
    uint64_t k = quad_key(xyz);
    if (g_not_sprite.count(k)) return false;
    if (sprite_check(W, xyz)) return true;
    if (g_not_sprite.size() > 8192) g_not_sprite.clear();
    g_not_sprite.insert(k);
    return false;
}
st::HandInfo g_hand[2];
bool g_hand_ok[2] = {};
D3DMATRIX g_draw_view;           // VIEW del draw corrente (identita' in MOHAA, per sicurezza)

bool is_crosshair_vp(const D3DVIEWPORT9& vp, int bb_w, int bb_h) {
    float cx = vp.X + vp.Width * 0.5f, cy = vp.Y + vp.Height * 0.5f;
    return fabsf(cx - bb_w * 0.5f) < 3 && fabsf(cy - bb_h * 0.5f) < 3 && vp.Width <= 64 && vp.Height <= 64;
}

// ------------------------------------------------------------------------------------------------------------
// Comandi
// Azione: comando della console del gioco. "+comando" = tenuto (premuto/lasciato con il pulsante), altri = alla pressione;
// "alterna:+comando" = premere una volta lo tiene, la seconda lo lascia; "ricentra"; "nulla". Piu' comandi con ';'.
struct Action {
    enum Kind { None, Hold, Press, Toggle, Recenter, Key, Capture, RollCal, WeaponWheel } kind = None;
    std::string cmd;
    int key = 0;
};
int key_from_name(std::string n) {
    for (auto& c : n) c = (char)toupper((unsigned char)c);
    if (n == "ESC" || n == "ESCAPE") return 27;
    if (n == "INVIO" || n == "ENTER") return 13;
    if (n == "TAB") return 9;
    if (n == "SPAZIO" || n == "SPACE") return 32;
    if (n == "MOUSE1") return 181;
    if (n == "MOUSE2") return 182;
    if (n.size() == 1) return tolower((unsigned char)n[0]);
    return atoi(n.c_str());
}
Action parse_action(const std::string& s0) {
    Action a;
    std::string s = s0;
    if (s.empty() || s == "nulla" || s == "none") return a;
    if (s == "ricentra") { a.kind = Action::Recenter; return a; }
    if (s == "cattura") { a.kind = Action::Capture; return a; }
    if (s == "selezione_armi") { a.kind = Action::WeaponWheel; return a; }   // poligono con le armi (vedi draw_wheel)
    if (s == "tara_rollio") { a.kind = Action::RollCal; return a; }   // come il tasto di cattura (F11): occhi del visore
    if (s.rfind("alterna:", 0) == 0) { a.kind = Action::Toggle; a.cmd = s.substr(8); return a; }
    if (s.rfind("tasto:", 0) == 0) { a.kind = Action::Key; a.key = key_from_name(s.substr(6)); return a; }
    a.cmd = s;
    a.kind = s[0] == '+' ? Action::Hold : Action::Press;
    return a;
}

enum In { L_TRIG, R_TRIG, L_GRIP, R_GRIP, L_PRI, L_SEC, R_PRI, R_SEC, L_MENU, L_STICK, R_STICK, R_UP, R_DOWN,
          R_LEFT, R_RIGHT, N_IN };
const char* IN_KEY[N_IN] = {"l_trigger", "r_trigger", "l_grip", "r_grip", "l_primary", "l_secondary", "r_primary",
                            "r_secondary", "l_menu", "l_stick", "r_stick", "r_stick_up", "r_stick_down",
                            "r_stick_left", "r_stick_right"};
// predefiniti (vedi README; lista dei comandi del gioco: ui/BIND.SCR in Pak0.pk3): strato normale e strato con
// l'impugnatura sinistra tenuta ("alt_"). Levetta destra a sinistra/destra: nello strato normale gira il corpo; con
// un'azione alt_ definita, tenendo l'impugnatura sinistra fa quella e non gira.
const char* IN_DEF[N_IN] = {"+attacksecondary", "+attackprimary", "", "+use", "reload", "+scores",
                            "+moveup", "+movedown", "tasto:ESC", "tasto:ESC", "ricentra", "selezione_armi", "weapprev",
                            "", ""};
const char* IN_DEF_ALT[N_IN] = {"+leanleft", "", "", "+leanright", "holster", "cattura",
                                "useweaponclass grenade", "useweaponclass pistol", "loadgame quick", "uselast",
                                "savegame quick", "useweaponclass rifle", "useweaponclass smg",
                                "useweaponclass mg", "useweaponclass heavy"};
Action g_act[N_IN], g_act_alt[N_IN];
int g_layer = L_GRIP;

struct Ctl {
    bool prev[N_IN] = {};
    bool layer_at_press[N_IN] = {};
    bool grip_prev[2] = {};
    bool toggled[N_IN][2] = {};
    bool snap_armed = true;
    float rstick_hold = 0;
    float lstick_hold = 0;          // levetta sinistra premuta da (s)
    bool lstick_long = false;       // pressione lunga gia' usata (laser e puntino)
    bool both_sticks = false;       // levette premute insieme (taratura del rollio)
    bool recentered_this_hold = false;
    LARGE_INTEGER last{};
    float moving = 0, turning = 0;   // per la vignettatura
    float fwd = 0, side = 0;         // movimento voluto (-1..1) rispetto alla vista del gioco
    bool walk_auto = false;          // comando di camminata tenuto da noi
    unsigned cmds = 0;
} K;

void load_cfg() {
    C.sky_infinite = ini("sky_infinite", "1") != "0";
    C.nocull = ini("nocull", "1") != "0";
    C.cull_head = ini("cull_head", "1") != "0";
    C.eye_comp = ini("eye_compensation", "1") != "0";
    C.sprites = ini("billboards", "1") != "0";
    C.recenter_on_load = ini("recenter_on_load", "1") != "0";
    C.no_spread = ini("no_spread", "1") != "0";
    C.same_speed = ini("same_speed", "1") != "0";
    C.grenade_throw = ini("grenade_throw", "1") != "0";
    C.shot_from_hand = ini("shot_from_hand", "1") != "0";
    C.grenade_gain = ini_f("mohaa", "grenade_gain", C.grenade_gain);
    C.sleeve_hide = ini_f("mohaa", "sleeve_hide", C.sleeve_hide);
    C.arm_split = ini("arm_split", "0") != "0";
    C.arm_ik = ini("arm_ik", "1") != "0" || getenv("PCVR_ARM_IK");
    C.arms_orig_tex = ini("arms_orig_tex", "1") != "0";
    C.ctrl_marker = ini("controller_marker", "0") != "0" || getenv("PCVR_CTRL_MARKER");
    C.arm_shoulder = ini("arm_shoulder", "1") != "0";
    C.arm_shoulder_w = ini_f("mohaa", "arm_shoulder_w", C.arm_shoulder_w);
    C.arm_shoulder_drop = ini_f("mohaa", "arm_shoulder_drop", C.arm_shoulder_drop);
    C.arm_shoulder_back = ini_f("mohaa", "arm_shoulder_back", C.arm_shoulder_back);
    C.aim_hide_hold = ini_f("mohaa", "aim_hide_hold", C.aim_hide_hold);
    C.grip_roll = ini_f("mohaa", "grip_roll", C.grip_roll);
    C.trigger_hold_ms = (int)ini_f("mohaa", "trigger_hold_ms", (float)C.trigger_hold_ms);
    C.scope_stabilize = ini_f("mohaa", "scope_stabilize", C.scope_stabilize);
    C.melee_swing = ini_f("mohaa", "melee_swing", C.melee_swing);
    C.aim_deadzone = (std::max)(0.0f, (std::min)(3.0f, ini_f("mohaa", "aim_deadzone", C.aim_deadzone)));
    C.use_touch = ini_f("mohaa", "use_touch", C.use_touch ? 1.0f : 0.0f) != 0;
    C.roomscale = ini_f("mohaa", "roomscale", C.roomscale ? 1.0f : 0.0f) != 0;
    C.use_touch_reach = ini_f("mohaa", "use_touch_reach", C.use_touch_reach);
    C.laser_adjust = ini("laser_adjust", "0") != "0";
    C.calib_save = ini("calib_save", "1") != "0";
    C.calib = ini("calib", "0") != "0" || ((getenv)("PCVR_CALIB") && (getenv)("PCVR_CALIB")[0] == '1');
    C.mg_hands = ini("mg_hands", "1") != "0";
    {
        std::string z = ini("mg_zone", "");
        if (!z.empty()) sscanf_s(z.c_str(), "%f %f %f %f", &C.mg_zone[0], &C.mg_zone[1], &C.mg_zone[2], &C.mg_zone[3]);
        z = ini("mg_laser", "");
        if (!z.empty()) sscanf_s(z.c_str(), "%f %f", &C.mg_laser[0], &C.mg_laser[1]);
    }
    C.mg_jeep_stick = ini("mg_jeep_turn", "visore") == "levetta";
    C.mg_jeep_rifle = ini("mg_jeep_mode", "postazione") == "fucile";
    C.mg_jeep_speed = ini_f("mohaa", "mg_jeep_turn_speed", C.mg_jeep_speed);
    C.barrel_rest = ini("barrel_rest", "1") != "0";
    C.trigger_hold = ini("trigger_hold", "1") != "0";
    C.aim_continuous = ini("aim_continuous", "1") != "0";
    C.auto_muzzle = ini("auto_muzzle", "1") != "0";
    C.scope = ini("scope", "1") != "0";
    C.two_hands = (int)ini_f("mohaa", "two_hands", (float)C.two_hands);
    C.scope_zoom = (std::max)(1.0f, ini_f("mohaa", "scope_zoom", C.scope_zoom));
    C.scope_radius_cm = ini_f("mohaa", "scope_radius_cm", C.scope_radius_cm);
    C.scope_eye_cm = ini_f("mohaa", "scope_eye_cm", C.scope_eye_cm);
    C.scope_size = (int)ini_f("mohaa", "scope_size", (float)C.scope_size);
    {
        std::string sv = ini("scope_view", "fucile");
        C.scope_view = sv == "occhio_sinistro" ? 1 : sv == "occhio_destro" ? 2 : 0;
    }
    C.scope_lens_fov = (std::max)(5.0f, (std::min)(60.0f, ini_f("mohaa", "scope_lens_fov", C.scope_lens_fov)));
    C.scope_lens_cm = ini_f("mohaa", "scope_lens_cm", C.scope_lens_cm);
    C.binoculars = ini("binoculars", "1") != "0";
    C.pistol_hide_left = ini("pistol_hide_left", "1") != "0";
    C.auto_reload = ini("auto_reload", "1") != "0";
    C.tank_hand = ini("tank_hand", "1") != "0";
    C.tank_eye_drop = (std::max)(0.0f, (std::min)(200.0f, (float)atof(ini("tank_eye_drop", "0").c_str())));
    C.tank_ready_buzz = (std::max)(0.0f, (std::min)(1.0f, (float)atof(ini("tank_ready_buzz", "0.7").c_str())));
    C.binoc_scale = (std::max)(0.0f, (std::min)(3.0f, ini_f("mohaa", "binoc_scale", C.binoc_scale)));
    C.screen_fade = ini_f("mohaa", "screen_fade", C.screen_fade ? 1.0f : 0.0f) != 0;
    C.gasmask_fov = (std::max)(0.0f, (std::min)(75.0f, ini_f("mohaa", "gasmask_fov", C.gasmask_fov)));
    C.binoc_pitch = ini_f("mohaa", "binoc_pitch", C.binoc_pitch);
    C.binoc_lens_fov = (std::max)(0.0f, (std::min)(60.0f, ini_f("mohaa", "binoc_lens_fov", C.binoc_lens_fov)));
    C.binoc_lens_cm = ini_f("mohaa", "binoc_lens_cm", C.binoc_lens_cm);
    C.binoc_ipd_ratio = (std::max)(0.5f, (std::min)(2.0f, ini_f("mohaa", "binoc_ipd_ratio", C.binoc_ipd_ratio)));
    C.binoc_adjust = ini("binoc_adjust", "0") != "0";
    {
        std::string h = ini("binoc_hold", "");
        float a[3];
        if (sscanf(h.c_str(), "%f %f %f", &a[0], &a[1], &a[2]) == 3) memcpy(C.binoc_hold, a, sizeof(a));
    }
    C.unarmed_head = ini("unarmed_head_aim", "1") != "0";
    C.weapon_bob = ini("weapon_bob", "0") != "0";
    C.terrain_nocull = ini("terrain_nocull", "1") != "0";
    C.crosshair = ini("crosshair", "laser");
    C.laser_beam = ini_f("mohaa", "laser_beam", C.laser_beam);
    C.crosshair_distance = ini_f("mohaa", "crosshair_distance", C.crosshair_distance);
    C.crosshair_size = ini_f("mohaa", "crosshair_size", C.crosshair_size);
    C.aim_hand = ini("aim", "mano") != "levetta";
    {
        std::string g = ini("weapon_grip", "");   // impugnatura delle armi sconosciute
        if (!g.empty()) sscanf_s(g.c_str(), "%f %f %f %f", &C.grip[0], &C.grip[1], &C.grip[2], &C.grip_pitch);
        C.weapon_pitch_down = ini_f("mohaa", "weapon_pitch_down", C.weapon_pitch_down);
        C.sh_turret_invert = ini_f("mohaa", "sh_turret_invert", C.sh_turret_invert ? 1.0f : 0.0f) != 0;
        C.sh_turret_head_yaw = ini_f("mohaa", "sh_turret_head_yaw", C.sh_turret_head_yaw ? 1.0f : 0.0f) != 0;
    }
    C.weapon_scale = ini_f("mohaa", "weapon_scale", 1.0f);
    C.controllers = ini_raw("comandi", "enabled", "1") != "0";
    C.turn = ini_raw("comandi", "turn", "scatti");
    C.snap_deg = ini_f("comandi", "snap_degrees", C.snap_deg);
    C.turn_speed = ini_f("comandi", "turn_speed", C.turn_speed);
    C.pitch_speed = ini_f("comandi", "pitch_speed", C.pitch_speed);
    C.move_dir = ini_raw("comandi", "move_direction", "testa");
    C.deadzone = ini_f("comandi", "deadzone", C.deadzone);
    C.run_threshold = ini_f("comandi", "run_threshold", C.run_threshold);
    C.walk_cmd = ini_raw("comandi", "walk_command", "+speed");
    C.vignette_move = ini_f("comandi", "move_vignette", C.vignette_move);
    C.vignette_turn = ini_f("comandi", "turn_vignette", C.vignette_turn);
    C.recenter_hold = ini_f("comandi", "recenter_hold", C.recenter_hold);
    C.r_stick_tap = ini_raw("comandi", "r_stick_tap", C.r_stick_tap.c_str());
    C.log_input = ini_raw("comandi", "log", "0") == "1";
    std::string layer = ini_raw("comandi", "layer", "l_grip");
    g_layer = -1;
    for (int i = 0; i < N_IN; i++) if (layer == IN_KEY[i]) g_layer = i;
    for (int i = 0; i < N_IN; i++) {
        g_act[i] = parse_action(ini_raw("comandi", IN_KEY[i], IN_DEF[i]));
        std::string ak = std::string("alt_") + IN_KEY[i];
        g_act_alt[i] = parse_action(ini_raw("comandi", ak.c_str(), IN_DEF_ALT[i]));
    }
}

unsigned long long g_crouch_keys = 0;   // ingressi che tengono +movedown

// "+cmd" con un numero di tasto finto (300 + ingresso): Quake 3 tiene due tasti per pulsante e riconosce la ripetizione
void hold_cmd(const std::string& c, int in, bool down) {
    // piu' comandi separati da ';': ognuno con il suo + / -
    size_t s = 0;
    while (s <= c.size()) {
        size_t e = c.find(';', s);
        if (e == std::string::npos) e = c.size();
        std::string one = c.substr(s, e - s);
        while (!one.empty() && one[0] == ' ') one.erase(0, 1);
        if (!one.empty()) {
            char buf[160];
            if (one[0] == '+') snprintf(buf, sizeof(buf), "%c%s %d", down ? '+' : '-', one.c_str() + 1, 300 + in);
            else if (down) snprintf(buf, sizeof(buf), "%s", one.c_str());
            else buf[0] = 0;
            if (one == "+movedown") {   // accovacciato (per lo spostamento degli occhi del modello: eye_shift)
                if (down) g_crouch_keys |= 1ull << (in & 63); else g_crouch_keys &= ~(1ull << (in & 63));
            }
            if (buf[0]) { eng::cmd(buf); K.cmds++; if (C.log_input) logf("mohaa: comando '%s'", buf); }
        }
        s = e + 1;
    }
}

// "usa" toccando: impugnatura destra col braccio teso -> per qualche fotogramma la vista del gioco punta verso la
// mano (la traccia di "usa" parte dalla telecamera lungo la vista), poi si manda +use. Prima "usa" andava dove
// puntava l'arma (laser) o la testa, non dove si toccava la porta (richiesta dell'utente)
struct TouchUse {
    bool active = false, down = false, sent = false;
    int frames = 0;
} TU;

bool mg_near_any();
bool sh_handle_busy();
bool sh_ground_yaw(float& yaw);
float sh_ground_yaw0();
float sh_ground_pitch0();
void sh_dism_start();
vm::Vec3 body_to_world(const float* v, bool point);
vm::Vec3 world_dir_to_body(const vm::Vec3& v);
bool mg_veh_stick();
void opt_ingame(bool lstick);
bool opt_combo_used();   // la pressione lunga della levetta sinistra ha gia' aperto / chiuso le opzioni
int g_body_inits = 0;        // volte che il corpo e' stato inizializzato (caricamenti, livelli)
bool g_veh_reset = false;
bool g_pause_keep = false;    // pausa sulla .30 della jeep: al ritorno il corpo riprende g_pause_rel (gradi dalla jeep)
float g_pause_rel = 0;     // .30 della jeep: corpo da rimettere dritto nella jeep e ricentro (salita, livello ricaricato)
int g_mg_dism = 0;           // fotogrammi di compensazione dopo la discesa dalla mitragliatrice (passi veri fermi)
int g_mg_grace = 0;          // fotogrammi dopo una salita/discesa dalla mitragliatrice (mg_update)
bool g_hand_touch = false;   // mano destra su una superficie (touch_read, piu' sotto)
bool g_aim_hidden = false;   // laser e puntino nascosti (levetta sinistra tenuta); la misura del laser continua
bool touch_reach() {
    if (!C.use_touch || !g_hand_ok[1]) return false;
    float hq[4], hp[3];
    if (!st::head_pose(hq, hp)) return false;
    const float* p = g_hand[1].p;
    float dx = p[0] - hp[0], dy = p[1] - hp[1], dz = p[2] - hp[2];
    return sqrtf(dx * dx + dy * dy + dz * dz) > C.use_touch_reach;
}

void touch_use_update() {
    if (!TU.active) return;
    TU.frames++;
    if (TU.frames == 3) { eng::cmd("+use 352"); K.cmds++; TU.sent = true; }
    if (TU.sent && !TU.down && TU.frames >= 6) { eng::cmd("-use 352"); K.cmds++; TU.active = false; }
    if (TU.frames > 600) { if (TU.sent) eng::cmd("-use 352"); TU.active = false; }
}

void roll_calibrate();
void do_action(const Action& a, int in, bool layer, bool down, bool edge_down, bool edge_up) {
    switch (a.kind) {
    case Action::Hold: if (edge_down || edge_up) hold_cmd(a.cmd, in, down); break;
    case Action::Press: if (edge_down) hold_cmd(a.cmd, in, true); break;
    case Action::Toggle:
        if (edge_down) {
            bool& t = K.toggled[in][layer ? 1 : 0];
            t = !t;
            hold_cmd(a.cmd, in + (layer ? 20 : 0), t);
        }
        break;
    case Action::Recenter: if (edge_down) st::recenter(); break;
    case Action::Capture:
        if (edge_down) { logf("mohaa: cattura dal controller"); pcvr::capture::request(false); }
        break;
    case Action::RollCal:
        if (edge_down) roll_calibrate();
        break;
    case Action::WeaponWheel:   // aperto finche' la levetta e' tenuta (richiesta dell'utente)
        if (edge_down) wheel_toggle();
        if (edge_up) wheel_release();
        break;
    case Action::Key: if (edge_down || edge_up) eng::key(a.key, down); break;
    default: break;
    }
}

float dz(float v) {
    float a = fabsf(v);
    if (a < C.deadzone) return 0;
    return (v > 0 ? 1 : -1) * (a - C.deadzone) / (1 - C.deadzone);
}

// movimento analogico: frazione del fotogramma in cui i pulsanti in_forward... risultano premuti (CL_KeyState)
void write_move() {
    if (!eng::k_forward || !eng::frame_msec) return;
    int fm = *eng::frame_msec;
    if (fm <= 0 || fm > 200) fm = 11;
    auto put = [&](KButton* k, float f) {
        if (f <= 0.001f) return;
        unsigned ms = (unsigned)(f * fm + 0.5f);
        if (ms > k->msec) k->msec = ms;
    };
    put(eng::k_forward, K.fwd);
    put(eng::k_back, -K.fwd);
    put(eng::k_right, K.side);
    put(eng::k_left, -K.side);
}

// prove: controller finti (GAME hand ...) per qualche fotogramma
int g_test_frames = 0;

// Strappo del grilletto: premendo il grilletto la mano ruota un poco (a 11 m 1 grado = 19 cm), e il colpo parte al
// fotogramma del server dopo la pressione. Da quando il grilletto comincia a scendere (0.15) l'orientamento della mano
// destra resta quello di quel momento (arma, laser, mira) fino a 0.3 s dopo lo sparo (0.5), al massimo 0.6 s in tutto;
// lasciato prima di sparare: libero subito. [mohaa] trigger_hold = 0 lo toglie.
struct TrigHold {
    bool on = false, fired = false;
    float q[4] = {0, 0, 0, 1};
    ULONGLONG t0 = 0, tf = 0;
    float max_dev = 0, prev = 0;
} TH;

float quat_angle(const float* a, const float* b) {
    float d = fabsf(a[0] * b[0] + a[1] * b[1] + a[2] * b[2] + a[3] * b[3]);
    return 2 * acosf((std::min)(1.0f, d)) * DEG;
}

void two_hands_apply();
bool shot_seen_since(ULONGLONG t);
void grenade_track();
bool g_scope_close = false;   // occhio nel mirino (fotogramma prima; scope_update)
bool scope_weapon();
// mirino: l'ingrandimento moltiplica il tremolio della mano (6x: mezzo grado di mano = 3 gradi nel vetro). Filtro
// "one euro" sulla rotazione della mano destra con l'occhio nel mirino: fermi taglia a scope_stabilize Hz, nei movimenti
// veloci il taglio sale e il ritardo sparisce (prova dell'utente: "sparare con lo sniper e' frustrante, tutto trema")
void scope_stabilize() {
    static float sq[4];
    static float speed = 0;
    static bool on = false;
    static LARGE_INTEGER t_prev{};
    LARGE_INTEGER t, fr;
    QueryPerformanceCounter(&t); QueryPerformanceFrequency(&fr);
    float dt = t_prev.QuadPart ? (float)(t.QuadPart - t_prev.QuadPart) / (float)fr.QuadPart : 0.011f;
    t_prev = t;
    dt = (std::max)(0.001f, (std::min)(dt, 0.1f));
    st::HandInfo& h = g_hand[1];
    if (C.scope_stabilize <= 0 || !g_hand_ok[1] || !g_scope_close || !scope_weapon()) { on = false; return; }
    if (!on) {
        static int n = 0;
        if (n++ < 20) logf("mohaa: mirino: filtro del tremolio acceso (%.1f Hz)", C.scope_stabilize);
        memcpy(sq, h.q, sizeof sq); speed = 0; on = true; return;
    }
    float a_deg = quat_angle(sq, h.q);
    float sp = a_deg / dt;                                       // gradi al secondo (dal valore filtrato)
    float ad = 1 / (1 + 1 / (2 * 3.14159f * 1.0f * dt));         // velocita' filtrata a 1 Hz
    speed += (sp - speed) * ad;
    float fc = C.scope_stabilize + 0.08f * speed;                // 50 gradi/s: 5 Hz
    float al = 1 / (1 + 1 / (2 * 3.14159f * fc * dt));
    float d = sq[0] * h.q[0] + sq[1] * h.q[1] + sq[2] * h.q[2] + sq[3] * h.q[3];
    float sgn = d < 0 ? -1.0f : 1.0f;
    float n = 0;
    for (int k = 0; k < 4; k++) { sq[k] += (sgn * h.q[k] - sq[k]) * al; n += sq[k] * sq[k]; }
    n = 1 / sqrtf(n);
    for (int k = 0; k < 4; k++) { sq[k] *= n; h.q[k] = sq[k]; }
}

vm::Quat q_nlerp(vm::Quat a, vm::Quat b, float t);
// Zona morta della mira (richiesta dell'utente 16/12: "armi meno tremolanti se tremano un po' le mani"): la rotazione
// della mano destra data al gioco resta ferma finche' quella vera non se ne scosta di piu' di aim_deadzone gradi; oltre,
// la segue restando a aim_deadzone (niente scatto). Ferma, si riallinea piano alla mano vera (1 grado al secondo:
// il tremolio, piu' veloce, resta tagliato). Dopo le due mani (anche la canna fra le mani) e prima del mirino.
void aim_deadzone_apply() {
    static float hq[4];
    static bool on = false;
    static ULONGLONG t_prev = 0;
    ULONGLONG now = GetTickCount64();
    float dt = t_prev ? (std::min)(0.1f, (now - t_prev) / 1000.0f) : 0.011f;
    t_prev = now;
    st::HandInfo& h = g_hand[1];
    if (C.aim_deadzone <= 0 || !g_hand_ok[1]) { on = false; return; }
    if (!on) {
        memcpy(hq, h.q, sizeof hq); on = true;
        static int n = 0;
        if (n++ < 3) logf("mohaa: zona morta della mira %.2f gradi", C.aim_deadzone);
        return;
    }
    float a = quat_angle(hq, h.q);   // gradi
    if (a > 1e-4f) {
        float step = a > C.aim_deadzone ? a - C.aim_deadzone : (std::min)(a, 1.0f * dt);
        vm::Quat r = q_nlerp(vm::Quat{hq[0], hq[1], hq[2], hq[3]}, vm::Quat{h.q[0], h.q[1], h.q[2], h.q[3]}, step / a);
        hq[0] = r.x; hq[1] = r.y; hq[2] = r.z; hq[3] = r.w;
    }
    if (getenv("PCVR_DZ_LOG")) {
        static float last[4] = {0, 0, 0, 1};
        logf("mohaa: (prova) zona morta: mano vera a %.2f gradi da quella data, data mossa di %.3f gradi", quat_angle(hq, h.q), quat_angle(last, hq));
        memcpy(last, hq, sizeof last);
    }
    memcpy(h.q, hq, sizeof hq);
}

// Colpo col calcio della pistola (richiesta dell'utente 16/12). Nel gioco solo le pistole hanno il corpo a corpo
// (colt45.tik, p38.tik, silencedpistol.tik: secondary firetype melee, bulletrange 64 = ~1,6 m, danno 25, quiet); le
// altre armi no (non si cambiano le regole). Un colpo secco della mano destra con la pistola in mano (velocita' sopra
// melee_swing m/s, retta sugli ultimi 60 ms) fa "+attacksecondary"; per 0,4 s la vista del gioco (da cui parte il
// colpo) guarda il punto 40 cm piu' avanti della mano lungo il gesto: colpisce cio' che la mano va a colpire.
static bool gp_fit(const float* ts, const float* ps, int i0, int i1, float v[3]);
struct Melee {
    float t[16], p[16 * 3];
    int n = 0;
    ULONGLONG fired = 0, release = 0;
    bool down = false;
    vm::Vec3 target{0, 0, 0};   // spazio del corpo, metri
    vm::Vec3 hand{0, 0, 0}, dir{0, 0, 1};   // mano e direzione del gesto al colpo (corpo)
} MEL;
// colpo del gioco (GetMuzzlePosition) durante il colpo col calcio: parte 20 cm dietro la mano lungo il gesto, nella
// direzione del gesto (la portata del gioco, 64 unita', resta: ~1,4 m oltre la mano)
bool melee_ray(vm::Vec3& o, vm::Vec3& d) {
    if (!MEL.fired || GetTickCount64() - MEL.fired > 500) return false;   // il gioco colpisce 70-220 ms dopo il comando (melee1/2)
    o = v3sub(MEL.hand, v3scale(MEL.dir, 0.2f));
    d = MEL.dir;
    return true;
}
bool melee_aim(vm::Vec3& t) {
    if (!MEL.fired || GetTickCount64() - MEL.fired > 400) return false;
    t = MEL.target;
    return true;
}
void melee_update() {
    ULONGLONG now = GetTickCount64();
    if (MEL.down && now >= MEL.release) { hold_cmd("+attacksecondary", 41, false); MEL.down = false; }
    if (C.melee_swing <= 0 || !g_hand_ok[1] || !A.active) { MEL.n = 0; return; }
    static LARGE_INTEGER f{}, t0{};
    LARGE_INTEGER c;
    if (!f.QuadPart) { QueryPerformanceFrequency(&f); QueryPerformanceCounter(&t0); }
    QueryPerformanceCounter(&c);
    float ts = (float)(c.QuadPart - t0.QuadPart) / (float)f.QuadPart;
    const st::HandInfo& h = g_hand[1];
    if (MEL.n == 16) { memmove(MEL.t, MEL.t + 1, 15 * sizeof(float)); memmove(MEL.p, MEL.p + 3, 45 * sizeof(float)); MEL.n = 15; }
    MEL.t[MEL.n] = ts; memcpy(MEL.p + MEL.n * 3, h.p, 3 * sizeof(float)); MEL.n++;
    if (MEL.n < 4 || now - MEL.fired < 700 || !pistol_in_hand_now()) return;
    int i1 = MEL.n - 1, i0 = i1;
    while (i0 > 0 && MEL.t[i1] - MEL.t[i0 - 1] <= 0.06f) i0--;
    float v[3];
    if (!gp_fit(MEL.t, MEL.p, i0, i1, v)) return;
    float sp = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (sp < C.melee_swing) return;
    {   // non verso il corpo (pistola riportata indietro, per ricaricare o abbassarla): solo in avanti o di lato
        float hq[4], hp[3];
        if (st::head_pose(hq, hp)) {
            vm::Vec3 out{h.p[0] - hp[0], 0, h.p[2] - hp[2]};
            float ol = v3len(out);
            if (ol > 0.05f && (v[0] * out.x + v[2] * out.z) / (ol * sp) < -0.3f) return;
        }
    }
    MEL.fired = now; MEL.release = now + 100; MEL.down = true;
    MEL.target = vm::Vec3{h.p[0] + v[0] / sp * 0.4f, h.p[1] + v[1] / sp * 0.4f, h.p[2] + v[2] / sp * 0.4f};
    MEL.hand = vm::Vec3{h.p[0], h.p[1], h.p[2]};
    MEL.dir = vm::Vec3{v[0] / sp, v[1] / sp, v[2] / sp};
    hold_cmd("+attacksecondary", 41, true);
    st::haptic(1, 0.6f, 0.05f);
    logf("mohaa: colpo col calcio della pistola: mano a %.1f m/s, verso %.2f %.2f %.2f", sp, v[0] / sp, v[1] / sp, v[2] / sp);
}

void read_hands() {
    for (int i = 0; i < 2; i++) g_hand_ok[i] = st::hand(i, g_hand[i]) && g_hand[i].tracked;
    if (getenv("PCVR_LH_LOG") && g_frame_no % 60 == 0)
        logf("mohaa: (prova) mani per il gioco: sinistra levetta %.2f %.2f grilletto %.2f tasti %d%d%d; destra levetta %.2f %.2f grilletto %.2f tasti %d%d%d",
             g_hand[0].stick_x, g_hand[0].stick_y, g_hand[0].trigger, g_hand[0].primary, g_hand[0].secondary, g_hand[0].stick_click,
             g_hand[1].stick_x, g_hand[1].stick_y, g_hand[1].trigger, g_hand[1].primary, g_hand[1].secondary, g_hand[1].stick_click);
    if (g_hand_ok[1] && C.grip_roll != 0) {   // rollio tarato della mano destra (attorno al suo asse in avanti)
        st::HandInfo& h = g_hand[1];
        float roll = cfg().vr_left_handed ? -C.grip_roll : C.grip_roll;   // mancini: l'arma nella sinistra, rollio a specchio
        vm::Quat q = vm::qmul(vm::Quat{h.q[0], h.q[1], h.q[2], h.q[3]}, vm::quat_axis(0, 0, 1, roll * RAD));
        h.q[0] = q.x; h.q[1] = q.y; h.q[2] = q.z; h.q[3] = q.w;
    }
    grenade_track();
    two_hands_apply();
    melee_update();
    aim_deadzone_apply();
    scope_stabilize();
    if (!C.trigger_hold || !g_hand_ok[1]) { TH.on = false; return; }
    st::HandInfo& h = g_hand[1];
    ULONGLONG now = GetTickCount64();
    float prev = TH.prev; TH.prev = h.trigger;
    if (!TH.on) {
        if (h.trigger > 0.15f && h.trigger < 0.5f && prev <= 0.15f) {   // comincia a premere (non mentre lascia)
            TH.on = true; TH.fired = false; TH.t0 = now; TH.max_dev = 0;
            memcpy(TH.q, h.q, sizeof TH.q);
        }
        return;
    }
    if (!TH.fired && h.trigger >= 0.5f) { TH.fired = true; TH.tf = now; }
    float dev = quat_angle(TH.q, h.q);
    TH.max_dev = (std::max)(TH.max_dev, dev);
    // dopo lo sparo la mano si libera appena l'arma disegnata comincia l'animazione del colpo (l'animazione viene dal
    // server: il colpo e' gia' partito), al massimo 0,3 s dopo. Prima sempre 0,3 s: il laser restava fermo sul punto
    // del colpo mentre si spostava l'arma (prova dell'utente)
    bool end = (!TH.fired && h.trigger < 0.1f) || (TH.fired && (now - TH.tf > (ULONGLONG)C.trigger_hold_ms || shot_seen_since(TH.tf))) ||
               now - TH.t0 > 600;
    if (end) {
        static int n_log = 0;
        if (TH.fired && (n_log++ < 40 || getenv("PCVR_AIM_LOG")))
            logf("mohaa: grilletto: mano tenuta ferma %d ms, la mano vera si e' girata fino a %.1f gradi",
                 (int)(now - TH.t0), TH.max_dev);
        TH.on = false;
        return;
    }
    memcpy(h.q, TH.q, sizeof TH.q);
}

bool two_hands_held();
bool scope_weapon();
bool grenade_in_hand();
void laser_adjust_update(float stick_y, float dt);
void calib_update(const st::HandInfo& r, float dt);
void calib_draw(IDirect3DDevice9* dev, const float view[16], const float proj[16]);
void mg_controls(bool* in);
vm::Vec3 world_to_body(const vm::Vec3& w);
extern bool g_vehicle;
extern ULONGLONG g_fire_ms;
bool mg_mounted();
// Passi veri: spostandosi davvero nella stanza si spostava solo la vista; il personaggio (dove il gioco colpisce, da
// dove "usa" apre le porte) restava indietro (prova dell'utente: la porta "toccata" era a 3,8 m). Ora con la testa a
// piu' di 10 cm dal centro (in orizzontale) il personaggio cammina verso di lei; di quanto si e' mosso, tanto si sposta
// il riferimento del visore (shift_reference): la vista resta dov'e' e la testa torna al centro.
struct RoomScale {
    bool have = false, driving = false, blocked = false, said = false;
    vm::Vec3 W{};                  // origine del corpo nel mondo all'ultimo fotogramma (unita')
    int still = 0;
    float blk_x = 0, blk_z = 0;
    float moved = 0;               // metri percorsi (log)
    int ground = -1;               // entita' sotto i piedi all'ultimo fotogramma (-1 = nessuna / il mondo)
    vm::Vec3 gpos{};               // sua origine (unita')
    float carried = 0;             // metri portati dalla piattaforma (log)
    bool have_dpos = false;        // posizione disegnata della piattaforma nel fotogramma prima
    vm::Vec3 dpos{};
} RS;

// Piattaforma sotto i piedi (barca di Omaha, m3l1a): playerState.groundEntityNum a client+0x40 (client = Entity+0x50;
// 1022 = il mondo, 1023 = in aria; tests\barca3: 63 sulla barca, 113 sulla rampa, 1022 sulla spiaggia), origine
// dell'entita' a Entity+0x14. Solo entita' vere (non il mondo): false altrimenti.
bool ground_platform(int& num, vm::Vec3& pos) {
    HMODULE gm = GetModuleHandleA("gamex86.dll");
    if (!gm) return false;
    const BYTE* gl = (const BYTE*)gm + 0x215718;
    __try {
        const BYTE* ge = *(const BYTE* const*)(gl + 0x90);
        int sz = *(const int*)(gl + 0x94), n = *(const int*)(gl + 0x98);
        if (!ge || sz != 0x364 || n < 2 || n > 4096) return false;
        const BYTE* pl = *(const BYTE* const*)(ge + 0x308);
        if (!pl) return false;
        const BYTE* cl = *(const BYTE* const*)(pl + 0x50);
        if (!cl) return false;
        int g = *(const int*)(cl + 0x40);
        if (g <= 0 || g >= n || g >= 1022) return false;
        const BYTE* e = *(const BYTE* const*)(ge + (size_t)g * sz + 0x308);
        if (!e) return false;
        const float* o = (const float*)(e + 0x14);
        if (!std::isfinite(o[0]) || !std::isfinite(o[1]) || !std::isfinite(o[2])) return false;
        num = g;
        pos = vm::Vec3{o[0], o[1], o[2]};
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// Giocatore incollato a un'entita' dallo script ($player glue: cassone del camion di m4l3, 13/12/2026): il gioco gli
// mette l'origine dell'entita' a ogni fotogramma (m_pGlueMaster, Entity+0x248; tests\camion3: punta all'entita' 232,
// a distanza 0, e torna nullo dopo unglue). Lo spostamento del mezzo non e' passi nostri, e il personaggio non puo'
// camminare: i passi veri lo prendevano per un passo all'indietro e spostavano il centro (testa lasciata indietro).
float g_glue_yaw = 0;   // imbardata dell'entita' a cui e' incollato il giocatore (Entity+0x24; tests\gira1)
// altezza dell'ingombro del giocatore (Entity+0x70, massimo z): 94 in piedi, 54 accovacciato, 32 da morto
// (tests\morte5, accov1); -1 = non leggibile
float player_height() {
    HMODULE gm = GetModuleHandleA("gamex86.dll");
    if (!gm) return -1;
    // Spearhead: globali a 0x250370 (prima solo quelle di AA: la ripartenza dopo la morte si riconosceva solo dal salto
    // della telecamera, 1 s dopo, con un ricentro che spostava il giocatore; utente 21/12)
    const BYTE* gl = (const BYTE*)gm + (eng::is_spearhead() ? 0x250370 : 0x215718);
    __try {
        const BYTE* ge = *(const BYTE* const*)(gl + 0x90);
        if (!ge || *(const int*)(gl + 0x94) != 0x364) return -1;
        const BYTE* pl = *(const BYTE* const*)(ge + 0x308);
        if (!pl) return -1;
        return *(const float*)(pl + 0x70);
    } __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}

// prova (PCVR_GLUE_LOG): campi del giocatore che puntano a un'altra entita' (per trovare m_pGlueMaster in Spearhead)
void glue_probe() {
    static int cnt = 0;
    if (!getenv("PCVR_GLUE_LOG") || cnt++ % 60) return;
    HMODULE gm = GetModuleHandleA("gamex86.dll");
    if (!gm) return;
    const BYTE* gl = (const BYTE*)gm + (eng::is_spearhead() ? 0x250370 : 0x215718);
    __try {
        const BYTE* ge = *(const BYTE* const*)(gl + 0x90);
        int sz = *(const int*)(gl + 0x94), n = *(const int*)(gl + 0x98);
        if (!ge || sz != 0x364 || n < 2 || n > 4096) return;
        const BYTE* pl = *(const BYTE* const*)(ge + 0x308);
        if (!pl) return;
        char b[600]; int k = 0;
        for (int j = 0; j < 0x800 && k < 560; j += 4) {
            const BYTE* v = *(const BYTE* const*)(pl + j);
            if (!v || v == pl) continue;
            for (int i = 1; i < n; i++)
                if (*(const BYTE* const*)(ge + (size_t)i * sz + 0x308) == v) { k += sprintf(b + k, " +%X->%d", j, i); break; }
        }
        const float* o = (const float*)(pl + 0x14);
        const BYTE* gmst = *(const BYTE* const*)(pl + (eng::is_spearhead() ? 0x268 : 0x248));
        float gd = -1;
        if (gmst) { const float* q = (const float*)(gmst + 0x14); gd = sqrtf((q[0]-o[0])*(q[0]-o[0]) + (q[1]-o[1])*(q[1]-o[1]) + (q[2]-o[2])*(q[2]-o[2])); }
        logf("mohaa: (prova) giocatore a %.0f %.0f %.0f, campi verso entita':%s; incollato: %s, distanza %.1f", o[0], o[1], o[2],
             k ? b : " nessuno", gmst ? "si'" : "no", gd);
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

// Spearhead: globals RVA 0x250370 e m_pGlueMaster a Entity+0x268 (AA +0x248 + 0x20). t1l3, giro in barca all'inizio
// ($player glue $playerspot_boat): con gli indirizzi di AA il giocatore non risultava incollato, i passi veri restavano
// accesi e compensavano lo spostamento della barca: la vista restava ferma e la barca partiva senza di lui (prova
// dell'utente 21/12/2026; tests\sh_barca1: +0x268 punta all'entita' 203 per tutto il giro)
int player_glued() {
    glue_probe();
    HMODULE gm = GetModuleHandleA("gamex86.dll");
    if (!gm) return -1;
    const bool shg = eng::is_spearhead();
    const BYTE* gl = (const BYTE*)gm + (shg ? 0x250370 : 0x215718);
    const int glue_off = shg ? 0x268 : 0x248;
    __try {
        const BYTE* ge = *(const BYTE* const*)(gl + 0x90);
        int sz = *(const int*)(gl + 0x94), n = *(const int*)(gl + 0x98);
        if (!ge || sz != 0x364 || n < 2 || n > 4096) return -1;
        const BYTE* pl = *(const BYTE* const*)(ge + 0x308);
        if (!pl) return -1;
        const BYTE* m = *(const BYTE* const*)(pl + glue_off);
        if (!m) return -1;
        for (int i = 1; i < n; i++)
            if (*(const BYTE* const*)(ge + (size_t)i * sz + 0x308) == m) {
                g_glue_yaw = ((const float*)m)[0x24 / 4];
                return i;
            }
        return -1;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}

vm::Vec3 body_origin_world() {
    vm::Mat4 bf = body_full(g_view);
    float y = A.body_yaw * RAD;
    vm::Vec3 fb{cosf(y), sinf(y), 0}, rb{sinf(y), -cosf(y), 0};
    vm::Vec3 c = cam_pos(g_view);
    return vm::Vec3{c.x - rb.x * bf.m[3][0] - fb.x * bf.m[3][2], c.y - rb.y * bf.m[3][0] - fb.y * bf.m[3][2], c.z - bf.m[3][1]};
}

// Mitragliatrice di un mezzo (VehicleTurretGun, gamex86: costruttore 0x3107F000, tabella virtuale RVA 0x1A27E8;
// sottoclasse di TurretGun) con proprietario il giocatore: all'inizio di m1l3a lo script attacca il giocatore alla .30
// della jeep (attachturretslot). Non e' una TurretGun: mg_find non la vede, i passi veri restavano accesi e con la testa
// a piu' di 10 cm dal centro compensavano lo spostamento della jeep (shift_reference): la vista restava ferma nel
// punto di partenza e la jeep se ne andava (prova dell'utente 11/12/2026, tests\jeep8).
bool g_veh_turret = false;
int g_recenter_again = 0;        // fotogrammi al secondo ricentro dopo un caricamento
int g_respawn_wait = 0;           // fotogrammi da aspettare prima di riprendere la mira dopo la ripartenza
bool g_sh_dead = false;          // Spearhead: morto (nessuna arma e vista ferma), fino a quando torna l'arma
bool g_respawn_recenter = false;  // la prossima inizializzazione del corpo ricentra (ripartenza dopo la morte)
bool g_recenter_keep_h = false;
bool g_init_stay = false;         // la prossima inizializzazione del corpo non ricentra (discesa dall'arma fissa a terra)   // quel ricentro tiene l'altezza della testa (arma fissa a terra: sh_turret_check)
bool g_sh_ground_near = false;    // cubo sulla maniglia di un'arma fissa a terra (sh_handle_update) nel fotogramma prima
bool g_sh_ground_mount = false;   // (vedi la dichiarazione sopra)
int g_sh_drop = 0;
vm::Vec3 g_sh_anchor{};
int g_sh_grab_frame = -1000;      // fotogramma della presa della maniglia
// Dopo un salto della telecamera il corpo si orienta solo quando la vista del gioco e' ferma (10 fotogrammi con meno di
// 1,5 gradi di imbardata e beccheggio sotto 75; al massimo 90 fotogrammi). Spearhead t1l1, salvataggio all'inizio del
// lancio (utente 18/12/2026, tests\sh_lancioC): all'apertura del paracadute la telecamera del copione salta di 77 unita'
// e per un fotogramma guarda dritta in giu' (imbardata -180, beccheggio 90), poi in 30 fotogrammi gira a -140: il corpo
// preso subito era a -180 (40 gradi di troppo) fino alla reinizializzazione 4 s dopo.
int g_cam_settle = 0, g_cam_stable = 0;
float g_cam_settle_yaw = 0;
float g_pause_body = 0;           // imbardata del corpo all'entrata in pausa / menu
bool g_pause_have_body = false;
int g_mg_kick = 0;                // postazione della jeep: fotogrammi dall'ultimo scatto dell'arma dato dal gioco (0 = nessuno di recente)
float g_mg_ep = 0, g_mg_ey = 0;   // postazione della jeep (Spearhead): vista - mira delle mani nel sistema della jeep, ogni fotogramma
bool g_mg_have_e = false;
const BYTE* g_vt_ent = nullptr;   // la mitragliatrice del mezzo su cui siamo (anche nel modo fucile)
float g_vt_jang[3] = {};          // e gli angoli della jeep (beccheggio, imbardata, rollio)
bool g_vt_have_jang = false;
bool g_vt_cine = false;           // modo fucile: scena con un'altra telecamera (telecamera lontana dall'arma)
void veh_turret_check() {
    bool on = false;
    g_vt_ent = nullptr;
    g_vt_have_jang = false;
    HMODULE gm = GetModuleHandleA("gamex86.dll");
    const bool shg = eng::is_spearhead();
    if (gm && g_have_view) {
        uintptr_t vvt = (uintptr_t)gm + (shg ? 0x1CFBF0 : 0x1A27E8);
        const BYTE* gl = (const BYTE*)gm + (shg ? 0x250370 : 0x215718);
        __try {
            const BYTE* ge = *(const BYTE* const*)(gl + 0x90);
            int sz = *(const int*)(gl + 0x94), n = *(const int*)(gl + 0x98);
            if (ge && sz == 0x364 && n > 1 && n <= 4096) {
                const BYTE* pl = *(const BYTE* const*)(ge + 0x308);
                for (int i = 1; i < n && pl; i++) {
                    const BYTE* e = *(const BYTE* const*)(ge + (size_t)i * sz + 0x308);
                    if (e && *(const uintptr_t*)e == vvt && *(const BYTE* const*)(e + (shg ? 0x418 : 0x3F0)) == pl) {
                        on = true;
                        g_vt_ent = e;
                        if (shg && C.mg_jeep_rifle) {   // come MG.cine della postazione (collinetta di t2l2)
                            const float* o = (const float*)(e + 0x14);
                            vm::Vec3 cc = cam_pos(g_view);
                            g_vt_cine = v3len(vm::Vec3{cc.x - o[0], cc.y - o[1], cc.z - o[2]}) > 200;
                        }
                        if (const BYTE* vh = *(const BYTE* const*)(e + (shg ? 0x8DC : 0x7AC))) {
                            const float* an = (const float*)(vh + 0x20);
                            if (std::isfinite(an[0]) && std::isfinite(an[1]) && std::isfinite(an[2])) {
                                g_vt_jang[0] = an[0]; g_vt_jang[1] = an[1]; g_vt_jang[2] = an[2]; g_vt_have_jang = true;
                            }
                        }
                        static int nl = 0, nf = 0;
                        if (getenv("PCVR_VT_LOG") && *getenv("PCVR_VT_LOG") == '2' && nf++ < 400) {
                            const float* f = (const float*)e;
                            vm::Vec3 c = cam_pos(g_view);
                            logf("mohaa: (vt) perno - telecamera %.1f %.1f %.1f, angoli arma %.1f %.1f, vista %.1f",
                                 f[0x14 / 4] - c.x, f[0x18 / 4] - c.y, f[0x1C / 4] - c.z, f[0x20 / 4], f[0x24 / 4],
                                 axes_of(g_view).yaw);
                        }
                        if (getenv("PCVR_VT_LOG") && nl++ % 45 == 0) {
                            const float* f = (const float*)e;
                            vm::Vec3 cc = cam_pos(g_view);
                            logf("mohaa: (vt) telecamera - arma %.1f %.1f %.1f", cc.x - f[0x14 / 4], cc.y - f[0x18 / 4], cc.z - f[0x1C / 4]);
                            logf("mohaa: (vt) origine %.1f %.1f %.1f angoli %.1f %.1f %.1f; 68C %.1f %.1f 698 %.1f %.1f; "
                                 "limiti %.1f %.1f centro %.1f +-%.1f; vista %.1f",
                                 f[0x14 / 4], f[0x18 / 4], f[0x1C / 4], f[0x20 / 4], f[0x24 / 4], f[0x28 / 4],
                                 f[0x68C / 4], f[0x690 / 4], f[0x698 / 4], f[0x69C / 4], f[0x6AC / 4], f[0x6B0 / 4],
                                 f[0x6B4 / 4], f[0x6B8 / 4], axes_of(g_view).yaw);
                            {
                                // (prova) puntatori a entita' (il mezzo?) e i loro angoli; campi 0x71C..0x75C
                                char b[1200]; int k = 0;
                                for (int j = 0x300; j < (shg ? 0x964 : 0x7EC) && k < 1000; j += 4) {
                                    const BYTE* q = *(const BYTE* const*)(e + j);
                                    if (!q || q == pl) continue;
                                    for (int m = 1; m < n; m++)
                                        if (*(const BYTE* const*)(ge + (size_t)m * sz + 0x308) == q) {
                                            const float* qa = (const float*)(q + 0x20);
                                            k += sprintf(b + k, " +%X->%d (%.1f %.1f %.1f)", j, m, qa[0], qa[1], qa[2]);
                                            break;
                                        }
                                }
                                logf("mohaa: (vt) entita':%s", b);
                                k = 0;
                                for (int j = 0x71C; j < 0x7D0; j += 4) k += sprintf(b + k, " %X=%.2f", j, *(const float*)(e + j));
                                logf("mohaa: (vt) 71C..:%s", b);
                            }
                            if (nl == 1 || getenv("PCVR_VT_LOG")[0] == '4') {
                                char b[2400]; int k = 0;
                                for (int j = 0x6A0; j < (shg ? 0x964 : 0x7EC) && k < 2300; j += 4) {
                                    float x = *(const float*)(e + j);
                                    if (fabsf(x) > 0.01f && fabsf(x) < 100000) k += sprintf(b + k, " %X=%.1f", j, x);
                                }
                                logf("mohaa: (vt) campi:%s", b);
                            }
                        }
                        break;
                    }
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) { on = false; }
    }
    if (on != g_veh_turret)
        logf("mohaa: %s", on ? "sulla mitragliatrice di un mezzo (jeep): passi veri spenti, si va col mezzo"
                             : "lasciata la mitragliatrice del mezzo: passi veri di nuovo accesi");
    if (!on || !C.mg_jeep_rifle || !shg) g_vt_cine = false;
    // modo fucile: all'inizio della scena ti si gira verso la telecamera del gioco (come per la postazione; l'utente
    // 25/12: "quando inizia la scena di 5 secondi la telecamera non punta verso la collina"); durante la scena anche il
    // suo beccheggio davanti a te (body_full)
    // (anche se la scena c'e' gia' al caricamento dell'autosave: il giro appena il corpo e' pronto)
    static bool was_cine = false, turned = false;
    if (!g_vt_cine) turned = false;
    if (g_vt_cine != was_cine || (g_vt_cine && !turned)) {
        float hq[4], hp[3];
        if (g_vt_cine && A.init && g_have_view && st::head_pose(hq, hp)) {
            turned = true;
            vm::Vec3 hf = vm::qrot(vm::Quat{hq[0], hq[1], hq[2], hq[3]}, {0, 0, 1});
            float a = hf.x * hf.x + hf.z * hf.z > 1e-4f ? atan2f(hf.x, hf.z) * DEG : 0.0f;
            ViewAxes va = axes_of(g_view);
            logf("mohaa: jeep, modo fucile: scena con un'altra telecamera, ti giro verso di lei (imbardata %.1f, beccheggio %.1f; corpo era %.1f)",
                 va.yaw, va.pitch, A.body_yaw);
            A.body_yaw = wrap180(va.yaw + a);
        } else if (!g_vt_cine && was_cine) logf("mohaa: jeep, modo fucile: fine della scena");
        was_cine = g_vt_cine;
    }
    g_veh_turret = on;
}

// prova (PCVR_SHTUR_LOG, Spearhead): armi fisse (TurretGun RVA 0x1D8B48, VehicleTurretGun 0x1CFBF0) vicine e dove
// compare il puntatore al giocatore nel loro oggetto (campo "chi la usa"; in AA Weapon+0x3F0)
void sh_turret_probe() {
    static int cnt = 0;
    if (!getenv("PCVR_SHTUR_LOG") || !eng::is_spearhead() || cnt++ % 90) return;
    HMODULE gm = GetModuleHandleA("gamex86.dll");
    if (!gm || !g_have_view) return;
    const BYTE* gl = (const BYTE*)gm + 0x250370;
    uintptr_t vt = (uintptr_t)gm + 0x1D8B48, vvt = (uintptr_t)gm + 0x1CFBF0;
    vm::Vec3 c = cam_pos(g_view);
    __try {
        const BYTE* ge = *(const BYTE* const*)(gl + 0x90);
        int sz = *(const int*)(gl + 0x94), n = *(const int*)(gl + 0x98);
        if (!ge || sz != 0x364 || n <= 1 || n > 4096) { logf("mohaa: (prova sh) globals: ge %p sz %X n %d", ge, sz, n); return; }
        const BYTE* pl = *(const BYTE* const*)(ge + 0x308);
        int shown = 0;
        for (int i = 1; i < n && shown < 6; i++) {
            const BYTE* e = *(const BYTE* const*)(ge + (size_t)i * sz + 0x308);
            if (!e) continue;
            uintptr_t evt = *(const uintptr_t*)e;
            if (evt != vt && evt != vvt) continue;
            const float* o = (const float*)(e + 0x14);
            float d = sqrtf((o[0]-c.x)*(o[0]-c.x) + (o[1]-c.y)*(o[1]-c.y) + (o[2]-c.z)*(o[2]-c.z));
            if (d > 600) continue;
            shown++;
            char b[300]; int k = 0;
            int lim = evt == vvt ? 0x964 : 0x85C;
            for (int j = 0; j < lim && k < 250; j += 4) if (*(const BYTE* const*)(e + j) == pl) k += sprintf(b + k, " +%X", j);
            const float* an = (const float*)(e + 0x20);
            logf("mohaa: (prova sh) %s %d a %.0f %.0f %.0f (%.0f unita'), angoli %.1f %.1f, giocatore %p in:%s",
                 evt == vt ? "TurretGun" : "VehicleTurretGun", i, o[0], o[1], o[2], d, an[0], an[1], pl, k ? b : " (nessuno)");
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { logf("mohaa: (prova sh) eccezione"); }
}

// Spearhead: seduti su un'arma fissa di un mezzo (Flakvierling 38 di t1l1: VehicleTurretGun su una FixedTurret, gira a
// 25 gradi/s). Il puntatore al giocatore e' in VehicleTurretGun+0x93C da saliti (tests\sh_tur1). La vista del gioco
// arriva lenta dietro alla mano: contata come "il gioco comanda", la mira si sospendeva e il corpo ripartiva ogni 2 s
// (prova dell'utente 18/12/2026: "non si riesce a mirare"). Da saliti la mano continua a girare l'arma e niente passi veri.
bool g_sh_turret = false;
void sh_turret_check() {
    static int idx = -1, scan = 0;
    bool on = false;
    HMODULE gm = eng::is_spearhead() ? GetModuleHandleA("gamex86.dll") : nullptr;
    if (gm) {
        const BYTE* gl = (const BYTE*)gm + 0x250370;
        uintptr_t vvt = (uintptr_t)gm + 0x1CFBF0;
        __try {
            const BYTE* ge = *(const BYTE* const*)(gl + 0x90);
            int sz = *(const int*)(gl + 0x94), n = *(const int*)(gl + 0x98);
            if (ge && sz == 0x364 && n > 1 && n <= 4096) {
                const BYTE* pl = *(const BYTE* const*)(ge + 0x308);
                auto mine = [&](int i) {
                    const BYTE* e = *(const BYTE* const*)(ge + (size_t)i * sz + 0x308);
                    return e && pl && *(const uintptr_t*)e == vvt && *(const BYTE* const*)(e + 0x93C) == pl;
                };
                if (getenv("PCVR_SHTUR_LIST") && *getenv("PCVR_SHTUR_LIST") == '2' && g_frame_no % 300 == 0) {   // prova: tutte le entita' vicine
                    vm::Vec3 c = cam_pos(g_view);
                    for (int i = 1; i < n; i++) {
                        const BYTE* e = *(const BYTE* const*)(ge + (size_t)i * sz + 0x308);
                        if (!e) continue;
                        const float* o = (const float*)(e + 0x14);
                        float d = sqrtf((o[0] - c.x) * (o[0] - c.x) + (o[1] - c.y) * (o[1] - c.y) + (o[2] - c.z) * (o[2] - c.z));
                        if (!(d < 500)) continue;
                        char md[128] = "", offs[200] = ""; int ol = 0;
                        game_cstr(e, 0x58, md, sizeof md);
                        for (int k = 0x100; k < 0xC00 && ol < 180; k += 4)
                            if (!IsBadReadPtr(e + k, 4) && *(const BYTE* const*)(e + k) == pl) ol += sprintf_s(offs + ol, sizeof offs - ol, " +%X", k);
                        logf("mohaa: (prova) entita' %d tabella RVA 0x%X '%s' a %.0f unita', angoli %.1f %.1f %.1f, giocatore in:%s",
                             i, (unsigned)(*(const uintptr_t*)e - (uintptr_t)gm), md, d, ((const float*)(e + 0x20))[0], ((const float*)(e + 0x20))[1],
                             ((const float*)(e + 0x20))[2], offs);
                    }
                }
                if (getenv("PCVR_SHTUR_LIST") && g_frame_no % 300 == 0) {   // prova: armi fisse dei mezzi vicine
                    vm::Vec3 c = cam_pos(g_view);
                    for (int i = 1; i < n; i++) {
                        const BYTE* e = *(const BYTE* const*)(ge + (size_t)i * sz + 0x308);
                        if (!e || *(const uintptr_t*)e != vvt) continue;
                        const float* o = (const float*)(e + 0x14);
                        const float* an = (const float*)(e + 0x20);
                        float d = sqrtf((o[0] - c.x) * (o[0] - c.x) + (o[1] - c.y) * (o[1] - c.y) + (o[2] - c.z) * (o[2] - c.z));
                        if (d > 600) continue;
                        char md[128] = "";
                        game_cstr(e, 0x58, md, sizeof md);
                        logf("mohaa: (prova) arma fissa %d '%s' a %.1f %.1f %.1f, angoli %.1f %.1f %.1f, %.0f unita' dalla telecamera (%.1f %.1f %.1f), giocatore %p (il giocatore %p), proprietario +418 %p, mezzo +8DC %p",
                             i, md, o[0], o[1], o[2], an[0], an[1], an[2], d, c.x, c.y, c.z, *(const void* const*)(e + 0x93C), (const void*)pl,
                             *(const void* const*)(e + 0x418), *(const void* const*)(e + 0x8DC));
                    }
                }
                if (idx > 0 && idx < n && mine(idx)) {
                    on = true;
                    if (getenv("PCVR_SHTUR_ANG") && g_frame_no % 15 == 0) {   // prova: angoli dell'arma e vista del gioco
                        const BYTE* e = *(const BYTE* const*)(ge + (size_t)idx * sz + 0x308);
                        const float* an = (const float*)(e + 0x20);
                        const float* lim = (const float*)(e + 0x6AC + 0xA0);   // limiti di TurretGun (TG(0x6AC) in Spearhead)
                        logf("mohaa: (prova) cannone: angoli %.1f %.1f %.1f, vista %.1f %.1f, mira %.1f %.1f, mano beccheggio %.1f, limiti %.1f %.1f centro %.1f scarto %.1f, cl %.1f %.1f",
                             an[0], an[1], an[2], axes_of(g_view).yaw, axes_of(g_view).pitch, A.tgt_yaw, A.tgt_pitch, A.hand_pitch_dbg,
                             lim[0], lim[1], lim[2], lim[3], eng::viewangles ? eng::viewangles[0] : 0.0f, eng::viewangles ? eng::viewangles[1] : 0.0f);
                    }
                }
                else if (idx > 0 || ++scan >= 15) {   // cerca di nuovo (ogni 15 fotogrammi, o subito se l'ha persa)
                    scan = 0; idx = -1;
                    for (int i = 1; i < n; i++) if (mine(i)) { idx = i; on = true; break; }
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) { on = false; idx = -1; }
    }
    if (on != g_sh_turret)
        logf("mohaa: %s", on ? (C.sh_turret_head_yaw ? "seduti su un'arma fissa (Spearhead, entita' VehicleTurretGun): rotazione dal visore, alzo dalla mano, passi veri spenti"
                                                     : "seduti su un'arma fissa (Spearhead, entita' VehicleTurretGun): la mano la gira, passi veri spenti")
                             : "scesi dall'arma fissa (Spearhead): passi veri di nuovo accesi");
    // salita: come al caricamento del salvataggio fatto da seduti, corpo dritto come l'arma e ricentro (testa sul
    // sedile), quando la vista del gioco si e' fermata. Prima alla salita con "usa" si restava girati e spostati come a
    // terra (prova dell'utente 18/12/2026: "se scendo e risalgo non mi posiziona correttamente")
    if (on && !g_sh_turret && g_have_view && g_sh_ground_mount) {
        // presa per la maniglia: niente corpo rimesso ne' ricentro, si resta come si e' ("quando prendo la maniglia non
        // mi deve spostare, io devo rimanere esattamente li' come sono", utente 28/12)
        A.no_follow = 0;
        logf("mohaa: arma fissa a terra: saliti dalla maniglia, resto esattamente dove sono, rotazione e alzo dalla mano (corpo fermo a %.0f %.0f %.0f, imbardata %.1f)",
             g_sh_anchor.x, g_sh_anchor.y, g_sh_anchor.z, A.body_yaw);
    } else if (on && !g_sh_turret && g_have_view) {
        A.init = false;
        A.no_follow = 0;   // la salita (vista che salta sul sedile) sospendeva la mira: corpo rimesso solo dopo 2 s (tests\sh_tur6)
        g_respawn_recenter = true;
        // arma a terra (granatwerfer di t2l3, presa per l'ansa della piastra): la si prende chinati e il ricentro con
        // la testa bassa alzava il giocatore di 77 cm rialzandosi ("mi alza da terra quando lo prendo", utente 28/12):
        // ricentro senza l'altezza
        g_recenter_keep_h = g_sh_ground_near;
        g_cam_settle = 90; g_cam_stable = 0; g_cam_settle_yaw = axes_of(g_view).yaw;
        logf("mohaa: arma fissa: corpo e visore rimessi come l'arma quando la vista del gioco si ferma%s", g_sh_ground_near ? " (arma a terra: l'altezza della testa resta)" : "");
    }
    // discesa: il gioco sposta la vista dal sedile a terra e la mira si sospendeva per ~2 s (corpo che segue il gioco,
    // arma storta: "dopo essere sceso dopo circa un secondo il player diventava incontrollabile", prova dell'utente
    // 18/12/2026). Ora corpo rimesso dalla vista del gioco appena si ferma, senza ricentro (si resta girati come si e')
    if (!on && g_sh_turret && g_sh_ground_mount) {
        // discesa dall'arma a terra: corpo rimesso dalla vista del gioco appena si ferma (lo scarto vista-cl nuovo, se no
        // per 3 s il fucile restava storto: sessione dell'utente 28/12), ma con l'imbardata di prima, e testa tenuta nel
        // punto del mondo dov'era (sh_handle_update, g_sh_dism)
        g_sh_ground_mount = false;
        A.init = false;
        A.no_follow = 0;
        g_pause_body = A.body_yaw; g_pause_have_body = true; g_init_stay = true;
        g_cam_settle = 90; g_cam_stable = 0; g_cam_settle_yaw = axes_of(g_view).yaw;
        sh_dism_start();
        vm::Vec3 c = cam_pos(g_view), d{c.x - g_sh_anchor.x, c.y - g_sh_anchor.y, c.z - g_sh_anchor.z};
        logf("mohaa: arma fissa a terra: scesi, corpo con l'imbardata di prima e testa dov'era (la telecamera del gioco e' a %.0f %.0f %.0f unita' dal punto di presa)", d.x, d.y, d.z);
    } else if (!on && g_sh_turret && g_have_view) {
        A.init = false;
        A.no_follow = 0;
        g_cam_settle = 90; g_cam_stable = 0; g_cam_settle_yaw = axes_of(g_view).yaw;
        logf("mohaa: arma fissa: scesi, corpo rimesso dalla vista del gioco quando si ferma");
    }
    g_sh_turret = on;
}

// prova (PCVR_GROUND_LOG): campi del client del giocatore (playerState) per trovare l'entita' sotto i piedi
void ground_probe() {
    static int cnt = 0;
    if (!getenv("PCVR_GROUND_LOG") || cnt++ % 30) return;
    HMODULE gm = GetModuleHandleA("gamex86.dll");
    if (!gm) return;
    const BYTE* gl = (const BYTE*)gm + 0x215718;
    __try {
        const BYTE* ge = *(const BYTE* const*)(gl + 0x90);
        int sz = *(const int*)(gl + 0x94), n = *(const int*)(gl + 0x98);
        if (!ge || sz != 0x364) return;
        const BYTE* pl = *(const BYTE* const*)(ge + 0x308);
        if (!pl) return;
        const BYTE* cl = *(const BYTE* const*)(pl + 0x50);
        if (!cl) return;
        const float* eo = (const float*)(pl + 0x14);
        const float* co = (const float*)(cl + 0x14);
        char b[600]; int k = 0;
        for (int j = 0x2C; j <= 0x60; j += 4) k += sprintf(b + k, " %X=%d", j, *(const int*)(cl + j));
        logf("mohaa: (prova) terra: entita' %.1f %.1f %.1f, client+14 %.1f %.1f %.1f, int:%s", eo[0], eo[1], eo[2], co[0], co[1], co[2], b);
        int g = *(const int*)(cl + 0x40);
        if (g > 0 && g < n) {
            const BYTE* e = *(const BYTE* const*)(ge + (size_t)g * sz + 0x308);
            if (e) { const float* o = (const float*)(e + 0x14); logf("mohaa: (prova) terra: entita' %d a %.1f %.1f %.1f", g, o[0], o[1], o[2]); }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

// Spearhead: armi fisse a terra (VehicleTurretGun) con una maniglia: cubo giallo sulla maniglia, verde con la mano
// dentro (richiesta dell'utente 28/12, granatwerfer di t2l3 Bastogne: "c'e' una maniglia, mettigli un cubo li").
// Punto nel modello dai vertici (tests\sh_baz4: ansa sul bordo della piastra, x -21.6..-19.7, y +-3.4, z -35.3..-36.7).
// L'impugnatura destra fa gia' "usa" (+use); con la sinistra nel cubo la mod manda "usa" anche lei.
struct ShHandle { const char* model; float p[3]; };
const ShHandle SH_HANDLES[] = {{"models/statweapons/p_granatwerfer_w_cannon.tik", {-20.8f, 0.0f, -36.0f}}};
// presa come le mitragliatrici a due cubi: si sale stringendo l'impugnatura con la mano nel cubo, si resta saliti finche'
// la si tiene (il cubo segue la mano), lasciandola si scende subito ("quando lo rilascio lo rilascio", utente 28/12)
struct ShGrab {
    bool on = false; vm::Vec3 zone{}; bool in[2] = {false, false}, sq_prev[2] = {false, false}; int use_off = 0;
    int hand = 1; vm::Vec3 grip_off{}; bool releasing = false; int retry = 0;
    vm::Vec3 head0{}; bool have_head0 = false; float dism_tot = 0;
    vm::Vec3 org{}; float yaw0 = 0, hang0 = 0, pitch0 = -20; const BYTE* ent = nullptr; int back = 0;   // perno, imbardata dell'arma e angolo della mano attorno al perno alla presa
} SG;
// arma a terra: la mano sposta la maniglia e l'arma gira sul perno di conseguenza ("la mano opera sulla posizione della
// maniglia e il bazooka si sposta di conseguenza sul perno", utente 28/12). La maniglia e' dietro il perno: si gira
// l'arma di quanto gira la mano attorno al perno (visto dall'alto), rispetto alla presa
float sh_ground_yaw0() { return SG.yaw0; }
float sh_ground_pitch0() { return SG.pitch0; }
bool sh_ground_yaw(float& yaw) {
    if (!g_sh_ground_mount || !g_hand_ok[SG.hand]) return false;
    vm::Vec3 h = body_to_world(g_hand[SG.hand].p, true);
    float dx = h.x - SG.org.x, dy = h.y - SG.org.y;
    if (dx * dx + dy * dy < 25) return false;   // mano sopra il perno: direzione a caso
    yaw = wrap180(SG.yaw0 + wrap180(atan2f(dy, dx) * DEG - SG.hang0));
    return true;
}
int g_sh_dism = 0;   // fotogrammi di compensazione dopo la discesa dall'arma a terra (passi veri fermi)
bool sh_handle_busy() { return SG.on || g_sh_ground_mount; }
void sh_dism_start() { g_sh_dism = 90; SG.dism_tot = 0; }
void sh_use_pulse() { if (SG.use_off == 0) { eng::cmd("+use"); SG.use_off = 3; } }
vm::Vec3 g_sh_org{};      // perno (origine) dell'arma a terra della maniglia, nel mondo
float g_sh_ent_yaw = 0;   // sua imbardata (gradi)
const BYTE* g_sh_ent = nullptr;   // sua entita'
bool sh_ent_yaw(const BYTE* e, float& y) {
    if (!e) return false;
    __try { y = ((const float*)(e + 0x20))[1]; return std::isfinite(y); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
// inclinazione attuale della canna dell'arma a terra (VehicleTurretGun + 0x868, gradi: -20 = canna tutta su e maniglia
// tutta giu', com'e' nel save prima della presa; tests\sh_baz32: segue la mira quando si e' saliti)
bool sh_ent_pitch(const BYTE* e, float& p) {
    if (!e) return false;
    __try { p = *(const float*)(e + 0x868); return std::isfinite(p) && fabsf(p) <= 90.0f; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
bool sh_handle_world(vm::Vec3& w) {   // maniglia dell'arma fissa a terra piu' vicina (entro 2,5 m), nel mondo
    static const BYTE* ent = nullptr;
    static int hi = -1, scan = 0;
    static const BYTE* said = nullptr;
    HMODULE gm = GetModuleHandleA("gamex86.dll");
    if (!gm) return false;
    vm::Vec3 c = cam_pos(g_view);
    float lim = 2.5f * cfg().vr_units_per_meter;
    bool ok = false;
    __try {
        const BYTE* gl = (const BYTE*)gm + 0x250370;
        uintptr_t vvt = (uintptr_t)gm + 0x1CFBF0;
        const BYTE* ge = *(const BYTE* const*)(gl + 0x90);
        int sz = *(const int*)(gl + 0x94), n = *(const int*)(gl + 0x98);
        if (ge && sz == 0x364 && n > 1 && n <= 4096) {
            if (++scan >= 15 || !ent) {
                scan = 0; ent = nullptr; hi = -1;
                float bd = lim;
                for (int i = 1; i < n; i++) {
                    const BYTE* e = *(const BYTE* const*)(ge + (size_t)i * sz + 0x308);
                    if (!e || *(const uintptr_t*)e != vvt) continue;
                    const float* o = (const float*)(e + 0x14);
                    float d = sqrtf((o[0] - c.x) * (o[0] - c.x) + (o[1] - c.y) * (o[1] - c.y) + (o[2] - c.z) * (o[2] - c.z));
                    if (d >= bd) continue;
                    char md[128] = "";
                    if (!game_cstr(e, 0x58, md, sizeof md)) continue;
                    for (int k = 0; k < (int)(sizeof SH_HANDLES / sizeof SH_HANDLES[0]); k++)
                        if (!_stricmp(md, SH_HANDLES[k].model)) { bd = d; ent = e; hi = k; }
                }
            }
            if (ent && hi >= 0 && *(const uintptr_t*)ent == vvt) {
                const float* o = (const float*)(ent + 0x14);
                float y = ((const float*)(ent + 0x20))[1] * RAD;
                const float* p = SH_HANDLES[hi].p;
                // assi del modello: x avanti (imbardata), y a sinistra, z in su (tests\sh_baz4: x -0.716 0.698 con imbardata 135.7)
                w = vm::Vec3{o[0] + cosf(y) * p[0] - sinf(y) * p[1], o[1] + sinf(y) * p[0] + cosf(y) * p[1], o[2] + p[2]};
                float dd = sqrtf((o[0] - c.x) * (o[0] - c.x) + (o[1] - c.y) * (o[1] - c.y) + (o[2] - c.z) * (o[2] - c.z));
                ok = dd < lim * 1.2f;
                if (ok) { g_sh_org = vm::Vec3{o[0], o[1], o[2]}; g_sh_ent_yaw = y * DEG; g_sh_ent = ent; }
                if (ok && said != ent) {
                    said = ent;
                    logf("mohaa: arma fissa a terra '%s' a %.0f %.0f %.0f: cubo sulla maniglia a %.0f %.0f %.0f",
                         SH_HANDLES[hi].model, o[0], o[1], o[2], w.x, w.y, w.z);
                }
            } else ent = nullptr;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { ent = nullptr; ok = false; }
    return ok;
}
void sh_handle_update() {
    SG.on = false;
    SG.in[0] = SG.in[1] = false;
    if (SG.use_off > 0 && --SG.use_off == 0) eng::cmd("-use");
    float hq[4], hp[3];
    bool hok = g_have_view && st::head_pose(hq, hp);
    if (hok && getenv("PCVR_SH_HANDLE_LOG") && g_frame_no % 50 == 0) {
        vm::Vec3 hw = body_to_world(hp, true), cc = cam_pos(g_view);
        vm::Mat4 bf = body_full(g_view);
        float po[3] = {0, 0, 0};
        if (HMODULE gm = GetModuleHandleA("gamex86.dll")) {
            __try {
                const BYTE* ge = *(const BYTE* const*)((const BYTE*)gm + 0x250370 + 0x90);
                const BYTE* e0 = ge ? *(const BYTE* const*)(ge + 0x308) : nullptr;
                if (e0) for (int k = 0; k < 3; k++) po[k] = ((const float*)(e0 + 0x14))[k];
            } __except (EXCEPTION_EXECUTE_HANDLER) {}
        }
        logf("mohaa: (prova) testa nel mondo %.0f %.0f %.0f, telecamera del gioco %.0f %.0f %.0f (beccheggio %.1f), giocatore %.0f %.0f %.0f, telecamera nel corpo %.1f %.1f %.1f, testa nel corpo %.2f %.2f %.2f",
             hw.x, hw.y, hw.z, cc.x, cc.y, cc.z, axes_of(g_view).pitch, po[0], po[1], po[2], bf.m[3][0], bf.m[3][1], bf.m[3][2], hp[0], hp[1], hp[2]);
    }
    g_sh_ground_near = false;
    if (g_sh_ground_mount) {
        A.no_follow = 0;   // la telecamera del gioco che salta non sospende la mira ne' rimette il corpo
        int i = SG.hand;
        bool held = g_hand_ok[i] && g_hand[i].squeeze > 0.4f;
        if (hok) { SG.head0 = body_to_world(hp, true); SG.have_head0 = true; }
        if (held) {   // il cubo segue la mano che tiene la maniglia
            const float* p = g_hand[i].p;
            SG.on = true; SG.in[i] = true;
            SG.zone = vm::Vec3{p[0] - SG.grip_off.x, p[1] - SG.grip_off.y, p[2] - SG.grip_off.z};
        } else if (!SG.releasing) {
            SG.releasing = true; SG.retry = 0;
            g_sh_drop = g_sh_turret ? 20 : 0;
            SG.back = 0;
            logf("mohaa: arma fissa a terra: maniglia lasciata, l'arma torna com'era alla presa (imbardata %.1f, inclinazione %.1f) e scendo", SG.yaw0, SG.pitch0);
        }
        // lasciata: l'arma torna all'imbardata della presa prima di scendere (lasciata girata, la maniglia non era piu'
        // dove te l'aspetti e avvicinandosi ci si saliva sopra: utente 28/12). Il gioco la gira piano (~33 gradi/s)
        if (SG.releasing && g_sh_drop > 0) {
            float ey, ep;
            bool far_ = g_sh_turret && ((sh_ent_yaw(SG.ent, ey) && fabsf(wrap180(ey - SG.yaw0)) > 1.5f) ||
                                        (sh_ent_pitch(SG.ent, ep) && fabsf(ep - SG.pitch0) > 1.0f));
            if (far_ && ++SG.back < 240) g_sh_drop = (std::max)(g_sh_drop, 2);
            if (--g_sh_drop == 0 && SG.back > 0)
                logf("mohaa: arma fissa a terra: tornata a imbardata %.1f, inclinazione %.1f in %d fotogrammi", sh_ent_yaw(SG.ent, ey) ? ey : -999.0f,
                     sh_ent_pitch(SG.ent, ep) ? ep : -999.0f, SG.back);
        }
        else if (SG.releasing && g_sh_turret) {   // "usa" per scendere (di nuovo ogni 45 fotogrammi se il gioco non ci fa scendere)
            if (SG.retry-- <= 0) { sh_use_pulse(); SG.retry = 45; }
        }
        if (!g_sh_turret && g_frame_no - g_sh_grab_frame > 90) {   // presa senza salita (o lasciata prima): si torna normali
            g_sh_ground_mount = false;
            logf("mohaa: arma fissa a terra: nessuna salita in 1,5 s dalla presa");
        }
        return;
    }
    // discesa: il gioco rimette il soldato in un suo punto (34 cm di lato, sessione dell'utente 28/12); si resta dove si
    // era, come scendendo dalle mitragliatrici: il riferimento del visore si sposta di quanto e' saltata la testa
    if (g_sh_dism > 0) {
        if (g_hand_ok[0] && (fabsf(g_hand[0].stick_x) > 0.2f || fabsf(g_hand[0].stick_y) > 0.2f) && g_sh_dism <= 80) {
            logf("mohaa: arma fissa a terra: cammini: compensazione della discesa finita (%.2f m)", SG.dism_tot);
            g_sh_dism = 0;
        } else if (hok && SG.have_head0) {
            vm::Vec3 h = body_to_world(hp, true);
            vm::Vec3 d = world_dir_to_body(v3sub(h, SG.head0));
            float upm_ = cfg().vr_units_per_meter;
            float dx = d.x / upm_, dz = d.z / upm_, ml = sqrtf(dx * dx + dz * dz);
            if (ml > 0.002f && ml < 3.0f) { st::shift_reference(dx, dz); SG.dism_tot += ml; }
            if (getenv("PCVR_SH_HANDLE_LOG") && ml > 0.002f) logf("mohaa: (prova) discesa: spostamento %.3f %.3f m", dx, dz);
            if (--g_sh_dism == 0)
            {
                vm::Vec3 cc = cam_pos(g_view);
                logf("mohaa: arma fissa a terra: scendendo il gioco mi ha spostato di %.2f m: resto dove ero (telecamera del gioco %.0f %.0f %.0f, testa %.0f %.0f %.0f, presa %.0f %.0f %.0f, perno %.0f %.0f %.0f)",
                     SG.dism_tot, cc.x, cc.y, cc.z, SG.head0.x, SG.head0.y, SG.head0.z, g_sh_anchor.x, g_sh_anchor.y, g_sh_anchor.z, SG.org.x, SG.org.y, SG.org.z);
            }
        }
    }
    vm::Vec3 w;
    if (!eng::is_spearhead() || g_sh_turret || !A.active || !g_have_view || !sh_handle_world(w)) {
        SG.sq_prev[0] = SG.sq_prev[1] = false;
        return;
    }
    SG.on = true;
    g_sh_ground_near = true;
    SG.zone = world_to_body(w);
    float h = C.mg_zone[3] * 0.5f;
    if (getenv("PCVR_SH_HANDLE_LOG") && g_frame_no % 30 == 0)
        logf("mohaa: (prova) cubo della maniglia nel corpo %.3f %.3f %.3f, mano sinistra %.3f %.3f %.3f, destra %.3f %.3f %.3f", SG.zone.x, SG.zone.y, SG.zone.z,
             g_hand[0].p[0], g_hand[0].p[1], g_hand[0].p[2], g_hand[1].p[0], g_hand[1].p[1], g_hand[1].p[2]);
    for (int i = 0; i < 2; i++) {
        bool sq = g_hand_ok[i] && g_hand[i].squeeze > 0.6f;
        if (g_hand_ok[i]) {
            const float* p = g_hand[i].p;
            SG.in[i] = fabsf(p[0] - SG.zone.x) < h && fabsf(p[1] - SG.zone.y) < h && fabsf(p[2] - SG.zone.z) < h;
        }
        if (sq && !SG.sq_prev[i] && SG.in[i] && !g_sh_ground_mount) {
            // "usa" lo manda la mod per tutte e due le mani (l'impugnatura destra qui non manda la sua azione del gioco)
            sh_use_pulse();
            // da adesso si resta qui (anche nei fotogrammi in cui il gioco sposta la telecamera prima della salita)
            const float* p = g_hand[i].p;
            g_sh_anchor = cam_pos(g_view); g_sh_ground_mount = true; g_sh_dism = 0;
            SG.hand = i; SG.releasing = false; SG.retry = 0; SG.have_head0 = false; g_sh_drop = 0;
            SG.grip_off = vm::Vec3{p[0] - SG.zone.x, p[1] - SG.zone.y, p[2] - SG.zone.z};
            {
                vm::Vec3 hw = body_to_world(p, true);
                SG.org = g_sh_org; SG.yaw0 = g_sh_ent_yaw; SG.ent = g_sh_ent; SG.hang0 = atan2f(hw.y - SG.org.y, hw.x - SG.org.x) * DEG;
                if (!sh_ent_pitch(SG.ent, SG.pitch0)) SG.pitch0 = -20.0f;
            }
            g_sh_grab_frame = g_frame_no;
            logf("mohaa: arma fissa a terra: mano %s sulla maniglia, \"usa\" (si resta saliti finche' la si tiene)", i ? "destra" : "sinistra");
        }
        SG.sq_prev[i] = sq;
    }
}

void roomscale(float stick_mag) {
    float hq[4], hp[3];
    ground_probe();
    sh_turret_probe();
    sh_turret_check();
    sh_handle_update();
    veh_turret_check();
    int glued = player_glued();
    {
        static int was_glued = -1;
        if (glued != was_glued)
            logf(glued >= 0 ? "mohaa: giocatore incollato all'entita' %d dallo script: passi veri spenti, si va con lei"
                            : "mohaa: giocatore non piu' incollato: passi veri di nuovo accesi", glued);
        was_glued = glued;
        // il corpo gira con l'entita' (camion che curva): come uno scatto della levetta, della variazione della sua
        // imbardata (Entity+0x24, angoli a +0x20; tests\gira1: da -2 a -169 gradi lungo la strada di m4l3)
        static int yaw_ent = -1; static float yaw_prev = 0;
        if (glued >= 0 && glued == yaw_ent && std::isfinite(g_glue_yaw)) {
            float d = wrap180(g_glue_yaw - yaw_prev);
            if (fabsf(d) < 20 && d != 0 && eng::viewangles && A.active && !mg_mounted() && !tank_on()) {
                A.body_yaw = wrap180(A.body_yaw + d);
                eng::viewangles[1] += d;
            }
        }
        yaw_ent = glued; yaw_prev = g_glue_yaw;
    }
    // in aria (paracadute di Spearhead t1l1: ~465 unita'/s in giu' per ~27 s; caduta): niente passi veri. Prima la deriva
    // del paracadute contava come passi nostri: il riferimento del visore si spostava con lei (occhi staccati dal
    // paracadute) e i comandi di movimento giravano la vista (prova dell'utente 18/12/2026 da nuova partita,
    // tests\sh_ng3: con la testa spostata di 30 cm la vista girava da -73 a -148 gradi durante la discesa)
    bool airborne = false;
    {
        static vm::Vec3 pz{}; static ULONGLONG pt = 0; static int fast = 0, calm = 0; static bool air = false;
        vm::Vec3 o = body_origin_world();
        ULONGLONG now = GetTickCount64();
        if (pt && now > pt && g_have_view) {
            float vz = (o.z - pz.z) * 1000.0f / (float)(now - pt);
            if (fabsf(o.z - pz.z) > 200) fast = calm = 0;            // salto della telecamera (caricamento): non e' caduta
            else if (fabsf(vz) > 300) { fast++; calm = 0; }           // correndo sulle scale: < 220 unita'/s
            else if (fabsf(vz) < 50) { calm++; fast = 0; }
            if (!air && fast >= 5) { air = true; logf("mohaa: in aria (%.0f unita'/s in verticale): passi veri sospesi", vz); }
            if (air && calm >= 30) { air = false; logf("mohaa: di nuovo a terra: passi veri di nuovo accesi"); }
        }
        if (now != pt) { pz = o; pt = now; }
        airborne = air;
    }
    bool ok = C.roomscale && A.active && g_have_view && !airborne && !mg_mounted() && !tank_on() && !g_sh_turret && !g_vehicle && !g_veh_turret && !g_mg_dism && !g_sh_dism && !g_sh_ground_mount && glued < 0 && st::head_pose(hq, hp);
    if (!ok) { RS.have = false; RS.driving = false; RS.ground = -1; RS.have_dpos = false; g_collect_ents = false; return; }
    // spostamento della piattaforma sotto i piedi (barca): non sono passi nostri. Prima veniva compensato come se lo
    // fossero: la testa restava indietro, il soldato camminava all'indietro sulla barca e finiva in acqua (prova
    // dell'utente 13/12/2026, Omaha)
    vm::Vec3 carry{0, 0, 0};
    {
        int gn = -1; vm::Vec3 gp{};
        bool on = ground_platform(gn, gp);
        // posizione DISEGNATA della piattaforma: l'entita' traslata del fotogramma piu' vicina alla sua origine sul
        // server. Il server la sposta a scatti (treno di m6l3: 0 per ~4 fotogrammi, poi 5,6 unita'), la telecamera e la
        // carrozza disegnata insieme e di continuo (tests\treno4: scarto fra le due entro 0,02 unita'): con lo spostamento
        // del server i passi veri spostavano la vista avanti e indietro di 2-8 cm a ogni fotogramma (prova dell'utente
        // 16/12/2026, "nella carrozza quando mi guardo attorno trema tutto"; tests\treno5)
        g_collect_ents = on;
        const CamEnt* de = nullptr;
        if (on) {
            float bd = 32;
            for (const CamEnt& e : g_cam_ents) { float dd = v3len(v3sub(e.p, gp)); if (dd < bd) { bd = dd; de = &e; } }
        }
        if (on && gn == RS.ground) {
            carry = de && RS.have_dpos ? v3sub(de->p, RS.dpos) : v3sub(gp, RS.gpos);
            if (v3len(carry) > 64) carry = vm::Vec3{0, 0, 0};   // salto (caricamento): non e' movimento
        }
        RS.have_dpos = de != nullptr;
        if (de) RS.dpos = de->p;
        static const bool no_carry = getenv("PCVR_NO_CARRY") != nullptr;   // prova: comportamento di prima
        if (no_carry) carry = vm::Vec3{0, 0, 0};
        static int nlog = 0;
        if (on && gn != RS.ground && nlog < 40) { nlog++; logf("mohaa: passi veri: in piedi sull'entita' %d (piattaforma: il suo spostamento non conta come passi)", gn); }
        else if (!on && RS.ground >= 0 && nlog < 40) { nlog++; logf("mohaa: passi veri: scesi dall'entita' %d (%.1f m portati)", RS.ground, RS.carried); }
        if (!on || gn != RS.ground) RS.carried = 0;
        RS.ground = on ? gn : -1;
        RS.gpos = gp;
        RS.carried += v3len(carry) / cfg().vr_units_per_meter;
    }
    vm::Vec3 m{0, 0, 0};
    if (RS.have) {
        vm::Vec3 b = world_to_body(v3add(RS.W, carry));
        m = vm::Vec3{-b.x, 0, -b.z};
    }
    float ml = sqrtf(m.x * m.x + m.z * m.z);
    bool was = RS.driving;
    if (RS.have && was && stick_mag == 0 && ml < 0.5f && ml > 0) {
        st::shift_reference(m.x, m.z);
        RS.moved += ml;
    }
    RS.W = body_origin_world();
    RS.have = true;
    float hx = hp[0] - (was ? m.x : 0), hz = hp[2] - (was ? m.z : 0);
    // arma fissa a terra vicina (mortaio di t2l3): il soldato non va a meno di 1,3 m dal perno. Il mortaio sta su un
    // rialzo 50 unita' sopra la trincea dove si sta (giocatore a z -36, perno a 15, prima della presa a 62 unita' dal
    // perno): chinandosi sulla maniglia la testa arriva sopra il bordo e i passi veri ci portavano il soldato, che saliva
    // sul rialzo (z 3, telecamera 40 unita' piu' in alto: tests\sh_baz23) e da li' la maniglia non si riprendeva piu'
    // ("quando mi avvicino ci sale un po' sopra", utente 28/12). La testa puo' sporgersi, il corpo no
    if (g_sh_ground_near) {
        float upm = cfg().vr_units_per_meter, R = 1.3f * upm;
        vm::Vec3 W = body_origin_world();
        float hv[3] = {hx, 0, hz};
        vm::Vec3 dw = body_to_world(hv, false);
        float tx = W.x + dw.x - g_sh_org.x, ty = W.y + dw.y - g_sh_org.y, tl = sqrtf(tx * tx + ty * ty);
        if (getenv("PCVR_SH_HANDLE_LOG") && g_frame_no % 25 == 0) logf("mohaa: (prova) passi veri vicino all'arma a terra: soldato %.0f %.0f, testa a %.0f unita' dal perno (%.2f %.2f)", W.x, W.y, tl, hx, hz);
        if (tl < R) {
            float wx = W.x - g_sh_org.x, wy = W.y - g_sh_org.y, wl = sqrtf(wx * wx + wy * wy);
            float k = tl > 1 ? R / tl : 0;
            vm::Vec3 nt = tl > 1 ? vm::Vec3{g_sh_org.x + tx * k, g_sh_org.y + ty * k, 0}
                                 : vm::Vec3{g_sh_org.x + (wl > 1 ? wx / wl * R : R), g_sh_org.y + (wl > 1 ? wy / wl * R : 0), 0};
            vm::Vec3 nb = world_dir_to_body(vm::Vec3{nt.x - W.x, nt.y - W.y, 0});
            hx = nb.x / upm; hz = nb.z / upm;
            if (wl < R) { hx = hz = 0; }   // gia' dentro (abbrivio): non piu' verso l'arma
            static int said = 0;
            if (said++ % 300 == 0) logf("mohaa: passi veri: testa sopra l'arma fissa a terra (%.0f cm dal perno): il soldato resta a 1,3 m", tl / upm * 100);
        }
    }
    float hl = sqrtf(hx * hx + hz * hz);
    if (stick_mag > 0) { RS.driving = false; return; }
    if (was) {
        RS.still = ml < 0.001f ? RS.still + 1 : 0;
        if (RS.still > 45) {   // contro un muro: si smette di spingere finche' la testa non si sposta di 15 cm
            RS.blocked = true; RS.blk_x = hx; RS.blk_z = hz; RS.driving = false; RS.still = 0;
            logf("mohaa: passi veri: il personaggio non riesce ad avanzare (muro?)");
            return;
        }
    }
    if (RS.blocked) {
        if (sqrtf((hx - RS.blk_x) * (hx - RS.blk_x) + (hz - RS.blk_z) * (hz - RS.blk_z)) < 0.15f) return;
        RS.blocked = false;
    }
    RS.driving = hl > 0.10f || (was && hl > 0.03f);
    if (!RS.driving) {
        if (was && getenv("PCVR_ROOM_LOG")) logf("mohaa: (prova) passi veri: fermo, testa a %.3f %.3f, percorsi %.2f m", hx, hz, RS.moved);
        return;
    }
    if (!RS.said) { RS.said = true; logf("mohaa: passi veri: il personaggio segue la testa"); }
    float view_rel = -wrap180(axes_of(g_view).yaw - A.body_yaw);
    float a = (atan2f(hx, hz) * DEG - view_rel) * RAD;
    float f = cosf(a), sd = sinf(a), mm = (std::max)(fabsf(f), fabsf(sd));
    float sp = (std::max)(0.15f, (std::min)(1.0f, hl * 2.0f));
    K.fwd = f / mm * sp;
    K.side = sd / mm * sp;
    K.moving = sp;
    if (getenv("PCVR_ROOM_LOG")) logf("mohaa: (prova) passi veri: testa %.3f %.3f, mosso %.3f %.3f, velocita' %.2f", hx, hz, m.x, m.z, sp);
}

void update_controls(float dt) {
    st::HandInfo* h = g_hand;
    bool any = g_hand_ok[0] || g_hand_ok[1];
    K.moving = K.turning = 0;
    K.fwd = K.side = 0;
    if (!C.controllers || !any || !eng::ok) return;

    if ((g_hand_ok[1] && h[1].trigger > 0.5f) || (g_hand_ok[0] && h[0].trigger > 0.5f)) g_fire_ms = GetTickCount64();   // (traccianti della .30 della jeep)
    bool in[N_IN] = {h[0].trigger > 0.5f, h[1].trigger > 0.5f, h[0].squeeze > 0.5f, h[1].squeeze > 0.5f,
                     h[0].primary, h[0].secondary, h[1].primary, h[1].secondary, h[0].menu, h[0].stick_click,
                     h[1].stick_click, false, false, false, false};
    // levetta destra su/giu' = azioni (con la mira con la mano); con aim = levetta guarda su/giu'
    if (C.aim_hand) {
        bool up_prev = K.prev[R_UP], dn_prev = K.prev[R_DOWN];
        in[R_UP] = h[1].stick_y > (up_prev ? 0.5f : 0.8f) && fabsf(h[1].stick_x) < 0.6f;
        in[R_DOWN] = h[1].stick_y < (dn_prev ? -0.5f : -0.8f) && fabsf(h[1].stick_x) < 0.6f;
    }
    {
        bool l_prev = K.prev[R_LEFT], r_prev = K.prev[R_RIGHT];
        in[R_LEFT] = h[1].stick_x < (l_prev ? -0.5f : -0.8f) && fabsf(h[1].stick_y) < 0.6f;
        in[R_RIGHT] = h[1].stick_x > (r_prev ? 0.5f : 0.8f) && fabsf(h[1].stick_y) < 0.6f;
    }
    bool raw_grip[2] = {in[L_GRIP], in[R_GRIP]};
    // selezione rapida delle armi aperta: l'impugnatura destra prende la miniatura (non e' "usa")
    bool wheel_grip = wheel_update(g_hand_ok[1] && h[1].squeeze > 0.5f);
    if (wheel_grip) in[R_GRIP] = false;
    mg_controls(in);   // mitragliatrice fissa: le impugnature sulle maniglie non sono "usa" / livello alternativo
    touch_use_update();
    // la sinistra che tiene il fucile (due mani) stringe l'impugnatura: non e' il livello alternativo (X ricarica)
    bool layer = g_layer >= 0 && in[g_layer] && !(g_layer == 2 && two_hands_held());
    // sessione di regolazione del laser: la levetta su/giu' alza/abbassa il laser invece di cambiare arma (le armi
    // restano sul livello alternativo: impugnatura sinistra + levetta su/giu' = fucile / mitra; A/B = granata / pistola)
    // calibrazione: Y/Triangolo e' il pannello acceso/spento; con l'impugnatura sinistra non carica il salvataggio
    // rapido (premuto per sbaglio si perdeva la sessione, richiesta dell'utente 26/12)
    if (C.calib) {
        static bool y_prev = true;
        if (h[0].secondary && !y_prev && !layer) { g_calib_panel = !g_calib_panel; logf("mohaa: calibrazione: pannello %s", g_calib_panel ? "acceso" : "spento"); }
        y_prev = h[0].secondary;
        in[L_SEC] = false;
    }
    if (C.binoc_adjust && !layer && binoc_on()) {
        binoc_adjust_update(fabsf(h[1].stick_x) < 0.6f ? h[1].stick_y : 0, dt);
        in[R_UP] = in[R_DOWN] = false;
    } else if (C.calib && !layer && g_hand_ok[1]) {
        // calibrazione: levetta destra = regola, A/B = voce dopo/prima del pannello, Y = pannello, clic della levetta =
        // azzera la voce, X = poligono delle armi
        calib_update(h[1], dt);
        // X/Quadrato tenuto: poligono di selezione delle armi (la levetta destra qui regola); rilascio = prende l'arma
        // sotto la mano, come la levetta nel gioco (richiesta dell'utente 26/12)
        static bool x_prev = true;
        if (h[0].primary && !x_prev) wheel_toggle();
        if (!h[0].primary && x_prev) wheel_release();
        x_prev = h[0].primary;
        in[L_PRI] = false;
        g_calib_stick = true;
        in[R_UP] = in[R_DOWN] = in[R_LEFT] = in[R_RIGHT] = in[R_PRI] = in[R_SEC] = in[R_STICK] = false;
    } else if (C.laser_adjust && !layer && !grenade_in_hand()) {
        laser_adjust_update(fabsf(h[1].stick_x) < 0.6f ? h[1].stick_y : 0, dt);
        in[R_UP] = in[R_DOWN] = false;
    }
    // fucile col cannocchiale: lo zoom del gioco (colpo secondario) nasconde l'arma e il mirino VR: niente grilletto
    // sinistro senza livello (con il livello resta "sporgiti a sinistra")
    if (!layer && scope_weapon()) in[0] = false;
    // binocolo nella mano sinistra: il suo grilletto e' il "fuoco" del binocolo (activateitem del gioco: il punto
    // guardato, es. lo strike aereo), come il grilletto destro
    if (!layer && binoc_on()) {
        in[1] = in[1] || in[0];
        in[0] = false;
    }
    for (int g = 0; g < 2; g++) {   // impugnature: ogni pressione nel log (porta che non si apriva nel visore)
        int i = L_GRIP + g;
        if (raw_grip[g] && !K.grip_prev[g]) {
            static int n = 0;
            if (n++ < 300) {
                const char* what;
                if (i == R_GRIP && sh_handle_busy()) what = "maniglia dell'arma fissa a terra";
                else if (!in[i]) what = i == R_GRIP && wheel_grip ? "selezione armi" : "bloccata (mitragliatrice fissa vicina)";
                else if (i == g_layer) what = "livello alternativo (tenuta)";
                else if (layer && g_act_alt[i].kind != Action::None) what = g_act_alt[i].cmd.c_str();
                else what = g_act[i].cmd.c_str();
                logf("mohaa: impugnatura %s premuta (%.2f)%s: %s", g ? "destra" : "sinistra", h[g].squeeze,
                     layer && i != g_layer ? ", sinistra tenuta" : "", what);
            }
        }
        K.grip_prev[g] = raw_grip[g];
    }
    // levetta sinistra tenuta premuta: opzioni VR (richiesta dell'utente 24/12; prima con l'impugnatura sinistra, e la
    // pressione lunga da sola spegneva laser e puntino: ora solo dalle opzioni, voce Crosshair). Il click non fa la sua azione
    {
        opt_ingame(in[L_STICK]);
        if (opt_combo_used()) K.lstick_long = true;
    }
    for (int i = 0; i < N_IN; i++) {
        if (i == g_layer) { K.prev[i] = in[i]; continue; }
        bool edge = in[i] && !K.prev[i], rel = !in[i] && K.prev[i];
        if (edge) K.layer_at_press[i] = layer;
        bool alt = K.layer_at_press[i] && g_act_alt[i].kind != Action::None;
        const Action& a = alt ? g_act_alt[i] : g_act[i];
        if (i == 0) {
            // le due levette premute insieme: taratura del rollio (si fa col fucile tenuto a due mani, l'utente); i
            // click e le pressioni lunghe delle due levette (corsa, laser, salvataggio, ricentro) non scattano
            bool both = in[L_STICK] && in[R_STICK];
            if (both && !K.both_sticks) roll_calibrate();
            if (both) { K.lstick_long = true; K.recentered_this_hold = true; }
            K.both_sticks = both || (K.both_sticks && (in[L_STICK] || in[R_STICK]));
        }
        if (i == R_STICK && a.kind == Action::Recenter) {
            // ricentro tenendo premuta la levetta (recenter_hold secondi)
            if (in[i]) {
                K.rstick_hold += dt;
                if (K.rstick_hold >= C.recenter_hold && !K.recentered_this_hold) { st::recenter(); K.recentered_this_hold = true; }
            } else {
                // click breve: r_stick_tap (salvataggio rapido)
                if (K.prev[i] && !K.recentered_this_hold && !C.r_stick_tap.empty()) {
                    hold_cmd(C.r_stick_tap, i, true);
                    logf("mohaa: levetta destra (click): '%s'", C.r_stick_tap.c_str());
                }
                K.rstick_hold = 0; K.recentered_this_hold = false;
            }
        } else if (i == L_STICK && !alt) {
            // levetta sinistra: click = la sua azione al rilascio; tenuta OPT_HOLD secondi = opzioni VR (sopra)
            if (in[i]) {
                K.lstick_hold += dt;
            } else {
                if (K.prev[i] && !K.lstick_long) {
                    do_action(a, i, alt, true, true, false);
                    do_action(a, i, alt, false, false, true);
                }
                K.lstick_hold = 0; K.lstick_long = false;
            }
        } else if (i == L_STICK && alt) {
            // con l'impugnatura sinistra: l'azione alternativa al rilascio (tenuta = opzioni VR anche qui, sopra)
            if (!in[i]) {
                if (K.prev[i] && !K.lstick_long) {
                    do_action(a, i, alt, true, true, false);
                    do_action(a, i, alt, false, false, true);
                }
                K.lstick_hold = 0; K.lstick_long = false;
            }
        } else if (i == R_GRIP && !alt && sh_handle_busy()) {
            // arma fissa a terra di Spearhead: l'impugnatura destra prende la maniglia (sh_handle_update), niente "usa"
            // del gioco (ogni pressione saliva o scendeva: "si stacca dopo che ho ripremuto il grip", utente 28/12)
            if (rel) do_action(a, i, alt, false, false, true);
        } else if (i == R_GRIP && !alt && a.kind == Action::Hold && a.cmd == "+use" && (TU.active || (edge && touch_reach() && g_hand_touch && !mg_near_any()))) {
            if (edge && !TU.active) {
                TU = TouchUse{}; TU.active = true; TU.down = true;
                logf("mohaa: usa: mano sulla superficie e impugnatura destra: vista del gioco verso la mano");
            }
            if (rel) TU.down = false;
        } else if (in[i] || K.prev[i]) {
            do_action(a, i, alt, in[i], edge, rel);
        }
        K.prev[i] = in[i];
    }

    // levetta sinistra: direzione nel corpo (testa, controller sinistro o arma), poi rispetto alla vista del gioco
    float lx = dz(h[0].stick_x), ly = dz(h[0].stick_y);
    float mag = sqrtf(lx * lx + ly * ly);
    if (mag > 1) { lx /= mag; ly /= mag; mag = 1; }
    if (mag > 0) {
        // imbardata (gradi, + = a destra) della direzione di riferimento nello spazio del corpo
        float ref = 0;
        if (C.move_dir == "mano_sinistra" && g_hand_ok[0]) {
            vm::Vec3 d = vm::qrot(vm::Quat{h[0].q[0], h[0].q[1], h[0].q[2], h[0].q[3]}, {0, 0, 1});
            ref = atan2f(d.x, d.z) * DEG;
        } else if (C.move_dir == "testa") {
            float q[4], p[3];
            if (st::head_pose(q, p)) {
                vm::Vec3 d = vm::qrot(vm::Quat{q[0], q[1], q[2], q[3]}, {0, 0, 1});
                ref = atan2f(d.x, d.z) * DEG;
            }
        } else {
            ref = A.active ? -wrap180(A.tgt_yaw - A.body_yaw) : 0;   // arma
        }
        // vista del gioco rispetto al corpo (+ = a destra)
        float view_rel = 0;
        if (A.active && g_have_view) view_rel = -wrap180(axes_of(g_view).yaw - A.body_yaw);
        float stick_ang = atan2f(lx, ly) * DEG;            // 0 = avanti, + = a destra
        float a = (ref + stick_ang - view_rel) * RAD;      // rispetto alla vista del gioco
        // velocita' piena del gioco in quella direzione (il gioco ha solo corsa e camminata: la velocita' e'
        // max(|avanti|, |lato|)): il componente maggiore va a 1
        float f = cosf(a), sd = sinf(a), m = (std::max)(fabsf(f), fabsf(sd));
        K.fwd = f / m;
        K.side = sd / m;
        K.moving = mag;
        if (C.same_speed && eng::same_speed_on()) {
            // il gioco ora va alla stessa velocita' in ogni direzione rispetto alla sua vista (la mano): la sua
            // riduzione (indietro 0.8, di lato 0.85, ciascuna due volte come in PM_CmdScale) si rifa' qui rispetto
            // alla direzione di riferimento (la testa): indietro e di lato piu' piano come nel gioco, ma la mano non
            // conta (richiesta dell'utente 16/12). Meno frazione del fotogramma = velocita' proporzionalmente minore.
            float F = cosf(stick_ang * RAD), S = sinf(stick_ang * RAD);
            float mx0 = (std::max)(fabsf(F), fabsf(S));
            F /= mx0; S /= mx0;
            float fs = F < 0 ? F * 0.8f : F, ss = S * 0.85f;
            float k = (std::max)(fabsf(fs), fabsf(ss)) * sqrtf(fs * fs + ss * ss) / sqrtf(F * F + S * S);
            K.fwd *= k;
            K.side *= k;
        }
    }
    if (getenv("PCVR_SPEED_LOG")) {   // prova: velocita' orizzontale del soldato (unita'/s) e pulsanti mandati al gioco
        static vm::Vec3 p0{}; static ULONGLONG t0 = 0;
        ULONGLONG tn = GetTickCount64();
        if (!t0) { p0 = body_origin_world(); t0 = tn; }
        else if (tn - t0 >= (ULONGLONG)(getenv("PCVR_SPEED_MS") ? atoi(getenv("PCVR_SPEED_MS")) : 500)) {
            vm::Vec3 p1 = body_origin_world();
            float sp = sqrtf((p1.x - p0.x) * (p1.x - p0.x) + (p1.y - p0.y) * (p1.y - p0.y)) / ((tn - t0) / 1000.0f);
            float hd = atan2f(p1.y - p0.y, p1.x - p0.x) * DEG;   // direzione del movimento nel mondo del gioco
            logf("mohaa: (prova) velocita' %.0f unita'/s, levetta %.2f, avanti %.2f lato %.2f, mano rispetto alla testa %.0f gradi, "
                 "movimento a %.0f gradi dal corpo (vista del gioco %.0f, beccheggio %.0f)",
                 sp, mag, K.fwd, K.side, A.active ? wrap180(A.tgt_yaw - A.body_yaw) : 0.0f, wrap180(hd - A.body_yaw),
                 g_have_view ? wrap180(axes_of(g_view).yaw - A.body_yaw) : 0.0f, g_have_view ? axes_of(g_view).pitch : 0.0f);
            p0 = p1; t0 = tn;
        }
    }
    if (mg_veh_stick()) { K.fwd = K.side = 0; K.moving = 0; mag = 0; }   // la levetta sinistra gira la .30 della jeep
    // carro armato: la levetta guida il mezzo com'e' (avanti/indietro = marcia, lato = sterzo, comandi del gioco), non
    // girata verso la testa o la mano (in tests\tank1 la levetta a destra diventava avanti 0,35 + lato 1)
    if (tank_on()) { K.fwd = ly; K.side = lx; K.moving = mag; }
    if (mag > 0.15f) g_walk_frame = g_frame_no;
    roomscale(mag);
    // camminare con la levetta poco inclinata
    // anche coi passi veri (il personaggio segue la testa, ~1 m/s: molto sotto il passo del gioco): prima andava in
    // corsa, piu' rumorosa (nelle animazioni del gioco i passi sono "walk" o "run"; richiesta dell'utente 16/12)
    bool walk = (mag > 0.01f && mag < C.run_threshold) || (mag <= 0.01f && RS.driving);
    if (walk != K.walk_auto && !C.walk_cmd.empty()) {
        if (getenv("PCVR_ROOM_LOG")) logf("mohaa: (prova) modalita' passo %s (levetta %.2f, passi veri %d)", walk ? "si'" : "no", mag, (int)RS.driving);
        hold_cmd(C.walk_cmd, 40, walk == C.walk_when_held);
        K.walk_auto = walk;
    }

    // levetta destra: girare (scatti o continua)
    float rx = dz(h[1].stick_x), ry = dz(h[1].stick_y);
    bool calib_took = g_calib_stick;   // la levetta la usa la calibrazione: non si gira
    g_calib_stick = false;
    if (calib_took) { rx = ry = 0; K.snap_armed = false; }
    float turn = 0;   // gradi, + = a destra
    // con l'impugnatura sinistra e azioni alt_ sulla levetta destra a sinistra/destra non si gira
    bool lr_alt = layer && (g_act_alt[R_LEFT].kind != Action::None || g_act_alt[R_RIGHT].kind != Action::None);
    if (lr_alt || K.layer_at_press[R_LEFT] && K.prev[R_LEFT] || K.layer_at_press[R_RIGHT] && K.prev[R_RIGHT]) {
        K.snap_armed = false;   // niente scatto lasciando l'impugnatura con la levetta ancora spinta
    } else if (C.turn == "no" || calib_took) {
        // rotazione con la levetta spenta (opzioni VR), o levetta presa dalla calibrazione
    } else if (C.turn == "continua") {
        turn = rx * C.turn_speed * dt;
        K.turning = fabsf(rx);
    } else {
        if (fabsf(h[1].stick_x) < 0.3f) K.snap_armed = true;
        if (K.snap_armed && fabsf(h[1].stick_x) > 0.7f && !in[R_UP] && !in[R_DOWN]) {
            turn = (h[1].stick_x > 0 ? 1 : -1) * C.snap_deg;
            K.snap_armed = false;
            K.turning = 1;
        }
    }
    // sulla mitragliatrice si gira con le mani (sulla .30 della jeep: girandosi col visore, MG.ring)
    if (mg_mounted()) turn = 0;
    // nel carro si gira solo il corpo (la torretta la punta la mano: cl.viewangles non conta)
    if (tank_on() && turn != 0) { if (A.active) A.body_yaw = wrap180(A.body_yaw - turn); turn = 0; }
    if (eng::viewangles && turn != 0) {
        if (A.active) A.body_yaw = wrap180(A.body_yaw - turn);
        eng::viewangles[1] -= turn;   // il gioco gira subito con il corpo
    }
    if (!C.aim_hand && eng::viewangles && C.pitch_speed > 0 && ry != 0)
        eng::viewangles[0] = (std::max)(-85.0f, (std::min)(85.0f, eng::viewangles[0] - ry * C.pitch_speed * dt));
}

// mira con la mano: angoli voluti dal controller destro (punto a crosshair_distance lungo la canna, visto dalla
// testa del gioco = origine del corpo). La vista disegnata = cl.viewangles + uno scarto del gioco (delta_angles del
// server, veicoli); la vista puo' arrivare in ritardo di qualche fotogramma (sul camion di m1l1 il gioco non predice):
// una correzione in retroazione andrebbe in oscillazione. Si stima lo scarto (vista - cl.viewangles di "lag"
// fotogrammi prima) e si scrivono gli angoli voluti meno lo scarto (anello aperto).
int g_frame_no = 0;   // fotogrammi (on_frame_begin)

struct AimHist {
    float cl_yaw[64] = {}, cl_pitch[64] = {};
    unsigned n = 0;
    float off_yaw = 0, off_pitch = 0;
    bool have_off = false;
    int off_frame = 0;            // fotogramma dell'ultimo aggiornamento dello scarto
    int lag = 6;                  // fotogrammi fra la scrittura di cl.viewangles e la vista disegnata (stimato)
    // prova del ritardo (GAME step)
    int step_frames = 0;
    float step_base = 0;
} H;

// Ritardo della vista rispetto a cl.viewangles, imparato quando la mira si muove: per ogni k (1..8 fotogrammi) lo
// scarto vista - cl di k fotogrammi prima; con il k giusto resta costante mentre la mano si muove, con gli altri no.
// Con il ritardo sicuro lo scarto si aggiorna a ogni fotogramma (anche con la mano che si muove): il rinculo delle
// armi (viewkick: la vista salta su di 1-2 gradi a ogni colpo e poi torna) si segue subito. Prima si aggiornava solo
// con la mira ferma da 9 fotogrammi: col tremolio vero della mano lo scarto restava quello del rinculo e il colpo
// dopo partiva 1-1,5 gradi sotto il laser (Thompson, prova dell'utente).
struct LagEst {
    float err[9] = {};            // errore medio (gradi) per ritardo k
    float prev_y[9] = {}, prev_p[9] = {};
    bool have_prev = false;
    int L = 0;                    // ritardo sicuro (0 = non ancora)
    int moving_frames = 0;
} LE;

bool aim_offset_continuous(const ViewAxes& v) {
    if (H.n < 12) return false;
    float cy[9], cp[9];
    for (int k = 1; k <= 8; k++) {
        cy[k] = wrap180(v.yaw - H.cl_yaw[(H.n - k) & 63]);
        cp[k] = v.pitch - H.cl_pitch[(H.n - k) & 63];
    }
    float mv = fabsf(wrap180(H.cl_yaw[(H.n - 1) & 63] - H.cl_yaw[(H.n - 2) & 63])) +
               fabsf(H.cl_pitch[(H.n - 1) & 63] - H.cl_pitch[(H.n - 2) & 63]);
    if (LE.have_prev && mv > 0.03f) {
        LE.moving_frames++;
        for (int k = 1; k <= 8; k++) {
            float d = fabsf(wrap180(cy[k] - LE.prev_y[k])) + fabsf(cp[k] - LE.prev_p[k]);
            LE.err[k] = LE.err[k] * 0.95f + (std::min)(d, 5.0f) * 0.05f;
        }
        if (LE.moving_frames > 30) {
            int best = 1, second = 0;
            for (int k = 2; k <= 8; k++) if (LE.err[k] < LE.err[best]) best = k;
            float sec = 1e9f;
            for (int k = 1; k <= 8; k++) if (k != best && LE.err[k] < sec) { sec = LE.err[k]; second = k; }
            // isteresi: un ritardo imparato resta finche' un altro non e' chiaramente migliore (il rinculo alza
            // l'errore di tutti per qualche fotogramma)
            int L = LE.L;
            if (!L) L = LE.err[best] < 0.5f * sec ? best : 0;
            else if (best != L && LE.err[best] < 0.5f * LE.err[L]) L = best;
            if (L != LE.L) logf("mohaa: ritardo della vista %s (%d fotogrammi; errori %.3f / %.3f)",
                               L ? "imparato" : "incerto", L ? L : best, LE.err[best], sec);
            LE.L = L;
            (void)second;
        }
    }
    float dL = LE.L && LE.have_prev ? fabsf(wrap180(cy[LE.L] - LE.prev_y[LE.L])) + fabsf(cp[LE.L] - LE.prev_p[LE.L]) : 99;
    for (int k = 1; k <= 8; k++) { LE.prev_y[k] = cy[k]; LE.prev_p[k] = cp[k]; }
    LE.have_prev = true;
    if (!LE.L || !C.aim_continuous) return false;
    // la vista deve seguire cl.viewangles: se il gioco la tiene lui (scala, filmati) lo scarto cambierebbe a ogni
    // fotogramma e inseguirlo farebbe scappare cl.viewangles; si usa solo se e' stabile (rinculo: pochi decimi)
    if (dL > 0.6f || A.no_follow > 0) return false;
    float ny = cy[LE.L], np_ = cp[LE.L];
    if (fabsf(wrap180(ny - H.off_yaw)) > 10 || fabsf(np_ - H.off_pitch) > 10) return false;   // salto: regola vecchia
    H.off_yaw = ny;
    H.off_pitch = np_;
    H.have_off = true;
    H.off_frame = g_frame_no;
    return true;
}

float aim_distance();
void aim_estimate_offset(const ViewAxes& v) {
    {   // PCVR_VT_LOG=8: jeep nel modo fucile, ogni fotogramma: vista, cl.viewangles, mira, angoli della jeep
        const char* vl = getenv("PCVR_VT_LOG");
        if (vl && vl[0] == '8' && g_vt_ent && H.n) __try {
            const BYTE* vh = *(const BYTE* const*)(g_vt_ent + (eng::is_spearhead() ? 0x8DC : 0x7AC));
            const float* an = vh ? (const float*)(vh + 0x20) : nullptr;
            logf("mohaa: (vt8) vista %.2f %.2f, cl %.2f %.2f, mira %.2f %.2f, scarto %.2f %.2f, jeep %.2f %.2f %.2f, laser %.1f m", v.pitch, v.yaw,
                 H.cl_pitch[(H.n - 1) & 63], H.cl_yaw[(H.n - 1) & 63], A.tgt_pitch, A.tgt_yaw, H.off_pitch, H.off_yaw,
                 an ? an[0] : 0.0f, an ? an[1] : 0.0f, an ? an[2] : 0.0f, aim_distance());
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
    if (aim_offset_continuous(v)) return;
    // con cl.viewangles fermo da almeno lag+3 fotogrammi, lo scarto e' la differenza attuale
    int need = H.lag + 3;
    if (H.n < (unsigned)need) return;
    float y0 = H.cl_yaw[(H.n - 1) & 63], p0 = H.cl_pitch[(H.n - 1) & 63];
    for (int i = 2; i <= need; i++) {
        if (fabsf(wrap180(H.cl_yaw[(H.n - i) & 63] - y0)) > 0.05f || fabsf(H.cl_pitch[(H.n - i) & 63] - p0) > 0.05f) return;
    }
    float ny = wrap180(v.yaw - y0), np_ = v.pitch - p0;
    if (getenv("PCVR_AIM_LOG") && (fabsf(wrap180(ny - H.off_yaw)) > 0.2f || fabsf(np_ - H.off_pitch) > 0.2f))
        logf("mohaa: (prova) scarto vista-cl stimato %.2f %.2f -> %.2f %.2f (vista %.2f %.2f)", H.off_yaw, H.off_pitch, ny, np_, v.yaw, v.pitch);
    H.off_yaw = ny;
    H.off_pitch = np_;
    H.have_off = true;
    H.off_frame = g_frame_no;
}

void aim_record() {
    if (!eng::viewangles) return;
    H.cl_yaw[H.n & 63] = eng::viewangles[1];
    H.cl_pitch[H.n & 63] = eng::viewangles[0];
    H.n++;
}

float aim_distance();
void barrel_ray(vm::Vec3& o, vm::Vec3& d, float* start);
void laser_ray(vm::Vec3& o, vm::Vec3& d, float* start);
bool mg_aim(float& yaw, float& pitch);
bool mg_ray(vm::Vec3& o, vm::Vec3& d);
bool mg_mounted();

// prova: oggetto Player del server (gamex86), trovato cercando in memoria gli angoli degli occhi (Player+0x714:
// beccheggio, imbardata, 0) uguali alla vista, con la tabella virtuale dentro gamex86. Per la traccia dei colpi.
const BYTE* g_player_obj = nullptr;
const BYTE* g_player_cand[2] = {};
int find_player(float pitch, float yaw) {
    HMODULE gm = GetModuleHandleA("gamex86.dll");
    if (!gm) return 0;
    uintptr_t lo = (uintptr_t)gm, hi = lo + 0x400000;
    int found = 0;
    MEMORY_BASIC_INFORMATION mbi;
    for (uintptr_t a = 0x10000; a < 0x7FFF0000 && VirtualQuery((void*)a, &mbi, sizeof mbi); a = (uintptr_t)mbi.BaseAddress + mbi.RegionSize) {
        if (mbi.State != MEM_COMMIT || mbi.Type != MEM_PRIVATE || !(mbi.Protect & (PAGE_READWRITE)) || (mbi.Protect & PAGE_GUARD)) continue;
        const BYTE* b = (const BYTE*)mbi.BaseAddress;
        size_t n = mbi.RegionSize;
        for (size_t i = 0; i + 0x720 <= n; i += 4) {
            const float* f = (const float*)(b + i + 0x714);
            if (!(f[0] == f[0]) || !(f[1] == f[1]) || fabsf(f[1]) > 1000) continue;
            if ((fabsf(f[0] - pitch) > 0.3f && fabsf(f[0] + pitch) > 0.3f) || f[2] != 0) continue;
            float dy = fmodf(f[1] - yaw + 720.0f, 360.0f);
            if (dy > 0.3f && dy < 359.7f) continue;
            uintptr_t vt = *(const uintptr_t*)(b + i);
            if (vt < lo || vt >= hi) continue;
            if (found < 2) g_player_cand[found] = b + i;
            if (!found) g_player_obj = b + i;
            logf("mohaa: (prova) Player? %p (tabella %p, occhi %.2f %.2f)", b + i, (void*)vt, f[0], f[1]);
            found++;
        }
    }
    return found;
}

void read_player_eyes(float& p, float& y, int k = 0) {
    const BYTE* o = g_player_cand[k];
    if (!o) return;
    __try { p = *(const float*)(o + 0x714); y = *(const float*)(o + 0x718); }
    __except (EXCEPTION_EXECUTE_HANDLER) { g_player_cand[k] = nullptr; }
}

// sussulto quando si viene colpiti: il gioco alza e gira la vista di colpo (30 gradi in su e 11 di lato con
// cl.viewangles fermo, seminterrato di m1l2a) e in un secondo circa la riporta dov'era. Prendere quel salto come nuovo
// scarto vista-cl girava cl.viewangles; quando il gioco riportava la vista lo scarto non lo seguiva piu': errore
// crescente, mira sospesa e corpo rigirato ogni 2 s mentre ti sparano (tests\hit6). Durante il sussulto lo scarto
// resta quello di prima (la vista sussulta e torna come senza VR) e non conta come "il gioco comanda la vista".
struct Flinch { int frames = 0; float prev_dev = 0; int n = 0; } FL;

void flinch_update(const ViewAxes& v) {
    // dopo un caricamento o una reinizializzazione del corpo lo scarto e' ancora una prima stima: niente sussulti
    static int inits = -1, quiet = 0;
    if (g_body_inits != inits) { inits = g_body_inits; quiet = 90; }
    int k = LE.L ? LE.L : H.lag;
    // arma fissa di Spearhead: la vista del gioco arriva lenta dietro alla mira (l'arma gira piano): non e' un sussulto.
    // Preso per un colpo, lo scarto restava fermo e il flak di t1l3 non girava (tests\sh_flak1/2: 35 gradi fermi con
    // la mira a 5 o 65)
    if (quiet > 0 || !H.have_off || H.n <= (unsigned)k || A.no_follow >= 45 || g_sh_turret) {
        if (quiet > 0) quiet--;
        FL.frames = 0; FL.prev_dev = 0; return;
    }
    float dy = wrap180(v.yaw - H.cl_yaw[(H.n - k) & 63] - H.off_yaw), dp = v.pitch - H.cl_pitch[(H.n - k) & 63] - H.off_pitch;
    float dev = sqrtf(dy * dy + dp * dp);
    if (dev - FL.prev_dev > 5) {   // anche un colpo nuovo mentre la vista sta ancora tornando
        if (FL.n++ < 20) logf("mohaa: sussulto (colpito?): vista spostata di %.1f gradi (%.1f di lato, %.1f in alto), scarto vista-cl tenuto", dev, dy, dp);
        FL.frames = 150;
    } else if (FL.frames > 0) {
        if (dev < 2 && FL.frames < 140) FL.frames = 0;   // tornata
        else FL.frames--;
    }
    FL.prev_dev = dev;
}

// Jeep nel modo fucile (opzione "like a rifle"): il gioco gira l'arma e la vista con cl.viewangles, ma la vista e' nel
// sistema della jeep (beccheggio e rollio della jeep aggiunti). Lo scarto vista-cl trattato come fisso nel mondo
// cambiava a ogni pendenza (25 gradi fra discesa e piano, sh_fucile3) e veniva aggiornato di rado (i cambi di pendenza
// sembravano sussulti): colpo fino a 6 gradi sopra il laser (l'utente 25/12: "non sempre il colpo va dove segna il
// laser"). Qui lo scarto si tiene nel sistema della jeep e si aggiorna a ogni fotogramma.
struct VtRifle {
    bool have = false, good = false, world = false;
    float kp = 0, kyA = 0, kyW = 0, eA = 0, eW = 0;
    int far_n = 0, farA = 0, farW = 0, settle = 0, settle_max = 0;
    float pvy = 0, pvp = 0;
} VR8;
bool vt_rifle_on() { return g_vt_ent && g_vt_have_jang && C.mg_jeep_rifle && !mg_mounted(); }
// scrive cl.viewangles; false = non nel modo fucile sulla jeep
bool vt_rifle_write(const ViewAxes& v) {
    if (!vt_rifle_on()) { VR8.have = VR8.good = false; return false; }
    // nella scena la vista e' della telecamera del gioco: niente stime, e alla fine si rifanno (dopo la scena
    // l'imbardata della jeep si somma)
    if (g_vt_cine) { VR8.have = VR8.good = false; VR8.world = false; return true; }   // (la regola scelta resta: stesso livello)
    int k = LE.L ? LE.L : H.lag;
    float lvp, lvy, ltp, lty;
    // il gioco somma alla vista beccheggio e imbardata della jeep (come per l'arma scritta nel modo postazione):
    // scarto vista - cl - angoli della jeep costante entro 1,5 gradi, contro 3-5 con la rotazione nel sistema della
    // jeep, che dopo una girata della mano lasciava la vista 15 gradi prima della mira (sh_fucile3/21; l'utente
    // 25/12: "ho mirato sul nemico sulla montagna e ha preso il muro a fianco a me")
    // L'imbardata della jeep pero' si somma solo dopo la scena sulla collina: prima la vista ha l'imbardata del mondo
    // (come B per la postazione). Con la somma, nelle curve strette dell'inizio la vista andava di lato fino a 47 gradi
    // (sh_fucile23; l'utente 25/12: "io punto dritto ma il colpo va a fianco a me"). Si tengono le due regole, ognuna
    // col suo scarto, e si usa quella che prevede meglio la vista
    float jp = wrap180(g_vt_jang[0]), jy = g_vt_jang[1];
    lvp = v.pitch - jp; lvy = wrap180(v.yaw - jy);
    ltp = (std::max)(-87.0f, (std::min)(87.0f, A.tgt_pitch)) - jp; lty = wrap180(A.tgt_yaw - jy);
    // l'arma si ferma a 45 gradi in alto e in basso nella jeep (limiti del gioco): oltre, la vista resta li' e lo
    // scarto misurato non e' lo scarto (inseguito, cl.viewangles scappava fino a 122 gradi, sh_fucile10). Il
    // beccheggio si stima solo con vista e mira entro 40 gradi; la mira si chiede entro 44
    const float LIM = 40.0f;
    bool inside = fabsf(lvp) < LIM && fabsf(ltp) < LIM;
    ltp = (std::max)(-44.0f, (std::min)(44.0f, ltp));
    if (H.n > (unsigned)k) {
        float mp = lvp - H.cl_pitch[(H.n - k) & 63], my = wrap180(lvy - H.cl_yaw[(H.n - k) & 63]);
        float myW = wrap180(v.yaw - H.cl_yaw[(H.n - k) & 63]);   // regola del mondo
        if (!VR8.have) {
            VR8.kp = mp; VR8.kyA = my; VR8.kyW = myW; VR8.have = true; VR8.good = inside;
            VR8.far_n = VR8.farA = VR8.farW = 0; VR8.eA = VR8.eW = 0;
            VR8.settle = 20; VR8.settle_max = 150;
        }
        // dopo caricamento o fine della scena la vista arriva dopo cl e l'arma gira piano: si aspetta che la vista sia
        // ferma da 20 fotogrammi (al massimo 150) e allora si prende la misura. Prima la prima misura restava (vista di
        // 100 gradi di lato per un secondo dopo la scena, sh_fucile27); prendere la misura a ogni fotogramma, con la
        // vista in ritardo, la faceva oscillare (sh_fucile29)
        bool vstill = fabsf(wrap180(v.yaw - VR8.pvy)) < 0.5f && fabsf(v.pitch - VR8.pvp) < 0.5f;
        VR8.pvy = v.yaw; VR8.pvp = v.pitch;
        if (VR8.settle > 0) {
            VR8.settle = vstill ? VR8.settle - 1 : 20;
            if (--VR8.settle_max <= 0) VR8.settle = 0;
            if (VR8.settle == 0) {
                VR8.kyA = my; VR8.kyW = myW; VR8.farA = VR8.farW = 0;
                if (inside) { VR8.kp = mp; VR8.good = true; VR8.far_n = 0; }
            }
            goto vt_write;
        }
        // scarti grandi = sussulti (colpi, esplosioni: tornano in mezzo secondo): non si inseguono; lontano per piu' di un
        // secondo = stima sbagliata, rifatta. In orizzontale sempre (nessun fine corsa), in verticale solo in zona
        auto upd = [](float m, float& K, int& far_) {
            float d = wrap180(m - K);
            if (fabsf(d) < 8) { K = wrap180(K + 0.1f * d); far_ = 0; }
            else if (++far_ > 90) { K = m; far_ = 0; }
            return fabsf(d);
        };
        float dA = upd(my, VR8.kyA, VR8.farA), dW = upd(myW, VR8.kyW, VR8.farW);
        VR8.eA += 0.03f * ((std::min)(dA, 30.0f) - VR8.eA);
        VR8.eW += 0.03f * ((std::min)(dW, 30.0f) - VR8.eW);
        bool w = VR8.world;
        if (!w && VR8.eA > 2.0f && VR8.eW < 0.5f * VR8.eA) w = true;
        else if (w && VR8.eW > 2.0f && VR8.eA < 0.5f * VR8.eW) w = false;
        if (w != VR8.world) {
            logf("mohaa: jeep, modo fucile: imbardata della vista %s (errori %.1f / %.1f)", w ? "del mondo" : "della jeep sommata", VR8.eW, VR8.eA);
            VR8.world = w;
        }
        if (inside) {
            if (!VR8.good) { VR8.kp = mp; VR8.good = true; VR8.far_n = 0; }
            else if (fabsf(mp - VR8.kp) < 8) { VR8.kp += 0.1f * (mp - VR8.kp); VR8.far_n = 0; }
            else if (++VR8.far_n > 90) { VR8.kp = mp; VR8.far_n = 0; }
        }
    }
vt_write:
    if (!VR8.have) return false;
    eng::viewangles[0] = wrap180(ltp - VR8.kp);
    eng::viewangles[1] = VR8.world ? wrap180(A.tgt_yaw - VR8.kyW) : wrap180(lty - VR8.kyA);
    return true;
}

void update_aim() {
    A.have_tgt = false;
    if (!g_have_view || !eng::viewangles) return;
    ViewAxes v = axes_of(g_view);
    if (H.step_frames > 0) {   // prova: quanti fotogrammi ci mette la vista a seguire cl.viewangles
        logf("mohaa: (prova) passo: cl.viewangles %.2f, vista %.2f (%+.2f dalla partenza)", eng::viewangles[1], v.yaw,
             wrap180(v.yaw - H.step_base));
        H.step_frames--;
    }
    if (!A.active || !g_hand_ok[1]) { aim_record(); return; }
    if (vt_rifle_on()) FL.frames = 0;   // la jeep nel modo fucile ha il suo scarto (vt_rifle_write)
    else flinch_update(v);
    if (FL.frames == 0) aim_estimate_offset(v);
    if (!H.have_off) {   // prima stima: come se la vista fosse gia' aggiornata
        H.off_yaw = wrap180(v.yaw - eng::viewangles[1]);
        H.off_pitch = v.pitch - eng::viewangles[0];
        H.have_off = true;
    }
    const st::HandInfo& h = g_hand[1];
    vm::Quat q{h.q[0], h.q[1], h.q[2], h.q[3]};
    vm::Vec3 o{h.p[0], h.p[1], h.p[2]};
    // senza arma in mano (scala: il gioco la rinfodera; holster) la vista del gioco segue la testa: sulla scala il
    // gioco sale o scende secondo dove guardi (global/mike_torso.st: LOOKING_UP "-30"), "usa" va dove guardi
    float hq[4], hp[3];
    bool head = C.unarmed_head && g_noweapon >= 10 && st::head_pose(hq, hp);
    if (head) { q = vm::Quat{hq[0], hq[1], hq[2], hq[3]}; o = vm::Vec3{hp[0], hp[1], hp[2]}; }
    vm::Vec3 bo, bd;
    if (!head) barrel_ray(bo, bd, nullptr);   // la mira segue la canna (laser), non il raggio del controller
    if (head != A.head_aim) {
        A.head_aim = head;
        logf("mohaa: vista del gioco dalla %s", head ? "testa (nessuna arma in mano)" : "mano (arma)");
    }
    vm::Vec3 d = vm::qrot(q, {0, 0, 1});
    if (!head) { o = bo; d = bd; }
    float D = head ? C.crosshair_distance : aim_distance();   // metri (laser: dove il raggio tocca il mondo)
    // binocolo: la vista del gioco (e "usa" del binocolo: il punto per lo strike) va dove guarda il binocolo, il centro
    // delle due immagini; punto lontano (200 m): binocolo e telecamera del gioco stanno a pochi cm
    if (head && binoc_on()) { binoc_aim(o, d); D = 200.0f; }
    vm::Vec3 t{o.x + d.x * D, o.y + d.y * D, o.z + d.z * D};
    if (!head) melee_aim(t);   // colpo col calcio: la vista va dove va la mano
    // il colpo parte dalla telecamera del gioco, che con il beccheggio si sposta (occhi del modello che si piega:
    // eye_shift): nello spazio del corpo e' a +o di body_full. Direzione dalla telecamera, non dall'origine del corpo
    // (prima: ~1 grado di scarto sul bancone a 1.6 m, tests\laser5)
    if (C.eye_comp) {
        vm::Mat4 bf = body_full(g_view);
        float upm = cfg().vr_units_per_meter;
        t.x -= bf.m[3][0] / upm; t.y -= bf.m[3][1] / upm; t.z -= bf.m[3][2] / upm;
    }
    if (tank_on() && getenv("PCVR_TANK_LOG") && g_frame_no % 45 == 0) {
        vm::Mat4 bf = body_full(g_view);
        logf("mohaa: (carro) raggio da %.2f %.2f %.2f dir %.2f %.2f %.2f, D %.1f, punto %.2f %.2f %.2f, spostamento %.1f %.1f %.1f, testa %d", o.x, o.y, o.z, d.x, d.y, d.z, D, t.x, t.y, t.z,
             bf.m[3][0], bf.m[3][1], bf.m[3][2], head ? 1 : 0);
    }
    float ty = atan2f(t.x, t.z) * DEG;                            // + = a destra del corpo
    float tp = atan2f(t.y, sqrtf(t.x * t.x + t.z * t.z)) * DEG;   // + = in su
    if (getenv("PCVR_FOLLOW_LOG") && g_frame_no % 5 == 0) {   // prova: da dove viene la mira voluta
        vm::Mat4 bf = body_full(g_view);
        logf("mohaa: (prova) mira: raggio da %.2f %.2f %.2f dir %.2f %.2f %.2f, D %.2f m, telecamera nel corpo %.1f %.1f %.1f, punto %.2f %.2f %.2f, testa %d",
             o.x, o.y, o.z, d.x, d.y, d.z, D, bf.m[3][0], bf.m[3][1], bf.m[3][2], t.x, t.y, t.z, head ? 1 : 0);
    }
    // mira ripida (mani giu' camminando): il punto del laser e' a terra quasi sotto la telecamera, a volte dietro, e la sua
    // imbardata saltava di 100-180 gradi a ogni piccolo movimento della mano: la vista del gioco si girava e il soldato
    // rallentava a 15-70 unita'/s o andava all'indietro (utente 23/12, tests\aa_mani_giu3). Oltre 55 gradi l'imbardata
    // passa a quella del controller (avanti + sopra: con la canna in verticale e' la parte di sopra a dire dov'e' avanti),
    // tutta sua oltre 80; il beccheggio non cambia (la direzione dei colpi non dipende dall'imbardata guardando in verticale)
    if (!head && g_hand_ok[1] && !mg_mounted() && !tank_on() && !g_sh_turret && !binoc_on()) {
        float elev = atan2f(fabsf(d.y), sqrtf(d.x * d.x + d.z * d.z)) * DEG;   // inclinazione della canna (non del punto:
        // con la canna oltre la verticale il laser tocca il pavimento dietro e la media fra dietro e avanti era a caso)
        const st::HandInfo& hh = g_hand[1];
        vm::Quat hq{hh.q[0], hh.q[1], hh.q[2], hh.q[3]};
        vm::Vec3 hf = vm::qrot(hq, {0, 0, 1}), hu = vm::qrot(hq, {0, 1, 0});
        float hx = hf.x - hu.x * hf.y, hzz = hf.z - hu.z * hf.y;   // avanti del controller in orizzontale
        bool past = d.x * hx + d.z * hzz < 0;   // canna oltre la verticale (in giu' e indietro): tutta dal controller
        if ((elev > 55 || past) && hx * hx + hzz * hzz > 1e-4f) {
            float w = past ? 1.0f : (std::min)(1.0f, (elev - 55) / 25);
            ty = wrap180(ty + wrap180(atan2f(hx, hzz) * DEG - ty) * w);
        }
    }
    // arma fissa di Spearhead (flak di t1l3, save dell'utente 21/12/2026): rotazione dove guarda il visore, alzo dalla
    // mano (sh_turret_head_yaw = 0: tutto dalla mano, come prima)
    // (arma a terra presa per la maniglia: la rotazione la da' la mano, utente 28/12)
    if (g_sh_turret && C.sh_turret_head_yaw && !g_sh_ground_mount) {
        float shq[4], shp[3];
        if (st::head_pose(shq, shp)) {
            vm::Vec3 hf = vm::qrot(vm::Quat{shq[0], shq[1], shq[2], shq[3]}, {0, 0, 1});
            if (fabsf(hf.x) + fabsf(hf.z) > 1e-3f) ty = atan2f(hf.x, hf.z) * DEG;
        }
    }
    A.tgt_yaw = wrap180(A.body_yaw - ty);
    A.tgt_pitch = -tp;
    A.hand_pitch_dbg = -tp;
    // cannone antiaereo di Spearhead: alto/basso della mano invertito (richiesta dell'utente 19/12/2026)
    if (g_sh_turret && C.sh_turret_invert) A.tgt_pitch = -A.tgt_pitch;
    // arma a terra lasciata: torna com'era alla presa, maniglia giu' (canna su) e imbardata, prima di scendere ("quando lo
    // rilascio deve cadere giu'", "non torna con la maniglia completamente giu' come prima", utente 28/12)
    if (g_sh_turret && g_sh_ground_mount && g_sh_drop > 0) { A.tgt_pitch = sh_ground_pitch0(); A.tgt_yaw = sh_ground_yaw0(); }
    {
        float gy;
        if (g_sh_turret && g_sh_ground_mount && g_sh_drop == 0 && sh_ground_yaw(gy)) A.tgt_yaw = gy;
    }
    mg_aim(A.tgt_yaw, A.tgt_pitch);   // mitragliatrice fissa: la direzione la danno le mani sulle maniglie
    if (TU.active) {   // "usa" toccando: la vista del gioco verso la punta delle dita della mano destra
        const st::HandInfo& hh = g_hand[1];
        vm::Vec3 hf = vm::qrot(vm::Quat{hh.q[0], hh.q[1], hh.q[2], hh.q[3]}, {0, 0, 1});
        vm::Vec3 u{hh.p[0] + hf.x * 0.08f, hh.p[1] + hf.y * 0.08f, hh.p[2] + hf.z * 0.08f};
        if (C.eye_comp) {
            vm::Mat4 bf = body_full(g_view);
            float upm = cfg().vr_units_per_meter;
            u.x -= bf.m[3][0] / upm; u.y -= bf.m[3][1] / upm; u.z -= bf.m[3][2] / upm;
        }
        A.tgt_yaw = wrap180(A.body_yaw - atan2f(u.x, u.z) * DEG);
        A.tgt_pitch = -atan2f(u.y, sqrtf(u.x * u.x + u.z * u.z)) * DEG;
    }
    A.have_tgt = true;
    if (getenv("PCVR_BINOC_LOG") && binoc_on() && g_frame_no % 30 == 0)
        logf("mohaa: (prova) binocolo: mira voluta %.2f %.2f, vista del gioco %.2f %.2f, asse %.3f %.3f %.3f, corpo %.2f",
             A.tgt_yaw, A.tgt_pitch, v.yaw, v.pitch, d.x, d.y, d.z, A.body_yaw);
    float ey = wrap180(A.tgt_yaw - v.yaw), ep = A.tgt_pitch - v.pitch;
    // la vista del gioco non segue (telecamera del gioco, filmato...): dopo un po' si lascia fare al gioco
    // errore come angolo fra le due direzioni, non come differenza d'imbardata: guardando in basso (pistola puntata ai
    // piedi, beccheggio 70-85 gradi) l'imbardata cambia molto per spostamenti piccoli e la differenza superava 25/60
    // gradi anche con la vista che seguiva: mira sospesa, corpo girato, pistola fuori posizione (tests\giu1)
    (void)ep;
    float err;
    {
        float y1 = A.tgt_yaw / DEG, p1 = A.tgt_pitch / DEG, y2 = v.yaw / DEG, p2 = v.pitch / DEG;
        float c = cosf(p1) * cosf(p2) * cosf(y1 - y2) + sinf(p1) * sinf(p2);
        err = acosf((std::max)(-1.0f, (std::min)(1.0f, c))) * DEG;
    }
    // salita/discesa dalla mitragliatrice: il gioco sposta la vista e cambia lo scarto vista-cl, per qualche fotogramma
    // la vista non e' dove la si vuole. Contarlo come "il gioco comanda" sospendeva la mira e girava il corpo verso
    // l'arma (salita con "usa" da 125 gradi di lato: mondo girato e spostato, prova dell'utente; tests\mgs7)
    // da saliti l'arma si ferma ai limiti del gioco (180 +-50) e la vista con lei mentre le mani vanno oltre: e' il fine
    // corsa, non il gioco che comanda. Contarlo girava e spostava il corpo (corpo reinizializzato a 130/-136 gradi,
    // sessione dell'utente 11/12; tests\mgy*)
    // jeep nel modo fucile: arma a fine corsa (25-30 gradi in basso nella jeep) = la vista non arriva, non il gioco che comanda
    if (g_mg_grace > 0 || mg_mounted() || tank_on() || g_sh_turret || vt_rifle_on()) err = 0;   // Spearhead: cannone antiaereo (25 gradi/s)
   // carro: la torretta gira piano, la vista arriva dopo
    // prova (PCVR_FOLLOW_LOG): scarto fra mira voluta e vista del gioco, da dove arriva la vista (tests\hit*)
    if (getenv("PCVR_FOLLOW_LOG") && err > 5) {
        vm::Vec3 cp = cam_pos(g_view);
        vm::Mat4 mm; bool okm = vf_read(mm); vm::Vec3 cm = cam_pos(mm), cmo = cam_pos(g_last_mode);
        logf("mohaa: (prova) inseguimento: telecamera %.1f %.1f %.1f (%s), memoria ora %.1f %.1f %.1f (%d), piu' frequente %.1f %.1f %.1f; uguali %d/%d, fidata %d",
             cp.x, cp.y, cp.z, g_view_vf ? "memoria" : "piu' frequente", cm.x, cm.y, cm.z, okm ? 1 : 0, cmo.x, cmo.y, cmo.z, g_vf_n, g_mode_n, g_vf_trusted ? 1 : 0);
    }
    if (getenv("PCVR_FOLLOW_LOG") && err > 5)
        logf("mohaa: (prova) inseguimento: scarto %.1f gradi; voluta %.2f %.2f, vista %.2f %.2f; non segue %d, scatti %d; cl %.2f %.2f, scarto %.2f %.2f",
             err, A.tgt_yaw, A.tgt_pitch, v.yaw, v.pitch, A.no_follow, A.big_turn, eng::viewangles[1], eng::viewangles[0], H.off_yaw, H.off_pitch);
    // mira voluta che salta (inizializzazione del corpo, mano girata di colpo): la vista arriva con qualche fotogramma di
    // ritardo e l'errore supera i 60 gradi per colpa nostra. Contarlo come "il gioco gira la vista" sospendeva la mira,
    // il corpo ripartiva e la mano chiedeva di nuovo il giro: corpo rigirato ogni 2 s all'inizio di m1l2b (sessione
    // dell'utente 11/12: -0, -148, 76, -39, -156...)
    {
        static float py = 0, pp = 0;
        static int inits = -1;
        float dj = fabsf(wrap180(A.tgt_yaw - py)) + fabsf(A.tgt_pitch - pp);
        if (dj > 20 || inits != g_body_inits) A.tgt_jump = 30;
        else if (A.tgt_jump > 0) A.tgt_jump--;
        py = A.tgt_yaw; pp = A.tgt_pitch; inits = g_body_inits;
    }
    if (A.tgt_jump > 0) { A.big_turn = 0; if (err > 25) err = 0; }
    // vista del gioco perfettamente ferma mentre la mira chiede altro: il gioco ha bloccato il giocatore (inizio di t2l4
    // di Spearhead: scena di ~11 s con la vista fissa a 135 0). Non e' il gioco che gira la vista: sospendendo la mira
    // l'arma passava dalla mano al posto del gioco (davanti alla faccia) e ogni 3 s si riprovava, tornava in mano e di
    // nuovo via ("il bazooka va su e giu'", autosave dell'utente 28/12, tests\sh_t2l4a). Si resta con la mira attiva
    {
        static float sy = 0, sp = 0;
        static int still = 0, said_n = 0;
        static bool said = false;
        // tolleranza 0,05 gradi a fotogramma: la vista bloccata a volte si sposta di 0,01 (tests\sh_discorso5: 135,00 0,00
        // poi -0,01 a 2258): con "perfettamente ferma" il conteggio ripartiva, la mira a 63 gradi faceva scattare la
        // sospensione e il Panzerschreck saliva davanti alla faccia per 2 s ("il bazooka si alza ancora durante il
        // discorso", utente 28/12 17:10). Il gioco che gira la vista (scala, telecamera) va molto piu' veloce
        still = (fabsf(wrap180(v.yaw - sy)) < 0.05f && fabsf(v.pitch - sp) < 0.05f) ? still + 1 : 0;
        sy = v.yaw; sp = v.pitch;
        bool frozen = still >= 20 && err > 25 && g_noweapon < 10;   // senza arma (morte) si sospende come prima
        if (frozen && !said && said_n++ < 50)
            logf("mohaa: vista del gioco bloccata (ferma a %.1f %.1f da %d fotogrammi, mira a %.0f gradi): mira tenuta attiva, l'arma resta in mano", v.yaw, v.pitch, still, err);
        said = frozen ? true : (still == 0 ? false : said);
        if (frozen) { err = 0; A.big_turn = 0; }
    }
    if (err > 25 && FL.frames == 0) A.no_follow++; else A.no_follow = 0;
    // il gioco ha girato la vista da solo di molto (scala presa dall'alto: 105 gradi verso la scala): subito, non dopo
    // mezzo secondo, come uno scatto (il corpo segue la sua imbardata, l'orizzonte resta dritto)
    if (err > 60) { if (++A.big_turn >= 3) A.no_follow = (std::max)(A.no_follow, 45); } else A.big_turn = 0;
    // sulla mitragliatrice con la mira scritta nell'arma la vista del gioco non si tocca: ogni suo ritocco arrivava
    // all'arma come una variazione (2 gradi di oscillazione con le mani ferme, tests\mgz7)
    bool mg_direct = mg_aim_direct() || tank_on() || vt_rifle_write(v);
    if (!mg_direct) eng::viewangles[1] = wrap180(A.tgt_yaw - H.off_yaw);
    // si limita la mira voluta (il gioco tiene la vista entro +-87,9 gradi), non cl.viewangles: lo scarto in verticale
    // fra cl.viewangles e la vista puo' essere grande (salvataggio davanti alla porta del training: 87,9 gradi, la
    // vista = cl + 87,9). Limitando cl a +-89 la vista non saliva sopra l'orizzontale: mira sospesa ogni 2 s, arma fuori
    // dalla mano (prova dell'utente, tests\por1)
    float tp_ = (std::max)(-87.0f, (std::min)(87.0f, A.tgt_pitch));
    if (!mg_direct) eng::viewangles[0] = wrap180(tp_ - H.off_pitch);
    mg_write_aim();
    tank_write_aim();
    static int trace_n = 0;
    static float trace_prev = 0;
    if (getenv("PCVR_SHOT_TRACE")) {   // prova: vista, mira e cl.viewangles nei fotogrammi attorno a ogni pressione
        float tr = g_hand[1].trigger;
        if (tr > 0.15f && trace_prev <= 0.15f) trace_n = 40;
        trace_prev = tr;
        if (trace_n > 0) {
            trace_n--;
            // angoli degli occhi dell'ultimo comando elaborato dal server (gamex86: [0x31215dd8] -> usereyes_t)
            float ep = -999, ey = -999, ep2 = -999, ey2 = -999;
            read_player_eyes(ep, ey, 0);
            read_player_eyes(ep2, ey2, 1);
            logf("mohaa: (traccia) grilletto %.2f tenuta %d, vista %.2f %.2f, mira %.2f %.2f, cl %.2f %.2f, scarto %.2f %.2f, occhi server %.2f %.2f / %.2f %.2f",
                 tr, TH.on ? 1 : 0, v.yaw, v.pitch, A.tgt_yaw, A.tgt_pitch, eng::viewangles[1], eng::viewangles[0],
                 H.off_yaw, H.off_pitch, ey, ep, ey2, ep2);
        }
    }
    aim_record();
}

// ------------------------------------------------------------------------------------------------------------
// Menu, briefing, caricamenti (fotogrammi senza mondo, sullo schermo virtuale): il raggio del controller destro porta il
// cursore del gioco dove punta (eventi del mouse del motore: il gioco disegna il suo cursore); grilletto destro = clic,
// Croce = Invio, Cerchio o Menu (sinistro) = ESC.
struct Menu {
    bool trig = false, esc = false, enter = false, have_pt = false;
    float px = 0, py = 0;
    int bb_w = 800, bb_h = 600;
} M;

bool menu_ray(const st::HandInfo& h, float& x, float& y) {
    float yaw, pos[3];
    if (!st::screen_pose(yaw, pos)) return false;
    const pcvr::Config& c = cfg();
    float sy = sinf(yaw), cy = cosf(yaw);
    vm::Vec3 n{sy, 0, cy};
    vm::Vec3 ctr{pos[0] + sy * c.vr_screen_distance, pos[1], pos[2] + cy * c.vr_screen_distance};
    vm::Quat q{h.q[0], h.q[1], h.q[2], h.q[3]};
    vm::Vec3 d = vm::qrot(q, {0, 0, 1});
    float den = d.x * n.x + d.y * n.y + d.z * n.z;
    if (den < 1e-3f) return false;
    float t = ((ctr.x - h.p[0]) * n.x + (ctr.y - h.p[1]) * n.y + (ctr.z - h.p[2]) * n.z) / den;
    if (t <= 0) return false;
    vm::Vec3 hit{h.p[0] + d.x * t - ctr.x, h.p[1] + d.y * t - ctr.y, h.p[2] + d.z * t - ctr.z};
    float lx = hit.x * cy - hit.z * sy;   // asse destro dello schermo: (cos, 0, -sin)
    float w = c.vr_screen_width, hgt = w * M.bb_h / M.bb_w;
    float u = lx / w + 0.5f, v = 0.5f - hit.y / hgt;
    if (u < -0.05f || u > 1.05f || v < -0.05f || v > 1.05f) return false;
    x = (std::min)((std::max)(u, 0.0f), 1.0f) * (M.bb_w - 1);
    y = (std::min)((std::max)(v, 0.0f), 1.0f) * (M.bb_h - 1);
    return true;
}

// ------------------------------------------------------------------------------------------------------------
// Opzioni VR (come in Medal of Honor: Underground VR, 12/12): levetta sinistra tenuta premuta (prima + impugnatura sinistra)
// OPT_HOLD secondi (in gioco o nel menu di pausa; in gioco si apre anche il menu di pausa del gioco, cosi' il fotogramma
// va sullo schermo virtuale) aprono un pannello disegnato da noi sopra il menu (finisce sullo schermo virtuale e nella
// finestra). Testi in inglese (l'utente). Levetta su/giu' = riga (non il raggio), A / grilletto sulla riga / levetta a destra = valore
// dopo, levetta a sinistra = valore prima, B o di nuovo la combinazione = chiudi (aperto in gioco: si torna a giocare). Ogni cambio vale subito e si
// scrive in pcvr.ini (solo la riga di quell'opzione: commenti e resto del file restano).

// riga "chiave = valore ; commento" della sezione: cambia solo il valore (il commento resta, se possibile in colonna)
bool ini_write_value(const char* sec, const char* key, const std::string& val) {
    const std::string& path = cfg().ini_path;
    std::string txt;
    if (FILE* f = fopen(path.c_str(), "rb")) {
        char b[4096];
        size_t n;
        while ((n = fread(b, 1, sizeof b, f)) > 0) txt.append(b, n);
        fclose(f);
    } else return false;
    auto lower = [](std::string x) { for (auto& ch : x) ch = (char)tolower((unsigned char)ch); return x; };
    std::string want_sec = lower(sec), want_key = lower(key);
    bool in = false, done = false;
    size_t pos = 0, sec_end = std::string::npos;   // fine dell'ultima riga non vuota della sezione
    std::string out;
    while (pos < txt.size()) {
        size_t e = txt.find('\n', pos);
        size_t next = e == std::string::npos ? txt.size() : e + 1;
        std::string line = txt.substr(pos, next - pos);
        std::string body = line;
        while (!body.empty() && (body.back() == '\n' || body.back() == '\r')) body.pop_back();
        std::string eol = line.substr(body.size());
        size_t i = body.find_first_not_of(" \t");
        if (i != std::string::npos && body[i] == '[') {
            if (in && !done && sec_end != std::string::npos) {
                std::string add = std::string(key) + " = " + val + (eol.empty() ? "\r\n" : eol);
                out.insert(sec_end, add);
                done = true;
            }
            size_t j = body.find(']', i);
            in = j != std::string::npos && lower(body.substr(i + 1, j - i - 1)) == want_sec;
            sec_end = in ? out.size() + line.size() : std::string::npos;
        } else if (in && i != std::string::npos && body[i] != ';') {
            size_t eq = body.find('=', i);
            if (eq != std::string::npos) {
                std::string k = body.substr(i, eq - i);
                while (!k.empty() && isspace((unsigned char)k.back())) k.pop_back();
                if (!done && lower(k) == want_key) {
                    size_t vs = body.find_first_not_of(" \t", eq + 1);
                    if (vs == std::string::npos) vs = body.size();
                    size_t sc = body.find(';', vs);
                    std::string nl = body.substr(0, vs) + val;
                    if (sc != std::string::npos) {
                        size_t pad = nl.size() < sc ? sc - nl.size() : 1;
                        nl += std::string(pad, ' ') + body.substr(sc);
                    }
                    line = nl + eol;
                    done = true;
                }
            }
            sec_end = out.size() + line.size();
        } else if (in && i != std::string::npos) sec_end = out.size() + line.size();
        out += line;
        pos = next;
    }
    if (!done) {
        if (in && sec_end != std::string::npos) out.insert(sec_end, std::string(key) + " = " + val + "\r\n");
        else out += std::string("\r\n[") + sec + "]\r\n" + key + " = " + val + "\r\n";
    }
    if (out == txt) return true;
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) return false;
    fwrite(out.data(), 1, out.size(), f);
    fclose(f);
    return true;
}

struct VrOpt {
    const wchar_t* label;
    std::vector<const wchar_t*> vals;
    std::function<int()> get;
    std::function<void(int)> set;   // applica e salva
};
std::vector<VrOpt>& vr_opts() {
    static std::vector<VrOpt> o;
    if (!o.empty()) return o;
    auto save = [](const char* sec, const char* key, const std::string& v) {
        if (!ini_write_value(sec, key, v)) logf("mohaa: opzioni VR: non riesco a scrivere %s in %s", key, cfg().ini_path.c_str());
    };
    o.push_back({L"Right stick turning", {L"30\u00b0 snaps", L"45\u00b0 snaps", L"smooth", L"off"},
                 [] { return C.turn == "continua" ? 2 : C.turn == "no" ? 3 : C.snap_deg > 37 ? 1 : 0; },
                 [save](int v) {
                     C.turn = v == 2 ? "continua" : v == 3 ? "no" : "scatti";
                     if (v < 2) C.snap_deg = v ? 45.0f : 30.0f;
                     save("comandi", "turn", C.turn);
                     if (v < 2) save("comandi", "snap_degrees", v ? "45" : "30");
                 }});
    // "game's" (mirino del gioco) tolto dalle opzioni (richiesta dell'utente 24/12); crosshair = gioco nell'ini vale ancora
    o.push_back({L"Crosshair", {L"laser", L"dot", L"none"},
                 [] { return C.crosshair == "punto" ? 1 : C.crosshair == "no" ? 2 : 0; },
                 [save](int v) { static const char* k[] = {"laser", "punto", "no"}; C.crosshair = k[v]; save("mohaa", "crosshair", k[v]); }});
    // mancini (richiesta dell'utente 21/12/2026): arma, grilletto e levette nella mano sinistra
    o.push_back({L"Weapon hand", {L"right", L"left"},
                 [] { return cfg().vr_left_handed ? 1 : 0; },
                 [save](int v) { cfg().vr_left_handed = v == 1; save("vr", "left_handed", v ? "1" : "0"); }});
    // mancini, richiesta su GitHub 22/12/2026: levette e tasti A/B/X/Y scambiati solo se si vuole
    o.push_back({L"Left-handed: sticks", {L"move left, turn right", L"swapped"},
                 [] { return cfg().vr_lh_swap_sticks ? 1 : 0; },
                 [save](int v) { cfg().vr_lh_swap_sticks = v == 1; save("vr", "left_handed_swap_sticks", v ? "1" : "0"); }});
    o.push_back({L"Left-handed: A/B/X/Y buttons", {L"not swapped", L"swapped"},
                 [] { return cfg().vr_lh_swap_buttons ? 1 : 0; },
                 [save](int v) { cfg().vr_lh_swap_buttons = v == 1; save("vr", "left_handed_swap_buttons", v ? "1" : "0"); }});
    o.push_back({L"HUD (health, ammo, compass)", {L"panel in front", L"left hand", L"right hand"},
                 [] { return cfg().vr_hud_attach; },
                 [save](int v) { static const char* k[] = {"pannello", "mano_sinistra", "mano_destra"}; cfg().vr_hud_attach = v; save("vr", "hud_attach", k[v]); }});
    // 0.9 = valore di base di pcvr.ini (utente 29/12: prima il menu lo mostrava come 1.0)
    o.push_back({L"Headset brightness (gamma)", {L"0.9", L"1.0", L"1.2", L"1.4", L"1.6", L"1.8"},
                 [] {
                     static const float g[6] = {0.9f, 1.0f, 1.2f, 1.4f, 1.6f, 1.8f};
                     int best = 0;
                     for (int i = 1; i < 6; i++) if (fabsf(cfg().vr_gamma - g[i]) < fabsf(cfg().vr_gamma - g[best])) best = i;
                     return best;
                 },
                 [save](int v) {
                     static const char* const s[6] = {"0.9", "1.0", "1.2", "1.4", "1.6", "1.8"};
                     if (v < 0 || v > 5) return;
                     cfg().vr_gamma = (float)atof(s[v]);
                     save("vr", "gamma", s[v]);
                 }});
    o.push_back({L"Left stick moves towards", {L"head", L"left hand", L"weapon"},
                 [] { return C.move_dir == "mano_sinistra" ? 1 : C.move_dir == "arma" ? 2 : 0; },
                 [save](int v) { static const char* k[] = {"testa", "mano_sinistra", "arma"}; C.move_dir = k[v]; save("comandi", "move_direction", k[v]); }});
    o.push_back({L"Room-scale walking", {L"on", L"off"},
                 [] { return C.roomscale ? 0 : 1; },
                 [save](int v) { C.roomscale = v == 0; save("mohaa", "roomscale", v ? "0" : "1"); }});
    // armi lunghe (richiesta dell'utente 14-12): "1/2 hands" = dritte anche con la sola destra, la sinistra puo' sempre
    // prenderle; "2 hands" = come prima, con una mano sola la canna scende (two_hands = 1)
    o.push_back({L"Rifles and SMGs", {L"1/2 hands", L"2 hands"},
                 [] { return C.two_hands == 1 ? 1 : 0; },
                 [save](int v) { C.two_hands = v; save("mohaa", "two_hands", v ? "1" : "0"); }});
    // braccia del gioco ai controller (IK; acceso di base, richiesta dell'utente 24/12)
    o.push_back({L"Arms", {L"follow your hands", L"fixed to the weapon"},
                 [] { return C.arm_ik ? 0 : 1; },
                 [save](int v) { C.arm_ik = v == 0; save("mohaa", "arm_ik", v ? "0" : "1"); }});
    o.push_back({L"Reload", {L"automatic", L"manual"},
                 [] { return C.auto_reload ? 0 : 1; },
                 [save](int v) { C.auto_reload = v == 0; save("mohaa", "auto_reload", v ? "0" : "1"); }});
    o.push_back({L"Throw grenades with your arm", {L"on", L"off"},
                 [] { return C.grenade_throw ? 0 : 1; },
                 [save](int v) { C.grenade_throw = v == 0; save("mohaa", "grenade_throw", v ? "0" : "1"); }});
    // forza del lancio col braccio (grenade_gain: velocita' della mano moltiplicata; richiesta dell'utente 29/12)
    o.push_back({L"Grenade throw power", {L"weak", L"normal", L"strong", L"very strong"},
                 [] {
                     static const float g[4] = {1.5f, 2.0f, 2.5f, 3.0f};
                     int best = 1;
                     for (int i = 0; i < 4; i++) if (fabsf(C.grenade_gain - g[i]) < fabsf(C.grenade_gain - g[best])) best = i;
                     return best;
                 },
                 [save](int v) {
                     static const char* const s[4] = {"1.5", "2.0", "2.5", "3.0"};
                     if (v < 0 || v > 3) return;
                     C.grenade_gain = (float)atof(s[v]);
                     save("mohaa", "grenade_gain", s[v]);
                 }});
    o.push_back({L"Mounted guns with your hands", {L"on", L"off"},
                 [] { return C.mg_hands ? 0 : 1; },
                 [save](int v) { C.mg_hands = v == 0; save("mohaa", "mg_hands", v ? "0" : "1"); }});
    o.push_back({L"Jeep .30 cal turns with", {L"headset", L"left stick"},
                 [] { return C.mg_jeep_stick ? 1 : 0; },
                 [save](int v) { C.mg_jeep_stick = v == 1; save("mohaa", "mg_jeep_turn", v ? "levetta" : "visore"); }});
    o.push_back({L"Jeep .30 cal", {L"mounted gun", L"like a rifle (easy)"},
                 [] { return C.mg_jeep_rifle ? 1 : 0; },
                 [save](int v) { C.mg_jeep_rifle = v == 1; save("mohaa", "mg_jeep_mode", v ? "fucile" : "postazione"); }});
    o.push_back({L"Sniper scope image", {L"on the rifle", L"left eye lens", L"right eye lens"},
                 [] { return C.scope_view; },
                 [save](int v) { static const char* k[] = {"fucile", "occhio_sinistro", "occhio_destro"}; C.scope_view = v; save("mohaa", "scope_view", k[v]); }});
    o.push_back({L"Comfort vignette", {L"off", L"light", L"full"},
                 [] { float m = (std::max)(C.vignette_move, C.vignette_turn); return m <= 0.01f ? 0 : m < 0.75f ? 1 : 2; },
                 [save](int v) {
                     float f = v == 0 ? 0.0f : v == 1 ? 0.5f : 1.0f;
                     C.vignette_move = C.vignette_turn = f;
                     const char* t = v == 0 ? "0" : v == 1 ? "0.5" : "1";
                     save("comandi", "move_vignette", t);
                     save("comandi", "turn_vignette", t);
                 }});
    return o;
}

struct OptPanel {
    bool open = false;
    int sel = 0;
    bool a_prev = false, b_prev = false, t_prev = false;
    int ny = 0, nx = 0;                 // levetta: -1/0/1 gia' usata (si riarma tornando al centro)
    bool ingame = false;                // aperto durante il gioco: chiudendo si toglie anche la pausa (ESC)
    int wait = 0;                       // fotogrammi 3D ancora accettati aspettando il menu di pausa
    float combo_t = 0;                  // combinazione tenuta da (s)
    bool combo_used = false;            // gia' scattata: si aspetta che venga lasciata
    ULONGLONG combo_last = 0;
    bool swallow = false;               // chiuso: i tasti ancora premuti non vanno al gioco (B diventava ESC: partita ripresa)
    int ray_row = -1;                   // riga sotto il raggio nel fotogramma prima (cambia la scelta solo spostandosi)
    bool dirty = true;
    IDirect3DTexture9* tex = nullptr;
    int tw = 0, th = 0;                 // texture
    int px = 0, py = 0, pw = 0, ph = 0; // riquadro nel backbuffer
    int row_y0 = 0, row_h = 0;          // righe (pixel del pannello)
} OP;

void opt_layout() {
    OP.pw = (std::min)(M.bb_w - 20, (int)(M.bb_w * 0.80f));
    OP.ph = (std::min)(M.bb_h - 20, (int)(M.bb_h * 0.86f));
    OP.px = (M.bb_w - OP.pw) / 2;
    OP.py = (M.bb_h - OP.ph) / 2;
    int n = (int)vr_opts().size();
    OP.row_h = OP.ph / (n + 4);
    OP.row_y0 = OP.row_h * 2;
}

const float OPT_HOLD = 0.6f;
// levetta sinistra premuta + impugnatura sinistra: true al momento in cui e' tenuta da OPT_HOLD secondi
bool opt_combo(bool held) {
    ULONGLONG now = GetTickCount64();
    float dt = OP.combo_last ? (float)(now - OP.combo_last) / 1000.0f : 0.0f;
    OP.combo_last = now;
    if (dt > 0.2f) dt = 0.2f;
    if (!held) { OP.combo_t = 0; OP.combo_used = false; return false; }
    OP.combo_t += dt;
    if (OP.combo_t >= OPT_HOLD && !OP.combo_used) { OP.combo_used = true; return true; }
    return false;
}

void opt_open(bool ingame) {
    OP.open = true; OP.dirty = true; OP.sel = 0; OP.ny = OP.nx = 0; OP.ray_row = -2;   // -2: il raggio non sceglie finche' non si sposta
    OP.ingame = ingame;
    OP.wait = ingame ? 90 : 0;
    OP.a_prev = g_hand_ok[1] && g_hand[1].primary; OP.b_prev = g_hand_ok[1] && g_hand[1].secondary;
    OP.t_prev = g_hand_ok[1] && g_hand[1].trigger > 0.5f;
    if (ingame) { eng::key(27, true); eng::key(27, false); }   // menu di pausa del gioco
    logf("mohaa: opzioni VR aperte%s", ingame ? " (in gioco: pausa)" : "");
}

// in gioco (update_controls): la levetta sinistra tenuta apre le opzioni
void opt_ingame(bool lstick) {
    if (opt_combo(lstick) && !OP.open) opt_open(true);
}
bool opt_combo_used() { return OP.combo_used; }

void opt_close() {
    if (!OP.open) return;
    OP.open = false;
    if (OP.ingame) { eng::key(27, true); eng::key(27, false); }   // si torna a giocare
    OP.swallow = true;
    if (OP.tex) { OP.tex->Release(); OP.tex = nullptr; }
    logf("mohaa: opzioni VR chiuse");
}

void opt_change(int d) {
    auto& o = vr_opts()[OP.sel];
    int n = (int)o.vals.size(), v = (o.get() + d + n) % n;
    o.set(v);
    OP.dirty = true;
    char lb[128];
    WideCharToMultiByte(CP_ACP, 0, o.label, -1, lb, sizeof lb, nullptr, nullptr);
    char vb[64];
    WideCharToMultiByte(CP_ACP, 0, o.vals[v], -1, vb, sizeof vb, nullptr, nullptr);
    logf("mohaa: opzioni VR: %s = %s", lb, vb);
}

// true = il pannello ha preso i comandi (menu_update non li passa al gioco)
bool opt_update() {
    const st::HandInfo& l = g_hand[0];
    const st::HandInfo& r = g_hand[1];
    bool combo_held = g_hand_ok[0] && l.stick_click;   // levetta sinistra tenuta premuta
    bool combo = opt_combo(combo_held);
    if (!OP.open) {
        if (OP.swallow) {
            bool held = combo_held || (g_hand_ok[0] && l.stick_click) || (g_hand_ok[1] && (r.primary || r.secondary || r.trigger > 0.5f)) ||
                        (g_hand_ok[0] && l.menu);
            if (held) return true;
            OP.swallow = false;
        }
        if (combo) { opt_open(false); return true; }
        return false;
    }
    OP.wait = 0;   // il menu c'e'
    opt_layout();
    int n = (int)vr_opts().size();
    bool b = g_hand_ok[1] && r.secondary;
    if (combo || (b && !OP.b_prev)) { OP.b_prev = b; opt_close(); return true; }
    OP.b_prev = b;
    // levetta (una qualsiasi): su/giu' sceglie la riga, destra/sinistra cambia il valore
    float sy = 0, sx = 0;
    for (int i = 0; i < 2; i++)
        if (g_hand_ok[i]) {
            if (fabsf(g_hand[i].stick_y) > fabsf(sy)) sy = g_hand[i].stick_y;
            if (fabsf(g_hand[i].stick_x) > fabsf(sx)) sx = g_hand[i].stick_x;
        }
    int dy = sy > 0.6f ? -1 : sy < -0.6f ? 1 : 0;   // su = riga prima
    if (fabsf(sy) < 0.3f) OP.ny = 0;
    if (dy && !OP.ny) { OP.sel = (OP.sel + dy + n) % n; OP.ny = dy; OP.dirty = true; }
    int dx = sx > 0.6f ? 1 : sx < -0.6f ? -1 : 0;
    if (fabsf(sx) < 0.3f) OP.nx = 0;
    if (dx && !OP.nx && fabsf(sx) > fabsf(sy)) { opt_change(dx); OP.nx = dx; }
    // raggio del controller destro: la riga sotto il punto. Non cambia piu' la riga scelta (si va su e giu' solo con la
    // levetta, richiesta dell'utente 24/12: muovendo la mano la scelta saltava); il grilletto cambia la riga scelta se ci punta
    float mx, my;
    bool hit = false;
    if (g_hand_ok[1] && menu_ray(r, mx, my)) {
        int ry = (int)my - OP.py - OP.row_y0;
        if (mx >= OP.px && mx < OP.px + OP.pw && ry >= 0 && ry < OP.row_h * n) {
            int s = ry / OP.row_h;
            OP.ray_row = s;
            hit = OP.sel == s;
        } else if (OP.ray_row != -2) OP.ray_row = -1;
    } else if (OP.ray_row != -2) OP.ray_row = -1;
    bool a = g_hand_ok[1] && r.primary;
    if (a && !OP.a_prev) opt_change(1);
    OP.a_prev = a;
    bool t = g_hand_ok[1] && r.trigger > 0.5f;
    if (t && !OP.t_prev && hit) opt_change(1);
    OP.t_prev = t;
    return true;
}

void opt_render(IDirect3DDevice9* dev) {
    if (OP.tex && (OP.tw != OP.pw || OP.th != OP.ph)) { OP.tex->Release(); OP.tex = nullptr; }
    if (!OP.tex) {
        if (FAILED(dev->CreateTexture(OP.pw, OP.ph, 1, D3DUSAGE_DYNAMIC, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &OP.tex, nullptr))) {
            static bool said = false;
            if (!said) { said = true; logf("mohaa: opzioni VR: texture %dx%d non creata", OP.pw, OP.ph); }
            OP.tex = nullptr;
            return;
        }
        OP.tw = OP.pw; OP.th = OP.ph; OP.dirty = true;
    }
    if (!OP.dirty) return;
    OP.dirty = false;
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = OP.tw;
    bi.bmiHeader.biHeight = -OP.th;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    void* bits = nullptr;
    HDC dc = CreateCompatibleDC(nullptr);
    HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!bmp || !bits) { if (bmp) DeleteObject(bmp); DeleteDC(dc); return; }
    HGDIOBJ ob = SelectObject(dc, bmp);
    RECT all{0, 0, OP.tw, OP.th};
    HBRUSH bg = CreateSolidBrush(RGB(22, 26, 30));
    FillRect(dc, &all, bg);
    DeleteObject(bg);
    HBRUSH frame = CreateSolidBrush(RGB(150, 140, 90));
    FrameRect(dc, &all, frame);
    DeleteObject(frame);
    SetBkMode(dc, TRANSPARENT);
    int rh = OP.row_h;
    HFONT big = CreateFontW(-(rh * 7 / 10), 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Segoe UI");
    HFONT fnt = CreateFontW(-(rh * 5 / 10), 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Segoe UI");
    HFONT sml = CreateFontW(-(rh * 4 / 10), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Segoe UI");
    HGDIOBJ of = SelectObject(dc, big);
    SetTextColor(dc, RGB(235, 215, 140));
    RECT tr{0, rh / 2, OP.tw, rh * 2};
    DrawTextW(dc, L"VR Options", -1, &tr, DT_CENTER | DT_TOP | DT_SINGLELINE);
    SelectObject(dc, fnt);
    auto& o = vr_opts();
    int pad = OP.tw / 30, split = OP.tw * 56 / 100;
    for (int i = 0; i < (int)o.size(); i++) {
        RECT r{pad / 2, OP.row_y0 + i * rh, OP.tw - pad / 2, OP.row_y0 + (i + 1) * rh};
        if (i == OP.sel) {
            HBRUSH hb = CreateSolidBrush(RGB(70, 78, 52));
            FillRect(dc, &r, hb);
            DeleteObject(hb);
        }
        SetTextColor(dc, i == OP.sel ? RGB(255, 240, 160) : RGB(210, 210, 210));
        RECT lr{pad, r.top, split - pad / 2, r.bottom};
        DrawTextW(dc, o[i].label, -1, &lr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
        int v = o[i].get();
        std::wstring val = std::wstring(L"\u25c4  ") + o[i].vals[(std::max)(0, (std::min)((int)o[i].vals.size() - 1, v))] + L"  \u25ba";
        RECT vr{split, r.top, OP.tw - pad, r.bottom};
        DrawTextW(dc, val.c_str(), -1, &vr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }
    SelectObject(dc, sml);
    SetTextColor(dc, RGB(160, 160, 160));
    RECT hr{pad, OP.row_y0 + (int)o.size() * rh + rh / 4, OP.tw - pad, OP.th - rh / 4};
    DrawTextW(dc, L"Stick up/down: select   \u00b7   A, trigger or stick left/right: change   \u00b7   B: close",
              -1, &hr, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    SelectObject(dc, of);
    DeleteObject(big); DeleteObject(fnt); DeleteObject(sml);
    GdiFlush();
    D3DLOCKED_RECT lr;
    if (SUCCEEDED(OP.tex->LockRect(0, &lr, nullptr, D3DLOCK_DISCARD))) {
        for (int y = 0; y < OP.th; y++) {
            const DWORD* src = (const DWORD*)bits + (size_t)y * OP.tw;
            DWORD* dst = (DWORD*)((BYTE*)lr.pBits + (size_t)y * lr.Pitch);
            for (int x = 0; x < OP.tw; x++) dst[x] = src[x] | 0xFF000000u;
        }
        OP.tex->UnlockRect(0);
    }
    SelectObject(dc, ob);
    DeleteObject(bmp);
    DeleteDC(dc);
}

void opt_draw(IDirect3DDevice9* dev) {
    if (!OP.open || !dev) return;
    opt_layout();
    opt_render(dev);
    if (!OP.tex) return;
    IDirect3DSurface9 *bb = nullptr, *rt = nullptr;
    if (FAILED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb))) return;
    dev->GetRenderTarget(0, &rt);
    IDirect3DStateBlock9* sb = nullptr;
    if (FAILED(dev->CreateStateBlock(D3DSBT_ALL, &sb))) { bb->Release(); if (rt) rt->Release(); return; }
    dev->SetRenderTarget(0, bb);
    D3DVIEWPORT9 vp{0, 0, (DWORD)M.bb_w, (DWORD)M.bb_h, 0, 1};
    dev->SetViewport(&vp);
    dev->SetVertexShader(nullptr);
    dev->SetPixelShader(nullptr);
    dev->SetFVF(D3DFVF_XYZRHW | D3DFVF_TEX1);
    dev->SetTexture(0, OP.tex);
    dev->SetTexture(1, nullptr);
    dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
    dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
    dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
    dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
    dev->SetTextureStageState(0, D3DTSS_TEXCOORDINDEX, 0);
    dev->SetTextureStageState(0, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
    dev->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
    dev->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
    dev->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
    dev->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
    dev->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
    dev->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
    dev->SetRenderState(D3DRS_ZENABLE, FALSE);
    dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
    dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    dev->SetRenderState(D3DRS_FOGENABLE, FALSE);
    dev->SetRenderState(D3DRS_LIGHTING, FALSE);
    dev->SetRenderState(D3DRS_STENCILENABLE, FALSE);
    dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
    dev->SetRenderState(D3DRS_CLIPPLANEENABLE, 0);
    dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
    struct V { float x, y, z, w, u, v; };
    float x0 = OP.px - 0.5f, y0 = OP.py - 0.5f, x1 = x0 + OP.pw, y1 = y0 + OP.ph;
    V v[4] = {{x0, y0, 0, 1, 0, 0}, {x1, y0, 0, 1, 1, 0}, {x0, y1, 0, 1, 0, 1}, {x1, y1, 0, 1, 1, 1}};
    pcvr::raw_draw_up(dev, D3DPT_TRIANGLESTRIP, 2, v, sizeof(V));
    sb->Apply();
    sb->Release();
    if (rt) { dev->SetRenderTarget(0, rt); rt->Release(); }
    bb->Release();
}

void menu_update() {
    const st::HandInfo& h = g_hand[1];
    M.have_pt = false;
    if (opt_update()) {   // pannello delle opzioni VR aperto: il gioco non riceve niente (si lascia quello tenuto)
        if (M.trig) { eng::key(eng::K_MOUSE1, false); M.trig = false; }
        if (M.esc) { eng::key(27, false); M.esc = false; }
        if (M.enter) { eng::key(13, false); M.enter = false; }
        return;
    }
    if (g_hand_ok[1] && eng::cursor && menu_ray(h, M.px, M.py)) {
        M.have_pt = true;
        eng::mouse((int)lroundf(M.px) - eng::cursor[0], (int)lroundf(M.py) - eng::cursor[1]);
    }
    bool trig = g_hand_ok[1] && h.trigger > 0.5f;
    if (trig != M.trig) {
        if (!trig || M.have_pt) eng::key(eng::K_MOUSE1, trig);
        M.trig = trig;
    }
    bool esc = (g_hand_ok[1] && h.secondary) || (g_hand_ok[0] && h.menu);
    if (esc != M.esc) { eng::key(27, esc); M.esc = esc; }
    bool ent = g_hand_ok[1] && h.primary;
    if (ent != M.enter) { eng::key(13, ent); M.enter = ent; }
}

// ------------------------------------------------------------------------------------------------------------
// Impugnatura per arma: il modello in prima persona si riconosce dal numero di vertici dei suoi draw (mani 720/722 e
// maniche 216 escluse). Punto della mano destra nello spazio della vista del gioco (unita'), misurato nelle catture
// (tests\arma2, tests\armi4), e inclinazione della canna da togliere (gradi, + = canna in su).
// Bocca della canna (mx, my, mz): nello spazio del raggio del controller (unita', x destra, y su, z avanti), misurata
// dai vertici del modello nelle catture (tests\laser7, arma2, sparo1): il laser e la mira partono da li' lungo la canna.
// pm: bocca della canna nello spazio del MODELLO (unita'); la canna e' lungo +x del modello. Con questa il laser segue
// la canna disegnata in ogni fotogramma (il gioco muove l'arma: oscillazione, animazioni; e l'asse +x non coincide con
// l'asse del controller: Colt 4.5 gradi di lato e 2.3 in basso, tests\laser7 / canna1)
// sc: cannocchiale nello spazio del MODELLO (unita'): x dell'oculare, x dell'obiettivo, y e z dell'asse, raggio del vetro
// st: tacche di mira nello spazio del MODELLO (unita'): punto della tacca/diottra posteriore e punta del mirino anteriore.
//     Con queste mira e laser vanno lungo la linea di mira (dove si mira con un occhio), non lungo la canna.
#define GRIP_PISTOL_YAW 4.52f
struct Grip { int sig; float x, y, z, pitch; const char* name; float mx = 0, my = 0, mz = 0; float pm[3] = {0, 0, 0}; float sc[5] = {0, 0, 0, 0, 0}; float st[6] = {0, 0, 0, 0, 0, 0}; };
// Pistole come in mohupsxvr (richiesta dell'utente 16/12: "le pistole puntano un po' piu' in alto"; la' la mira gli
// sembra perfetta): laser e canna esattamente lungo l'avanti del controller (posa "aim"). Prima (pitch 6, nessuna
// rotazione di lato) la canna era 2,26 gradi piu' in giu' e 4,52 a sinistra (tests\mira_pist1): pitch 6 -> 3,74 e
// rotazione di lato qui sotto (gradi attorno al "su" della mano, + = verso destra)
// StG 44 come le pistole: era 0,89 gradi piu' in giu' e 1,45 a sinistra (tests\mira_stg5): pitch 0 -> -0,89
// M1 Garand e MP40 lasciati come sono (prova dell'utente 18/12/2026: allineati come le pistole non andavano, rimessi
// come prima). Per allinearli: Garand (834, 1151) pitch -0,71 e lato -2,59, MP40 (1019) lato +0,35 (tests\aa_laser2,
// sh_laser2: 0,00 gradi dal controller); com'e' ora: Garand 2,59 a destra e 0,71 in giu', MP40 0,35 a sinistra
// weapon_pitch_down (prova dell'utente 18/12/2026, come RealRTCWXR: posa "aim" 20 gradi piu' in giu' per tutte le
// armi): laser e canna di ogni arma con laser a weapon_pitch_down gradi sotto l'avanti del controller. Con questa
// anche Garand e MP40 allineati come le pistole (altrimenti 2,59 a destra e 0,71 in giu' / 0,35 a sinistra).
// Granate, documenti e binocolo restano come sono. 0 = tutto come prima.
bool grip_aligned_mode(const Grip* g) {
    return C.weapon_pitch_down != 0 && !(g && (!strcmp(g->name, "granata") || !strcmp(g->name, "documenti"))) && !binoc_in_hand();
}
// Allineamento al laser (richiesta dell'utente 21/12: "le armi non le abbiamo spostate"): asse del modello (la canna:
// anelli paralleli all'asse, tests\aa_canne6) rispetto al laser a -20 gradi, misurato per ogni arma di AA
// (tests\aa_canne7, gradi: su, lato) e di Spearhead (sh_canne3); l'arma si gira di altrettanto.
int cur_weapon_sig();
bool aligned_fix(const Grip* g, float& dp, float& dy) {
    dp = dy = 0;
    if (!grip_aligned_mode(g)) return false;
    // gioco: 0 entrambi (stesso modello), 1 solo AA, 2 solo Spearhead (tests\sh_canne2/3: ogni arma tenuta 10 s)
    static const struct { int sig, game; float su, lato; } F[] = {
        {974, 0, 3.79f, -4.52f},                                    // Walther P38
        {827, 1, -0.69f, 2.59f},                                    // Mauser KAR 98K di AA (in SH 827 e' il Webley)
        {1080, 0, -0.69f, 2.59f}, {1147, 0, -0.69f, 2.59f},         // Springfield '03 Sniper (SH 1120 -> 1080)
        {1315, 0, -0.69f, 2.59f}, {1653, 0, -0.69f, 2.59f}, {1009, 0, -0.69f, 2.59f},   // KAR98 cecchino (SH 1343, Mauser 1073)
        {797, 0, -0.20f, -0.63f}, {967, 0, -0.20f, -0.63f},         // Thompson (SH 935 -> 797)
        {1089, 0, -3.53f, 1.96f},                                   // BAR
        {405, 0, -0.79f, 0.16f},                                    // Shotgun
        {383, 0, -1.67f, 2.88f},                                    // Bazooka (a riposo dopo 6 s, tests\aa_canne9)
        {582, 0, -0.11f, -0.24f},                                   // Panzerschreck
        {1073, 2, -0.69f, 2.59f},                                   // Mauser KAR 98K di Spearhead (non sempre riconosciuto)
        {645, 2, 4.86f, 0.27f},                                     // Nagant Revolver (sh_canne5)
        {851, 2, -0.72f, -0.41f},                                   // Lee-Enfield
        {741, 2, -0.72f, -0.41f},                                   // Mosin Nagant (sh_canne2)
        {653, 2, 1.96f, -1.40f},                                    // PPSH
        {856, 2, 0.35f, 1.71f}};                                    // SVT 40
    const int sig = g ? g->sig : cur_weapon_sig();
    const int game = eng::is_spearhead() ? 2 : 1;
    for (auto& f : F) if (f.sig == sig && (f.game == 0 || f.game == game)) { dp = f.su; dy = -f.lato; return true; }
    return false;
}
float grip_yaw(const Grip* g) {
    { float dp, dy; if (aligned_fix(g, dp, dy)) return dy; }
    if (!g) return 0.0f;
    if (g->sig == 629 || g->sig == 646) return GRIP_PISTOL_YAW;
    if (g->sig == 827) return -0.27f;   // Webley (tests\sh_bomba2)
    if (g->sig == 697) return 0.26f;    // Sten (tests\sh_sten13)
    if (g->sig == 1035) return 1.45f;
    if (grip_aligned_mode(g)) {
        if (g->sig == 834 || g->sig == 1151) return -2.59f;
        if (g->sig == 1019) return 0.35f;
    }
    return 0.0f;
}
float grip_pitch_eff(const Grip* g) {
    float gp = g ? g->pitch : C.grip_pitch;
    if (grip_aligned_mode(g)) {
        if (g && (g->sig == 834 || g->sig == 1151)) gp -= 0.71f;
        gp += C.weapon_pitch_down;   // + = canna in giu'
        float dp, dy;
        if (aligned_fix(g, dp, dy)) gp += dp;
    }
    return gp;
}
std::vector<Grip> g_grips = {
    {834, 4.4f, -7.8f, 4.2f, 0, "M1 Garand", 1.6f, 2.4f, 41.5f, {42.3f, -0.9f, -3.2f}},
    // Garand di Spearhead: stesso modello (garand.skd uguale), draw da 834 + un pezzo da 317 con la stessa texture
    // (tests\sh_gar1): firma 1151, prima "sconosciuta" (impugnatura generica, bocca imparata 42,3 -0,9 -3,5)
    {1151, 4.4f, -7.8f, 4.2f, 0, "M1 Garand", 1.6f, 2.4f, 41.5f, {42.3f, -0.9f, -3.2f}},
    {1019, 5.7f, -11.0f, 12.3f, 0, "mitra (MP40)", -1.0f, 5.3f, 24.1f, {29.4f, -0.85f, -4.5f}},
    // StG 44 (m6, 329 + 706 vertici): contatto della mano del gioco entro 2 unita' 4,65 -8,67 9,68 (tests\mira_stg1)
    // piu' lo scarto medio (0,6 -0,4 -0,6); bocca dai vertici: x 30,1, canna y -1,18..-0,14 z -4,61..-3,59. Prima
    // weapon_grip (del Garand): arma troppo indietro, e finche' la bocca non era imparata laser e colpo dalla mano
    {1035, 5.3f, -9.1f, 9.1f, -0.89f, "StG 44", 0, 0, 0, {30.1f, -0.65f, -4.1f}},
    {629, 5.4f, -9.9f, 15.5f, 3.74f, "Colt .45", -1.0f, 2.9f, 8.4f, {11.3f, -0.6f, -2.05f}},
    // pistola col silenziatore (Hi-Standard, m2l2a): nella vista del gioco stessa origine e stesso asse del modello della
    // Colt (tests\pist1 contro armi4), solo piu' lunga (fino a z 40 invece di 26): stessa impugnatura; bocca imparata
    // dai vertici 25,5 -0,4 -2,2. Prima prendeva weapon_grip (dei fucili): ~11 unita' piu' indietro (prova dell'utente)
    {646, 5.4f, -9.9f, 15.5f, 3.74f, "pistola col silenziatore", -1.0f, 2.9f, 22.6f, {25.5f, -0.4f, -2.2f}},
    {549, 2.4f, -7.1f, 18.0f, 0, "granata"},
    // granata col manico (Stielhandgranate, 238 vertici): contatto della mano del gioco (vertici entro 2 unita':
    // 2,2 -6,3 17,7; tests\granata_lunga1) piu' lo scarto medio dei documenti (0,6 -0,4 -0,6). Prima weapon_grip:
    // granata ~26 cm davanti alla mano (prova dell'utente 16/12). Nome "granata": niente laser, lancio col braccio
    {238, 2.8f, -6.7f, 17.1f, 0, "granata"},
    // Spearhead (tests\sh_bomba1, save dell'utente 21/12/2026): contatto della mano del gioco (vertici entro 2 unita',
    // spazio della telecamera del gioco, z girata) piu' lo scarto medio (0,6 -0,4 -0,6). Prima weapon_grip: armi
    // lontane dalla mano. Fumogena M18 (652): contatto 4,78 -6,24 17,69; granata Mills (715): 3,16 -5,54 14,37
    {652, 5.4f, -6.6f, 17.1f, 0, "granata"},
    {715, 3.8f, -5.9f, 13.8f, 0, "granata"},
    // Spearhead, richiesta dell'utente 29/12 ("sistemare la posizione"): prima weapon_grip (dei fucili). Contatto della
    // mano del gioco (vertici entro 2 unita', tests\sh_presa1) piu' lo scarto medio (0,65 -0,4 -0,6):
    // F1 (505) 2,39 -6,12 17,46; RDG-1 (516) 4,37 -5,10 17,40; Nebelhandgranate (343) 4,72 -5,25 16,97
    {505, 3.0f, -6.5f, 16.9f, 0, "granata"},
    {516, 5.0f, -5.5f, 16.8f, 0, "granata"},
    {343, 5.4f, -5.7f, 16.4f, 0, "granata"},
    // Walther P38 (974, stesso modello in AA e Spearhead) e Nagant Revolver (645): prima weapon_grip (dei fucili),
    // ~12 unita' piu' indietro e laser dalla bocca imparata. Come Colt e Webley: mano del gioco entro 2 unita'
    // (tests\sh_presa1: P38 5,08 -8,42 16,57, Nagant 6,27 -7,08 17,95) piu' lo scarto medio; inclinazione e lato da
    // aligned_fix (canna sul laser). Bocca dai vertici: P38 x 10,9, canna y -1,00..-0,34 z -3,26..-2,23; Nagant
    // x 12,2, y -1,04..-0,38 z -3,33..-2,63
    {974, 5.7f, -8.8f, 16.0f, 0, "Walther P38", 0, 0, 0, {10.9f, -0.67f, -2.75f}},
    {645, 6.9f, -7.5f, 17.3f, 0, "Nagant Revolver", 0, 0, 0, {12.2f, -0.71f, -2.98f}},
    // Webley (827): contatto 6,12 -8,20 17,91; canna a riposo 4,86 gradi in su e 0,27 a destra del controller (armi a
    // 0 gradi, tests\sh_bomba2): inclinazione 4,86 e 0,27 a sinistra (grip_yaw), come la Colt allineata al controller;
    // bocca dai vertici 15,8 -0,77 -3,70
    {827, 6.7f, -8.6f, 17.3f, 4.86f, "Webley", 0, 0, 0, {15.8f, -0.77f, -3.7f}},
    // Sten Mark II di Spearhead (un solo draw da 697): impugnatura generica; la canna (centri degli anelli del manicotto
    // a x 10,03 e della bocca a x 25,22, tests\sh_sten9) e' 2,83 gradi sotto l'asse del modello e 0,26 a sinistra
    // (tests\sh_sten13): si alza e si gira perche' il laser passi dai due centri (utente 21/12)
    {697, 4.4f, -7.8f, 4.2f, -2.83f, "Sten", 0, 0, 0, {25.22f, -0.70f, -2.98f}},
    // documenti (m2l2a, 150 vertici): punto dove la mano del gioco tocca i fogli (vertici della mano entro 2 unita':
    // 0,7 -3,6 21,0; tests\doc2) piu' lo scarto medio fra contatto e tabella di Colt e granata (0,65 -0,4 -0,6).
    // Prima weapon_grip (4.4 -7.8 4.2): fogli ~38 cm davanti alla mano (prova dell'utente)
    {150, 1.3f, -4.0f, 20.4f, 0, "documenti"},
    // Springfield '03 col cannocchiale: modello 339 + 741 vertici (tests\snip5); tubo da x 2 a 16,9, asse y -0,9 z -5,3
    // (sopra la canna: nel modello -z e' in su), raggio ~0,85. Impugnatura come le armi non in tabella.
    {1080, 4.4f, -7.8f, 4.2f, 0, "Springfield (cecchino)", 0, 0, 0, {44.5f, -0.9f, -3.9f}, {2.0f, 16.9f, -0.9f, -5.3f, 0.85f}},
    // Kar98 col cannocchiale (KAR98sniper, m4l3): 361 + 685 + 269 vertici (il cannocchiale e' il draw da 269 con una
    // texture sua; tests\porte1, cattura 4470): tubo da x 0,4 (oculare) a 14,5, asse y -1,9 z -5,35, raggio ~0,89;
    // bocca 45,4 -0,8 -4,55
    {1315, 4.4f, -7.8f, 4.2f, 0, "Kar98 (cecchino)", 0, 0, 0, {45.4f, -0.8f, -4.55f}, {0.4f, 14.5f, -1.9f, -5.35f, 0.89f}},
    // stesso fucile con meno dettaglio e le braccia da 644 vertici (m4l3 col pcvr.ini dell'utente: 794 + 215 + 644;
    // tests\snip9: corpo e cannocchiale con le stesse misure nello spazio del modello)
    {1653, 4.4f, -7.8f, 4.2f, 0, "Kar98 (cecchino)", 0, 0, 0, {45.4f, -0.8f, -4.55f}, {0.4f, 14.5f, -1.9f, -5.35f, 0.89f}},
    {1009, 4.4f, -7.8f, 4.2f, 0, "Kar98 (cecchino)", 0, 0, 0, {45.4f, -0.8f, -4.55f}, {0.4f, 14.5f, -1.9f, -5.35f, 0.89f}},
    // G43 col cannocchiale di Spearhead (models/weapons/g43.tik, t2l1; un solo draw da 994 vertici, tests\sh_g43_1):
    // tubo da x -1,06 (oculare) a 6,79, asse y -1,18 z -6,27, raggio ~0,78; bocca 43,15 -1,16 -3,01. Prima non in
    // tabella: niente immagine nel mirino (prova dell'utente 22/12/2026)
    {994, 4.4f, -7.8f, 4.2f, 0, "G43 (cecchino)", 0, 0, 0, {43.15f, -1.16f, -3.01f}, {-1.06f, 6.79f, -1.18f, -6.27f, 0.78f}},
    // SVT 40 di Spearhead (models/weapons/svt_rifle.tik: zoom 20, pezzo svt_lens; save dell'utente 29/12, "bisogna
    // mettergli il mirino"): un draw da 856 vertici; dai vertici (tests\sh_svt1) tubo del cannocchiale da x -0,46
    // (oculare) a 10,67, asse y -0,17 z -7,08, raggio ~0,88; bocca 50,4 -0,13 -3,08
    {856, 4.4f, -7.8f, 4.2f, 0, "SVT 40 (cecchino)", 0, 0, 0, {50.4f, -0.13f, -3.08f}, {-0.46f, 10.67f, -0.17f, -7.08f, 0.88f}},
    // Thompson: un solo draw da 797 vertici (tests\estr5); diottra posteriore a x -6,7 (piastra y -1,61..0,05, foro
    // y -1,05..-0,52 z -5,71..-4,86: centro -0,785 -5,285), lama del mirino a x 22,1..22,7 con la punta a z -5,15
    {797, 4.4f, -7.8f, 4.2f, 0, "Thompson", 0, 0, 0, {23.0f, -0.8f, -4.0f}, {0, 0, 0, 0, 0}, {-6.7f, -0.785f, -5.285f, 22.4f, -0.81f, -5.15f}},
};
// WORLD (modello -> telecamera del gioco) e VIEW del draw principale dell'arma nell'ultimo fotogramma
vm::Mat4 g_wpn_W, g_wpn_V;
bool g_have_wpn_W = false;
int g_wpn_W_frame = -1000;
float g_grip_off[3] = {0, 1.0f, 2.5f};   // dalla mano all'origine del raggio del controller (unita')
int g_weapon_sig = 0, g_weapon_sig_frame = 0;   // firma dell'ultimo fotogramma / di quello in corso
int cur_weapon_sig() { return g_weapon_sig; }
int g_sig_parts[8] = {}, g_sig_nparts = 0;      // draw che compongono la firma del fotogramma in corso (per il log)
// Sparando o in alcune animazioni il modello cambia numero di vertici (MP40: 1019, 979, 1017...): la texture
// dell'arma no. Texture -> impugnatura, imparata quando la firma e' nella tabella (vale per questa partita).
IDirect3DBaseTexture9* g_weapon_tex_frame = nullptr;
std::vector<std::pair<IDirect3DBaseTexture9*, int>> g_tex_sig;
// modello del gioco in mano quando la texture e' stata imparata: Kar98 e Kar98 da cecchino hanno la stessa texture e
// il Kar98 normale, dopo il cecchino, diventava il cecchino (cannocchiale e filtro del mirino sul Kar98: un utente
// 27/12, tests\calib33). La texture vale solo se il modello in mano e' lo stesso
std::vector<std::pair<IDirect3DBaseTexture9*, std::string>> g_tex_model;
const struct Grip* g_cur_grip = nullptr;

// Geometria dell'arma disegnata (spazio del MODELLO, unita'), dai vertici dei draw dell'arma con la stessa WORLD del
// primo (le parti dello stesso modello): estremi lungo la canna (+x) e la bocca (centro dei vertici entro 0,6 unita'
// dall'estremo davanti). Per le armi non in tabella la bocca si impara da qui: il laser segue la canna disegnata
// anche per loro (prima: raggio del controller, che con lo Springfield non era allineato alla canna).
struct WpnGeo {
    bool ok = false;
    float xmin = 1e9f, xmax = -1e9f;
    float tip[3] = {};          // bocca (centro della punta)
    int n_tip = 0;
    float ty = 0, tz = 0;       // somme per il centro della punta
} g_geo_frame, g_geo;          // in corso / ultimo fotogramma completo

void weapon_geometry(const DrawInfo& d) {
    if (!pcvr::gl_last_positions || !d.dev) return;
    D3DMATRIX w;
    d.dev->GetTransform(D3DTS_WORLD, &w);
    if (!same12(&w._11, &g_wpn_W.m[0][0])) return;   // altra parte (non del modello dell'arma)
    const float (*xyz)[3] = nullptr;
    int n = pcvr::gl_last_positions(&xyz);
    if (n < 16 || !xyz) return;
    WpnGeo& G = g_geo_frame;
    float mx = -1e9f;
    for (int i = 0; i < n; i++) {
        if (!std::isfinite(xyz[i][0])) return;
        mx = (std::max)(mx, xyz[i][0]);
        G.xmin = (std::min)(G.xmin, xyz[i][0]);
    }
    if (mx > G.xmax + 0.6f) { G.xmax = mx; G.n_tip = 0; G.ty = G.tz = 0; }   // punta nuova piu' avanti
    else if (mx < G.xmax - 0.6f) { G.ok = true; return; }
    else G.xmax = (std::max)(G.xmax, mx);
    for (int i = 0; i < n; i++)
        if (xyz[i][0] > G.xmax - 0.6f) { G.ty += xyz[i][1]; G.tz += xyz[i][2]; G.n_tip++; }
    G.ok = true;
}

// bocca imparata per arma (texture del modello): media sui fotogrammi con la canna a riposo
struct AutoMuzzle { IDirect3DBaseTexture9* tex; float pm[3]; float len; int n; };
std::vector<AutoMuzzle> g_auto_mz;
const AutoMuzzle* g_cur_auto = nullptr;

// firme solo di Spearhead: in AA il Mauser KAR 98K ha la stessa firma del Webley (827, tests\aa_canne6) e prendeva la
// sua impugnatura
bool grip_sh_only(int sig) { return sig == 652 || sig == 715 || sig == 827 || sig == 697 || sig == 856; }
const Grip* grip_for(int sig) {
    const bool sh = eng::is_spearhead();
    for (auto& g : g_grips) if (g.sig == sig && (sh || !grip_sh_only(sig))) return &g;
    return nullptr;
}

void load_grips() {
    // [mohaa] grip_<firma> = x y z [inclinazione [bocca x y z]]  (aggiunge o cambia)
    char buf[8192];
    GetPrivateProfileSectionA("mohaa", buf, sizeof(buf), cfg().ini_path.c_str());
    for (const char* p = buf; *p; p += strlen(p) + 1) {
        int sig = 0;
        Grip g{};
        g.name = "da pcvr.ini";
        if (sscanf(p, "grip_%d = %f %f %f %f %f %f %f", &sig, &g.x, &g.y, &g.z, &g.pitch, &g.mx, &g.my, &g.mz) >= 4 ||
            sscanf(p, "grip_%d=%f %f %f %f %f %f %f", &sig, &g.x, &g.y, &g.z, &g.pitch, &g.mx, &g.my, &g.mz) >= 4) {
            g.sig = sig;
            bool found = false;
            for (auto& o : g_grips) if (o.sig == sig) { o = g; found = true; }
            if (!found) g_grips.push_back(g);
        }
    }
    std::string o = ini("weapon_grip_offset", "");
    if (!o.empty()) sscanf_s(o.c_str(), "%f %f %f", &g_grip_off[0], &g_grip_off[1], &g_grip_off[2]);
}

// raggio della canna nello spazio del corpo (metri): origine sull'asse della canna all'altezza della mano, direzione
// della canna; start = distanza della bocca lungo il raggio
// arma nello spazio della mano (unita'): come in on_eye, senza la posa del controller
// mancini ([vr] left_handed): arma e braccia del gioco a specchio (destra <-> sinistra) nello spazio della mano, cosi'
// l'arma e' un'arma "da mancino" nella sinistra (prima restava quella per la destra, col braccio destro che arrivava da
// sinistra: prova dell'utente 21/12/2026). Tutto passa di qui: disegno, canna, laser, colpo, cannocchiale.
#define RM_DEF_P 0.0250f, 0.0170f, -0.1150f
#define RM_DEF_A0 -0.0255f, -0.4159f, 0.9090f
#define RM_DEF_A1 -0.9992f, 0.0377f, -0.0108f
#define RM_DEF_A2 0.0298f, 0.9086f, 0.4166f
// Granate (utente 25/12: "la posizione della mano e' poco naturale"): l'animazione tiene la granata col palmo in su e
// la mano 18 cm sotto il controller. Granata e braccia (stessa animazione) si girano insieme attorno al polso finche'
// la mano sta come col mitra (RM_DEF), nello spazio del controller (unita' del gioco, prima di "hand"). Mano del
// gioco rispetto al controller misurata in tests\aa_granmano1 (PCVR_BONE_PROBE): 549 e 238; fumogena e Mills come 549
vm::Mat4 grenade_hand_fix() {
    auto gnorm = [](vm::Vec3 v) { float l = sqrtf(v.x * v.x + v.y * v.y + v.z * v.z); return l > 1e-6f ? vm::Vec3{v.x / l, v.y / l, v.z / l} : v; };
    const Grip* gr = g_cur_grip;
    if (!gr || strcmp(gr->name, "granata") != 0 || !C.arm_ik) return vm::Mat4::identity();
    static const float G549[12] = {-0.0174f, -0.1805f, -0.0282f, -0.6217f, 0.3435f, 0.7039f, -0.4342f, 0.5968f, -0.6748f, 0.6518f, 0.7252f, 0.2219f};
    static const float G238[12] = {-0.0195f, -0.1788f, -0.0131f, -0.6122f, 0.3732f, 0.6971f, -0.4333f, 0.5791f, -0.6906f, 0.6614f, 0.7248f, 0.1928f};
    const float* m = gr->sig == 238 ? G238 : G549;
    static const vm::Vec3 DP{RM_DEF_P}, DA[3] = {{RM_DEF_A0}, {RM_DEF_A1}, {RM_DEF_A2}};
    // assi della granata ortonormali (Gram-Schmidt), poi R = A^T * D (vettori riga: a_i * R = d_i)
    vm::Vec3 a0 = gnorm(vm::Vec3{m[3], m[4], m[5]}), a1{m[6], m[7], m[8]};
    a1 = gnorm(v3sub(a1, v3scale(a0, dot(a1, a0))));
    vm::Vec3 a2 = v3cross(a0, a1);
    if (dot(a2, vm::Vec3{m[9], m[10], m[11]}) < 0) a2 = v3scale(a2, -1);
    vm::Vec3 d0 = gnorm(DA[0]), d1 = gnorm(v3sub(DA[1], v3scale(d0, dot(DA[1], d0))));
    vm::Vec3 d2 = v3cross(d0, d1);
    if (dot(d2, DA[2]) < 0) d2 = v3scale(d2, -1);
    const vm::Vec3 A[3] = {a0, a1, a2}, D[3] = {d0, d1, d2};
    vm::Mat4 R = vm::Mat4::identity();
    for (int r = 0; r < 3; r++)
        for (int c = 0; c < 3; c++) {
            float v = 0;
            for (int i = 0; i < 3; i++) v += (&A[i].x)[r] * (&D[i].x)[c];
            R.m[r][c] = v;
        }
    float upm = cfg().vr_units_per_meter;
    vm::Vec3 pg{m[0] * upm, m[1] * upm, m[2] * upm}, pd = v3scale(DP, upm);
    // col palmo del controller (posa grip di OpenXR) la granata va li': la posa di mira e' sulla punta del controller, la
    // crocetta stava piu' avanti del controller vero (screenshot dell'utente 25/12). Il punto della granata dove la tiene
    // la mano (impugnatura della tabella) e' l'origine prima del giro: dopo il giro sta a pd - pg*R, lo si mette sul palmo
    const st::HandInfo& hh = g_hand[1];
    if (hh.grip_ok && g_hand_ok[1]) {
        vm::Vec3 gpos{hh.gp[0] * upm, hh.gp[1] * upm, hh.gp[2] * upm};
        vm::Vec3 pr{pg.x * R.m[0][0] + pg.y * R.m[1][0] + pg.z * R.m[2][0], pg.x * R.m[0][1] + pg.y * R.m[1][1] + pg.z * R.m[2][1],
                    pg.x * R.m[0][2] + pg.y * R.m[1][2] + pg.z * R.m[2][2]};
        pd = v3add(gpos, pr);
    }
    return vm::translation(v3scale(pg, -1)) * R * vm::translation(pd);
}

vm::Mat4 lh_mirror() {
    vm::Mat4 m = vm::Mat4::identity();
    if (cfg().vr_left_handed) m.m[0][0] = -1;
    return m;
}
// Calibrazione per arma (richiesta dell'utente 26/12: "regolazione completa" del laser e dell'arma), in pcvr.ini.
// Chiave <arma> = file del modello in mano nel gioco + firma (vertici disegnati), es. m1_garand_834: ogni utente ha
// le armi delle sue mod ("queste calibrazioni vengano fatte sulle armi che ci sono in quel momento"), quindi la
// calibrazione va col modello davvero disegnato, non con la tabella delle armi originali:
//   wadj_<arma> = lato su avanti (cm) inclinazione_su imbardata_destra rollio_orario (gradi): l'arma nello spazio del
//                  controller, girata attorno al punto del controller e poi spostata (si porta dietro la bocca del laser)
//   ladj_<arma> = lato su avanti (cm) inclinazione_su imbardata_destra (gradi): partenza del laser (dopo quella della
//                  bocca) e direzione (dopo i -20 gradi di weapon_pitch_down)
// Valgono sempre; si regolano nella sessione di calibrazione (C.calib). Spazio del controller: x destra, y su, z avanti.
// file del modello dell'arma in mano nel gioco, senza cartella ne' .tik ("m1_garand"); "" se non si legge. Una lettura
// ogni 15 fotogrammi (fresh: subito, al cambio della firma)
const char* active_weapon_model(bool fresh = false) {
    static int last = -100;
    static char name[64] = "";
    if (!fresh && g_frame_no - last < 15) return name;
    last = g_frame_no;
    const BYTE* ents[64]; const BYTE* act = nullptr;
    char m[128];
    if (inv_raw(ents, &act) < 0 || !act || !game_cstr(act, 0x58, m, sizeof m)) { name[0] = 0; return name; }
    const char* s = strrchr(m, '/'); s = s ? s + 1 : m;
    size_t k = 0;
    for (; s[k] && s[k] != '.' && k + 1 < sizeof name; k++) {
        char c = s[k];
        name[k] = (isalnum((unsigned char)c) || c == '_') ? (char)tolower((unsigned char)c) : '_';
    }
    name[k] = 0;
    return name;
}
int g_calib_gen = 0;   // cresce a ogni cambio dell'arma calibrata (il pannello si ridisegna)
struct CalibAdj { int sig = -100000; char key[80] = ""; float w[6] = {0, 0, 0, 0, 0, 0}; float l[5] = {0, 0, 0, 0, 0}; float s[6] = {0, 0, 0, 0, 0, 0};
                 bool wdirty = false, ldirty = false, sdirty = false; } CA;
std::vector<CalibAdj> g_calib_mem;   // valori della sessione di prova (calib_save = 0), per arma, non scritti
void calib_save() {
    if (CA.sig <= 0) { CA.wdirty = CA.ldirty = CA.sdirty = false; return; }
    if (!C.calib_save) {
        if (!CA.wdirty && !CA.ldirty && !CA.sdirty) return;
        CA.wdirty = CA.ldirty = CA.sdirty = false;
        bool found = false;
        for (auto& m : g_calib_mem) if (!strcmp(m.key, CA.key)) { m = CA; found = true; }
        if (!found) g_calib_mem.push_back(CA);
        logf("mohaa: calibrazione (prova, non scritta): arma %s %.2f %.2f %.2f cm %.2f %.2f %.2f gradi, laser %.2f %.2f %.2f cm %.2f %.2f gradi",
             CA.key, CA.w[0], CA.w[1], CA.w[2], CA.w[3], CA.w[4], CA.w[5], CA.l[0], CA.l[1], CA.l[2], CA.l[3], CA.l[4]);
        return;
    }
    char k[100], v[96];
    if (CA.wdirty) {
        sprintf(k, "wadj_%s", CA.key);
        sprintf(v, "%.2f %.2f %.2f %.2f %.2f %.2f", CA.w[0], CA.w[1], CA.w[2], CA.w[3], CA.w[4], CA.w[5]);
        WritePrivateProfileStringA("mohaa", k, v, cfg().ini_path.c_str());
        logf("mohaa: calibrazione: arma %s scritta in pcvr.ini (%s = %s)", CA.key, k, v);
        CA.wdirty = false;
    }
    if (CA.ldirty) {
        sprintf(k, "ladj_%s", CA.key);
        sprintf(v, "%.2f %.2f %.2f %.2f %.2f", CA.l[0], CA.l[1], CA.l[2], CA.l[3], CA.l[4]);
        WritePrivateProfileStringA("mohaa", k, v, cfg().ini_path.c_str());
        logf("mohaa: calibrazione: laser dell'arma %s scritto in pcvr.ini (%s = %s)", CA.key, k, v);
        CA.ldirty = false;
    }
    if (CA.sdirty) {
        sprintf(k, "sadj_%s", CA.key);
        sprintf(v, "%.2f %.2f %.2f %.2f %.2f %.2f", CA.s[0], CA.s[1], CA.s[2], CA.s[3], CA.s[4], CA.s[5]);
        WritePrivateProfileStringA("mohaa", k, v, cfg().ini_path.c_str());
        logf("mohaa: calibrazione: mirino dell'arma %s scritto in pcvr.ini (%s = %s)", CA.key, k, v);
        CA.sdirty = false;
    }
}
const CalibAdj& calib_cur() {
    int sig = cur_weapon_sig();
    char key[80];
    if (sig > 0) {
        // mentre si mette via un'arma il gioco ha gia' il modello della nuova: il modello si lega alla firma solo con
        // la firma ferma da 20 fotogrammi; prima si usa quello gia' legato (o, la prima volta, quello letto adesso)
        static int prev_sig = 0, since = 0;
        static std::vector<std::pair<int, std::string>> bound;
        bool changed = sig != prev_sig;
        if (changed) { prev_sig = sig; since = g_frame_no; }
        const char* mdl = active_weapon_model(changed);
        std::string* known = nullptr;
        for (auto& p : bound) if (p.first == sig) known = &p.second;
        // legata una volta sola: mettendo via l'arma la firma resta quella vecchia e il modello e' gia' il nuovo
        // (p38_834 per 5 fotogrammi, tests\calib29)
        if (g_frame_no - since >= 20 && mdl[0] && !known) { bound.push_back({sig, mdl}); known = &bound.back().second; }
        const char* use = known ? known->c_str() : mdl;
        sprintf_s(key, "%s_%d", use[0] ? use : "arma", sig);
    } else key[0] = 0;
    if (sig != CA.sig || strcmp(key, CA.key)) {
        calib_save();
        CA = CalibAdj{};
        CA.sig = sig;
        strcpy_s(CA.key, key);
        g_calib_gen++;
        if (C.calib) logf("mohaa: calibrazione: arma in mano %s", key[0] ? key : "(nessuna)");
        if (sig <= 0) return CA;
        char k[100], v[128];
        // valori di base (calibrazioni dell'utente fatte diventare predefinite, 29/12: tests\modgame e tests\shgame,
        // pcvr.ini delle 15:12 e 15:15): valgono se pcvr.ini non ha la riga per quest'arma
        static const struct { const char* k; const char* v; } defs[] = {
            {"wadj_thompsonsmg_797", "0.05 4.93 -11.85 0.00 0.00 0.38"},     // AA
            {"wadj_springfield_1080", "0.00 1.14 0.00 0.00 0.00 0.00"},      // AA
            {"sadj_kar98sniper_1315", "-0.08 0.18 0.64 0.00 0.00 -29.29"},   // AA
            {"sadj_svt_rifle_856", "0.00 0.00 0.33 0.00 0.00 -19.89"},       // Spearhead
        };
        auto ini_or_def = [&](const char* kk) {
            GetPrivateProfileStringA("mohaa", kk, "", v, sizeof v, cfg().ini_path.c_str());
            if (!v[0]) for (auto& d : defs) if (!_stricmp(d.k, kk)) { strcpy_s(v, d.v); break; }
        };
        sprintf(k, "wadj_%s", key);
        ini_or_def(k);
        if (v[0]) sscanf_s(v, "%f %f %f %f %f %f", &CA.w[0], &CA.w[1], &CA.w[2], &CA.w[3], &CA.w[4], &CA.w[5]);
        sprintf(k, "ladj_%s", key);
        ini_or_def(k);
        if (v[0]) sscanf_s(v, "%f %f %f %f %f", &CA.l[0], &CA.l[1], &CA.l[2], &CA.l[3], &CA.l[4]);
        sprintf(k, "sadj_%s", key);
        ini_or_def(k);
        if (v[0]) sscanf_s(v, "%f %f %f %f %f %f", &CA.s[0], &CA.s[1], &CA.s[2], &CA.s[3], &CA.s[4], &CA.s[5]);
        for (auto& m : g_calib_mem) if (!strcmp(m.key, key)) { CA = m; break; }   // valori della prova in corso
        bool any = false;
        for (float x : CA.w) any = any || x != 0;
        for (float x : CA.l) any = any || x != 0;
        bool sany = false;
        for (float x : CA.s) sany = sany || x != 0;
        if (sany)
            logf("mohaa: calibrazione del mirino dell'arma %s: %.2f %.2f %.2f cm %.2f %.2f gradi, grandezza %+.0f%%",
                 key, CA.s[0], CA.s[1], CA.s[2], CA.s[3], CA.s[4], CA.s[5]);
        if (any)
            logf("mohaa: calibrazione dell'arma %s (pcvr.ini o prova in corso): arma %.2f %.2f %.2f cm %.2f %.2f %.2f gradi, laser %.2f %.2f %.2f cm %.2f %.2f gradi",
                 key, CA.w[0], CA.w[1], CA.w[2], CA.w[3], CA.w[4], CA.w[5], CA.l[0], CA.l[1], CA.l[2], CA.l[3], CA.l[4]);
    }
    return CA;
}
// rotazione della calibrazione (gradi: su, destra, rollio orario) nel sistema del controller (sinistrorso: x destra,
// y su, z avanti; quat_axis(1,0,0,+a) porta l'avanti in giu', (0,1,0,+a) a destra, (0,0,1,+a) la destra in su)
vm::Quat calib_rot(float up, float right, float roll_cw) {
    return vm::qmul(vm::quat_axis(0, 1, 0, right * RAD), vm::qmul(vm::quat_axis(1, 0, 0, -up * RAD), vm::quat_axis(0, 0, 1, -roll_cw * RAD)));
}
// calibrazione dell'arma (wadj_<firma>) nello spazio del controller: da mettere dopo grenade_hand_fix(), prima della
// posa della mano (sia in weapon_to_hand sia nel disegno dell'arma, che ha la sua copia della catena)
vm::Mat4 calib_weapon_mat() {
    const CalibAdj& a = calib_cur();
    if (!(a.w[0] || a.w[1] || a.w[2] || a.w[3] || a.w[4] || a.w[5])) return vm::Mat4::identity();
    float u = cfg().vr_units_per_meter / 100.0f;
    return vm::rotation(calib_rot(a.w[3], a.w[4], a.w[5])) * vm::translation(vm::Vec3{a.w[0] * u, a.w[1] * u, a.w[2] * u});
}
vm::Mat4 weapon_to_hand_base();
vm::Mat4 weapon_to_hand() { return weapon_to_hand_base() * calib_weapon_mat(); }
vm::Mat4 weapon_to_hand_base() {
    const Grip* gr = g_cur_grip;
    float gx = gr ? gr->x : C.grip[0], gy = gr ? gr->y : C.grip[1], gz = gr ? gr->z : C.grip[2];
    float gp = grip_pitch_eff(gr);
    float s = C.weapon_scale;
    vm::Mat4 flip = vm::Mat4::identity();
    flip.m[2][2] = -1;
    vm::Mat4 g = vm::Mat4::identity();
    g.m[0][0] = g.m[1][1] = g.m[2][2] = s;
    g.m[3][0] = -gx * s; g.m[3][1] = -gy * s; g.m[3][2] = -gz * s;
    vm::Mat4 tilt = vm::rotation(vm::quat_axis(0, 1, 0, grip_yaw(gr) * RAD)) * vm::rotation(vm::quat_axis(1, 0, 0, gp * RAD));
    tilt = tilt * vm::translation(vm::Vec3{-g_grip_off[0] * s, -g_grip_off[1] * s, -g_grip_off[2] * s});
    return flip * g * tilt * lh_mirror() * grenade_hand_fix();
}


// Posa di riposo dell'arma disegnata (rispetto alla vista). Il gioco anima l'arma: allo sparo la Colt si alza fino a
// ~18 gradi per ~12 fotogrammi, in ricarica gira. Il colpo pero' parte al fotogramma del server (20 al secondo) e
// dopo l'inizio dell'animazione: con la mira sulla canna animata il colpo andava a caso attorno al bersaglio, a
// seconda di quando cadeva (prova dell'utente). Laser e mira usano quindi la canna a riposo: si aggiorna solo con
// grilletto lasciato da 0.6 s e canna entro 3 gradi dalla posa di riposo (oscillazione da fermo); oltre (rinculo,
// ricarica) resta l'ultima posa di riposo, per al massimo 6 s (poi si accetta la nuova: cambio di posa vero).
struct RestWeapon {
    vm::Mat4 R;
    // posa ACCETTATA (trovata o nuova dopo 6 s): e' quella che si ricorda cambiando arma. Prima si ricordava R, che segue
    // l'arma entro 3 gradi dall'ancora: a ogni cambio d'arma l'ancora si spostava di altri 3 gradi al massimo (log
    // dell'utente 28/12 16:12 sull'autosave di t2l4: 2,8, poi 4,6, poi 5,6 gradi dalla posa vera; "durante il discorso
    // l'arma che ho in mano si alza": laser e mira dalla posa sbagliata per 6 s)
    vm::Mat4 RA;
    bool ok = false;              // posa di riposo valida per l'arma in mano
    const void* key = nullptr;    // arma (impugnatura della tabella, altrimenti texture del modello)
    int frame = -1;
    ULONGLONG trig_t = 0, off_t = 0;
    bool frozen = false;
    bool walk_hold = false;       // camminando: arma disegnata nella posa di riposo (la posa di corsa del gioco non si vede)
    float max_dev = 0;
    vm::Vec3 prev_ax{0, 0, 0};
    vm::Vec3 anchor{0, 0, -1};    // asse della canna della posa accettata: "vicino al riposo" si misura da qui
    int stable = 0;               // fotogrammi di fila con l'arma ferma (per accettare una posa nuova)
    std::vector<std::pair<const void*, vm::Mat4>> known;   // posa di riposo per arma (cambiando arma e tornando)
} RW;
IDirect3DBaseTexture9* g_weapon_tex_last = nullptr;   // texture del modello dell'arma dell'ultimo fotogramma
ULONGLONG g_shot_seen_t = 0;   // l'arma disegnata ha cominciato l'animazione dello sparo (il server ha sparato)

float axis_angle(const vm::Vec3& a, const vm::Vec3& b) {
    float la = v3len(a), lb = v3len(b);
    float c = la > 1e-6f && lb > 1e-6f ? dot(a, b) / (la * lb) : 1;
    return acosf((std::max)(-1.0f, (std::min)(1.0f, c))) * DEG;
}

// Posa di riposo dell'arma in mano. valid = false: nessuna ancora (arma appena estratta): la mira usa il controller.
// Prima, cambiando arma, si prendeva il primo fotogramma dell'animazione di estrazione e lo si teneva fino a 6 s: la
// mira puntava altrove, il gioco non la seguiva, la mira con la mano si sospendeva (braccio storto e tutto fermo per
// qualche secondo, prova dell'utente con Colt e Springfield). Ora una posa nuova si accetta solo con l'arma ferma
// (meno di 0,25 gradi a fotogramma per 8 fotogrammi) e la canna entro 25 gradi dall'avanti della vista.
bool two_hands_held();
vm::Mat4 rest_weapon(const vm::Mat4& cur, bool* valid = nullptr) {
    if (!C.barrel_rest) { if (valid) *valid = true; return cur; }
    if (RW.frame != g_frame_no) {
        RW.frame = g_frame_no;
        ULONGLONG now = GetTickCount64();
        if (g_hand_ok[1] && g_hand[1].trigger > 0.3f) RW.trig_t = now;
        const void* key = g_cur_grip ? (const void*)g_cur_grip : (const void*)g_weapon_tex_last;
        vm::Vec3 a{cur.m[0][0], cur.m[0][1], cur.m[0][2]};
        if (key != RW.key) {
            if (RW.ok && RW.key) {
                bool f = false;
                for (auto& k : RW.known) if (k.first == RW.key) { k.second = RW.RA; f = true; }
                if (!f && RW.known.size() < 32) RW.known.push_back({RW.key, RW.RA});
                if (getenv("PCVR_AIM_LOG"))
                    logf("mohaa: (prova) posa di riposo ricordata: quella accettata (l'ultima seguita era a %.1f gradi)",
                         axis_angle(vm::Vec3{RW.R.m[0][0], RW.R.m[0][1], RW.R.m[0][2]}, vm::Vec3{RW.RA.m[0][0], RW.RA.m[0][1], RW.RA.m[0][2]}));
            }
            RW.key = key; RW.ok = false; RW.stable = 0; RW.off_t = 0;
            for (auto& k : RW.known) if (k.first == key) { RW.R = RW.RA = k.second; RW.ok = true; }
            if (RW.ok) RW.anchor = vm::Vec3{RW.R.m[0][0], RW.R.m[0][1], RW.R.m[0][2]};
            {
                static int nk = 0;
                if (nk++ < 200 || getenv("PCVR_AIM_LOG"))
                    logf("mohaa: arma: modello cambiato (%s, firma %d): posa di riposo %s", g_cur_grip ? g_cur_grip->name : "texture", g_weapon_sig, RW.ok ? "ricordata" : "da trovare");
            }
        }
        float step = axis_angle(a, RW.prev_ax);
        RW.prev_ax = a;
        RW.stable = step < 0.25f ? RW.stable + 1 : 0;
        // avanti della vista del gioco (OpenGL: -z) nello spazio in cui e' espresso l'asse della canna
        float fwd = axis_angle(a, vm::Vec3{0, 0, -1});
        bool firing = now - RW.trig_t < 600;
        // camminando il gioco abbassa alcune armi (Panzerschreck di Spearhead: 24,4 gradi in giu' finche' ci si muove,
        // tests\sh_pz2): in mano l'arma si abbassava camminando e dopo 6 s la posa di corsa diventava quella di riposo,
        // poi da fermi tornava su e di nuovo dopo 6 s ("il bazooka portatile si spostava continuamente", utente 28/12).
        // Camminando (e 0,5 s dopo, mentre il gioco la rialza) l'arma si disegna a riposo; dopo lo sparo no (ricarica)
        bool walking = g_frame_no - g_walk_frame < 45;
        RW.walk_hold = RW.ok && walking && !firing && now - RW.trig_t > 5000;
        {
            static bool said_wh = false;
            if (RW.walk_hold != said_wh && getenv("PCVR_AIM_LOG")) logf("mohaa: (prova) arma disegnata a riposo camminando: %s (%.1f gradi dal riposo)", RW.walk_hold ? "si'" : "no", axis_angle(a, RW.anchor));
            said_wh = RW.walk_hold;
        }
        if (!RW.ok) {
            if (RW.stable >= 8 && fwd < 25 && !firing) {
                RW.R = RW.RA = cur; RW.ok = true; RW.off_t = 0; RW.anchor = a;
                static int nf = 0;
                if (nf++ < 200 || getenv("PCVR_AIM_LOG")) logf("mohaa: arma: posa di riposo trovata (canna %.1f gradi dall'avanti della vista)", fwd);
            }
        } else {
            // distanza dalla posa ACCETTATA (non dall'ultima copiata): prima, confrontando con il fotogramma prima,
            // l'inizio lento della ricarica dello Springfield trascinava la posa di riposo fino a 19 gradi di lato e
            // laser, mira e mirino restavano storti per secondi dopo la ricarica (prove ric_sc4 / ric_sc5)
            float dev = axis_angle(a, RW.anchor);
            bool near_rest = dev < 3;
            if (firing && dev > 1.0f && now - RW.trig_t < 600) g_shot_seen_t = now;
            // dopo una ricarica (o lo sparo) l'arma rientra in posa muovendosi ancora: la si riprende solo ferma, altrimenti
            // il laser seguiva per un po' l'arma che si assestava (prova dell'utente: posizione sbagliata dopo la ricarica)
            if (near_rest && !firing && (!RW.off_t || RW.stable >= 8)) { RW.R = cur; RW.off_t = 0; }
            else {
                if (!RW.off_t) RW.off_t = now;
                // fuori posa a lungo: cambio di posa vero (accettata solo ferma e in avanti, come all'estrazione)
                if (walking) RW.off_t = now;   // la posa di corsa non diventa quella di riposo
                if (!firing && now - RW.off_t > 6000 && RW.stable >= 8 && fwd < 25) {
                    static int na = 0;
                    if (na++ < 100) logf("mohaa: arma: posa di riposo nuova dopo 6 s fuori posa (%.1f gradi dalla vecchia, %.1f dall'avanti della vista, firma %d)", dev, fwd, g_weapon_sig);
                    RW.R = RW.RA = cur; RW.off_t = 0; RW.anchor = a;
                }
            }
            bool fr = RW.off_t != 0 || firing;
            if (fr) RW.max_dev = (std::max)(RW.max_dev, dev);
            {   // diagnosi (arma storta dopo la ricarica, utente 16/12): fuori posa senza grilletto da piu' di 2 s
                static ULONGLONG last_said = 0;
                static int ns = 0;
                if (RW.off_t && !firing && now - RW.off_t > 2000 && now - last_said > 1000 && ns < 300) {
                    last_said = now; ns++;
                    logf("mohaa: arma: fuori posa da %.1f s: %.1f gradi dalla posa di riposo, %.1f dall'avanti della vista, ferma da %d fotogrammi, firma %d, due mani %d",
                         (now - RW.off_t) / 1000.0f, dev, fwd, RW.stable, g_weapon_sig, (int)two_hands_held());
                }
            }
            if (fr != RW.frozen && getenv("PCVR_AIM_LOG")) {
                if (fr) logf("mohaa: (prova) canna a riposo bloccata (%s)", firing ? "grilletto" : "canna fuori posa");
                else logf("mohaa: (prova) canna a riposo libera: l'arma disegnata si e' scostata fino a %.1f gradi", RW.max_dev);
            }
            if (!fr) RW.max_dev = 0;
            RW.frozen = fr;
        }
    }
    if (valid) *valid = RW.ok;
    return RW.ok ? RW.R : cur;
}

// Altezza del laser per arma (laser_up_<firma> in pcvr.ini, cm, + = piu' su): il raggio si sposta parallelo, lungo
// il "su" dell'arma, senza girare; la mira lo segue. Con laser_adjust = 1 la levetta destra su/giu' lo regola e il
// valore si scrive in pcvr.ini appena la levetta torna al centro.
struct LaserUp { int sig = -1; float cm = 0; bool dirty = false; } LU;
float laser_up_cm() {
    if (!g_cur_grip) return 0;
    if (LU.sig != g_cur_grip->sig) {
        if (LU.dirty) LU.dirty = false;
        LU.sig = g_cur_grip->sig;
        char k[32];
        sprintf(k, "laser_up_%d", LU.sig);
        LU.cm = ini_f("mohaa", k, 0);
        if (LU.cm != 0) logf("mohaa: laser di %s alzato di %+.2f cm (pcvr.ini %s)", g_cur_grip->name, LU.cm, k);
    }
    return LU.cm;
}
void laser_adjust_update(float stick_y, float dt) {
    if (!g_cur_grip) return;
    laser_up_cm();
    if (fabsf(stick_y) > 0.2f) {
        LU.cm += stick_y * fabsf(stick_y) * 3.0f * dt;   // al massimo 3 cm/s, piano con la levetta poco spinta
        LU.cm = (std::max)(-15.0f, (std::min)(15.0f, LU.cm));
        LU.dirty = true;
    } else if (LU.dirty) {
        LU.dirty = false;
        char k[32], v[32];
        sprintf(k, "laser_up_%d", LU.sig);
        sprintf(v, "%.2f", LU.cm);
        WritePrivateProfileStringA("mohaa", k, v, cfg().ini_path.c_str());
        logf("mohaa: regolazione: laser di %s a %+.2f cm, scritto in pcvr.ini (%s = %s)", g_cur_grip->name, LU.cm, k, v);
    }
}

// calibrazione del laser dell'arma in mano (ladj_<firma>): partenza spostata e direzione girata nel sistema del controller
void laser_calib(const vm::Quat& q, vm::Vec3& o, vm::Vec3& d) {
    const CalibAdj& a = calib_cur();
    if (a.l[0] || a.l[1] || a.l[2]) o = v3add(o, vm::qrot(q, vm::Vec3{a.l[0] / 100, a.l[1] / 100, a.l[2] / 100}));
    if (a.l[3] || a.l[4]) {
        vm::Quat qc = vm::qconj(q);
        d = vm::qrot(q, vm::qrot(calib_rot(a.l[3], a.l[4], 0), vm::qrot(qc, d)));
    }
}
// Sessione di calibrazione: sei voci, ognuna muove due valori con la levetta destra (x e y)
struct CalibMode { const wchar_t* name; const wchar_t* sx; const wchar_t* sy; int ix, iy; };   // indici: 0-5 arma, 10-14 laser, 20-25 mirino, -1 nessuno
// le ultime tre (immagine del cannocchiale, sadj_<arma>) solo con un'arma col cannocchiale: richiesta dell'utente 28/12,
// "alcuni modpack non hanno la stessa posizione" del cannocchiale
const CalibMode CALIB_MODES[9] = {
    {L"Weapon position: side / height", L"right", L"up", 0, 1},
    {L"Weapon position: forward / roll", L"roll clockwise", L"forward", 5, 2},
    {L"Weapon angle: horizontal / vertical", L"right", L"up", 4, 3},
    {L"Laser start: side / height", L"right", L"up", 10, 11},
    {L"Laser start: forward", nullptr, L"forward", -1, 12},
    {L"Laser angle: horizontal / vertical", L"right", L"up", 14, 13},
    {L"Scope image: side / height", L"right", L"up", 20, 21},
    {L"Scope image: forward / size", L"size", L"forward", 25, 22},
    {L"Scope image angle: horizontal / vertical", L"right", L"up", 24, 23}};
bool calib_has_scope() { return g_cur_grip && g_cur_grip->sc[4] > 0; }
int calib_nmodes() { return calib_has_scope() ? 9 : 6; }
struct CalibUi { int mode = 0; bool a = false, b = false, c = false, first = true; bool dirty = true; ULONGLONG drawn = 0;
                 IDirect3DTexture9* tex = nullptr; int sig_drawn = -100000; } CU;
float* calib_val(int i) { return i < 0 ? nullptr : i < 10 ? &CA.w[i] : i < 20 ? &CA.l[i - 10] : &CA.s[i - 20]; }
bool& calib_dirty(int i) { return i < 10 ? CA.wdirty : i < 20 ? CA.ldirty : CA.sdirty; }
// Sessione di calibrazione (Calibra armi.bat): dal menu carica l'addestramento coi trucchi (spdevmap: solo cosi'
// funzionano give e testthread, non su un save), poi tutte le armi e main/pcvr/calib.scr (porte dei poligoni aperte,
// giocatore al banco del poligono della pistola, dove era il save copia_quick_bersaglio), girato verso i bersagli
// All'ingresso nella sessione di calibrazione (richiesta dell'utente 26/12): copia di testo delle impostazioni di
// calibrazione attuali di pcvr.ini [mohaa] (wadj_, ladj_, laser_up_, weapon_pitch_down) in
// calibrazioni_backup\calibrazione_AAAAMMGG_HHMMSS.txt accanto a pcvr.ini; un file nuovo a ogni sessione
void calib_backup() {
    const std::string& ini = cfg().ini_path;
    std::string dir = ini.substr(0, ini.find_last_of("\\/") + 1) + "calibrazioni_backup";
    CreateDirectoryA(dir.c_str(), nullptr);
    SYSTEMTIME t; GetLocalTime(&t);
    char name[64];
    sprintf_s(name, "\\calibrazione_%04d%02d%02d_%02d%02d%02d.txt", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    std::string path = dir + name;
    std::vector<char> sec(65536);
    DWORD n = GetPrivateProfileSectionA("mohaa", sec.data(), (DWORD)sec.size(), ini.c_str());
    FILE* f = nullptr;
    if (fopen_s(&f, path.c_str(), "wb") || !f) { logf("mohaa: calibrazione: non riesco a creare il backup %s", path.c_str()); return; }
    fprintf(f, "; Backup delle impostazioni di calibrazione delle armi (mod VR), %02d/%02d/%04d %02d:%02d:%02d\r\n",
            t.wDay, t.wMonth, t.wYear, t.wHour, t.wMinute, t.wSecond);
    fprintf(f, "; da %s, sezione [mohaa]. Per ripristinarle: copiare le righe qui sotto in quella sezione\r\n", ini.c_str());
    fprintf(f, "; wadj_<arma> = arma: lato su avanti (cm) su destra rollio (gradi); ladj_<arma> = laser: lato su avanti (cm) su destra (gradi);\r\n; sadj_<arma> = immagine del mirino: lato su avanti (cm) su destra (gradi) grandezza (%% in piu')\r\n\r\n[mohaa]\r\n");
    int cnt = 0;
    for (const char* s = sec.data(); s < sec.data() + n && *s; s += strlen(s) + 1) {
        if (_strnicmp(s, "wadj_", 5) && _strnicmp(s, "ladj_", 5) && _strnicmp(s, "sadj_", 5) && _strnicmp(s, "laser_up_", 9) && _strnicmp(s, "weapon_pitch_down", 17)) continue;
        fprintf(f, "%s\r\n", s);
        cnt++;
    }
    if (!cnt) fprintf(f, "; (nessuna impostazione di calibrazione in pcvr.ini: valgono quelle predefinite)\r\n");
    fclose(f);
    logf("mohaa: calibrazione: backup delle impostazioni attuali (%d righe) in %s", cnt, path.c_str());
}
// Spearhead: l'eseguibile rifiuta in single player le mappe di AA (m1..m6, training, void): nel caricamento della mappa
// (moh_spearhead.exe 0x480822) "jne" salta i controlli solo se g_gametype != 0, altrimenti strcmp coi nomi e uscita
// senza messaggi (tests\sh_calib4/7: spdevmap training ignorato; g_gametype e' latched e spdevmap lo rimette a 0, sh_calib8/9).
// Richiesta dell'utente 28/12 (sessione di calibrazione delle armi di Spearhead sul poligono di AA, "salta il controllo
// solo in memoria"): solo con la sessione di calibrazione, solo in memoria, il salto diventa sempre. Exe su disco intatto.
// Byte diversi (altra versione): non si tocca.
int sh_aa_map_patch() {   // 1 = applicata ora, 0 = gia' fatta, -1 = codice diverso
    static int done = 0;
    if (done) return 0;
    BYTE* a = (BYTE*)GetModuleHandleA(nullptr) + 0x80822;
    static const BYTE orig[6] = {0x0F, 0x85, 0x93, 0x00, 0x00, 0x00};
    static const BYTE next[5] = {0x80, 0x7C, 0x24, 0x04, 0x6D};   // cmp byte ptr [esp+4], 'm'
    static const BYTE patched[6] = {0xE9, 0x94, 0x00, 0x00, 0x00, 0x90};   // jmp 0x4808BB
    __try {
        if (memcmp(a, patched, 6) == 0) { done = 1; return 0; }
        if (memcmp(a, orig, 6) != 0 || memcmp(a + 6, next, 5) != 0) { done = -1; return -1; }
    } __except (EXCEPTION_EXECUTE_HANDLER) { done = -1; return -1; }
    DWORD old;
    if (!VirtualProtect(a, 6, PAGE_EXECUTE_READWRITE, &old)) { done = -1; return -1; }
    memcpy(a, patched, 6);
    VirtualProtect(a, 6, old, &old);
    FlushInstructionCache(GetCurrentProcess(), a, 6);
    done = 1;
    return 1;
}
void calib_session_tick() {
    if (!C.calib || !eng::Cbuf_AddText) return;
    if (eng::is_spearhead()) {
        int r = sh_aa_map_patch();
        if (r == 1) logf("mohaa: calibrazione: Spearhead puo' caricare l'addestramento di AA (controllo delle mappe di AA saltato in memoria)");
        else if (r < 0) { static bool said = false; if (!said) { said = true; logf("mohaa: calibrazione: controllo delle mappe di AA NON saltato: codice di moh_spearhead.exe diverso dal previsto"); } }
    }
    static ULONGLONG equip_at = 0;
    static int equip_tries = 0;
    static bool backed = false;
    if (!backed) { backed = true; calib_backup(); }
    static bool map_sent = false;
    if (!map_sent && !A.init && g_frame_no >= 400) {
        map_sent = true;
        eng::cmd("set cheats 1");
        eng::cmd("set thereisnomonkey 1");
        eng::cmd("spdevmap training");
        logf("mohaa: calibrazione: carico l'addestramento (spdevmap training, trucchi accesi)");
    }
    if (A.init) map_sent = true;   // gia' in un livello: lo si lascia
    if (g_calib_loaded && GetTickCount64() - g_calib_loaded > 2500) {
        g_calib_loaded = 0;
        if (eng::is_spearhead()) {
            // solo le armi a mano della campagna di Spearhead (nei file delle mappe t1l1..t3l2: raccolte o date dagli
            // script; senza postazioni, Flak, nebelwerfer, MG42): "give all" ne dava 32 anche del multigiocatore (BAR,
            // Springfield, Hi-Standard...); "una marea di armi, dovrebbe mettere solo quelle del single player", utente 28/12
            static const char* const SH_SP[] = {"colt45", "p38", "nagant_revolver", "webley_revolver", "m1_garand", "kar98",
                "kar98sniper", "enfield", "g43", "mosin_nagant_rifle", "svt_rifle", "thompsonsmg", "mp40", "mp44", "ppsh_smg", "sten",
                "bazooka", "panzerschreck", "shotgun", "m2frag_grenade_sp", "steilhandgranate", "mills_grenade", "russian_f1_grenade",
                "nebelhandgranate", "m18_smoke_grenade", "rdg-1_smoke_grenade"};
            for (const char* w : SH_SP) { std::string c = std::string("give models/weapons/") + w + ".tik"; eng::cmd(c.c_str()); }
            // binocolo: c'e' nella campagna (t1l1..t2l1, gags/t1l1_barn_crash.scr ecc.), mancava ("nella calibrazione di
            // sh non c'e' il binocolo", utente 29/12)
            eng::cmd("give models/items/binoculars.tik");
            logf("mohaa: calibrazione: date le %d armi della campagna di Spearhead e il binocolo", (int)(sizeof(SH_SP) / sizeof(SH_SP[0])));
        } else
            eng::cmd("give all");
        eng::cmd("testthread pcvr/calib.scr main");
        A.body_yaw = 90;   // verso i bersagli (+y nella mappa)
        logf("mohaa: calibrazione: give all, porte aperte e banco del poligono (pcvr/calib.scr), imbardata 90");
        equip_at = GetTickCount64();
    }
    // poi un'arma in mano: senza arma il gioco non disegna braccia e mani, e col poligono grande non si vedeva dove
    // fosse il controller (sessione dell'utente 28/12: poligono aperto 11 volte, nessuna arma presa)
    if (equip_at && GetTickCount64() - equip_at > 1500) {
        if (cur_weapon_sig() > 0 || calib_equip_weapon() || ++equip_tries >= 5) equip_at = 0;
        else equip_at = GetTickCount64();
    }
}
void calib_update(const st::HandInfo& r, float dt) {
    calib_cur();
    if (CU.first) { CU.first = false; CU.a = r.primary; CU.b = r.secondary; CU.c = r.stick_click; }
    if (CA.sig <= 0 || !A.active) {   // nessuna arma in mano (o fuori dal gioco): niente da regolare
        CU.a = r.primary; CU.b = r.secondary; CU.c = r.stick_click;
        if (CU.sig_drawn != g_calib_gen) CU.dirty = true;
        return;
    }
    // A/Croce: voce dopo, B/Cerchio: voce prima (giro delle 6, 9 con il cannocchiale)
    int nm = calib_nmodes();
    if (CU.mode >= nm) { CU.mode = 0; CU.dirty = true; }
    if (r.primary && !CU.a) { CU.mode = (CU.mode + 1) % nm; CU.dirty = true; }
    if (r.secondary && !CU.b) { CU.mode = (CU.mode + nm - 1) % nm; CU.dirty = true; }
    const CalibMode& m = CALIB_MODES[CU.mode];
    if (r.stick_click && !CU.c) {
        for (int i : {m.ix, m.iy}) if (float* v = calib_val(i)) { *v = 0; calib_dirty(i) = true; }
        logf("mohaa: calibrazione: azzerata la voce '%ls' dell'arma %s", m.name, CA.key);
        calib_save(); CU.dirty = true;
    }
    CU.a = r.primary; CU.b = r.secondary; CU.c = r.stick_click;
    bool moving = false;
    float ax[2] = {r.stick_x, r.stick_y};
    int id[2] = {m.ix, m.iy};
    for (int k = 0; k < 2; k++) {
        float s = ax[k];
        if (fabsf(s) < 0.2f) continue;
        float* v = calib_val(id[k]);
        if (!v) continue;
        int i = id[k];
        bool ang = (i >= 3 && i < 10) || (i >= 13 && i < 20) || i == 23 || i == 24;
        bool scope_cm = i >= 20 && i <= 22, size = i == 25;
        // gradi/s, cm/s alla levetta tutta spinta (piano con la levetta poco spinta); il vetro del mirino e' piccolo
        // (raggio 2 cm): spostamenti piu' lenti; grandezza in % al secondo
        float rate = size ? 30.0f : ang ? 8.0f : scope_cm ? 1.5f : 3.0f;
        *v += s * fabsf(s) * rate * dt;
        float lo = size ? -75.0f : ang ? -45.0f : scope_cm ? -10.0f : -30.0f, hi = size ? 300.0f : -lo;
        *v = (std::max)(lo, (std::min)(hi, *v));
        calib_dirty(i) = true;
        moving = true;
    }
    if (moving) CU.dirty = true;
    else if (CA.wdirty || CA.ldirty || CA.sdirty) calib_save();   // levetta tornata al centro: si scrive
}
void calib_render() {
    const int W = 768, H = 512;
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = W; bi.bmiHeader.biHeight = -H; bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32;
    void* bits = nullptr;
    HDC dc = CreateCompatibleDC(nullptr);
    HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!bmp || !bits) { if (bmp) DeleteObject(bmp); DeleteDC(dc); return; }
    HGDIOBJ ob = SelectObject(dc, bmp);
    const int Hu = calib_nmodes() > 6 ? H : 384;   // parte usata (il resto non si disegna: calib_draw)
    RECT all{0, 0, W, H}, used{0, 0, W, Hu};
    HBRUSH bg = CreateSolidBrush(RGB(22, 26, 30)); FillRect(dc, &all, bg); DeleteObject(bg);
    HBRUSH fr = CreateSolidBrush(RGB(150, 140, 90)); FrameRect(dc, &used, fr); DeleteObject(fr);
    SetBkMode(dc, TRANSPARENT);
    HFONT big = CreateFontW(-30, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Segoe UI");
    HFONT fnt = CreateFontW(-22, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Segoe UI");
    HFONT sml = CreateFontW(-18, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Segoe UI");
    HGDIOBJ of = SelectObject(dc, big);
    wchar_t t[256];
    if (CA.sig <= 0) swprintf(t, 256, L"CALIBRATION  -  take a weapon (hold X: weapon polygon)");
    else swprintf(t, 256, L"CALIBRATION  -  %S", CA.key);   // modello in mano adesso + firma (le armi delle mod di ognuno)
    SetTextColor(dc, RGB(235, 215, 140));
    RECT r{12, 8, W - 12, 46};
    DrawTextW(dc, t, -1, &r, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);
    SelectObject(dc, fnt);
    int nm = calib_nmodes();
    for (int i = 0; i < nm; i++) {
        RECT rr{12, 52 + i * 30, W - 12, 52 + (i + 1) * 30};
        if (i == CU.mode) { HBRUSH hb = CreateSolidBrush(RGB(70, 78, 52)); FillRect(dc, &rr, hb); DeleteObject(hb); }
        SetTextColor(dc, i == CU.mode ? RGB(255, 240, 160) : RGB(190, 190, 190));
        const CalibMode& m = CALIB_MODES[i];
        if (m.sx) swprintf(t, 256, L"%s     (stick: \u2194 %s, \u2195 %s)", m.name, m.sx, m.sy);
        else swprintf(t, 256, L"%s     (stick: \u2195 %s)", m.name, m.sy);
        RECT lr{20, rr.top, W - 16, rr.bottom};
        DrawTextW(dc, t, -1, &lr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    }
    SetTextColor(dc, RGB(225, 225, 225));
    HFONT val = CreateFontW(-19, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Segoe UI");
    SelectObject(dc, val);
    swprintf(t, 256, L"Weapon: side %+.1f  up %+.1f  fwd %+.1f cm   up %+.1f\u00b0  right %+.1f\u00b0  roll %+.1f\u00b0",
             CA.w[0], CA.w[1], CA.w[2], CA.w[3], CA.w[4], CA.w[5]);
    int vy = 58 + nm * 30;
    RECT v1{12, vy, W - 12, vy + 30};
    DrawTextW(dc, t, -1, &v1, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    swprintf(t, 256, L"Laser:  side %+.1f  up %+.1f  fwd %+.1f cm   up %+.1f\u00b0  right %+.1f\u00b0",
             CA.l[0], CA.l[1], CA.l[2], CA.l[3], CA.l[4]);
    RECT v2{12, vy + 32, W - 12, vy + 62};
    DrawTextW(dc, t, -1, &v2, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    int hy = vy + 68;
    if (nm > 6) {
        swprintf(t, 256, L"Scope:  side %+.1f  up %+.1f  fwd %+.1f cm   up %+.1f\u00b0  right %+.1f\u00b0  size %.0f%%",
                 CA.s[0], CA.s[1], CA.s[2], CA.s[3], CA.s[4], 100 + CA.s[5]);
        RECT v3{12, vy + 64, W - 12, vy + 94};
        DrawTextW(dc, t, -1, &v3, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
        hy = vy + 100;
    }
    SelectObject(dc, sml);
    SetTextColor(dc, RGB(160, 160, 160));
    if (!C.calib_save) {
        SetTextColor(dc, RGB(240, 170, 90));
        RECT tr{12, Hu - 30, W - 12, Hu - 6};
        DrawTextW(dc, L"TEST ONLY - nothing is written: values are lost when the game closes", -1, &tr, DT_LEFT | DT_SINGLELINE);
        SetTextColor(dc, RGB(160, 160, 160));
    }
    RECT hr{12, hy, W - 12, Hu - 32};
    DrawTextW(dc, L"A / B: next / previous item   \u00b7   right stick: adjust   \u00b7   stick click: reset item\n"
                  L"X held: weapon polygon (release on a weapon)   \u00b7   Y: hide / show this panel",
              -1, &hr, DT_LEFT | DT_TOP | DT_WORDBREAK);
    SelectObject(dc, of);
    DeleteObject(big); DeleteObject(fnt); DeleteObject(sml); DeleteObject(val);
    GdiFlush();
    D3DLOCKED_RECT lr;
    if (CU.tex && SUCCEEDED(CU.tex->LockRect(0, &lr, nullptr, 0))) {
        for (int y = 0; y < H; y++) {
            const DWORD* src = (const DWORD*)bits + (size_t)y * W;
            DWORD* dst = (DWORD*)((BYTE*)lr.pBits + (size_t)y * lr.Pitch);
            for (int x = 0; x < W; x++) dst[x] = src[x] | 0xFF000000u;
        }
        CU.tex->UnlockRect(0);
    }
    SelectObject(dc, ob);
    DeleteObject(bmp);
    DeleteDC(dc);
}
// pannello sopra il controller sinistro, rivolto verso gli occhi
void calib_draw(IDirect3DDevice9* dev, const float view[16], const float proj[16]) {
    if (!C.calib || !g_hand_ok[0] || !g_calib_panel) return;
    calib_cur();
    if (!CU.tex && FAILED(dev->CreateTexture(768, 512, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &CU.tex, nullptr))) { CU.tex = nullptr; return; }
    ULONGLONG now = GetTickCount64();
    static int nm_drawn = 0;
    if (calib_nmodes() != nm_drawn) { nm_drawn = calib_nmodes(); CU.dirty = true; }
    if ((CU.dirty || CU.sig_drawn != g_calib_gen) && now - CU.drawn > 80) {
        calib_render();
        CU.dirty = false; CU.sig_drawn = g_calib_gen; CU.drawn = now;
    }
    const st::HandInfo& h = g_hand[0];
    float upm = cfg().vr_units_per_meter;
    const float* M = view;
    vm::Vec3 ex{M[0], M[4], M[8]}, ey{M[1], M[5], M[9]};
    vm::Vec3 c{h.p[0] * upm, (h.p[1] + 0.16f) * upm, h.p[2] * upm};
    // texture 768x512: senza cannocchiale si usano le prime 384 righe (pannello piu' basso, come prima)
    float fv = calib_nmodes() > 6 ? 1.0f : 384.0f / 512;
    float hw = 0.14f * upm, hh = 0.14f * 512 / 768 * fv * upm;
    struct V { float x, y, z, u, v; };
    auto P = [&](float sx, float sy, float u, float v) {
        return V{c.x + ex.x * sx * hw + ey.x * sy * hh, c.y + ex.y * sx * hw + ey.y * sy * hh, c.z + ex.z * sx * hw + ey.z * sy * hh, u, v};
    };
    V v[6] = {P(-1, 1, 0, 0), P(1, 1, 1, 0), P(-1, -1, 0, fv), P(1, 1, 1, 0), P(1, -1, 1, fv), P(-1, -1, 0, fv)};
    IDirect3DStateBlock9* sb = nullptr;
    if (FAILED(dev->CreateStateBlock(D3DSBT_ALL, &sb))) return;
    D3DMATRIX I = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    dev->SetTransform(D3DTS_WORLD, &I);
    dev->SetTransform(D3DTS_VIEW, (const D3DMATRIX*)view);
    dev->SetTransform(D3DTS_PROJECTION, (const D3DMATRIX*)proj);
    dev->SetVertexShader(nullptr);
    dev->SetPixelShader(nullptr);
    dev->SetFVF(D3DFVF_XYZ | D3DFVF_TEX1);
    dev->SetTexture(0, CU.tex);
    dev->SetTexture(1, nullptr);
    dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
    dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
    dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
    dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
    dev->SetTextureStageState(0, D3DTSS_TEXCOORDINDEX, 0);
    dev->SetTextureStageState(0, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
    dev->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
    dev->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
    dev->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
    dev->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
    dev->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
    dev->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
    dev->SetRenderState(D3DRS_ZENABLE, FALSE);
    dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
    dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    dev->SetRenderState(D3DRS_FOGENABLE, FALSE);
    dev->SetRenderState(D3DRS_LIGHTING, FALSE);
    dev->SetRenderState(D3DRS_STENCILENABLE, FALSE);
    dev->SetRenderState(D3DRS_CLIPPING, TRUE);
    dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
    pcvr::raw_draw_up(dev, D3DPT_TRIANGLELIST, 2, v, sizeof(V));
    sb->Apply();
    sb->Release();
}
void barrel_ray(vm::Vec3& o, vm::Vec3& d, float* start) {
    if (mg_ray(o, d)) { if (start) *start = 0.35f; return; }   // sulla mitragliatrice: lungo la sua canna
    if (tank_on()) {   // carro: il raggio del controller destro (nessuna arma in mano)
        const st::HandInfo& th = g_hand[1];
        vm::Quat tq{th.q[0], th.q[1], th.q[2], th.q[3]};
        o = vm::Vec3{th.p[0], th.p[1], th.p[2]};
        d = vm::qrot(tq, {0, 0, 1});
        if (start) *start = 0.05f;
        return;
    }
    const st::HandInfo& h = g_hand[1];
    float lup = laser_up_cm() / 100.0f;
    vm::Quat q{h.q[0], h.q[1], h.q[2], h.q[3]};
    float k = C.weapon_scale / cfg().vr_units_per_meter;
    const Grip* g = g_cur_grip;
    bool table_pm = g && (g->pm[0] != 0 || g->pm[1] != 0 || g->pm[2] != 0);
    const float* pm_src = table_pm ? g->pm : C.auto_muzzle && g_cur_auto ? g_cur_auto->pm : nullptr;
    if (pm_src && g_have_wpn_W && g_frame_no - g_wpn_W_frame <= 2) {
        // canna disegnata: bocca e asse +x del modello portati nello spazio della mano, poi del corpo
        bool rest_ok = true;
        vm::Mat4 M = rest_weapon(g_wpn_W * g_wpn_V, &rest_ok) * weapon_to_hand();
        if (!rest_ok) goto controller_ray;   // arma appena estratta: posa di riposo non ancora trovata
        const float* p = pm_src;
        vm::Vec3 pm{p[0] * M.m[0][0] + p[1] * M.m[1][0] + p[2] * M.m[2][0] + M.m[3][0],
                    p[0] * M.m[0][1] + p[1] * M.m[1][1] + p[2] * M.m[2][1] + M.m[3][1],
                    p[0] * M.m[0][2] + p[1] * M.m[1][2] + p[2] * M.m[2][2] + M.m[3][2]};
        vm::Vec3 ax{M.m[0][0], M.m[0][1], M.m[0][2]};
        if (g && (g->st[0] || g->st[3])) {
            // linea di mira: dalla diottra alla punta del mirino; il laser parte dal mirino
            const float* r = g->st;
            const float* f = g->st + 3;
            vm::Vec3 pr{r[0] * M.m[0][0] + r[1] * M.m[1][0] + r[2] * M.m[2][0] + M.m[3][0],
                        r[0] * M.m[0][1] + r[1] * M.m[1][1] + r[2] * M.m[2][1] + M.m[3][1],
                        r[0] * M.m[0][2] + r[1] * M.m[1][2] + r[2] * M.m[2][2] + M.m[3][2]};
            pm = vm::Vec3{f[0] * M.m[0][0] + f[1] * M.m[1][0] + f[2] * M.m[2][0] + M.m[3][0],
                          f[0] * M.m[0][1] + f[1] * M.m[1][1] + f[2] * M.m[2][1] + M.m[3][1],
                          f[0] * M.m[0][2] + f[1] * M.m[1][2] + f[2] * M.m[2][2] + M.m[3][2]};
            ax = v3sub(pm, pr);
            if (getenv("PCVR_SIGHT_LOG") && start && g_frame_no % 60 == 0) {
                float upm = cfg().vr_units_per_meter;
                vm::Vec3 a = vm::qrot(q, v3scale(pr, 1 / upm));
                logf("mohaa: (prova) diottra %.3f %.3f %.3f (mano %.3f %.3f %.3f)", h.p[0] + a.x, h.p[1] + a.y, h.p[2] + a.z, h.p[0], h.p[1], h.p[2]);
            }
        }
        float l = v3len(ax);
        if (l > 1e-6f) {
            float upm = cfg().vr_units_per_meter;
            vm::Vec3 m = vm::qrot(q, v3scale(pm, 1 / upm));
            o = vm::Vec3{h.p[0] + m.x, h.p[1] + m.y, h.p[2] + m.z};
            d = vm::qrot(q, v3scale(ax, 1 / l));
            const vm::Vec3 d_drawn = d;   // canna come e' disegnata (prima di forzare il laser)
            // weapon_pitch_down: direzione esatta dal controller (N gradi in giu', 0 di lato) per tutte le armi; la canna
            // disegnata e' gia' ruotata su questa, ma la posa di riposo del gioco varia di qualche decimo (MP40: 20,09 in
            // giu' e 0,25 a destra in tests\sh_laser4); la bocca resta quella disegnata
            if (grip_aligned_mode(g)) {
                float a = C.weapon_pitch_down * RAD;
                d = vm::qrot(q, {0, -sinf(a), cosf(a)});
            }
            if (lup != 0) {   // "su" dell'arma (nel modello -z), perpendicolare al raggio
                vm::Vec3 u = vm::qrot(q, vm::Vec3{-M.m[2][0], -M.m[2][1], -M.m[2][2]});
                u = v3sub(u, v3scale(d, dot(u, d)));
                float ul = v3len(u);
                if (ul > 1e-6f) o = v3add(o, v3scale(u, lup / ul));
            }
            laser_calib(q, o, d);
            if (start) *start = 0.02f;
            if (start) {   // diagnosi (Sten storto rispetto al laser, utente 21/12): canna come la disegna adesso il gioco
                vm::Mat4 Mc = (g_wpn_W * g_wpn_V) * weapon_to_hand();
                vm::Vec3 dc0{Mc.m[0][0], Mc.m[0][1], Mc.m[0][2]};
                vm::Vec3 dc = vm::qrot(q, v3scale(dc0, 1 / (std::max)(1e-6f, v3len(dc0))));
                float ang = axis_angle(dc, d);
                static ULONGLONG last = 0, last_ok = 0;
                static int nl = 0;
                ULONGLONG now = GetTickCount64();
                if (nl < 300 && ((ang > 1.0f && now - last > 1000) || now - last_ok > 15000)) {
                    last = now; if (ang <= 1.0f) last_ok = now; nl++;
                    vm::Vec3 cu = vm::qrot(q, {0, 1, 0}), cr = vm::qrot(q, {1, 0, 0});
                    auto as = [](float x) { return asinf((std::max)(-1.0f, (std::min)(1.0f, x))) * DEG; };
                    logf("mohaa: arma disegnata rispetto al laser: %.1f gradi (su %+.1f, lato %+.1f), firma %d, due mani %d, posa %s",
                         ang, as(dot(dc, cu)) - as(dot(d, cu)), as(dot(dc, cr)) - as(dot(d, cr)), g_weapon_sig, (int)two_hands_held(),
                         RW.frozen ? "bloccata" : "libera");
                }
            }
            if (getenv("PCVR_BARREL_LOG") && start) {   // prova: canna del laser rispetto al controller, a ogni fotogramma
                vm::Vec3 cf = vm::qrot(q, {0, 0, 1});
                vm::Vec3 cu = vm::qrot(q, {0, 1, 0}), cr = vm::qrot(q, {1, 0, 0});
                logf("mohaa: (prova) canna %.2f gradi dal controller (su %+.2f, lato %+.2f), riposo %s%s, grilletto %.2f", axis_angle(d, cf),
                     asinf((std::max)(-1.0f, (std::min)(1.0f, dot(d, cu)))) * DEG, asinf((std::max)(-1.0f, (std::min)(1.0f, dot(d, cr)))) * DEG,
                     RW.ok ? "ok" : "no", RW.frozen ? " bloccata" : "", h.trigger);
                {   // Sten: retta dei centri della canna nel modello (inizio del manicotto e bocca, tests\sh_sten9)
                    auto T = [&](float x, float y, float z) {
                        return vm::Vec3{x * M.m[0][0] + y * M.m[1][0] + z * M.m[2][0] + M.m[3][0], x * M.m[0][1] + y * M.m[1][1] + z * M.m[2][1] + M.m[3][1],
                                        x * M.m[0][2] + y * M.m[1][2] + z * M.m[2][2] + M.m[3][2]};
                    };
                    vm::Vec3 a0 = T(10.03f, -0.70f, -3.74f), a1 = T(25.22f, -0.70f, -2.98f);
                    vm::Vec3 ca = vm::qrot(q, v3sub(a1, a0));
                    ca = v3scale(ca, 1 / (std::max)(1e-6f, v3len(ca)));
                    logf("mohaa: (prova) centri della canna (Sten) rispetto al laser: su %+.2f, lato %+.2f gradi",
                         (asinf((std::max)(-1.0f, (std::min)(1.0f, dot(ca, cu)))) - asinf((std::max)(-1.0f, (std::min)(1.0f, dot(d, cu))))) * DEG,
                         (asinf((std::max)(-1.0f, (std::min)(1.0f, dot(ca, cr)))) - asinf((std::max)(-1.0f, (std::min)(1.0f, dot(d, cr))))) * DEG);
                }
                logf("mohaa: (prova) canna disegnata rispetto al laser: su %+.2f, lato %+.2f gradi (firma %d)",
                     (asinf((std::max)(-1.0f, (std::min)(1.0f, dot(d_drawn, cu)))) - asinf((std::max)(-1.0f, (std::min)(1.0f, dot(d, cu))))) * DEG,
                     (asinf((std::max)(-1.0f, (std::min)(1.0f, dot(d_drawn, cr)))) - asinf((std::max)(-1.0f, (std::min)(1.0f, dot(d, cr))))) * DEG, g_weapon_sig);
            }
            return;
        }
    }
controller_ray:
    vm::Vec3 m = vm::qrot(q, {g ? g->mx * k : 0, g ? g->my * k : 0, 0});
    o = vm::Vec3{h.p[0] + m.x, h.p[1] + m.y, h.p[2] + m.z};
    d = vm::qrot(q, {0, 0, 1});
    if (grip_aligned_mode(g)) {   // armi senza la canna misurata: stessa inclinazione
        float a = C.weapon_pitch_down * RAD;
        d = vm::qrot(q, {0, -sinf(a), cosf(a)});
    }
    if (lup != 0) o = v3add(o, v3scale(vm::qrot(q, {0, 1, 0}), lup));
    laser_calib(q, o, d);
    if (start) *start = g && g->mz > 0 ? g->mz * k : 0.2f;
    if (getenv("PCVR_BARREL_LOG") && start && g_have_wpn_W && g_frame_no - g_wpn_W_frame <= 2) {
        // prova: anche senza bocca imparata, asse del modello (canna) rispetto al laser
        vm::Mat4 M = rest_weapon(g_wpn_W * g_wpn_V) * weapon_to_hand();
        vm::Vec3 a0{M.m[0][0], M.m[0][1], M.m[0][2]};
        vm::Vec3 a = vm::qrot(q, v3scale(a0, 1 / (std::max)(1e-6f, v3len(a0))));
        vm::Vec3 cu = vm::qrot(q, {0, 1, 0}), cr = vm::qrot(q, {1, 0, 0});
        auto as = [](float x) { return asinf((std::max)(-1.0f, (std::min)(1.0f, x))) * DEG; };
        logf("mohaa: (prova) canna disegnata rispetto al laser: su %+.2f, lato %+.2f gradi (firma %d, senza bocca)",
             as(dot(a, cu)) - as(dot(d, cu)), as(dot(a, cr)) - as(dot(d, cr)), g_weapon_sig);
    }
}

// ------------------------------------------------------------------------------------------------------------
// Armi lunghe a due mani (come psxvr): fucili e mitra (modello lungo almeno 30 unita', ~60 cm; pistole e granate no).
// La mano sinistra che stringe l'impugnatura (oltre 40%) vicino alla canna COME E' DISEGNATA (da 7 a 80 cm davanti
// alla destra, entro 15 cm dalla linea della canna) prende l'arma: la direzione va dalla destra alla sinistra (come
// era al momento della presa: nessun salto), il rollio resta della destra. Con two_hands = 1 e una mano sola la canna
// scende di 50 gradi in 0,6 s. Lasciando l'impugnatura, o con le mani a meno di 5 / piu' di 95 cm, torna a una mano.
vm::Vec3 v3norm(vm::Vec3 a) { float l = v3len(a); return l > 1e-9f ? v3scale(a, 1 / l) : vm::Vec3{0, 0, 1}; }

// Taratura del rollio (l'utente: tenendo la mano come se il fucile fosse verticale, il fucile era inclinato). Si
// tiene la mano destra come se l'arma fosse diritta e si preme il tasto: l'angolo fra il "su" della mano e la
// verticale, attorno alla canna, diventa grip_roll (scritto in pcvr.ini) e da li' si aggiunge alla mano destra.
void roll_calibrate() {
    if (!g_hand_ok[1]) return;
    // sulla mitragliatrice o su un mezzo l'arma disegnata e' la postazione: la taratura misurava il suo modello e
    // cambiava grip_roll di tutte le armi (log di un utente 27/12: da 17.5 a -9.4 gradi sulla MG della prima missione)
    if (mg_mounted() || g_vehicle || g_veh_turret || g_mg_dism || tank_on() || g_sh_turret) {
        logf("mohaa: taratura del rollio: non sulla mitragliatrice o su un mezzo (si fa con l'arma in mano)");
        return;
    }
    const st::HandInfo& h = g_hand[1];
    vm::Quat q{h.q[0], h.q[1], h.q[2], h.q[3]};
    // assi dell'arma disegnata (canna e "su" del modello) se c'e', altrimenti quelli della mano: con due mani la
    // canna va verso la sinistra e non e' l'asse in avanti della mano
    vm::Vec3 bl{0, 0, 1}, ul{0, 1, 0};
    if (g_have_wpn_W && g_frame_no - g_wpn_W_frame <= 2) {
        vm::Mat4 M = rest_weapon(g_wpn_W * g_wpn_V) * weapon_to_hand();
        bl = v3norm(vm::Vec3{M.m[0][0], M.m[0][1], M.m[0][2]});
        ul = v3norm(vm::Vec3{-M.m[2][0], -M.m[2][1], -M.m[2][2]});
    }
    vm::Vec3 d = v3norm(vm::qrot(q, bl));
    if (fabsf(d.y) > 0.85f) { logf("mohaa: taratura del rollio: canna troppo in su o in giu', tienila in orizzontale"); return; }
    vm::Vec3 u = vm::qrot(q, ul);
    u = v3norm(v3sub(u, v3scale(d, dot(u, d))));
    vm::Vec3 t = v3norm(v3sub(vm::Vec3{0, 1, 0}, v3scale(d, d.y)));
    float ang = atan2f(dot(v3cross(u, t), d), dot(u, t)) * DEG;
    C.grip_roll = wrap180(C.grip_roll + ang);
    char v[32];
    sprintf(v, "%.1f", C.grip_roll);
    WritePrivateProfileStringA("mohaa", "grip_roll", v, cfg().ini_path.c_str());
    logf("mohaa: taratura del rollio: mano girata di %+.1f gradi rispetto all'arma diritta -> grip_roll = %s (scritto in pcvr.ini)",
         -ang, v);
}


struct TwoHands {
    bool held = false;
    vm::Vec3 v0;                  // direzione destra -> sinistra nello spazio della mano destra (alla presa)
    float drop = 0;               // 0..1 (50 gradi)
    float sup = 0;                // 0..1: passaggio morbido alla presa
    float q_disp[4] = {0, 0, 0, 1};   // orientamento dato all'arma nell'ultimo fotogramma
    float q_real[4] = {0, 0, 0, 1};   // orientamento vero della mano destra (con grip_roll), prima delle due mani
    ULONGLONG last = 0;
    bool long_wpn = false;
} TW;

bool two_hands_held() { return TW.held; }
bool shot_seen_since(ULONGLONG t) { return g_shot_seen_t >= t; }
bool scope_weapon() { return C.scope && C.aim_hand && g_cur_grip && g_cur_grip->sc[4] > 0; }

// ------------------------------------------------------------------------------------------------------------
// Granata lanciata col braccio (come psxvr, src\vr\vr_main.cpp grenade_from_path). Si tiene il grilletto (il gioco
// "carica" il lancio), si fa il gesto e si lascia: la velocita' e' quella del momento piu' veloce della mano negli
// ultimi 0,25 s (retta su 60 ms), per 1,5 (il braccio con un controller va piu' piano di un lancio vero), al massimo
// 15 m/s, con la sua direzione. Il gioco crea la granata in ProjectileAttack (gamex86 0x31176770): la si fa partire
// dalla mano e le si da' quella velocita'. Gravita' delle granate nel gioco misurata (tests\gr1: la velocita' in su
// scende di 20,5 unita'/s a ogni fotogramma del server da 50 ms): ~406 unita'/s^2, la vera 9,81 m/s^2 = 490 unita'/s^2:
// la velocita' si moltiplica per sqrt(406/490), cosi' la traiettoria (e il punto dove cade) e' quella di una granata
// vera, solo un po' piu' lenta. Sotto 1,2 m/s (grilletto lasciato senza lanciare)
// resta il lancio del gioco, verso dove punta la mano. [mohaa] grenade_throw = 0 lo toglie.
struct GrenadePath {
    float t[96], p[96 * 3];
    int n = 0;
    float prev_trig = 0;
    // ultimo lancio calcolato (spazio del corpo, metri e m/s)
    bool have = false;
    ULONGLONG when = 0;
    float pos[3] = {}, vel[3] = {}, speed = 0, elev = 0, sim_m = 0;
    // granata nel mondo dopo il lancio (prova: PCVR_GRENADE_LOG)
    void* proj = nullptr;
    ULONGLONG proj_t = 0;
    float proj_o[3] = {};
} GP;

bool grenade_in_hand() { return g_cur_grip && strcmp(g_cur_grip->name, "granata") == 0; }

static bool gp_fit(const float* ts, const float* ps, int i0, int i1, float v[3]) {
    int k = i1 - i0 + 1;
    if (k < 3) return false;
    float tm = 0, pm[3] = {0, 0, 0};
    for (int i = i0; i <= i1; i++) { tm += ts[i] / k; for (int c = 0; c < 3; c++) pm[c] += ps[i * 3 + c] / k; }
    float stt = 0, stp[3] = {0, 0, 0};
    for (int i = i0; i <= i1; i++) {
        float dt = ts[i] - tm;
        stt += dt * dt;
        for (int c = 0; c < 3; c++) stp[c] += dt * (ps[i * 3 + c] - pm[c]);
    }
    if (stt <= 1e-9f) return false;
    for (int c = 0; c < 3; c++) v[c] = stp[c] / stt;
    return true;
}

void grenade_release() {
    const float* ts = GP.t; const float* ps = GP.p; int n = GP.n;
    GP.have = false;
    if (n < 3) return;
    float t_end = ts[n - 1], best[3] = {0, 0, 0}, best_sp = -1;
    for (int i1 = n - 1; i1 >= 2 && t_end - ts[i1] <= 0.25f; i1--) {
        int i0 = i1;
        while (i0 > 0 && ts[i1] - ts[i0 - 1] <= 0.06f) i0--;
        if (i1 - i0 < 2) i0 = (std::max)(0, i1 - 2);
        float v[3];
        if (!gp_fit(ts, ps, i0, i1, v)) continue;
        float sp = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
        if (sp > best_sp) { best_sp = sp; memcpy(best, v, sizeof best); }
    }
    if (best_sp <= 0) return;
    const float GAIN = C.grenade_gain;
    float sp = best_sp, speed = (std::min)(15.0f, sp * GAIN);
    float hv = sqrtf(best[0] * best[0] + best[2] * best[2]);
    GP.speed = speed;
    GP.elev = atan2f(best[1], (std::max)(1e-4f, hv));
    for (int c = 0; c < 3; c++) { GP.pos[c] = ps[(n - 1) * 3 + c]; GP.vel[c] = best[c] / sp * speed; }
    float G = 9.81f, H = 1.4f, vs = speed * sinf(GP.elev), vh = speed * cosf(GP.elev);
    GP.sim_m = vh / G * (vs + sqrtf(vs * vs + 2 * G * H));
    bool ok = speed >= 0.8f && hv >= 0.05f;
    logf("mohaa: granata: mano a %.1f m/s (x%.1f = %.1f), alzo %.0f gradi, una granata vera cadrebbe a %.1f m%s", sp, GAIN, speed,
         GP.elev * DEG, GP.sim_m, ok ? "" : " - troppo piano: lancio del gioco");
    if (!ok) return;
    GP.have = true;
    GP.when = GetTickCount64();
}

void grenade_track() {
    float tr = g_hand_ok[1] ? g_hand[1].trigger : 0;
    float prev = GP.prev_trig;
    GP.prev_trig = tr;
    if (!C.grenade_throw || !g_hand_ok[1]) { GP.n = 0; return; }
    const st::HandInfo& h = g_hand[1];
    float now = (float)((double)(GetTickCount64() % 100000000ULL) / 1000.0);
    if (GP.n == 96) {
        memmove(GP.t, GP.t + 1, sizeof(float) * 95);
        memmove(GP.p, GP.p + 3, sizeof(float) * 95 * 3);
        GP.n = 95;
    }
    GP.t[GP.n] = now;
    memcpy(GP.p + GP.n * 3, h.p, sizeof(float) * 3);
    GP.n++;
    // solo gli ultimi 0,5 s
    int drop = 0;
    while (drop < GP.n - 3 && now - GP.t[drop] > 0.5f) drop++;
    if (drop) {
        memmove(GP.t, GP.t + drop, sizeof(float) * (GP.n - drop));
        memmove(GP.p, GP.p + drop * 3, sizeof(float) * (GP.n - drop) * 3);
        GP.n -= drop;
    }
    if (prev >= 0.5f && tr < 0.5f && grenade_in_hand()) grenade_release();
}

// spazio del corpo (metri) -> mondo del gioco (unita'): punto (w = 1) o vettore (w = 0)
vm::Vec3 body_to_world(const float* v, bool point) {
    float upm = cfg().vr_units_per_meter;
    float y = A.body_yaw * RAD;
    vm::Vec3 fb{cosf(y), sinf(y), 0}, rb{sinf(y), -cosf(y), 0};
    float x = v[0] * upm, yy = v[1] * upm, z = v[2] * upm;
    vm::Vec3 r{0, 0, 0};
    if (point) {
        vm::Mat4 bf = body_full(g_view);   // la telecamera del gioco e' a +o nello spazio del corpo
        x -= bf.m[3][0]; yy -= bf.m[3][1]; z -= bf.m[3][2];
        r = cam_pos(g_view);
    }
    return vm::Vec3{r.x + x * rb.x + z * fb.x, r.y + x * rb.y + z * fb.y, r.z + yy};
}

// ------------------------------------------------------------------------------------------------------------
// Mitragliatrici fisse (come in mohu): vicino a una TurretGun libera compaiono due cubi gialli in fil di ferro sulle
// maniglie; stringendo le due impugnature con le mani nei cubi si sale ("usa"), lasciandole entrambe si scende.
// Da saliti la canna la girano le mani. Il gioco fa girare la telecamera attorno al perno insieme all'arma (misurato,
// tests\mg2: 41,8 unita' dietro il perno a 94 e a 65 gradi), quindi arma e maniglie restano ferme rispetto alla
// telecamera: la direzione e' quella delle mani viste dalla telecamera (rispetto a quando si e' presa l'arma), cosi'
// le mani restano sulle maniglie. Con il perno come centro invece la canna scapperebbe (la telecamera ci gira attorno).
// gamex86.dll: globals di GetGameAPI a +0x215718 (gentities +0x90, dimensione +0x94 = 0x364, quante +0x98), Entity* a
// gentity+0x308 (il giocatore e' la 0); TurretGun: tabella virtuale +0x1A93C8, origine +0x14, angoli +0x20, limiti in
// alto/in basso +0x6AC/+0x6B0, imbardata centrale +0x6B4, massimo scarto +0x6B8, chi la usa +0x3F0 (proprietario
// dell'arma; +0x70C e +0x6E8 sono altre entita' create alla salita, tests\mg9 / mg10).
// Spearhead: TurretGun coi campi di AA spostati. Dai costruttori (AA 0x3116F180, SH 0x31199C20: stessi valori -56,
// -45, 45, 64 scritti) e da setPlayerUsable (AA 0x31170E60 +0x671, SH 0x3119D000 +0x705): fino a +0x688 +0x94; poi
// Spearhead ha due campi in piu' (+0x720 = -80, +0x724 = 180): voluta +0x68C/+0x690 e ultima vista +0x698/+0x69C a
// +0x9C; poi un altro in piu' (+0x744): da +0x6A8 (limiti +0x6AC..+0x6B8) a +0xA0. tests\sh_mg1 (limiti letti con +0x94:
// 0..180 e +-(-20), cubi 1,2 m sotto), sh_mg2 (campi: limiti -20..20, centro 90, +-70). Proprietario dell'arma +0x418
// (AA +0x3F0, il giocatore ci compare salendo), tabella virtuale RVA 0x1D8B48, globals RVA 0x250370
inline int TG(int aa) { return !eng::is_spearhead() ? aa : aa < 0x68C ? aa + 0x94 : aa < 0x6A8 ? aa + 0x9C : aa + 0xA0; }
inline int WOWNER() { return eng::is_spearhead() ? 0x418 : 0x3F0; }
bool g_vehicle = false;   // (dichiarata anche sopra) su un'arma di un veicolo (camion della prima missione): la vista la comanda il gioco
struct MGState {
    const BYTE* obj = nullptr;    // TurretGun vicina libera, o quella su cui siamo
    bool veh = false;             // e' la mitragliatrice di un mezzo (VehicleTurretGun: jeep di m1l3a)
    float veh_yaw = 0;            // imbardata del mezzo (entita' in +0x7AC della VehicleTurretGun, angoli +0x20)
    vm::Vec3 veh_org{};           // origine del mezzo (+0x14)
    float veh_ang[3] = {};        // angoli del mezzo (+0x20: beccheggio, imbardata, rollio)
    float wr_p = 0, wr_y = 0;     // ultimi valori scritti in +0x68C/+0x690
    bool have_veh_yaw = false;
    float tur_yaw = 0;            // .30 della jeep: imbardata vera dell'arma nel mondo (angoli +0x20)
    vm::Vec3 tilt_d{};
    vm::Vec3 tilt_w{};
    vm::Vec3 tilt_x{};   // parte dell'inclinazione che sposta il mondo (perno ruotato attorno alla base, non alla testa)
    float tilt_fp = 0, tilt_fr = 0;
    float cam_dz = 72.8f;         // ... telecamera sopra la base dell'arma, in verticale nel mondo (filtrata)  // ... beccheggio e rollio della jeep filtrati (anello e cubi)            // ... lo stesso spostamento nel mondo (unita')
    float veh_yaw_f = 0;          // .30 della jeep: imbardata della jeep filtrata come quella del corpo (mg_update)
    bool cine = false;            // .30 della jeep: scena con un'altra telecamera (telecamera lontana dalla base dell'arma)            // .30 della jeep (Spearhead): spostamento del perno per l'inclinazione della jeep (corpo, metri)
    vm::Vec3 corr_w{};            // spostamento del modello della .30 nel mondo (unita')
    float ring = 0;               // .30 della jeep: angolo del perno attorno a te (corpo, gradi, + destra) = visore
    vm::Vec3 anchor0{};           // .30 della jeep: perno nel corpo con ring = 0 (metri)
    float ring_piv = 0;           // ring usato per MG.piv in questo fotogramma (mg_find)
    float hc_x = 0, hc_z = 0;     // .30 della jeep: centro dell'anello = testa in orizzontale (corpo, metri, filtrato)
    float hc_px = 0, hc_pz = 0;   // quello usato per MG.piv in questo fotogramma
    vm::Vec3 muzzle_w{}, muzzle_dir{1, 0, 0};   // bocca e asse della canna disegnata (mondo)
    int muzzle_frame = -100;
    bool nearby = false;          // cubi visibili
    bool mounted = false;
    vm::Vec3 piv{}, f{}, r{}, u{};   // perno (mondo) e assi dell'arma (mondo)
    float yaw = 0, pitch = 0, yaw_c = 0, yaw_max = 180, p_up = -45, p_dn = 45;
    vm::Vec3 zone[2]{}, bx[3]{};  // centri dei cubi (corpo, metri: 0 sinistra, 1 destra) e assi del cubo (corpo)
    bool in_zone[2] = {};
    bool both_prev = false;       // mani nei cubi con le impugnature strette (fotogramma prima)
    int phase = 0, frames = 0;    // 1 guarda l'arma, 2 "usa" premuto, 3 attesa della salita, 4/5 discesa
    bool grabbed = false;         // da saliti le mani hanno tenuto l'arma (solo allora lasciandola si scende)
    ULONGLONG open_since = 0;     // mani aperte da (discesa)
    int cal_mask = -1;            // mani che tengono l'arma all'ultima taratura
    vm::Vec3 loc{};               // mani nello spazio dell'arma (direzione dal perno), alla taratura
    float sm_th = 0, sm_al = 0;   // direzione filtrata (corpo, gradi)
    vm::Vec3 piv_anchor{};        // perno nello spazio del corpo (metri), fermo da saliti
    float tgt_yaw = 0, tgt_pitch = 0;
    bool have_tgt = false;
    float look_yaw = 0, look_pitch = 0;
    bool look = false;
    const BYTE* player = nullptr;
    vm::Vec3 off{};               // spostamento del corpo da saliti (unita', spazio del corpo)
    int mount_frames = 0;
    vm::Vec3 grab_mid{};          // mani (corpo, metri) quando si e' presa l'arma
    vm::Vec3 grab_piv{};          // perno (corpo, metri) quando si e' presa l'arma
    float grab_yaw = 0, grab_pitch = 0;   // angoli dell'arma quando la si e' presa
    // prima della salita (qualunque modo: maniglie o impugnatura destra = "usa" del gioco): perno nel corpo e angoli
    // dell'arma degli ultimi fotogrammi da scesi; alla salita si usa quello di 10 fotogrammi prima
    struct Pre { const BYTE* obj; int frame; vm::Vec3 piv; float yaw, pitch; } pre[16] = {};
    int pre_n = 0;
    bool have_pre = false;
    // limiti dell'arma allargati (in memoria) per non farla scattare alla salita: si stringono man mano che le mani la
    // riportano nei limiti del gioco, e si rimettono scendendo
    const BYTE* lim_obj = nullptr;
    float lim_up = 0, lim_dn = 0, lim_ymax = 0;   // originali
    float want_yaw = 0, want_pitch = 0;           // direzione voluta dalle mani (prima dei limiti)
    bool anchor_live = false;
    // modello dell'arma come lo disegna il mondo (da scesi, origine sul perno) e correzione del modello in prima persona
    const void* wbox_obj = nullptr;
    float wbox_lo[3] = {}, wbox_hi[3] = {};
    int wbox_verts = 0;
    bool corr_ok = false, corr_bad = false;
    vm::Vec3 corr{0, 0, 0};
    float line_off = 0;                           // direzione della linea fra le mani rispetto all'arma (alla presa)
    bool have_line = false;
    vm::Vec3 x0{0, 0, 0};                         // punto del modello in prima persona che corrisponde al perno
    int use_try = 0;
    vm::Vec3 zone_w[2];                           // maniglie nel mondo                              // tentativi di "usa" con viste diverse                     // perno fermo nel corpo: spostamento calcolato a ogni vista
    bool have_grab = false;
} MG;

// spostamento del corpo da saliti, calcolato con la vista del fotogramma che si disegna: alla salita la telecamera del
// gioco scende e gira attorno al perno in pochi fotogrammi, e con lo spostamento del fotogramma prima il mondo
// saltava per 80 ms (tests\mgr6)
void mg_body_offset(vm::Mat4& b, const vm::Mat4& view) {
    if (MG.anchor_live) {
        float upm = cfg().vr_units_per_meter;
        float y = A.body_yaw * RAD;
        vm::Vec3 fb{cosf(y), sinf(y), 0}, rb{sinf(y), -cosf(y), 0};
        vm::Vec3 d = v3sub(MG.piv, cam_pos(view));
        b.m[3][0] = MG.piv_anchor.x * upm - dot(d, rb);
        b.m[3][1] = MG.piv_anchor.y * upm - d.z;
        b.m[3][2] = MG.piv_anchor.z * upm - dot(d, fb);
        return;
    }
    b.m[3][0] = MG.off.x; b.m[3][1] = MG.off.y; b.m[3][2] = MG.off.z;
}

bool mg_mounted() { return C.mg_hands && MG.mounted; }
bool mg_cine() { return (mg_mounted() && MG.veh && MG.cine) || g_vt_cine; }

bool model_bbox(float lo[3], float hi[3]) {   // estensione del modello del draw in corso, nelle sue coordinate
    if (!pcvr::gl_last_positions) return false;
    const float (*xyz)[3] = nullptr;
    int n = pcvr::gl_last_positions(&xyz);
    if (n < 16 || !xyz) return false;
    for (int k = 0; k < 3; k++) { lo[k] = 1e9f; hi[k] = -1e9f; }
    for (int i = 0; i < n; i++)
        for (int k = 0; k < 3; k++) {
            if (!std::isfinite(xyz[i][k])) return false;
            lo[k] = (std::min)(lo[k], xyz[i][k]); hi[k] = (std::max)(hi[k], xyz[i][k]);
        }
    return true;
}

// mitragliatrice fissa: da scesi il mondo disegna l'arma con l'origine sul perno; da saliti il gioco la disegna come
// arma in prima persona (altro modello, origine sulla telecamera del gioco) e la stessa arma finiva ~11 unita' piu'
// indietro lungo la canna e 1 piu' in basso (tests\mgx10: 758 vertici x -57.5..9.4 dal perno, 588 vertici
// -68.5..-1.5): con la testa che non sta dove il gioco mette la telecamera si vedeva staccata dal treppiede. Si
// impara l'estensione del modello del mondo (draw con origine sul perno e asse x lungo la canna) e da saliti si sposta
// il modello in prima persona perche' coincida.
void mg_learn_world_model(const DrawInfo& d) {
    if (!C.mg_hands || !MG.obj || !MG.nearby || MG.mounted || !g_have_view || d.verts < 100 || !d.dev) return;
    if (MG.wbox_obj != MG.obj) { MG.wbox_obj = MG.obj; MG.wbox_verts = 0; }
    if (d.verts <= MG.wbox_verts) return;
    D3DMATRIX w;
    d.dev->GetTransform(D3DTS_WORLD, &w);
    vm::Mat4 M = vm::Mat4::from(&w._11) * vm::Mat4::from(&g_draw_view._11) * rigid_inverse(g_view);
    vm::Vec3 o{M.m[3][0] - MG.piv.x, M.m[3][1] - MG.piv.y, M.m[3][2] - MG.piv.z};
    vm::Vec3 ax{M.m[0][0], M.m[0][1], M.m[0][2]};
    float l = v3len(ax);
    if (v3len(o) > 3 || l < 0.5f || dot(ax, MG.f) / l < 0.98f) return;
    float lo[3], hi[3];
    if (!model_bbox(lo, hi)) return;
    for (int k = 0; k < 3; k++) { MG.wbox_lo[k] = lo[k]; MG.wbox_hi[k] = hi[k]; }
    MG.wbox_verts = d.verts;
    logf("mohaa: mitragliatrice: modello del mondo (%d vertici): x %.1f..%.1f, y %.1f..%.1f, z %.1f..%.1f dal perno",
         d.verts, lo[0], hi[0], lo[1], hi[1], lo[2], hi[2]);
}

// prova (PCVR_ENT_DUMP="x y z"): draw del mondo con l'origine entro 3 unita' da quel punto: vertici del modello (sue
// coordinate) in ent_dump.txt accanto al log, una volta per numero di vertici, con assi e origine nel mondo
void ent_dump_probe(const DrawInfo& d) {
    static const char* env = getenv("PCVR_ENT_DUMP");
    if (!env || !d.dev || !g_have_view || d.verts < 8 || !pcvr::gl_last_positions) return;
    static float P[3] = {0, 0, 0};
    static bool parsed = sscanf_s(env, "%f %f %f", &P[0], &P[1], &P[2]) == 3;
    if (!parsed) return;
    D3DMATRIX w;
    d.dev->GetTransform(D3DTS_WORLD, &w);
    vm::Mat4 M = vm::Mat4::from(&w._11) * vm::Mat4::from(&g_draw_view._11) * rigid_inverse(g_view);
    float dx = M.m[3][0] - P[0], dy = M.m[3][1] - P[1], dz = M.m[3][2] - P[2];
    if (dx * dx + dy * dy + dz * dz > 9) return;
    static std::vector<unsigned> done;
    if (std::find(done.begin(), done.end(), d.verts) != done.end() || done.size() > 20) return;
    done.push_back(d.verts);
    const float (*xyz)[3] = nullptr;
    int nv = pcvr::gl_last_positions(&xyz);
    if (nv <= 0 || !xyz) return;
    const std::string& ini = cfg().ini_path;
    std::string path = ini.substr(0, ini.find_last_of("\\/") + 1) + "ent_dump.txt";
    FILE* f = nullptr;
    if (fopen_s(&f, path.c_str(), "ab") || !f) return;
    fprintf(f, "draw %u vertici (letti %d), origine %.2f %.2f %.2f, x %.3f %.3f %.3f, y %.3f %.3f %.3f, z %.3f %.3f %.3f\n", d.verts, nv,
            M.m[3][0], M.m[3][1], M.m[3][2], M.m[0][0], M.m[0][1], M.m[0][2], M.m[1][0], M.m[1][1], M.m[1][2], M.m[2][0], M.m[2][1], M.m[2][2]);
    for (int i = 0; i < nv; i++) fprintf(f, "%.2f %.2f %.2f\n", xyz[i][0], xyz[i][1], xyz[i][2]);
    fclose(f);
    logf("mohaa: (prova) modello vicino a %.0f %.0f %.0f: draw da %u vertici salvato in ent_dump.txt", P[0], P[1], P[2], d.verts);
}

void mg_fix_view_model(const DrawInfo& d) {
    if (mg_mounted() && MG.veh && d.dev && g_have_view && d.verts >= 100 && getenv("PCVR_VT_LOG")) {
        // (prova) dove il gioco disegna la .30 della jeep, nello spazio del corpo (metri) e rispetto alla telecamera
        static int n = 0;
        float lo[3], hi[3];
        if (n++ % 90 == 0 && model_bbox(lo, hi)) {
            D3DMATRIX w, v;
            d.dev->GetTransform(D3DTS_WORLD, &w);
            d.dev->GetTransform(D3DTS_VIEW, &v);
            vm::Mat4 M = vm::Mat4::from(&w._11) * vm::Mat4::from(&v._11) * rigid_inverse(g_view);
            vm::Vec3 bl{1e9f, 1e9f, 1e9f}, bh{-1e9f, -1e9f, -1e9f};
            for (int k = 0; k < 8; k++) {
                vm::Vec3 p{(k & 1) ? hi[0] : lo[0], (k & 2) ? hi[1] : lo[1], (k & 4) ? hi[2] : lo[2]};
                vm::Vec3 wp{p.x * M.m[0][0] + p.y * M.m[1][0] + p.z * M.m[2][0] + M.m[3][0],
                            p.x * M.m[0][1] + p.y * M.m[1][1] + p.z * M.m[2][1] + M.m[3][1],
                            p.x * M.m[0][2] + p.y * M.m[1][2] + p.z * M.m[2][2] + M.m[3][2]};
                vm::Vec3 b = world_to_body(wp);
                bl = vm::Vec3{(std::min)(bl.x, b.x), (std::min)(bl.y, b.y), (std::min)(bl.z, b.z)};
                bh = vm::Vec3{(std::max)(bh.x, b.x), (std::max)(bh.y, b.y), (std::max)(bh.z, b.z)};
            }
            vm::Vec3 cb = world_to_body(cam_pos(g_view));
            vm::Vec3 ob = world_to_body(vm::Vec3{M.m[3][0], M.m[3][1], M.m[3][2]});
            logf("mohaa: (vt) modello %d vertici, x %.1f..%.1f y %.1f..%.1f z %.1f..%.1f; nel corpo x %.2f..%.2f y %.2f..%.2f "
                 "z %.2f..%.2f, origine %.2f %.2f %.2f, telecamera %.2f %.2f %.2f, perno %.2f %.2f %.2f",
                 d.verts, lo[0], hi[0], lo[1], hi[1], lo[2], hi[2], bl.x, bh.x, bl.y, bh.y, bl.z, bh.z, ob.x, ob.y, ob.z,
                 cb.x, cb.y, cb.z, world_to_body(MG.piv).x, world_to_body(MG.piv).y, world_to_body(MG.piv).z);
        }
    }
    if (!mg_mounted() || !d.dev || !g_have_view) return;
    if (!MG.veh && (MG.corr_bad || !MG.wbox_verts || MG.wbox_obj != MG.obj)) return;
    D3DMATRIX w, v;
    d.dev->GetTransform(D3DTS_WORLD, &w);
    // trasformazione gia' corretta da noi (draw successivo con la stessa matrice): non la si corregge due volte
    static D3DMATRIX last_set;
    static int last_frame = -1;
    if (last_frame == g_frame_no && memcmp(&w, &last_set, sizeof(w)) == 0) return;
    // a ogni fotogramma (appena saliti la telecamera del gioco scende e gira attorno al perno: misurata una volta
    // sola la correzione era sbagliata di 8-10 unita', tests\mgx12)
    float lo[3], hi[3];
    if (MG.veh && d.verts >= 100 && model_bbox(lo, hi) && hi[0] - lo[0] > 40) {
        // .30 della jeep: il gioco la disegna con l'origine nella telecamera e il retro (le maniglie) 38 cm dietro gli
        // occhi (tests\vt5). Si sposta il modello (nelle sue coordinate) perche' il retro cada fra i cubi delle maniglie,
        // che stanno dietro il perno virtuale (mg_find): gira con le mani attorno al perno come la MG42
        d.dev->GetTransform(D3DTS_VIEW, &v);
        vm::Mat4 M = vm::Mat4::from(&w._11) * vm::Mat4::from(&v._11) * rigid_inverse(g_view);
        // maniglie: in fondo al modello, all'altezza della canna. La .30 di Spearhead (firma 724, t2l2) ha anche il palo
        // del supporto, 70 unita' sotto l'arma: a meta' altezza del modello l'arma finiva 85 cm sopra le mani
        // (tests\sh_jeep3). Altezza: 7,2 unita' sotto la cima (in AA e' il centro, z -15,3..-1,0)
        vm::Vec3 gm{lo[0] + 4.0f, (lo[1] + hi[1]) * 0.5f, hi[2] - 7.15f};
        vm::Vec3 gw{gm.x * M.m[0][0] + gm.y * M.m[1][0] + gm.z * M.m[2][0] + M.m[3][0],
                    gm.x * M.m[0][1] + gm.y * M.m[1][1] + gm.z * M.m[2][1] + M.m[3][1],
                    gm.x * M.m[0][2] + gm.y * M.m[1][2] + gm.z * M.m[2][2] + M.m[3][2]};
        vm::Vec3 dw = v3sub(v3scale(v3add(MG.zone_w[0], MG.zone_w[1]), 0.5f), gw);
        // spostamento nel MONDO, uguale per tutti i draw dell'arma: nelle coordinate del modello la fiammata (altro
        // modello, altro sistema) finiva fuori posto ("i colpi partono da dietro di me", prova dell'utente 12/12)
        MG.corr_w = dw;
        // bocca della canna (imparata dal modello della .30, firma 712: 45.0 -0.2 -8.9) per il laser
        // (Spearhead: firma 724, 76.3 -0.0 -9.6)
        vm::Vec3 pm = eng::is_spearhead() ? vm::Vec3{76.3f, 0.0f, -9.6f} : vm::Vec3{45.0f, -0.2f, -8.9f};
        MG.muzzle_w = v3add(dw, vm::Vec3{pm.x * M.m[0][0] + pm.y * M.m[1][0] + pm.z * M.m[2][0] + M.m[3][0],
                                         pm.x * M.m[0][1] + pm.y * M.m[1][1] + pm.z * M.m[2][1] + M.m[3][1],
                                         pm.x * M.m[0][2] + pm.y * M.m[1][2] + pm.z * M.m[2][2] + M.m[3][2]});
        vm::Vec3 ax{M.m[0][0], M.m[0][1], M.m[0][2]};
        float al = v3len(ax);
        if (al > 1e-6f) MG.muzzle_dir = v3scale(ax, 1.0f / al);
        MG.muzzle_frame = g_frame_no;
        if (!MG.corr_ok)
            logf("mohaa: mitragliatrice del mezzo: modello (%d vertici) spostato di %.1f %.1f %.1f unita' (mondo) sulle maniglie",
                 d.verts, dw.x, dw.y, dw.z);
        MG.corr_ok = true;
    } else if (!MG.veh && d.verts >= 100 && model_bbox(lo, hi)) {
        d.dev->GetTransform(D3DTS_VIEW, &v);
        vm::Mat4 M = vm::Mat4::from(&w._11) * vm::Mat4::from(&v._11) * rigid_inverse(g_view);
        vm::Vec3 dp{MG.piv.x - M.m[3][0], MG.piv.y - M.m[3][1], MG.piv.z - M.m[3][2]};
        float pl[3];   // perno nelle coordinate del modello
        for (int k = 0; k < 3; k++) {
            vm::Vec3 r{M.m[k][0], M.m[k][1], M.m[k][2]};
            pl[k] = dot(dp, r) / (std::max)(1e-6f, dot(r, r));
        }
        float c[3];
        bool same = true;
        for (int k = 0; k < 3; k++) {
            float sw = MG.wbox_hi[k] - MG.wbox_lo[k], sm = hi[k] - lo[k];
            if (fabsf(sw - sm) > (std::max)(2.0f, 0.05f * sw)) same = false;
            c[k] = (MG.wbox_lo[k] + MG.wbox_hi[k]) * 0.5f - ((lo[k] + hi[k]) * 0.5f - pl[k]);
        }
        if (!same || v3len(vm::Vec3{c[0], c[1], c[2]}) > 40) {
            // appena saliti si disegna ancora l'arma in mano (il Garand, tests\mgx11): si riprova per un po'
            if (MG.mount_frames < 120 || MG.corr_ok) return;
            logf("mohaa: mitragliatrice: modello in prima persona (%d vertici, x %.1f..%.1f) diverso da quello del mondo: "
                 "lo lascio dov'e'", d.verts, lo[0], hi[0]);
            MG.corr_bad = true;
            return;
        }
        MG.corr = vm::Vec3{c[0], c[1], c[2]};
        for (int k = 0; k < 3; k++) (&MG.x0.x)[k] = (lo[k] + hi[k]) * 0.5f - (MG.wbox_lo[k] + MG.wbox_hi[k]) * 0.5f;
        static int n_clog = 0;
        if (!MG.corr_ok || (getenv("PCVR_MG_LOG") && ++n_clog % 60 == 0))
            logf("mohaa: mitragliatrice: il gioco disegna l'arma spostata di %.1f %.1f %.1f unita' (modello in prima persona, "
             "%d vertici): la rimetto sul perno", -c[0], -c[1], -c[2], d.verts);
        MG.corr_ok = true;
    }
    if (!MG.corr_ok) return;
    vm::Mat4 W = vm::translation(MG.corr) * vm::Mat4::from(&w._11);
    if (MG.veh) {
        // traslazione nel mondo: W' = W * V * inv(vista) * T(dw) * vista * inv(V)
        d.dev->GetTransform(D3DTS_VIEW, &v);
        vm::Mat4 V = vm::Mat4::from(&v._11);
        W = vm::Mat4::from(&w._11) * (V * rigid_inverse(g_view) * vm::translation(MG.corr_w) * g_view * rigid_inverse(V));
    }
    // il gioco gira l'arma 20 volte al secondo e con il ritardo della vista: girando a 40 gradi/s restava indietro di
    // 5-8 gradi e le maniglie si staccavano dalle mani (tests\mgy7). Si disegna dove la vogliono le mani: rotazione
    // attorno al perno dagli angoli dell'arma del gioco alla mira (che e' gia' dentro i limiti); il gioco ci arriva
    // ~70 ms dopo
    // (.30 della jeep: niente rotazione verso la mira; il modello resta lungo la vista del gioco, dove vanno i colpi)
    if (MG.have_tgt && MG.mount_frames > 0 && !MG.veh) {
        auto basis = [](float pitch, float yaw, vm::Vec3 ax[3]) {
            float sp = sinf(pitch * RAD), cp = cosf(pitch * RAD), sy = sinf(yaw * RAD), cy = cosf(yaw * RAD);
            ax[0] = vm::Vec3{cp * cy, cp * sy, -sp};
            ax[1] = vm::Vec3{sy, -cy, 0};
            ax[2] = vm::Vec3{sp * cy, sp * sy, cp};
        };
        vm::Vec3 a[3], b[3];
        basis(MG.pitch, MG.yaw, a);
        basis(MG.tgt_pitch, MG.tgt_yaw, b);
        vm::Mat4 R = vm::Mat4::identity();
        for (int i = 0; i < 3; i++)
            for (int j = 0; j < 3; j++)
                R.m[i][j] = (&a[0].x)[i] * (&b[0].x)[j] + (&a[1].x)[i] * (&b[1].x)[j] + (&a[2].x)[i] * (&b[2].x)[j];
        vm::Vec3 pr{MG.piv.x * R.m[0][0] + MG.piv.y * R.m[1][0] + MG.piv.z * R.m[2][0],
                    MG.piv.x * R.m[0][1] + MG.piv.y * R.m[1][1] + MG.piv.z * R.m[2][1],
                    MG.piv.x * R.m[0][2] + MG.piv.y * R.m[1][2] + MG.piv.z * R.m[2][2]};
        R.m[3][0] = MG.piv.x - pr.x; R.m[3][1] = MG.piv.y - pr.y; R.m[3][2] = MG.piv.z - pr.z;
        d.dev->GetTransform(D3DTS_VIEW, &v);
        vm::Mat4 V = vm::Mat4::from(&v._11);
        W = W * (V * rigid_inverse(g_view) * R * g_view * rigid_inverse(V));
    }
    d.dev->SetTransform(D3DTS_WORLD, (const D3DMATRIX*)W.m);
    memcpy(&last_set, W.m, sizeof(last_set));
    last_frame = g_frame_no;
    // (prova) maniglie come sono disegnate davvero, rispetto alle mani
    static int n_dl = 0;
    if (getenv("PCVR_MG_LOG") && d.verts >= 100 && n_dl++ % 10 == 0) {
        d.dev->GetTransform(D3DTS_VIEW, &v);
        vm::Mat4 M = W * vm::Mat4::from(&v._11) * rigid_inverse(g_view);
        auto xf = [&](const vm::Vec3& p) {
            return vm::Vec3{p.x * M.m[0][0] + p.y * M.m[1][0] + p.z * M.m[2][0] + M.m[3][0],
                            p.x * M.m[0][1] + p.y * M.m[1][1] + p.z * M.m[2][1] + M.m[3][1],
                            p.x * M.m[0][2] + p.y * M.m[1][2] + p.z * M.m[2][2] + M.m[3][2]};
        };
        float upm = cfg().vr_units_per_meter;
        const float* z = C.mg_zone;
        float dd[2];
        for (int i = 0; i < 2; i++) {
            float sgn = i == 0 ? -1.0f : 1.0f;   // asse y del modello = sinistra
            vm::Vec3 hl{MG.x0.x - z[0] * upm, MG.x0.y - sgn * z[1] * upm, MG.x0.z + z[2] * upm};
            vm::Vec3 hb = world_to_body(xf(hl));
            dd[i] = v3len(v3sub(hb, vm::Vec3{g_hand[i].p[0], g_hand[i].p[1], g_hand[i].p[2]})) * 100;
        }
        logf("mohaa: (mg) maniglie come disegnate dalle mani: sinistra %.1f cm, destra %.1f cm", dd[0], dd[1]);
    }
}

// .30 della jeep: i traccianti sono disegni del mondo (segmenti di 300-600 unita' che volano avanti di 70-140 unita' a
// fotogramma, vt15 draw 398) che partono dall'arma vera del gioco, sotto la telecamera; l'arma la disegniamo spostata
// davanti all'utente (maniglie nelle mani): "i colpi partono da dietro di me". Un segmento (pochi vertici, allineato con
// la canna, mentre si spara) si sposta di quanto e' spostata la bocca rispetto alla telecamera (di lato e in alto:
// media imparata dai segmenti che partono vicino, ~2 e -5 unita'). Al primo fotogramma la coda di un tracciante e' in
// un punto qualsiasi fra 35 unita' dietro la telecamera e 100 avanti (tests\vt17): spostata, restava fra la canna e
// la faccia ("ogni tanto qualche tracciante parte ancora da dietro", prova dell'utente 12/12). Quello che starebbe
// dietro la bocca disegnata si schiaccia sulla bocca (scala lungo la canna, la testa del segmento resta dov'e'); un
// segmento tutto dietro la bocca non si vede.
ULONGLONG g_fire_ms = 0;   // ultima volta con un grilletto premuto
void mg_fix_tracer(const DrawInfo& d) {
    if (!mg_mounted() || !MG.veh || !d.dev || !g_have_view || !pcvr::gl_last_positions) return;
    if (d.verts < 4 || d.verts > 96 || g_frame_no - MG.muzzle_frame > 2 || GetTickCount64() - g_fire_ms > 3000) return;
    const float (*xyz)[3] = nullptr;
    int n = pcvr::gl_last_positions(&xyz);
    if (n < 4 || n > 96 || !xyz) return;
    D3DMATRIX w, v;
    d.dev->GetTransform(D3DTS_WORLD, &w);
    d.dev->GetTransform(D3DTS_VIEW, &v);
    vm::Mat4 Vd = vm::Mat4::from(&v._11);
    vm::Mat4 M = vm::Mat4::from(&w._11) * Vd * rigid_inverse(g_view);
    vm::Vec3 c = cam_pos(g_view);
    vm::Vec3 F = MG.f, R = MG.r, U = MG.u;
    vm::Vec3 near_p{}, far_p{};
    float dn = 1e9f, df = -1;
    static std::vector<vm::Vec3> P;
    P.resize(n);
    for (int i = 0; i < n; i++) {
        const float* q = xyz[i];
        if (!std::isfinite(q[0]) || !std::isfinite(q[1]) || !std::isfinite(q[2])) return;
        vm::Vec3 pw{q[0] * M.m[0][0] + q[1] * M.m[1][0] + q[2] * M.m[2][0] + M.m[3][0],
                    q[0] * M.m[0][1] + q[1] * M.m[1][1] + q[2] * M.m[2][1] + M.m[3][1],
                    q[0] * M.m[0][2] + q[1] * M.m[1][2] + q[2] * M.m[2][2] + M.m[3][2]};
        P[i] = pw;
        float dd = v3len(v3sub(pw, c));
        if (dd < dn) { dn = dd; near_p = pw; }
        if (dd > df) { df = dd; far_p = pw; }
    }
    float ext = v3len(v3sub(far_p, near_p));
    if (ext < 150) return;
    // allineato con la canna: tutti i vertici vicini alla retta dal piu' vicino lungo la direzione dell'arma
    if (dot(v3sub(far_p, near_p), F) < 0.9f * ext) return;
    for (int i = 0; i < n; i++) {
        vm::Vec3 r = v3sub(P[i], near_p);
        vm::Vec3 perp = v3sub(r, v3scale(F, dot(r, F)));
        if (v3len(perp) > 20 + 0.05f * dot(r, F)) return;
    }
    // di lato e in alto: da dove partono (vicino alla telecamera), media
    static float sr = 0, su = 0;
    static int ns = 0;
    vm::Vec3 sd = v3sub(near_p, c);
    if (dn < 150 && fabsf(dot(sd, R)) < 30 && fabsf(dot(sd, U)) < 30) {
        if (ns < 50) ns++;
        sr += (dot(sd, R) - sr) / ns; su += (dot(sd, U) - su) / ns;
        if (ns == 1) logf("mohaa: mitragliatrice del mezzo: i traccianti partono %.1f a destra e %.1f in alto rispetto alla "
                          "telecamera: li sposto sulla bocca disegnata", sr, su);
    }
    vm::Vec3 S = v3add(c, v3add(v3scale(R, sr), v3scale(U, su)));
    vm::Vec3 T = v3sub(MG.muzzle_w, S);
    // lungo la canna dalla bocca disegnata, dopo lo spostamento
    vm::Vec3 m = MG.muzzle_w;
    float tmin = 1e9f, tmax = -1e9f;
    for (int i = 0; i < n; i++) {
        float t = dot(v3sub(v3add(P[i], T), m), F);
        tmin = (std::min)(tmin, t); tmax = (std::max)(tmax, t);
    }
    // trasformazione nel mondo del gioco (vettori riga): p -> p + T, poi lungo F t -> (t - tmin) * s con s = tmax/(tmax-tmin)
    vm::Mat4 X = vm::Mat4::identity();
    const char* what = "spostato";
    if (tmax <= 2) {
        for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) X.m[i][j] = 0;
        X.m[3][0] = m.x; X.m[3][1] = m.y; X.m[3][2] = m.z;
        what = "tutto dietro la bocca: nascosto";
    } else {
        float s = 1, k = 0;
        if (tmin < 0) { s = tmax / (tmax - tmin); k = -(s - 1) * dot(m, F) - s * tmin; what = "spostato e accorciato"; }
        const float f[3] = {F.x, F.y, F.z}, t3[3] = {T.x, T.y, T.z};
        for (int i = 0; i < 3; i++)
            for (int j = 0; j < 3; j++) X.m[i][j] = (i == j ? 1.0f : 0.0f) + (s - 1) * f[i] * f[j];
        for (int j = 0; j < 3; j++) {
            float tl = 0;
            for (int i = 0; i < 3; i++) tl += t3[i] * X.m[i][j];
            X.m[3][j] = tl + k * f[j];
        }
    }
    vm::Mat4 Wn = vm::Mat4::from(&w._11) * (Vd * rigid_inverse(g_view) * X * g_view * rigid_inverse(Vd));
    d.dev->SetTransform(D3DTS_WORLD, (const D3DMATRIX*)Wn.m);
    static int nl = 0;
    if (getenv("PCVR_VT_LOG") && nl++ % 10 == 0)
        logf("mohaa: (vt) tracciante %d vertici, lungo %.0f, coda a %.0f avanti alla telecamera: %s (dalla bocca %.0f..%.0f)",
             n, ext, dot(sd, F), what, tmin, tmax);
}

bool mg_near_any() { return C.mg_hands && (MG.nearby || MG.mounted || MG.phase); }
// .30 della jeep girata con la levetta sinistra (opzione): la levetta non muove il soldato
bool mg_veh_stick() { return C.mg_jeep_stick && mg_mounted() && MG.veh; }

vm::Vec3 world_to_body(const vm::Vec3& w) {   // mondo del gioco (unita') -> spazio del corpo (metri)
    float upm = cfg().vr_units_per_meter;
    float y = A.body_yaw * RAD;
    vm::Vec3 fb{cosf(y), sinf(y), 0}, rb{sinf(y), -cosf(y), 0};
    vm::Vec3 d = v3sub(w, cam_pos(g_view));
    vm::Mat4 bf = body_full(g_view);
    return vm::Vec3{(dot(d, rb) + bf.m[3][0]) / upm, (d.z + bf.m[3][1]) / upm, (dot(d, fb) + bf.m[3][2]) / upm};
}
vm::Vec3 world_dir_to_body(const vm::Vec3& v) {
    float y = A.body_yaw * RAD;
    vm::Vec3 fb{cosf(y), sinf(y), 0}, rb{sinf(y), -cosf(y), 0};
    return vm::Vec3{dot(v, rb), v.z, dot(v, fb)};
}

void mg_find() {
    MG.obj = nullptr;
    MG.mounted = false;
    MG.veh = false;
    HMODULE gm = GetModuleHandleA("gamex86.dll");
    if (!gm || !g_have_view) return;
    const bool shg = eng::is_spearhead();
    uintptr_t vt = (uintptr_t)gm + (shg ? 0x1D8B48 : 0x1A93C8);
    // VehicleTurretGun col giocatore proprietario: .30 della jeep (AA m1l3a; Spearhead t2l2, tests\sh_jeep2: proprietario
    // in +0x418). Il cannone di t1l1 (Spearhead) ha il giocatore in +0x93C, non come proprietario: resta g_sh_turret
    uintptr_t vvt = (uintptr_t)gm + (shg ? 0x1CFBF0 : 0x1A27E8);
    const BYTE* gl = (const BYTE*)gm + (shg ? 0x250370 : 0x215718);
    vm::Vec3 c = cam_pos(g_view);
    __try {
        const BYTE* ge = *(const BYTE* const*)(gl + 0x90);
        int sz = *(const int*)(gl + 0x94), n = *(const int*)(gl + 0x98);
        if (!ge || sz != 0x364 || n <= 1 || n > 4096) return;
        MG.player = *(const BYTE* const*)(ge + 0x308);
        const BYTE* best = nullptr;
        float bd = 1e9f;
        for (int i = 1; i < n; i++) {
            const BYTE* e = *(const BYTE* const*)(ge + (size_t)i * sz + 0x308);
            if (!e) continue;
            uintptr_t evt = *(const uintptr_t*)e;
            const BYTE* owner = (evt == vt || evt == vvt) ? *(const BYTE* const*)(e + WOWNER()) : nullptr;   // proprietario (Weapon)
            // mitragliatrice di un mezzo (VehicleTurretGun, sottoclasse con gli stessi campi): solo quella su cui il
            // gioco ci ha messo (jeep di m1l3a, prova vt1: +0x68C direzione nel mondo, ferma con la jeep che curva)
            if (evt == vvt) {
                // modo facile (opzione "Jeep .30 cal: like a rifle"): la jeep non e' una postazione, si mira col laser del
                // controller come con un fucile (com'era in Spearhead prima del 25/12: il gioco gira l'arma con la vista)
                if (C.mg_jeep_rifle) continue;
                if (MG.player && owner == MG.player) { best = e; MG.mounted = true; MG.veh = true; break; }
                continue;
            }
            if (getenv("PCVR_MG_LOG") && (evt == vt || evt == vvt)) {
                static int nl = 0;
                if (nl < 60 && g_frame_no % 300 == 0) {
                    nl++;
                    if (i < 300 && nl % 8 == 1) {
                        vm::Mat4 mm; vf_read(mm); vm::Vec3 a = cam_pos(mm), pv = cam_pos(g_prev_view);
                        logf("mohaa: (mg) telecamera usata %.0f %.0f %.0f (dalla memoria %d, draw del mondo con la memoria %d, con la piu' frequente %d); memoria ora %.0f %.0f %.0f; fotogramma prima %.0f %.0f %.0f; ultima telecamera %.0f %.0f %.0f",
                             c.x, c.y, c.z, g_view_vf, g_vf_n, g_mode_n, a.x, a.y, a.z, pv.x, pv.y, pv.z, g_last_cam.x, g_last_cam.y, g_last_cam.z);
                    }
                    const float* o = (const float*)(e + 0x14);
                    logf("mohaa: (mg) arma %d %s a %.0f %.0f %.0f, %.0f unita' dalla telecamera, proprietario %p", i,
                         evt == vt ? "TurretGun" : "VehicleTurretGun", o[0], o[1], o[2],
                         sqrtf((o[0]-c.x)*(o[0]-c.x) + (o[1]-c.y)*(o[1]-c.y) + (o[2]-c.z)*(o[2]-c.z)), owner);
                }
            }
            if (evt != vt) continue;
            if (owner && getenv("PCVR_MG_LOG")) {
                static const BYTE* said = nullptr;
                if (said != owner) {
                    said = owner;
                    const BYTE* p6 = *(const BYTE* const*)(e + 0x6E8);
                    const BYTE* p7 = *(const BYTE* const*)(e + 0x70C);
                    logf("mohaa: (mg) TurretGun %p usata da %p: +70C %p (tabella %p, entnum %d), +6E8 %p (tabella %p, entnum %d); giocatore %p (tabella %p)",
                         e, owner, p7, p7 ? (void*)*(const uintptr_t*)p7 : nullptr, p7 ? *(const int*)(p7 + 0x44) : -1, p6,
                         p6 ? (void*)*(const uintptr_t*)p6 : nullptr, p6 ? *(const int*)(p6 + 0x44) : -1, MG.player,
                         MG.player ? (void*)*(const uintptr_t*)MG.player : nullptr);
                    for (int j = 0; j < (shg ? 0x85C : 0x71c); j += 4)
                        if (*(const BYTE* const*)(e + j) == MG.player) logf("mohaa: (mg)   giocatore a +%X", j);
                    {
                        // il proprietario e' fra le entita'? dove e' rispetto all'arma?
                        int on = -1;
                        for (int m = 1; m < n; m++)
                            if (*(const BYTE* const*)(ge + (size_t)m * sz + 0x308) == owner) { on = m; break; }
                        const float* oo = (const float*)(owner + 0x14); const float* eo = (const float*)(e + 0x14);
                        char b[400]; int k = 0;
                        for (int j = 0x40; j < 0x100; j += 4) k += sprintf(b + k, " %X=%g", j, *(const float*)(owner + j));
                        logf("mohaa: (mg)   proprietario: entita' %d (gentity %d), tabella %p, a %.0f unita' dall'arma;%s", on,
                             *(const int*)(owner + 0x44), (void*)*(const uintptr_t*)owner,
                             sqrtf((oo[0]-eo[0])*(oo[0]-eo[0]) + (oo[1]-eo[1])*(oo[1]-eo[1]) + (oo[2]-eo[2])*(oo[2]-eo[2])), b);
                    }
                }
            }
            if (owner && owner == MG.player) { best = e; MG.mounted = true; break; }
            if (owner) continue;   // la usa un altro (un nemico)
            // il giocatore non la puo' usare (prova dell'utente 16/12, m3l1b: cubi verdi ma "usa" rifiutato): lo script
            // del livello fa "setplayerusable 0" sulle MG42 dei nemici (bunker, centro). TurretGun "usa" (gamex86
            // 0x31170E10) accetta il giocatore solo con +0x672 e +0x671 (scritto da setPlayerUsable, 0x31170E60) non 0:
            // niente cubi, come nel gioco 2D dove non ci si sale.
            if (!e[TG(0x671)] || !e[TG(0x672)]) {
                static const BYTE* said = nullptr;
                const float* o = (const float*)(e + 0x14);
                float dx = o[0] - c.x, dy = o[1] - c.y, dz = o[2] - c.z;
                if (said != e && dx * dx + dy * dy + dz * dz < 6.25f * cfg().vr_units_per_meter * cfg().vr_units_per_meter) {
                    said = e;
                    logf("mohaa: mitragliatrice a %.0f %.0f %.0f non usabile dal giocatore (script del livello): niente cubi", o[0], o[1], o[2]);
                }
                continue;
            }
            const float* o = (const float*)(e + 0x14);
            float dx = o[0] - c.x, dy = o[1] - c.y, dz = o[2] - c.z;
            float d = sqrtf(dx * dx + dy * dy + dz * dz);
            if (d < bd) { bd = d; best = e; }
        }
        if (!best || (!MG.mounted && bd > 2.5f * cfg().vr_units_per_meter)) return;
        const float* o = (const float*)(best + 0x14);
        const float* an = (const float*)(best + 0x20);
        MG.piv = vm::Vec3{o[0], o[1], o[2]};
        MG.pitch = wrap180(an[0]); MG.yaw = wrap180(an[1]);   // (il beccheggio arriva anche come 345)
        MG.p_up = *(const float*)(best + TG(0x6AC)); MG.p_dn = *(const float*)(best + TG(0x6B0));
        MG.yaw_c = *(const float*)(best + TG(0x6B4)); MG.yaw_max = *(const float*)(best + TG(0x6B8));
        if (shg) {
            static const BYTE* said = nullptr;
            if (said != best) {
                said = best;
                logf("mohaa: mitragliatrice (Spearhead) a %.0f %.0f %.0f: limiti %.1f..%.1f, imbardata centrale %.1f +-%.1f, usabile %d %d, voluta %.1f %.1f",
                     o[0], o[1], o[2], MG.p_up, MG.p_dn, MG.yaw_c, MG.yaw_max, best[TG(0x671)], best[TG(0x672)],
                     *(const float*)(best + TG(0x68C)), *(const float*)(best + TG(0x690)));
            }
        }
        MG.obj = best;
        if (MG.veh) {
            // .30 della jeep: l'origine dell'arma e' 1,46 m sotto la telecamera (perno quasi sotto le mani: pochi cm
            // = decine di gradi, "diventa incontrollabile") e arriva dal gioco a scatti (20 volte al secondo, 3-12
            // unita': la jeep "tremava tutta", tests\vt4). Perno virtuale fermo davanti al corpo, dalla telecamera
            // (fluida). Il perno e' la telecamera stessa: il gioco disegna la .30 con l'origine li' e la gira attorno
            // a lei. Prima il perno era 80 cm davanti e il modello veniva spostato fin li': fiammata e traccianti (del
            // gioco, dall'arma vera) partivano "da dietro di me" (prova dell'utente 12/12, tests\vt11). Ora si sposta
            // il corpo (MG.piv_anchor, mg_update): la testa sta dietro la telecamera, le maniglie davanti alle mani.
            // (vt12: cosi' si vedeva il proprio personaggio di spalle attaccato all'arma: scartato. Si resta col perno
            // virtuale 80 cm oltre le maniglie e il modello spostato nel MONDO, con tutti i draw dell'arma)
            MG.ring_piv = MG.ring;
            float upm = cfg().vr_units_per_meter, y = (A.body_yaw - MG.ring) * RAD;
            float fz = (0.40f + C.mg_zone[0]) * upm, uz = (-0.30f - C.mg_zone[2]) * upm;
            // centro dell'anello: la testa (in orizzontale) nello spazio del corpo, cioe' della jeep
            MG.hc_px = MG.hc_x; MG.hc_pz = MG.hc_z;
            float by = A.body_yaw * RAD;
            float hx = (MG.hc_x * sinf(by) + MG.hc_z * cosf(by)) * upm, hy = (-MG.hc_x * cosf(by) + MG.hc_z * sinf(by)) * upm;
            MG.piv = vm::Vec3{c.x + cosf(y) * fz + hx, c.y + sinf(y) * fz + hy, c.z + uz};
            if (shg) {
                // Spearhead t2l2: la telecamera sta 72,8 unita' sopra la base dell'arma (attaccata alla jeep), ma dopo la
                // scena della collinetta 82 (sh_collina9): perno, maniglie, arma e occhi (corpo, dal perno) salivano di
                // 18 cm rispetto alla jeep ("rimane troppo alta", prova dell'utente 25/12). Altezza presa dalla base
                // dell'arma: si toglie quanto la telecamera e' sopra i 72,8 (filtrato: la base arriva 20 volte al secondo)
                static float dzf = 72.8f;
                static const BYTE* fo = nullptr;
                float dz = c.z - o[2];
                if (fo != best) { fo = best; dzf = 72.8f; }
                if (fabsf(dz - 72.8f) < 30) dzf += 0.05f * (dz - dzf);   // (nella scena la telecamera e' lontana)
                MG.cam_dz = dzf;
                // solo abbassare: al caricamento la telecamera parte a 68 e sale in 2-3 s, e il perno preso in quel momento
                // restava 5 cm piu' alto (sh_collina11)
                MG.piv.z -= (std::max)(0.0f, dzf - 72.8f);
                static int nl = 0;
                if (getenv("PCVR_VT_LOG") && nl++ % 90 == 0)
                    logf("mohaa: (vt) telecamera sopra la base %.1f (filtrata %.1f): perno abbassato di %.1f unita'; base nel corpo %.2f m",
                         dz, dzf, dzf - 72.8f, world_to_body(vm::Vec3{o[0], o[1], o[2]}).y);
            }
            // direzione dell'arma = vista del gioco (fluida, e' da li' che partono i colpi): gli angoli +0x20 arrivano a
            // scatti e con l'inclinazione della jeep, e il laser lungo di loro "andava per i fatti suoi"
            ViewAxes va = axes_of(g_view);
            MG.tur_yaw = wrap180(an[1]);
            // scena (Spearhead t2l2, collinetta: cuecamera per 5 s, telecamera a 5-9 m dall'arma; da saliti 73-82 unita')
            // (solo Spearhead: in AA la jeep resta com'era, l'utente 25/12)
            MG.cine = shg && v3len(vm::Vec3{c.x - o[0], c.y - o[1], c.z - o[2]}) > 200;
            MG.yaw = wrap180(va.yaw); MG.pitch = va.pitch;
            // il mezzo (vt8: +0x7AC -> la jeep, entita' 64; i suoi angoli seguono le curve). Spearhead: +0x8DC (sh_jeep2)
            MG.have_veh_yaw = false;
            const BYTE* vh = *(const BYTE* const*)(best + (shg ? 0x8DC : 0x7AC));
            for (int m = 1; vh && m < n; m++)
                if (*(const BYTE* const*)(ge + (size_t)m * sz + 0x308) == vh) {
                    MG.veh_yaw = ((const float*)(vh + 0x20))[1];
                    { const float* o = (const float*)(vh + 0x14); MG.veh_org = vm::Vec3{o[0], o[1], o[2]}; }
                    { const float* an = (const float*)(vh + 0x20); MG.veh_ang[0] = an[0]; MG.veh_ang[1] = an[1]; MG.veh_ang[2] = an[2]; }
                    MG.have_veh_yaw = std::isfinite(MG.veh_yaw);
                    break;
                }
            // Spearhead: l'anello del perno ha l'inclinazione della jeep (l'utente: "l'anello deve tenere la stessa
            // inclinazione della jeep"; collinetta di t2l2: jeep a 14-40 gradi). Lo spostamento del perno attorno al
            // centro dell'anello (la testa) ruotato dal beccheggio e dal rollio della jeep; lo stesso spostamento va nel
            // perno nel corpo (mg_update, MG.tilt_d), cosi' gli occhi non si muovono girando l'arma. Angoli filtrati:
            // arrivano 20 volte al secondo
            MG.tilt_d = vm::Vec3{0, 0, 0}; MG.tilt_w = vm::Vec3{0, 0, 0}; MG.tilt_x = vm::Vec3{0, 0, 0};
            if (shg && MG.have_veh_yaw) {
                static float fp = 0, fr = 0;
                static const BYTE* tobj = nullptr;
                float jp = wrap180(MG.veh_ang[0]), jr = wrap180(MG.veh_ang[2]);
                if (tobj != best) { tobj = best; fp = jp; fr = jr; }
                fp += 0.1f * (jp - fp); fr += 0.1f * (jr - fr);
                MG.tilt_fp = fp; MG.tilt_fr = fr;
                auto av = [](float p, float yw, float r, vm::Vec3& f, vm::Vec3& rt, vm::Vec3& u) {
                    float sp_ = sinf(p * RAD), cp_ = cosf(p * RAD), sy_ = sinf(yw * RAD), cy_ = cosf(yw * RAD), sr = sinf(r * RAD), cr = cosf(r * RAD);
                    f = vm::Vec3{cp_ * cy_, cp_ * sy_, -sp_};
                    rt = vm::Vec3{-sr * sp_ * cy_ + cr * sy_, -sr * sp_ * sy_ - cr * cy_, -sr * cp_};
                    u = vm::Vec3{cr * sp_ * cy_ + sr * sy_, cr * sp_ * sy_ - sr * cy_, cr * cp_};
                };
                vm::Vec3 F0, R0, U0, F1, R1, U1;
                av(0, MG.veh_yaw, 0, F0, R0, U0);
                av(fp, MG.veh_yaw, fr, F1, R1, U1);
                // dal centro dell'anello (la testa), all'altezza fissa sulla jeep: la telecamera sopra la base cambia con
                // la pendenza (82 in piano, 86-98 in discesa) e il perno ne e' gia' abbassato; con il centro alla
                // telecamera gli occhi salivano di 3-4 unita' e andavano avanti di 10 in discesa (sh_curva16)
                float lower = (std::max)(0.0f, MG.cam_dz - 72.8f);
                vm::Vec3 ow{MG.piv.x - (c.x + hx), MG.piv.y - (c.y + hy), MG.piv.z - (c.z - lower)};
                float a = dot(ow, F0), bb = dot(ow, R0), cc = dot(ow, U0);
                vm::Vec3 ot{F1.x * a + R1.x * bb + U1.x * cc, F1.y * a + R1.y * bb + U1.y * cc, F1.z * a + R1.z * bb + U1.z * cc};
                vm::Vec3 dw = v3sub(ot, ow);
                // La telecamera del gioco resta in verticale sopra la base dell'arma anche con la jeep inclinata: nel
                // sistema della jeep andava avanti e indietro fino a 42 unita' (sh_curva12, jeep a 30 gradi), e perno,
                // maniglie (l'arma si disegna li') e occhi con lei: "non mantiene la posizione locale della jeep come
                // altezza" (l'utente 25/12; e prima: "anche la posizione del player deve tenere conto dell'inclinazione
                // della jeep"). Ora il perno ruota con la jeep attorno alla base dell'arma (base = telecamera - altezza
                // filtrata, fluida): arma ferma sulla jeep. Nel corpo il perno si sposta solo della rotazione attorno
                // alla testa (MG.tilt_d, come prima: mani e cubi); la differenza sposta il mondo, cioe' gli occhi
                // seguono la jeep come se fossero attaccati a lei all'altezza della telecamera
                vm::Vec3 base{c.x, c.y, c.z - MG.cam_dz};
                vm::Vec3 ob = v3sub(MG.piv, base);
                float a2 = dot(ob, F0), b2 = dot(ob, R0), c2 = dot(ob, U0);
                vm::Vec3 obt{F1.x * a2 + R1.x * b2 + U1.x * c2, F1.y * a2 + R1.y * b2 + U1.y * c2, F1.z * a2 + R1.z * b2 + U1.z * c2};
                MG.piv = v3add(base, obt);
                MG.tilt_x = v3sub(v3sub(obt, ob), dw);
                MG.tilt_d = v3scale(world_dir_to_body(dw), 1.0f / upm);
                MG.tilt_w = dw;
                {   // PCVR_VT_LOG=7: maniglie disegnate (= centro dei cubi) e telecamera nel sistema della jeep, dalla base
                    const char* v7 = getenv("PCVR_VT_LOG");
                    if (v7 && v7[0] == '7') {
                        vm::Vec3 Fr, Rr, Ur;
                        av(MG.veh_ang[0], MG.veh_ang[1], MG.veh_ang[2], Fr, Rr, Ur);
                        vm::Vec3 zm = v3sub(v3scale(v3add(MG.zone_w[0], MG.zone_w[1]), 0.5f), vm::Vec3{o[0], o[1], o[2]});
                        vm::Vec3 cm = v3sub(c, vm::Vec3{o[0], o[1], o[2]});
                        float hq7[4], hp7[3];
                        vm::Vec3 em{0, 0, 0};
                        if (st::head_pose(hq7, hp7)) em = v3sub(body_to_world(hp7, true), vm::Vec3{o[0], o[1], o[2]});
                        logf("mohaa: (vt7) nella jeep: maniglie %.1f %.1f %.1f, telecamera %.1f %.1f %.1f, occhi %.1f %.1f %.1f, jeep %.1f %.1f %.1f",
                             dot(zm, Fr), -dot(zm, Rr), dot(zm, Ur), dot(cm, Fr), -dot(cm, Rr), dot(cm, Ur),
                             dot(em, Fr), -dot(em, Rr), dot(em, Ur), MG.veh_ang[0], MG.veh_ang[1], MG.veh_ang[2]);
                    }
                }
                static int nl = 0;
                if (getenv("PCVR_VT_LOG") && nl++ % 90 == 0)
                    logf("mohaa: (vt) anello inclinato come la jeep (%.1f %.1f): perno spostato di %.2f %.2f %.2f m (corpo); base nel corpo %.2f m",
                         fp, fr, MG.tilt_d.x, MG.tilt_d.y, MG.tilt_d.z, world_to_body(vm::Vec3{o[0], o[1], o[2]}).y);
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { MG.obj = nullptr; MG.mounted = false; }
    float sp = sinf(MG.pitch * RAD), cp = cosf(MG.pitch * RAD), sy = sinf(MG.yaw * RAD), cy = cosf(MG.yaw * RAD);
    MG.f = vm::Vec3{cp * cy, cp * sy, -sp};
    MG.r = vm::Vec3{sy, -cy, 0};
    MG.u = vm::Vec3{sp * cy, sp * sy, cp};
}

// ------------------------------------------------------------------------------------------------------------
// Carro armato (m5l2a/m5l2b, King Tiger: global/vehicles_thinkers.scr::players_tank, "attachdriverslot 0 $player").
// Il giocatore guida il mezzo (VehicleTank, il giocatore lo punta in +0x4A0); la torretta e' una VehicleTurretGun
// senza proprietario (+0x3F0 nullo), col giocatore in +0x794 e il mezzo in +0x7AC (tests\tank2). Come la MG42 tiene la
// direzione voluta in +0x68C (beccheggio, imbardata) e l'ultima vista in +0x698, ma RISPETTO AL MEZZO (torretta 79,3
// con voluta -10,7 e scafo a 90), limiti -30..15 e +-180. La vista del gioco e' la telecamera della torretta, che gira
// piano: la mod la inseguiva con cl.viewangles (beccheggio portato a 67 gradi, cannone tutto giu', mira sospesa e corpo
// rigirato di continuo, tests\tank1). Ora (tank_hand = 1): voluta = dove punta il controller destro, scritta nella
// torretta; cl.viewangles non si tocca; il corpo resta nello spazio dello scafo e gira con lui; la testa e' libera.
struct TankS {
    bool on = false;
    BYTE* veh = nullptr;
    BYTE* tur = nullptr;
    float hull_yaw = 0;
    float p_up = -30, p_dn = 15, y_max = 180;
    bool fresh = false;          // appena saliti: corpo dritto come lo scafo al primo fotogramma con il corpo pronto
    float vy = 0;                // imbardata dello scafo filtrata
    float of = 0, ol = 0;        // telecamera - perno della torretta in orizzontale, negli assi della vista (avanti, sinistra)
    int r_n = 0;
    int fresh_n = 0;             // fotogrammi nel carro dall'ultimo "appena saliti"
} TK;
bool tank_on() { return TK.on; }
// al prossimo fotogramma nel carro: corpo dritto come lo scafo e ricentro (come alla salita)
void tank_reset() { if (TK.on) TK.fresh = true; }
void tank_pos_log() {   // prova: perno della torretta e telecamera del gioco
    float t[3] = {};
    __try { memcpy(t, TK.tur + 0x14, sizeof t); } __except (EXCEPTION_EXECUTE_HANDLER) { return; }
    vm::Vec3 c = cam_pos(g_view);
    ViewAxes va = axes_of(g_view);
    logf("mohaa: (prova) carro: perno della torretta %.1f %.1f %.1f, telecamera %.1f %.1f %.1f (vista %.1f %.1f), scafo %.1f",
         t[0], t[1], t[2], c.x, c.y, c.z, va.yaw, va.pitch, TK.hull_yaw);
}
// spostamento della telecamera (mondo) rispetto al perno della torretta: gli occhi stanno al centro della torretta
// qualunque sia la direzione della torretta e della testa
bool tank_eye_off(float view_yaw, vm::Vec3& o) {
    if (!TK.on || TK.r_n < 10 || TK.fresh) return false;
    float a = view_yaw * RAD;
    o = vm::Vec3{TK.of * cosf(a) - TK.ol * sinf(a), TK.of * sinf(a) + TK.ol * cosf(a), C.tank_eye_drop};
    return true;
}

// prova (PCVR_TANK_FIRE_LOG): col grilletto destro premuto si fotografa la torretta; poi ogni 20 fotogrammi per 400
// fotogrammi si scrivono i valori cambiati (cercando lo stato della ricarica del cannone)
void tank_fire_probe() {
    static const bool on = (getenv)("PCVR_TANK_FIRE_LOG") != nullptr && (getenv)("PCVR_TANK_FIRE_LOG")[0] == '1';
    static BYTE snap[0x900];
    static int left = -1;
    static bool prev = false;
    if (!on || !TK.on || !TK.tur) return;
    bool tr = g_hand_ok[1] && g_hand[1].trigger > 0.5f;
    __try {
        if (tr && !prev && left < 0) { memcpy(snap, TK.tur, sizeof snap); left = 400; logf("mohaa: (sparo) foto della torretta"); }
        prev = tr;
        if (left >= 0) {
            if (left % 20 == 0) {
                char b[1800]; int k = 0;
                for (int o = 0; o < (int)sizeof snap && k < 1700; o += 4) {
                    int a = *(const int*)(snap + o), c = *(const int*)(TK.tur + o);
                    if (a == c) continue;
                    float fa = *(const float*)(snap + o), fc = *(const float*)(TK.tur + o);
                    if (o >= 0x14 && o < 0x2C) continue;   // origine e angoli
                    if (fabsf(fc) < 1e6f && fabsf(fc) > 1e-4f) k += sprintf(b + k, " +%X:%.3f>%.3f", o, fa, fc);
                    else k += sprintf(b + k, " +%X:%d>%d", o, a, c);
                }
                logf("mohaa: (sparo) %d:%s", 400 - left, b);
            }
            left--;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { left = -1; }
}

void tank_fire_watch() {   // prova (PCVR_TANK_FIRE_LOG=2): valori della ricarica ogni 10 fotogrammi
    static const char* v = (getenv)("PCVR_TANK_FIRE_LOG");
    static int n = 0;
    if (!v || v[0] != '2' || !TK.on || !TK.tur || n++ % 10) return;
    __try {
        if (n == 1) {
            char b[1500]; int k = 0;
            for (int o = 0; o < 0x900 && k < 1400; o += 4) {
                float f = *(const float*)(TK.tur + o);
                if (f > 4.5f && f < 5.5f) k += sprintf(b + k, " +%X=%.3f", o, f);
            }
            logf("mohaa: (ricarica) valori fra 4,5 e 5,5 nella torretta:%s", b);
        }
        const BYTE* e = TK.tur;
        logf("mohaa: (ricarica) grilletto %.1f stato +41C %d, colpi +630 %d, sparo +428 %.2f, +4C0 %.2f, ora +7CC %.2f, +6D4 %d, +2AC %.3f",
             g_hand[1].trigger, *(const int*)(e + 0x41C), *(const int*)(e + 0x630), *(const float*)(e + 0x428), *(const float*)(e + 0x4C0),
             *(const float*)(e + 0x7CC), *(const int*)(e + 0x6D4), *(const float*)(e + 0x2AC));
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

// cannone di nuovo pronto: vibrazione del controller destro (richiesta dell'utente 15/12/2026). Nella torretta
// (VehicleTurretGun, tests\cannone1..3): +428 ora dell'ultimo colpo, +7CC ora del gioco (ultimo pensiero), +4CC ritardo
// fra due colpi (5,0: col grilletto tenuto i colpi partono a 141,50 146,55 151,60)
void tank_ready_buzz() {
    static BYTE* tur = nullptr;
    static float last = 0;
    static bool waiting = false;
    if (!TK.on || !TK.tur) { tur = nullptr; waiting = false; return; }
    float lf, now, d;
    // Spearhead (cannone del T-34, tests\sh_tank8/9): ultimo colpo +0x450 (7,35 e 13,95 ai due colpi), ora del gioco
    // +0x8FC, ritardo 5,0 a +0x5D0 (anche +0x5D4 e +0x91C; in AA +0x4CC e i doppioni +0x564/+0x568)
    const bool shg = eng::is_spearhead();
    __try {
        lf = *(const float*)(TK.tur + (shg ? 0x450 : 0x428));
        now = *(const float*)(TK.tur + (shg ? 0x8FC : 0x7CC));
        d = *(const float*)(TK.tur + (shg ? 0x5D0 : 0x4CC));
    } __except (EXCEPTION_EXECUTE_HANDLER) { return; }
    if (!(d > 0.2f && d < 30)) d = 5.0f;
    if (tur != TK.tur) { tur = TK.tur; last = lf; waiting = false; return; }   // appena saliti: niente
    if (lf != last) {
        last = lf;
        waiting = std::isfinite(lf) && fabsf(now - lf) < 2;
        if (waiting && getenv("PCVR_TANK_LOG")) logf("mohaa: (carro) colpo a %.2f, pronto a %.2f", lf, lf + d);
    }
    if (waiting && now >= lf + d - 0.001f) {
        waiting = false;
        if (C.tank_ready_buzz > 0) st::haptic(1, C.tank_ready_buzz, 0.15f);
        if (getenv("PCVR_TANK_LOG")) logf("mohaa: (carro) cannone pronto a %.2f: vibrazione", now);
    }
}

// direzioni nei primi 5 s dopo il ricentro nel carro (segnalazione dell'utente: "mi mette rivolto dalla parte sbagliata";
// nel log tutto risultava allineato): testa e mano destra rispetto al corpo, corpo, torretta, scafo, vista del gioco
void tank_dir_log(bool start) {
    static int n = -1;
    if (start) n = 0;
    if (n < 0 || n > 450) return;
    if (n++ % 90) return;
    float hq[4], hp[3], head = -999, hand = -999, tur = -999;
    if (st::head_pose(hq, hp)) { vm::Vec3 d = vm::qrot(vm::Quat{hq[0], hq[1], hq[2], hq[3]}, {0, 0, 1}); head = atan2f(d.x, d.z) * DEG; }
    if (g_hand_ok[1]) { const float* q = g_hand[1].q; vm::Vec3 d = vm::qrot(vm::Quat{q[0], q[1], q[2], q[3]}, {0, 0, 1}); hand = atan2f(d.x, d.z) * DEG; }
    if (TK.tur) __try { tur = *(const float*)(TK.tur + 0x24); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    logf("mohaa: carro armato, direzioni: testa %.0f e mano destra %.0f gradi dal corpo (+ = destra), corpo %.1f, torretta %.1f, scafo %.1f, vista del gioco %.1f",
         head, hand, A.body_yaw, wrap180(tur), TK.hull_yaw, g_have_view ? axes_of(g_view).yaw : -999.0f);
}

void tank_find() {
    tank_fire_probe();
    tank_fire_watch();
    tank_ready_buzz();
    bool was = TK.on;
    TK.on = false;
    HMODULE gm = GetModuleHandleA("gamex86.dll");
    // Spearhead (t3l2, T-34; tests\sh_tank5): il cannone e' 'models/vehicles/t34_cannon.tik', classe con tabella
    // virtuale RVA 0x1CFDF8 (non la VehicleTurretGun 0x1CFBF0 della Flak), giocatore in +0x93C, proprietario +0x418,
    // mezzo +0x8DC (come la jeep), campi della torretta spostati come la TurretGun (TG)
    const bool shg = eng::is_spearhead();
    if (C.tank_hand && gm) {
        uintptr_t vvt = (uintptr_t)gm + (shg ? 0x1CFDF8 : 0x1A27E8);   // VehicleTurretGun (SH: classe del cannone del carro)
        const BYTE* gl = (const BYTE*)gm + (shg ? 0x250370 : 0x215718);
        const int o_pl = shg ? 0x93C : 0x794, o_own = shg ? 0x418 : 0x3F0, o_veh = shg ? 0x8DC : 0x7AC;
        __try {
            const BYTE* ge = *(const BYTE* const*)(gl + 0x90);
            int sz = *(const int*)(gl + 0x94), n = *(const int*)(gl + 0x98);
            const BYTE* pl = ge && sz == 0x364 && n > 1 && n <= 4096 ? *(const BYTE* const*)(ge + 0x308) : nullptr;
            // prima la torretta di prima (un controllo), poi tutte le entita'
            auto is_ours = [&](const BYTE* e) {
                return e && *(const uintptr_t*)e == vvt && *(const BYTE* const*)(e + o_pl) == pl &&
                       !*(const BYTE* const*)(e + o_own) && *(const BYTE* const*)(e + o_veh);
            };
            BYTE* found = nullptr;
            if (pl && TK.tur) {
                for (int i = 1; i < n; i++)
                    if (*(BYTE* const*)(ge + (size_t)i * sz + 0x308) == TK.tur) { if (is_ours(TK.tur)) found = TK.tur; break; }
            }
            for (int i = 1; pl && !found && i < n; i++) {
                BYTE* e = *(BYTE* const*)(ge + (size_t)i * sz + 0x308);
                if (is_ours(e)) found = e;
            }
            if (found) {
                BYTE* veh = *(BYTE* const*)(found + o_veh);
                float hy = ((const float*)(veh + 0x20))[1];
                if (std::isfinite(hy)) {
                    TK.tur = found; TK.veh = veh; TK.hull_yaw = wrap180(hy);
                    TK.p_up = *(const float*)(found + TG(0x6AC)); TK.p_dn = *(const float*)(found + TG(0x6B0));
                    TK.y_max = *(const float*)(found + TG(0x6B8));
                    if (!(TK.p_up < TK.p_dn) || !std::isfinite(TK.p_up)) { TK.p_up = -30; TK.p_dn = 15; }
                    if (!std::isfinite(TK.y_max) || TK.y_max <= 0) TK.y_max = 180;
                    TK.on = true;
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) { TK.on = false; TK.tur = nullptr; }
    }
    if (TK.on && getenv("PCVR_TANK_DUMP") && g_frame_no % 600 == 0) {   // prova: valori fra 0,5 e 30 della torretta
        char buf[1500]; int bl = 0;
        __try {
            for (int o = 0x400; o < 0x980 && bl < 1400; o += 4) {
                float f = *(const float*)(TK.tur + o);
                if (f >= 0.5f && f <= 30.0f) bl += sprintf_s(buf + bl, sizeof buf - bl, " +%X:%.3f", o, f);
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
        logf("mohaa: (prova) torretta del carro:%s", bl ? buf : "");
    }
    if (TK.on != was) {
        logf("mohaa: %s", TK.on ? "carro armato: torretta col controller destro, levetta sinistra guida, corpo nello scafo"
                                : "fuori dal carro armato");
        if (TK.on) logf("mohaa: carro armato: scafo %.1f gradi, cannone %.0f..%.0f, torretta +-%.0f", TK.hull_yaw, TK.p_up, TK.p_dn, TK.y_max);
        TK.fresh = TK.on;
        TK.of = TK.ol = 0; TK.r_n = 0;
    }
    // stesso carro ma entita' nuova (ripartenza dopo la morte o salvataggio ricaricato senza scendere): di nuovo dritti
    // come la torretta e ricentro, anche se il corpo non si e' reinizializzato
    {
        static const void* last_tur = nullptr;
        if (TK.on && was && last_tur && (const void*)TK.tur != last_tur && !TK.fresh) {
            logf("mohaa: carro armato: torretta nuova (carro ricreato dal gioco: ripartenza o caricamento), corpo di nuovo dritto");
            TK.fresh = true;
            TK.fresh_n = 0;
        }
        last_tur = TK.on ? (const void*)TK.tur : nullptr;
    }
    // telecamera - perno della torretta, in orizzontale, negli assi della vista (avanti, sinistra): a ogni fotogramma,
    // smorzato. Non e' solo "79 unita' avanti": col carro in pendenza (salvataggio quick dell'utente, scafo inclinato
    // 5 e 10 gradi) era 87 unita' a 10 gradi dalla vista (tests\tank13: la testa finiva a 27 unita' dal perno)
    if (TK.on && g_have_view) {
        __try {
            const float* t = (const float*)(TK.tur + 0x14);
            vm::Vec3 c = cam_pos(g_view);
            float a = axes_of(g_view).yaw * RAD, dx = c.x - t[0], dy = c.y - t[1];
            float f = dx * cosf(a) + dy * sinf(a), l = -dx * sinf(a) + dy * cosf(a);
            if (dx * dx + dy * dy < 300 * 300) {
                float k = TK.r_n < 10 ? 1.0f / (float)(TK.r_n + 1) : 0.05f;
                TK.of += (f - TK.of) * k; TK.ol += (l - TK.ol) * k;
                if (++TK.r_n == 30) logf("mohaa: carro armato: telecamera %.1f unita' avanti e %.1f a sinistra del perno della torretta (occhi sul perno)", TK.of, TK.ol);
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
    if (!TK.on) return;
    // appena saliti (o caricato / ripartiti da saliti): corpo dritto come la vista del gioco (la torretta) e ricentro.
    // Non come lo scafo: nel salvataggio dell'utente (15/12/2026, tests\morte_carro3) scafo -100 e torretta 95 lungo la
    // strada; dritti come lo scafo si guardava dalla parte opposta e la torretta girava di 180 gradi dietro alla mano
    // La direzione e' quella della torretta del gioco (angoli dell'entita', +0x24), non la vista: nella partita
    // dell'utente delle 19:26 il primo fotogramma dopo il caricamento aveva ancora la vista a -100 (lo scafo) e la
    // torretta del salvataggio era a 95. Si aspettano 10 fotogrammi nel carro prima di decidere.
    if (TK.fresh && A.init && ++TK.fresh_n >= 10) {
        TK.fresh = false;
        TK.fresh_n = 0;
        float vy = g_have_view ? axes_of(g_view).yaw : A.body_yaw;
        float ty = vy;
        __try { ty = *(const float*)(TK.tur + 0x24); } __except (EXCEPTION_EXECUTE_HANDLER) {}
        if (std::isfinite(ty)) vy = ty;
        logf("mohaa: carro armato: corpo dritto come la torretta (%.1f gradi, vista del gioco %.1f, scafo %.1f; era %.1f), ricentro", wrap180(vy),
             g_have_view ? axes_of(g_view).yaw : -999.0f, TK.hull_yaw, A.body_yaw);
        A.body_yaw = wrap180(vy);
        TK.vy = TK.hull_yaw;
        tank_dir_log(true);
        st::recenter();
        return;
    }
    if (TK.fresh) return;
    tank_dir_log(false);
    // lo scafo che sterza gira anche te (filtrato: l'imbardata del mezzo arriva a scatti, come sulla jeep)
    float d = wrap180(TK.hull_yaw - TK.vy);
    if (fabsf(d) > 45) { TK.vy = TK.hull_yaw; d = 0; }   // salto: non e' una curva
    float step = 0.2f * d;
    TK.vy = wrap180(TK.vy + step);
    if (A.init) A.body_yaw = wrap180(A.body_yaw + step);
    if (getenv("PCVR_TANK_LOG") && g_frame_no % 45 == 0)
        logf("mohaa: (carro) scafo %.1f (filtrato %.1f), corpo %.1f, mira %.1f %.1f, vista %.1f %.1f, distanza della mira %.1f m", TK.hull_yaw, TK.vy,
             A.body_yaw, A.tgt_yaw, A.tgt_pitch, g_have_view ? axes_of(g_view).yaw : -999.0f, g_have_view ? axes_of(g_view).pitch : -999.0f, aim_distance());
}

// direzione voluta della torretta (rispetto allo scafo) dalla mira del controller destro; ultima vista = quella che il
// gioco ricevera' (cl.viewangles a 16 bit), cosi' la sua variazione e' zero (come mg_write_aim)
void tank_write_aim() {
    if (!TK.on || TK.fresh || !A.have_tgt || !eng::viewangles) return;   // appena saliti: la torretta resta com'e'
    auto q = [](float a) { return (float)(short)((int)(a * 65536.0f / 360.0f) & 65535) * (360.0f / 65536.0f); };
    // (richiesta dell'utente 15/12/2026) torretta e cannone con la mano destra, il visore non comanda niente
    float rel = wrap180(A.tgt_yaw - TK.hull_yaw);
    if (TK.y_max < 180) rel = (std::max)(-TK.y_max, (std::min)(TK.y_max, rel));
    float p = (std::max)(TK.p_up, (std::min)(TK.p_dn, A.tgt_pitch));
    __try {
        BYTE* e = TK.tur;
        *(float*)(e + TG(0x68C)) = p;
        *(float*)(e + TG(0x690)) = rel;
        *(float*)(e + TG(0x698)) = q(eng::viewangles[0]);
        *(float*)(e + TG(0x69C)) = q(eng::viewangles[1]);
    } __except (EXCEPTION_EXECUTE_HANDLER) { TK.on = false; TK.tur = nullptr; }
}

void mg_write_limits(float up, float dn, float ymax) {
    if (!MG.lim_obj) return;
    __try {
        BYTE* e = (BYTE*)MG.lim_obj;
        *(float*)(e + TG(0x6AC)) = up; *(float*)(e + TG(0x6B0)) = dn; *(float*)(e + TG(0x6B8)) = ymax;
    } __except (EXCEPTION_EXECUTE_HANDLER) { MG.lim_obj = nullptr; }
}
void mg_restore_limits() {
    if (!MG.lim_obj) return;
    mg_write_limits(MG.lim_up, MG.lim_dn, MG.lim_ymax);
    logf("mohaa: mitragliatrice: limiti del gioco rimessi (%.0f..%.0f, +-%.0f)", MG.lim_up, MG.lim_dn, MG.lim_ymax);
    MG.lim_obj = nullptr;
}

// mira scritta direttamente nella mitragliatrice. Il gioco (TurretGun, gamex86) tiene la direzione voluta in +0x68C
// (beccheggio, imbardata) e l'ultima vista ricevuta in +0x698; a ogni comando fa voluta += vista nuova - ultima vista
// e la limita. La mira passava quindi dalle VARIAZIONI della vista: ai limiti se ne perdeva una parte e la mod la
// inseguiva col ritardo della vista: arma che partiva storta per un secondo e oscillava di 1-2 gradi (sessione
// dell'utente 11/12, tests\mgy3; campi trovati in mgy6). Ora: voluta = mira delle mani, ultima vista = la vista che il
// gioco ricevera' (cl.viewangles come nel comando: 16 bit), cosi' la variazione e' zero.
bool mg_aim_direct() { return mg_mounted() && MG.have_tgt && MG.obj && eng::viewangles; }
void mg_write_aim() {
    if (!mg_aim_direct()) return;
    auto q = [](float a) { return (float)(short)((int)(a * 65536.0f / 360.0f) & 65535) * (360.0f / 65536.0f); };
    static const void* said = nullptr;
    __try {
        BYTE* e = (BYTE*)MG.obj;
        // .30 della jeep: la direzione vera dell'arma (= vista del gioco, da cui partono i colpi) non e' quella
        // scritta: il gioco ci somma l'inclinazione della jeep (nel log dell'utente fino a 11,7 gradi in verticale ai
        // colpi). Si corregge in anello: quello che si scrive si sposta piano finche' la vista arriva dove vogliono le
        // mani (guadagno 0,05 per fotogramma: la vista arriva con 5-8 fotogrammi di ritardo)
        static float cp = 0, cy = 0;
        // Spearhead t2l2: dopo la scena della collinetta lo script fa "$s1_jeep1_turret0 psetviewangles (0 0 0)" e da
        // li' il gioco legge l'imbardata scritta come relativa a un riferimento fisso, non piu' al mondo: arma girata
        // di quanto e' girata la jeep (84 gradi, tests\sh_collina3: arma = scritta + jeep - B, con B prima = jeep, dopo
        // ~0). Si misura B ad arma ferma (imbardata dell'arma - scritta) e se e' lontano dalla jeep lo si toglie.
        static float vB = 0;
        static bool vB_on = false;
        static float v_lastloc = 1e9f, v_lastwr = 1e9f, v_lastwp = 1e9f, v_lastvp = 1e9f;
        // Spearhead: il gioco gira l'arma nel sistema della jeep (arma nel mondo = rotazione della jeep * angoli locali;
        // imbardata locale = scritta - B, beccheggio locale = scritto + scarto). Sulla collinetta (jeep inclinata
        // 14-40 gradi) la correzione lenta ad anello non teneva: vista 12 gradi sotto la mira, maniglie 25-38 cm dalle
        // mani strette, "bisogna tenere le braccia alzate" (prova dell'utente 25/12, sh_collina3: modello verificato
        // sui campi dell'arma). Ora si scrive la mira portata nel sistema della jeep; lo scarto del beccheggio
        // (vista rispetto all'arma, ~4 gradi) si misura ad arma ferma come B.
        static float vP = 0, vYc = 0;
        const bool sh_ff = eng::is_spearhead() && MG.veh && MG.have_veh_yaw;
        auto angvec = [](float p, float y, float r, vm::Vec3& f, vm::Vec3& rt, vm::Vec3& u) {
            float sp = sinf(p * RAD), cp_ = cosf(p * RAD), sy = sinf(y * RAD), cy_ = cosf(y * RAD), sr = sinf(r * RAD), cr = cosf(r * RAD);
            f = vm::Vec3{cp_ * cy_, cp_ * sy, -sp};
            rt = vm::Vec3{-sr * sp * cy_ + cr * sy, -sr * sp * sy - cr * cy_, -sr * cp_};
            u = vm::Vec3{cr * sp * cy_ + sr * sy, cr * sp * sy - sr * cy_, cr * cp_};
        };
        // direzione nel mondo (beccheggio, imbardata) -> angoli nel sistema della jeep
        auto to_jeep = [&](float p, float y, float& lp, float& ly) {
            vm::Vec3 F, RT, U, d;
            angvec(MG.veh_ang[0], MG.veh_ang[1], MG.veh_ang[2], F, RT, U);
            d = vm::Vec3{cosf(p * RAD) * cosf(y * RAD), cosf(p * RAD) * sinf(y * RAD), -sinf(p * RAD)};
            float lz = (std::max)(-1.0f, (std::min)(1.0f, dot(d, U)));
            lp = -asinf(lz) / RAD; ly = atan2f(-dot(d, RT), dot(d, F)) / RAD;
        };
        // mira delle mani -> angoli nella jeep: le mani danno la direzione rispetto al corpo e il corpo sta nella jeep,
        // quindi la stessa direzione nella jeep (prima portata nel mondo orizzontale: sulle pendenze, con le mani ferme,
        // l'arma restava orizzontale e nella jeep si muoveva fino a 17 gradi, l'utente 25/12: "non mantiene la
        // posizione nello spazio locale della jeep, va per i fatti suoi"; sh_pendenze1)
        auto aim_jeep = [&](float& lp, float& ly) { lp = MG.tgt_pitch; ly = wrap180(MG.tgt_yaw - MG.veh_yaw_f); };   // (filtrata come il corpo: nelle curve niente scatti)
        static int v_steady = 0, v_lastf = -1;
        static const void* v_obj = nullptr;
        if (MG.obj != v_obj) { v_obj = MG.obj; vB_on = false; v_steady = 0; v_lastloc = 1e9f; vP = vYc = 0; }
        // nella scena nessuna stima; quella fatta prima (o durante) non vale dopo: si rifa' alla ripresa (sh_collina15:
        // una stima presa nella scena era sbagliata di 110 gradi e alla ripresa l'arma restava girata)
        if (MG.cine) { vB_on = false; v_steady = 0; }
        // fine della scena (Spearhead): lo script fa psetviewangles (0 0 0) e da li' l'imbardata scritta e' relativa a
        // un riferimento fisso vicino a 0 (stime 0..+5 gradi in 6 prove): si parte da 0 e la stima lo affina. Prima si
        // aspettava la stima, che girando la testa arrivava dopo 2-3 s e intanto l'arma era girata di 90 gradi
        // (l'utente 25/12, ripresa dopo la morte: "per qualche secondo vedo la mitragliatrice fuori posizione")
        static bool v_was_cine = false;
        if (v_was_cine && !MG.cine && sh_ff) {
            vB_on = true; vB = 0; cy = vYc = 0;
            logf("mohaa: .30 del mezzo: fine della scena, imbardata scritta relativa al riferimento 0 (poi la stima)");
        }
        v_was_cine = MG.cine;
        if (MG.veh && MG.have_veh_yaw && g_frame_no != v_lastf) {
            v_lastf = g_frame_no;
            float loc = wrap180(MG.tur_yaw - MG.veh_yaw);
            // (il gioco aggiorna l'arma 20 volte al secondo: 20 fotogrammi fermi = almeno 4 aggiornamenti)
            // solo con la vista del gioco sull'arma: nella scena (cuecamera, 5 s) l'arma non risponde e la stima
            // oscillava a ogni fotogramma (sh_collina4)
            bool view_on = !MG.cine && g_have_view && fabsf(wrap180(axes_of(g_view).yaw - MG.tur_yaw)) < 10;
            // e con la mira scritta ferma: appena le mani girano l'arma parte qualche fotogramma dopo, e la stima di quei
            // fotogrammi era sbagliata di 25 gradi (sh_collina5)
            float vp_now = g_have_view ? axes_of(g_view).pitch : 0.0f;
            v_steady = view_on && fabsf(wrap180(loc - v_lastloc)) < 0.3f && fabsf(wrap180(MG.wr_y - v_lastwr)) < 0.3f &&
                       (!sh_ff || (fabsf(MG.wr_p - v_lastwp) < 0.3f && fabsf(vp_now - v_lastvp) < 0.3f))
                           ? v_steady + 1 : 0;
            v_lastloc = loc; v_lastwr = MG.wr_y; v_lastwp = MG.wr_p; v_lastvp = vp_now;
            // scarti nel sistema della jeep: correzione continua (vista e mira portate nel sistema della jeep; il
            // beccheggio del gioco non e' scritto + scarto fisso: con l'arma di lato sulla jeep inclinata sbagliava fino
            // a 40 gradi, sh_collina7). Guadagno 0,05 per fotogramma (la vista arriva 5-8 fotogrammi dopo), solo con la
            // mira che gira meno di 0,5 gradi per fotogramma
            static float lap_prev = 1e9f, lay_prev = 1e9f;
            if (sh_ff && view_on) {
                ViewAxes va = axes_of(g_view);
                float lvp, lvy, lap, lay;
                to_jeep(va.pitch, va.yaw, lvp, lvy);
                aim_jeep(lap, lay);
                bool slow = fabsf(lap - lap_prev) < 0.5f && fabsf(wrap180(lay - lay_prev)) < 0.5f;
                float ep = lvp - lap, ey = wrap180(lay - lvy);
                g_mg_ep = ep; g_mg_ey = -ey; g_mg_have_e = true;
                // solo scarti piccoli: con il rollio nel calcolo il modello sbaglia meno di un grado (sh_rollio1), e gli
                // scarti grandi sono scosse della telecamera del gioco (esplosioni: vista spostata di 14-20 gradi in un
                // fotogramma con arma, mira e jeep ferme, sh_rollio2) o l'arma che sta ancora girando; prima la
                // correzione li inseguiva e poi tornava piano, l'arma "sposta il puntamento da sola" (l'utente 25/12)
                // calci dell'arma (esplosioni vicine: la canna salta di 15-20 gradi in un fotogramma con mira e jeep ferme e
                // torna in mezzo secondo, sh_curva10): un secondo senza correzione, che li rincorreva
                static float lvp_prev = 1e9f, lvy_prev = 1e9f;
                static int kick_hold = 0;
                if (slow && lvp_prev < 1e8f && (fabsf(lvp - lvp_prev) > 2.5f || fabsf(wrap180(lvy - lvy_prev)) > 2.5f)) { kick_hold = 70; g_mg_kick = 1; }
                else if (g_mg_kick > 0 && ++g_mg_kick > 70) g_mg_kick = 0;
                const float dvp = lvp_prev < 1e8f ? lvp - lvp_prev : 0, dvy = lvy_prev < 1e8f ? wrap180(lvy - lvy_prev) : 0;
                lvp_prev = lvp; lvy_prev = lvy;
                if (kick_hold > 0) kick_hold--;
                if (slow && kick_hold == 0 && fabsf(ep) < 8 && fabsf(ey) < 12) {
                    vP = (std::max)(-45.0f, (std::min)(45.0f, vP + 0.05f * ep));
                    vYc = (std::max)(-30.0f, (std::min)(30.0f, vYc + 0.05f * ey));
                }
                {   // episodi con l'arma lontana dalle mani (oltre 3 gradi): un secondo fotogramma per fotogramma, per capire
                    // se e' il gioco (esplosioni, colpi subiti) o l'arma che resta indietro (sessione dell'utente 25/12 23:14:
                    // "verso la fine diversi colpi non sono andati a segno" puntando un veicolo nemico). Al massimo 3000 righe
                    static int ep_win = 0, ep_lines = 0;
                    if (fabsf(ep) > 3 || fabsf(ey) > 3) { if (ep_win == 0) logf("mohaa: (mira) inizio episodio, arma lontana dalle mani"); ep_win = 60; }
                    if (ep_win > 0 && ep_lines < 3000) {
                        ep_win--; ep_lines++;
                        logf("mohaa: (mira) scarto %.1f %.1f, mani %.1f %.1f (passo %.2f %.2f), arma %.1f %.1f (passo %.2f %.2f), jeep %.1f %.1f %.1f, scatto %d",
                             -ey, ep, lap, lay, lap_prev < 1e8f ? lap - lap_prev : 0, lay_prev < 1e8f ? wrap180(lay - lay_prev) : 0,
                             lvp, lvy, dvp, dvy, MG.veh_ang[0], MG.veh_ang[1], MG.veh_ang[2], g_mg_kick);
                    } else if (ep_win > 0) ep_win--;
                }
                lap_prev = lap; lay_prev = lay;
                {   // PCVR_VT_LOG=6: ogni fotogramma, per ricavare come il gioco applica beccheggio e rollio della jeep
                    const char* vl6 = getenv("PCVR_VT_LOG");
                    if (vl6 && vl6[0] == '6')
                        logf("mohaa: (vt6) scritto %.2f %.2f, vista nella jeep %.2f %.2f, mira %.2f %.2f, jeep %.2f %.2f %.2f, canna %.2f %.2f, scarti %.2f %.2f, mondo: vista %.2f %.2f mira %.2f %.2f",
                             MG.wr_p, MG.wr_y, lvp, lvy, lap, lay, MG.veh_ang[0], MG.veh_ang[1], MG.veh_ang[2],
                             *(const float*)(e + 0x85C), *(const float*)(e + 0x860), vP, vYc, va.pitch, va.yaw, MG.tgt_pitch, MG.tgt_yaw);
                }
                static int nl = 0;
                if (getenv("PCVR_VT_LOG") && nl++ % 45 == 0)
                    logf("mohaa: (vt) sistema jeep: mira %.1f %.1f, vista %.1f %.1f, scarti %.1f %.1f, jeep %.0f %.0f %.0f",
                         lap, lay, lvp, lvy, vP, vYc, MG.veh_ang[0], MG.veh_ang[1], MG.veh_ang[2]);
            }
            // quale delle due imbardate segue l'arma, anche mentre si muove (la stima qui sotto vuole l'arma ferma 20
            // fotogrammi: con le mani in movimento dopo la ripresa dalla morte arrivava dopo 15 s, e intanto l'arma girava
            // con la jeep fino a 90 gradi, "quando curva la mitragliatrice si allontana", l'utente 25/12,
            // tests\copia_sh_curva_20261225). Scarto medio dell'arma da ciascuna previsione (mondo: arma = scritta;
            // riferimento fisso: arma = scritta + jeep - B, B quello stimato o 0, lo script della collinetta); si cambia
            // quando una e' chiaramente migliore (le due coincidono con la jeep girata verso B)
            // imbardata dell'arma come angolo di Eulero nel mondo (Spearhead: canna = scritta + jeep - B come angoli di
            // Eulero, sh_rollio4): quella della vista, che sull'arma coincide; l'imbardata della base (+0x20 = jeep +
            // locale) sulle pendenze ne differisce di qualche grado e le stime di B erravano di 5 (sh_curva8). AA: come prima
            const float yE = sh_ff && g_have_view ? axes_of(g_view).yaw : MG.tur_yaw;
            static float e_w = 0, e_f = 0;
            static int e_n = 0;
            static const void* e_obj = nullptr;
            if (MG.obj != e_obj) { e_obj = MG.obj; e_n = 0; e_w = e_f = 0; }
            // si riparte da capo a ogni cambio (fine della scena, stima da fermi) e nella scena: scarti vecchi, di prima
            // della scena, la riportavano subito al mondo (sh_collina20)
            static bool e_on = false;
            if (vB_on != e_on || MG.cine) { e_on = vB_on; e_n = 0; e_w = e_f = 0; }
            if (sh_ff && view_on) {
                float Bg = vB_on ? vB : 0.0f;
                float dw = fabsf(wrap180(yE - MG.wr_y));
                float df = fabsf(wrap180(yE - (MG.wr_y + MG.veh_yaw - Bg)));
                e_w += 0.03f * ((std::min)(dw, 90.0f) - e_w);
                e_f += 0.03f * ((std::min)(df, 90.0f) - e_f);
                if (++e_n > 60) {
                    // anche quando una e' chiaramente migliore pur con scarti piccoli (oltre 6 gradi e meno del 40%): save
                    // caricato dopo la collinetta con la jeep a 17 gradi dal riferimento, prima 400 fotogrammi (4,5 s) con
                    // l'arma 4-15 gradi fuori, finche' la jeep non girava abbastanza (sessione dell'utente 25/12 23:23:
                    // "i colpi al veicolo che non sono andati a segno sono parecchi")
                    bool sw = vB_on ? ((e_f > 25 && e_w + 15 < e_f) || (e_n > 90 && e_f > 6 && e_w < 0.4f * e_f))
                                    : ((e_w > 25 && e_f + 15 < e_w) || (e_n > 90 && e_w > 6 && e_f < 0.4f * e_w));
                    if (sw) {
                        logf("mohaa: .30 del mezzo: l'arma segue %s (scarto medio mondo %.1f, riferimento fisso %.1f gradi, jeep %.1f)",
                             vB_on ? "l'imbardata nel mondo" : "il riferimento fisso, lo correggo", e_w, e_f, MG.veh_yaw);
                        if (!vB_on) vB = Bg;
                        vB_on = !vB_on; cy = vYc = 0; e_n = 0; e_w = e_f = 0; e_on = vB_on;
                    }
                }
            }
            if (v_steady >= 20) {
                v_steady = 0;   // dopo ogni stima si aspetta che l'arma si fermi di nuovo
                float k = wrap180(yE - MG.wr_y);   // arma - scritta = jeep - B
                bool on = fabsf(k) > 20;
                // con il riferimento fisso e la jeep girata verso di lui anche k e' piccolo (k = jeep - B): non vuol dire
                // che l'imbardata sia tornata nel mondo. Si torna al mondo solo se il riferimento fisso prevedeva una k
                // grande (pendenze dopo la collinetta: jeep passata per 3 gradi con B = 0, "di nuovo nel mondo", e
                // poi l'arma girava con la jeep fino a 74 gradi, "va per i fatti suoi", l'utente 25/12)
                if (eng::is_spearhead() && vB_on && !on && fabsf(wrap180(MG.veh_yaw - vB)) < 30) on = true;   // (solo Spearhead)
                // Spearhead, riferimento gia' trovato: le nuove stime differiscono di pochi gradi (vista in ritardo, scosse)
                // e ogni cambio spostava l'arma di 5-7 gradi (sh_curva9); sotto i 10 gradi resta, il resto lo fa la
                // correzione lenta
                bool keep = sh_ff && on && vB_on && fabsf(wrap180(MG.veh_yaw - k - vB)) < 10;
                if (keep) { /* niente */ }
                else if (on != vB_on || (on && fabsf(wrap180(MG.veh_yaw - k - vB)) > 5))
                    logf("mohaa: .30 del mezzo: imbardata scritta %s (arma - scritta %.1f gradi, jeep %.1f)",
                         on ? "relativa a un riferimento fisso, la correggo" : "di nuovo nel mondo", k, MG.veh_yaw);
                if (!keep) {
                    if (on != vB_on) cy = vYc = 0;
                    vB_on = on;
                    vB = wrap180(MG.veh_yaw - k);
                }
            }
        }
        float vK = (MG.veh && vB_on) ? wrap180(MG.veh_yaw - vB) : 0.0f;
        if (MG.veh && g_have_view) {
            ViewAxes va = axes_of(g_view);
            float ep = MG.tgt_pitch - va.pitch, ey = wrap180(MG.tgt_yaw - va.yaw);
            // solo con l'arma quasi ferma: girandola in fretta (anello col visore) il gioco la segue a scatti 20 volte
            // al secondo, fino a 13 gradi indietro; la correzione accumulava quel ritardo e finito il giro l'arma andava
            // 7 gradi oltre per mezzo secondo (tests\vt24): "a un certo punto era posizionata male"
            // (una volta per fotogramma: questa funzione e' chiamata piu' volte, e alla seconda la mira risultava ferma)
            static float py = 0, pp = 0;
            // In verticale invece si corregge anche girandosi: l'inclinazione della jeep cambia segno quando l'arma
            // guarda indietro, e con la correzione ferma la vista andava 16 gradi sotto la mira (prova lunga vt31)
            static int lastf = -1, still_y = 0, still_p = 0;
            bool once = g_frame_no != lastf;
            if (once) {
                lastf = g_frame_no;
                float ry = fabsf(wrap180(MG.tgt_yaw - py)), rp = fabsf(MG.tgt_pitch - pp);
                py = MG.tgt_yaw; pp = MG.tgt_pitch;
                still_y = ry < 0.3f && rp < 0.3f ? still_y + 1 : 0;
                still_p = rp < 0.3f ? still_p + 1 : 0;
            }
            if (once && fabsf(ep) < 45 && fabsf(ey) < 45) {
                if (still_p >= 5) cp = (std::max)(-30.0f, (std::min)(30.0f, cp + 0.05f * ep));
                if (still_y >= 5) cy = (std::max)(-30.0f, (std::min)(30.0f, cy + 0.05f * ey));
            }
            static int n = 0;
            const char* vl = getenv("PCVR_VT_LOG");
            if (vl && (n++ % 45 == 0 || (vl[0] == '3' && n < 3000)))
                logf("mohaa: (vt) mira %.1f %.1f, vista %.1f %.1f, correzione %.1f %.1f", MG.tgt_yaw, MG.tgt_pitch, va.yaw,
                     va.pitch, cy, cp);
        } else { cp = cy = 0; }
        float wp = MG.tgt_pitch + cp, wy = wrap180(MG.tgt_yaw + cy - vK);
        if (sh_ff) {
            float lp, ly;
            aim_jeep(lp, ly);
            // il beccheggio del gioco si sposta di beccheggio della jeep * (1 - cos(imbardata nella jeep)): misurato
            // in sh_collina8 (jeep a 14 gradi: 1,9 gradi con l'arma a 31, 23 a 129)
            float jp = wrap180(MG.veh_ang[0]);
            // il gioco aggiunge al beccheggio scritto anche il rollio della jeep per il seno dell'imbardata (sh_rollio1,
            // 590 fotogrammi fermi: vista = scritto + beccheggio*(1-cos) + rollio*sin, coefficienti 1,04 e 1,00, scarto
            // 0,4 gradi; senza il rollio 9,6 gradi, fino a 20 nelle curve inclinate: "ci sono degli attimi che sposta il
            // puntamento da sola", l'utente 25/12)
            // Regola esatta (sh_rollio4: scarto 0,04 gradi di beccheggio e 0,3 di imbardata su 126 fotogrammi fermi; le
            // due sopra ne sono l'approssimazione): il gioco somma gli angoli scritti a quelli della jeep come angoli di
            // Eulero, canna nel mondo = (scritto_b + beccheggio jeep, scritto_i + imbardata jeep - B). Quindi: direzione
            // voluta nella jeep -> mondo (rotazione della jeep) -> angoli di Eulero -> meno quelli della jeep. Con le due
            // approssimazioni, girata a destra sulle pendenze l'arma restava fuori di 5-8 gradi (sh_curva7)
            (void)jp;
            {
                float lpc = lp - vP, lyc = ly + vYc;
                vm::Vec3 F, RT, U;
                angvec(MG.veh_ang[0], MG.veh_ang[1], MG.veh_ang[2], F, RT, U);
                float x = cosf(lpc * RAD) * cosf(lyc * RAD), yl = cosf(lpc * RAD) * sinf(lyc * RAD), z = -sinf(lpc * RAD);
                vm::Vec3 d{F.x * x - RT.x * yl + U.x * z, F.y * x - RT.y * yl + U.y * z, F.z * x - RT.z * yl + U.z * z};
                float P = -asinf((std::max)(-1.0f, (std::min)(1.0f, d.z))) * DEG, Y = atan2f(d.y, d.x) * DEG;
                wp = P - wrap180(MG.veh_ang[0]);
                wy = wrap180(Y - MG.veh_yaw + (vB_on ? vB : MG.veh_yaw));
            }
            cp = cy = 0;   // niente correzione ad anello: la sostituisce questo
        }
        *(float*)(e + TG(0x68C)) = wp;
        *(float*)(e + TG(0x690)) = wy;
        MG.wr_p = wp; MG.wr_y = wy;
        *(float*)(e + TG(0x698)) = q(eng::viewangles[0]);
        *(float*)(e + TG(0x69C)) = q(eng::viewangles[1]);
        if (said != MG.obj) { said = MG.obj; logf("mohaa: mitragliatrice: mira scritta direttamente nell'arma (%.1f %.1f)", MG.tgt_yaw, MG.tgt_pitch); }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

bool g_mg_use_down = false;
void mg_use(bool down) {
    eng::cmd(down ? "+use 350" : "-use 350");
    K.cmds++;
    g_mg_use_down = down;
    if (getenv("PCVR_MG_LOG")) logf("mohaa: (mg) %s", down ? "+use" : "-use");
}

void mg_zones() {
    float upm = cfg().vr_units_per_meter;
    MG.in_zone[0] = MG.in_zone[1] = false;
    if (MG.obj) {
        // maniglie: dietro il perno lungo la canna, ai due lati, all'altezza voluta (si muovono con l'arma)
        const float* z = C.mg_zone;
        // cubi sul modello, anche con l'arma inclinata (l'utente: la si prende com'e' e la si porta in piano a mano)
        vm::Vec3 F = MG.f, R = MG.r, U = MG.u;
        vm::Vec3 P = MG.piv;
        if (MG.veh && eng::is_spearhead() && MG.have_tgt && MG.have_veh_yaw) {
            // .30 della jeep (Spearhead): l'arma si disegna sui cubi, quindi i cubi stanno sulla jeep: perno inclinato
            // con la jeep (MG.piv, con MG.tilt_w) e assi = mira nella jeep ruotata dalla jeep (beccheggio e rollio
            // filtrati come l'anello). Con i cubi in orizzontale (prova precedente) l'arma disegnata saliva e scendeva
            // rispetto alla jeep: "non mantiene la posizione locale della jeep come altezza" (l'utente 25/12)
            float lp = MG.tgt_pitch, ly = wrap180(MG.tgt_yaw - MG.veh_yaw_f);
            vm::Vec3 Fj, Rj, Uj;
            auto av = [](float p, float yw, float r, vm::Vec3& f, vm::Vec3& rt, vm::Vec3& u) {
                float sp_ = sinf(p * RAD), cp_ = cosf(p * RAD), sy_ = sinf(yw * RAD), cy_ = cosf(yw * RAD), sr = sinf(r * RAD), cr = cosf(r * RAD);
                f = vm::Vec3{cp_ * cy_, cp_ * sy_, -sp_};
                rt = vm::Vec3{-sr * sp_ * cy_ + cr * sy_, -sr * sp_ * sy_ - cr * cy_, -sr * cp_};
                u = vm::Vec3{cr * sp_ * cy_ + sr * sy_, cr * sp_ * sy_ - sr * cy_, cr * cp_};
            };
            av(MG.tilt_fp, MG.veh_yaw_f, MG.tilt_fr, Fj, Rj, Uj);
            auto loc = [&](float p, float yw) {   // direzione nella jeep (beccheggio, imbardata a sinistra) -> mondo
                float x = cosf(p * RAD) * cosf(yw * RAD), yl = cosf(p * RAD) * sinf(yw * RAD), z = -sinf(p * RAD);
                return vm::Vec3{Fj.x * x - Rj.x * yl + Uj.x * z, Fj.y * x - Rj.y * yl + Uj.y * z, Fj.z * x - Rj.z * yl + Uj.z * z};
            };
            F = loc(lp, ly);
            vm::Vec3 L = loc(0, ly + 90);   // sinistra dell'arma, nel piano della jeep
            R = vm::Vec3{-L.x, -L.y, -L.z};
            U = vm::Vec3{R.y * F.z - R.z * F.y, R.z * F.x - R.x * F.z, R.x * F.y - R.y * F.x};   // r x f
            // (r x f e' su: r = f x u)
        }
        for (int i = 0; i < 2; i++) {
            // cubo della mano i: la sinistra a sinistra. Mancini: la mano 0 del gioco e' il controller destro
            float s = (i == 0) != cfg().vr_left_handed ? -1.0f : 1.0f;
            vm::Vec3 w{P.x + (-F.x * z[0] + R.x * s * z[1] + U.x * z[2]) * upm,
                       P.y + (-F.y * z[0] + R.y * s * z[1] + U.y * z[2]) * upm,
                       P.z + (-F.z * z[0] + R.z * s * z[1] + U.z * z[2]) * upm};
            MG.zone[i] = world_to_body(w);
            MG.zone_w[i] = w;
            if (g_hand_ok[i]) {
                vm::Vec3 d = v3sub(vm::Vec3{g_hand[i].p[0], g_hand[i].p[1], g_hand[i].p[2]}, MG.zone[i]);
                MG.in_zone[i] = v3len(d) < (std::max)(0.10f, z[3]);   // la zona che accetta e' un po' piu' grande del cubo
            }
        }
        MG.bx[0] = world_dir_to_body(R);
        MG.bx[1] = world_dir_to_body(U);
        MG.bx[2] = world_dir_to_body(F);
    }
}

// imbardata (angolo th nello spazio del corpo, come nella mira) dalla linea fra le due mani: le maniglie stanno ai due
// lati dell'arma, la linea e' l'asse destro r = (cos th, 0, -sin th)
bool mg_line_th(float& th) {
    vm::Vec3 d{g_hand[1].p[0] - g_hand[0].p[0], 0, g_hand[1].p[2] - g_hand[0].p[2]};
    if (sqrtf(d.x * d.x + d.z * d.z) < 0.06f) return false;
    th = wrap180(atan2f(-d.z, d.x) * DEG + MG.line_off);
    return true;
}
void mg_cal_line(float th_now) {
    float t;
    MG.line_off = 0;
    MG.have_line = mg_line_th(t);
    if (MG.have_line) MG.line_off = wrap180(th_now - t);
}

void mg_update() {
    MG.look = false;
    // "usa" premuto dalla salita/discesa e mai lasciato: la discesa arriva 2 fotogrammi dopo +use e azzerava la fase 4
    // prima del -use; "usa" restava premuto per sempre e nessuna porta si apriva piu' (prova dell'utente: porta rossa
    // dopo la mitragliatrice, tests\mgu2). Si lascia appena non si e' in una fase che lo tiene.
    if (g_mg_use_down && MG.phase != 2 && MG.phase != 4) mg_use(false);
    bool was_mounted = MG.mounted;
    if (!C.mg_hands || !g_have_view) { MG.nearby = false; MG.phase = 0; MG.mounted = false; return; }
    mg_find();
    float upm = cfg().vr_units_per_meter;
    {
        // arma su un veicolo (prima missione: il giocatore e' "salito" su una TurretGun del camion durante il viaggio,
        // imbardata +-180): il perno si muove, non e' una mitragliatrice fissa. La si ignora: niente cubi, niente corpo
        // agganciato al perno (con il camion in moto tutto tremava, tests\fur1)
        // (durante il viaggio la vista la comanda il gioco: mira con la mano spenta, il corpo segue la sua imbardata;
        // scrivendo cl.viewangles lo scarto vista-cl cambia con le curve del camion e la vista oscillava di 2 gradi)
        static const BYTE* last_obj = nullptr;
        static vm::Vec3 last_piv{};
        static std::vector<const BYTE*> veh;
        if (A.frames_2d > 30) veh.clear();   // caricamento: le entita' cambiano
        bool known = MG.obj && !MG.veh && std::find(veh.begin(), veh.end(), MG.obj) != veh.end();
        if (MG.obj && !MG.veh && !known && MG.obj == last_obj && v3len(v3sub(MG.piv, last_piv)) > 0.5f) {
            logf("mohaa: mitragliatrice su un veicolo in movimento: ignorata (la vista la comanda il gioco)");
            veh.push_back(MG.obj);
            known = true;
        }
        last_obj = MG.obj; last_piv = MG.piv;
        bool v = known && MG.mounted;
        if (v != g_vehicle) logf("mohaa: %s", v ? "sul veicolo: mira con la mano sospesa" : "sceso dal veicolo: mira con la mano");
        g_vehicle = v;
        if (known) { MG.obj = nullptr; MG.mounted = false; }
    }
    if (g_mg_grace > 0) g_mg_grace--;
    if (MG.lim_obj && (!MG.mounted || MG.obj != MG.lim_obj)) mg_restore_limits();
    if (MG.mounted != was_mounted) {
        g_mg_grace = 45;
        logf("mohaa: mitragliatrice: %s (perno %.0f %.0f %.0f, imbardata %.1f, centro %.0f +-%.0f, beccheggio %.0f..%.0f)",
             MG.mounted ? "saliti" : "scesi", MG.piv.x, MG.piv.y, MG.piv.z, MG.yaw, MG.yaw_c, MG.yaw_max, MG.p_up, MG.p_dn);
        MG.grabbed = false; MG.cal_mask = -1; MG.have_tgt = false; MG.open_since = 0;
        if (!MG.mounted) MG.have_grab = false;
        MG.have_pre = false;
        if (MG.mounted && !MG.have_grab && MG.pre_n) {
            // salita senza le maniglie (impugnatura destra = "usa"): si resta dove si era lo stesso
            for (int k = 0; k < 16 && k < MG.pre_n; k++) {
                const MGState::Pre& e = MG.pre[(MG.pre_n - 1 - k) % 16];
                if (e.obj != MG.obj || g_frame_no - e.frame > 40) break;
                MG.grab_piv = e.piv; MG.grab_yaw = e.yaw; MG.grab_pitch = e.pitch; MG.have_pre = true;
                if (g_frame_no - e.frame >= 10) break;
            }
            if (MG.have_pre)
                logf("mohaa: mitragliatrice: salita con \"usa\": resto dove ero (arma a %.1f %.1f gradi, perno a %.2f %.2f %.2f m)",
                     MG.grab_yaw, MG.grab_pitch, MG.grab_piv.x, MG.grab_piv.y, MG.grab_piv.z);
        }
        if (MG.phase == 3 && MG.mounted) MG.phase = 0;
        if (MG.phase >= 4 && !MG.mounted) MG.phase = 0;
        // .30 della jeep: ci mette il gioco (script del livello, anche quando riparte dopo la morte). Da morti i passi
        // veri e la compensazione della discesa spostano il riferimento del visore (sessione dell'utente 12/12: 1,32 m
        // e 6,18 m), e risaliti il corpo restava li': "quando il livello riparte non mi mette nella posizione
        // corretta" (tests\copia_jeep_morte_20261212). Ricentro: tu davanti alle maniglie, guardando dove guarda l'arma
        if (MG.mounted && MG.veh) g_veh_reset = true;
    }
    MG.nearby = MG.obj && !MG.mounted && A.active;
    {
        // discesa: il gioco rimette il soldato in un suo punto (finestra della prima missione: 0,4 m di lato rispetto a
        // dove si era). Si resta dove si era: il riferimento del visore si sposta di quanto e' saltato il corpo (come
        // i passi veri); poi, se la testa e' lontana dal soldato, i passi veri lo portano li'.
        // (il salto puo' durare piu' fotogrammi: per 90 fotogrammi si riporta la testa nel punto del mondo in cui era
        // all'ultimo fotogramma da saliti; passi veri fermi intanto)
        static vm::Vec3 head0{};
        static float tot = 0;
        static bool have0 = false;
        int& dism = g_mg_dism;
        float hq[4], hp[3];
        bool hok = g_have_view && st::head_pose(hq, hp);
        if (MG.mounted) { if (hok) { head0 = body_to_world(hp, true); have0 = true; } dism = 0; tot = 0; }
        // (non se la "discesa" e' la mitragliatrice riconosciuta come su un veicolo in movimento: camion di m1l1 caricando
        // un salvataggio, il gioco non si e' mosso ma il riferimento veniva spostato di 2,76 m e si finiva fuori dal
        // camion, prova dell'utente 12/12, tests\fur10)
        else if (was_mounted && have0 && !g_vehicle) dism = 90;   // 30 lasciavano 2-3 cm: la vista si assesta dopo (tests\mgz5)
        // camminando con la levetta lo spostamento e' tuo, non del gioco: compensarlo teneva la testa ferma mentre il
        // personaggio andava avanti, e finita la compensazione i passi veri lo riportavano indietro fin dove era la
        // testa (prova dell'utente: scendendo le scale dopo la mitragliatrice "andava in orizzontale" per qualche
        // secondo; tests\mgd1: 3,84 m compensati, poi 1,7 m indietro). Il salto del gioco e' nei primi fotogrammi.
        if (!MG.mounted && dism > 0 && dism <= 80 && g_hand_ok[0] &&
            (fabsf(g_hand[0].stick_x) > 0.2f || fabsf(g_hand[0].stick_y) > 0.2f)) {
            logf("mohaa: mitragliatrice: cammini: compensazione della discesa finita (%.2f m)", tot);
            dism = 0; have0 = false;
        }
        if (!MG.mounted && dism > 0 && hok) {
            vm::Vec3 h = body_to_world(hp, true);
            vm::Vec3 d = world_dir_to_body(v3sub(h, head0));
            float upm_ = cfg().vr_units_per_meter;
            float dx = d.x / upm_, dz = d.z / upm_, ml = sqrtf(dx * dx + dz * dz);
            if (ml > 0.002f && ml < 3.0f) { st::shift_reference(dx, dz); tot += ml; }
            if (--dism == 0) {
                have0 = false;
                if (tot > 0.01f) logf("mohaa: mitragliatrice: scendendo il gioco mi ha spostato di %.2f m: resto dove ero", tot);
            }
        }
    }
    if (MG.obj && !MG.mounted && g_have_view) {
        MGState::Pre& e = MG.pre[MG.pre_n % 16];
        e.obj = MG.obj; e.frame = g_frame_no; e.piv = world_to_body(MG.piv); e.yaw = MG.yaw; e.pitch = MG.pitch;
        MG.pre_n++;
    }
    if (!A.active) return;
    bool sq[2] = {g_hand_ok[0] && g_hand[0].squeeze > 0.5f, g_hand_ok[1] && g_hand[1].squeeze > 0.5f};
    if (MG.mounted) {
        // da saliti il gioco porta la telecamera dietro l'arma e la fa girare attorno al perno con l'arma: il corpo si
        // sposta (MG.off) perche' il perno resti fermo davanti a te, come una mitragliatrice vera (e il mondo con lui).
        // Nei primi fotogrammi (il gioco porta l'arma in orizzontale) il perno si mette dove le maniglie restano nelle
        // mani che le hanno prese
        ++MG.mount_frames;
        {
            // .30 della jeep fissa nello spazio della jeep (l'utente: "la mitragliatrice non e' fissa nello spazio
            // locale della jeep"): quando la jeep curva girano con lei il corpo e la direzione dell'arma. L'imbardata
            // del mezzo arriva a scatti (20 volte al secondo): filtrata
            static float vy = 0;
            static bool have = false;
            // salita o livello ricaricato da saliti (dopo la morte il gioco ti rimette sulla jeep con la vista dove
            // guardava il morto, e il filtro qui sotto ripartiva dall'imbardata di prima: "al riavvio mi ha messo in un
            // posto sbagliato nello spazio locale della jeep", tests\copia_jeep_morte2_20261212): corpo e arma dritti
            // come la jeep, mani da riprendere, ricentro
            if (g_veh_reset && MG.veh && MG.have_veh_yaw && A.init) {
                g_veh_reset = false;
                logf("mohaa: mitragliatrice del mezzo: corpo e arma dritti come la jeep (%.1f gradi; corpo era %.1f), ricentro",
                     MG.veh_yaw, A.body_yaw);
                A.body_yaw = wrap180(MG.veh_yaw);
                MG.yaw = A.body_yaw; MG.pitch = 0;
                MG.have_tgt = false; MG.grabbed = false; MG.have_grab = false; MG.have_pre = false;
                MG.mount_frames = 1;
                MG.ring = 0;
                have = false;
                st::recenter();
            }
            // (dopo il ricentro della salita: ripresa dopo la morte dall'autosave all'inizio della scena, i due nello stesso
            // fotogramma, e il ricentro annullava il giro verso la telecamera)
            // scena di un'altra telecamera (collinetta di t2l2: si guarda il camion dal basso che salta dal burrone):
            // all'inizio ti si gira verso dove guarda la telecamera del gioco; durante l'anello resta fermo; alla fine
            // corpo e arma dritti come la jeep e ricentro (l'utente 25/12: guardando verso il camion durante la scena,
            // l'anello seguiva il visore e alla ripresa la mitragliatrice era "completamente sbagliata")
            static bool was_cine = false;
            if (MG.veh && MG.cine != was_cine) {
                float hq[4], hp[3];
                if (MG.cine && A.init && g_have_view && st::head_pose(hq, hp)) {
                    vm::Vec3 hf = vm::qrot(vm::Quat{hq[0], hq[1], hq[2], hq[3]}, {0, 0, 1});
                    float a = hf.x * hf.x + hf.z * hf.z > 1e-4f ? atan2f(hf.x, hf.z) * DEG : 0.0f;
                    ViewAxes va = axes_of(g_view);
                    logf("mohaa: mitragliatrice del mezzo: scena con un'altra telecamera, ti giro verso di lei (imbardata %.1f, beccheggio %.1f; corpo era %.1f)",
                         va.yaw, va.pitch, A.body_yaw);
                    A.body_yaw = wrap180(va.yaw + a);
                } else if (!MG.cine) {
                    logf("mohaa: mitragliatrice del mezzo: fine della scena, corpo e arma rimessi come alla salita");
                    g_veh_reset = true;
                }
                was_cine = MG.cine;
            }
            if (!MG.veh) was_cine = false;
            if (MG.veh && MG.have_veh_yaw) {
                if (!have) { vy = MG.veh_yaw; have = true; }
                float d = wrap180(MG.veh_yaw - vy);
                if (fabsf(d) > 45) { vy = MG.veh_yaw; d = 0; }   // salto: non e' una curva
                float step = 0.2f * d;
                vy = wrap180(vy + step);
                MG.veh_yaw_f = vy;
                if (A.init) A.body_yaw = wrap180(A.body_yaw + step);
                MG.tgt_yaw = wrap180(MG.tgt_yaw + step);
                MG.want_yaw = wrap180(MG.want_yaw + step);
                static int n = 0;
                if (getenv("PCVR_VT_LOG") && n++ % 45 == 0)
                    logf("mohaa: (vt) jeep %.1f (filtrata %.1f), corpo %.1f, arma voluta %.1f", MG.veh_yaw, vy, A.body_yaw, MG.tgt_yaw);
            } else have = false;
        }
        if (MG.veh) {
            // .30 della jeep su un anello attorno a te (l'utente: "che possa ruotare attorno all'up del player sempre
            // comportandosi come se fosse su un perno, la rotazione e' controllata dal visore"): il perno gira attorno
            // al tuo asse verticale (origine del corpo) seguendo l'imbardata del visore, e con lui la direzione
            // dell'arma; le mani la girano attorno al perno come prima. Il mondo resta fermo
            float hq[4], hp[3];
            if (MG.mount_frames <= 1) MG.ring = 0;
            if (st::head_pose(hq, hp)) {
                // centro dell'anello sulla testa: spostandoti nella jeep (anche di un passo) l'arma gira attorno a dove
                // sei ora, non attorno al punto di partenza (l'utente, 12/12)
                if (MG.mount_frames <= 1) { MG.hc_x = hp[0]; MG.hc_z = hp[2]; }
                // (provato a fermarlo sparando e a seguire solo oltre 8 cm: tolto su richiesta dell'utente, 12/12)
                MG.hc_x += 0.3f * (hp[0] - MG.hc_x); MG.hc_z += 0.3f * (hp[2] - MG.hc_z);
                vm::Vec3 hf = vm::qrot(vm::Quat{hq[0], hq[1], hq[2], hq[3]}, {0, 0, 1});
                // opzione "levetta sinistra" (l'utente 12/12: "comandare la rotazione con lo stick sinistro invece che
                // col visore"): il visore non muove l'anello; la levetta gira te e l'arma insieme nella jeep (come la
                // rotazione continua: l'arma resta davanti, non serve girarsi davvero); a destra = verso destra
                static LARGE_INTEGER tprev{};
                LARGE_INTEGER tnow, tfr;
                QueryPerformanceCounter(&tnow); QueryPerformanceFrequency(&tfr);
                float rdt = tprev.QuadPart ? (float)(tnow.QuadPart - tprev.QuadPart) / tfr.QuadPart : 0.0f;
                tprev = tnow;
                if (rdt > 0.1f) rdt = 0.1f;
                float sstep = 0;
                if (C.mg_jeep_stick && g_hand_ok[0] && MG.mount_frames > 1) sstep = dz(g_hand[0].stick_x) * C.mg_jeep_speed * rdt;
                if (C.mg_jeep_stick || hf.x * hf.x + hf.z * hf.z > 0.1f) {   // visore: non guardando dritto in alto o in basso
                    float a = hf.x * hf.x + hf.z * hf.z > 1e-4f ? atan2f(hf.x, hf.z) * DEG : MG.ring;
                    // (provato a fermarlo sparando, richiesta dell'utente 12/12: "bloccare la rotazione mentre si spara
                    // non va bene", tolto)
                    bool firing = (g_hand_ok[0] && g_hand[0].trigger > 0.5f) || (g_hand_ok[1] && g_hand[1].trigger > 0.5f);
                    float step = C.mg_jeep_stick || MG.cine ? 0.0f : 0.2f * wrap180(a - MG.ring);   // visore: filtro leggero (fermo nelle scene)
                    if (sstep != 0 && A.init) {
                        A.body_yaw = wrap180(A.body_yaw - sstep);
                        MG.tgt_yaw = wrap180(MG.tgt_yaw - sstep);
                        MG.want_yaw = wrap180(MG.want_yaw - sstep);
                        K.turning = fabsf(dz(g_hand[0].stick_x));
                    }
                    MG.ring = wrap180(MG.ring + step);
                    MG.tgt_yaw = wrap180(MG.tgt_yaw - step);
                    MG.want_yaw = wrap180(MG.want_yaw - step);
                    MG.sm_th = wrap180(MG.sm_th + step);
                    // controllo sempre acceso: arma fuori posto per piu' di mezzo secondo -> tutto nel log (una volta
                    // ogni 3 s), per capire i casi visti dall'utente ("a un certo punto era posizionata male")
                    {
                        static int bad = 0;
                        static ULONGLONG last = 0;
                        ViewAxes va = axes_of(g_view);
                        float e_aim = fabsf(wrap180(MG.tgt_yaw - va.yaw)) + fabsf(MG.tgt_pitch - va.pitch);
                        float e_ring = C.mg_jeep_stick ? 0 : fabsf(wrap180(a - MG.ring));
                        float pd = sqrtf((MG.piv_anchor.x - MG.hc_x) * (MG.piv_anchor.x - MG.hc_x) +
                                         (MG.piv_anchor.z - MG.hc_z) * (MG.piv_anchor.z - MG.hc_z));
                        float eh = 0;
                        if (MG.grabbed)
                            for (int i = 0; i < 2; i++)
                                if (g_hand_ok[i] && g_hand[i].squeeze > 0.5f)
                                    eh = (std::max)(eh, v3len(v3sub(vm::Vec3{g_hand[i].p[0], g_hand[i].p[1], g_hand[i].p[2]}, MG.zone[i])));
                        bool b = e_aim > 15 || e_ring > 20 || fabsf(pd - 1.2f) > 0.3f || eh > 0.25f;
                        bad = b ? bad + 1 : 0;
                        {   // PCVR_VT_LOG=5: stato ogni 15 fotogrammi (prova lunga)
                            const char* vl = getenv("PCVR_VT_LOG");
                            static int m5 = 0;
                            if (vl && vl[0] == '5' && m5++ % 15 == 0)
                                logf("mohaa: (vt5) visore %.1f anello %.1f | arma-anello %.1f | mira-vista %.1f | perno-centro %.2f | "
                                     "centro %.2f %.2f testa %.2f %.2f | mani-maniglie %.2f presa %d sparo %d | corpo-jeep %.1f | "
                                     "mira %.1f %.1f vista %.1f %.1f | saliti %d | jeep %.2f %.2f %.2f scritto %.2f %.2f",
                                     a, MG.ring, wrap180(A.body_yaw - MG.ring - MG.tgt_yaw), e_aim, pd, MG.hc_x, MG.hc_z, hp[0],
                                     hp[2], eh, MG.grabbed ? 1 : 0, firing ? 1 : 0, wrap180(A.body_yaw - MG.veh_yaw), MG.tgt_yaw,
                                     MG.tgt_pitch, va.yaw, va.pitch, MG.mount_frames, MG.veh_ang[0], MG.veh_ang[1], MG.veh_ang[2],
                                     MG.wr_y, MG.wr_p);
                        }
                        if (bad > 45 && GetTickCount64() - last > 3000) {
                            last = GetTickCount64();
                            logf("mohaa: mitragliatrice del mezzo FUORI POSTO: mira-vista %.1f gradi, visore %.1f anello %.1f, "
                                 "perno-centro %.2f m (centro %.2f %.2f, testa %.2f %.2f %.2f), mani-maniglie %.2f m, presa %d, "
                                 "corpo %.1f jeep %.1f mira %.1f %.1f vista %.1f %.1f, saliti da %d fotogrammi",
                                 e_aim, a, MG.ring, pd, MG.hc_x, MG.hc_z, hp[0], hp[1], hp[2], eh, MG.grabbed ? 1 : 0,
                                 A.body_yaw, MG.veh_yaw, MG.tgt_yaw, MG.tgt_pitch, va.yaw, va.pitch, MG.mount_frames);
                        }
                    }
                    {   // PCVR_VT_LOG=4: posizioni nello spazio della jeep ogni 10 fotogrammi
                        const char* vl = getenv("PCVR_VT_LOG");
                        static int m = 0;
                        if (vl && vl[0] == '4' && m++ % 10 == 0) {
                            float jy = MG.veh_yaw * RAD, cj = cosf(jy), sj = sinf(jy);
                            auto loc = [&](vm::Vec3 w) {   // mondo -> jeep (avanti, sinistra, su), unita'
                                vm::Vec3 d = v3sub(w, MG.veh_org);
                                return vm::Vec3{d.x * cj + d.y * sj, -d.x * sj + d.y * cj, d.z};
                            };
                            vm::Vec3 cl = loc(cam_pos(g_view)), pl = loc(MG.piv), ml = loc(MG.muzzle_w);
                            vm::Vec3 hw = body_to_world(hp, true), hl = loc(hw);
                            logf("mohaa: (vt) jeep: telecamera %.1f %.1f %.1f, perno %.1f %.1f %.1f, testa %.1f %.1f %.1f, bocca %.1f %.1f %.1f, "
                                 "off %.1f %.1f %.1f, corpo-jeep %.1f, sparo %d",
                                 cl.x, cl.y, cl.z, pl.x, pl.y, pl.z, hl.x, hl.y, hl.z, ml.x, ml.y, ml.z, MG.off.x, MG.off.y, MG.off.z,
                                 wrap180(A.body_yaw - MG.veh_yaw), firing ? 1 : 0);
                        }
                    }
                    static int n = 0;
                    if (getenv("PCVR_VT_LOG") && n++ % 45 == 0)
                        logf("mohaa: (vt) anello: visore %.1f, perno %.1f gradi attorno a te; centro %.2f %.2f, perno nel corpo %.2f %.2f %.2f",
                             a, MG.ring, MG.hc_x, MG.hc_z, MG.piv_anchor.x, MG.piv_anchor.y, MG.piv_anchor.z);
                }
            }
        }
        MG.anchor_live = false;
        MG.off = vm::Vec3{0, 0, 0};
        vm::Vec3 raw = world_to_body(MG.piv);
        if (MG.veh) raw = v3sub(raw, MG.tilt_d);   // (anello orizzontale; l'inclinazione si rimette sotto)
        if (MG.veh) {
            // perno nel corpo: fermo (preso nei primi fotogrammi) e girato dell'anello attorno all'asse verticale
            float cr = cosf(MG.ring_piv * RAD), sr = sinf(MG.ring_piv * RAD);   // quello di MG.piv (raw)
            // (relativo al centro dell'anello = testa di quel fotogramma)
            float rx = raw.x - MG.hc_px, rz = raw.z - MG.hc_pz;
            // il perno fermo si prende come con la jeep in piano: senza la parte dell'inclinazione che sposta il mondo.
            // Preso alla fine della scena della collinetta (jeep ferma a 14 gradi) la conteneva, e restava per sempre:
            // occhi 19 unita' indietro e maniglie 24 avanti nella jeep, cubi a 73 cm dalle mani (l'utente 25/12: "la
            // mitragliatrice si e' allontanata e non riuscivo piu' a raggiungere i cubi"; sh_post9/10)
            if (MG.mount_frames <= 20) {
                vm::Vec3 r0 = v3sub(world_to_body(v3sub(MG.piv, MG.tilt_x)), MG.tilt_d);
                float rx0 = r0.x - MG.hc_px, rz0 = r0.z - MG.hc_pz;
                MG.anchor0 = vm::Vec3{rx0 * cr - rz0 * sr, r0.y, rx0 * sr + rz0 * cr};
            }
            const vm::Vec3& a0 = MG.anchor0;
            MG.piv_anchor = vm::Vec3{MG.hc_px + a0.x * cr + a0.z * sr, a0.y, MG.hc_pz - a0.x * sr + a0.z * cr};
            MG.piv_anchor = v3add(MG.piv_anchor, MG.tilt_d);
            raw = v3add(raw, MG.tilt_d);
            if (MG.mount_frames > 20) { MG.off = v3scale(v3sub(MG.piv_anchor, raw), upm); MG.anchor_live = true; }
        } else
        // presa con le mani: si resta esattamente dove si era (l'utente): il perno resta nel punto del corpo in cui era
        // quando si sono strette le maniglie, qualunque posto dia il gioco alla telecamera. Prima le maniglie venivano
        // portate nelle mani: con l'arma inclinata il mondo si spostava (sollevati da terra, prova delle 22:34)
        if (MG.have_grab || MG.have_pre) {
            MG.piv_anchor = MG.grab_piv;
            MG.off = v3scale(v3sub(MG.piv_anchor, raw), upm);
            MG.anchor_live = true;
        } else if (MG.mount_frames <= 20) {
            MG.piv_anchor = raw;
        } else { MG.off = v3scale(v3sub(MG.piv_anchor, raw), upm); MG.anchor_live = true; }
    } else { MG.mount_frames = 0; MG.off = vm::Vec3{0, 0, 0}; MG.anchor_live = false; MG.corr_ok = MG.corr_bad = false; }
    mg_zones();
    static bool was_near = false;
    static int n_zlog = 0;
    if (MG.nearby != was_near || (MG.nearby && getenv("PCVR_MG_LOG") && ++n_zlog % 60 == 0))
        logf("mohaa: mitragliatrice %s: cubi a sinistra %.2f %.2f %.2f, a destra %.2f %.2f %.2f (mani %d %d)",
             MG.nearby ? "vicina" : "lontana", MG.zone[0].x, MG.zone[0].y, MG.zone[0].z, MG.zone[1].x, MG.zone[1].y,
             MG.zone[1].z, MG.in_zone[0], MG.in_zone[1]);
    was_near = MG.nearby;
    // salita: le due mani nei cubi con le impugnature strette (dal momento in cui ci sono tutte e due)
    bool both = MG.nearby && sq[0] && sq[1] && MG.in_zone[0] && MG.in_zone[1];
    if (both && !MG.both_prev && MG.phase == 0) {
        MG.phase = 1; MG.frames = 0; MG.use_try = 0;
        MG.grab_mid = v3scale(v3add(vm::Vec3{g_hand[0].p[0], g_hand[0].p[1], g_hand[0].p[2]},
                                    vm::Vec3{g_hand[1].p[0], g_hand[1].p[1], g_hand[1].p[2]}), 0.5f);
        MG.have_grab = true;
        MG.grab_piv = world_to_body(MG.piv);
        MG.grab_yaw = MG.yaw; MG.grab_pitch = MG.pitch;
        logf("mohaa: mitragliatrice: mani sulle maniglie, salgo (arma a %.1f %.1f gradi, perno a %.2f %.2f %.2f m)", MG.yaw,
             MG.pitch, MG.grab_piv.x, MG.grab_piv.y, MG.grab_piv.z);
    }
    MG.both_prev = both || (MG.both_prev && (sq[0] || sq[1]));   // per riprovare si lasciano le impugnature
    if (MG.phase == 1 || MG.phase == 2) {
        // "usa" va dove guarda il gioco: per qualche fotogramma la vista sull'arma
        vm::Vec3 c = cam_pos(g_view);
        // "usa" del gioco cerca le cose attorno al punto dove arriva una linea di 64 unita' dalla vista: guardando il
        // perno da vicino (al muro) quel punto finiva oltre l'arma e il gioco non la trovava (tests\mgx2). Guardando
        // sotto il perno la linea si ferma sul davanzale vicino all'arma (mgx3 al muro, mgx4 a 1 m); se non basta si
        // riprova piu' in basso e poi sopra
        // tentativi: sotto il perno, fra le maniglie (dove sono le mani), piu' in basso, sopra, lungo la canna. Di lato
        // con l'arma girata (130 gradi, giocatore a 212) il gioco rifiutava tutti e tre i primi (tests\mgw4)
        vm::Vec3 t{MG.piv.x, MG.piv.y, MG.piv.z - 10};
        switch (MG.use_try % 5) {
            case 1: t = v3scale(v3add(MG.zone_w[0], MG.zone_w[1]), 0.5f); break;
            case 2: t.z = MG.piv.z - 30; break;
            case 3: t.z = MG.piv.z + 8; break;
            case 4: t = v3add(MG.piv, v3scale(MG.f, 20)); break;
        }
        vm::Vec3 d = v3sub(t, c);
        MG.look_yaw = atan2f(d.y, d.x) * DEG;
        MG.look_pitch = -atan2f(d.z, sqrtf(d.x * d.x + d.y * d.y)) * DEG;
        MG.look = true;
    }
    MG.frames++;
    if (MG.phase == 1 && MG.frames >= 4) { mg_use(true); MG.phase = 2; MG.frames = 0; }
    else if (MG.phase == 2 && MG.frames >= 3) { mg_use(false); MG.phase = 3; MG.frames = 0; }
    else if (MG.phase == 3 && MG.mounted) MG.phase = 0;
    else if (MG.phase == 5 && !MG.mounted) MG.phase = 0;
    else if (MG.phase == 3 && MG.frames >= (MG.use_try < 4 ? 15 : 45)) {   // il gioco accetta in ~5 fotogrammi
        if (both && ++MG.use_try < 5) {
            logf("mohaa: mitragliatrice: il gioco non ha accettato \"usa\", riprovo guardando altrove (%d)", MG.use_try);
            MG.phase = 1; MG.frames = 0;
        } else {
            logf("mohaa: mitragliatrice: salita non riuscita (il gioco non ha accettato \"usa\")");
            MG.phase = 0;
        }
    } else if (MG.phase == 4 && MG.frames >= 3) { mg_use(false); MG.phase = 5; MG.frames = 0; }
    else if (MG.phase == 5 && MG.frames >= 45) MG.phase = 0;
    if (!MG.mounted) return;

    // da saliti: mani che tengono l'arma (impugnature strette)
    int mask = (sq[0] ? 1 : 0) | (sq[1] ? 2 : 0);
    if (mask == 3) MG.grabbed = true;
    ULONGLONG now = GetTickCount64();
    if (mask == 0 && MG.grabbed) {
        if (!MG.open_since) MG.open_since = now;
        if (now - MG.open_since >= 250 && MG.phase == 0) {
            logf("mohaa: mitragliatrice: mani aperte, scendo");
            mg_use(true); MG.phase = 4; MG.frames = 0; MG.grabbed = false;
        }
    } else MG.open_since = 0;
    // la mira parte dall'arma al momento della salita e resta ferma finche' non la girano le mani: copiarla dall'arma a
    // ogni fotogramma andava in deriva fino ai limiti (alla salita il gioco cambia lo scarto vista - cl.viewangles)
    if (!MG.have_tgt) {
        // presa con le mani: l'arma resta inclinata com'era (poi la muovono le mani); senza: in orizzontale
        bool kept = MG.have_grab || MG.have_pre;
        float off = wrap180((kept ? MG.grab_yaw : MG.yaw) - MG.yaw_c);
        if (MG.yaw_max < 180) off = (std::max)(-MG.yaw_max, (std::min)(MG.yaw_max, off));
        MG.tgt_yaw = wrap180(MG.yaw_c + off);
        MG.tgt_pitch = (std::max)(MG.p_up, (std::min)(MG.p_dn, kept ? MG.grab_pitch : 0.0f));
        if (kept && MG.obj) {
            // l'arma era fuori dai limiti del gioco (a riposo la canna della finestra e' a -69 gradi, il gioco la tiene
            // fra -45 e +45): alla salita scattava di 24 gradi e le maniglie finivano 35 cm lontano dalle mani (mgr1).
            // Si allargano i limiti di questa arma quanto basta per lasciarla dov'e'
            float gp = MG.grab_pitch, gy = wrap180(MG.grab_yaw - MG.yaw_c);
            float up = (std::min)(MG.p_up, gp - 1), dn = (std::max)(MG.p_dn, gp + 1);
            float ym = MG.yaw_max < 180 ? (std::max)(MG.yaw_max, fabsf(gy) + 1) : MG.yaw_max;
            if (up != MG.p_up || dn != MG.p_dn || ym != MG.yaw_max) {
                MG.lim_obj = MG.obj; MG.lim_up = MG.p_up; MG.lim_dn = MG.p_dn; MG.lim_ymax = MG.yaw_max;
                mg_write_limits(up, dn, ym);
                logf("mohaa: mitragliatrice: arma fuori dai limiti del gioco (%.1f %.1f): limiti allargati a %.0f..%.0f, +-%.0f",
                     MG.grab_yaw, gp, up, dn, ym);
                MG.p_up = up; MG.p_dn = dn; MG.yaw_max = ym;
                MG.tgt_yaw = MG.grab_yaw; MG.tgt_pitch = gp;
            }
            MG.want_yaw = MG.grab_yaw; MG.want_pitch = gp;
        }
        MG.have_tgt = true;
    }
    if (MG.lim_obj == MG.obj && MG.lim_obj && MG.mount_frames > 30) {
        // limiti allargati: si stringono verso quelli del gioco man mano che le mani riportano l'arma dentro (dalla
        // direzione voluta dalle mani, non dagli angoli dell'arma, che oscillano di un grado attorno: con quelli il
        // limite saliva a scatti e l'arma si alzava da sola, tests\mgr3)
        float gy = fabsf(wrap180(MG.want_yaw - MG.yaw_c));
        float up = (std::min)(MG.lim_up, (std::max)(MG.p_up, MG.want_pitch - 2));
        float dn = (std::max)(MG.lim_dn, (std::min)(MG.p_dn, MG.want_pitch + 2));
        float ym = MG.lim_ymax < 180 ? (std::max)(MG.lim_ymax, (std::min)(MG.yaw_max, gy + 2)) : MG.lim_ymax;
        if (up != MG.p_up || dn != MG.p_dn || ym != MG.yaw_max) {
            mg_write_limits(up, dn, ym);
            MG.p_up = up; MG.p_dn = dn; MG.yaw_max = ym;
        }
        if (up == MG.lim_up && dn == MG.lim_dn && ym == MG.lim_ymax) {
            logf("mohaa: mitragliatrice: arma di nuovo nei limiti del gioco");
            MG.lim_obj = nullptr;
        }
    }
    if (MG.have_grab && MG.cal_mask == -1 && mask == 3) {
        // le mani hanno preso le maniglie con l'arma in quella posa: da subito la muovono loro (prima si aspettavano 20
        // fotogrammi e la taratura si faceva sull'arma gia' scattata)
        float th0 = wrap180(A.body_yaw - MG.tgt_yaw), al0 = -MG.tgt_pitch;
        vm::Vec3 v0 = v3sub(MG.grab_mid, v3sub(MG.piv_anchor, MG.veh ? MG.tilt_d : vm::Vec3{0, 0, 0}));
        float l0 = v3len(v0);
        if (l0 > 0.05f) {
            v0 = v3scale(v0, 1.0f / l0);
            float st = sinf(th0 * RAD), ct = cosf(th0 * RAD), sa = sinf(al0 * RAD), ca = cosf(al0 * RAD);
            vm::Vec3 fh{st, 0, ct};
            vm::Vec3 f{fh.x * ca, sa, fh.z * ca}, r{ct, 0, -st}, u{-fh.x * sa, ca, -fh.z * sa};
            MG.loc = vm::Vec3{dot(v0, f), dot(v0, r), dot(v0, u)};
            MG.sm_th = th0; MG.sm_al = al0;
            MG.cal_mask = 3;
            mg_cal_line(th0);
        }
    }
    if (mask == 0 || (MG.mount_frames <= 20 && MG.cal_mask != 3)) { MG.cal_mask = mask == 0 ? 0 : -1; return; }
    vm::Vec3 g{0, 0, 0};
    int nh = 0;
    for (int i = 0; i < 2; i++)
        if (mask & (1 << i)) { g = v3add(g, vm::Vec3{g_hand[i].p[0], g_hand[i].p[1], g_hand[i].p[2]}); nh++; }
    g = v3scale(g, 1.0f / nh);
    // l'arma gira attorno al perno: le mani (rispetto al perno) sono un punto fisso dell'arma, ricavato alla presa.
    // Rotazione rigida esatta: l'imbardata dalla componente laterale, poi il beccheggio nel piano verticale della canna
    // .30 della jeep: perno senza lo spostamento per l'inclinazione della jeep (la mira e' nel sistema della jeep: con il
    // perno inclinato le mani ferme giravano l'arma di 20-40 gradi sulle pendenze, sh_pendenze2)
    vm::Vec3 v = v3sub(g, v3sub(MG.piv_anchor, MG.veh ? MG.tilt_d : vm::Vec3{0, 0, 0}));
    float vl = v3len(v);
    if (vl < 0.05f) return;
    v = v3scale(v, 1.0f / vl);
    auto axes = [](float th, float al, vm::Vec3& f, vm::Vec3& r, vm::Vec3& u) {   // gradi, corpo: + destra, + su
        float st = sinf(th * RAD), ct = cosf(th * RAD), sa = sinf(al * RAD), ca = cosf(al * RAD);
        vm::Vec3 fh{st, 0, ct};
        f = vm::Vec3{fh.x * ca, sa, fh.z * ca};
        r = vm::Vec3{ct, 0, -st};
        u = vm::Vec3{-fh.x * sa, ca, -fh.z * sa};
    };
    if (mask != MG.cal_mask) {   // taratura: l'arma resta dov'e', da qui si muove con le mani
        MG.cal_mask = mask;
        vm::Vec3 f, r, u;
        axes(wrap180(A.body_yaw - MG.tgt_yaw), -MG.tgt_pitch, f, r, u);
        MG.loc = vm::Vec3{dot(v, f), dot(v, r), dot(v, u)};
        MG.sm_th = wrap180(A.body_yaw - MG.tgt_yaw); MG.sm_al = -MG.tgt_pitch;
        if (mask == 3) mg_cal_line(MG.sm_th); else MG.have_line = false;
        return;
    }
    // imbardata dalla posizione delle mani attorno al perno; con l'arma quasi verticale (questa sta a -69 gradi) le mani
    // finiscono sotto il perno e da li' l'imbardata non si ricava: il calcolo si fermava e l'arma saltava di 40 gradi
    // appena le mani ne uscivano (tests\mgz1). La linea fra le due mani (maniglie ai due lati) da' l'imbardata sempre:
    // la si usa tanto piu' quanto piu' le mani sono vicine alla verticale del perno
    float rho = sqrtf(v.x * v.x + v.z * v.z) * vl;   // metri
    float th = MG.sm_th;
    bool have_pos = rho > 0.03f;
    if (have_pos) {
        float sn = (std::max)(-1.0f, (std::min)(1.0f, MG.loc.y * vl / rho));
        // due soluzioni (le mani stanno dietro il perno): quella vicina alla direzione di prima
        float phi = atan2f(v.x, v.z) * DEG, as = asinf(sn) * DEG;
        float th1 = wrap180(phi - as), th2 = wrap180(phi - (180.0f - as));
        th = fabsf(wrap180(th1 - MG.sm_th)) <= fabsf(wrap180(th2 - MG.sm_th)) ? th1 : th2;
    }
    float thl;
    if (mask == 3 && MG.have_line && mg_line_th(thl)) {
        float wpos = have_pos ? (std::max)(0.0f, (std::min)(1.0f, (rho - 0.10f) / 0.15f)) : 0.0f;
        th = wrap180(thl + wpos * wrap180(th - thl));
    } else if (!have_pos) return;
    float a = v.x * sinf(th * RAD) + v.z * cosf(th * RAD);
    float al = wrap180((atan2f(v.y, a) - atan2f(MG.loc.z, MG.loc.x)) * DEG);
    // filtro leggero contro il tremolio delle mani
    th = MG.sm_th + 0.5f * wrap180(th - MG.sm_th);
    al = MG.sm_al + 0.5f * (al - MG.sm_al);
    MG.sm_th = th; MG.sm_al = al;
    float ty = wrap180(A.body_yaw - th), tp = -al;
    MG.want_yaw = ty; MG.want_pitch = tp;
    // limiti dell'arma (oltre la vista del gioco non seguirebbe e la mira si sospenderebbe)
    float off = wrap180(ty - MG.yaw_c);
    if (MG.yaw_max < 180) off = (std::max)(-MG.yaw_max, (std::min)(MG.yaw_max, off));
    MG.tgt_yaw = wrap180(MG.yaw_c + off);
    MG.tgt_pitch = (std::max)(MG.p_up, (std::min)(MG.p_dn, tp));
    static int n_log = 0;
    if (getenv("PCVR_MG_LOG") && (n_log % 10) == 0) {
        float dl = v3len(v3sub(vm::Vec3{g_hand[0].p[0], g_hand[0].p[1], g_hand[0].p[2]}, MG.zone[0]));
        float dr = v3len(v3sub(vm::Vec3{g_hand[1].p[0], g_hand[1].p[1], g_hand[1].p[2]}, MG.zone[1]));
        logf("mohaa: (mg) maniglie disegnate dalle mani: sinistra %.1f cm, destra %.1f cm", dl * 100, dr * 100);
    }
    if (getenv("PCVR_MG_LOG") && (n_log++ % (getenv("PCVR_MG_LOG")[0] == '2' ? 1 : 10)) == 0)
        logf("mohaa: (mg) mani %d a %.2f %.2f %.2f dal perno -> mira %.1f %.1f, arma %.1f %.1f, corpo spostato %.2f %.2f %.2f m",
             mask, v.x * vl, v.y * vl, v.z * vl, MG.tgt_yaw, MG.tgt_pitch, MG.yaw, MG.pitch, MG.off.x / upm, MG.off.y / upm, MG.off.z / upm);
}

bool mg_aim(float& yaw, float& pitch) {
    if (!C.mg_hands) return false;
    if (MG.look) { yaw = MG.look_yaw; pitch = MG.look_pitch; return true; }
    if (!MG.mounted || !MG.have_tgt) return false;
    yaw = MG.tgt_yaw; pitch = MG.tgt_pitch;
    return true;
}

// laser della mitragliatrice: dal perno (un po' avanti e in su) lungo gli angoli dell'arma
bool mg_ray(vm::Vec3& o, vm::Vec3& d) {
    if (!mg_mounted() || !g_have_view) return false;
    if (MG.veh && g_frame_no - MG.muzzle_frame <= 2) {   // .30 della jeep: dalla bocca della canna disegnata
        o = world_to_body(MG.muzzle_w);
        d = world_dir_to_body(MG.muzzle_dir);
        static int n = 0;
        if (getenv("PCVR_VT_LOG") && n++ % 200 == 0) {
            vm::Vec3 zm = world_to_body(v3scale(v3add(MG.zone_w[0], MG.zone_w[1]), 0.5f));
            logf("mohaa: (vt) laser da %.2f %.2f %.2f dir %.2f %.2f %.2f; maniglie %.2f %.2f %.2f; perno %.2f %.2f %.2f",
                 o.x, o.y, o.z, d.x, d.y, d.z, zm.x, zm.y, zm.z, world_to_body(MG.piv).x, world_to_body(MG.piv).y,
                 world_to_body(MG.piv).z);
        }
        return true;
    }
    float upm = cfg().vr_units_per_meter;
    vm::Vec3 w{MG.piv.x + (MG.f.x * C.mg_laser[0] + MG.u.x * C.mg_laser[1]) * upm,
               MG.piv.y + (MG.f.y * C.mg_laser[0] + MG.u.y * C.mg_laser[1]) * upm,
               MG.piv.z + (MG.f.z * C.mg_laser[0] + MG.u.z * C.mg_laser[1]) * upm};
    o = world_to_body(w);
    d = world_dir_to_body(MG.f);
    return true;
}

// le impugnature sulle maniglie (o sull'arma) non mandano "usa" e non aprono il livello alternativo; da saliti niente
// cambio d'arma con la levetta destra
void mg_controls(bool* in) {
    if (!C.mg_hands) return;
    if (MG.mounted) {
        in[L_GRIP] = in[R_GRIP] = false;
        in[R_UP] = in[R_DOWN] = in[R_LEFT] = in[R_RIGHT] = false;
        return;
    }
    if (MG.nearby) {
        if (MG.in_zone[1] || MG.phase) in[R_GRIP] = false;
        if (MG.in_zone[0] || MG.phase) in[L_GRIP] = false;
    }
}

void draw_sh_handle(IDirect3DDevice9* dev, const float view[16], const float proj[16]) {
    if (!SG.on) return;
    float upm = cfg().vr_units_per_meter, h = C.mg_zone[3] * 0.5f;
    struct V { float x, y, z; DWORD col; };
    V v[24];
    int n = 0;
    DWORD col = SG.in[0] || SG.in[1] ? 0xFF00FF30 : 0xE0FFD000;   // giallo; verde con la mano dentro
    auto P = [&](int sx, int sy, int sz) {
        return V{(SG.zone.x + sx * h) * upm, (SG.zone.y + sy * h) * upm, (SG.zone.z + sz * h) * upm, col};
    };
    for (int a = 0; a < 3; a++)
        for (int s1 = -1; s1 <= 1; s1 += 2)
            for (int s2 = -1; s2 <= 1; s2 += 2) {
                int p0[3], p1[3];
                p0[a] = -1; p1[a] = 1;
                p0[(a + 1) % 3] = p1[(a + 1) % 3] = s1;
                p0[(a + 2) % 3] = p1[(a + 2) % 3] = s2;
                v[n++] = P(p0[0], p0[1], p0[2]);
                v[n++] = P(p1[0], p1[1], p1[2]);
            }
    IDirect3DStateBlock9* sb = nullptr;
    if (FAILED(dev->CreateStateBlock(D3DSBT_ALL, &sb))) return;
    D3DMATRIX I = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    dev->SetTransform(D3DTS_WORLD, &I);
    dev->SetTransform(D3DTS_VIEW, (const D3DMATRIX*)view);
    dev->SetTransform(D3DTS_PROJECTION, (const D3DMATRIX*)proj);
    dev->SetVertexShader(nullptr);
    dev->SetPixelShader(nullptr);
    dev->SetFVF(D3DFVF_XYZ | D3DFVF_DIFFUSE);
    dev->SetTexture(0, nullptr);
    dev->SetTexture(1, nullptr);
    dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
    dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_DIFFUSE);
    dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
    dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_DIFFUSE);
    dev->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
    dev->SetRenderState(D3DRS_ZENABLE, FALSE);
    dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
    dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
    dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
    dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    dev->SetRenderState(D3DRS_FOGENABLE, FALSE);
    dev->SetRenderState(D3DRS_LIGHTING, FALSE);
    dev->SetRenderState(D3DRS_STENCILENABLE, FALSE);
    dev->SetRenderState(D3DRS_CLIPPING, TRUE);
    dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
    pcvr::raw_draw_up(dev, D3DPT_LINELIST, n / 2, v, sizeof(V));
    sb->Apply();
    sb->Release();
}

void draw_mg_zones(IDirect3DDevice9* dev, const float view[16], const float proj[16]) {
    // (sulla .30 della jeep anche da saliti: l'utente li vuole vedere, 12/12)
    if (!C.mg_hands || !(MG.nearby || (mg_mounted() && MG.veh)) || !A.active || mg_cine()) return;   // (non nelle scene)
    float upm = cfg().vr_units_per_meter;
    struct V { float x, y, z; DWORD col; };
    V v[2 * 12 * 2 + 16 * 6];
    int n = 0;
    float h = C.mg_zone[3] * 0.5f;
    if (getenv("PCVR_MG_RULER")) {   // prova: un segno ogni 10 cm dietro il perno lungo l'arma (rosso a 0,5 e 1 m)
        vm::Vec3 pv = world_to_body(MG.piv);
        for (int k = 0; k <= 12; k++) {
            vm::Vec3 c = v3sub(pv, v3scale(MG.bx[2], k * 0.1f));
            DWORD col = k % 5 == 0 ? 0xFFFF2020 : 0xFF20FFFF;
            float a = k % 5 == 0 ? 0.04f : 0.02f;
            for (int ax = 0; ax < 3; ax++) {
                vm::Vec3 e = v3scale(MG.bx[ax], a);
                vm::Vec3 p0 = v3sub(c, e), p1 = v3add(c, e);
                v[n++] = V{p0.x * upm, p0.y * upm, p0.z * upm, col};
                v[n++] = V{p1.x * upm, p1.y * upm, p1.z * upm, col};
            }
        }
    }
    for (int i = 0; i < 2; i++) {
        DWORD col = MG.in_zone[i] ? 0xFF00FF30 : 0xE0FFD000;   // giallo; verde vivo con la mano dentro
        vm::Vec3 c = MG.zone[i];
        auto P = [&](int sx, int sy, int sz) {
            vm::Vec3 p = v3add(c, v3add(v3scale(MG.bx[0], sx * h), v3add(v3scale(MG.bx[1], sy * h), v3scale(MG.bx[2], sz * h))));
            return V{p.x * upm, p.y * upm, p.z * upm, col};
        };
        for (int a = 0; a < 3; a++)          // 12 spigoli: 4 per asse
            for (int s1 = -1; s1 <= 1; s1 += 2)
                for (int s2 = -1; s2 <= 1; s2 += 2) {
                    int p0[3], p1[3];
                    p0[a] = -1; p1[a] = 1;
                    p0[(a + 1) % 3] = p1[(a + 1) % 3] = s1;
                    p0[(a + 2) % 3] = p1[(a + 2) % 3] = s2;
                    v[n++] = P(p0[0], p0[1], p0[2]);
                    v[n++] = P(p1[0], p1[1], p1[2]);
                }
    }
    IDirect3DStateBlock9* sb = nullptr;
    if (FAILED(dev->CreateStateBlock(D3DSBT_ALL, &sb))) return;
    D3DMATRIX I = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    dev->SetTransform(D3DTS_WORLD, &I);
    dev->SetTransform(D3DTS_VIEW, (const D3DMATRIX*)view);
    dev->SetTransform(D3DTS_PROJECTION, (const D3DMATRIX*)proj);
    dev->SetVertexShader(nullptr);
    dev->SetPixelShader(nullptr);
    dev->SetFVF(D3DFVF_XYZ | D3DFVF_DIFFUSE);
    dev->SetTexture(0, nullptr);
    dev->SetTexture(1, nullptr);
    dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
    dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_DIFFUSE);
    dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
    dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_DIFFUSE);
    dev->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
    dev->SetRenderState(D3DRS_ZENABLE, FALSE);   // sempre visibili (anche dentro l'arma)
    dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
    dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
    dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
    dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    dev->SetRenderState(D3DRS_FOGENABLE, FALSE);
    dev->SetRenderState(D3DRS_LIGHTING, FALSE);
    dev->SetRenderState(D3DRS_STENCILENABLE, FALSE);
    dev->SetRenderState(D3DRS_CLIPPING, TRUE);
    dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
    pcvr::raw_draw_up(dev, D3DPT_LINELIST, n / 2, v, sizeof(V));
    sb->Apply();
    sb->Release();
}

struct PV { float x, y, z; };
using ProjAttackFn = void*(__cdecl*)(PV, PV, void*, void*, float, float, void*);
ProjAttackFn g_pa_orig = nullptr;

void* __cdecl proj_attack_hook(PV start, PV dir, void* owner, void* model, float frac, float real_speed, void* weap) {
    bool mine = false;
    ULONGLONG now = GetTickCount64();
    __try {
        const char* name = model ? *(const char* const*)model : nullptr;
        int ent = owner ? *(const int*)((const BYTE*)owner + 0x44) : -1;
        mine = C.grenade_throw && GP.have && now - GP.when < 1500 && g_have_view && ent == 0 && name &&
               (strstr(name, "renade") || strstr(name, "granate"));
    } __except (EXCEPTION_EXECUTE_HANDLER) { mine = false; }
    PV st0 = start;
    if (mine) {
        vm::Vec3 w = body_to_world(GP.pos, true);
        start = PV{w.x, w.y, w.z};
    }
    void* proj = g_pa_orig(start, dir, owner, model, frac, real_speed, weap);
    if (!mine || !proj) return proj;
    GP.have = false;
    const float K = sqrtf(406.0f / (9.81f * cfg().vr_units_per_meter));
    vm::Vec3 v = body_to_world(GP.vel, false);
    float* pv = (float*)((BYTE*)proj + 0x8c);
    float gv[3];
    __try {
        memcpy(gv, pv, sizeof gv);
        pv[0] = v.x * K; pv[1] = v.y * K; pv[2] = v.z * K;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return proj; }
    logf("mohaa: granata: parte dalla mano (%.0f %.0f %.0f, il gioco: %.0f %.0f %.0f) a %.0f unita'/s (il gioco: %.0f)",
         start.x, start.y, start.z, st0.x, st0.y, st0.z, sqrtf(pv[0] * pv[0] + pv[1] * pv[1] + pv[2] * pv[2]),
         sqrtf(gv[0] * gv[0] + gv[1] * gv[1] + gv[2] * gv[2]));
    GP.proj = proj; GP.proj_t = now;
    memcpy(GP.proj_o, &start, sizeof GP.proj_o);
    return proj;
}

// aggancio all'inizio di ProjectileAttack: "push -1; push imm32" (7 byte) copiati in un trampolino. Controllato a ogni
// fotogramma come no_spread (gamex86.dll si ricarica a ogni caricamento)
BYTE* g_pa_tramp = nullptr;   // 7 byte originali + salto indietro
int grenade_hook() {
    BYTE*& tramp = g_pa_tramp;
    static int bad_logged = 0;
    HMODULE g = GetModuleHandleA("gamex86.dll");
    if (!g) return 0;
    BYTE* a = (BYTE*)g + 0x176770;
    __try {
        if (a[0] == 0xE9 && a + 5 + *(int32_t*)(a + 1) == (BYTE*)&proj_attack_hook) return g_pa_orig ? 0 : (bad_logged++ ? 0 : -1);   // gia' fatto
        if (!(a[0] == 0x6A && a[1] == 0xFF && a[2] == 0x68 && a[7] == 0x64 && a[8] == 0xA1)) return bad_logged++ ? 0 : -1;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return bad_logged++ ? 0 : -1; }
    if (!tramp) tramp = (BYTE*)VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!tramp) return -1;
    memcpy(tramp, a, 7);
    tramp[7] = 0xE9;
    *(int32_t*)(tramp + 8) = (int32_t)((a + 7) - (tramp + 12));
    FlushInstructionCache(GetCurrentProcess(), tramp, 12);
    g_pa_orig = (ProjAttackFn)tramp;
    DWORD old;
    if (!VirtualProtect(a, 7, PAGE_EXECUTE_READWRITE, &old)) return -1;
    a[0] = 0xE9;
    *(int32_t*)(a + 1) = (int32_t)((BYTE*)&proj_attack_hook - (a + 5));
    a[5] = 0x90; a[6] = 0x90;
    VirtualProtect(a, 7, old, &old);
    FlushInstructionCache(GetCurrentProcess(), a, 7);
    return 1;
}

// Colpo dalla mano (shot_from_hand). Weapon::GetMuzzlePosition (0x31168920) fa partire il colpo dalla bocca dell'arma
// del modello in terza persona verso Player::GunTarget (traccia dagli occhi del soldato, Player+0x708, lungo la vista).
// Con i passi veri la testa puo' essere dove il soldato non arriva (il suo ingombro lo tiene a ~30 cm dai muri;
// bloccato contro la spalletta di una porta: prova dell'utente 12/12/2026, salvataggio quick): il laser andava lungo
// il corridoio, il colpo dal soldato colpiva la spalletta. Ora per l'arma in mano del giocatore (entita' 0) il colpo
// parte dalla bocca dell'arma VR lungo la canna (il laser). Per non sparare da dietro un muro: traccia del gioco
// (G_Trace, 0x310E0A50) dagli occhi del soldato alla testa VR e dalla testa alla bocca; se tocca qualcosa il colpo parte
// da li' (un'unita' prima). Si sostituisce la chiamata in Weapon::Shoot (0x31169734): solo il giocatore, non i nemici.
struct TraceT { int allsolid, startsolid; float fraction; float endpos[3]; float pl[5]; int sflags, shader, contents, ent, loc; void* gent; };
using GTraceFn = TraceT*(__cdecl*)(TraceT*, const float*, const float*, const float*, const float*, void*, int, int, const char*, int);
using GmpFn = void(__thiscall*)(void*, float*, float*, float*, float*, float*);
GmpFn g_gmp_orig = nullptr;
GTraceFn g_gtrace = nullptr;
const float* g_vec_zero = nullptr;
// maschera delle tracce del colpo dalla mano (anche con quella di BulletAttack, 0x42042ba1, il trigger di aa_mira9 blocca)
const int SH_MASK = 0x46001b9b;
struct ShotFromHand { int n = 0; int clipped = 0; int ent_start = 0; TraceT last{}; } SH;

bool sh_trace(void* pass, const vm::Vec3& a, vm::Vec3& b) {   // false = parte nel solido; b accorciato se tocca
    TraceT t{};
    float s[3] = {a.x, a.y, a.z}, e[3] = {b.x, b.y, b.z};
    g_gtrace(&t, s, g_vec_zero, g_vec_zero, e, pass, SH_MASK, 0, "pcvr colpo dalla mano", 0);
    SH.last = t;
    // partenza dentro un'entita' che non e' il mondo (1022; un trigger_multiple attorno agli occhi in Escape from
    // Trondheim, tests\aa_mira9): i proiettili del gioco la attraversano, si ignora anche qui. Nel mondo: no
    if ((t.allsolid || t.startsolid) && t.ent >= 0 && t.ent < 1022) { SH.ent_start++; return true; }
    if (t.allsolid || t.startsolid) return false;
    if (t.fraction < 1) {
        vm::Vec3 d = v3sub(b, a);
        float L = v3len(d);
        float f = L > 0 ? (std::max)(0.0f, t.fraction - 1.0f / L) : 0;
        b = v3add(a, v3scale(d, f));
        SH.clipped++;
    }
    return true;
}

// Spearhead (tests\sh_gar2): Weapon::Shoot chiama GetMuzzlePosition come virtuale (vtable+0x18C, RVA 0x192DC6) con
// gli argomenti (pos, bocca, avanti, destra, su); proprietario dell'arma +0x418, occhi del soldato Player+0x8E8 (in AA
// +0x6FC/+0x708/+0x714, in SH lo stesso gruppo +0x8DC/+0x8E8/+0x8F4: tests\sh_occhi1), G_Trace RVA 0x11FB50 (uguale)
void gmp_after(void* w, float* pos, float* fwd, float* right, float* up);
void __fastcall gmp_hook(void* w, void*, float* pos, float* fwd, float* right, float* up, float* barrel) {
    g_gmp_orig(w, pos, fwd, right, up, barrel);
    gmp_after(w, pos, fwd, right, up);
}
void __fastcall gmp_hook_sh(void* w, void*, float* pos, float* barrel, float* fwd, float* right, float* up) {
    GmpFn orig = nullptr;
    __try { orig = *(GmpFn*)(*(BYTE* const*)w + 0x18C); } __except (EXCEPTION_EXECUTE_HANDLER) { return; }
    orig(w, pos, barrel, fwd, right, up);
    float p0[3] = {0, 0, 0};
    bool same = false;
    __try {
        if (pos) memcpy(p0, pos, sizeof p0);
        same = pos && barrel && fabsf(barrel[0] - p0[0]) < 1 && fabsf(barrel[1] - p0[1]) < 1 && fabsf(barrel[2] - p0[2]) < 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    gmp_after(w, pos, fwd, right, up);
    if (getenv("PCVR_SHOT_LOG")) __try {
        logf("mohaa: (prova) SH bocca: pos gioco %.1f %.1f %.1f, canna %.1f %.1f %.1f, pos ora %.1f %.1f %.1f, telecamera %.1f %.1f %.1f, uguali %d",
             p0[0], p0[1], p0[2], barrel ? barrel[0] : 0, barrel ? barrel[1] : 0, barrel ? barrel[2] : 0, pos[0], pos[1], pos[2],
             cam_pos(g_view).x, cam_pos(g_view).y, cam_pos(g_view).z, same ? 1 : 0);
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    if (same) __try { memcpy(barrel, pos, sizeof p0); } __except (EXCEPTION_EXECUTE_HANDLER) {}
}
void gmp_after(void* w, float* pos, float* fwd, float* right, float* up) {
    if (!C.shot_from_hand || !pos || !g_gtrace) return;
    const bool shg = eng::is_spearhead();
    const char* why = nullptr;
    __try {
        const BYTE* owner = *(const BYTE* const*)((const BYTE*)w + (shg ? 0x418 : 0x3f0));
        if (getenv("PCVR_SHOT_LOG")) logf("mohaa: (prova) GetMuzzlePosition: arma %p proprietario %p +44=%d", w, owner, owner ? *(const int*)(owner + 0x44) : -1);
        if (!owner || *(const int*)(owner + 0x44) != 0) return;   // non e' il giocatore
        float hq[4], hp[3];
        if (!A.active || !g_have_view || !g_hand_ok[1]) why = "mira con la mano non attiva";
        else if (!C.aim_hand) why = "mira con la levetta";
        else if (A.head_aim) why = "nessuna arma in mano";
        else if (TU.active) why = "usa toccando";
        else if (mg_mounted() || g_vehicle || g_veh_turret || g_mg_dism || tank_on() || g_sh_turret) why = "mitragliatrice o mezzo";
        else if (grenade_in_hand()) why = "granata";
        else if (!st::head_pose(hq, hp)) why = "testa non tracciata";
        if (why) {
            if (SH.n++ < 300) logf("mohaa: colpo dalla mano: no (%s), colpo del gioco", why);
            // postazione: da dove e verso dove spara davvero il gioco, rispetto al punto colpito dal laser (l'utente 25/12
            // 23:30: "sparo al veicolo una decina di volte e non lo becco mai", con arma e mani allineate entro 1 grado)
            static int nmg = 0;
            if (mg_mounted() && fwd && nmg < 400) {
                vm::Vec3 bo, bd;
                barrel_ray(bo, bd, nullptr);
                float upm = cfg().vr_units_per_meter, dist = aim_distance();
                float hb[3] = {bo.x + bd.x * dist, bo.y + bd.y * dist, bo.z + bd.z * dist}, ob[3] = {bo.x, bo.y, bo.z},
                      db[3] = {bd.x, bd.y, bd.z};
                vm::Vec3 hit = body_to_world(hb, true), lo = body_to_world(ob, true), ld = v3norm(body_to_world(db, false));
                vm::Vec3 gp{pos[0], pos[1], pos[2]}, gf = v3norm(vm::Vec3{fwd[0], fwd[1], fwd[2]});
                vm::Vec3 tohit = v3sub(hit, gp);
                float th = v3len(tohit), along = dot(tohit, gf);
                float miss = v3len(v3sub(tohit, v3scale(gf, along)));   // distanza del punto del laser dalla linea del colpo
                float ang_dir = acosf((std::max)(-1.0f, (std::min)(1.0f, dot(gf, ld)))) * 57.2958f;
                float ang_hit = th > 1 ? acosf((std::max)(-1.0f, (std::min)(1.0f, along / th))) * 57.2958f : 0;
                vm::Vec3 cp = cam_pos(g_view);
                nmg++;
                logf("mohaa: colpo della postazione: parte da %.0f %.0f %.0f (laser da %.0f %.0f %.0f, telecamera %.0f %.0f %.0f), "
                     "laser a %.1f m; direzione del colpo - laser %.1f gradi, verso il punto del laser %.1f gradi, lo manca di %.2f m",
                     gp.x, gp.y, gp.z, lo.x, lo.y, lo.z, cp.x, cp.y, cp.z, dist, ang_dir, ang_hit, miss / upm);
                // cosa tocca il colpo: traccia del gioco lungo la sua linea (salta l'arma stessa)
                if (g_gtrace) __try {
                    vm::Vec3 end = v3add(gp, v3scale(gf, 8192));
                    TraceT t{};
                    float s3[3] = {gp.x, gp.y, gp.z}, e3[3] = {end.x, end.y, end.z};
                    g_gtrace(&t, s3, g_vec_zero, g_vec_zero, e3, w, SH_MASK, 0, "pcvr colpo della postazione", 0);
                    char mdl[96] = "", tn[64] = "";
                    unsigned rva = 0;
                    const BYTE* en = nullptr;
                    if (t.gent && mem_readable((const BYTE*)t.gent + 0x308, 4)) en = *(const BYTE* const*)((const BYTE*)t.gent + 0x308);
                    if (en && mem_readable(en, 0x60)) {
                        game_cstr(en, 0x58, mdl, sizeof mdl);
                        game_cstr(en, 0x34, tn, sizeof tn);
                        rva = (unsigned)(*(const uintptr_t*)en - (uintptr_t)GetModuleHandleA("gamex86.dll"));
                    }
                    logf("mohaa: colpo della postazione: tocca a %.1f m l'entita' %d '%s' '%s' (tabella +%X)%s%s",
                         t.fraction * 8192 / upm, t.ent, mdl, tn, rva, t.startsolid ? ", parte nel solido" : "",
                         t.fraction >= 1 ? ", niente" : "");
                    // mezzi vicini (modello models/vehicles/, entro 80 m, non il nostro): dove sono rispetto al colpo
                    HMODULE gm = GetModuleHandleA("gamex86.dll");
                    const BYTE* gl = (const BYTE*)gm + inv_globals();
                    const BYTE* ge = *(const BYTE* const*)(gl + 0x90);
                    int sz = *(const int*)(gl + 0x94), n = *(const int*)(gl + 0x98);
                    if (ge && sz == 0x364 && n > 1 && n < 4096) {
                        int shown = 0;
                        for (int i = 1; i < n; i++) {
                            const BYTE* e = *(const BYTE* const*)(ge + (size_t)i * sz + 0x308);
                            if (!e || !mem_readable(e, 0x60)) continue;
                            char vm_[96];
                            if (!game_cstr(e, 0x58, vm_, sizeof vm_) || !strstr(vm_, "vehicles/")) continue;
                            const float* o = (const float*)(e + 0x14);
                            vm::Vec3 to = v3sub(vm::Vec3{o[0], o[1], o[2]}, gp);
                            float d = v3len(to);
                            if (d < 150 || d > 80 * upm) continue;   // il nostro mezzo e la sua arma sono a meno di 3 m
                            if (shown >= 6) continue;
                            float al = dot(to, gf), off = v3len(v3sub(to, v3scale(gf, al)));
                            char tn2[64] = "";
                            game_cstr(e, 0x34, tn2, sizeof tn2);
                            // scatola di collisione del mezzo (absmin +0x74, absmax +0x80): la linea del colpo la attraversa? e il
                            // punto del laser e' dentro? (l'utente 26/12: "se gli sparo sul fianco non lo prendo", in 2D si')
                            const float* bmn = (const float*)(e + 0x74);
                            const float* bmx = (const float*)(e + 0x80);
                            float t0 = 0, t1 = 1e9f;
                            const float pg[3] = {gp.x, gp.y, gp.z}, dg[3] = {gf.x, gf.y, gf.z};
                            for (int ax = 0; ax < 3; ax++) {
                                if (fabsf(dg[ax]) < 1e-6f) { if (pg[ax] < bmn[ax] || pg[ax] > bmx[ax]) t0 = 2e9f; continue; }
                                float ta = (bmn[ax] - pg[ax]) / dg[ax], tb = (bmx[ax] - pg[ax]) / dg[ax];
                                if (ta > tb) std::swap(ta, tb);
                                t0 = (std::max)(t0, ta); t1 = (std::min)(t1, tb);
                            }
                            bool thru = t0 <= t1;
                            // altezza della linea del colpo quando passa sopra il centro della scatola, rispetto al bordo alto
                            float cx = (bmn[0] + bmx[0]) / 2, cy = (bmn[1] + bmx[1]) / 2;
                            float tc = dot(v3sub(vm::Vec3{cx, cy, gp.z}, gp), gf) / (std::max)(1e-3f, gf.x * gf.x + gf.y * gf.y);
                            float zc = gp.z + gf.z * tc;
                            bool lin = hit.x >= bmn[0] - 4 && hit.x <= bmx[0] + 4 && hit.y >= bmn[1] - 4 && hit.y <= bmx[1] + 4 &&
                                       hit.z >= bmn[2] - 4 && hit.z <= bmx[2] + 4;
                            logf("mohaa: colpo della postazione: mezzo %d '%s' '%s' a %.1f m, la linea del colpo passa a %.1f m dal suo centro (%.1f gradi)%s; "
                                 "scatola %.0f x %.0f x %.0f unita' (z %.0f..%.0f), la linea %s, sopra il centro a z %.0f (%+.2f m dal bordo alto), laser a z %.0f %s",
                                 i, vm_, tn2, d / upm, off / upm, atan2f(off, al) * 57.2958f, al < 0 ? ", dietro" : "", bmx[0] - bmn[0],
                                 bmx[1] - bmn[1], bmx[2] - bmn[2], bmn[2], bmx[2], thru ? "LA ATTRAVERSA" : "non la attraversa", zc,
                                 (zc - bmx[2]) / upm, hit.z, lin ? "(dentro la scatola)" : "(fuori dalla scatola)");
                            shown++;
                            // prova (PCVR_VEH_DIFF): valori del mezzo cambiati dal colpo prima (per trovare la salute)
                            static const bool vdiff = (getenv)("PCVR_VEH_DIFF") != nullptr;
                            static const BYTE* vd_e[8]; static float vd_v[8][0x200]; static int vd_n = 0;
                            if (vdiff && mem_readable(e, 0x800)) {
                                int k = 0;
                                while (k < vd_n && vd_e[k] != e) k++;
                                const float* fv = (const float*)e;
                                if (k == vd_n && vd_n < 8) { vd_e[vd_n] = e; memcpy(vd_v[vd_n], fv, 0x800); vd_n++; }
                                else if (k < vd_n) {
                                    char buf[1400]; int bl = 0, nc = 0;
                                    for (int j = 0x38; j < 0x200 && nc < 30; j++) {
                                        float a = vd_v[k][j], c = fv[j];
                                        if (a != c && fabsf(a) < 1e5f && fabsf(c) < 1e5f && fabsf(a) > 1e-3f) {
                                            bl += sprintf_s(buf + bl, sizeof buf - bl, " +%X %.1f->%.1f", j * 4, a, c); nc++;
                                        }
                                    }
                                    memcpy(vd_v[k], fv, 0x800);
                                    if (nc) logf("mohaa: (prova) mezzo %d cambiato:%s", i, buf);
                                }
                            }
                        }
                    }
                } __except (EXCEPTION_EXECUTE_HANDLER) {}
            }
            return;
        }
        vm::Vec3 bo, bd;
        bool melee = melee_ray(bo, bd);
        if (!melee) barrel_ray(bo, bd, nullptr);
        float bof[3] = {bo.x, bo.y, bo.z}, bdf[3] = {bd.x, bd.y, bd.z};
        vm::Vec3 head = body_to_world(hp, true), mz = body_to_world(bof, true), dir = body_to_world(bdf, false);
        float dl = v3len(dir);
        if (dl < 0.5f) return;
        dir = v3scale(dir, 1 / dl);
        const float* ey = (const float*)(owner + (shg ? 0x8E8 : 0x708));
        vm::Vec3 eye{ey[0], ey[1], ey[2]};
        if (v3len(v3sub(eye, cam_pos(g_view))) > 60) return;   // occhi del server lontani dalla telecamera: non si tocca
        vm::Vec3 game_pos{pos[0], pos[1], pos[2]}, game_fwd{fwd ? fwd[0] : 0, fwd ? fwd[1] : 0, fwd ? fwd[2] : 0};
        vm::Vec3 st = head;
        int cl0 = SH.clipped;
        if (!sh_trace((void*)owner, eye, st)) {
            why = "occhi del soldato nel solido";
            if (SH.n < 300) logf("mohaa: colpo dalla mano: occhi %.1f %.1f %.1f, testa %.1f %.1f %.1f, telecamera %.1f %.1f %.1f; traccia: "
                                 "allsolid %d startsolid %d fraction %.3f contents 0x%X ent %d", eye.x, eye.y, eye.z, head.x, head.y, head.z,
                                 cam_pos(g_view).x, cam_pos(g_view).y, cam_pos(g_view).z, SH.last.allsolid, SH.last.startsolid,
                                 SH.last.fraction, SH.last.contents, SH.last.ent);
            if (SH.n < 20 && SH.last.gent) __try {
                const BYTE* ge = (const BYTE*)SH.last.gent;
                const BYTE* en = *(const BYTE* const*)(ge + 0x308);
                uintptr_t gb = (uintptr_t)GetModuleHandleA("gamex86.dll");
                if (en) {
                    const float* o = (const float*)(en + 0x14);
                    logf("mohaa: colpo dalla mano: entita' %d: tabella RVA %X, origine %.1f %.1f %.1f (occhi a %.1f)", *(const int*)(en + 0x44),
                         (unsigned)(*(const uintptr_t*)en - gb), o[0], o[1], o[2], v3len(v3sub(vm::Vec3{o[0], o[1], o[2]}, eye)));
                }
            } __except (EXCEPTION_EXECUTE_HANDLER) {}
        }
        vm::Vec3 m = mz;
        if (!why) {
            if (v3len(v3sub(st, head)) < 0.01f) {
                int c1 = SH.clipped;
                if (!sh_trace((void*)owner, st, m)) why = "testa nel solido";
                else if (SH.clipped != c1) {
                    // bocca fuori (canna infilata in una finestra, punta all'esterno): la linea dritta testa-bocca attraversa
                    // lo spessore della finestra e ne tocca un bordo; il colpo si fermava li' (save dell'utente 28/12 17:10,
                    // finestra della chiesa di t2l4: "la punta del fucile e' fuori dalla finestra ... se mi allontano e il
                    // fucile rientra nella chiesa riesco a colpire il nemico puntando esattamente allo stesso posto").
                    // Si cerca all'indietro sulla linea del laser (ogni 4 cm, fino a 1 m dalla bocca) il primo punto P
                    // raggiungibile dalla testa e da cui la linea arriva libera alla bocca: il colpo parte da P, stessa
                    // linea e stessa mira, come col fucile rientrato. Canna infilata in un muro: la linea fino alla bocca
                    // e' bloccata, nessun P, colpo fermato come prima
                    float upm = cfg().vr_units_per_meter;
                    auto clear = [&](const vm::Vec3& a, const vm::Vec3& c) {
                        TraceT t{}; float s0[3] = {a.x, a.y, a.z}, e0[3] = {c.x, c.y, c.z};
                        g_gtrace(&t, s0, g_vec_zero, g_vec_zero, e0, (void*)owner, SH_MASK, 0, "pcvr colpo dalla mano", 0);
                        return !t.startsolid && !t.allsolid && t.fraction >= 1;
                    };
                    // prima il percorso del fucile: testa -> mano -> lungo la canna fino alla bocca. Log dell'utente 28/12 18:24
                    // (tests\copia_sh_log1824_20261228): testa-bocca attraversava 31 cm di muro sotto il davanzale (la punta
                    // non si vede dalla testa), ma testa-mano e mano-bocca erano libere: il fucile passa dalla finestra
                    vm::Vec3 hw = g_hand_ok[1] ? body_to_world(g_hand[1].p, true) : head;
                    if (g_hand_ok[1] && !melee && clear(head, hw) && clear(hw, mz)) {
                        static int ng = 0;
                        if (ng++ < 100) logf("mohaa: colpo dalla mano: bocca fuori dalla finestra, fucile libero dalla mano alla bocca: parte dalla bocca");
                        m = mz;
                        SH.clipped = c1;
                    }
                    else for (int k = 1; k <= 25; k++) {
                        vm::Vec3 P = v3sub(mz, v3scale(dir, 0.04f * k * upm));
                        if (clear(head, P) && clear(P, mz)) {
                            static int nl = 0;
                            if (nl++ < 100) logf("mohaa: colpo dalla mano: bocca fuori dalla finestra, il colpo parte %.0f cm piu' indietro sulla linea del laser", 4.0f * k);
                            m = P;
                            SH.clipped = c1;
                            break;
                        }
                    }
                }
            }
            else m = st;
        }
        if (SH.clipped != cl0 && SH.n < 300) {   // diagnosi: dove si ferma il colpo (finestra della chiesa di t2l4, utente 28/12)
            float upm = cfg().vr_units_per_meter;
            vm::Vec3 hb = world_to_body(head), eb = world_to_body(eye), mb = world_to_body(mz), sb = world_to_body(m);
            vm::Vec3 handb = g_hand_ok[1] ? vm::Vec3{g_hand[1].p[0], g_hand[1].p[1], g_hand[1].p[2]} : hb;
            logf("mohaa: colpo dalla mano fermato %s: punto %.2f %.2f %.2f, testa %.2f %.2f %.2f, occhi del soldato %.2f %.2f %.2f, mano %.2f %.2f %.2f, "
                 "bocca %.2f %.2f %.2f (m nel corpo); contenuto 0x%X superficie 0x%X entita' %d",
                 v3len(v3sub(st, head)) < 0.01f ? "fra testa e bocca" : "fra occhi del soldato e testa", sb.x, sb.y, sb.z, hb.x, hb.y, hb.z,
                 eb.x, eb.y, eb.z, handb.x, handb.y, handb.z, mb.x, mb.y, mb.z, SH.last.contents, SH.last.sflags, SH.last.ent);
            (void)upm;
            if (g_hand_ok[1]) {   // le tre linee: testa-bocca, testa-mano, mano-bocca (canna)
                vm::Vec3 hw = body_to_world(g_hand[1].p, true);
                auto fr = [&](const vm::Vec3& a, const vm::Vec3& c) {
                    TraceT t{}; float s0[3] = {a.x, a.y, a.z}, e0[3] = {c.x, c.y, c.z};
                    g_gtrace(&t, s0, g_vec_zero, g_vec_zero, e0, (void*)owner, SH_MASK, 0, "pcvr colpo dalla mano", 0);
                    return t.startsolid ? -1.0f : t.fraction;
                };
                // spessore del solido fra testa e bocca: entrata (dalla testa) e uscita (traccia al contrario dalla bocca)
                float fin = fr(head, mz), fout = fr(mz, head), L = v3len(v3sub(mz, head)) / cfg().vr_units_per_meter;
                logf("mohaa: colpo dalla mano: linee libere (1 = si'): testa-bocca %.2f, testa-mano %.2f, mano-bocca %.2f, occhi-mano %.2f; "
                     "solido fra testa e bocca da %.2f a %.2f m (spesso %.2f m, bocca a %.2f m)",
                     fin, fr(head, hw), fr(hw, mz), fr(eye, hw), fin * L, fout < 0 ? -1.0f : (1 - fout) * L, fout < 0 ? -1.0f : (1 - fout - fin) * L, L);
                if (getenv("PCVR_WIN_PROBE")) {   // prova: mappa del solido nella finestra della chiesa di t2l4 (raggi lungo x da 1140 a 1180)
                    static bool done = false;
                    if (!done) {
                        done = true;
                        for (int z = 654; z >= 596; z -= 2) {
                            char row[64]; int k = 0;
                            for (int y = 2644; y <= 2732 && k < 60; y += 2) {
                                TraceT t{}; float s0[3] = {1140.0f, (float)y, (float)z}, e0[3] = {1180.0f, (float)y, (float)z};
                                g_gtrace(&t, s0, g_vec_zero, g_vec_zero, e0, (void*)owner, SH_MASK, 0, "pcvr prova finestra", 0);
                                row[k++] = t.startsolid ? 'S' : t.fraction < 1 ? '#' : '.';
                            }
                            row[k] = 0;
                            logf("mohaa: (prova) finestra z %d: %s", z, row);
                        }
                    }
                }
                if (getenv("PCVR_WALL_PROBE")) {   // prova: distanze dalla testa (m) avanti nel corpo, 0/15/30/45/60 gradi in giu', e telecamera
                    char buf[400]; int bl = 0;
                    for (int a = 0; a <= 60; a += 15) for (int sx = -1; sx <= 1; sx++) {
                        float r = a * RAD; float pb[3] = {hp[0] + 0.3f * sx, hp[1] - 2 * sinf(r), hp[2] + 2 * cosf(r)};
                        float pb0[3] = {hp[0] + 0.3f * sx, hp[1], hp[2]};
                        vm::Vec3 a0 = body_to_world(pb0, true), a1 = body_to_world(pb, true);
                        bl += sprintf_s(buf + bl, sizeof buf - bl, " %d/%+d:%.2f", a, sx, fr(a0, a1) * 2);
                    }
                    vm::Vec3 cb = world_to_body(cam_pos(g_view));
                    logf("mohaa: (prova) muro dalla testa (gradi in giu'/lato 30 cm: metri):%s; telecamera del gioco %.2f %.2f %.2f nel corpo", buf, cb.x, cb.y, cb.z);
                }
            }
        }
        if (why) {
            if (SH.n++ < 300) logf("mohaa: colpo dalla mano: no (%s), colpo del gioco", why);
            return;
        }
        pos[0] = m.x; pos[1] = m.y; pos[2] = m.z;
        if (fwd) { fwd[0] = dir.x; fwd[1] = dir.y; fwd[2] = dir.z; }
        float hz = sqrtf(dir.x * dir.x + dir.y * dir.y);
        if (hz > 1e-4f) {   // come AngleVectors con rollio 0
            if (right) { right[0] = dir.y / hz; right[1] = -dir.x / hz; right[2] = 0; }
            if (up) { up[0] = -dir.z * dir.x / hz; up[1] = -dir.z * dir.y / hz; up[2] = hz; }
        }
        if (SH.n++ < 300) {
            float upm = cfg().vr_units_per_meter;
            float ang = acosf((std::max)(-1.0f, (std::min)(1.0f, dot(dir, game_fwd)))) * DEG;
            // dove tocca il colpo (8192 unita'), il nostro e quello che avrebbe sparato il gioco
            auto hit = [&](const vm::Vec3& a, const vm::Vec3& d) {
                vm::Vec3 e = v3add(a, v3scale(d, 8192));
                TraceT t{};
                float s0[3] = {a.x, a.y, a.z}, e0[3] = {e.x, e.y, e.z};
                g_gtrace(&t, s0, g_vec_zero, g_vec_zero, e0, (void*)owner, SH_MASK, 0, "pcvr colpo dalla mano", 0);
                if (getenv("PCVR_SHOT_LOG")) {   // prova: cosa tocca il colpo
                    HMODULE gm = GetModuleHandleA("gamex86.dll");
                    uintptr_t vt = 0; const char* mdl = "";
                    __try {
                        const BYTE* ge = (const BYTE*)t.gent;
                        const BYTE* en = ge ? *(const BYTE* const*)(ge + 0x308) : nullptr;
                        if (en) { vt = *(const uintptr_t*)en - (uintptr_t)gm; const char* m0 = *(const char* const*)(en + 0x58); if (m0 && !IsBadStringPtrA(m0, 128)) mdl = m0; }
                    } __except (EXCEPTION_EXECUTE_HANDLER) {}
                    logf("mohaa: (prova) colpo: tocca entita' %d (tabella RVA 0x%X, modello '%s'), contenuto 0x%X, superficie 0x%X, punto %.0f %.0f %.0f, %s",
                         t.ent, (unsigned)vt, mdl, t.contents, t.sflags, t.endpos[0], t.endpos[1], t.endpos[2], t.startsolid ? "partito nel solido" : "");
                }
                return t.fraction * 8192 / upm;
            };
            vm::Vec3 gb = world_to_body(game_pos), mb = world_to_body(m);
            logf("mohaa: colpo dalla mano: parte da %.2f %.2f %.2f (gioco %.2f %.2f %.2f, m nel corpo), testa a %.2f m "
                 "dagli occhi del soldato, direzione a %.1f gradi da quella del gioco; tocca a %.2f m (il gioco: %.2f m)%s%s",
                 mb.x, mb.y, mb.z, gb.x, gb.y, gb.z, v3len(v3sub(head, eye)) / upm, fwd ? ang : 0.0f, hit(m, dir),
                 fwd ? hit(game_pos, game_fwd) : 0.0f, SH.clipped != cl0 ? ", accorciato: fra soldato e arma c'e' un muro" : "",
                 melee ? " (colpo col calcio: dalla mano lungo il gesto)" : "");
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

const float g_zero3[3] = {0, 0, 0};
int shot_hook_sh(HMODULE g) {
    static int bad_logged = 0;
    BYTE* a = (BYTE*)g + 0x192DC6;
    __try {
        if (a[0] == 0xE8 && a + 5 + *(int32_t*)(a + 1) == (BYTE*)&gmp_hook_sh) {   // gia' fatto
            g_gtrace = (GTraceFn)((BYTE*)g + 0x11FB50); g_vec_zero = g_zero3; return 0;
        }
        if (!eng::bytes_at((uintptr_t)a, "FF928C010000") || !eng::bytes_at((uintptr_t)g + 0x11FB50, "8B44241883EC44"))
            return bad_logged++ ? 0 : -1;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return bad_logged++ ? 0 : -1; }
    g_gtrace = (GTraceFn)((BYTE*)g + 0x11FB50);
    g_vec_zero = g_zero3;
    BYTE b[6] = {0xE8, 0, 0, 0, 0, 0x90};
    *(int32_t*)(b + 1) = (int32_t)((BYTE*)&gmp_hook_sh - (a + 5));
    DWORD old;
    if (!VirtualProtect(a, 6, PAGE_EXECUTE_READWRITE, &old)) return -1;
    memcpy(a, b, 6);
    VirtualProtect(a, 6, old, &old);
    FlushInstructionCache(GetCurrentProcess(), a, 6);
    return 1;
}
int shot_hook() {
    static int bad_logged = 0;
    HMODULE g = GetModuleHandleA("gamex86.dll");
    if (!g) return 0;
    if (eng::is_spearhead()) return shot_hook_sh(g);
    BYTE* a = (BYTE*)g + 0x169734;
    BYTE* target = (BYTE*)g + 0x168920;
    bool done = false;
    __try {
        if (a[0] != 0xE8) return bad_logged++ ? 0 : -1;
        BYTE* cur = a + 5 + *(int32_t*)(a + 1);
        // gia' agganciato: anche da un'altra copia di questa DLL caricata prima allo stesso indirizzo (il gioco la
        // scarica e ricarica, tests\tank8: i puntatori qui erano vuoti e il primo colpo andava a 0)
        done = cur == (BYTE*)&gmp_hook;
        if ((!done && cur != target) || !eng::bytes_at((uintptr_t)target, "81ECB8010000") || !eng::bytes_at((uintptr_t)g + 0xE0A50, "8B44241883EC44"))
            return bad_logged++ ? 0 : -1;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return bad_logged++ ? 0 : -1; }
    g_gmp_orig = (GmpFn)target;
    g_gtrace = (GTraceFn)((BYTE*)g + 0xE0A50);
    g_vec_zero = (const float*)((BYTE*)g + 0x21570C);
    if (done) return 0;
    DWORD old;
    if (!VirtualProtect(a + 1, 4, PAGE_EXECUTE_READWRITE, &old)) return -1;
    *(int32_t*)(a + 1) = (int32_t)((BYTE*)&gmp_hook - (a + 5));
    VirtualProtect(a + 1, 4, old, &old);
    FlushInstructionCache(GetCurrentProcess(), a, 5);
    return 1;
}

// rimette il codice del gioco com'era (DLL scaricata: il gioco la ricarica, magari a un altro indirizzo)
void write_code(BYTE* a, const BYTE* b, int n) {
    DWORD old;
    if (!VirtualProtect(a, n, PAGE_EXECUTE_READWRITE, &old)) return;
    memcpy(a, b, n);
    VirtualProtect(a, n, old, &old);
    FlushInstructionCache(GetCurrentProcess(), a, n);
}
void hooks_unhook() {
    HMODULE g = GetModuleHandleA("gamex86.dll");
    if (!g) return;
    __try {
        if (eng::is_spearhead()) {
            BYTE* a = (BYTE*)g + 0x192DC6;
            static const BYTE orig[6] = {0xFF, 0x92, 0x8C, 0x01, 0x00, 0x00};
            if (a[0] == 0xE8 && a + 5 + *(int32_t*)(a + 1) == (BYTE*)&gmp_hook_sh) write_code(a, orig, 6);
            return;
        }
        BYTE* a = (BYTE*)g + 0x169734;
        if (a[0] == 0xE8 && a + 5 + *(int32_t*)(a + 1) == (BYTE*)&gmp_hook) {
            BYTE b[4];
            *(int32_t*)b = (int32_t)(((BYTE*)g + 0x168920) - (a + 5));
            write_code(a + 1, b, 4);
        }
        a = (BYTE*)g + 0x176770;
        if (g_pa_tramp && a[0] == 0xE9 && a + 5 + *(int32_t*)(a + 1) == (BYTE*)&proj_attack_hook) write_code(a, g_pa_tramp, 7);
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

// prova: dove va la granata (origine dell'entita', +0x14) ogni 100 ms per 3,5 s
void grenade_watch() {
    if (!GP.proj || !getenv("PCVR_GRENADE_LOG")) return;
    ULONGLONG now = GetTickCount64();
    static ULONGLONG last = 0;
    if (now - GP.proj_t > 3500) { GP.proj = nullptr; return; }
    if (now - last < 100) return;
    last = now;
    __try {
        const float* o = (const float*)((const BYTE*)GP.proj + 0x14);
        const float* v = (const float*)((const BYTE*)GP.proj + 0x8c);
        float dx = o[0] - GP.proj_o[0], dy = o[1] - GP.proj_o[1];
        logf("mohaa: (prova) granata a %d ms: %.2f m in orizzontale, %+.2f m in altezza, velocita' %.0f %.0f %.0f",
             (int)(now - GP.proj_t), sqrtf(dx * dx + dy * dy) / cfg().vr_units_per_meter,
             (o[2] - GP.proj_o[2]) / cfg().vr_units_per_meter, v[0], v[1], v[2]);
    } __except (EXCEPTION_EXECUTE_HANDLER) { GP.proj = nullptr; }
}

vm::Quat q_from_to(vm::Vec3 a, vm::Vec3 b) {
    vm::Vec3 c = v3cross(a, b);
    float w = 1 + dot(a, b);
    if (w < 1e-5f) return vm::Quat{0, 1, 0, 0};
    float l = sqrtf(c.x * c.x + c.y * c.y + c.z * c.z + w * w);
    return vm::Quat{c.x / l, c.y / l, c.z / l, w / l};
}

vm::Quat q_nlerp(vm::Quat a, vm::Quat b, float t) {
    if (a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w < 0) b = vm::Quat{-b.x, -b.y, -b.z, -b.w};
    vm::Quat r{a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t, a.w + (b.w - a.w) * t};
    float l = sqrtf(r.x * r.x + r.y * r.y + r.z * r.z + r.w * r.w);
    return vm::Quat{r.x / l, r.y / l, r.z / l, r.w / l};
}

void two_hands_apply() {
    if (g_hand_ok[1]) memcpy(TW.q_real, g_hand[1].q, sizeof TW.q_real);
    ULONGLONG now = GetTickCount64();
    float dt = TW.last ? (std::min)(0.1f, (now - TW.last) / 1000.0f) : 0.0f;
    TW.last = now;
    float len = g_cur_auto ? g_cur_auto->len : (g_geo.ok ? g_geo.xmax - g_geo.xmin : 0);
    TW.long_wpn = len >= 30 && A.active && g_have_wpn_W && g_frame_no - g_wpn_W_frame <= 2 && !mg_mounted() &&
                  !tank_on() && !g_sh_turret;   // nel carro il modello "arma" e' il portello: niente canna che cade (tests\tank5: mira 46 gradi in giu')
    if (!g_hand_ok[1] || !TW.long_wpn || !C.aim_hand) {
        if (TW.held) logf("mohaa: due mani: lasciata (nessuna arma lunga)");
        TW.held = false; TW.drop = 0; TW.sup = 0;
        if (g_hand_ok[1]) memcpy(TW.q_disp, g_hand[1].q, sizeof TW.q_disp);
        return;
    }
    if (getenv("PCVR_TW_LOG") && g_frame_no % 90 == 0) {
        // rollio del modello nella mano: asse della canna (x del modello) e "su" del modello (-z) nello spazio della mano
        vm::Mat4 M = rest_weapon(g_wpn_W * g_wpn_V) * weapon_to_hand();
        vm::Vec3 bx = v3norm(vm::Vec3{M.m[0][0], M.m[0][1], M.m[0][2]});
        vm::Vec3 up = v3norm(vm::Vec3{-M.m[2][0], -M.m[2][1], -M.m[2][2]});
        logf("mohaa: (prova) arma nella mano: canna %.2f %.2f %.2f, su %.2f %.2f %.2f, rollio %.1f gradi", bx.x, bx.y, bx.z,
             up.x, up.y, up.z, atan2f(up.x, up.y) * DEG);
    }
    st::HandInfo& R = g_hand[1];
    const st::HandInfo& Lh = g_hand[0];
    vm::Quat qr{R.q[0], R.q[1], R.q[2], R.q[3]};
    vm::Vec3 pr{R.p[0], R.p[1], R.p[2]};
    bool l_ok = g_hand_ok[0];
    vm::Vec3 pl = l_ok ? vm::Vec3{Lh.p[0], Lh.p[1], Lh.p[2]} : pr;
    vm::Vec3 rl = v3sub(pl, pr);
    float dist = v3len(rl);
    if (TW.held) {
        if (!l_ok || Lh.squeeze < 0.3f || dist < 0.05f || dist > 0.95f) {
            TW.held = false;
            logf("mohaa: due mani: lasciata (%s)", !l_ok || Lh.squeeze < 0.3f ? "impugnatura" : "mani troppo vicine o lontane");
        }
    } else if (l_ok && Lh.squeeze > 0.4f) {
        // linea della canna come e' disegnata (orientamento dell'ultimo fotogramma)
        vm::Quat qd{TW.q_disp[0], TW.q_disp[1], TW.q_disp[2], TW.q_disp[3]};
        vm::Vec3 o = pr, d = vm::qrot(qd, {0, 0, 1});
        const float* pm = g_cur_grip && (g_cur_grip->pm[0] || g_cur_grip->pm[1] || g_cur_grip->pm[2]) ? g_cur_grip->pm
                          : g_cur_auto ? g_cur_auto->pm : nullptr;
        if (pm) {
            vm::Mat4 M = rest_weapon(g_wpn_W * g_wpn_V) * weapon_to_hand();
            float upm = cfg().vr_units_per_meter;
            vm::Vec3 ph{pm[0] * M.m[0][0] + pm[1] * M.m[1][0] + pm[2] * M.m[2][0] + M.m[3][0],
                        pm[0] * M.m[0][1] + pm[1] * M.m[1][1] + pm[2] * M.m[2][1] + M.m[3][1],
                        pm[0] * M.m[0][2] + pm[1] * M.m[1][2] + pm[2] * M.m[2][2] + M.m[3][2]};
            vm::Vec3 ah = v3norm(vm::Vec3{M.m[0][0], M.m[0][1], M.m[0][2]});
            d = vm::qrot(qd, ah);
            vm::Vec3 m = vm::qrot(qd, v3scale(ph, 1 / upm));
            o = v3add(pr, m);
            o = v3sub(o, v3scale(d, dot(v3sub(o, pr), d)));   // punto della linea all'altezza della mano destra
        }
        vm::Vec3 w = v3sub(pl, o);
        float along = dot(w, d);
        float perp = v3len(v3sub(w, v3scale(d, along)));
        static int n_miss = 0;
        if (along >= 0.07f && along <= 0.80f && perp <= 0.15f) {
            TW.held = true;
            TW.v0 = vm::qrot(vm::qconj(qd), v3scale(rl, 1 / (std::max)(dist, 1e-4f)));
            logf("mohaa: due mani: presa (sinistra %.0f cm davanti alla destra, %.0f cm dalla canna)", along * 100, perp * 100);
        } else if (n_miss++ < 10 || getenv("PCVR_AIM_LOG")) {
            if (Lh.squeeze > 0.4f && n_miss % 45 == 1)
                logf("mohaa: due mani: sinistra non sulla canna (%.0f cm davanti, %.0f cm di lato; canna a 30 cm: %.2f %.2f %.2f)", along * 100, perp * 100,
                     o.x + d.x * 0.3f, o.y + d.y * 0.3f, o.z + d.z * 0.3f);
        }
    }
    // a una mano: la canna scende
    float target_drop = !TW.held && C.two_hands == 1 ? 1.0f : 0.0f;
    TW.drop += (target_drop > TW.drop ? 1 : -1) * dt / 0.6f;
    TW.drop = (std::max)(0.0f, (std::min)(1.0f, TW.drop));
    TW.sup += (TW.held ? 1 : -1) * dt / 0.15f;
    TW.sup = (std::max)(0.0f, (std::min)(1.0f, TW.sup));
    float ease = TW.drop * TW.drop * (3 - 2 * TW.drop);
    // Come mohu (16/12, l'utente: "tenendo su la mano si spara dove si vuole"): non piu' la mano girata di 50 gradi
    // attorno al suo asse (alzando la mano la canna tornava su), ma la canna tirata verso una direzione FISSA nel mondo,
    // 50 gradi sotto l'orizzonte con la sola direzione orizzontale della mano (peso 0,85): con una mano sola non si
    // riesce ad alzarla, comunque si giri il polso.
    vm::Quat q1 = qr;
    if (ease > 0) {
        vm::Vec3 bl{0, 0, 1};
        {
            vm::Mat4 M = rest_weapon(g_wpn_W * g_wpn_V) * weapon_to_hand();
            vm::Vec3 b{M.m[0][0], M.m[0][1], M.m[0][2]};
            if (v3len(b) > 1e-3f) bl = v3norm(b);
        }
        vm::Vec3 f = v3norm(vm::qrot(qr, bl));
        vm::Vec3 hdg{f.x, 0, f.z};
        if (v3len(hdg) < 1e-3f) {   // canna dritta in su o in giu': la direzione dal "giu'" della mano
            vm::Vec3 dn = vm::qrot(qr, vm::Vec3{0, -f.y > 0 ? 1.0f : -1.0f, 0});
            hdg = vm::Vec3{dn.x, 0, dn.z};
        }
        hdg = v3norm(hdg);
        const float c = cosf(50 * RAD), sn = sinf(50 * RAD);
        vm::Vec3 down{hdg.x * c, -sn, hdg.z * c};
        float k = ease * 0.85f;
        vm::Vec3 g = v3norm(v3add(v3scale(f, 1 - k), v3scale(down, k)));
        q1 = vm::qmul(q_from_to(f, g), qr);
        if (getenv("PCVR_TW_LOG") && g_frame_no % 45 == 0)
            logf("mohaa: (prova) una mano: canna della mano %+.0f gradi, canna data %+.0f gradi (caduta %.2f)",
                 asinf((std::max)(-1.0f, (std::min)(1.0f, f.y))) * DEG, asinf((std::max)(-1.0f, (std::min)(1.0f, g.y))) * DEG, ease);
    }
    if (TW.sup > 0 && dist > 1e-3f) {
        // Come mohu (presa del fucile buona secondo l'utente): la canna va dalla mano destra alla sinistra, e il fucile e'
        // quello della mano destra girato con la rotazione piu' corta dalla canna come la punta la mano da sola alla
        // canna fra le mani. Niente direzione salvata alla presa, niente rollio dalla verticale: il "su" segue la mano
        // (prima: direzione alla presa + rollio forzato; andava bene solo con la mano in certe direzioni, 11/12).
        vm::Vec3 bl{0, 0, 1};
        {
            vm::Mat4 M = rest_weapon(g_wpn_W * g_wpn_V) * weapon_to_hand();
            vm::Vec3 b{M.m[0][0], M.m[0][1], M.m[0][2]};
            if (v3len(b) > 1e-3f) bl = v3norm(b);
        }
        vm::Vec3 cur = v3norm(vm::qrot(qr, bl));
        vm::Vec3 dn = v3scale(rl, 1 / dist);
        vm::Quat q2 = vm::qmul(q_from_to(cur, dn), qr);
        if (getenv("PCVR_TW_LOG") && g_frame_no % 45 == 0) {
            vm::Vec3 d2 = v3norm(vm::qrot(q2, bl));
            vm::Vec3 u2 = vm::qrot(q2, vm::Vec3{0, 1, 0});
            u2 = v3norm(v3sub(u2, v3scale(d2, dot(u2, d2))));
            vm::Vec3 rv = v3norm(vm::Vec3{-d2.x * d2.y, 1 - d2.y * d2.y, -d2.z * d2.y});
            logf("mohaa: (prova) due mani: canna %.0f %.0f gradi (sulla linea %.3f), rollio del fucile dalla verticale %.1f gradi",
                 atan2f(d2.x, d2.z) * DEG, asinf((std::max)(-1.0f, (std::min)(1.0f, d2.y))) * DEG, dot(d2, dn),
                 atan2f(dot(v3cross(rv, u2), d2), dot(rv, u2)) * DEG);
        }
        q1 = q_nlerp(q1, q2, TW.sup);
    }
    R.q[0] = q1.x; R.q[1] = q1.y; R.q[2] = q1.z; R.q[3] = q1.w;
    memcpy(TW.q_disp, R.q, sizeof TW.q_disp);
}

// ------------------------------------------------------------------------------------------------------------
// Laser: dove il raggio della mano tocca il mondo. Il colpo parte dalla vista del gioco (occhi del soldato), non dalla
// mano: la mira con la mano fa puntare la vista del gioco al punto colpito dal raggio della mano, cosi' il colpo va
// dove c'e' il punto del laser a ogni distanza (prima: solo a crosshair_distance, altrove sfasato della distanza
// fra occhi e mano). Il punto colpito si misura sulla profondita' dell'occhio destro con test di occlusione
// (D3DQUERYTYPE_OCCLUSION) su campioni lungo il raggio: il primo campione nascosto dal mondo. I draw dell'arma
// (davanti a tutto) segnano lo stencil (bit 0x80): i pixel dell'arma non contano. Risultato al fotogramma dopo.
struct Laser {
    static const int N = 48;
    float dist[N] = {};                       // metri dalla mano
    IDirect3DQuery9* vis[N] = {};             // pixel visibili (profondita' + stencil)
    IDirect3DQuery9* tot[N] = {};             // pixel non dell'arma (solo stencil)
    bool pending = false, ok = false, failed = false;
    bool have_hit = false;
    float hit_m = 0;                          // metri dalla mano (0 = niente entro l'ultimo campione: cielo)
    int frames_unknown = 0;
    int age = 0;                              // fotogrammi dall'ultima misura letta
    // statistiche (log ogni ~10 s col laser acceso): misure lette, fotogrammi, attese, eta' massima
    int st_reads = 0, st_frames = 0, st_waits = 0, st_max_age = 0;
    bool trig = false;
    float world_q = 0, world_r = 0;           // proiezione degli occhi dei draw del mondo (profondita' confrontabile)
    bool have_qr = false;
    // stencil dell'arma: stati del gioco da rimettere
    bool st_set = false;
    DWORD st_save[7] = {};
} L;

const D3DRENDERSTATETYPE ST_STATES[7] = {D3DRS_STENCILENABLE, D3DRS_STENCILFUNC, D3DRS_STENCILPASS, D3DRS_STENCILREF,
                                         D3DRS_STENCILWRITEMASK, D3DRS_STENCILFAIL, D3DRS_STENCILZFAIL};

// mirino "punto" (richiesta dell'utente 29/12: "dovrebbe apparire dove punta il laser"): stessa misura del laser, solo il
// punto senza il raggio. Prima era un punto a crosshair_distance lungo l'avanti del controller (20 gradi sopra la canna)
bool laser_mode() { return C.crosshair == "laser" || C.crosshair == "punto"; }
bool laser_on() {
    return laser_mode() && A.active && g_hand_ok[1] && !A.head_aim && !binoc_in_hand() &&
           !(g_cur_grip && (strcmp(g_cur_grip->name, "granata") == 0 || strcmp(g_cur_grip->name, "documenti") == 0));   // niente da sparare
}

// distanza (metri dalla mano) del punto mirato: quella del laser se misurata, altrimenti crosshair_distance
float aim_distance() {
    if (laser_mode() && L.have_hit) return L.hit_m > 0 ? L.hit_m : 150.0f;
    return C.crosshair_distance;
}

void laser_read() {
    if (!L.pending) return;
    DWORD v[Laser::N], t[Laser::N];
    // risultati del fotogramma prima: di solito pronti (il nucleo aspetta la GPU prima dell'invio). Se no si forza
    // l'invio dei comandi e, dal secondo fotogramma di ritardo, si aspetta fino a 3 ms: con una misura vecchia il
    // gioco mirerebbe a un punto alla distanza sbagliata lungo la canna (gradi di errore vicino)
    LARGE_INTEGER t0, fq, now;
    QueryPerformanceCounter(&t0);
    QueryPerformanceFrequency(&fq);
    for (int i = 0; i < Laser::N; i++) {
        for (;;) {
            HRESULT a = L.vis[i]->GetData(&v[i], sizeof(DWORD), D3DGETDATA_FLUSH);
            HRESULT b = a == S_OK ? L.tot[i]->GetData(&t[i], sizeof(DWORD), D3DGETDATA_FLUSH) : a;
            if (b == S_OK) break;
            QueryPerformanceCounter(&now);
            if (FAILED(b) || L.age < 2 || (now.QuadPart - t0.QuadPart) * 1000 > fq.QuadPart * 3) {
                L.st_waits++;
                if (++L.frames_unknown > 30) { L.pending = false; L.frames_unknown = 0; }   // perso (device perso...)
                return;
            }
        }
    }
    L.age = 0;
    L.st_reads++;
    L.pending = false;
    L.frames_unknown = 0;
    // primo campione nascosto (meno di meta' dei suoi pixel visibili) fra quelli non coperti dall'arma
    int last_vis = -1, hit = -1, first_known = -1;
    for (int i = 0; i < Laser::N; i++) {
        if (t[i] == 0) continue;               // coperto dall'arma o fuori dall'occhio: non si sa
        if (first_known < 0) first_known = i;
        if (v[i] * 2 >= t[i]) { last_vis = i; continue; }
        hit = i;
        break;
    }
    if (hit < 0 && last_vis < 0) return;       // nessun campione utile (mira dentro l'arma): resta il valore di prima
    // inizio del raggio coperto dall'arma e la misura di prima cadeva li': resta quella
    if (first_known > 0 && L.have_hit && L.hit_m > 0 && L.hit_m < L.dist[first_known]) return;
    if (getenv("PCVR_LASER_LOG")) {   // prova: pixel dei campioni (visibili/non dell'arma)
        char b[1024]; int n = 0;
        for (int i = 0; i < Laser::N && n < 1000; i += 2) n += snprintf(b + n, sizeof(b) - n, " %.1f:%lu/%lu", L.dist[i], v[i], t[i]);
        logf("mohaa: (prova) laser campioni%s", b);
    }
    L.have_hit = true;
    if (hit < 0) L.hit_m = 0;
    else if (last_vis < 0) L.hit_m = L.dist[hit];
    else L.hit_m = 0.5f * (L.dist[last_vis] + L.dist[hit]);
}

// nello spazio del corpo (unita'), occhio con view (righe D3D: corpo -> occhio) e proiezione del mondo
void laser_test(IDirect3DDevice9* dev, const float view[16], const float proj[16]) {
    if (L.failed || L.pending || !L.have_qr) return;
    if (!L.ok) {
        for (int i = 0; i < Laser::N; i++)
            if (FAILED(dev->CreateQuery(D3DQUERYTYPE_OCCLUSION, &L.vis[i])) || FAILED(dev->CreateQuery(D3DQUERYTYPE_OCCLUSION, &L.tot[i]))) {
                L.failed = true;
                logf("mohaa: laser: test di occlusione non disponibili: punto a crosshair_distance");
                return;
            }
        float d0 = 0.5f, d1 = 150.0f;
        for (int i = 0; i < Laser::N; i++) L.dist[i] = d0 * powf(d1 / d0, (float)i / (Laser::N - 1));
        L.ok = true;
    }
    float upm = cfg().vr_units_per_meter;
    vm::Vec3 bo, d;
    laser_ray(bo, d, nullptr);   // punto colpito dal laser disegnato (segue l'arma animata)
    // assi e posizione dell'occhio nello spazio del corpo (view = [R|0; t|1], righe)
    const float* M = view;
    vm::Vec3 ex{M[0], M[4], M[8]}, ey{M[1], M[5], M[9]};
    vm::Vec3 ep{-(M[12] * M[0] + M[13] * M[1] + M[14] * M[2]), -(M[12] * M[4] + M[13] * M[5] + M[14] * M[6]),
                -(M[12] * M[8] + M[13] * M[9] + M[14] * M[10])};
    float pr[16];
    memcpy(pr, proj, sizeof(pr));
    pr[10] = L.world_q; pr[14] = L.world_r;
    IDirect3DStateBlock9* sb = nullptr;
    if (FAILED(dev->CreateStateBlock(D3DSBT_ALL, &sb))) return;
    D3DMATRIX I = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    dev->SetTransform(D3DTS_WORLD, &I);
    dev->SetTransform(D3DTS_VIEW, (const D3DMATRIX*)view);
    dev->SetTransform(D3DTS_PROJECTION, (const D3DMATRIX*)pr);
    dev->SetVertexShader(nullptr);
    dev->SetPixelShader(nullptr);
    dev->SetFVF(D3DFVF_XYZ);
    dev->SetTexture(0, nullptr);
    dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0);
    dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    dev->SetRenderState(D3DRS_ZENABLE, TRUE);
    dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
    dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    dev->SetRenderState(D3DRS_FOGENABLE, FALSE);
    dev->SetRenderState(D3DRS_LIGHTING, FALSE);
    dev->SetRenderState(D3DRS_CLIPPING, TRUE);
    dev->SetRenderState(D3DRS_STENCILENABLE, TRUE);
    dev->SetRenderState(D3DRS_STENCILFUNC, D3DCMP_NOTEQUAL);
    dev->SetRenderState(D3DRS_STENCILREF, 0x80);
    dev->SetRenderState(D3DRS_STENCILMASK, 0x80);
    dev->SetRenderState(D3DRS_STENCILWRITEMASK, 0);
    dev->SetRenderState(D3DRS_STENCILPASS, D3DSTENCILOP_KEEP);
    dev->SetRenderState(D3DRS_STENCILFAIL, D3DSTENCILOP_KEEP);
    dev->SetRenderState(D3DRS_STENCILZFAIL, D3DSTENCILOP_KEEP);
    for (int i = 0; i < Laser::N; i++) {
        float t = L.dist[i];
        vm::Vec3 c{(bo.x + d.x * t) * upm, (bo.y + d.y * t) * upm, (bo.z + d.z * t) * upm};
        float de = v3len(v3sub(c, ep));
        float s = de * 0.004f;   // ~0.25 gradi: qualche pixel
        vm::Vec3 v[4] = {v3sub(v3sub(c, v3scale(ex, s)), v3scale(ey, s)), v3sub(v3add(c, v3scale(ex, s)), v3scale(ey, s)),
                         v3add(v3sub(c, v3scale(ex, s)), v3scale(ey, s)), v3add(v3add(c, v3scale(ex, s)), v3scale(ey, s))};
        dev->SetRenderState(D3DRS_ZFUNC, D3DCMP_ALWAYS);
        L.tot[i]->Issue(D3DISSUE_BEGIN);
        pcvr::raw_draw_up(dev, D3DPT_TRIANGLESTRIP, 2, v, sizeof(vm::Vec3));
        L.tot[i]->Issue(D3DISSUE_END);
        dev->SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
        L.vis[i]->Issue(D3DISSUE_BEGIN);
        pcvr::raw_draw_up(dev, D3DPT_TRIANGLESTRIP, 2, v, sizeof(vm::Vec3));
        L.vis[i]->Issue(D3DISSUE_END);
    }
    L.pending = true;
    sb->Apply();
    sb->Release();
}

// raggio (dalla canna al punto) e punto colpito, in ogni occhio
void draw_laser(IDirect3DDevice9* dev, const float view[16], const float proj[16]) {
    float upm = cfg().vr_units_per_meter;
    vm::Vec3 bo, d;
    float t0 = 0.2f;
    laser_ray(bo, d, &t0);
    float D = aim_distance();
    const float* M = view;
    vm::Vec3 ex{M[0], M[4], M[8]}, ey{M[1], M[5], M[9]};
    vm::Vec3 ep{-(M[12] * M[0] + M[13] * M[1] + M[14] * M[2]), -(M[12] * M[4] + M[13] * M[5] + M[14] * M[6]),
                -(M[12] * M[8] + M[13] * M[9] + M[14] * M[10])};
    auto P = [&](float t) { return vm::Vec3{(bo.x + d.x * t) * upm, (bo.y + d.y * t) * upm, (bo.z + d.z * t) * upm}; };
    struct V { float x, y, z; DWORD col; };
    V v[6 + 12 * 3 * 2];
    int n = 0;
    // raggio: nastro largo 3 mm rivolto all'occhio, dalla bocca della canna fino a poco prima del punto; sfuma verso il fondo
    float t1 = (std::max)(t0, D - 0.05f);
    bool beam = C.laser_beam > 0 && t1 > t0 + 0.05f && C.crosshair == "laser";   // "punto": solo il punto
    if (MG.veh && getenv("PCVR_VT_LOG")) {
        static int n = 0;
        if (n++ % 200 == 0)
            logf("mohaa: (vt) disegno laser: da %.2f %.2f %.2f dir %.2f %.2f %.2f, t %.2f..%.2f, occhio %.2f %.2f %.2f",
                 bo.x, bo.y, bo.z, d.x, d.y, d.z, t0, t1, ep.x / upm, ep.y / upm, ep.z / upm);
    }
    if (beam) {
        vm::Vec3 a = P(t0), b = P(t1);
        vm::Vec3 dir = v3sub(b, a);
        vm::Vec3 side = v3cross(dir, v3sub(a, ep));
        float sl = v3len(side);
        if (sl > 1e-4f) {
            side = v3scale(side, 0.0015f * upm / sl);
            DWORD ca = ((DWORD)(C.laser_beam * 255) << 24) | 0xFF2020, cb = ((DWORD)(C.laser_beam * 60) << 24) | 0xFF2020;
            V a0{a.x - side.x, a.y - side.y, a.z - side.z, ca}, a1{a.x + side.x, a.y + side.y, a.z + side.z, ca};
            V b0{b.x - side.x, b.y - side.y, b.z - side.z, cb}, b1{b.x + side.x, b.y + side.y, b.z + side.z, cb};
            v[n++] = a0; v[n++] = a1; v[n++] = b0;
            v[n++] = a1; v[n++] = b1; v[n++] = b0;
        } else beam = false;
    }
    int nb = n;
    // punto: dimensione angolare fissa vista dall'occhio, sempre visibile
    vm::Vec3 c = P(D);
    float s = v3len(v3sub(c, ep)) * tanf(C.crosshair_size * RAD);
    const int K = 12;
    for (int ring = 0; ring < 2; ring++) {
        float rr = ring == 0 ? 1.0f : 0.55f;
        DWORD col = ring == 0 ? 0x90400000 : 0xFFFF3030;
        for (int i = 0; i < K; i++) {
            float a0 = 6.2831853f * i / K, a1 = 6.2831853f * (i + 1) / K;
            auto Q = [&](float x, float y) { return V{c.x + (ex.x * x + ey.x * y) * s, c.y + (ex.y * x + ey.y * y) * s, c.z + (ex.z * x + ey.z * y) * s, col}; };
            v[n++] = Q(0, 0);
            v[n++] = Q(cosf(a0) * rr, sinf(a0) * rr);
            v[n++] = Q(cosf(a1) * rr, sinf(a1) * rr);
        }
    }
    float pr[16];
    memcpy(pr, proj, sizeof(pr));
    if (L.have_qr) { pr[10] = L.world_q; pr[14] = L.world_r; }
    IDirect3DStateBlock9* sb = nullptr;
    if (FAILED(dev->CreateStateBlock(D3DSBT_ALL, &sb))) return;
    D3DMATRIX I = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    dev->SetTransform(D3DTS_WORLD, &I);
    dev->SetTransform(D3DTS_VIEW, (const D3DMATRIX*)view);
    dev->SetTransform(D3DTS_PROJECTION, (const D3DMATRIX*)pr);
    dev->SetVertexShader(nullptr);
    dev->SetPixelShader(nullptr);
    dev->SetFVF(D3DFVF_XYZ | D3DFVF_DIFFUSE);
    dev->SetTexture(0, nullptr);
    dev->SetTexture(1, nullptr);
    dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
    dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_DIFFUSE);
    dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
    dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_DIFFUSE);
    dev->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
    dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
    dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
    dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
    dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    dev->SetRenderState(D3DRS_FOGENABLE, FALSE);
    dev->SetRenderState(D3DRS_LIGHTING, FALSE);
    dev->SetRenderState(D3DRS_STENCILENABLE, FALSE);
    dev->SetRenderState(D3DRS_CLIPPING, TRUE);
    dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
    if (beam) {   // il raggio si nasconde dietro al mondo e all'arma
        dev->SetRenderState(D3DRS_ZENABLE, TRUE);
        dev->SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
        pcvr::raw_draw_up(dev, D3DPT_TRIANGLELIST, nb / 3, v, sizeof(V));
    }
    dev->SetRenderState(D3DRS_ZENABLE, FALSE);
    pcvr::raw_draw_up(dev, D3DPT_TRIANGLELIST, (n - nb) / 3, v + nb, sizeof(V));
    sb->Apply();
    sb->Release();
}

// ------------------------------------------------------------------------------------------------------------
// Mirino nostro: un punto (due triangoli a croce) lungo la canna a crosshair_distance, senza profondita' (sempre visibile)
void draw_crosshair(IDirect3DDevice9* dev, const float view[16], const float proj[16]) {
    if (C.crosshair != "punto" || !A.active || !g_hand_ok[1]) return;
    const st::HandInfo& h = g_hand[1];
    float upm = cfg().vr_units_per_meter;
    vm::Quat q{h.q[0], h.q[1], h.q[2], h.q[3]};
    vm::Vec3 d = vm::qrot(q, {0, 0, 1}), r = vm::qrot(q, {1, 0, 0}), u = vm::qrot(q, {0, 1, 0});
    float D = C.crosshair_distance;
    vm::Vec3 bo, bd;
    barrel_ray(bo, bd, nullptr);   // la mira segue la canna
    vm::Vec3 c{(bo.x + d.x * D) * upm, (bo.y + d.y * D) * upm, (bo.z + d.z * D) * upm};
    float s = D * upm * tanf(C.crosshair_size * RAD);
    struct V { float x, y, z; DWORD col; };
    auto P = [&](float a, float b, DWORD col) { return V{c.x + (r.x * a + u.x * b) * s, c.y + (r.y * a + u.y * b) * s, c.z + (r.z * a + u.z * b) * s, col}; };
    const int N = 12;
    V v[N * 3 * 2];
    int n = 0;
    for (int ring = 0; ring < 2; ring++) {   // bordo scuro e punto chiaro
        float rr = ring == 0 ? 1.0f : 0.6f;
        DWORD col = ring == 0 ? 0xC0000000 : 0xFFFFE060;
        for (int i = 0; i < N; i++) {
            float a0 = 6.2831853f * i / N, a1 = 6.2831853f * (i + 1) / N;
            v[n++] = P(0, 0, col);
            v[n++] = P(cosf(a0) * rr, sinf(a0) * rr, col);
            v[n++] = P(cosf(a1) * rr, sinf(a1) * rr, col);
        }
    }
    IDirect3DStateBlock9* sb = nullptr;
    if (FAILED(dev->CreateStateBlock(D3DSBT_ALL, &sb))) return;
    D3DMATRIX I = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    dev->SetTransform(D3DTS_WORLD, &I);
    dev->SetTransform(D3DTS_VIEW, (const D3DMATRIX*)view);
    dev->SetTransform(D3DTS_PROJECTION, (const D3DMATRIX*)proj);
    dev->SetVertexShader(nullptr);
    dev->SetPixelShader(nullptr);
    dev->SetFVF(D3DFVF_XYZ | D3DFVF_DIFFUSE);
    dev->SetTexture(0, nullptr);
    dev->SetTexture(1, nullptr);
    dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
    dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_DIFFUSE);
    dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
    dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_DIFFUSE);
    dev->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
    dev->SetRenderState(D3DRS_ZENABLE, FALSE);
    dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
    dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
    dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
    dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    dev->SetRenderState(D3DRS_FOGENABLE, FALSE);
    dev->SetRenderState(D3DRS_LIGHTING, FALSE);
    dev->SetRenderState(D3DRS_STENCILENABLE, FALSE);
    dev->SetRenderState(D3DRS_CLIPPING, TRUE);
    dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
    pcvr::raw_draw_up(dev, D3DPT_TRIANGLELIST, n / 3, v, sizeof(V));
    sb->Apply();
    sb->Release();
}

void set_cvar_ptr(CVar** pp, float v) {
    if (!pp) return;
    __try {
        CVar* c = *pp;
        if (c && (c->integer != (int)v || c->value != v)) { c->integer = (int)v; c->value = v; }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

void set_nocull(int v = 1) {
    if (!eng::r_nocull) return;
    __try {
        CVar* c = *eng::r_nocull;
        if (c && c->integer != v) { c->integer = v; c->value = (float)v; }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

} // namespace

// ============================================================================================================
const char* name() { return "Medal of Honor: Allied Assault (id Tech 3, OpenGL)"; }

void init_process() {
    load_cfg();
    load_grips();
    eng::init();
    logf("mohaa: mira %s, comandi dai controller %s (girare %s %.0f gradi, movimento verso %s)",
         C.aim_hand ? "con la mano destra" : "con la levetta", C.controllers ? "attivi" : "spenti", C.turn.c_str(),
         C.snap_deg, C.move_dir.c_str());
}

// Terreno attorno alla testa ([mohaa] terrain_nocull = 1). Il gioco scarta le zone di terreno fuori da un cono attorno
// alla sua vista (ter_cull) e ne sceglie il dettaglio con la distanza lungo la sua direzione di vista (piano
// orizzontale). Con ter_cull 0 (come si faceva prima) le zone dietro la vista del gioco hanno distanza negativa e il
// gioco le suddivide al massimo: i triangoli del terreno finiscono e le liste si guastano (fine di m3l1b: giro senza
// fine a 0x4D3DB0-0x4D4F10, stack overflow, "RB_CheckOverflow" e crash a MOHAA.exe+0xB3281; tests\crash3..21).
// Ora ter_cull resta 1 e alla fine della preparazione del fotogramma del terreno (funzione che finisce a 0x4D37B7 /
// 0x4D37D9, agganci a 0x4D37B2 e 0x4D37C9) cono e piano del dettaglio si rifanno con la direzione della testa VR: direzione del cono 0xBF3148..50,
// vertice 0xBF3154..5C (= origine - direzione * r - (256, 256, 255), r ricavato dai valori del gioco), coseno^2 del
// mezzo angolo 0xBF317C (al massimo cos^2 70 gradi), piano del dettaglio 0xBF3460/64/68 (x, y della direzione,
// -(x*ox + y*oy)). L'origine resta la telecamera del gioco (0xBF3168..70). Solo in memoria.
// Riserva dei triangoli (15/12/2026, blocco dell'utente nel carro di m5l2a: 15 triangoli liberi su ~46000, stesso giro
// senza fine a 0x4D3DB0): col cono largo 70 gradi le zone dietro il piano del dettaglio sono molte di piu' che col cono
// del gioco, e in alto sul carro, su una mappa quasi tutta terreno, i triangoli finiscono. Si conta la riserva
// (triangoli liberi a 0x12F76B8) e, se scende sotto un quarto del massimo visto, il piano del dettaglio va indietro
// (shift unita': tutto il terreno conta piu' lontano, si divide meno); risale piano quando la riserva torna sopra meta'.
// Indirizzi per versione. Spearhead (18/12/2026): stessa coda della funzione (0x4E8150, fine a 0x4E84D6 / 0x4E84F8),
// variabili spostate (fsub 256/255 e far 768 uguali); triangoli liberi 0x15F0698 da tools\port_sig.py (0x4D4E32 ->
// 0x4E9CA2). Il terreno di Spearhead (t1l1, vicino al suolo) perdeva strisce ai bordi girando la testa: il cono era
// quello della vista del gioco (tests\sh_para10: 190 vertici diversi su 2349 con 30 gradi di imbardata).
struct TerAddrs { uintptr_t fw, ap, org, far_, k, lp, freet, s1, s2; BYTE o2[7]; };
const TerAddrs TER_AA = {0xBF3148, 0xBF3154, 0xBF3168, 0xBF3178, 0xBF317C, 0xBF3460, 0x12F76B8, 0x4D37B2, 0x4D37C9,
                         {0xC7, 0x05, 0x78, 0x31, 0xBF, 0x00, 0xF0}};
const TerAddrs TER_SH = {0xD98638, 0xD98644, 0xD98658, 0xD98668, 0xD9866C, 0xD98950, 0x15F0698, 0x4E84D1, 0x4E84E8,
                         {0xC7, 0x05, 0x68, 0x86, 0xD9, 0x00, 0xF0}};
const TerAddrs* g_ter = nullptr;
extern "C" uintptr_t g_ter_far_addr = 0;
struct TerHead { bool ok = false; float f[3]{}; int n = 0; float r = 0, k0 = 0, gf[3]{}, far_ = 0; int free_max = 0, free_min = 1 << 30; float shift = 0; } TERH;
extern "C" void __cdecl ter_head_apply() {
    if (!TERH.ok || !g_ter) return;
    float* fw = (float*)g_ter->fw; float* ap = (float*)g_ter->ap; float* org = (float*)g_ter->org;
    float* k = (float*)g_ter->k; float* lp = (float*)g_ter->lp;
    // r dal gioco: vertice = origine - f * r - 256 (componente con |f| piu' grande)
    int i = 0;
    for (int j = 1; j < 3; j++) if (fabsf(fw[j]) > fabsf(fw[i])) i = j;
    if (fabsf(fw[i]) < 0.3f) return;
    float r = (org[i] - (i == 2 ? 255.f : 256.f) - ap[i]) / fw[i];
    TERH.r = r; TERH.k0 = *k; TERH.far_ = *(float*)g_ter->far_;
    for (int j = 0; j < 3; j++) TERH.gf[j] = fw[j];
    if (!std::isfinite(r) || r < 0 || r > 100000) return;
    for (int j = 0; j < 3; j++) fw[j] = TERH.f[j];
    ap[0] = org[0] - TERH.f[0] * r - 256.f;
    ap[1] = org[1] - TERH.f[1] * r - 256.f;
    ap[2] = org[2] - TERH.f[2] * r - 255.f;
    const float kmax = 0.1170f;   // cos^2(70 gradi): cono largo come il campo del visore e oltre
    if (*k > kmax) *k = kmax;
    lp[0] = TERH.f[0]; lp[1] = TERH.f[1];
    static const int fake = (getenv)("PCVR_TER_RESERVE") ? atoi((getenv)("PCVR_TER_RESERVE")) : 0;   // prova: riserva finta piu' piccola
    int fr = *(const int*)g_ter->freet - fake;
    if (fr > TERH.free_max) TERH.free_max = fr;
    if (fr < TERH.free_min) TERH.free_min = fr;
    if (TERH.free_max > 1000) {
        if (fr < TERH.free_max / 16) TERH.shift += 1024;
        else if (fr < TERH.free_max / 4) TERH.shift += 128;
        else if (fr > TERH.free_max / 2) TERH.shift -= 8;
        TERH.shift = (std::max)(0.0f, (std::min)(8192.0f, TERH.shift));
    }
    lp[2] = -(TERH.f[0] * org[0] + TERH.f[1] * org[1]) + TERH.shift;
    TERH.n++;
}
extern "C" __declspec(naked) void ter_head_stub1() {   // al posto di 0x4D37B2: fstp st(0); add esp,0x10; ret
    __asm {
        fstp st(0)
        add esp, 0x10
        pushad
        call ter_head_apply
        popad
        ret
    }
}
extern "C" __declspec(naked) void ter_head_stub2() {   // al posto di 0x4D37C9: mov [0xBF3178],0x497423F0 e il resto
    __asm {                                             // (0x4D37D3..: fstp st(0); pop esi; add esp,0x10; ret)
        push eax
        mov eax, dword ptr [g_ter_far_addr]
        mov dword ptr [eax], 0x497423F0
        pop eax
        fstp st(0)
        pop esi
        add esp, 0x10
        pushad
        call ter_head_apply
        popad
        ret
    }
}
int ter_head_patch() {   // 1 = agganciato ora, 0 = gia' fatto, -1 = codice diverso
    if (!eng::X) return -1;
    g_ter = eng::is_spearhead() ? &TER_SH : &TER_AA;
    g_ter_far_addr = g_ter->far_;
    struct Site { uintptr_t a; BYTE orig[7]; int n; void* to; } sites[2] = {
        {g_ter->s1, {0xDD, 0xD8, 0x83, 0xC4, 0x10, 0xC3}, 6, (void*)&ter_head_stub1},
        // 0x4D37C9 (10 byte, raggiunto da jle a 0x4D379B); non 0x4D37D3: a 0x4D37D5 saltano 0x4D3470 e 0x4D3695
        {g_ter->s2, {}, 7, (void*)&ter_head_stub2}};
    memcpy(sites[1].orig, g_ter->o2, 7);
    int done = 0;
    for (auto& t : sites) {
        BYTE* a = (BYTE*)t.a;
        int32_t rel = (int32_t)((uintptr_t)t.to - (t.a + 5));
        __try {
            if (a[0] == 0xE9 && *(int32_t*)(a + 1) == rel) { done++; continue; }
            if (memcmp(a, t.orig, t.n) != 0) return -1;
        } __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
    }
    if (done == 2) return 0;
    for (auto& t : sites) {
        BYTE* a = (BYTE*)t.a;
        DWORD old;
        if (!VirtualProtect(a, t.n, PAGE_EXECUTE_READWRITE, &old)) return -1;
        a[0] = 0xE9;
        *(int32_t*)(a + 1) = (int32_t)((uintptr_t)t.to - (t.a + 5));
        for (int j = 5; j < t.n; j++) a[j] = 0x90;
        VirtualProtect(a, t.n, old, &old);
        FlushInstructionCache(GetCurrentProcess(), a, t.n);
    }
    return 1;
}
// prova (PCVR_TER_LOG): zone di terreno che hanno passato lo scarto nell'ultimo fotogramma (lista a tr.world+0x3F8,
// successiva a +0x90; tr.world = [0x1313D80]) e quante sono in tutto (tr.world+0x3F0), ogni 60 fotogrammi
void ter_count_log() {
    static const bool tl = (getenv)("PCVR_TER_LOG") != nullptr;   // (getenv): senza la cache (C2712 con __try)
    static int tc = 0;
    if (!tl || tc++ % 60 || !eng::X || !g_ter) return;
    __try {
        int tot = -1, vis = -1;   // zone: solo Allied Assault (campi di tr.world in Spearhead non verificati)
        if (!eng::is_spearhead()) {
            const BYTE* w = *(const BYTE* const*)0x1313D80;
            if (!w) return;
            tot = *(const int*)(w + 0x3F0); vis = 0;
            const BYTE* q = *(const BYTE* const*)(w + 0x3F8);
            while (q && vis < 100000) { vis++; q = *(const BYTE* const*)(q + 0x90); }
        }
        if (eng::is_spearhead()) {
            const BYTE* lk = *(const BYTE* const*)0x15F06D0;
            logf("mohaa: (prova) terreno di Spearhead: [0x160D4B0] = %d, ter_lock %d, conta %d, lontano %.0f, k %.3f, dir %.2f %.2f %.2f",
                 *(const int*)0x160D4B0, lk ? *(const int*)(lk + 0x20) : -1, *(const int*)0xD98664, *(const float*)0xD98668,
                 *(const float*)0xD9866C, ((const float*)0xD98638)[0], ((const float*)0xD98638)[1], ((const float*)0xD98638)[2]);
        }
        logf("mohaa: (prova) terreno: %d zone su %d passano lo scarto; r %.0f, k del gioco %.3f, lontano %.0f, vista del gioco %.2f %.2f %.2f, testa %.2f %.2f %.2f (%s); triangoli liberi %d (minimo %d, massimo %d), piano del dettaglio indietro di %.0f",
             vis, tot, TERH.r, TERH.k0, TERH.far_, TERH.gf[0], TERH.gf[1], TERH.gf[2], TERH.f[0], TERH.f[1], TERH.f[2], TERH.ok ? "si'" : "no",
             *(const int*)g_ter->freet, TERH.free_min, TERH.free_max, TERH.shift);
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}
// prova (PCVR_INV_LOG): entita' del giocatore (proprietario +0x3F0 = giocatore) con tabella virtuale e campi del
// giocatore che le puntano (per trovare l'arma attiva), ogni 120 fotogrammi
void inv_probe() {
    static const bool on = (getenv)("PCVR_INV_LOG") != nullptr;   // (getenv): senza la cache (C2712 con __try)
    static int cnt = 0;
    if (!on || cnt++ % 120) return;
    HMODULE gm = GetModuleHandleA("gamex86.dll");
    if (!gm) return;
    const BYTE* gl = (const BYTE*)gm + 0x215718;
    __try {
        const BYTE* ge = *(const BYTE* const*)(gl + 0x90);
        int sz = *(const int*)(gl + 0x94), n = *(const int*)(gl + 0x98);
        if (!ge || sz != 0x364 || n < 2 || n > 4096) return;
        const BYTE* pl = *(const BYTE* const*)(ge + 0x308);
        if (!pl) return;
        for (int i = 1; i < n; i++) {
            const BYTE* e = *(const BYTE* const*)(ge + (size_t)i * sz + 0x308);
            if (!e || *(const BYTE* const*)(e + 0x3F0) != pl) continue;
            char b[600]; int k = 0;
            for (int j = 0; j < 0x1800 && k < 500; j += 4)
                if (*(const BYTE* const*)(pl + j) == e) k += sprintf(b + k, " +%X", j);
            logf("mohaa: (prova) inventario: entita' %d tabella RVA %X, puntata dal giocatore a:%s", i,
                 (unsigned)(*(const uintptr_t*)e - (uintptr_t)gm), b);
            // stringhe dell'entita': char* diretto o str (puntatore a strdata con char* in testa)
            for (int j = 0; j < 0x600; j += 4) {
                const char* cs[2] = {nullptr, nullptr};
                const BYTE* pp = *(const BYTE* const*)(e + j);
                if ((uintptr_t)pp < 0x10000) continue;
                if (!IsBadReadPtr(pp, 4)) {
                    cs[0] = (const char*)pp;
                    const char* q = *(const char* const*)pp;
                    if ((uintptr_t)q >= 0x10000 && !IsBadReadPtr(q, 32)) cs[1] = q;
                }
                for (int c = 0; c < 2; c++) {
                    const char* t = cs[c];
                    if (!t || IsBadReadPtr(t, 32)) continue;
                    int L = 0;
                    while (L < 60 && t[L] >= 32 && t[L] < 127) L++;
                    if (L >= 3 && L < 60 && t[L] == 0) logf("mohaa: (prova) inventario: entita' %d +%X %s \"%s\"", i, j, c ? "str" : "char*", t);
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}
// direzione della testa nel mondo per ter_head_apply (a ogni fotogramma; beccheggio al massimo 80 gradi come il gioco)
void ter_head_update() {
    float hq[4], hp[3];
    TERH.ok = false;
    if (!C.terrain_nocull || !A.active || !g_have_view || !st::head_pose(hq, hp)) return;
    vm::Vec3 d = vm::qrot(vm::Quat{hq[0], hq[1], hq[2], hq[3]}, {0, 0, 1});
    float df[3] = {d.x, d.y, d.z};
    vm::Vec3 w = body_to_world(df, false);
    float h = sqrtf(w.x * w.x + w.y * w.y), l = v3len(w);
    if (l < 1e-3f || h < 1e-4f) return;
    float pitch = atan2f(w.z, h);
    const float lim = 80.f * RAD;
    if (pitch > lim) pitch = lim;
    if (pitch < -lim) pitch = -lim;
    TERH.f[0] = cosf(pitch) * w.x / h; TERH.f[1] = cosf(pitch) * w.y / h; TERH.f[2] = sinf(pitch);
    TERH.ok = true;
}

// Scarto dalla testa ([mohaa] cull_head = 1, al posto di nocull). Con nocull il gioco disegnava tutta la mappa attorno
// (r_nocull 1 + planeBits 0 nei nodi del BSP): in m3l3 976 draw per fotogramma contro ~375 con lo scarto del gioco
// (tests\perf4 / perf5), e ogni draw si ridisegna per i due occhi: 78 fps invece di 90+ nella prova, 42-60 nella
// sessione dell'utente. Lo scarto del gioco pero' usa la sua vista (la mano, con un'arma), non la testa. Qui:
// R_SetupFrustum (0x49BA60) costruisce i 4 piani della vista (tr.viewParms.frustum a 0x1314544, 0x14 byte: normale,
// distanza a +0xC, tipo a +0x10, signbits a +0x11; origine della vista a 0x13143C4); a 0x49BC47 (mov eax,[0x1314680],
// subito dopo i 4 piani) un salto a fr_head_stub li riscrive attorno alla direzione della testa nel mondo: 75 gradi
// di lato e 70 in alto/basso dall'asse (il visore ne vede ~55), con la punta 40 unita' (~75 cm) dietro la telecamera
// (passi veri, occhi fuori dall'origine del gioco). Senza testa (menu, filmati senza mira): piani che accettano tutto.
// Vale anche per il cielo (portale, stessa direzione) e per gli oggetti (R_CullLocalBox usa gli stessi piani).
struct FrHead { bool ok = false; float f[3], l[3], u[3]; } FRH;
int g_fr_head = 0;   // 1 = agganciato e attivo
void fr_head_update() {
    float hq[4], hp[3];
    FRH.ok = false;
    if (!g_fr_head || !A.active || !g_have_view || !st::head_pose(hq, hp)) return;
    vm::Quat q{hq[0], hq[1], hq[2], hq[3]};
    vm::Vec3 b[3] = {vm::qrot(q, {0, 0, 1}), vm::qrot(q, {1, 0, 0}), vm::qrot(q, {0, 1, 0})};
    float* out[3] = {FRH.f, FRH.l, FRH.u};
    for (int i = 0; i < 3; i++) {
        float v[3] = {b[i].x, b[i].y, b[i].z};
        vm::Vec3 w = body_to_world(v, false);
        float l = v3len(w);
        if (!(l > 1e-3f)) return;
        out[i][0] = w.x / l; out[i][1] = w.y / l; out[i][2] = w.z / l;
    }
    FRH.ok = true;
}
extern "C" void __cdecl fr_head_apply() {
    BYTE* pl = (BYTE*)eng::X->frustum;
    const float* org = (const float*)eng::X->vp_origin;
    if (!FRH.ok) {   // tutto dentro
        for (int i = 0; i < 4; i++) {
            float* n = (float*)(pl + i * 0x14);
            n[0] = 0; n[1] = 0; n[2] = 1; n[3] = -1e9f;
            pl[i * 0x14 + 0x10] = 3;
            pl[i * 0x14 + 0x11] = 0;
        }
        return;
    }
    const float H = 75.0f * 0.0174532925f, V = 70.0f * 0.0174532925f, back = 40.0f;
    float apex[3];
    for (int k = 0; k < 3; k++) apex[k] = org[k] - FRH.f[k] * back;
    const float sh = sinf(H), ch = cosf(H), sv = sinf(V), cv = cosf(V);
    for (int i = 0; i < 4; i++) {
        float* n = (float*)(pl + i * 0x14);
        const float* side = i < 2 ? FRH.l : FRH.u;
        float s = i < 2 ? sh : sv, c = i < 2 ? ch : cv, sg = (i & 1) ? -1.0f : 1.0f;
        BYTE bits = 0;
        for (int k = 0; k < 3; k++) {
            n[k] = FRH.f[k] * s + sg * side[k] * c;
            if (n[k] < 0) bits |= (BYTE)(1 << k);
        }
        n[3] = n[0] * apex[0] + n[1] * apex[1] + n[2] * apex[2];
        pl[i * 0x14 + 0x10] = 3;
        pl[i * 0x14 + 0x11] = bits;
    }
}
extern "C" __declspec(naked) void fr_head_stub() {   // al posto di 0x49BC47: mov eax,[0x1314680]; poi 0x49BC4C
    __asm {
        pushad
        pushfd
        call fr_head_apply
        popfd
        popad
        mov eax, dword ptr [eng::g_fr_var]
        mov eax, dword ptr [eax]
        push dword ptr [eng::g_fr_ret]
        ret
    }
}
int fr_head_patch() {   // 1 = agganciato ora, 0 = gia' fatto, -1 = codice diverso
    if (!eng::X) return -1;
    BYTE* a = (BYTE*)eng::X->fr_site;
    const BYTE* orig = eng::X->fr_orig;
    int32_t rel = (int32_t)((uintptr_t)&fr_head_stub - (eng::X->fr_site + 5));
    __try {
        if (a[0] == 0xE9 && *(int32_t*)(a + 1) == rel) return 0;
        if (memcmp(a, orig, 5) != 0) return -1;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
    DWORD old;
    if (!VirtualProtect(a, 5, PAGE_EXECUTE_READWRITE, &old)) return -1;
    a[0] = 0xE9;
    *(int32_t*)(a + 1) = rel;
    VirtualProtect(a, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), a, 5);
    return 1;
}

void unhook() {
    hooks_unhook();
    __try {
        if (!eng::X) return;
        BYTE* a = (BYTE*)eng::X->fr_site;
        if (a[0] == 0xE9 && *(int32_t*)(a + 1) == (int32_t)((uintptr_t)&fr_head_stub - (eng::X->fr_site + 5))) write_code(a, eng::X->fr_orig, 5);
        if (!g_ter) return;
        static const BYTE t1[6] = {0xDD, 0xD8, 0x83, 0xC4, 0x10, 0xC3};
        a = (BYTE*)g_ter->s1;
        if (a[0] == 0xE9 && *(int32_t*)(a + 1) == (int32_t)((uintptr_t)&ter_head_stub1 - (g_ter->s1 + 5))) write_code(a, t1, 6);
        a = (BYTE*)g_ter->s2;
        if (a[0] == 0xE9 && *(int32_t*)(a + 1) == (int32_t)((uintptr_t)&ter_head_stub2 - (g_ter->s2 + 5))) write_code(a, g_ter->o2, 7);
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

void init() {
    if (C.cull_head) {
        int r = fr_head_patch();
        g_fr_head = r >= 0 ? 1 : 0;
        logf("mohaa: scarto del gioco dalla testa %s", r > 0 ? "agganciato (in memoria)" : r == 0 ? "gia' agganciato"
             : "NON agganciato: codice diverso dal previsto (si torna a nocull)");
    }
    if (C.nocull && !g_fr_head)
        logf("mohaa: scarto dei nodi della mappa fuori dalla vista del gioco %s", eng::world_node_cull(false)
             ? "tolto (in memoria)" : "NON tolto: codice diverso dal previsto");
    if (C.terrain_nocull) {
        int r = ter_head_patch();
        logf("mohaa: terreno: cono e dettaglio dalla testa %s", r > 0 ? "agganciati (in memoria)" : r == 0 ? "gia' agganciati" : "NON agganciati: codice diverso dal previsto");
    }
    logf("mohaa: cielo all'infinito %d, mirino %s a %.1f m, impugnatura %.1f %.1f %.1f unita', r_nocull %d",
         C.sky_infinite, C.crosshair.c_str(), C.crosshair_distance, C.grip[0], C.grip[1], C.grip[2], C.nocull && !g_fr_head);
}

int sig_from_active_model(int* changed = nullptr, bool fresh = false);   // fresh: senza la risposta tenuta 15 fotogrammi
void on_frame_begin(IDirect3DDevice9*) {
    g_frame_no++;
    g_cam_ents.clear();
    F_last = F;
    F = Frame{};
    if (getenv("PCVR_PORTAL_LOG") && g_frame_no % 5 == 0)
        logf("mohaa: (prova) portale: fotogramma prima %d draw del portale, %d mondo, %d cielo; pulizia %d", F_last.portal, F_last.world, F_last.sky, g_portal_prev);
    g_portal_now = g_portal_prev;
    g_portal_prev = false;
    if (g_weapon_sig_frame != g_weapon_sig && g_weapon_sig_frame) {
        const Grip* gr = grip_for(g_weapon_sig_frame);
        static std::vector<int> logged;
        if (std::find(logged.begin(), logged.end(), g_weapon_sig_frame) == logged.end() && logged.size() < 64) {
            logged.push_back(g_weapon_sig_frame);
            int learned = 0;
            for (auto& ts : g_tex_sig) if (ts.first == g_weapon_tex_frame) learned = ts.second;
            const Grip* gl = learned ? grip_for(learned) : nullptr;
            char parts[96] = ""; size_t pl = 0;   // pezzi (vertici dei draw, in ordine): varianti del modello nei log degli utenti
            for (int i = 0; i < g_sig_nparts && pl + 8 < sizeof parts; i++)
                pl += (size_t)snprintf(parts + pl, sizeof parts - pl, i ? " + %d" : "%d", g_sig_parts[i]);
            logf("mohaa: arma in mano: firma %d (%s%s; draw %s)", g_weapon_sig_frame,
                 gr ? gr->name : gl ? gl->name : "sconosciuta: impugnatura weapon_grip", !gr && gl ? ", riconosciuta dalla texture" : "", parts);
        }
    }
    // da quando c'e' la texture dell'arma di questo fotogramma (senza interruzioni)
    static IDirect3DBaseTexture9* tex_run = nullptr;
    static int tex_since = 0;
    if (g_weapon_tex_frame != tex_run) { tex_run = g_weapon_tex_frame; tex_since = g_frame_no; }
    // firme disegnate con ogni texture: primo e ultimo fotogramma (per le armi con la stessa texture, sotto)
    struct TexSigSeen { IDirect3DBaseTexture9* tex; int sig, first, last; };
    static std::vector<TexSigSeen> tss;
    if (A.frames_2d > 30) tss.clear();   // caricamento: texture nuove
    if (g_weapon_sig_frame && g_weapon_tex_frame) {
        bool f = false;
        for (auto& e : tss) if (e.tex == g_weapon_tex_frame && e.sig == g_weapon_sig_frame) { e.last = g_frame_no; f = true; break; }
        if (!f && tss.size() < 512) tss.push_back({g_weapon_tex_frame, g_weapon_sig_frame, g_frame_no, g_frame_no});
    }
    if (g_weapon_sig_frame) {
        g_weapon_sig = g_weapon_sig_frame;
        const Grip* gr = grip_for(g_weapon_sig);
        // prova (PCVR_SIG_UNKNOWN=<firma>): quella firma come se non fosse in tabella (varianti del modello di altri
        // giocatori, che qui non si riproducono: issue 3, Springfield 1147)
        if (const char* su = getenv("PCVR_SIG_UNKNOWN")) if (atoi(su) == g_weapon_sig) gr = nullptr;
        int learned = 0;
        for (auto& ts : g_tex_sig) if (ts.first == g_weapon_tex_frame) learned = ts.second;
        if (gr && g_weapon_tex_frame && !learned) {
            g_tex_sig.push_back({g_weapon_tex_frame, gr->sig});
            g_tex_model.push_back({g_weapon_tex_frame, active_weapon_model(true)});
        }
        if (!gr && learned) {
            const char* cur = active_weapon_model();
            const std::string* lm = nullptr;
            for (auto& tm : g_tex_model) if (tm.first == g_weapon_tex_frame) lm = &tm.second;
            if (cur[0] && lm && !lm->empty() && *lm != cur) {
                static int nlog = 0;
                if (nlog++ < 10) logf("mohaa: arma in mano: firma %d con la texture di %s ma il modello e' %s: non riconosciuta dalla texture", g_weapon_sig, lm->c_str(), cur);
            } else gr = grip_for(learned);
        }
        // sulla mitragliatrice l'arma in mano del gioco resta quella di prima: la MG non si impara come quell'arma
        if (!gr && g_weapon_tex_frame && !learned && !mg_mounted()) {
            // variante del modello mai vista (MP40 di Spearhead appena preso: 987 per tutta la prova, tests\sh_laser5):
            // l'arma in mano del gioco dice qual e'; la texture si impara come con le firme della tabella
            // solo se quest'arma e' comparsa dopo il cambio del modello nel gioco: mentre si mette via l'arma di prima
            // il gioco ha gia' quella nuova (G43 imparato come Thompson cambiando arma con la selezione, 22/12/2026)
            // nome letto adesso, non quello tenuto 15 fotogrammi: un'arma comparsa in quella finestra ereditava il nome
            // dell'arma di prima (MP40 e Thompson prese per il Kar98 da cecchino col cecchino non riconosciuto, armi HD:
            // log di un utente 29/12, tests\copia_log_mp40_hd_20261229)
            int changed = 0;
            int ms = sig_from_active_model(&changed, true);
            bool shared = false;
            if (ms && tex_since < changed) {
                // texture comparsa prima del cambio: di solito e' l'arma di prima che scende. Ma Kar98 e Kar98 da cecchino
                // hanno la stessa texture: il cecchino preso dopo il Kar98 non si riconosceva mai (senza mirino, e il
                // modello del gioco richiesto a ogni fotogramma). Si accetta una firma mai vista con questa texture prima
                // del cambio, se da 45 fotogrammi nessuna firma di prima del cambio si e' piu' vista (nel cambio
                // dell'utente il Kar98 che scendeva aveva per 13 fotogrammi una variante nuova, 2534)
                bool cur_new = false, old_gone = true;
                for (auto& e : tss) {
                    if (e.tex != g_weapon_tex_frame) continue;
                    if (e.sig == g_weapon_sig && e.first >= changed) cur_new = true;
                    if (e.first < changed && g_frame_no - e.last < 45) old_gone = false;
                }
                shared = cur_new && old_gone && g_frame_no - changed >= 45;
                if (!shared) ms = 0;
            }
            if (ms && (gr = grip_for(ms)) != nullptr) {
                g_tex_sig.push_back({g_weapon_tex_frame, ms});
                g_tex_model.push_back({g_weapon_tex_frame, active_weapon_model(true)});
                logf("mohaa: arma in mano: firma %d riconosciuta dal modello del gioco (%s%s)", g_weapon_sig, gr->name,
                     shared ? "; stessa texture dell'arma di prima, firma nuova" : "");
            }
        }
        g_cur_grip = gr;
    }
    // geometria dell'arma del fotogramma finito -> bocca imparata (solo armi non in tabella: le altre sono misurate)
    g_geo = g_geo_frame;
    g_geo_frame = WpnGeo{};
    g_cur_auto = nullptr;
    if (g_weapon_tex_frame) {
        AutoMuzzle* am = nullptr;
        for (auto& a : g_auto_mz) if (a.tex == g_weapon_tex_frame) am = &a;
        if (g_geo.ok && g_geo.n_tip > 0 && !RW.frozen) {
            float t[3] = {g_geo.xmax, g_geo.ty / g_geo.n_tip, g_geo.tz / g_geo.n_tip};
            float len = g_geo.xmax - g_geo.xmin;
            if (!am && g_auto_mz.size() < 32) { g_auto_mz.push_back({g_weapon_tex_frame, {t[0], t[1], t[2]}, len, 0}); am = &g_auto_mz.back(); }
            if (am && am->n < 60) {
                float k = 1.0f / (am->n + 1);
                for (int i = 0; i < 3; i++) am->pm[i] += (t[i] - am->pm[i]) * k;
                am->len += (len - am->len) * k;
                if (++am->n == 60)
                    logf("mohaa: arma in mano: bocca della canna imparata dal modello %.1f %.1f %.1f, lunghezza %.0f unita' (%s)",
                         am->pm[0], am->pm[1], am->pm[2], am->len, g_cur_grip ? g_cur_grip->name : "non in tabella");
            }
        }
        if (am && am->n >= 60) g_cur_auto = am;
    }
    if (g_weapon_tex_frame) g_weapon_tex_last = g_weapon_tex_frame;
    g_weapon_sig_frame = 0;
    g_sig_nparts = 0;
    g_weapon_tex_frame = nullptr;
    VF.frame_worlds.clear();
    g_have_view = false;
    g_view_vf = false;
    read_hands();
    // mira con la mano in questo fotogramma: in partita (dopo almeno un fotogramma 3D) e con il controller destro
    bool want = C.aim_hand && C.controllers && eng::ok && g_have_mode && A.frames_2d == 0 && A.no_follow < 45 && !g_vehicle;
    A.active = want && A.init;
    // primi 3 secondi dopo l'inizio del corpo: vista, angoli del client e scarto nel log (diagnosi dell'avvio)
    static int since = -1;
    if (!A.init) since = -1;
    else if (++since <= 270 && since % 15 == 0 && eng::viewangles) {
        vm::Mat4 m;
        float vy = vf_read(m) ? axes_of(m).yaw : -999;
        logf("mohaa: (avvio %d) draw del mondo con vista/modo %d/%d, vista %.2f, modo %.2f, cl.viewangles %.2f, scarto %.2f%s, corpo %.2f, mira %s", since, g_vf_n, g_mode_n, vy, axes_of(g_last_mode).yaw, eng::viewangles[1], H.off_yaw, H.have_off ? "" : " (non stimato)", A.body_yaw,
             A.active ? "attiva" : "spenta");
    }
}

int g_gasmask_frame = -100;   // ultimo fotogramma in cui il gioco ha disegnato la maschera antigas
int g_fade_frame = -100;      // ultimo fotogramma con una dissolvenza a tutto schermo del gioco
DWORD g_fade_color = 0;       // suo colore (ARGB, alfa = copertura)
Target classify(const DrawInfo& d) {
    g_kind = Kind::Other;
    g_draw_portal = false;
    g_part.on = false;   // (prima solo piu' avanti: restava acceso dal draw prima nei draw usciti presto, tests\omaha_bianco1)
    D3DVIEWPORT9 vp;
    d.dev->GetViewport(&vp);
    if (!d.perspective || d.shader || d.pretransformed) {
        // 2D: il mirino del gioco (widget 16x16 al centro) con la mira con la mano non serve (non e' dove va il colpo)
        IDirect3DSurface9* rt = nullptr;
        int bw = 800, bh = 600;
        if (SUCCEEDED(d.dev->GetRenderTarget(0, &rt))) {
            D3DSURFACE_DESC sd;
            rt->GetDesc(&sd);
            bw = (int)sd.Width; bh = (int)sd.Height;
            rt->Release();
        }
        // Spearhead: il mirino e' un quadrato 16x16 al centro col riquadro a tutto schermo (tests\sh_gar6, draw 491:
        // 392..408 x 292..308 su 800x600), non un riquadro piccolo come in AA
        bool sh_cross = false;
        if (d.verts == 4 && vp.Width >= (DWORD)bw * 3 / 4 && vp.Height >= (DWORD)bh * 3 / 4) {
            const float (*xyz)[3] = nullptr;
            int n = pcvr::gl_last_positions(&xyz);
            if (n == 4 && xyz) {
                float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f;
                for (int k = 0; k < 4; k++) {
                    x0 = (std::min)(x0, xyz[k][0]); x1 = (std::max)(x1, xyz[k][0]);
                    y0 = (std::min)(y0, xyz[k][1]); y1 = (std::max)(y1, xyz[k][1]);
                }
                float w = x1 - x0, h = y1 - y0;
                sh_cross = w >= 4 && w <= 64 && h >= 4 && h <= 64 && fabsf(w - h) < 1 &&
                           fabsf((x0 + x1) * 0.5f - vp.Width * 0.5f) < 3 && fabsf((y0 + y1) * 0.5f - vp.Height * 0.5f) < 3;
            }
        }
        if (sh_cross || is_crosshair_vp(vp, bw, bh)) {
            F.cross++;
            if (C.crosshair == "no" || ((C.crosshair == "punto" || C.crosshair == "laser") && A.active)) return Target::Skip;
            return Target::Hud;
        }
        // maschera 2D del binocolo (textures/hud/binocularsoverlay.tga, 256x256 con alfa, 4 quadranti a tutto schermo):
        // nel visore ci sono gli oculari veri
        if (C.binoculars && binoc_in_hand()) {
            IDirect3DBaseTexture9* bt = nullptr;
            if (SUCCEEDED(d.dev->GetTexture(0, &bt)) && bt) {
                bool mask = false;
                if (bt->GetType() == D3DRTYPE_TEXTURE) {
                    D3DSURFACE_DESC td;
                    if (SUCCEEDED(((IDirect3DTexture9*)bt)->GetLevelDesc(0, &td)))
                        mask = td.Width == 256 && td.Height == 256 && td.Format == D3DFMT_A8R8G8B8 && vp.Width >= (DWORD)bw * 3 / 4;
                }
                bt->Release();
                if (mask) return Target::Skip;
            }
        }
        // maschera antigas (textures/hud/gasmask_overlay.tga, 512x256 con alfa, a tutto schermo): fuori dal pannello
        // HUD, disegnata negli occhi attaccata al visore (draw_gasmask)
        if (C.gasmask_fov > 0 && d.prims <= 2 && vp.Width >= (DWORD)bw * 3 / 4 && vp.Height >= (DWORD)bh * 3 / 4) {
            IDirect3DBaseTexture9* bt = nullptr;
            bool mask = false;
            if (SUCCEEDED(d.dev->GetTexture(0, &bt)) && bt) {
                if (bt->GetType() == D3DRTYPE_TEXTURE) {
                    D3DSURFACE_DESC td;
                    if (SUCCEEDED(((IDirect3DTexture9*)bt)->GetLevelDesc(0, &td)))
                        mask = td.Width == 512 && td.Height == 256 && td.Format == D3DFMT_A8R8G8B8;
                }
                bt->Release();
            }
            if (mask) { g_gasmask_frame = g_frame_no; return Target::Skip; }
        }
        // dissolvenza del gioco (script: fadeout / fadein; fine di Spearhead, tests\sh_finale4 draw 553): rettangolo 2D
        // senza texture a tutto schermo, colore uniforme. Sul pannello HUD diventava un riquadro nero di 1 m davanti
        // alla testa col mondo visibile attorno (utente 29/12: "errore nella gestione della telecamera durante l'ultima
        // scena"): si stende invece su tutta la vista dei due occhi (draw_fade)
        if (C.screen_fade && d.up_vertices && d.up_count >= 3 && d.up_count <= 6 && d.prims >= 1 && d.prims <= 2 && A.init) {
            IDirect3DBaseTexture9* bt = nullptr;
            bool tex = SUCCEEDED(d.dev->GetTexture(0, &bt)) && bt;
            if (bt) bt->Release();
            DWORD fvf = 0;
            d.dev->GetFVF(&fvf);
            // posizione all'inizio del vertice, poi (con le funzioni fisse) normale e colore
            int co = -1;
            if ((fvf & D3DFVF_DIFFUSE) && !(fvf & D3DFVF_XYZRHW)) {
                co = (fvf & D3DFVF_POSITION_MASK) == D3DFVF_XYZW ? 16 : (fvf & D3DFVF_POSITION_MASK) == D3DFVF_XYZ ? 12 : -1;
                if (co >= 0 && (fvf & D3DFVF_NORMAL)) co += 12;
            }
            if (!tex && co >= 0 && d.up_stride >= (unsigned)co + 4) {
                const BYTE* v = (const BYTE*)d.up_vertices;
                float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f;
                DWORD c0 = *(const DWORD*)(v + co);
                bool same = true;
                for (unsigned k = 0; k < d.up_count; k++) {
                    const float* p = (const float*)(v + (size_t)k * d.up_stride);
                    x0 = (std::min)(x0, p[0]); x1 = (std::max)(x1, p[0]);
                    y0 = (std::min)(y0, p[1]); y1 = (std::max)(y1, p[1]);
                    if (*(const DWORD*)(v + (size_t)k * d.up_stride + co) != c0) same = false;
                }
                DWORD bl = 0, sb = 0, db = 0;
                d.dev->GetRenderState(D3DRS_ALPHABLENDENABLE, &bl);
                d.dev->GetRenderState(D3DRS_SRCBLEND, &sb);
                d.dev->GetRenderState(D3DRS_DESTBLEND, &db);
                bool std_blend = !bl || (sb == D3DBLEND_SRCALPHA && db == D3DBLEND_INVSRCALPHA);
                if (getenv("PCVR_FADE_LOG") && g_frame_no % 30 == 0)
                    logf("mohaa: (prova) 2D senza texture draw %d: %u vertici, %.0f..%.0f x %.0f..%.0f, colore %08lX%s, fusione %lu %lu %lu, vp %lux%lu",
                         d.index, d.up_count, x0, x1, y0, y1, (unsigned long)c0, same ? "" : " (non uniforme)", bl, sb, db, vp.Width, vp.Height);
                if (same && std_blend && x0 <= 1 && y0 <= 1 && x1 >= vp.Width - 1.0f && y1 >= vp.Height - 1.0f) {
                    if (!bl) c0 |= 0xFF000000u;
                    static bool said = false;
                    if (!said) { said = true; logf("mohaa: dissolvenza del gioco a tutto schermo (colore %08lX): su tutta la vista", (unsigned long)c0); }
                    // piu' rettangoli nello stesso fotogramma (in Spearhead uno trasparente, colore 00B2990C, a ogni
                    // fotogramma, sh_finale9): vale il piu' coprente
                    if (g_fade_frame != g_frame_no || (c0 >> 24) > (g_fade_color >> 24)) g_fade_color = c0;
                    g_fade_frame = g_frame_no;
                    return Target::Skip;
                }
            }
        }
        F.hud++;
        return Target::Auto;
    }
    d.dev->GetTransform(D3DTS_VIEW, &g_draw_view);
    mg_learn_world_model(d);
        ent_dump_probe(d);
    // vista del fotogramma dalla memoria del renderer gia' dal primo draw 3D: il cielo viene disegnato prima del mondo
    // e senza la vista non avrebbe la correzione del corpo (body_transform), cioe' seguirebbe la mira della mano
    if (!g_have_view) {
        vm::Mat4 m;
        take_frame_view();
    }
    bone_probe();   // dopo la vista del fotogramma (serve all'IK del braccio sinistro)
    if (vp.MinZ >= 0.99f) {
        if (!g_have_view && g_have_mode) { g_view = g_last_mode; g_have_view = true; }
        F.sky++;
        if (C.sky_infinite) g_kind = Kind::Sky;
        return Target::Eyes;
    }
    if (g_portal_now && vp.MaxZ > 0.31f) {
        if (g_portal_scale_frame != g_frame_no) {   // una volta per fotogramma: scala della miniatura
            g_portal_scale_frame = g_frame_no;
            vm::Mat4 b;
            vm::Vec3 mc;
            if (bev_read(b) && view_origin(mc)) {
                vm::Vec3 pc = cam_pos(b);
                if (!g_portal_have_ref) { g_portal_ref_p = pc; g_portal_ref_m = mc; g_portal_have_ref = true; }
                float dm = v3len(v3sub(mc, g_portal_ref_m)), dp = v3len(v3sub(pc, g_portal_ref_p));
                if (dm > 2000 || dp > 2000) { g_portal_ref_p = pc; g_portal_ref_m = mc; }   // salto: si ricomincia
                else if (dm > 64) {
                    float sc = dp / dm;
                    if (sc < 0.5f) {
                        float old = g_portal_scale;
                        g_portal_scale = old > 0 ? old * 0.7f + sc * 0.3f : sc;
                        static int said = 0;
                        if (said++ < 4 || getenv("PCVR_PORTAL_LOG"))
                            logf("mohaa: cielo a portale: scala della miniatura %.4f (1/%.0f; misura %.4f)", g_portal_scale,
                                 g_portal_scale > 0 ? 1 / g_portal_scale : 0.0f, sc);
                    }
                    g_portal_ref_p = pc; g_portal_ref_m = mc;
                }
            }
        }
        F.portal++;
        g_kind = Kind::Sky;
        g_draw_portal = true;
        return Target::Eyes;
    }
    if (vp.MaxZ <= 0.31f) {
        F.weapon++;
        g_kind = Kind::Weapon;
        // appena saliti il gioco mette l'arma dove guardava la vista ("usa" guarda il perno: in orizzontale) e la
        // porta dove la vogliono le mani in qualche fotogramma: intanto non la si disegna (sembrava saltare via
        // dalle mani e tornare, tests\mgr4)
        if (mg_mounted() && MG.have_tgt && MG.mount_frames < 90 &&
            (fabsf(wrap180(MG.yaw - MG.tgt_yaw)) > 4 || fabsf(MG.pitch - MG.tgt_pitch) > 4))
            return Target::Skip;
        mg_fix_view_model(d);
        // braccia del giocatore: modello a parte (entita' sua, le armi le sono attaccate). Il numero di vertici cambia col
        // dettaglio dei modelli (r_lodviewmodelcap/r_lodscale: 447..750, tests\aa_braccia750_2): con la sola lista 720/722/
        // 644/748 le braccia da 704/744/750 diventavano il primo pezzo dell'arma e ne davano la matrice (arma girata di
        // 55-60 gradi col Model detail "Higher"/"Highest", log di un utente "draw 750 + 629"; tests\aa_ordine_B). Ora si legge
        // l'entita' che il renderer sta disegnando; la lista resta solo se l'exe non e' come atteso.
        int ek = fp_entity_kind();
        bool arms_draw = ek ? ek == 1 : (d.verts == 720 || d.verts == 722 || d.verts == 216 || d.verts == 644 || d.verts == 748);
        {
            static const bool elog = (getenv)("PCVR_ENT_PROBE") != nullptr;
            if (elog && g_frame_no % 60 == 0 && d.verts >= 100) ent_probe(d);
        }
        if (ek == 1) arms_draw_seen(d);
        if (ek == 2 && d.verts >= 100) g_fp_weapon_frame = g_frame_no;   // un'arma vera attaccata alle braccia
        // manica (216 vertici): il modello del braccio e' rigido con l'arma, e con l'arma nella mano puntata in giu'
        // la manica sale verso la faccia e copre la vista (tests\giu2): la si nasconde
        if (d.verts == 216 && C.sleeve_hide > 0 && A.active && g_hand_ok[1] && !mg_mounted() && g_arms_ik_any != g_frame_no) {
            const st::HandInfo& h = g_hand[1];
            vm::Vec3 f = vm::qrot(vm::Quat{h.q[0], h.q[1], h.q[2], h.q[3]}, {0, 0, 1});
            if (f.y < -sinf(C.sleeve_hide * RAD)) return Target::Skip;
        }
        // carro di Spearhead (T-34): il modello "arma" e' il cannone (330 vertici, fino a 154 unita' davanti alla
        // telecamera) piu' due pezzi vicini alla mano destra (713 + 307, entro 50 unita': tests\sh_tank7) che l'utente
        // vedeva come "l'arma che ho in mano" (29/12): si disegnano solo i pezzi che arrivano lontano davanti
        if (tank_on() && eng::is_spearhead() && pcvr::gl_last_positions && d.dev) {
            const float (*xyz)[3] = nullptr;
            int nv = pcvr::gl_last_positions(&xyz);
            if (nv > 0 && xyz) {
                D3DMATRIX w;
                d.dev->GetTransform(D3DTS_WORLD, &w);
                vm::Mat4 M = vm::Mat4::from(&w._11) * vm::Mat4::from(&g_draw_view._11);
                float zmin = 1e9f;
                for (int i = 0; i < nv; i++) {
                    float z = xyz[i][0] * M.m[0][2] + xyz[i][1] * M.m[1][2] + xyz[i][2] * M.m[2][2] + M.m[3][2];
                    if (z < zmin) zmin = z;
                }
                if (zmin > -100) return Target::Skip;   // avanti = -z (spazio della telecamera di OpenGL)
            }
        }
        // firma dell'arma: draw grandi (le fiammate dello sparo, 4-24 vertici, non contano), braccia e maniche escluse
        // (sopra: dall'entita' del draw; issue 3, tests\aa_snip_lod4/6: braccia contate come arma, bocca 38 -10 25)
        if (d.verts >= 100 && !arms_draw) {
            // ricarica del Garand: il caricatore (295/263 vertici, altra texture) si disegna PRIMA del fucile; con la sua
            // trasformazione e la sua texture il fucile finiva fuori posto e l'arma non era riconosciuta (firma 1129/1097:
            // due mani lasciate e riprese storte, prova dell'utente; tests\rcg2). Se arriva un draw con una texture gia'
            // imparata (il corpo di un'arma) dopo uno sconosciuto, comanda lui.
            IDirect3DBaseTexture9* dt = nullptr;
            if (d.dev && SUCCEEDED(d.dev->GetTexture(0, &dt)) && dt) dt->Release();
            auto known_tex = [](IDirect3DBaseTexture9* t) {
                for (auto& ts : g_tex_sig) if (ts.first == t) return true;
                return false;
            };
            if (g_weapon_sig_frame && dt && dt != g_weapon_tex_frame && known_tex(dt) && !known_tex(g_weapon_tex_frame) && d.dev) {
                D3DMATRIX w;
                d.dev->GetTransform(D3DTS_WORLD, &w);
                g_wpn_W = vm::Mat4::from(&w._11);
                g_weapon_tex_frame = dt;
                g_geo_frame = WpnGeo{};
            }
            if (!g_weapon_sig_frame && d.dev) {   // primo draw dell'arma: la sua trasformazione
                D3DMATRIX w, v;
                d.dev->GetTransform(D3DTS_WORLD, &w);
                g_wpn_W = vm::Mat4::from(&w._11);
                g_wpn_V = vm::Mat4::from(&g_draw_view._11);
                g_have_wpn_W = true;
                g_wpn_W_frame = g_frame_no;
                if (getenv("PCVR_BOB_LOG") && g_frame_no % 3 == 0)
                    logf("mohaa: (prova) arma: posizione %.2f %.2f %.2f", g_wpn_W.m[3][0], g_wpn_W.m[3][1], g_wpn_W.m[3][2]);
            }
            g_weapon_sig_frame += (int)d.verts;
            if (g_sig_nparts < 8) g_sig_parts[g_sig_nparts++] = (int)d.verts;
            if (getenv("PCVR_WPN_LOG") && g_frame_no % 30 == 0 && d.dev) {
                IDirect3DBaseTexture9* t = nullptr;
                d.dev->GetTexture(0, &t);
                if (t) t->Release();
                logf("mohaa: (prova) draw dell'arma: %u vertici, texture %p, firma finora %d", d.verts, (void*)t, g_weapon_sig_frame);
            }
            weapon_geometry(d);
            if (!g_weapon_tex_frame && d.dev) {
                IDirect3DBaseTexture9* t = nullptr;
                if (SUCCEEDED(d.dev->GetTexture(0, &t)) && t) { g_weapon_tex_frame = t; t->Release(); }
            }
        }
        return Target::EyesNear;
    }
    F.world++;
    g_kind = Kind::World;
    D3DMATRIX w;
    d.dev->GetTransform(D3DTS_WORLD, &w);
    vm::Mat4 W = vm::Mat4::from(&w._11);
    if (VF.frame_worlds.size() < 512) VF.frame_worlds.push_back(W);
    if ((g_collect_ents || g_cam_log_on) && g_have_view) {   // entita' traslate (carrozza del treno): vedi g_cam_ents
        vm::Mat4 E = W * rigid_inverse(g_view);
        bool rot_id = fabsf(E.m[0][0] - 1) < 1e-3f && fabsf(E.m[1][1] - 1) < 1e-3f && fabsf(E.m[2][2] - 1) < 1e-3f;
        float tl = sqrtf(E.m[3][0] * E.m[3][0] + E.m[3][1] * E.m[3][1] + E.m[3][2] * E.m[3][2]);
        if (rot_id && tl > 1) {
            bool found = false;
            for (auto& c : g_cam_ents)
                if (fabsf(c.p.x - E.m[3][0]) < 0.01f && fabsf(c.p.y - E.m[3][1]) < 0.01f && fabsf(c.p.z - E.m[3][2]) < 0.01f) { c.n++; found = true; break; }
            if (!found && g_cam_ents.size() < 32) g_cam_ents.push_back({vm::Vec3{E.m[3][0], E.m[3][1], E.m[3][2]}, 1});
        }
    }
    mg_fix_tracer(d);
    if (g_portal_view && g_portal_view_chk < 1) {   // vista ricostruita dal portale = vista vera del BSP?
        vm::Mat4 m;
        if (vf_read_view(m) && same12(&m.m[0][0], &W.m[0][0])) {
            g_portal_view_chk = 1;
            float dmax = 0;
            for (int i = 0; i < 4; i++) for (int j = 0; j < 3; j++) dmax = (std::max)(dmax, fabsf(m.m[i][j] - g_view.m[i][j]));
            static int said = 0;
            if (said++ < 5 || (dmax > 0.5f && said < 40))
                logf("mohaa: cielo a portale: vista ricostruita all'inizio del fotogramma, differenza dalla vista del BSP %.4f", dmax);
        }
    }
    bev_check(W);
    // vista del fotogramma: dalla memoria del renderer (se trovata), altrimenti quella dell'ultimo fotogramma
    if (!g_have_view) {
        vm::Mat4 m;
        take_frame_view();
    }
    // vista di ripiego: al primo draw che usa la vista in memoria come WORLD (il BSP) la si prende subito, nello stesso
    // fotogramma (i draw prima, pochi modelli, restano col ripiego)
    if (g_have_view && !g_view_vf && g_vf_trusted) {
        vm::Mat4 m;
        if (vf_read_view(m) && same12(&m.m[0][0], &W.m[0][0])) {
            g_view = m;
            g_view_vf = true;
            static int said = 0;
            if (said++ < 5) logf("mohaa: vista presa dalla memoria al draw %d del fotogramma (prima: ripiego)", d.index);
        }
    }
    // particelle: piu' quadrati rivolti alla telecamera del gioco
    g_part.on = false;
    // (WORLD diversa dalla vista come i billboard: il mondo del BSP no; vertici che una volta non passano: mai, come
    // sprite_check_known: un modello guardato di fronte per caso resterebbe fermo)
    // solo effetti trasparenti (fusione accesa, profondita' non scritta: bolle, schizzi, fumo): alberi (autosprite2,
    // alfa con profondita') e porte restano al loro posto. Anche un quadrato solo (bolla singola, parallel_oriented col
    // suo rollio: col girare attorno a un lato dei billboard veniva storta)
    DWORD p_blend = 0, p_zw = 1;
    if (d.dev) { d.dev->GetRenderState(D3DRS_ALPHABLENDENABLE, &p_blend); d.dev->GetRenderState(D3DRS_ZWRITEENABLE, &p_zw); }
    if (C.sprites && pcvr::gl_last_positions && p_blend && !p_zw && d.verts >= 4 && d.verts <= 4096 && g_have_view) {
        bool in_world = same12(&g_view.m[0][0], &W.m[0][0]);
        const float (*xyz)[3] = nullptr;
        int n = pcvr::gl_last_positions(&xyz);
        uint64_t k = n >= 4 ? quad_key(xyz) ^ (uint64_t)n : 0;
        if (in_world) {
            if (g_wpart_frame != g_frame_no) { g_wpart_prev.swap(g_wpart_cur); g_wpart_cur.clear(); g_wpart_frame = g_frame_no; }
            if (g_wpart_cur.size() < 8192) g_wpart_cur.insert(k);
            if (g_wpart_prev.count(k)) {   // vertici uguali al fotogramma prima: geometria ferma
                if (g_not_part.size() > 8192) g_not_part.clear();
                g_not_part.insert(k);
            }
        }
        bool known_no = !getenv("PCVR_PART_NOCACHE") && g_not_part.count(k) != 0;
        bool ok = !known_no && n == (int)d.verts && particle_check(W, xyz, n, in_world ? 0.999999f : 0.999f);
        if (getenv("PCVR_PART_LOG") && g_frame_no % 200 == 0 && d.verts <= 64 && n >= 4) {
            vm::Vec3 c[4];
            for (int i = 0; i < 4; i++) {
                const float* p = xyz[i];
                for (int j = 0; j < 3; j++) (&c[i].x)[j] = p[0] * W.m[0][j] + p[1] * W.m[1][j] + p[2] * W.m[2][j] + W.m[3][j];
            }
            vm::Vec3 e01 = v3sub(c[1], c[0]), e12 = v3sub(c[2], c[1]);
            vm::Vec3 nn = v3cross(e01, e12);
            logf("mohaa: (prova) particelle? verts %u, posizioni %d, gia' no %d, ok %d; quad 0: lati %.2f %.2f, para %.3f, nz %.3f; v0 %.1f %.1f %.1f",
                 d.verts, n, (int)known_no, (int)ok, v3len(e01), v3len(e12), v3len(v3sub(v3add(c[0], c[2]), v3add(c[1], c[3]))),
                 v3len(nn) > 0 ? nn.z / v3len(nn) : 0.0f, xyz[0][0], xyz[0][1], xyz[0][2]);
        }
        if (!ok && !known_no && n == (int)d.verts) {
            if (g_not_part.size() > 8192) g_not_part.clear();
            g_not_part.insert(k);
        }
        if (ok && getenv("PCVR_PART_LOG") && g_frame_no % 100 == 0) {
            vm::Vec3 c{0, 0, 0}; float smax = 0;
            for (int i = 0; i < n; i++) {
                vm::Vec3 v;
                for (int j = 0; j < 3; j++) (&v.x)[j] = xyz[i][0] * W.m[0][j] + xyz[i][1] * W.m[1][j] + xyz[i][2] * W.m[2][j] + W.m[3][j];
                c = v3add(c, v3scale(v, 1.0f / n));
            }
            for (int i = 1; i < 4; i++) smax = (std::max)(smax, v3len(v3sub(vm::Vec3{xyz[i][0], xyz[i][1], xyz[i][2]}, vm::Vec3{xyz[0][0], xyz[0][1], xyz[0][2]})));
            DWORD sb = 0, db = 0; d.dev->GetRenderState(D3DRS_SRCBLEND, &sb); d.dev->GetRenderState(D3DRS_DESTBLEND, &db);
            logf("mohaa: (prova) particelle girate: draw %d, %d quadrati, lato %.0f, centro %.0f %.0f %.0f, fusione %u %u, prims %u", d.index, n / 4, smax, c.x, c.y, c.z, sb, db, d.prims);
        }
        if (ok) {
            g_part.on = true; g_part.n = n; g_part.W = W;
            F.sprites++;
            static int said = 0;
            if (said++ < 5) logf("mohaa: particelle rivolte alla telecamera del gioco (%d quadrati%s): girate verso gli occhi", n / 4,
                                 in_world ? ", nelle coordinate del mondo" : "");
            static int tot = 0;
            if (++tot % 5000 == 0) logf("mohaa: particelle girate verso gli occhi: %d draw finora", tot);
        }
    }
    // billboard: 4 vertici, WORLD diversa dalla vista (modello con la sua posizione)
    if (!g_part.on && C.sprites && pcvr::gl_last_positions && d.verts == 4 && g_have_view && !same12(&g_view.m[0][0], &W.m[0][0])) {
        const float (*xyz)[3] = nullptr;
        if (pcvr::gl_last_positions(&xyz) == 4 && sprite_check_known(W, xyz)) {
            g_kind = Kind::Sprite;
            g_spr.world = w;
            F.sprites++;
        }
    }
    // verifica dei posti trovati per la matrice di vista
    if (!VF.addr && !VF.cand.empty()) {
        VF.world_draws++;
        for (size_t i = 0; i < VF.cand.size(); i++)
            if (same12((const float*)VF.cand[i], &W.m[0][0])) VF.hits[i]++;
    }
    return Target::Eyes;
}

// Braccia divise a due mani (arm_split). Il modello delle mani (720/722 vertici, maniche 216) e' rigido con il fucile:
// tenendo ferma la destra e girando il fucile con la sinistra la mano e l'avambraccio destri disegnati giravano
// (l'utente). Lo si disegna in tre passate con piani di ritaglio nello spazio della telecamera del gioco (dove sono
// i vertici dopo WORLD: QindieGL mette tutta la modelview in WORLD).
// - Mani: direzione w (entro 40 gradi dalla canna) con il vuoto piu' grande fra i vertici (meta' centrale): taglio cs
//   in mezzo al vuoto, mano destra = w.p < cs. Solo lungo la canna il vuoto era 4,4 (Garand), 1,6 (MP40), 0,8
//   (Thompson); con w inclinata 6,5 / 5,1 / 2,5, sempre 362 vertici nella mano destra (tests\arma2/arma3/arm_tom).
// - Maniche dietro il taglio: lungo l = destra della telecamera c'e' un vuoto di 6-9 unita' fra il braccio sinistro e
//   il destro: ct a meta' fra il suo inizio e il bordo sinistro della mano destra.
// Passata 0 (mano vera): w.p <= cs e l.p >= ct; 1 (fucile): w.p >= cs; 2 (fucile, braccio sinistro): w.p <= cs, l.p <= ct.
bool g_lh_cull_set = false;   // mancini: verso dei triangoli dell'arma cambiato (da rimettere in after_eyes)
DWORD g_lh_cull_save = 0;
struct ArmSplit {
    bool on = false;          // draw corrente diviso (deciso in eye_passes)
    bool set = false;         // piani cambiati: da rimettere in after_eyes
    DWORD en_save = 0;
    float pl_save[2][4] = {};
    float w[3], l[3];
    float cs = 0, ct = 0;     // tagli (unita', telecamera del gioco)
    float rh_tmin = 0;        // bordo sinistro (l.p) della mano destra
    int cut_frame = -1000;    // fotogramma dei tagli (dal draw delle mani; le maniche vengono dopo)
    int th = -1, ph = 0;      // direzione trovata (gradi dalla canna, giro attorno): si ricerca ogni 60 fotogrammi
    int search_frame = -1000;
} AS;

// vertici del draw in corso nello spazio della telecamera del gioco
bool draw_points(const DrawInfo& d, std::vector<vm::Vec3>& out) {
    out.clear();
    if (!pcvr::gl_last_positions || !d.dev) return false;
    const float (*xyz)[3] = nullptr;
    int n = pcvr::gl_last_positions(&xyz);
    if (n < 100 || !xyz) return false;
    D3DMATRIX w;
    d.dev->GetTransform(D3DTS_WORLD, &w);
    vm::Mat4 W = vm::Mat4::from(&w._11);
    out.reserve(n);
    for (int i = 0; i < n; i++) {
        const float* v = xyz[i];
        if (!std::isfinite(v[0]) || !std::isfinite(v[1]) || !std::isfinite(v[2])) return false;
        out.push_back({v[0] * W.m[0][0] + v[1] * W.m[1][0] + v[2] * W.m[2][0] + W.m[3][0],
                       v[0] * W.m[0][1] + v[1] * W.m[1][1] + v[2] * W.m[2][1] + W.m[3][1],
                       v[0] * W.m[0][2] + v[1] * W.m[1][2] + v[2] * W.m[2][2] + W.m[3][2]});
    }
    return true;
}

// vuoto piu' grande fra i valori ordinati (fra i e i+1, i nella meta' centrale)
float mid_gap(std::vector<float>& v, int& at) {
    std::sort(v.begin(), v.end());
    int n = (int)v.size();
    float g = 0;
    at = -1;
    for (int i = n / 4; i < n * 3 / 4 && i + 1 < n; i++)
        if (v[i + 1] - v[i] > g) { g = v[i + 1] - v[i]; at = i; }
    return g;
}

bool arm_split_hands(const DrawInfo& d, vm::Vec3 a, vm::Vec3 l) {
    static std::vector<vm::Vec3> P;
    static std::vector<float> s;
    if (!draw_points(d, P)) return false;
    vm::Vec3 u = v3norm(v3cross(a, vm::Vec3{1, 0, 0})), v = v3cross(a, u);
    auto dir = [&](int th, int ph) {
        float t = th * RAD, p = ph * RAD;
        return v3add(v3scale(a, cosf(t)), v3scale(v3add(v3scale(u, cosf(p)), v3scale(v, sinf(p))), sinf(t)));
    };
    auto gap_of = [&](vm::Vec3 w, int& at) {
        s.resize(P.size());
        for (size_t i = 0; i < P.size(); i++) s[i] = dot(P[i], w);
        return mid_gap(s, at);
    };
    int at = -1;
    float gap = 0;
    if (AS.th >= 0) gap = gap_of(dir(AS.th, AS.ph), at);
    if (AS.th < 0 || gap < 1.5f || g_frame_no - AS.search_frame >= 60) {
        AS.search_frame = g_frame_no;
        float best = -1;
        for (int th = 0; th <= 40; th += 5)
            for (int ph = 0; ph < 360; ph += (th ? 15 : 360)) {
                int a2;
                float g = gap_of(dir(th, ph), a2);
                if (g > best + 0.05f) { best = g; AS.th = th; AS.ph = ph; }
            }
        gap = gap_of(dir(AS.th, AS.ph), at);
    }
    static int n_bad = 0;
    if (at < 0 || gap < 1.5f) {
        if (n_bad++ < 3) logf("mohaa: due mani: mani del modello non separabili (vuoto %.1f unita'): braccia col fucile", gap);
        return false;
    }
    vm::Vec3 w = dir(AS.th, AS.ph);
    AS.cs = (s[at] + s[at + 1]) / 2;
    AS.rh_tmin = 1e9f;
    int nr = 0;
    for (auto& p : P) if (dot(p, w) < AS.cs) { AS.rh_tmin = (std::min)(AS.rh_tmin, dot(p, l)); nr++; }
    AS.ct = AS.rh_tmin - 0.5f;
    AS.w[0] = w.x; AS.w[1] = w.y; AS.w[2] = w.z;
    AS.cut_frame = g_frame_no;
    static int n_log = 0;
    if (n_log++ < 2)
        logf("mohaa: due mani: braccio destro con la mano vera, il resto col fucile (mano destra %d vertici su %d, vuoto %.1f "
             "unita', taglio a %d gradi dalla canna)", nr, (int)P.size(), gap, AS.th);
    return true;
}

bool arm_split_sleeves(const DrawInfo& d, vm::Vec3 l) {
    static std::vector<vm::Vec3> P;
    static std::vector<float> t;
    if (!draw_points(d, P)) return false;
    vm::Vec3 w{AS.w[0], AS.w[1], AS.w[2]};
    t.clear();
    for (auto& p : P) if (dot(p, w) <= AS.cs) t.push_back(dot(p, l));
    if (t.size() < 20) return false;
    std::sort(t.begin(), t.end());
    float g = 0, lo = 0, hi = 0;
    for (size_t i = 0; i + 1 < t.size(); i++)
        if (t[i + 1] - t[i] > g && t[i] < AS.rh_tmin) { g = t[i + 1] - t[i]; lo = t[i]; hi = t[i + 1]; }
    if (g < 1.5f) return false;
    AS.ct = (lo + (std::min)(hi, AS.rh_tmin)) / 2;
    return true;
}

// Ossa delle braccia in prima persona (solo Allied Assault). R_AddSkelSurfaces (0x4CCC50) mette le ossa di ogni entita'
// in un array globale (0xAABCD8, 64 byte l'una: origine xyz + 0, poi i tre assi come righe di 4, nello spazio del modello,
// gia' composte; contatore 0xBF0CD8) e il primo osso dell'entita' in trRefEntity+0x184; RB_SkelMesh (0x4A4EE0) piega i
// vertici dopo, nel backend. Le braccia si disegnano dopo il mondo: al primo draw 3D del fotogramma le ossa sono gia'
// calcolate e non ancora usate. Ordine delle ossa da USarmyplyr.skd (58): 10 L Clavicle, 11 L UpperArm, 12 L Forearm,
// 13 L Hand, 14-28 dita, 29 tag_weapon_left, 30 helper Lwrist, 31 helper Lelbow; 34-37 lo stesso a destra, 53
// tag_weapon_right, 54 helper Rwrist. L'arma e' un'entita' a parte: non segue le ossa (tests\aa_ossa3).
// Prova: PCVR_BONE_PROBE=1 log, 2 / 3 avambraccio sinistro / destro girato di 60 gradi (tests\aa_ossa1..3).
// IK ([mohaa] arm_ik o PCVR_ARM_IK): braccio sinistro piegato verso il controller sinistro (spalla dal modello, gomito
// nel piano dell'animazione, mano rigida con l'avambraccio), se la sinistra non tiene il fucile.
struct ArmsXf {
    vm::Mat4 W, V;            // WORLD e vista del draw delle braccia (modello -> telecamera del gioco), fotogramma prima
    vm::Mat4 Wp, Vp;          // (prova) quelle di prima
    int frame = -100;
    float* B = nullptr;       // ossa delle braccia di questo fotogramma
    float scale = 1;          // scala dell'entita' (ent+0x11C * tiki+0x14)
    int bone_frame = -1;
    vm::Vec3 tgt_body{};      // (prova) polso sinistro voluto, spazio del corpo (metri)
    int tgt_frame = -1;
    float ent_ax[12] = {};    // (prova) asse e origine dell'entita' delle braccia (trRefEntity +0x20 / +0x48), questo fotogramma
} AX;

vm::Vec3 xf_point(const vm::Vec3& p, const vm::Mat4& M) {
    return {p.x * M.m[0][0] + p.y * M.m[1][0] + p.z * M.m[2][0] + M.m[3][0],
            p.x * M.m[0][1] + p.y * M.m[1][1] + p.z * M.m[2][1] + M.m[3][1],
            p.x * M.m[0][2] + p.y * M.m[1][2] + p.z * M.m[2][2] + M.m[3][2]};
}
// inversa di una trasformazione affine (vettori riga, traslazione in m[3]; anche con scala e specchio)
vm::Mat4 affine_inverse(const vm::Mat4& M) {
    const float (*a)[4] = M.m;
    float c00 = a[1][1] * a[2][2] - a[1][2] * a[2][1], c01 = a[1][2] * a[2][0] - a[1][0] * a[2][2], c02 = a[1][0] * a[2][1] - a[1][1] * a[2][0];
    float det = a[0][0] * c00 + a[0][1] * c01 + a[0][2] * c02;
    vm::Mat4 r = vm::Mat4::identity();
    if (fabsf(det) < 1e-12f) return r;
    float k = 1 / det;
    r.m[0][0] = c00 * k; r.m[0][1] = (a[0][2] * a[2][1] - a[0][1] * a[2][2]) * k; r.m[0][2] = (a[0][1] * a[1][2] - a[0][2] * a[1][1]) * k;
    r.m[1][0] = c01 * k; r.m[1][1] = (a[0][0] * a[2][2] - a[0][2] * a[2][0]) * k; r.m[1][2] = (a[0][2] * a[1][0] - a[0][0] * a[1][2]) * k;
    r.m[2][0] = c02 * k; r.m[2][1] = (a[0][1] * a[2][0] - a[0][0] * a[2][1]) * k; r.m[2][2] = (a[0][0] * a[1][1] - a[0][1] * a[1][0]) * k;
    vm::Vec3 t{a[3][0], a[3][1], a[3][2]};
    for (int j = 0; j < 3; j++) r.m[3][j] = -(t.x * r.m[0][j] + t.y * r.m[1][j] + t.z * r.m[2][j]);
    return r;
}
// Laser che segue l'arma disegnata (richiesta dell'utente 28/12: "a volte quando si cambia arma ci mette un po' ad
// allinearsi ... anche quando si ricarica"; scelta: il laser segue l'arma). Il raggio di barrel_ray e' quello della posa
// di riposo (mira e colpo restano li'); durante ricarica, estrazione e cambio arma il gioco anima l'arma (fino a 90 gradi
// in giu') e il laser restava fermo. Qui il raggio si sposta con l'arma: stessa trasformazione che porta la posa di
// riposo in quella disegnata adesso. Solo per il disegno del laser; mentre si spara (0,6 s dal grilletto) e camminando
// col Panzerschreck (arma disegnata a riposo) resta il raggio di riposo, dove va il colpo.
namespace {   // come la dichiarazione (draw_laser)
int g_tank_laser_log = -1;
void laser_ray(vm::Vec3& o, vm::Vec3& d, float* start) {
    if (tank_on() && !eng::is_spearhead() && TK.tur) {
        // carro di AA (m5l2a): il cannone e' un modello del mondo che gira con la torretta (che resta indietro rispetto
        // alla vista: 78,3 contro 63,9 girando, tests\aa_tank_laser2) e la canna si abbassa per conto suo: beccheggio vero
        // a +0x71C (+ = giu'; 5,68 con la voluta +0x68C a 10,73, tests\aa_tank_laser4/5), attorno a un perno 65,2 avanti e
        // 27,7 su dal perno della torretta (+0x14); la bocca e' 299,1 avanti e 2,7 su da li', 2,6 a destra (punta del draw
        // da 50 vertici nelle catture col cannone dritto e in giu', telecamera ferma 78,8 avanti e 84,4 su dal perno).
        // Angoli della torretta +0x20 (beccheggio dello scafo) e +0x24 (imbardata). Laser da li' lungo la canna
        // (richiesta dell'utente 29/12)
        float t[3], an[2], bp = 0;
        bool ok = true;
        __try { memcpy(t, TK.tur + 0x14, sizeof t); memcpy(an, TK.tur + 0x20, sizeof an); bp = *(const float*)(TK.tur + 0x71C); } __except (EXCEPTION_EXECUTE_HANDLER) { ok = false; }
        if (ok && g_have_view && std::isfinite(bp) && fabsf(bp) < 90) {
            float p = an[0] * RAD, y = an[1] * RAD;
            vm::Vec3 f{cosf(p) * cosf(y), cosf(p) * sinf(y), -sinf(p)}, r{sinf(y), -cosf(y), 0}, u{sinf(p) * cosf(y), sinf(p) * sinf(y), cosf(p)};
            float q = bp * RAD;
            vm::Vec3 fb = v3sub(v3scale(f, cosf(q)), v3scale(u, sinf(q))), ub = v3add(v3scale(f, sinf(q)), v3scale(u, cosf(q)));
            vm::Vec3 mw = v3add(vm::Vec3{t[0], t[1], t[2]}, v3add(v3add(v3scale(f, 65.2f), v3scale(u, 27.7f)), v3scale(r, 2.6f)));
            mw = v3add(mw, v3add(v3scale(fb, 299.1f), v3scale(ub, 2.7f)));
            o = world_to_body(mw);
            d = v3norm(world_dir_to_body(fb));
            if (start) *start = 0.0f;
            if (getenv("PCVR_TANK_LOG") && g_frame_no % 45 == 0 && g_frame_no != g_tank_laser_log)
                g_tank_laser_log = g_frame_no, logf("mohaa: (carro) laser dalla bocca %.1f %.1f %.1f, angoli della torretta %.1f %.1f, canna %.2f", mw.x, mw.y, mw.z, an[0], an[1], bp);
            return;
        }
    }
    if (tank_on() && eng::is_spearhead() && g_have_view) {
        // carro di Spearhead: il cannone (modello "arma") e' disegnato attorno agli occhi con la vista del gioco (= la
        // torretta): il laser parte dalla sua bocca (-2,3 -38 154 unita' dalla telecamera: tests\sh_tank7) e va lungo la
        // vista del gioco, dove va il colpo (richiesta dell'utente 29/12: "posizionare bene il laser del tank"). Solo il
        // laser disegnato: la mira (barrel_ray) resta il raggio del controller, se no la torretta inseguirebbe se stessa
        float hq[4], hp[3];
        if (st::head_pose(hq, hp)) {
            float k = 1.0f / cfg().vr_units_per_meter;
            vm::Mat4 B = body_from_view(g_view);   // righe: destra, su, avanti della telecamera nel corpo
            const float m[3] = {-2.3f * k, -38.0f * k, 154.0f * k};
            o = vm::Vec3{hp[0], hp[1], hp[2]};
            for (int i = 0; i < 3; i++) { o.x += m[i] * B.m[i][0]; o.y += m[i] * B.m[i][1]; o.z += m[i] * B.m[i][2]; }
            d = vm::Vec3{B.m[2][0], B.m[2][1], B.m[2][2]};
            if (start) *start = 0.0f;
            return;
        }
    }
    barrel_ray(o, d, start);
    if (!C.barrel_rest || !RW.ok || RW.walk_hold || !A.active || !g_hand_ok[1] || mg_mounted() || tank_on() || g_sh_turret) return;
    if (!g_have_wpn_W || g_frame_no - g_wpn_W_frame > 2) return;
    if (g_hand[1].trigger > 0.3f || GetTickCount64() - RW.trig_t < 600) return;
    vm::Mat4 cur = g_wpn_W * g_wpn_V;
    if (axis_angle(vm::Vec3{cur.m[0][0], cur.m[0][1], cur.m[0][2]}, vm::Vec3{RW.R.m[0][0], RW.R.m[0][1], RW.R.m[0][2]}) < 0.05f) return;
    vm::Mat4 w2h = weapon_to_hand();
    vm::Mat4 T = affine_inverse(RW.R * w2h) * (cur * w2h);   // spazio della mano (unita' del gioco): riposo -> adesso
    const st::HandInfo& h = g_hand[1];
    vm::Quat q{h.q[0], h.q[1], h.q[2], h.q[3]}, qc = vm::qconj(q);
    float upm = cfg().vr_units_per_meter;
    vm::Vec3 a = v3scale(vm::qrot(qc, vm::Vec3{o.x - h.p[0], o.y - h.p[1], o.z - h.p[2]}), upm);
    vm::Vec3 a2{a.x * T.m[0][0] + a.y * T.m[1][0] + a.z * T.m[2][0] + T.m[3][0], a.x * T.m[0][1] + a.y * T.m[1][1] + a.z * T.m[2][1] + T.m[3][1],
                a.x * T.m[0][2] + a.y * T.m[1][2] + a.z * T.m[2][2] + T.m[3][2]};
    vm::Vec3 e = vm::qrot(qc, d);
    vm::Vec3 e2{e.x * T.m[0][0] + e.y * T.m[1][0] + e.z * T.m[2][0], e.x * T.m[0][1] + e.y * T.m[1][1] + e.z * T.m[2][1],
                e.x * T.m[0][2] + e.y * T.m[1][2] + e.z * T.m[2][2]};
    float l = v3len(e2);
    if (l < 1e-6f || !std::isfinite(l) || !std::isfinite(a2.x)) return;
    vm::Vec3 m = vm::qrot(q, v3scale(a2, 1 / upm));
    o = vm::Vec3{h.p[0] + m.x, h.p[1] + m.y, h.p[2] + m.z};
    vm::Vec3 d0 = d;
    d = vm::qrot(q, v3scale(e2, 1 / l));
    if (start && getenv("PCVR_AIM_LOG")) {
        static ULONGLONG last = 0;
        ULONGLONG now = GetTickCount64();
        if (now - last > 500) { last = now; vm::Mat4 Mc = cur * w2h;
            vm::Vec3 dc0{Mc.m[0][0], Mc.m[0][1], Mc.m[0][2]};
            vm::Vec3 dc = vm::qrot(q, v3scale(dc0, 1 / (std::max)(1e-6f, v3len(dc0))));
            logf("mohaa: (prova) laser segue l'arma animata: %.1f gradi dal raggio di riposo, %.1f dalla canna disegnata (prima %.1f)",
                 axis_angle(d0, d), axis_angle(dc, d), axis_angle(dc, d0)); }
    }
}
}
// rotazione piu' corta che porta la direzione a su b (verso controllato: quat_axis e qrot nella stessa convenzione)
vm::Quat quat_from_to(vm::Vec3 a, vm::Vec3 b) {
    a = v3norm(a); b = v3norm(b);
    float c = (std::max)(-1.0f, (std::min)(1.0f, dot(a, b)));
    vm::Vec3 ax = v3cross(a, b);
    if (v3len(ax) < 1e-6f) {
        if (c > 0) return vm::Quat{};
        ax = fabsf(a.x) < 0.9f ? v3cross(a, vm::Vec3{1, 0, 0}) : v3cross(a, vm::Vec3{0, 1, 0});
    }
    ax = v3norm(ax);
    float ang = acosf(c);
    vm::Quat q = vm::quat_axis(ax.x, ax.y, ax.z, ang), q2 = vm::quat_axis(ax.x, ax.y, ax.z, -ang);
    return dot(vm::qrot(q, a), b) >= dot(vm::qrot(q2, a), b) ? q : q2;
}
// ossa (indici) girate di q attorno a piv: origine e i tre assi
void bones_rotate(float* B, const int* list, int n, const vm::Vec3& piv, const vm::Quat& q) {
    for (int i = 0; i < n; i++) {
        float* o = B + list[i] * 16;
        vm::Vec3 p = vm::qrot(q, vm::Vec3{o[0] - piv.x, o[1] - piv.y, o[2] - piv.z});
        o[0] = piv.x + p.x; o[1] = piv.y + p.y; o[2] = piv.z + p.z;
        for (int r = 0; r < 3; r++) {
            vm::Vec3 v = vm::qrot(q, vm::Vec3{o[4 + r * 4], o[5 + r * 4], o[6 + r * 4]});
            o[4 + r * 4] = v.x; o[5 + r * 4] = v.y; o[6 + r * 4] = v.z;
        }
    }
}

// parte di q (0..1): stesso asse, angolo * f
vm::Quat quat_part(const vm::Quat& q, float f) {
    float w = (std::max)(-1.0f, (std::min)(1.0f, q.w));
    float s = sqrtf((std::max)(0.0f, 1 - w * w));
    if (s < 1e-6f) return vm::Quat{};
    float ang = 2 * acosf(w);
    return vm::quat_axis(q.x / s, q.y / s, q.z / s, ang * f);
}
// rotazione che porta la terna a (x, y, z) sulla terna b (tutte e due ortonormali)
vm::Quat quat_frames(const vm::Vec3* a, const vm::Vec3* b) {
    float R[3][3] = {};
    for (int k = 0; k < 3; k++) {
        const float bk[3] = {b[k].x, b[k].y, b[k].z}, ak[3] = {a[k].x, a[k].y, a[k].z};
        for (int i = 0; i < 3; i++)
            for (int j = 0; j < 3; j++) R[i][j] += bk[i] * ak[j];
    }
    vm::Quat q;
    float tr = R[0][0] + R[1][1] + R[2][2];
    if (tr > 0) {
        float s = sqrtf(tr + 1) * 2;
        q.w = s / 4; q.x = (R[2][1] - R[1][2]) / s; q.y = (R[0][2] - R[2][0]) / s; q.z = (R[1][0] - R[0][1]) / s;
    } else if (R[0][0] > R[1][1] && R[0][0] > R[2][2]) {
        float s = sqrtf(1 + R[0][0] - R[1][1] - R[2][2]) * 2;
        q.w = (R[2][1] - R[1][2]) / s; q.x = s / 4; q.y = (R[0][1] + R[1][0]) / s; q.z = (R[0][2] + R[2][0]) / s;
    } else if (R[1][1] > R[2][2]) {
        float s = sqrtf(1 + R[1][1] - R[0][0] - R[2][2]) * 2;
        q.w = (R[0][2] - R[2][0]) / s; q.x = (R[0][1] + R[1][0]) / s; q.y = s / 4; q.z = (R[1][2] + R[2][1]) / s;
    } else {
        float s = sqrtf(1 + R[2][2] - R[0][0] - R[1][1]) * 2;
        q.w = (R[1][0] - R[0][1]) / s; q.x = (R[0][2] + R[2][0]) / s; q.y = (R[1][2] + R[2][1]) / s; q.z = s / 4;
    }
    float n = sqrtf(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    if (n < 1e-6f) return vm::Quat{};
    // il verso: qrot di questa libreria contro la convenzione della matrice (come quat_from_to)
    vm::Quat r{q.x / n, q.y / n, q.z / n, q.w / n}, c = vm::qconj(r);
    float e1 = 0, e2 = 0;
    for (int k = 0; k < 3; k++) { e1 += dot(vm::qrot(r, a[k]), b[k]); e2 += dot(vm::qrot(c, a[k]), b[k]); }
    return e1 >= e2 ? r : c;
}

// Ossa di un braccio (indici in USarmyplyr.skd). Gli helper (tipo 5/6 nello skd) il gioco li calcola mescolando le ossa
// vere: helper della spalla 0,54 della rotazione del braccio (e il secondo a meta' fra quello e il braccio), helper del
// gomito meta' dell'avambraccio, helper del polso meta' della mano. Girati solo col braccio la manica si strappava alla
// spalla (prova dell'utente 24/12).
// mano destra del modello rispetto al controller destro col mitra (MP40, tests\aa_furgone5): valore di base per le mani
// senza arma prima di averne tenuta una
struct ArmBones {
    int clav, upper, fore, hand;
    int all0, all1;                 // tutte le ossa del braccio (spostate con la spalla)
    int upper_set[24]; int n_upper; // col braccio
    int fore_set[24]; int n_fore;   // con l'avambraccio
    int hand_set[20]; int n_hand;   // con la mano
    int sh1, sh2, elbow, wrist;     // helper
};
static const ArmBones ARM_L = {10, 11, 12, 13, 10, 33,
    {11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31}, 21,
    {12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30}, 19,
    {13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29}, 17, 32, 33, 31, 30};
static const ArmBones ARM_R = {34, 35, 36, 37, 34, 57,
    {35, 36, 37, 38, 39, 40, 41, 42, 43, 44, 45, 46, 47, 48, 49, 50, 51, 52, 53, 54, 57}, 21,
    {36, 37, 38, 39, 40, 41, 42, 43, 44, 45, 46, 47, 48, 49, 50, 51, 52, 53, 54}, 19,
    {37, 38, 39, 40, 41, 42, 43, 44, 45, 46, 47, 48, 49, 50, 51, 52, 53}, 17, 55, 56, 57, 54};

vm::Vec3 bone_org(const float* B, int b) { return {B[b * 16], B[b * 16 + 1], B[b * 16 + 2]}; }
vm::Vec3 bone_axis(const float* B, int b, int r) { return v3norm(vm::Vec3{B[b * 16 + 4 + r * 4], B[b * 16 + 5 + r * 4], B[b * 16 + 6 + r * 4]}); }

// un braccio: spalla in Sd (o dove sta, se sh == nullptr), polso in T, mano con gli assi H (nullptr = come sta).
// Polso troppo lontano: la spalla gli va incontro (la mano destra resta sull'impugnatura). Ritorna il polso ottenuto.
// hint: direzione verso cui piegare il gomito (spazio delle ossa); nullptr = come nell'animazione
vm::Vec3 arm_solve(float* B, const ArmBones& a, const vm::Vec3* sh, vm::Vec3 T, const vm::Vec3* H, const vm::Vec3* hint) {
    vm::Vec3 S = bone_org(B, a.upper), E0 = bone_org(B, a.fore), W0 = bone_org(B, a.hand);
    float l1 = v3len(v3sub(E0, S)), l2 = v3len(v3sub(W0, E0));
    if (l1 < 1e-3f || l2 < 1e-3f) return W0;
    if (sh) {
        vm::Vec3 Sd = *sh, d = v3sub(T, Sd);
        // al massimo il 90% del braccio: piu' disteso il gomito si muove tanto per pochi mm della mano (tremava col braccio
        // quasi teso, prova dell'utente 24/12); oltre, la spalla va incontro alla mano
        float reach = (l1 + l2) * 0.90f, dl = v3len(d);
        if (dl > reach) Sd = v3sub(T, v3scale(d, reach / dl));
        vm::Vec3 dt = v3sub(Sd, S);
        for (int b = a.all0; b <= a.all1; b++) { B[b * 16] += dt.x; B[b * 16 + 1] += dt.y; B[b * 16 + 2] += dt.z; }
        S = Sd; E0 = v3add(E0, dt); W0 = v3add(W0, dt);
    }
    vm::Vec3 d = v3sub(T, S);
    float dist = v3len(d);
    if (dist < 1e-3f) return W0;
    vm::Vec3 dir = v3scale(d, 1 / dist);
    dist = (std::max)(fabsf(l1 - l2) + 0.01f, (std::min)(l1 + l2 - 0.01f, dist));
    float ca = (std::max)(-1.0f, (std::min)(1.0f, (l1 * l1 + dist * dist - l2 * l2) / (2 * l1 * dist)));
    // gomito: verso hint (dal corpo e dal controller). Quello dell'animazione e' rigido con l'arma: girando le mani il
    // gomito girava con loro (prova dell'utente 24/12)
    vm::Vec3 pole = hint ? *hint : v3sub(E0, S);
    pole = v3sub(pole, v3scale(dir, dot(pole, dir)));
    if (v3len(pole) < 1e-3f) { pole = v3sub(E0, S); pole = v3sub(pole, v3scale(dir, dot(pole, dir))); }
    if (v3len(pole) < 1e-3f) return W0;
    pole = v3norm(pole);
    vm::Vec3 E = v3add(S, v3add(v3scale(dir, l1 * ca), v3scale(pole, l1 * sqrtf(1 - ca * ca))));
    vm::Vec3 W = v3add(S, v3scale(dir, dist));
    vm::Quat qu = quat_from_to(v3sub(E0, S), v3sub(E, S));
    bones_rotate(B, a.upper_set, a.n_upper, S, qu);
    // clavicola: meta' della rotazione del braccio (ferma, col braccio girato molto, come col fucile stretto, i suoi
    // vertici in cima alla manica restavano indietro: triangolo fuori dalla manica, save dell'utente col pack 24/12,
    // tests\aa_pack1). Gli helper della spalla come nel gioco fra clavicola e braccio (0,54 e 0,77)
    static const float cl = (getenv)("PCVR_IK_CL") ? (float)atof((getenv)("PCVR_IK_CL")) : 0.5f;   // (prova)
    bones_rotate(B, &a.clav, 1, S, quat_part(qu, cl));
    bones_rotate(B, &a.sh1, 1, S, quat_part(qu, cl + 0.54f * (1 - cl)));
    bones_rotate(B, &a.sh2, 1, S, quat_part(qu, cl + 0.77f * (1 - cl)));
    vm::Vec3 E1 = bone_org(B, a.fore), W1 = bone_org(B, a.hand);
    vm::Quat qf = quat_from_to(v3sub(W1, E1), v3sub(W, E1));
    bones_rotate(B, a.fore_set, a.n_fore, E1, qf);
    static const float elb = (getenv)("PCVR_IK_ELB") ? (float)atof((getenv)("PCVR_IK_ELB")) : 0.5f;   // (prova)
    bones_rotate(B, &a.elbow, 1, E1, quat_part(qf, elb));   // helper del gomito: meta' dell'avambraccio
    static const bool noh = (getenv)("PCVR_IK_NOHAND") != nullptr;   // (prova) mano non girata
    if (H && !noh) {
        vm::Vec3 W2 = bone_org(B, a.hand), cur[3] = {bone_axis(B, a.hand, 0), bone_axis(B, a.hand, 1), bone_axis(B, a.hand, 2)};
        vm::Quat qh = quat_frames(cur, H);
        // torsione attorno all'avambraccio: meta' la prende l'avambraccio (la manica gira), come il braccio vero; tutta
        // sul polso la mano si attorcigliava
        vm::Vec3 ax = v3norm(v3sub(W2, E1));
        float tw = qh.x * ax.x + qh.y * ax.y + qh.z * ax.z;
        vm::Quat tq{ax.x * tw, ax.y * tw, ax.z * tw, qh.w};
        float tn = sqrtf(tq.x * tq.x + tq.y * tq.y + tq.z * tq.z + tq.w * tq.w);
        static const bool notw = (getenv)("PCVR_IK_NOTWIST") != nullptr;   // (prova) senza la torsione sull'avambraccio
        if (tn > 1e-6f && !notw) {
            tq = vm::Quat{tq.x / tn, tq.y / tn, tq.z / tn, tq.w / tn};
            bones_rotate(B, &a.fore, 1, E1, quat_part(tq, 0.5f));
            bones_rotate(B, &a.elbow, 1, E1, quat_part(tq, 0.25f));
        }
        bones_rotate(B, a.hand_set, a.n_hand, W2, qh);
        // helper del polso (anello di pelle dentro la manica): resta con l'avambraccio come nel gioco; girato con la mano
        // usciva dalla manica (aa_ik7, aa_ik9)
    }
    return bone_org(B, a.hand);
}

// IK delle due braccia ([mohaa] arm_ik): spalle ferme sul corpo (sotto la testa del visore), braccio destro piegato fino
// alla mano del modello (sull'impugnatura, rigida con l'arma), sinistro fino al controller sinistro con la sua rotazione
// (speculare della destra rispetto al suo controller), o fino alla mano del modello se stringe il fucile.
// Ritorna true se il braccio sinistro segue il controller.
// Dita delle mani libere (utente 25/12): ferme nella posa che hanno col MP40 ("lasciala fissa come e' con l'mp40"),
// uguali con ogni arma (prima restavano come le metteva l'animazione dell'arma). Ossa 14..28 / 38..52 nello spazio
// della mano (osso 13 / 37): origine, asse x, asse y (tests\aa_dita1, save The Command Post, PCVR_FINGER_DUMP)
static const float FING_L[15][9] = {
    {1.4803f, 1.2811f, -1.6912f, 0.6783f, 0.3030f, -0.6694f, 0.7335f, -0.2270f, 0.6406f},
    {4.8862f, 2.8023f, -5.0519f, 0.8034f, 0.2552f, -0.5379f, 0.5939f, -0.2796f, 0.7544f},
    {8.3775f, 3.9115f, -7.3893f, 0.9910f, -0.0091f, 0.1334f, -0.1269f, -0.3785f, 0.9169f},
    {10.5580f, -0.4966f, -3.2878f, 0.6769f, 0.7303f, -0.0916f, -0.7320f, 0.6810f, 0.0207f},
    {13.2402f, 2.3973f, -3.6509f, -0.7521f, 0.6587f, 0.0234f, -0.6545f, -0.7506f, 0.0910f},
    {10.9283f, 4.4222f, -3.5788f, -0.9969f, -0.0080f, 0.0780f, 0.0121f, -0.9986f, 0.0523f},
    {10.4833f, -0.8377f, -0.2717f, 0.4627f, 0.8713f, -0.1638f, -0.8865f, 0.4545f, -0.0869f},
    {12.5079f, 2.9748f, -0.9883f, -0.6968f, 0.7047f, -0.1338f, -0.7173f, -0.6849f, 0.1283f},
    {9.9817f, 5.5295f, -1.4735f, -0.9905f, -0.1353f, 0.0243f, 0.1374f, -0.9733f, 0.1838f},
    {10.0647f, -0.6534f, 2.0780f, 0.2861f, 0.9329f, -0.2188f, -0.9576f, 0.2705f, -0.0987f},
    {11.2741f, 3.2905f, 1.1530f, -0.5262f, 0.8217f, -0.2191f, -0.8497f, -0.5180f, 0.0981f},
    {9.6269f, 5.8627f, 0.4672f, -0.9959f, 0.0740f, -0.0519f, -0.0842f, -0.9685f, 0.2344f},
    {8.6945f, 0.2111f, 4.1556f, 0.4539f, 0.8590f, -0.2369f, -0.8895f, 0.4208f, -0.1782f},
    {10.0777f, 2.8291f, 3.4337f, 0.1240f, 0.9510f, -0.2834f, -0.9908f, 0.1033f, -0.0869f},
    {10.3843f, 5.1806f, 2.7329f, -0.8714f, 0.4535f, -0.1872f, -0.4877f, -0.8422f, 0.2299f},
};
static const float FING_R[15][9] = {
    {1.4803f, 1.2811f, 1.6912f, 0.6817f, 0.6094f, 0.4048f, 0.6714f, -0.3014f, -0.6770f},
    {4.9031f, 4.3410f, 3.7234f, 0.9312f, 0.3645f, -0.0054f, 0.2201f, -0.5740f, -0.7888f},
    {8.9496f, 5.9249f, 3.6998f, 0.7001f, -0.2749f, -0.6590f, -0.6522f, -0.6218f, -0.4335f},
    {10.5580f, -0.4966f, 3.2878f, 0.9867f, 0.0354f, 0.1589f, -0.0185f, 0.9941f, -0.1066f},
    {14.4676f, -0.3563f, 3.9175f, 0.6564f, 0.7538f, 0.0296f, -0.7368f, 0.6491f, -0.1891f},
    {16.4855f, 1.9610f, 4.0086f, 0.1877f, 0.9796f, -0.0711f, -0.9688f, 0.1728f, -0.1777f},
    {10.4833f, -0.8378f, 0.2717f, 0.5325f, 0.8406f, -0.0987f, -0.8431f, 0.5371f, 0.0259f},
    {12.8135f, 2.8407f, -0.1602f, -0.7521f, 0.6590f, 0.0105f, -0.6548f, -0.7489f, 0.1015f},
    {10.0870f, 5.2299f, -0.1221f, -0.9967f, 0.0368f, 0.0723f, -0.0316f, -0.9969f, 0.0720f},
    {10.0646f, -0.6534f, -2.0780f, 0.3683f, 0.9297f, -0.0089f, -0.9247f, 0.3673f, 0.1000f},
    {11.6216f, 3.2769f, -2.1158f, -0.7590f, 0.6446f, 0.0919f, -0.6440f, -0.7640f, 0.0404f},
    {9.2457f, 5.2949f, -1.8281f, -0.9924f, 0.0742f, 0.0981f, -0.0766f, -0.9968f, -0.0212f},
    {8.6945f, 0.2111f, -4.1556f, 0.4023f, 0.9089f, 0.1098f, -0.9084f, 0.3814f, 0.1716f},
    {9.9206f, 2.9811f, -3.8210f, -0.6519f, 0.7309f, 0.2019f, -0.7497f, -0.6613f, -0.0267f},
    {8.3085f, 4.7885f, -3.3216f, -0.9636f, 0.2211f, 0.1504f, -0.2418f, -0.9605f, -0.1374f},
};
// riscrive l'osso b: origine o e assi a0, a1 (spazio delle ossa); a2 col verso che aveva, righe con la loro lunghezza
void bone_set(float* B, int b, vm::Vec3 o, vm::Vec3 a0, vm::Vec3 a1) {
    float* r = B + b * 16;
    vm::Vec3 c0{r[4], r[5], r[6]}, c1{r[8], r[9], r[10]}, c2{r[12], r[13], r[14]};
    float sg = dot(v3cross(c0, c1), c2) < 0 ? -1.0f : 1.0f;
    vm::Vec3 a2 = v3scale(v3cross(a0, a1), sg);
    float l0 = v3len(c0), l1 = v3len(c1), l2 = v3len(c2);
    r[0] = o.x; r[1] = o.y; r[2] = o.z;
    r[4] = a0.x * l0; r[5] = a0.y * l0; r[6] = a0.z * l0;
    r[8] = a1.x * l1; r[9] = a1.y * l1; r[10] = a1.z * l1;
    r[12] = a2.x * l2; r[13] = a2.y * l2; r[14] = a2.z * l2;
}
void fingers_pose(float* B, int hb) {
    const float (*T)[9] = hb == 13 ? FING_L : FING_R;
    vm::Vec3 P = bone_org(B, hb), h0 = bone_axis(B, hb, 0), h1 = bone_axis(B, hb, 1), h2 = bone_axis(B, hb, 2);
    auto D = [&](float x, float y, float z) { return v3add(v3scale(h0, x), v3add(v3scale(h1, y), v3scale(h2, z))); };
    for (int k = 0; k < 15; k++) {
        const float* t = T[k];
        vm::Vec3 a0 = v3norm(D(t[3], t[4], t[5])), a1 = D(t[6], t[7], t[8]);
        a1 = v3norm(v3sub(a1, v3scale(a0, dot(a1, a0))));
        bone_set(B, hb + 1 + k, v3add(P, D(t[0], t[1], t[2])), a0, a1);
    }
}

bool arms_ik(float* B) {
    int why = !C.arm_ik ? 1 : !A.active ? 2 : !g_hand_ok[0] ? 3 : !g_hand_ok[1] ? 4 : !g_have_view ? 5 : mg_mounted() || tank_on() ||
              g_sh_turret ? 6 : binoc_on() ? 7 : AX.frame < g_frame_no - 2 ? 9 : 0;
    float hq[4], hp[3];
    if (!why && !st::head_pose(hq, hp)) why = 11;
    if (why) {
        static int last = -1;
        if (why != last && getenv("PCVR_BONE_PROBE")) logf("mohaa: (prova) braccia non piegate: motivo %d", why);
        last = why;
        return false;
    }
    const bool held = two_hands_held();
    if (C.arm_shoulder) g_arms_ik_any = g_frame_no;
    float upm = cfg().vr_units_per_meter;
    const st::HandInfo& hr = g_hand[1];
    const st::HandInfo& hl = g_hand[0];
    vm::Quat qr{hr.q[0], hr.q[1], hr.q[2], hr.q[3]}, ql{hl.q[0], hl.q[1], hl.q[2], hl.q[3]};
    vm::Vec3 pr{hr.p[0], hr.p[1], hr.p[2]}, pl{hl.p[0], hl.p[1], hl.p[2]};
    // ossa -> corpo (metri): stessa catena del draw dell'arma (on_eye), poi la scala dell'entita'
    // WORLD del draw delle braccia = entita' (asse, origine) * vista del fotogramma (tests\aa_tremo3): quella di questo
    // fotogramma, non quella del draw di prima. Col fotogramma di ritardo la mano sinistra tremava quando il gioco muove
    // il modello (oscillazione dell'arma girando, passi): save dell'utente 24/12, aa_tremo1 (16,6 cm al caricamento)
    vm::Mat4 Wc = AX.W;
    {
        const float* a = AX.ent_ax;
        vm::Mat4 E = vm::Mat4::identity();
        for (int r = 0; r < 3; r++) for (int c = 0; c < 3; c++) E.m[r][c] = a[r * 3 + c];
        for (int c = 0; c < 3; c++) E.m[3][c] = a[9 + c];
        if (fabsf(a[0]) + fabsf(a[1]) + fabsf(a[2]) > 0.5f) Wc = E * g_view;
    }
    vm::Mat4 full = Wc * AX.V * weapon_to_hand() * vm::pose_matrix(qr, v3scale(pr, upm));
    vm::Mat4 inv = affine_inverse(full);
    const float k = AX.scale;
    // mancini (richiesta dell'utente 28/12: IK anche per il mancino): braccia e arma si disegnano a specchio
    // (lh_mirror, nello spazio del controller dell'arma). L'IK si fa in un mondo a specchio: testa, spalle e i due
    // controller riflessi con lo stesso specchio (RL, spazio del corpo) diventano quelli di un destro; i calcoli sono
    // quelli di sempre e il disegno a specchio riporta le braccia dove stanno i controller veri (il braccio destro del
    // modello sul controller sinistro, che tiene l'arma; il sinistro del modello sul destro, la mano libera)
    const bool lh = cfg().vr_left_handed;
    const vm::Quat qv = qr;
    const vm::Vec3 pv = pr;
    vm::Mat4 RL = vm::Mat4::identity();
    if (lh) {
        vm::Mat4 T = grenade_hand_fix() * calib_weapon_mat() * vm::pose_matrix(qr, v3scale(pr, upm));
        vm::Mat4 Mx = vm::Mat4::identity();
        Mx.m[0][0] = -1;
        RL = affine_inverse(T) * Mx * T;
    }
    auto Rp = [&](vm::Vec3 m) { return lh ? v3scale(xf_point(v3scale(m, upm), RL), 1 / upm) : m; };   // punto (metri)
    auto Rd = [&](vm::Vec3 v) { return lh ? v3norm(v3sub(xf_point(v, RL), xf_point(vm::Vec3{}, RL))) : v; };
    auto Rq = [&](const vm::Quat& q) {   // posa del controller riflessa: R * Q * (x -> -x), di nuovo una rotazione
        if (!lh) return q;
        const vm::Vec3 I3[3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
        vm::Vec3 a[3] = {v3scale(Rd(vm::qrot(q, I3[0])), -1), Rd(vm::qrot(q, I3[1])), Rd(vm::qrot(q, I3[2]))};
        return quat_frames(I3, a);
    };
    auto to_body = [&](vm::Vec3 b) { return Rp(v3scale(xf_point(v3scale(b, k), full), 1 / upm)); };
    auto to_bone = [&](vm::Vec3 m) { return v3scale(xf_point(v3scale(Rp(m), upm), inv), 1 / k); };
    auto dir_body = [&](vm::Vec3 v) { return Rd(v3norm(v3sub(xf_point(v, full), xf_point(vm::Vec3{}, full)))); };
    auto dir_bone = [&](vm::Vec3 v) { v = Rd(v); return v3norm(v3sub(xf_point(v, inv), xf_point(vm::Vec3{}, inv))); };
    if (lh) { pr = Rp(pr); qr = Rq(qr); pl = Rp(pl); ql = Rq(ql); }
    // spalle: sotto la testa, girate con l'imbardata della testa. Nel mondo vero e poi riflesse: lo specchio dei mancini
    // e' attaccato al controller dell'arma, girando quella mano si inclina e nel mondo riflesso "su" non e' piu' y
    // (utente 29/12: "se ruoto la mano sinistra ruotano tutte e due le braccia"). La spalla del braccio destro del
    // modello e' quella vera dalla parte del controller dell'arma (la sinistra per il mancino)
    vm::Vec3 f = vm::qrot(vm::Quat{hq[0], hq[1], hq[2], hq[3]}, vm::Vec3{0, 0, 1});
    f.y = 0;
    f = v3len(f) > 1e-3f ? v3norm(f) : vm::Vec3{0, 0, 1};
    vm::Vec3 rt{f.z, 0, -f.x}, head{hp[0], hp[1], hp[2]};
    auto shoulder = [&](float side) {   // mondo vero
        return v3add(head, v3add(v3scale(rt, side * C.arm_shoulder_w), v3add(vm::Vec3{0, -C.arm_shoulder_drop, 0}, v3scale(f, -C.arm_shoulder_back))));
    };
    const float sd = lh ? -1.0f : 1.0f;   // lato vero del braccio destro del modello
    vm::Vec3 shL = to_bone(Rp(shoulder(-sd))), shR = to_bone(Rp(shoulder(sd)));
    // mano destra del modello (prima di cambiare le ossa): posto e assi, nel corpo e rispetto al controller destro
    vm::Vec3 wr = bone_org(B, 37), Hr[3] = {bone_axis(B, 37, 0), bone_axis(B, 37, 1), bone_axis(B, 37, 2)};
    vm::Vec3 wl = bone_org(B, 13), Hl[3] = {bone_axis(B, 13, 0), bone_axis(B, 13, 1), bone_axis(B, 13, 2)};
    vm::Vec3 tl = wl, Hd[3] = {Hl[0], Hl[1], Hl[2]};
    // mano destra del modello rispetto al controller destro (posto e assi): presi una volta per arma (primi 30
    // fotogrammi; l'animazione fa oscillare la mano sull'arma, respiro, e la sinistra speculare la copiava tremando).
    // Senza arma in mano (sul camion di The Command Post, utente 24/12: "le braccia andavano per i fatti loro") la mano
    // del modello e' dove la mette l'animazione (dietro le spalle): tutte e due le mani vanno ai controller con la presa
    // dell'ultima arma (o quella misurata col mitra, aa_furgone4)
    static struct { const void* key = nullptr; int n = 0; vm::Vec3 p{RM_DEF_P}, a[3]{{RM_DEF_A0}, {RM_DEF_A1}, {RM_DEF_A2}}; } RM;
    // un'arma vera attaccata alle braccia (nel fotogramma prima: le ossa si cambiano prima del suo draw). g_noweapon sul
    // camion diceva arma (aa_furgone7)
    const bool armed = g_frame_no - g_fp_weapon_frame <= 3;
    vm::Quat cr = vm::qconj(qr);
    if (armed) {
        const void* key = g_cur_grip ? (const void*)g_cur_grip : (const void*)g_weapon_tex_last;
        if (key != RM.key) { RM.key = key; RM.n = 0; }
        if (RM.n < 30) {
            RM.n++;
            RM.p = vm::qrot(cr, v3sub(to_body(wr), pr));
            for (int i = 0; i < 3; i++) RM.a[i] = vm::qrot(cr, dir_body(Hr[i]));
            if (RM.n == 30 && getenv("PCVR_FINGER_DUMP")) {   // (prova) dita nello spazio della mano: per la posa fissa
                for (int hb : {13, 37})
                    for (int i = hb + 1; i <= hb + 15; i++) {
                        vm::Vec3 o = v3sub(bone_org(B, i), bone_org(B, hb)), h0 = bone_axis(B, hb, 0), h1 = bone_axis(B, hb, 1), h2 = bone_axis(B, hb, 2);
                        vm::Vec3 a0 = bone_axis(B, i, 0), a1 = bone_axis(B, i, 1);
                        logf("mohaa: (prova) dito %d: %.4f %.4f %.4f / %.4f %.4f %.4f / %.4f %.4f %.4f", i, dot(o, h0), dot(o, h1), dot(o, h2),
                             dot(a0, h0), dot(a0, h1), dot(a0, h2), dot(a1, h0), dot(a1, h1), dot(a1, h2));
                    }
            }
            if (RM.n == 30 && getenv("PCVR_BONE_PROBE"))
                logf("mohaa: (prova) mano destra rispetto al controller: %.4f %.4f %.4f, assi %.4f %.4f %.4f / %.4f %.4f %.4f / %.4f %.4f %.4f",
                     RM.p.x, RM.p.y, RM.p.z, RM.a[0].x, RM.a[0].y, RM.a[0].z, RM.a[1].x, RM.a[1].y, RM.a[1].z, RM.a[2].x, RM.a[2].y, RM.a[2].z);
        }
    } else {
        RM.key = nullptr;
        wr = to_bone(v3add(pr, vm::qrot(qr, RM.p)));
        for (int i = 0; i < 3; i++) Hr[i] = dir_bone(vm::qrot(qr, RM.a[i]));
    }
    // anche col fucile stretto: la mano dell'animazione e' fatta per i modelli originali, con quelli del pack 2x cadeva
    // fuori dall'impugnatura (save dell'utente 24/12, Thompson, tests\aa_pack1); a due mani la canna passa dalla mano
    // sinistra, quindi la mano al controller sta dove si stringe, con ogni modello
    {
        // sinistra: speculare della destra (piano x del controller); l'asse z delle ossa sinistre e' rovesciato rispetto
        // alle destre (dita in USarmyplyr.skd: z opposte)
        // la sinistra libera e' girata sempre come col mitra (RM_DEF, aa_furgone5), non come la destra dell'arma in mano:
        // col Thompson (save dell'utente, Die Sturmgewehr) posa e torsione del braccio erano brutte, col MP40 no
        static const vm::Vec3 LP{RM_DEF_P}, LA[3] = {{RM_DEF_A0}, {RM_DEF_A1}, {RM_DEF_A2}};
        vm::Vec3 lp = LP;
        lp.x = -lp.x;
        vm::Vec3 tlb = v3add(pl, vm::qrot(ql, lp));
        // fucile stretto: la presa dell'animazione (assi della mano, distanza dall'asse della canna) fatta scorrere lungo la
        // canna disegnata fino all'altezza del controller sinistro. L'animazione e' fatta per i modelli originali: con
        // quelli del pack 2x la mano cadeva fuori dall'impugnatura (Thompson, tests\aa_pack1); al solo controller restava
        // aperta di lato alla canna (aa_pack8/9)
        const float* pmv = g_cur_grip && (g_cur_grip->pm[0] || g_cur_grip->pm[1] || g_cur_grip->pm[2]) ? g_cur_grip->pm
                           : g_cur_auto ? g_cur_auto->pm : nullptr;
        bool slid = false;
        if (held && pmv && g_have_wpn_W && g_frame_no - g_wpn_W_frame <= 3) {
            vm::Mat4 M = (g_wpn_W * g_wpn_V) * weapon_to_hand();
            vm::Vec3 ax{M.m[0][0], M.m[0][1], M.m[0][2]};
            if (v3len(ax) > 1e-6f) {
                // (canna e bocca dal controller vero, poi nel mondo a specchio per i mancini)
                vm::Vec3 bd = Rd(vm::qrot(qv, v3norm(ax)));
                vm::Vec3 wb = to_body(wl);
                // non oltre la bocca (3 cm prima) ne' piu' di 15 cm indietro: Sten corto, mano davanti alla canna (sh_ik1)
                vm::Vec3 mz = Rp(v3add(pv, vm::qrot(qv, v3scale(xf_point(vm::Vec3{pmv[0], pmv[1], pmv[2]}, M), 1 / upm))));
                float along = dot(v3sub(pl, wb), bd), lim = dot(v3sub(mz, wb), bd) - 0.03f;
                along = (std::max)(-0.15f, lim > -0.15f ? (std::min)(along, lim) : along);
                tlb = v3add(wb, v3scale(bd, along));
                for (int i = 0; i < 3; i++) Hd[i] = Hl[i];
                slid = true;
            }
        }
        if (slid) { tl = to_bone(tlb); goto left_done; }
        tl = to_bone(tlb);
        for (int i = 0; i < 3; i++) {
            vm::Vec3 la = LA[i];
            la.x = -la.x;
            vm::Vec3 bd = vm::qrot(ql, la);
            if (i == 2) bd = v3scale(bd, -1);
            Hd[i] = dir_bone(bd);
        }
    }
left_done:
    // gomito: in basso, un po' in fuori e dietro la mano (lungo il controller)
    // (nel mondo vero, come le spalle: q e' la posa riflessa, Rd la riporta)
    auto hint = [&](float side, const vm::Quat& q) {
        vm::Vec3 cf = Rd(vm::qrot(q, vm::Vec3{0, 0, 1}));
        return dir_bone(Rd(v3add(v3add(v3scale(rt, side * sd * 0.5f), vm::Vec3{0, -1, 0}), v3scale(cf, -0.6f))));
    };
    vm::Vec3 hR = hint(1, qr), hL = hint(-1, ql);
    // dita delle mani libere nella posa del MP40: la sinistra se non stringe il fucile, la destra senza arma
    if (!held) fingers_pose(B, 13);
    if (!armed) fingers_pose(B, 37);
    AX.tgt_body = Rp(to_body(tl)); AX.tgt_frame = g_frame_no;   // (prova) nello spazio vero
    vm::Vec3 gotR = arm_solve(B, ARM_R, C.arm_shoulder ? &shR : nullptr, wr, Hr, &hR);
    vm::Vec3 gotL = arm_solve(B, ARM_L, C.arm_shoulder ? &shL : nullptr, tl, Hd, &hL);
    static int said = 0;
    if (said++ < 3 || (getenv("PCVR_BONE_PROBE") && g_frame_no % 60 == 0)) {
        vm::Vec3 a = bone_axis(B, 13, 0);
        logf("mohaa: braccia sulle spalle: sinistro %s, polso voluto %.1f %.1f %.1f ottenuto %.1f %.1f %.1f (asse x della mano "
             "%.2f su %.2f); destro polso voluto %.1f %.1f %.1f ottenuto %.1f %.1f %.1f; spalle sx %.1f %.1f %.1f dx %.1f %.1f %.1f (scala %.3f); "
             "arma %d, polso destro nel corpo %.2f %.2f %.2f (controller %.2f %.2f %.2f)",
             held ? "sul fucile" : "al controller", tl.x, tl.y, tl.z, gotL.x, gotL.y, gotL.z, dot(a, Hd[0]), 1.0f, wr.x, wr.y, wr.z,
             gotR.x, gotR.y, gotR.z, shL.x, shL.y, shL.z, shR.x, shR.y, shR.z, k, armed ? 1 : 0, to_body(wr).x, to_body(wr).y,
             to_body(wr).z, pr.x, pr.y, pr.z);
    }
    return !held;
}

void bone_probe() {
    static const char* ev = (getenv)("PCVR_BONE_PROBE");
    if ((!ev && !C.arm_ik) || !eng::X || !eng::cur_entity || eng::cur_entity != eng::X->cur_entity) return;
    static int done = -1;
    if (done == g_frame_no) return;
    done = g_frame_no;
    AX.B = nullptr;
    const int mode = ev ? atoi(ev) : 0;
    static int said = 0;
    __try {
        const BYTE* base = *(const BYTE* const*)eng::X->ent_base;
        if (!base) return;
        const BYTE* arms = nullptr;
        int ai = -1;
        for (int i = 0; i < 64 && !arms; i++) {
            const BYTE* e = base + i * 0x1B8;
            uint32_t fx = *(const uint32_t*)(e + 4);
            int par = *(const int*)(e + 0x1C);
            if ((fx & 4) && (fx & 0x01000000) && par == 1023) { arms = e; ai = i; }
        }
        if (!arms) return;
        int bs = *(const int*)(arms + 0x184);
        if (bs < 0 || bs > 20000 - 58) return;
        const BYTE* tiki = *(const BYTE* const*)(arms + 0x180);
        if (!tiki || *(const short*)(tiki + 0x3C) != 58) return;   // non lo scheletro delle braccia del soldato
        float sc = *(const float*)(arms + 0x11C) * *(const float*)(tiki + 0x14);
        // ossa calcolate dal renderer: AA 0xAABCD8, Spearhead 0xC511B8 (stesso codice: [entita'+0x184] << 6 + base, in SH
        // a 0x4B7FFB / 0x4B91E9; stesso modello USarmyplyr.skd a 58 ossa)
        float* B = (float*)(uintptr_t)((eng::is_spearhead() ? 0xC511B8 : 0xAABCD8) + 64 * bs);
        memcpy(AX.ent_ax, arms + 0x20, 9 * 4);
        memcpy(AX.ent_ax + 9, arms + 0x48, 3 * 4);
        AX.B = B;
        AX.scale = sc > 1e-4f ? sc : 1.0f;
        AX.bone_frame = g_frame_no;
        auto org = [&](int b) { return vm::Vec3{B[b * 16], B[b * 16 + 1], B[b * 16 + 2]}; };
        if (ev && (g_frame_no % 60 == 0 || said < 2)) {
            said++;
            vm::Vec3 a = org(11), b = org(12), c = org(13), ra = org(35), rb = org(36), rc = org(37), tw = org(53);
            logf("mohaa: (prova) ossa delle braccia: entita' %d, primo osso %d, scala %.3f; sinistra spalla %.1f %.1f %.1f gomito %.1f %.1f %.1f "
                 "mano %.1f %.1f %.1f; destra spalla %.1f %.1f %.1f gomito %.1f %.1f %.1f mano %.1f %.1f %.1f, tag arma %.1f %.1f %.1f",
                 ai, bs, sc, a.x, a.y, a.z, b.x, b.y, b.z, c.x, c.y, c.z, ra.x, ra.y, ra.z, rb.x, rb.y, rb.z, rc.x, rc.y, rc.z, tw.x, tw.y, tw.z);
        }
        if (mode == 2 || mode == 3) {
            // avambraccio (2 sinistro, 3 destro) e tutto quello che ci sta attaccato girati attorno al gomito
            const int k0 = mode == 2 ? 12 : 36;
            vm::Vec3 piv = org(k0);
            vm::Vec3 ax = v3norm(vm::Vec3{B[k0 * 16 + 12], B[k0 * 16 + 13], B[k0 * 16 + 14]});
            int list[19];
            for (int i = 0; i < 19; i++) list[i] = k0 + i;
            bones_rotate(B, list, 19, piv, vm::quat_axis(ax.x, ax.y, ax.z, 60.0f / DEG));
        } else if (arms_ik(B)) {
            g_arm_ik_frame = g_frame_no;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

// draw delle braccia: la loro trasformazione serve all'IK del fotogramma dopo; con PCVR_BONE_PROBE si controlla anche
// la scala fra ossa e vertici (vertice della mano piu' vicino all'osso 13, con e senza la scala dell'entita')
void arms_draw_seen(const DrawInfo& d) {
    if (!d.dev || AX.frame == g_frame_no) return;
    D3DMATRIX w;
    d.dev->GetTransform(D3DTS_WORLD, &w);
    AX.W = vm::Mat4::from(&w._11);
    AX.V = vm::Mat4::from(&g_draw_view._11);
    static const bool la = (getenv)("PCVR_IK_LOGALL") != nullptr;
    if (la && AX.tgt_frame == g_frame_no && AX.B && AX.bone_frame == g_frame_no && g_hand_ok[1]) {
        // (prova) polso sinistro com'e' disegnato (matrici di questo draw) contro quello voluto
        float upm = cfg().vr_units_per_meter;
        const st::HandInfo& hr = g_hand[1];
        vm::Mat4 full = AX.W * AX.V * weapon_to_hand() * vm::pose_matrix(vm::Quat{hr.q[0], hr.q[1], hr.q[2], hr.q[3]},
                                                                          vm::Vec3{hr.p[0] * upm, hr.p[1] * upm, hr.p[2] * upm});
        vm::Mat4 old = AX.Wp * AX.Vp * weapon_to_hand() * vm::pose_matrix(vm::Quat{hr.q[0], hr.q[1], hr.q[2], hr.q[3]},
                                                                          vm::Vec3{hr.p[0] * upm, hr.p[1] * upm, hr.p[2] * upm});
        vm::Vec3 b13{AX.B[13 * 16] * AX.scale, AX.B[13 * 16 + 1] * AX.scale, AX.B[13 * 16 + 2] * AX.scale};
        vm::Vec3 dw = v3scale(xf_point(b13, full), 1 / upm), dp = v3scale(xf_point(b13, old), 1 / upm);
        logf("mohaa: (prova) polso sinistro: voluto %.3f %.3f %.3f, disegnato %.3f %.3f %.3f (scarto %.1f cm; con le matrici "
             "del fotogramma prima %.1f cm), mano destra %.4f %.4f %.4f %.4f", AX.tgt_body.x, AX.tgt_body.y, AX.tgt_body.z, dw.x, dw.y, dw.z,
             v3len(v3sub(dw, AX.tgt_body)) * 100, v3len(v3sub(dp, AX.tgt_body)) * 100, hr.q[0], hr.q[1], hr.q[2], hr.q[3]);
    }
    if (la && g_frame_no % 30 == 0) {
        const float* a = AX.ent_ax;
        logf("mohaa: (prova) braccia: WORLD %.3f %.3f %.3f / %.3f %.3f %.3f / %.3f %.3f %.3f / %.1f %.1f %.1f; entita' %.3f %.3f %.3f / "
             "%.3f %.3f %.3f / %.3f %.3f %.3f / %.1f %.1f %.1f", AX.W.m[0][0], AX.W.m[0][1], AX.W.m[0][2], AX.W.m[1][0], AX.W.m[1][1],
             AX.W.m[1][2], AX.W.m[2][0], AX.W.m[2][1], AX.W.m[2][2], AX.W.m[3][0], AX.W.m[3][1], AX.W.m[3][2], a[0], a[1], a[2], a[3], a[4],
             a[5], a[6], a[7], a[8], a[9], a[10], a[11]);
    }
    if (la && g_frame_no % 30 == 0) {
        const float* a = AX.ent_ax;
        vm::Mat4 E = vm::Mat4::identity();
        for (int r = 0; r < 3; r++) for (int c = 0; c < 3; c++) E.m[r][c] = a[r * 3 + c];
        for (int c = 0; c < 3; c++) E.m[3][c] = a[9 + c];
        vm::Mat4 M = affine_inverse(E) * AX.W, G = g_view;
        logf("mohaa: (prova) braccia: inv(entita')*WORLD %.3f %.3f %.3f / %.3f %.3f %.3f / %.3f %.3f %.3f / %.1f %.1f %.1f; g_view %.3f %.3f %.3f / "
             "%.3f %.3f %.3f / %.3f %.3f %.3f / %.1f %.1f %.1f", M.m[0][0], M.m[0][1], M.m[0][2], M.m[1][0], M.m[1][1], M.m[1][2], M.m[2][0],
             M.m[2][1], M.m[2][2], M.m[3][0], M.m[3][1], M.m[3][2], G.m[0][0], G.m[0][1], G.m[0][2], G.m[1][0], G.m[1][1], G.m[1][2],
             G.m[2][0], G.m[2][1], G.m[2][2], G.m[3][0], G.m[3][1], G.m[3][2]);
    }
    AX.Wp = AX.W; AX.Vp = AX.V;
    AX.frame = g_frame_no;
    static const bool ev = (getenv)("PCVR_BONE_PROBE") != nullptr;
    if (!ev || g_frame_no % 60 || !AX.B || AX.bone_frame != g_frame_no || !pcvr::gl_last_positions) return;
    const float (*xyz)[3] = nullptr;
    int n = pcvr::gl_last_positions(&xyz);
    if (n < 100 || !xyz) return;
    vm::Vec3 h{AX.B[13 * 16], AX.B[13 * 16 + 1], AX.B[13 * 16 + 2]};
    float m1 = 1e9f, ms = 1e9f;
    for (int i = 0; i < n; i++) {
        vm::Vec3 v{xyz[i][0], xyz[i][1], xyz[i][2]};
        m1 = (std::min)(m1, v3len(v3sub(v, h)));
        ms = (std::min)(ms, v3len(v3sub(v, v3scale(h, AX.scale))));
    }
    logf("mohaa: (prova) braccia: %u vertici, vertice piu' vicino all'osso della mano sinistra %.2f (con la scala %.3f: %.2f)",
         d.verts, m1, AX.scale, ms);
}

// (prova, PCVR_ENT_PROBE=1) entita' che il renderer sta disegnando (AA; Spearhead 0x16785A4, base 0x1678240): backEnd.currentEntity 0x137F5B0 =
// &refdef.entities[n] (0x1B8 byte l'una, base in 0x137F260), scritto in RB_RenderDrawSurfList (0x499694) prima di
// R_RotateForEntity (0x49B2D0); +4 renderfx (4 = RF_DEPTHHACK). 0x13E3A70 e' l'analogo per i modelli statici (0x2F4 byte)
// Entita' del draw in prima persona: 1 = braccia del giocatore, 2 = altro (l'arma, attaccata alle braccia), 0 = non letta.
// Le braccia (tests\aa_ent2/3): entita' 0, renderfx 0x01200816, modello 224, genitore 1023 (nessuno), a ogni dettaglio
// (644/748/750 vertici); le armi renderfx 0x00200016 con genitore 0 (le braccia): Colt 238, Thompson 251, Springfield 246
int fp_entity_kind() {
    if (!eng::cur_entity) return 0;
    uint32_t fx = 0, par = 0;
    __try {
        const uint32_t* e = *(const uint32_t* const*)eng::cur_entity;
        if (!e) return 0;
        fx = e[1]; par = e[7];
    } __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
    if (!(fx & 4)) return 0;   // non RF_DEPTHHACK: non e' la prima persona
    return (fx & 0x01000000) && par == 1023 ? 1 : 2;
}

void ent_probe(const DrawInfo& d) {
    if (!eng::X || !eng::cur_entity) return;
    uint32_t e = 0, base = 0, w[24] = {};
    __try {
        e = *(const uint32_t*)eng::cur_entity;
        base = *(const uint32_t*)eng::X->ent_base;
        if (e) memcpy(w, (const void*)(uintptr_t)e, sizeof(w));
    } __except (EXCEPTION_EXECUTE_HANDLER) { return; }
    int idx = base && e >= base && (e - base) % 0x1B8 == 0 ? (int)((e - base) / 0x1B8) : -1;
    const float* f = (const float*)w;
    logf("mohaa: (prova) entita' del draw (%u vertici): n %d renderfx %08X modello %u genitore %d origine %.0f %.0f %.0f", d.verts,
         idx, w[1], w[2], (int)w[7], f[18], f[19], f[20]);
}

int eye_passes(const DrawInfo& d) {
    AS.on = false;
    if (g_kind != Kind::Weapon || !(d.verts == 720 || d.verts == 722 || d.verts == 216)) return 1;
    if (!C.arm_split || !A.active || !g_hand_ok[1] || !g_have_view || mg_mounted() || TW.sup <= 0) return 1;
    if (!g_have_wpn_W || g_frame_no - g_wpn_W_frame > 0) return 1;   // fucile non ancora disegnato in questo fotogramma
    const float* q0 = TW.q_real; const float* q1 = g_hand[1].q;
    float dq = fabsf(q0[0] * q1[0] + q0[1] * q1[1] + q0[2] * q1[2] + q0[3] * q1[3]);
    if (dq > 0.99999f) return 1;   // stessa posa (meno di ~0,5 gradi): niente da dividere
    vm::Vec3 a = v3norm(vm::Vec3{g_wpn_W.m[0][0], g_wpn_W.m[0][1], g_wpn_W.m[0][2]});
    vm::Vec3 l = v3sub(vm::Vec3{1, 0, 0}, v3scale(a, a.x));
    if (v3len(l) < 0.3f) return 1;
    l = v3norm(l);
    if (d.verts != 216) { if (!arm_split_hands(d, a, l)) return 1; }
    else if (AS.cut_frame != g_frame_no || !arm_split_sleeves(d, l)) return 1;
    AS.l[0] = l.x; AS.l[1] = l.y; AS.l[2] = l.z;
    AS.on = true;
    return 3;
}

void arm_split_planes(IDirect3DDevice9* dev, int pass) {
    if (!AS.set) {
        dev->GetRenderState(D3DRS_CLIPPLANEENABLE, &AS.en_save);
        for (int i = 0; i < 2; i++) dev->GetClipPlane(i, AS.pl_save[i]);
        AS.set = true;
    }
    // piano (n, d): si tiene n.p + d >= 0
    float back[4] = {-AS.w[0], -AS.w[1], -AS.w[2], AS.cs};     // w.p <= cs
    float front[4] = {AS.w[0], AS.w[1], AS.w[2], -AS.cs};      // w.p >= cs
    float right[4] = {AS.l[0], AS.l[1], AS.l[2], -AS.ct};      // l.p >= ct
    float left[4] = {-AS.l[0], -AS.l[1], -AS.l[2], AS.ct};     // l.p <= ct
    if (pass == 0) { dev->SetClipPlane(0, back); dev->SetClipPlane(1, right); dev->SetRenderState(D3DRS_CLIPPLANEENABLE, 3); }
    else if (pass == 1) { dev->SetClipPlane(0, front); dev->SetRenderState(D3DRS_CLIPPLANEENABLE, 1); }
    else { dev->SetClipPlane(0, back); dev->SetClipPlane(1, left); dev->SetRenderState(D3DRS_CLIPPLANEENABLE, 3); }
}

// Pistola in mano (richiesta dell'utente): il braccio sinistro del gioco non si disegna. Fermo sta 60 cm sotto la
// mano destra, ma nella ricarica la mano sinistra sale sulla pistola e si vede (tests\pistsx21). Un piano di taglio
// non basta (nella ricarica le mani si toccano): i vertici del braccio sinistro si schiacciano in un punto nel
// buffer dei vertici di QindieGL (vertice i del draw = i * passo dall'inizio, base -primo), triangoli degeneri.
// - Mani (722 vertici): due blocchi, sinistra 360 e destra 362, in ordine che cambia fra un fotogramma e l'altro;
//   coordinate di texture uguali all'inizio di ogni blocco: se il vertice 360 ha quelle del vertice 0 la sinistra
//   e' prima (0..359), se le ha il 362 e' dopo (362..721).
// - Maniche (216): 108 vertici per braccio intercalati in un ordine fisso; lo schema si impara con la pistola ferma
//   (vuoto di 7 unita' lungo x fra le due maniche nello spazio della telecamera del gioco) e vale anche nella ricarica.
std::vector<char> g_left_sleeve;          // 216 valori: 1 = vertice della manica sinistra (vuoto finche' non imparato)

void pistol_learn_sleeve(const DrawInfo& d) {
    std::vector<vm::Vec3> pts;
    if (!draw_points(d, pts) || pts.size() != 216) return;
    std::vector<float> x;
    for (auto& q : pts) x.push_back(q.x);
    std::vector<float> xs = x;
    std::sort(xs.begin(), xs.end());
    float g = 0, c = 0;
    for (size_t i = 0; i + 1 < xs.size(); i++)
        if (xs[i + 1] - xs[i] > g) { g = xs[i + 1] - xs[i]; c = 0.5f * (xs[i] + xs[i + 1]); }
    if (g < 5) return;
    std::vector<char> m(216);
    int n = 0;
    for (int i = 0; i < 216; i++) n += (m[i] = x[i] < c ? 1 : 0);
    if (n != 108) return;
    if (g_left_sleeve != m) logf("mohaa: pistola: manica sinistra riconosciuta (108 vertici su 216, vuoto %.1f unita')", g);
    g_left_sleeve = m;
}

void pistol_hide_left_arm(const DrawInfo& d) {
    static int frame = -1, idx = -1;
    if (frame == g_frame_no && idx == d.index) return;   // una volta per draw (vale per tutti e due gli occhi)
    frame = g_frame_no; idx = d.index;
    if (d.verts == 216) pistol_learn_sleeve(d);
    if (d.verts == 216 && g_left_sleeve.size() != 216) return;
    IDirect3DVertexBuffer9* vb = nullptr;
    UINT off = 0, stride = 0;
    if (FAILED(d.dev->GetStreamSource(0, &vb, &off, &stride)) || !vb) return;
    BYTE* p = nullptr;
    static int said = 0;
    if (stride >= 24 && SUCCEEDED(vb->Lock(off, d.verts * stride, (void**)&p, D3DLOCK_NOOVERWRITE)) && p) {
        int lo = -1, hi = -1;   // mani: blocco sinistro
        if (d.verts == 722) {
            const float* t0 = (const float*)(p + 16);
            const float* t360 = (const float*)(p + 360 * stride + 16);
            const float* t362 = (const float*)(p + 362 * stride + 16);
            if (t360[0] == t0[0] && t360[1] == t0[1]) { lo = 0; hi = 360; }
            else if (t362[0] == t0[0] && t362[1] == t0[1]) { lo = 362; hi = 722; }
            else if (said++ < 3) logf("mohaa: pistola: mani senza i due blocchi attesi (360/362): braccio sinistro lasciato");
        }
        float k[3] = {0, 0, 0};
        bool have = false;
        for (unsigned i = 0; i < d.verts; i++) {
            bool left = d.verts == 722 ? ((int)i >= lo && (int)i < hi) : g_left_sleeve[i] != 0;
            if (!left) continue;
            float* v = (float*)(p + i * stride);
            if (!have) { k[0] = v[0]; k[1] = v[1]; k[2] = v[2]; have = true; }
            else { v[0] = k[0]; v[1] = k[1]; v[2] = k[2]; }
        }
        vb->Unlock();
    }
    vb->Release();
}

// Mani e maniche con le texture originali del gioco (Pak2) anche col pack 2x (utente 25/12: "senza mod e' molto
// meglio"). Il pack ha solo texture (nessun modello): quelle di mani e maniche sono il doppio. Una texture usata dal
// modello delle braccia si riconosce confrontandola, ridotta, con le originali (textures/models/human/ con hand o
// sleeve nel nome); se e' piu' grande di quella che le somiglia di piu' si disegna l'originale al suo posto.
bool tga_decode(const std::vector<uint8_t>& d, int& w, int& h, std::vector<uint32_t>& out);
struct OrigTex { std::string name; int w = 0, h = 0; std::vector<uint32_t> px; IDirect3DTexture9* tex = nullptr; };
struct ArmTexSwap {
    bool loaded = false;
    std::vector<OrigTex> orig;
    std::vector<std::pair<IDirect3DBaseTexture9*, int>> seen;   // texture del gioco -> originale (-1 nessuna)
    IDirect3DBaseTexture9* saved = nullptr;
    bool set = false;
} ATX;

void atx_load() {
    ATX.loaded = true;
    std::vector<std::string> fs;
    pk3::list_files("textures/models/human/", ".tga", fs);
    for (const auto& f : fs) {
        if (f.find("hand") == std::string::npos && f.find("sleeve") == std::string::npos) continue;
        std::vector<uint8_t> d;
        OrigTex o;
        if (!pk3::read_file_base(f.c_str(), d) || !tga_decode(d, o.w, o.h, o.px)) continue;
        o.name = f;
        ATX.orig.push_back(std::move(o));
    }
    logf("mohaa: mani e maniche: %d texture originali lette", (int)ATX.orig.size());
}

int atx_match(IDirect3DDevice9* dev, IDirect3DBaseTexture9* bt) {
    if (bt->GetType() != D3DRTYPE_TEXTURE) return -1;
    IDirect3DTexture9* t = (IDirect3DTexture9*)bt;
    D3DSURFACE_DESC sd;
    if (FAILED(t->GetLevelDesc(0, &sd))) return -1;
    if (sd.Format != D3DFMT_A8R8G8B8 && sd.Format != D3DFMT_X8R8G8B8) {
        logf("mohaa: mani e maniche: texture %ux%u formato %d non confrontabile", sd.Width, sd.Height, (int)sd.Format);
        return -1;
    }
    D3DLOCKED_RECT lr;
    if (FAILED(t->LockRect(0, &lr, nullptr, D3DLOCK_READONLY))) return -1;
    int best = -1;
    float bd = 1e9f;
    for (int k = 0; k < (int)ATX.orig.size(); k++) {
        const OrigTex& o = ATX.orig[k];
        if ((int)sd.Width * o.h != (int)sd.Height * o.w) continue;   // stesse proporzioni
        float sum = 0;
        int n = 0;
        for (int y = 0; y < 32; y++)
            for (int x = 0; x < 32; x++) {
                int ox = (x * 2 + 1) * o.w / 64, oy = (y * 2 + 1) * o.h / 64;
                int gx = (x * 2 + 1) * (int)sd.Width / 64, gy = (y * 2 + 1) * (int)sd.Height / 64;
                uint32_t a = o.px[(size_t)oy * o.w + ox];
                uint32_t b = ((const uint32_t*)((const BYTE*)lr.pBits + (size_t)gy * lr.Pitch))[gx];
                for (int c = 0; c < 24; c += 8) sum += (float)abs((int)((a >> c) & 255) - (int)((b >> c) & 255));
                n += 3;
            }
        float m = sum / n;
        if (m < bd) { bd = m; best = k; }
    }
    t->UnlockRect(0);
    if (best < 0) return -1;
    OrigTex& o = ATX.orig[best];
    bool use = bd < 40 && (int)sd.Width > o.w;
    logf("mohaa: mani e maniche: texture %ux%u del modello delle braccia somiglia a %s (%dx%d, scarto medio %.1f): %s",
         sd.Width, sd.Height, o.name.c_str(), o.w, o.h, bd, use ? "si usa l'originale" : "lasciata");
    if (!use) return -1;
    if (!o.tex) {
        if (FAILED(dev->CreateTexture(o.w, o.h, 0, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &o.tex, nullptr))) { o.tex = nullptr; return -1; }
        std::vector<uint32_t> cur = o.px;
        int w = o.w, h = o.h;
        for (DWORD lv = 0; lv < o.tex->GetLevelCount(); lv++) {
            D3DLOCKED_RECT r;
            if (SUCCEEDED(o.tex->LockRect(lv, &r, nullptr, 0))) {
                for (int y = 0; y < h; y++) memcpy((BYTE*)r.pBits + (size_t)y * r.Pitch, &cur[(size_t)y * w], (size_t)w * 4);
                o.tex->UnlockRect(lv);
            }
            int nw = (std::max)(1, w / 2), nh = (std::max)(1, h / 2);
            std::vector<uint32_t> nx((size_t)nw * nh);
            for (int y = 0; y < nh; y++)
                for (int x = 0; x < nw; x++) {
                    uint32_t acc[4] = {};
                    for (int j = 0; j < 4; j++) {
                        int sx = (std::min)(w - 1, x * 2 + (j & 1)), sy = (std::min)(h - 1, y * 2 + (j >> 1));
                        uint32_t v = cur[(size_t)sy * w + sx];
                        for (int c = 0; c < 4; c++) acc[c] += (v >> (8 * c)) & 255;
                    }
                    nx[(size_t)y * nw + x] = (acc[0] / 4) | (acc[1] / 4) << 8 | (acc[2] / 4) << 16 | (acc[3] / 4) << 24;
                }
            cur.swap(nx); w = nw; h = nh;
        }
    }
    return best;
}

void arm_tex_swap(const DrawInfo& d) {
    if (ATX.set) return;
    IDirect3DBaseTexture9* bt = nullptr;
    if (FAILED(d.dev->GetTexture(0, &bt)) || !bt) return;
    int idx = -2;
    for (auto& s : ATX.seen) if (s.first == bt) { idx = s.second; break; }
    if (idx == -2) {
        if (fp_entity_kind() != 1 || ATX.seen.size() > 64) { bt->Release(); return; }   // solo dal modello delle braccia
        if (!ATX.loaded) atx_load();
        idx = ATX.orig.empty() ? -1 : atx_match(d.dev, bt);
        ATX.seen.push_back({bt, idx});
    }
    if (idx < 0 || !ATX.orig[idx].tex) { bt->Release(); return; }
    ATX.saved = bt;   // riferimento tenuto fino a after_eyes
    d.dev->SetTexture(0, ATX.orig[idx].tex);
    ATX.set = true;
}

void on_eye(const DrawInfo& d, const EyeInfo& e) {
    if (g_kind == Kind::Weapon && C.arms_orig_tex) arm_tex_swap(d);
    if (g_kind == Kind::Weapon && C.pistol_hide_left && (d.verts == 722 || d.verts == 216) && !mg_mounted() &&
        pistol_in_hand_now() && g_arm_ik_frame != g_frame_no)   // col braccio piegato verso il controller lo si vede
        pistol_hide_left_arm(d);
    if (g_kind == Kind::World) { L.world_q = e.proj[10]; L.world_r = e.proj[14]; L.have_qr = true; }
    if (g_kind == Kind::Weapon && e.eye == 0 && laser_mode() && A.active) {
        // pixel dell'arma segnati nello stencil (bit 0x80): il laser non li conta (se il gioco non usa lo stencil qui)
        // solo i draw che scrivono la profondita' (il modello): fumo e fiammata dello sparo no (coprirebbero il raggio)
        DWORD en = 0, zw = 0;
        d.dev->GetRenderState(D3DRS_STENCILENABLE, &en);
        d.dev->GetRenderState(D3DRS_ZWRITEENABLE, &zw);
        if (!en && zw) {
            for (int i = 0; i < 7; i++) d.dev->GetRenderState(ST_STATES[i], &L.st_save[i]);
            d.dev->SetRenderState(D3DRS_STENCILENABLE, TRUE);
            d.dev->SetRenderState(D3DRS_STENCILFUNC, D3DCMP_ALWAYS);
            d.dev->SetRenderState(D3DRS_STENCILPASS, D3DSTENCILOP_REPLACE);
            d.dev->SetRenderState(D3DRS_STENCILFAIL, D3DSTENCILOP_KEEP);
            d.dev->SetRenderState(D3DRS_STENCILZFAIL, D3DSTENCILOP_KEEP);
            d.dev->SetRenderState(D3DRS_STENCILREF, 0x80);
            d.dev->SetRenderState(D3DRS_STENCILWRITEMASK, 0x80);
            L.st_set = true;
        }
    }
    vm::Mat4 flip = vm::Mat4::identity();
    flip.m[2][2] = -1;   // telecamera OpenGL (destrorsa) -> sinistrorsa, come fa il nucleo
    vm::Mat4 gv = vm::Mat4::from(&g_draw_view._11);
    if (g_kind == Kind::Sky) {
        vm::Mat4 E = vm::Mat4::from(e.eye_view);
        // solo la rotazione della testa (cielo a portale: la testa nella scala della miniatura)
        float ts = g_draw_portal ? g_portal_scale : 0.0f;
        E.m[3][0] *= ts; E.m[3][1] *= ts; E.m[3][2] *= ts;
        vm::Mat4 v = gv * flip * E;
        d.dev->SetTransform(D3DTS_VIEW, (const D3DMATRIX*)v.m);
    }
    if (g_part.on && e.eye == 0 && e.pass == 0) {
        // verso la testa (occhio sinistro: 3 cm di differenza, niente da rifare fra i due occhi)
        vm::Mat4 Ei = rigid_inverse(vm::Mat4::from(e.eye_view));
        particle_face(d.dev, vm::Vec3{Ei.m[3][0], Ei.m[3][1], -Ei.m[3][2]}, v3norm(vm::Vec3{Ei.m[1][0], Ei.m[1][1], -Ei.m[1][2]}));
    }
    if (g_kind == Kind::Sky) {
        // (gia' fatto sopra)
    } else if (g_kind == Kind::Sprite) {
        // occhio nello spazio della telecamera del gioco: E porta da quello (sinistrorso, dopo flip) all'occhio
        vm::Mat4 Ei = rigid_inverse(vm::Mat4::from(e.eye_view));
        vm::Vec3 eye{Ei.m[3][0], Ei.m[3][1], -Ei.m[3][2]};
        const vm::Vec3& a = g_spr.axis;
        vm::Vec3 dp = v3sub(g_spr.ctr, eye);
        dp = v3sub(dp, v3scale(a, dot(dp, a)));
        float l = v3len(dp);
        if (l > 1e-3f) {
            dp = v3scale(dp, 1 / l);
            float ang = atan2f(dot(a, v3cross(g_spr.fp, dp)), dot(g_spr.fp, dp));
            vm::Mat4 r = vm::translation(v3scale(g_spr.ctr, -1)) * vm::rotation(vm::quat_axis(a.x, a.y, a.z, ang)) *
                         vm::translation(g_spr.ctr);
            vm::Mat4 nw = vm::Mat4::from(&g_spr.world._11) * r;
            d.dev->SetTransform(D3DTS_WORLD, (const D3DMATRIX*)nw.m);
        }
    } else if (g_kind == Kind::Weapon && tank_on() && g_have_view) {
        // carro: il modello "arma" e' il portello della torretta, disegnato attorno alla telecamera del gioco (2 m davanti
        // al perno): lo si mette attorno agli occhi, che stanno sul perno (gira con la torretta)
        vm::Mat4 bf = body_full(g_view), b0 = bf;
        b0.m[3][0] = b0.m[3][1] = b0.m[3][2] = 0;
        vm::Mat4 v = gv * flip * b0 * rigid_inverse(bf) * vm::Mat4::from(e.eye_view);
        d.dev->SetTransform(D3DTS_VIEW, (const D3DMATRIX*)v.m);
    } else if (g_kind == Kind::Weapon && A.active && g_hand_ok[1] && g_have_view && !mg_mounted() && !tank_on() && !g_sh_turret) {
        // (sulla mitragliatrice fissa il modello resta dove lo mette il gioco: sull'arma, non nella mano; anche sul cannone
        // antiaereo di Spearhead: nella mano girava attorno all'impugnatura, "il cannone ruota attorno all'asse sbagliato")
        // arma nella mano destra: telecamera del gioco -> impugnatura all'origine -> posa del controller (spazio del
        // corpo) -> occhio (eye_view comprende body_transform: la si toglie)
        float upm = cfg().vr_units_per_meter;
        const st::HandInfo& h = g_hand[1];
        const Grip* gr = g_cur_grip;
        float gx = gr ? gr->x : C.grip[0], gy = gr ? gr->y : C.grip[1], gz = gr ? gr->z : C.grip[2];
        float gp = grip_pitch_eff(gr);
        vm::Mat4 g = vm::Mat4::identity();
        float s = C.weapon_scale;
        g.m[0][0] = g.m[1][1] = g.m[2][2] = s;
        g.m[3][0] = -gx * s; g.m[3][1] = -gy * s; g.m[3][2] = -gz * s;
        // canna del modello inclinata di gp in su: la si riporta in orizzontale (rotazione attorno a x, + = punta in giu')
        vm::Mat4 tilt = vm::rotation(vm::quat_axis(0, 1, 0, grip_yaw(gr) * RAD)) * vm::rotation(vm::quat_axis(1, 0, 0, gp * RAD));
        tilt = tilt * vm::translation(vm::Vec3{-g_grip_off[0] * s, -g_grip_off[1] * s, -g_grip_off[2] * s});
        vm::Quat hq{h.q[0], h.q[1], h.q[2], h.q[3]};
        if (AS.on) {
            // a due mani il modello delle braccia (rigido con l'arma) e' diviso: il braccio destro resta con la mano
            // vera (passata 0), mano sinistra e resto del braccio sinistro col fucile (1: davanti, 2: a sinistra)
            if (e.pass == 0) hq = vm::Quat{TW.q_real[0], TW.q_real[1], TW.q_real[2], TW.q_real[3]};
            arm_split_planes(d.dev, e.pass);
        }
        vm::Mat4 hand = vm::pose_matrix(hq, vm::Vec3{h.p[0] * upm, h.p[1] * upm, h.p[2] * upm});
        vm::Mat4 bi = rigid_inverse(body_full(g_view));
        vm::Mat4 gvr = gv;
        if (RW.walk_hold && g_have_wpn_W && g_frame_no - g_wpn_W_frame <= 2)   // camminando: posa di riposo (rest_weapon)
            gvr = gv * affine_inverse(g_wpn_W * g_wpn_V) * RW.R;
        vm::Mat4 v = gvr * flip * g * tilt * lh_mirror() * grenade_hand_fix() * calib_weapon_mat() * hand * bi * vm::Mat4::from(e.eye_view);
        d.dev->SetTransform(D3DTS_VIEW, (const D3DMATRIX*)v.m);
        // maniche con l'IK: il modello le ha solo dalla parte che la telecamera vede nella posa del gioco; con le braccia
        // in altre pose si vedeva il bordo aperto come un lembo (save dell'utente col pack 24/12, tests\aa_pack6): si
        // disegnano da tutte e due le parti
        if (d.verts == 216 && g_arms_ik_any == g_frame_no && !g_lh_cull_set) {
            d.dev->GetRenderState(D3DRS_CULLMODE, &g_lh_cull_save);
            d.dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
            g_lh_cull_set = true;
        }
        if (cfg().vr_left_handed && !g_lh_cull_set) {   // a specchio i triangoli girano al contrario
            d.dev->GetRenderState(D3DRS_CULLMODE, &g_lh_cull_save);
            if (g_lh_cull_save != D3DCULL_NONE)
                d.dev->SetRenderState(D3DRS_CULLMODE, g_lh_cull_save == D3DCULL_CW ? D3DCULL_CCW : D3DCULL_CW);
            g_lh_cull_set = true;
        }
    }
}

void after_eyes(const DrawInfo& d) {
    if (ATX.set) { d.dev->SetTexture(0, ATX.saved); ATX.saved->Release(); ATX.saved = nullptr; ATX.set = false; }
    if (g_lh_cull_set) { d.dev->SetRenderState(D3DRS_CULLMODE, g_lh_cull_save); g_lh_cull_set = false; }
    if (AS.set) {
        d.dev->SetRenderState(D3DRS_CLIPPLANEENABLE, AS.en_save);
        for (int i = 0; i < 2; i++) d.dev->SetClipPlane(i, AS.pl_save[i]);
        AS.set = false;
    }
    AS.on = false;
    if (L.st_set) {
        for (int i = 0; i < 7; i++) d.dev->SetRenderState(ST_STATES[i], L.st_save[i]);
        L.st_set = false;
    }
    if (g_kind == Kind::Sprite) d.dev->SetTransform(D3DTS_WORLD, &g_spr.world);
}

bool body_transform(float m[16]) {
    if (!g_have_view) return false;
    // il gioco comanda la vista (scala presa dall'alto, telecamere): l'orizzonte resta dritto, si segue solo la sua
    // imbardata (prima la correzione si spegneva e il mondo restava inclinato come la vista del gioco)
    if (!A.active && A.init && (A.no_follow >= 45 || g_vehicle)) A.body_yaw = axes_of(g_view).yaw;
    // dopo un caricamento il corpo aspetta ~20 fotogrammi la vista confermata, dopo un salto della telecamera che la
    // vista si fermi: intanto l'orizzonte dritto con la sola imbardata del gioco. Prima si vedeva la telecamera del
    // gioco com'era: all'inizio del lancio di t1l1 inclinata di 41 gradi in giu' (utente 18/12/2026: "paracadutisti
    // ruotati nei primissimi istanti", tests\sh_lancioF). Non nell'attesa dopo la morte (telecamera della morte).
    else if (!A.active && !A.init && g_respawn_wait == 0 && C.aim_hand && C.controllers) {
        ViewAxes ax = axes_of(g_view);
        if (fabsf(ax.pitch) > 85) return false;   // imbardata senza senso (telecamera dritta in giu')
        A.body_yaw = ax.yaw;
    }
    else if (!A.active) return false;
    vm::Mat4 b = body_full(g_view);
    memcpy(m, &b.m[0][0], sizeof(float) * 16);
    return true;
}

float depth_scale(const DrawInfo&) { return 1.0f; }

void before_present(IDirect3DDevice9* dev) { opt_draw(dev); }

// prova (PCVR_SPAWN_LOG): posizione del giocatore (entita' 0, +0x14) per capire il secondo "incontrollabile" dopo la morte
bool spawn_probe(float o[4]) {
    HMODULE gm = GetModuleHandleA("gamex86.dll");
    if (!gm) return false;
    const BYTE* gl = (const BYTE*)gm + 0x215718;
    __try {
        const BYTE* ge = *(const BYTE* const*)(gl + 0x90);
        if (!ge || *(const int*)(gl + 0x94) != 0x364) return false;
        const BYTE* pl = *(const BYTE* const*)(ge + 0x308);
        if (!pl) return false;
        for (int k = 0; k < 3; k++) o[k] = ((const float*)(pl + 0x14))[k];
        o[3] = (float)(uintptr_t)pl;
        if (getenv("PCVR_SPAWN_DUMP") && g_frame_no % 60 == 0) {   // float fra 0 e 200 del giocatore (cerca la salute)
            char b[2000]; int k = 0;
            for (int j = 0; j < 0x1000 && k < 1900; j += 4) {
                float v = *(const float*)(pl + j);
                if (v > 0.5f && v <= 200 && v == (float)(int)v) k += sprintf(b + k, " %X=%g", j, v);
            }
            logf("mohaa: (prova) giocatore:%s", b);
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

void on_present(IDirect3DDevice9* dev) {
    if (getenv("PCVR_WPN_DIFF")) wpn_diff_probe();
    if (getenv("PCVR_CAM_LOG") && g_have_view) {   // prova: telecamera del gioco e piattaforma sotto i piedi a ogni fotogramma
        static int n = 0;
        int gn = -1; vm::Vec3 gp{};
        bool on = ground_platform(gn, gp);
        vm::Vec3 c = cam_pos(g_view), o = body_origin_world();
        ViewAxes a = axes_of(g_view);
        const CamEnt* best = nullptr;
        for (auto& e : g_cam_ents) if (!best || e.n > best->n) best = &e;
        static const int every = getenv("PCVR_CAM_LOG_EVERY") ? atoi(getenv("PCVR_CAM_LOG_EVERY")) : 1;   // prova: un fotogramma ogni N
        if (every > 0 && g_frame_no % every == 0 && n++ < 3000)
            logf("mohaa: (cam) telecamera %.2f %.2f %.2f vista %.2f %.2f corpo %.2f %.2f %.2f piattaforma %d %.2f %.2f %.2f disegnata %d %.3f %.3f %.3f", c.x, c.y, c.z,
                 a.yaw, a.pitch, o.x, o.y, o.z, on ? gn : -1, gp.x, gp.y, gp.z, best ? best->n : 0, best ? best->p.x : 0, best ? best->p.y : 0, best ? best->p.z : 0);
    }
    if (getenv("PCVR_TANK_LOG")) tank_probe();
    if (getenv("PCVR_SHINV_LOG")) sh_inv_probe();
    tank_find();
    if (getenv("PCVR_SPAWN_LOG") && g_frame_no % 3 == 0) {
        float o[4];
        bool ok = spawn_probe(o);
        logf("mohaa: (prova) nascita: giocatore %08X %s %.1f %.1f %.1f, cl.viewangles %.1f %.1f, corpo %.1f, attivo %d, vista %d, arma %d",
             ok ? (unsigned)o[3] : 0, ok ? "" : "?", ok ? o[0] : 0, ok ? o[1] : 0, ok ? o[2] : 0, eng::viewangles ? eng::viewangles[0] : 0,
             eng::viewangles ? eng::viewangles[1] : 0, A.body_yaw, (int)A.active, (int)g_have_view, g_weapon_sig);
    }
    // SteamVR chiuso: il gioco esce col suo "quit" (cfg scritto, segnale sm.000 tolto). Prima SteamVR lo chiudeva
    // a forza dopo ~190 fotogrammi e al lancio dopo usciva la finestra "chiusura non corretta / modalita' sicura"
    {
        static bool sent = false;
        if (!sent && st::exit_requested() && eng::Cbuf_AddText) {
            sent = true;
            logf("mohaa: SteamVR chiuso: esco dal gioco col suo comando quit");
            eng::cmd("quit");
        }
    }
    ter_head_update();
    fr_head_update();
    inv_probe();
    inv_names_probe();
    inv_bad_probe();
    veh_health_watch();
    calib_session_tick();
    if (getenv("PCVR_TER_CULL0") && eng::ter_cull) set_cvar_ptr(eng::ter_cull, 0);   // prova: comportamento vecchio
    {
        static int last = -1, nl = 0;
        if (TERH.n > 0 && last <= 0 && nl++ < 5) logf("mohaa: terreno: cono e dettaglio seguono la testa (%d fotogrammi)", TERH.n);
        last = TERH.n;
        ter_count_log();
    }
    if (C.shot_from_hand) {
        int r = shot_hook();
        if (r == 1) logf("mohaa: colpo dalla bocca dell'arma VR agganciato (gamex86.dll, Weapon::Shoot)");
        else if (r < 0) logf("mohaa: colpo dalla mano NON agganciato: codice di gamex86.dll diverso dal previsto");
    }
    if (C.grenade_throw) {
        int r = grenade_hook();
        if (r == 1) logf("mohaa: lancio della granata col braccio agganciato (gamex86.dll, ProjectileAttack)");
        else if (r < 0) logf("mohaa: lancio della granata NON agganciato: codice di gamex86.dll diverso dal previsto");
        grenade_watch();
    }
    if (!C.weapon_bob) {
        // Oscillazione dell'arma camminando (cgamex86: vm_sway_* e vm_offset_vel_*, cvar senza archivio: non vanno nel
        // cfg, verificato). L'arma e' nella mano: l'oscillazione del gioco la muoveva nella mano. Si rimandano a ogni
        // livello (la console del gioco puo' rimetterle).
        static int sent = -1;
        if (A.init && g_body_inits != sent && eng::ok) {
            sent = g_body_inits;
            eng::cmd("set vm_sway_front 0;set vm_sway_side 0;set vm_sway_up 0;set vm_offset_vel_front 0;"
                     "set vm_offset_vel_side 0;set vm_offset_vel_up 0;set vm_offset_upvel 0");
            static bool said = false;
            if (!said) { said = true; logf("mohaa: oscillazione dell'arma camminando tolta (vm_sway_*, vm_offset_vel_* = 0)"); }
        }
    }
    if (!C.auto_reload) {   // una volta messa resta: con "automatic" il gancio fa quello che faceva il gioco
        int r = eng::reload_patch();
        if (r == 1) logf("mohaa: ricarica manuale: Weapon::ShouldReload deviata (gamex86.dll, in memoria)");
        else if (r < 0) logf("mohaa: ricarica manuale NON attiva: codice di gamex86.dll diverso dal previsto");
    }
    if (C.same_speed) {
        int r = eng::same_speed_patch();
        if (r == 1) logf("mohaa: stessa velocita' in tutte le direzioni (gamex86.dll, in memoria)");
        else if (r < 0) logf("mohaa: velocita' NON uguagliata: codice di gamex86.dll diverso dal previsto");
    }
    if (C.no_spread) {
        int r = eng::no_spread_patch();
        if (r == 1) logf("mohaa: dispersione dei colpi del giocatore tolta (gamex86.dll, in memoria)");
        else if (r < 0) logf("mohaa: dispersione NON tolta: codice di gamex86.dll diverso dal previsto");
    }
    LARGE_INTEGER now, fr;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&fr);
    float dt = K.last.QuadPart ? (float)(now.QuadPart - K.last.QuadPart) / fr.QuadPart : 0.0f;
    K.last = now;
    if (dt > 0.1f) dt = 0.1f;
    if (!st::enabled()) read_hands();
    {
        float target = g_crouch_keys ? EYE_SCALE_CROUCH : 1.0f, step = dt * (1 - EYE_SCALE_CROUCH) / 0.3f;
        g_eye_scale = g_eye_scale < target ? (std::min)(target, g_eye_scale + step) : (std::max)(target, g_eye_scale - step);
    }

    bool is3d = st::enabled() ? st::frame_draws3d() >= cfg().vr_min_3d_draws : F.world > 0;
    {
        IDirect3DSurface9* bb = nullptr;
        if (dev && SUCCEEDED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb))) {
            D3DSURFACE_DESC sd;
            bb->GetDesc(&sd);
            M.bb_w = (int)sd.Width; M.bb_h = (int)sd.Height;
            bb->Release();
        }
    }
    if (F.world > 0) {
        // vista piu' frequente fra i draw del mondo (il BSP): ripiego e ricerca nella memoria
        const auto& v = VF.frame_worlds;
        // matrici piu' frequenti (fino a 3, almeno 3 draw ciascuna): la prima e' di solito la vista; ma con un
        // modello grande (camion, carro) puo' vincere la sua matrice
        std::vector<std::pair<size_t, size_t>> top;   // (conteggio, indice)
        for (size_t i = 0; i < v.size() && i < 128; i++) {
            bool dup = false;
            for (auto& t : top) if (same12(&v[i].m[0][0], &v[t.second].m[0][0])) { dup = true; break; }
            if (dup) continue;
            size_t n = 0;
            for (size_t j = 0; j < v.size(); j++) if (same12(&v[i].m[0][0], &v[j].m[0][0])) n++;
            if (n >= 3) top.push_back({n, i});
        }
        std::sort(top.begin(), top.end(), [](auto& a, auto& b) { return a.first > b.first; });
        if (!top.empty()) {
            g_last_mode = v[top[0].second];
            g_have_mode = true;
            static int since = 1000;
            since++;
            if (!VF.addr && VF.cand.empty()) {
                if (VF.scans == 0 && since > 0 && VF.frames_checked == 0 && !VF.known_tried) {
                    VF.known_tried = true;
                    vf_seed_known();
                } else if (since >= 60) {   // nuova ricerca al massimo ogni 60 fotogrammi, senza limite
                    since = 0;
                    std::vector<vm::Mat4> ms;
                    for (size_t k = 0; k < top.size() && k < 3; k++) ms.push_back(v[top[k].second]);
                    vf_scan(ms);
                }
            }
        }
        if (!VF.addr && !VF.cand.empty() && ++VF.frames_checked >= 20) {
            size_t bi = 0;
            for (size_t i = 1; i < VF.cand.size(); i++) if (VF.hits[i] > VF.hits[bi]) bi = i;
            if (VF.hits[bi] * 2 > VF.world_draws) {
                VF.addr = VF.cand[bi];
                logf("mohaa: matrice di vista del renderer a %08X (%u draw del mondo su %u)", (unsigned)VF.addr, VF.hits[bi], VF.world_draws);
            } else {
                static int nlog = 0;
                if (nlog++ < 10)
                    logf("mohaa: matrice di vista non confermata (%u su %u): nuova ricerca", VF.hits[bi], VF.world_draws);
            }
            VF.cand.clear();
        }
    }
    A.frames_2d = is3d ? 0 : A.frames_2d + 1;
    if (A.frames_2d > 30 && A.init) {   // menu, caricamento: al ritorno il corpo riparte dalla vista del gioco
        // sulla .30 della jeep si ricorda il corpo rispetto alla jeep: tornando dalla pausa (senza livello nuovo) si
        // riprende da li' invece di rimettere tutto dritto come la jeep (si perdeva il giro fatto, prova opz2)
        g_pause_keep = mg_mounted() && MG.veh && MG.have_veh_yaw;
        if (g_pause_keep) g_pause_rel = wrap180(A.body_yaw - MG.veh_yaw);
        g_pause_body = A.body_yaw;   // pausa / opzioni VR: al ritorno nello stesso posto il corpo riprende da qui
        g_pause_have_body = true;
        A.init = false;
        A.no_follow = 0;
    }
    // ripartenza dopo la morte: l'altezza del giocatore torna da morto (32) a vivo (94). Il salto della telecamera
    // (sotto) non basta: morendo vicino al punto del salvataggio la telecamera si sposta meno di 64 unita' e la mira
    // restava sospesa fino a 2 s (sessione dell'utente 14-12, nemico dall'armadio)
    {
        static float ph = -1;
        float hh = player_height();
        if (getenv("PCVR_HEIGHT_LOG") && g_frame_no % 120 == 0) logf("mohaa: (prova) altezza del giocatore %.1f", hh);
        if (ph >= 0 && ph <= 40 && hh >= 50) {
            logf("mohaa: giocatore di nuovo in piedi (altezza %.0f -> %.0f, ripartenza dopo la morte): mira di nuovo attiva fra %d fotogrammi", ph, hh, 12);
            A.no_follow = 0;
            A.init = false;
            // la telecamera del client arriva qualche fotogramma dopo: il corpo preso subito restava quello della
            // telecamera della morte e la mira si sospendeva di nuovo appena la vista saltava (tests\morte6)
            g_respawn_wait = 12;
            g_respawn_recenter = true;
        }
        ph = hh;
        // Spearhead: l'altezza resta 94 da morto e la ripartenza non ricarica il salvataggio (stessa entita' del
        // giocatore): si riconosceva solo dal salto della telecamera (spesso non c'e': si muore vicino al punto di
        // ripartenza) o dopo 3 s. Da morto la mira restava a volte attiva e scriveva la vista; alla ripartenza la vista
        // non seguiva piu', mira sospesa e arma fuori dalla mano per 3 s ("ogni tanto alla ripartenza mi metteva l'arma
        // nel posto sbagliato", save con poca vita dell'utente 28/12, tests\sh_pocavita4). Morte: nessuna arma e vista
        // del gioco immobile da mezzo secondo = mira sospesa; l'arma che torna = ripartenza, come qui sopra
        if (is3d && g_have_view) {
            static float sy = 0, sp = 0;
            static int still = 0;
            ViewAxes va = axes_of(g_view);
            still = (fabsf(wrap180(va.yaw - sy)) < 0.001f && fabsf(va.pitch - sp) < 0.001f) ? still + 1 : 0;
            sy = va.yaw; sp = va.pitch;
            bool& dead = g_sh_dead;
            if (!dead && g_noweapon >= 30 && still >= 30 && eng::is_spearhead()) {
                dead = true;
                logf("mohaa: nessuna arma e vista del gioco ferma (morto?): mira sospesa fino a quando torna l'arma");
            }
            if (dead && g_noweapon == 0) {
                dead = false;
                logf("mohaa: arma di nuovo disegnata (ripartenza dopo la morte): mira di nuovo attiva fra %d fotogrammi", 12);
                A.no_follow = 0;
                A.init = false;
                g_respawn_wait = 12;
                g_respawn_recenter = true;
            }
            if (dead) A.no_follow = (std::max)(A.no_follow, 45);
        }
        if (g_respawn_wait > 0 && is3d) g_respawn_wait--;
    }
    {
        static bool said = false;
        if (A.no_follow >= 45 && !said)
            logf("mohaa: la vista del gioco non segue la mira (scala, telecamera del gioco): mira sospesa, il corpo segue il gioco");
        said = A.no_follow >= 45;
    }
    if (A.no_follow >= 45 && is3d) {
        // si riprova ogni 2 secondi; subito se la telecamera salta altrove: dopo la morte il gioco riparte dal
        // salvataggio senza schermata di caricamento e per fino a 2 s mano e vista restavano ferme ("dopo una morte
        // per circa un secondo il player e' incontrollabile e la mano fuori posto", tests\morte2: 1,4 s)
        static int retry = 0;
        static vm::Vec3 prev_cam{};
        static int prev_frame = -10;
        vm::Vec3 c = cam_pos(g_view);
        bool jump = g_have_view && prev_frame == g_frame_no - 1 && v3len(v3sub(c, prev_cam)) > 64;
        prev_frame = g_have_view ? g_frame_no : -10;
        prev_cam = c;
        if (jump) logf("mohaa: telecamera spostata di colpo (ripartenza dopo la morte?): mira di nuovo attiva quando la vista del gioco si ferma");
        if (jump) { g_cam_settle = 90; g_cam_stable = 0; g_cam_settle_yaw = axes_of(g_view).yaw; g_respawn_recenter = true; }
        if (g_sh_dead) retry = 0;   // da morto non si riprova (il corpo preso dalla telecamera della morte)
        else if (++retry > 180 || jump) { retry = 0; A.no_follow = 0; A.init = false; }
    }
    if (g_cam_settle > 0 && is3d && g_have_view) {
        ViewAxes ax = axes_of(g_view);
        if (fabsf(ax.pitch) < 75 && fabsf(wrap180(ax.yaw - g_cam_settle_yaw)) < 1.5f) g_cam_stable++;
        else g_cam_stable = 0;
        g_cam_settle_yaw = ax.yaw;
        if (--g_cam_settle == 0 || g_cam_stable >= 10) {
            logf("mohaa: vista del gioco %s dopo il salto della telecamera (imbardata %.1f, beccheggio %.1f)",
                 g_cam_stable >= 10 ? "ferma" : "ancora in movimento dopo 90 fotogrammi", ax.yaw, ax.pitch);
            g_cam_settle = 0;
        }
    }

    if (g_fr_head) set_nocull(0);   // scarto dalla testa: r_nocull 0 (anche gli oggetti si scartano con i piani nuovi)
    else if (C.nocull) set_nocull();

    if (is3d && VF.addr && !VF.frame_worlds.empty()) {
        vm::Mat4 m;
        vf_read(m);
        int n = 0, nm = 0;
        for (const auto& w : VF.frame_worlds) {
            if (same12(&m.m[0][0], &w.m[0][0])) n++;
            if (same12(&g_last_mode.m[0][0], &w.m[0][0])) nm++;
        }
        g_vf_n = n; g_mode_n = nm;
        g_vf_match = n >= 3;
        // la vista per la mira e il corpo: quella che i draw del mondo hanno usato davvero
        {
            int vc = view_is_camera(m);
            if (vc == 0) g_vf_match = false;        // matrice di un pezzo di mappa, non la vista
            else if (vc == 1) g_vf_match = true;    // e' la telecamera vera anche con pochi draw del mondo
        }
        if (g_vf_match && g_have_view && !same12(&g_view.m[0][0], &m.m[0][0])) {
            static int said = 0;
            if (said++ < 10) {
                vm::Vec3 a = cam_pos(g_view), b = cam_pos(m);
                logf("mohaa: vista del fotogramma corretta a fine fotogramma (%d draw del mondo): era %.1f %.1f %.1f imbardata %.1f, "
                     "ora %.1f %.1f %.1f imbardata %.1f (%s)", n, a.x, a.y, a.z, axes_of(g_view).yaw, b.x, b.y, b.z, axes_of(m).yaw,
                     g_view_vf ? "dalla memoria al primo draw" : "piu' frequente");
            }
            g_view = m;
            g_view_vf = true;
        }
        if (g_vf_match != g_vf_trusted) {
            static int said = 0;
            if (said++ < 20) logf("mohaa: vista in memoria %s ai draw del mondo", g_vf_match ? "di nuovo uguale" : "diversa (valore vecchio): uso la matrice piu' frequente");
        }
        g_vf_trusted = g_vf_match;
    }
    // corpo: si orienta con la vista del gioco di QUESTO fotogramma letta dalla memoria del renderer (all'inizio di un
    // livello o dopo un caricamento la memoria ha ancora la vista vecchia, e la matrice piu' frequente fra i draw puo'
    // essere un modello: salvataggio davanti alla scala del training, 105.6 gradi contro -29.4). Ripiego dopo 2 s.
    {
        static int wait = 0;
        bool want = C.aim_hand && C.controllers && eng::ok && is3d && g_have_mode && !A.init && A.no_follow < 45 && g_respawn_wait == 0 &&
                    g_cam_settle == 0;
        if (!want) wait = 0;
        else if ((VF.addr && g_have_mode) || ++wait > 180) {
            // vista in memoria se corrisponde ai draw del mondo, altrimenti la matrice piu' frequente; prima che la
            // vista in memoria sia confermata si aspetta (la piu' frequente puo' essere un modello: scala del training)
            vm::Mat4 v = g_last_mode;
            if (g_vf_match) vf_read(v);
            A.body_yaw = axes_of(v).yaw;
            A.init = true;
            H.have_off = false;
            // livello nuovo o salvataggio caricato (la telecamera e' altrove rispetto all'ultimo fotogramma 3D, o primo
            // livello): ricentro, cosi' la direzione di partenza del gioco e' davanti a dove guardi. Dal menu di pausa no.
            vm::Vec3 c = cam_pos(v);
            bool moved = !g_have_last_cam || v3len(v3sub(c, g_last_cam)) > 64 || g_respawn_recenter;   // ripartenza: come un caricamento
            // discesa dall'arma a terra: la telecamera da saliti era sull'arma, lontana; non e' un posto nuovo (il ricentro
            // spostava la testa e l'imbardata di prima non veniva ripresa: tests\sh_baz10)
            if (g_init_stay) { moved = false; g_init_stay = false; }
            g_respawn_recenter = false;
            if (moved && C.recenter_on_load) { st::recenter(g_recenter_keep_h); g_recenter_again = 90; }
            g_recenter_keep_h = false;
            g_body_inits++;
            if (mg_mounted() && MG.veh && !moved && g_pause_keep) {   // ritorno dalla pausa sulla jeep
                A.body_yaw = wrap180(MG.veh_yaw + g_pause_rel);
                logf("mohaa: mitragliatrice del mezzo: dopo la pausa corpo di nuovo a %.1f gradi dalla jeep", g_pause_rel);
            } else if (mg_mounted() && MG.veh) g_veh_reset = true;   // livello ricaricato da saliti sulla jeep
            // nel carro ogni inizializzazione del corpo che non sia il ritorno dalla pausa nello stesso posto (caricamento,
            // ripartenza dopo la morte anche se non riconosciuta come tale, fine della telecamera della morte) rimette
            // dritti come la torretta e ricentra. Prima solo con "moved": dopo la morte nel carro il corpo prendeva la
            // vista del primo fotogramma (spesso lo scafo, girato di 180 rispetto alla torretta: utente 15/12)
            else if (tank_on() && (moved || !g_pause_have_body)) tank_reset();
            else if (!moved && g_pause_have_body) {
                // ritorno dalla pausa (anche dalle opzioni VR) senza cambio di posto: il corpo come prima. Dalla vista
                // del gioco, che segue l'arma, ci si ritrovava girati verso dove puntava la mano (prova dell'utente)
                logf("mohaa: ritorno dalla pausa: corpo di nuovo a %.1f gradi (la vista del gioco diceva %.1f)", g_pause_body, A.body_yaw);
                A.body_yaw = g_pause_body;
            }
            g_pause_have_body = false;
            g_pause_keep = false;
            logf("mohaa: corpo inizializzato (imbardata %.1f gradi%s)%s", A.body_yaw, wait > 180 ? ", vista non trovata: ripiego" : "",
                 moved && C.recenter_on_load ? ", ricentro (livello caricato)" : "");
            // calibrazione (Calibra armi.bat, mappa dell'addestramento con devmap): tutte le armi
            if (C.calib) g_calib_loaded = GetTickCount64();
            if (C.calib) { vm::Vec3 c = cam_pos(g_view); logf("mohaa: calibrazione: telecamera del gioco in %.1f %.1f %.1f, imbardata %.1f", c.x, c.y, c.z, axes_of(g_view).yaw); }
            wait = 0;
        }
    }
    // Niente secondo ricentro 1 s dopo un caricamento o una ripartenza (c'era dal 15/12 per una posa del visore forse
    // vecchia al primo fotogramma, mai provata): nelle partite dell'utente girava il mondo di 22-38 gradi un secondo
    // dopo essere rinati, "crea molta confusione ed e' fatale" (16/12). Resta solo il ricentro al primo fotogramma.
    // Diagnosi: imbardata vera della testa ogni 15 fotogrammi per 1,5 s dopo quel ricentro (se la posa del primo
    // fotogramma fosse vecchia, qui la testa risulterebbe girata subito di molto anche stando fermi).
    if (g_recenter_again > 0 && is3d && A.init) {
        float hq[4], hp[3];
        if ((g_recenter_again-- % 15) == 0 && st::head_pose(hq, hp)) {
            vm::Vec3 f = vm::qrot(vm::Quat{hq[0], hq[1], hq[2], hq[3]}, {0, 0, -1});
            logf("mohaa: dopo il ricentro: testa a %.1f gradi dall'avanti, %.0f cm di lato", atan2f(-f.x, -f.z) * DEG, hp[0] * 100);
        }
    }
    // solo con il corpo inizializzato: al cambio di livello (m1l2a -> m1l2b) un fotogramma 3D isolato durante il
    // caricamento aggiornava l'ultima telecamera alla posizione nuova, e all'inizializzazione del corpo il livello
    // risultava "non cambiato": niente ricentro, la mano puntava 130 gradi di lato rispetto alla partenza del gioco
    // (sessione dell'utente 11/12, tests\copia_save_m1l2b_20261211_2142)
    // e solo con il fotogramma prima 3D anch'esso (quel fotogramma isolato arriva 6 fotogrammi dopo l'inizio della
    // schermata di caricamento, col corpo ancora inizializzato: tests\lev4)
    {
        static bool prev3d = false;
        if (is3d && prev3d && g_have_view && A.init) { g_last_cam = cam_pos(g_view); g_have_last_cam = true; }
        g_have_prev_view = is3d && g_have_view && g_view_vf;   // vista confermata (memoria = draw del mondo)
        if (g_have_prev_view) g_prev_view = g_view;
        prev3d = is3d;
    }
    if (is3d) g_noweapon = F.weapon == 0 ? g_noweapon + 1 : 0;
    if (is3d && OP.open) {   // il gioco e' ripartito (aperto in gioco: si aspetta il menu di pausa)
        if (OP.wait > 0) OP.wait--;
        else { OP.ingame = false; opt_close(); }
    }
    if (is3d) {
        mg_update();
        mg_write_aim();
        update_aim();
        update_controls(dt);
        write_move();
        wheel_preload(dev);
    } else {
        // menu / caricamenti: si lasciano i comandi tenuti
        for (int i = 0; i < N_IN; i++) {
            if (K.prev[i]) {
                const Action& a = K.layer_at_press[i] && g_act_alt[i].kind != Action::None ? g_act_alt[i] : g_act[i];
                if (a.kind == Action::Hold) hold_cmd(a.cmd, i, false);
                if (a.kind == Action::Key) eng::key(a.key, false);
                K.prev[i] = false;
            }
        }
        if (st::enabled()) menu_update();
    }

    static unsigned n = 0;
    if (C.log_input && (++n % 450) == 0)
        logf("mohaa: comandi dati al gioco: %u; movimento %.2f %.2f", K.cmds, K.fwd, K.side);
    static bool logged = false;
    if (!logged && F.world > 0) {
        logged = true;
        logf("mohaa: primo fotogramma 3D: %d cielo, %d mondo, %d arma, %d mirino, %d 2D", F.sky, F.world, F.weapon, F.cross, F.hud);
    }
}

void on_clear(DWORD flags) {
    if (!(flags & D3DCLEAR_ZBUFFER) || F.world + F.portal == 0) return;
    static int said = 0;
    if (!g_portal_prev && !F_last.portal && said++ < 6)
        logf("mohaa: cielo a portale: profondita' pulita dopo %d draw 3D del fotogramma: quei draw come il cielo (solo rotazione della testa)",
             F.world + F.portal);
    g_portal_prev = true;
    g_portal_now = false;
}

float vignette() { return (std::max)(C.vignette_move * K.moving, C.vignette_turn * K.turning); }

// Prove automatiche: righe "GAME ..." dello script
//   GAME hand l|r campo=valore ...   controller finti (stick_x stick_y trigger squeeze primary secondary stick_click menu
//                                    yaw pitch roll x y z [gradi, metri]); "GAME hand l off" toglie il controller finto
//                                    dx dy dz: spostamento relativo; mg=1: nel cubo della mitragliatrice;
//                                    ry rp: rotazione attorno al perno della mitragliatrice (gradi)
//   GAME cmd <testo>                 comando della console del gioco
//   GAME log                         vista del gioco, corpo, mira e posizione nel log
int mg_read_floats(int off, float* out, int n) {
    if (!MG.obj) return 0;
    int k = 0;
    __try { for (; k < n; k++) out[k] = *(const float*)((const BYTE*)MG.obj + off + k * 4); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return k;
}
int mg_scan_pairs(int* offs, float (*va)[2], int max) {
    int n = 0;
    if (!MG.obj || !MG.mounted) return 0;   // prima della salita la mira e' 0 0: centinaia di coppie (mgy5: gioco bloccato)
    __try {
        const BYTE* e = (const BYTE*)MG.obj;
        for (int o = 0; o < 0x900 && n < max; o += 4) {
            float a0 = *(const float*)(e + o), a1 = *(const float*)(e + o + 4);
            // valori enormi: wrap180 sottrae 360 in un ciclo e con 1e30 non finisce (mgy5: gioco bloccato)
            if (!std::isfinite(a0) || !std::isfinite(a1) || fabsf(a0) > 720 || fabsf(a1) > 720) continue;
            if (fabsf(a0) < 0.01f && fabsf(a1) < 0.01f) continue;
            float cp = eng::viewangles ? eng::viewangles[0] : 999, cy = eng::viewangles ? eng::viewangles[1] : 999;
            bool pm = fabsf(wrap180(a0 - MG.pitch)) < 3 || fabsf(wrap180(a0 - MG.tgt_pitch)) < 3 || fabsf(wrap180(a0 - cp)) < 3;
            bool ym = fabsf(wrap180(a1 - MG.yaw)) < 3 || fabsf(wrap180(a1 - MG.tgt_yaw)) < 3 || fabsf(wrap180(a1 - cy)) < 3;
            if (pm && ym) { offs[n] = o; va[n][0] = a0; va[n][1] = a1; n++; }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return n;
}

void script_command(const char* cmdline) {
    char w[32] = {};
    int pos = 0;
    if (sscanf(cmdline, "%31s %n", w, &pos) < 1) return;
    std::string rest = cmdline + pos;
    if (_stricmp(w, "hand") == 0) {
        char side[8] = {};
        int p2 = 0;
        sscanf(rest.c_str(), "%7s %n", side, &p2);
        int i = (side[0] == 'l' || side[0] == 'L') ? 0 : 1;
        static st::HandInfo th[2];
        static float ty[2] = {0, 0}, tp[2] = {0, 0}, tr[2] = {0, 0};
        static float tpos[2][3] = {{-0.2f, -0.35f, 0.35f}, {0.2f, -0.3f, 0.4f}};
        st::HandInfo& h = th[i];
        if (strstr(rest.c_str() + p2, "off")) { st::test_hand(i, nullptr); logf("mohaa: (prova) controller %d tolto", i); return; }
        h.tracked = true;
        const char* s = rest.c_str() + p2;
        char kv[64];
        int used = 0;
        while (sscanf(s, "%63s%n", kv, &used) == 1) {
            s += used;
            char* eq = strchr(kv, '=');
            if (!eq) continue;
            *eq = 0;
            float v = (float)atof(eq + 1);
            std::string k = kv;
            if (k == "stick_x") h.stick_x = v; else if (k == "stick_y") h.stick_y = v;
            else if (k == "trigger") h.trigger = v; else if (k == "squeeze") h.squeeze = v;
            else if (k == "primary") h.primary = v != 0; else if (k == "secondary") h.secondary = v != 0;
            else if (k == "stick_click") h.stick_click = v != 0; else if (k == "menu") h.menu = v != 0;
            else if (k == "yaw") ty[i] = v * RAD; else if (k == "pitch") tp[i] = v * RAD;
            else if (k == "roll") tr[i] = v * RAD;
            else if (k == "x") tpos[i][0] = v; else if (k == "y") tpos[i][1] = v; else if (k == "z") tpos[i][2] = v;
            else if (k == "dx") tpos[i][0] += v; else if (k == "dy") tpos[i][1] += v; else if (k == "dz") tpos[i][2] += v;
            else if ((k == "ry" || k == "rp") && MG.obj && g_hand_ok[i]) {
                // mano ruotata attorno al perno: ry in orizzontale (+ = a destra), rp in verticale (+ = mani in su)
                vm::Vec3 pv = MG.mounted && MG.anchor_live ? MG.piv_anchor : world_to_body(MG.piv);
                const float* hp = g_hand[i].p;
                vm::Vec3 d{hp[0] - pv.x, hp[1] - pv.y, hp[2] - pv.z};
                float a = v * RAD;
                if (k == "ry") {
                    float c = cosf(a), sn = sinf(a);
                    d = vm::Vec3{d.x * c - d.z * sn, d.y, d.x * sn + d.z * c};
                } else {
                    // attorno all'asse orizzontale dell'arma (quello del beccheggio), come la si alza e abbassa davvero:
                    // attorno a un asse dalla direzione delle mani la rotazione aveva un rollio che l'arma non puo' fare
                    // (10 cm di scarto in tests\mgy8)
                    float yw = (MG.have_tgt ? MG.tgt_yaw : MG.yaw) * RAD;
                    vm::Vec3 k = world_dir_to_body(vm::Vec3{sinf(yw), -cosf(yw), 0});
                    k = v3scale(k, 1.0f / (std::max)(1e-6f, v3len(k)));
                    float c = cosf(-a), sn = sinf(-a);
                    vm::Vec3 kx = v3cross(k, d);
                    float kd = dot(k, d);
                    d = vm::Vec3{d.x * c + kx.x * sn + k.x * kd * (1 - c), d.y * c + kx.y * sn + k.y * kd * (1 - c),
                                 d.z * c + kx.z * sn + k.z * kd * (1 - c)};
                }
                for (int c = 0; c < 3; c++) tpos[i][c] = (&pv.x)[c] + (&d.x)[c] + (tpos[i][c] - hp[c]);
            }
            else if (k == "mg" && MG.obj && g_hand_ok[i]) {
                // mano nel suo cubo della mitragliatrice (coordinate della prova = corpo + spostamenti del riferimento,
                // ricavati dalla mano finta dell'ultimo fotogramma)
                const float* hp = g_hand[i].p;
                for (int c = 0; c < 3; c++) tpos[i][c] = (&MG.zone[i].x)[c] + (tpos[i][c] - hp[c]);
            }
        }
        vm::Quat q = vm::qmul(vm::qmul(vm::quat_axis(0, 1, 0, ty[i]), vm::quat_axis(1, 0, 0, -tp[i])), vm::quat_axis(0, 0, 1, -tr[i]));
        h.q[0] = q.x; h.q[1] = q.y; h.q[2] = q.z; h.q[3] = q.w;
        h.p[0] = tpos[i][0]; h.p[1] = tpos[i][1]; h.p[2] = tpos[i][2];
        st::test_hand(i, &h);
        logf("mohaa: (prova) controller %s: direzione %.1f %.1f gradi, posizione %.2f %.2f %.2f, levetta %.2f %.2f, grilletto %.2f, impugnatura %.2f, tasti %d%d%d%d",
             i ? "destro" : "sinistro", ty[i] * DEG, tp[i] * DEG, h.p[0], h.p[1], h.p[2], h.stick_x, h.stick_y, h.trigger,
             h.squeeze, h.primary, h.secondary, h.stick_click, h.menu);
    } else if (_stricmp(w, "mgdump") == 0) {   // GAME mgdump: coppie di float nell'oggetto della mitragliatrice vicine agli angoli
        int offs[12]; float va[12][2];
        int n = mg_scan_pairs(offs, va, 12);
        std::string l;
        for (int k = 0; k < n; k++) { char t[64]; sprintf(t, " +%03X: %.2f %.2f;", offs[k], va[k][0], va[k][1]); l += t; }
        logf("mohaa: (prova) mitragliatrice arma %.2f %.2f mira %.2f %.2f cl %.2f %.2f, coppie:%s", MG.pitch, MG.yaw, MG.tgt_pitch,
             MG.tgt_yaw, eng::viewangles ? eng::viewangles[0] : 0.f, eng::viewangles ? eng::viewangles[1] : 0.f, l.c_str());
    } else if (_stricmp(w, "mgfloats") == 0) {   // GAME mgfloats: float dell'oggetto della mitragliatrice da 0x600 a 0x760
        float f[88];
        int n = mg_read_floats(0x600, f, 88);
        std::string l;
        for (int k = 0; k < n; k++) {
            if (!std::isfinite(f[k]) || fabsf(f[k]) > 1e6f || (f[k] != 0 && fabsf(f[k]) < 1e-4f)) continue;
            char t[40]; sprintf(t, " %03X=%g", 0x600 + k * 4, f[k]); l += t;
        }
        logf("mohaa: (prova) mitragliatrice float:%s", l.c_str());
    } else if (_stricmp(w, "step") == 0) {   // GAME step <gradi>: gira cl.viewangles e scrive la vista per 15 fotogrammi
        float deg = (float)atof(rest.c_str());
        if (eng::viewangles && g_have_mode) {
            H.step_base = axes_of(g_last_mode).yaw;
            eng::viewangles[1] += deg;
            H.step_frames = 15;
            logf("mohaa: (prova) passo di %.1f gradi su cl.viewangles (vista %.2f)", deg, H.step_base);
        }
    } else if (_stricmp(w, "mouse") == 0) {   // GAME mouse dx dy: evento del mouse del motore
        int dx = 0, dy = 0;
        sscanf(rest.c_str(), "%d %d", &dx, &dy);
        if (eng::Sys_QueEvent) eng::Sys_QueEvent(0, eng::SE_MOUSE, dx, dy, 0, nullptr);
        logf("mohaa: (prova) mouse %d %d", dx, dy);
    } else if (_stricmp(w, "key") == 0) {     // GAME key <numero tasto del motore> 1|0 (181 = MOUSE1, 13 = invio, 27 = esc)
        int k = 0, dn = 1;
        sscanf(rest.c_str(), "%d %d", &k, &dn);
        if (eng::Sys_QueEvent) eng::Sys_QueEvent(0, eng::SE_KEY, k, dn, 0, nullptr);
        logf("mohaa: (prova) tasto %d %d", k, dn);
    } else if (_stricmp(w, "findpair") == 0) {   // GAME findpair a b: coppie di int o float consecutivi nella memoria dell'exe
        float a = 0, b = 0;
        sscanf(rest.c_str(), "%f %f", &a, &b);
        uintptr_t out[64];
        int n = find_pairs(a, b, out, 64);
        std::string l;
        for (int i = 0; i < n; i++) { char t[24]; sprintf(t, " %08X%s", (unsigned)(out[i] & ~1u), (out[i] & 1) ? "f" : "i"); l += t; }
        logf("mohaa: (prova) coppia %.0f %.0f trovata in %d posti:%s", a, b, n, l.c_str());
    } else if (_stricmp(w, "snap") == 0) {   // GAME snap: copia della memoria dei dati dell'exe (per GAME diff)
        static_snap(true, 0, 0);
    } else if (_stricmp(w, "diff") == 0) {   // GAME diff dx dy: posti cambiati di dx (e il successivo di dy) da GAME snap
        float dx = 0, dy = 0;
        sscanf(rest.c_str(), "%f %f", &dx, &dy);
        static_snap(false, dx, dy);
    } else if (_stricmp(w, "peek") == 0) {   // GAME peek <indirizzo esadecimale>: due int e due float
        unsigned a = 0;
        sscanf(rest.c_str(), "%x", &a);
        logf("mohaa: (prova) %08X: int %d %d  float %.2f %.2f", a, ((int*)a)[0], ((int*)a)[1], ((float*)a)[0], ((float*)a)[1]);
    } else if (_stricmp(w, "cvar") == 0) {   // GAME cvar <puntatore al cvar_t, esadecimale> <valore>: scrive value e integer
        unsigned a = 0;
        float v = 0;
        sscanf(rest.c_str(), "%x %f", &a, &v);
        set_cvar_ptr((CVar**)(uintptr_t)a, v);
        logf("mohaa: (prova) cvar %08X = %g", a, v);
    } else if (_stricmp(w, "cmd") == 0) {
        eng::cmd(rest.c_str());
        logf("mohaa: (prova) comando '%s'", rest.c_str());
    } else if (_stricmp(w, "turret") == 0) {   // GAME turret: oggetti TurretGun (tabella virtuale) e i loro campi
        HMODULE gm = GetModuleHandleA("gamex86.dll");
        const bool shg = eng::is_spearhead();
        const size_t TSZ = shg ? 0x85C : 0x71c;
        uintptr_t vt = gm ? (uintptr_t)gm + (shg ? 0x1D8B48 : 0x1A93C8) : 0;
        MEMORY_BASIC_INFORMATION mbi;
        int n = 0;
        for (uintptr_t a = 0x10000; vt && a < 0x7FFF0000 && VirtualQuery((void*)a, &mbi, sizeof mbi); a = (uintptr_t)mbi.BaseAddress + mbi.RegionSize) {
            if (mbi.State != MEM_COMMIT || mbi.Type != MEM_PRIVATE || !(mbi.Protect & PAGE_READWRITE) || (mbi.Protect & PAGE_GUARD)) continue;
            const BYTE* b = (const BYTE*)mbi.BaseAddress;
            for (size_t i = 0; i + TSZ <= mbi.RegionSize; i += 4) {
                if (*(const uintptr_t*)(b + i) != vt) continue;
                const BYTE* o = b + i;
                if (*(const int*)(o + 0x44) <= 0 || *(const int*)(o + 0x44) > 1024) continue;
                logf("mohaa: (prova) TurretGun %p a %.0f %.0f %.0f, usabile dal giocatore +671 %d +672 %d", o,
                     *(const float*)(o + 0x14), *(const float*)(o + 0x18), *(const float*)(o + 0x1C), o[TG(0x671)], o[TG(0x672)]);
                if (getenv("PCVR_TURRET_SHORT")) { n++; continue; }
                {
                    const BYTE* gl = (const BYTE*)gm + (shg ? 0x250370 : 0x215718);
                    logf("mohaa: (prova)   globals +8C..+A4: %X %X %X %X %X %X %X", *(const uint32_t*)(gl + 0x8c),
                         *(const uint32_t*)(gl + 0x90), *(const uint32_t*)(gl + 0x94), *(const uint32_t*)(gl + 0x98),
                         *(const uint32_t*)(gl + 0x9c), *(const uint32_t*)(gl + 0xa0), *(const uint32_t*)(gl + 0xa4));
                    // (in Spearhead +0x4C non e' l'edict: leggendolo il gioco si chiudeva, tests\sh_mg2)
                    const BYTE* ed = shg ? nullptr : *(const BYTE* const*)(o + 0x4c);
                    for (int j = 0; ed && j < 0x364; j += 4)
                        if (*(const uintptr_t*)(ed + j) == (uintptr_t)o) logf("mohaa: (prova)   edict %p: entity a +%X", ed, j);
                }
                for (int r = 0; r < (int)TSZ; r += 32) {
                    char l[400]; int k = 0;
                    for (int j = 0; j < 32; j += 4) {
                        uint32_t u = *(const uint32_t*)(o + r + j);
                        float f = *(const float*)(o + r + j);
                        if (fabsf(f) > 1e-4f && fabsf(f) < 1e6f) k += sprintf(l + k, " %g", f);
                        else k += sprintf(l + k, " %X", u);
                    }
                    logf("mohaa: (prova)   +%03X:%s", r, l);
                }
                n++;
            }
        }
        logf("mohaa: (prova) %d TurretGun; giocatore %p", n, g_player_obj);
    } else if (_stricmp(w, "findplayer") == 0) {
        if (g_have_mode) {
            ViewAxes a = axes_of(g_last_mode);
            logf("mohaa: (prova) cerco Player con occhi %.2f %.2f: %d trovati", a.pitch, a.yaw, find_player(a.pitch, a.yaw));
        }
    } else if (_stricmp(w, "log") == 0) {
        if (g_have_mode) {
            vm::Mat4 vv = g_last_mode;
            if (VF.addr) vf_read(vv);   // vista del renderer (la piu' frequente fra i draw a volte non e' la vista)
            const vm::Mat4& v = vv;
            ViewAxes a = axes_of(v);
            // posizione della telecamera nel mondo: -t * R^T
            float p[3] = {0, 0, 0};
            for (int k = 0; k < 3; k++) for (int j = 0; j < 3; j++) p[k] -= v.m[3][j] * v.m[k][j];
            logf("mohaa: (prova) vista del gioco: imbardata %.2f, beccheggio %.2f gradi, posizione %.1f %.1f %.1f",
                 a.yaw, a.pitch, p[0], p[1], p[2]);
        }
        if (eng::viewangles)
            logf("mohaa: (prova) cl.viewangles %.2f %.2f %.2f", eng::viewangles[0], eng::viewangles[1], eng::viewangles[2]);
        if (VF.addr) {
            vm::Mat4 m;
            vf_read(m);
            ViewAxes a = axes_of(m);
            logf("mohaa: (prova) vista dalla memoria: imbardata %.2f, beccheggio %.2f; mira %s, non segue da %d fotogrammi",
                 a.yaw, a.pitch, A.active ? "attiva" : "spenta", A.no_follow);
        }
        {
            float hq[4], hp[3];
            if (A.active && st::head_pose(hq, hp)) {
                vm::Vec3 e = body_to_world(hp, true);
                logf("mohaa: (prova) testa nel mondo %.1f %.1f %.1f", e.x, e.y, e.z);
                if (tank_on()) tank_pos_log();
            }
        }
        if (A.active)
            logf("mohaa: (prova) corpo %.2f gradi; mira voluta %.2f %.2f gradi%s; scarto vista-cl %.2f %.2f",
                 A.body_yaw, A.tgt_yaw, A.tgt_pitch, A.have_tgt ? "" : " (nessuna)", H.off_yaw, H.off_pitch);
        if (C.crosshair == "laser") {
            // scarto fra il centro della vista del gioco (da dove parte il colpo) e il punto del laser
            float off = -1;
            if (g_have_view && A.active && g_hand_ok[1]) {
                float upm = cfg().vr_units_per_meter, D = aim_distance();
                vm::Vec3 bo, d;
                barrel_ray(bo, d, nullptr);
                vm::Mat4 bf = body_full(g_view);
                vm::Vec3 c{bf.m[3][0] / upm, bf.m[3][1] / upm, bf.m[3][2] / upm};
                vm::Vec3 p{bo.x + d.x * D - c.x, bo.y + d.y * D - c.y, bo.z + d.z * D - c.z};
                vm::Vec3 f{bf.m[2][0], bf.m[2][1], bf.m[2][2]};
                float cs = dot(p, f) / (v3len(p) * v3len(f));
                off = acosf((std::min)(1.0f, cs)) * DEG;
            }
            logf("mohaa: (prova) laser %s: %s%.2f m dalla mano; vista del gioco a %.2f gradi dal punto", laser_on() ? "acceso" : "spento",
                 !L.have_hit ? "non misurato, mira a " : L.hit_m > 0 ? "colpisce a " : "niente fino a 150 m, mira a ",
                 aim_distance(), off);
        }
        logf("mohaa: (prova) ultimo fotogramma: %d cielo, %d mondo (%d billboard), %d arma, %d mirino, %d 2D", F_last.sky,
             F_last.world, F_last.sprites, F_last.weapon, F_last.cross, F_last.hud);
    }
}

// ------------------------------------------------------------------------------------------------------------
// Mirino del fucile da cecchino (come lo Springfield di psxvr): ogni fotogramma il nucleo ridisegna il mondo anche da
// una telecamera nell'obiettivo del cannocchiale che guarda il punto del laser (centro del reticolo = dove va il
// colpo), in una texture; la texture va sul vetro dell'oculare come disco con il bordo scurito, reticolo dell'M84
// (palo dal basso fino al centro e linea orizzontale sottile). Campo = grandezza apparente del vetro vista
// dall'occhio diviso l'ingrandimento: dentro l'oculare il mondo appare scope_zoom volte piu' grande.
// Solo con un occhio vicino all'oculare (scope_eye_cm): altrimenti niente vista in piu' (costa un terzo dei draw).
struct Scope {
    bool ok = false;           // cannocchiale in mano in questo fotogramma
    vm::Vec3 eyep, obj;        // oculare e obiettivo disegnati (spazio del corpo, metri)
    vm::Vec3 cam;              // obiettivo dell'arma a riposo: da qui la telecamera del mirino
    vm::Vec3 ax, up;           // asse (verso l'obiettivo) e "su" del cannocchiale
    float r = 0.02f;           // raggio del vetro (metri)
    vm::Vec3 f, rt, u;         // telecamera: avanti, destra, su
    float tan_half = 0;        // 0 = immagine non disegnata in questo fotogramma
    vm::Vec3 eye_pos[2];       // occhi (spazio del corpo, unita'), dal fotogramma prima
    bool have_eyes = false;
    int near_eye = 1;          // occhio che guarda nel mirino
    bool scoped = false;       // occhio vicino all'oculare (entro scope_eye_cm)
    bool lens = false;         // lente davanti all'occhio scelto (scope_view 1/2), come la maschera antigas
    vm::Vec3 eye_r[2], eye_u[2];   // destra e su degli occhi (dalle viste: spazio delle telecamere)
    int frame = -1;
    bool logged = false;
} SC;


void scope_update() {
    if (SC.frame == g_frame_no) return;
    SC.frame = g_frame_no;
    SC.ok = false;
    SC.tan_half = 0;
    SC.scoped = false;
    g_scope_close = false;
    bool lens_was = SC.lens;
    SC.lens = false;
    const Grip* g = g_cur_grip;
    if (!C.scope || !g || g->sc[4] <= 0 || !A.active || !g_hand_ok[1] || !g_have_wpn_W || g_frame_no - g_wpn_W_frame > 2) return;
    float upm = cfg().vr_units_per_meter;
    const st::HandInfo& h = g_hand[1];
    vm::Quat q{h.q[0], h.q[1], h.q[2], h.q[3]};
    vm::Mat4 M = (g_wpn_W * g_wpn_V) * weapon_to_hand();   // arma come e' disegnata (non a riposo): il disco sta sull'oculare
    auto P = [&](float x, float y, float z) {
        vm::Vec3 a{x * M.m[0][0] + y * M.m[1][0] + z * M.m[2][0] + M.m[3][0], x * M.m[0][1] + y * M.m[1][1] + z * M.m[2][1] + M.m[3][1],
                   x * M.m[0][2] + y * M.m[1][2] + z * M.m[2][2] + M.m[3][2]};
        vm::Vec3 m = vm::qrot(q, v3scale(a, 1 / upm));
        return vm::Vec3{h.p[0] + m.x, h.p[1] + m.y, h.p[2] + m.z};
    };
    const float* c = g->sc;
    SC.eyep = P(c[0], c[2], c[3]);
    SC.obj = P(c[1], c[2], c[3]);
    SC.ax = v3norm(v3sub(SC.obj, SC.eyep));
    // "su" del cannocchiale: -z del modello (sotto l'oculare di un'unita'). Prima verso l'asse della canna: col Kar98 il
    // cannocchiale e' montato di lato (asse y -1,9 contro la canna a -0,8) e il reticolo usciva girato di ~50 gradi
    vm::Vec3 bore = P(c[0], c[2], c[3] + 1.0f);
    vm::Vec3 up = v3sub(SC.eyep, bore);
    up = v3sub(up, v3scale(SC.ax, dot(up, SC.ax)));
    SC.up = v3norm(up);
    SC.r = C.scope_radius_cm / 100.0f;
    // calibrazione dell'immagine del mirino (sadj_<arma>, richiesta dell'utente 28/12: nei modpack il cannocchiale non
    // e' dove lo mette la tabella): oculare spostato (destra, su, avanti lungo l'asse; cm), asse girato (gradi), vetro
    // piu' grande o piccolo (%: il campo cresce col vetro, l'ingrandimento resta). La telecamera del mirino non cambia
    {
        const float* s = calib_cur().s;
        if (s[0] || s[1] || s[2] || s[3] || s[4] || s[5]) {
            vm::Vec3 rt = v3norm(v3cross(SC.up, SC.ax));
            vm::Vec3 off = v3add(v3add(v3scale(rt, s[0] / 100), v3scale(SC.up, s[1] / 100)), v3scale(SC.ax, s[2] / 100));
            SC.eyep = v3add(SC.eyep, off);
            SC.obj = v3add(SC.obj, off);
            float yw = s[4] * RAD, pt = s[3] * RAD;
            vm::Vec3 a1 = v3add(v3scale(SC.ax, cosf(yw)), v3scale(rt, sinf(yw)));
            vm::Vec3 a2 = v3norm(v3add(v3scale(a1, cosf(pt)), v3scale(SC.up, sinf(pt))));
            SC.ax = a2;
            SC.up = v3norm(v3sub(SC.up, v3scale(a2, dot(SC.up, a2))));
            SC.r *= (std::max)(0.1f, 1 + s[5] / 100);
        }
    }
    SC.ok = true;
    // telecamera: dall'obiettivo dell'arma A RIPOSO (la stessa posa di laser e colpo) verso il punto del laser. Prima
    // dall'obiettivo disegnato: durante la ricarica l'animazione lo sposta di 10-15 cm e il laser, che passa dentro
    // fucile e mano animati, misurava distanze sbagliate: il mirino inquadrava muri o cielo per qualche secondo
    // (prove ric_sc2 / ric_sc3). Il punto guardato e' ad almeno 2 m.
    bool rok = false;
    vm::Mat4 Mr = rest_weapon(g_wpn_W * g_wpn_V, &rok) * weapon_to_hand();
    if (!rok) Mr = M;
    auto Pr = [&](float x, float y, float z) {
        vm::Vec3 a{x * Mr.m[0][0] + y * Mr.m[1][0] + z * Mr.m[2][0] + Mr.m[3][0], x * Mr.m[0][1] + y * Mr.m[1][1] + z * Mr.m[2][1] + Mr.m[3][1],
                   x * Mr.m[0][2] + y * Mr.m[1][2] + z * Mr.m[2][2] + Mr.m[3][2]};
        vm::Vec3 m = vm::qrot(q, v3scale(a, 1 / upm));
        return vm::Vec3{h.p[0] + m.x, h.p[1] + m.y, h.p[2] + m.z};
    };
    SC.cam = Pr(c[1], c[2], c[3]);
    vm::Vec3 cam_up = v3sub(Pr(c[0], c[2], c[3]), Pr(c[0], c[2], c[3] + 1.0f));   // -z del modello (vedi sopra)
    vm::Vec3 bo, bd;
    barrel_ray(bo, bd, nullptr);
    float D = (std::max)(2.0f, aim_distance());
    vm::Vec3 hit{bo.x + bd.x * D, bo.y + bd.y * D, bo.z + bd.z * D};
    SC.f = v3norm(v3sub(hit, SC.cam));
    if (getenv("PCVR_SCOPE_LOG") && g_frame_no % (getenv("PCVR_SCOPE_LOG")[0] == '2' ? 1 : 10) == 0)
        logf("mohaa: (prova) mirino: D %.2f, raggio %.3f %.3f %.3f -> %.3f %.3f %.3f, obiettivo %.3f %.3f %.3f, guarda %.3f %.3f %.3f, riposo %s%s",
             D, bo.x, bo.y, bo.z, bd.x, bd.y, bd.z, SC.cam.x, SC.cam.y, SC.cam.z, SC.f.x, SC.f.y, SC.f.z, RW.ok ? "ok" : "no",
             RW.frozen ? " bloccata" : "");
    vm::Vec3 u = v3sub(cam_up, v3scale(SC.f, dot(cam_up, SC.f)));
    SC.u = v3norm(u);
    SC.rt = v3norm(v3cross(SC.u, SC.f));
    // campo: dall'occhio piu' vicino all'oculare
    if (!SC.have_eyes) return;
    if (getenv("PCVR_SCOPE_LOG") && g_frame_no % (getenv("PCVR_SCOPE_LOG")[0] == '2' ? 1 : 60) == 0) {
        vm::Vec3 e1 = v3scale(SC.eye_pos[1], 1 / upm);
        logf("mohaa: (prova) mirino: oculare %.3f %.3f %.3f, occhio destro %.3f %.3f %.3f, mano %.3f %.3f %.3f, asse %.2f %.2f %.2f",
             SC.eyep.x, SC.eyep.y, SC.eyep.z, e1.x, e1.y, e1.z, h.p[0], h.p[1], h.p[2], SC.ax.x, SC.ax.y, SC.ax.z);
    }
    float best = 1e9f;
    for (int e = 0; e < 2; e++) {
        vm::Vec3 ee = v3scale(SC.eye_pos[e], 1 / upm);
        float dd = v3len(v3sub(ee, SC.eyep));
        if (dd < best) { best = dd; SC.near_eye = e; }
    }
    // immagine sempre (richiesta dell'utente); "nel mirino" (laser nascosto, misura sull'altro occhio) solo vicino
    SC.scoped = best <= C.scope_eye_cm / 100.0f;
    g_scope_close = SC.scoped;
    // campo: da lontano come con l'occhio a 10 cm (si vede la scena, non un pixel ingrandito)
    // campo fisso (come con l'occhio a 8 cm), non dalla distanza dell'occhio: prima l'immagine si ingrandiva e
    // rimpiccioliva con ogni movimento della testa (2 cm = +31% / -19%, tests\mov3) e nel visore il mondo nel mirino
    // sembrava muoversi da solo (prova dell'utente)
    SC.tan_half = tanf(atanf(SC.r / 0.08f) / C.scope_zoom);
    // lente attaccata al visore: con l'oculare vicino all'occhio scelto (3 cm in piu' per spegnerla: niente sfarfallio
    // al limite); il campo della telecamera = lente / ingrandimento, cosi' l'ingrandimento resta scope_zoom
    if (C.scope_view == 1 || C.scope_view == 2) {
        int le = C.scope_view == 1 ? 0 : 1;
        float dl = v3len(v3sub(v3scale(SC.eye_pos[le], 1 / upm), SC.eyep));
        SC.lens = dl <= (C.scope_lens_cm + (lens_was ? 3.0f : 0.0f)) / 100.0f;
        if (SC.lens) SC.tan_half = tanf(C.scope_lens_fov * RAD / C.scope_zoom);
        if (SC.lens != lens_was) logf("mohaa: mirino: lente davanti all'occhio %s %s (oculare a %.1f cm)", le ? "destro" : "sinistro", SC.lens ? "accesa" : "spenta", dl * 100);
    }
    if (!SC.logged && SC.scoped) {
        SC.logged = true;
        logf("mohaa: mirino: occhio a %.1f cm dall'oculare, campo %.2f gradi (ingrandimento %.1f)", best * 100,
             2 * atanf(SC.tan_half) * DEG, C.scope_zoom);
    }
}

bool binoc_extra_view(ExtraView& v);
bool extra_view(ExtraView& v) {
    if (binoc_extra_view(v)) return true;
    scope_update();
    if (!SC.ok || SC.tan_half <= 0) return false;
    float upm = cfg().vr_units_per_meter;
    vm::Vec3 o = v3scale(SC.cam, upm);
    const vm::Vec3 &r = SC.rt, &u = SC.u, &f = SC.f;
    float m[16] = {r.x, u.x, f.x, 0, r.y, u.y, f.y, 0, r.z, u.z, f.z, 0,
                   -dot(r, o), -dot(u, o), -dot(f, o), 1};
    memcpy(v.view, m, sizeof(m));
    v.tan_half = SC.tan_half;
    v.size = C.scope_size;
    return true;
}

void draw_scope(IDirect3DDevice9* dev, int eye, const float view[16], const float proj[16]) {
    const float* Mv = view;
    vm::Vec3 ep{-(Mv[12] * Mv[0] + Mv[13] * Mv[1] + Mv[14] * Mv[2]), -(Mv[12] * Mv[4] + Mv[13] * Mv[5] + Mv[14] * Mv[6]),
                -(Mv[12] * Mv[8] + Mv[13] * Mv[9] + Mv[14] * Mv[10])};
    SC.eye_pos[eye] = ep;
    if (eye >= 0 && eye <= 1) { SC.eye_r[eye] = v3norm(vm::Vec3{Mv[0], Mv[4], Mv[8]}); SC.eye_u[eye] = v3norm(vm::Vec3{Mv[1], Mv[5], Mv[9]}); }
    if (eye == 1) SC.have_eyes = true;
    scope_update();
    if (!SC.ok) return;
    if (SC.lens && eye == C.scope_view - 1) return;   // quell'occhio vede la lente (draw_scope_lens)
    float upm = cfg().vr_units_per_meter;
    vm::Vec3 E = v3scale(SC.eyep, upm);
    vm::Vec3 toeye = v3sub(ep, E);
    if (dot(toeye, SC.ax) >= 0) return;                     // occhio davanti all'oculare: il vetro non si vede
    IDirect3DTexture9* tex = SC.tan_half > 0 ? pcvr::stereo::extra_view_texture() : nullptr;
    // occhio fuori asse: l'immagine si scurisce (pupilla d'uscita)
    vm::Vec3 lat = v3sub(toeye, v3scale(SC.ax, dot(toeye, SC.ax)));
    float off = v3len(lat) / upm / SC.r;
    // fuori asse si scurisce solo guardandoci dentro; da lontano (arma lontana dagli occhi) resta chiaro
    float bright = SC.scoped ? (std::max)(0.0f, (std::min)(1.0f, 1.6f - off)) : 1.0f;
    // disco nel piano del vetro, orientato come la telecamera del mirino (destra/su), poco davanti all'oculare
    vm::Vec3 rr = v3norm(v3sub(SC.rt, v3scale(SC.ax, dot(SC.rt, SC.ax))));
    vm::Vec3 uu = v3norm(v3cross(SC.ax, rr));
    if (dot(uu, SC.u) < 0) uu = v3scale(uu, -1);
    vm::Vec3 c = v3sub(E, v3scale(SC.ax, 0.003f * upm));
    float R = SC.r * upm;
    struct V { float x, y, z; DWORD col; float tu, tv; };
    const int K = 32;
    std::vector<V> v;
    v.reserve(K * 9 + 64);
    auto col = [&](float k) { BYTE b = (BYTE)(255 * k * (tex ? bright : 0.12f)); return D3DCOLOR_ARGB(255, b, b, b); };
    auto Q = [&](float x, float y, DWORD cc) {
        return V{c.x + (rr.x * x + uu.x * y) * R, c.y + (rr.y * x + uu.y * y) * R, c.z + (rr.z * x + uu.z * y) * R, cc,
                 0.5f + 0.5f * x, 0.5f - 0.5f * y};
    };
    for (int i = 0; i < K; i++) {
        float a0 = 6.2831853f * i / K, a1 = 6.2831853f * (i + 1) / K;
        float c0 = cosf(a0), s0 = sinf(a0), c1 = cosf(a1), s1 = sinf(a1);
        const float ri = 0.78f;
        v.push_back(Q(0, 0, col(1))); v.push_back(Q(c0 * ri, s0 * ri, col(1))); v.push_back(Q(c1 * ri, s1 * ri, col(1)));
        V a = Q(c0 * ri, s0 * ri, col(1)), b = Q(c1 * ri, s1 * ri, col(1)), a2 = Q(c0, s0, col(0.25f)), b2 = Q(c1, s1, col(0.25f));
        v.push_back(a); v.push_back(a2); v.push_back(b2);
        v.push_back(a); v.push_back(b2); v.push_back(b);
    }
    size_t n_disc = v.size();
    // reticolo M84: palo dal basso fino al centro, linea orizzontale sottile; punto rosso al centro
    auto rect = [&](float x0, float y0, float x1, float y1, DWORD cc) {
        V a = Q(x0, y0, cc), b = Q(x1, y0, cc), d = Q(x1, y1, cc), e = Q(x0, y1, cc);
        v.push_back(a); v.push_back(b); v.push_back(d); v.push_back(a); v.push_back(d); v.push_back(e);
    };
    if (tex) {
        DWORD k = 0xFF000000;
        rect(-0.03f, -1.0f, 0.03f, 0.0f, k);
        rect(-1.0f, -0.006f, 1.0f, 0.006f, k);
        rect(-0.012f, -0.012f, 0.012f, 0.012f, 0xFFFF2020);
    }
    IDirect3DStateBlock9* sb = nullptr;
    if (FAILED(dev->CreateStateBlock(D3DSBT_ALL, &sb))) return;
    D3DMATRIX I = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    dev->SetTransform(D3DTS_WORLD, &I);
    dev->SetTransform(D3DTS_VIEW, (const D3DMATRIX*)view);
    dev->SetTransform(D3DTS_PROJECTION, (const D3DMATRIX*)proj);
    dev->SetVertexShader(nullptr);
    dev->SetPixelShader(nullptr);
    dev->SetFVF(D3DFVF_XYZ | D3DFVF_DIFFUSE | D3DFVF_TEX1);
    dev->SetTexture(0, tex);
    dev->SetTexture(1, nullptr);
    dev->SetTextureStageState(0, D3DTSS_COLOROP, tex ? D3DTOP_MODULATE : D3DTOP_SELECTARG2);
    dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
    dev->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
    dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
    dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_DIFFUSE);
    dev->SetTextureStageState(0, D3DTSS_TEXCOORDINDEX, 0);
    dev->SetTextureStageState(0, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
    dev->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
    dev->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
    dev->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
    dev->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
    dev->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
    dev->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
    dev->SetRenderState(D3DRS_ZENABLE, FALSE);   // l'arma ha la sua fetta di profondita': il disco va sopra
    dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
    dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    dev->SetRenderState(D3DRS_FOGENABLE, FALSE);
    dev->SetRenderState(D3DRS_LIGHTING, FALSE);
    dev->SetRenderState(D3DRS_STENCILENABLE, FALSE);
    dev->SetRenderState(D3DRS_CLIPPING, TRUE);
    dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
    dev->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
    pcvr::raw_draw_up(dev, D3DPT_TRIANGLELIST, (UINT)(n_disc / 3), v.data(), sizeof(V));
    if (v.size() > n_disc) {
        dev->SetTexture(0, nullptr);
        dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG2);
        pcvr::raw_draw_up(dev, D3DPT_TRIANGLELIST, (UINT)((v.size() - n_disc) / 3), v.data() + n_disc, sizeof(V));
    }
    sb->Apply();
    sb->Release();
}

// Porta (o oggetto) toccata con la mano destra: "usa" senza stringere (richiesta dell'utente). Due campioni sulla
// profondita' dell'occhio destro lungo la retta occhio -> punta delle dita: vicino all'occhio libero e dita nascoste =
// una superficie fra i due (la mano la tocca o ci passa dentro). Stessi test di occlusione del laser (pixel dell'arma esclusi
// con lo stencil). Risultato al fotogramma dopo; 3 letture di fila = mano sulla superficie: allora l'impugnatura destra
// manda "usa" verso la mano (l'utente: tocco piu' impugnatura, non il tocco da solo).
struct Touch {
    IDirect3DQuery9* vis[2] = {};
    IDirect3DQuery9* tot[2] = {};
    bool pending = false, ok = false, failed = false;
    int on = 0, off = 0;
} TCH;

void touch_read() {
    if (!TCH.pending) return;
    DWORD v[2], t[2];
    for (int i = 0; i < 2; i++) {
        if (TCH.vis[i]->GetData(&v[i], sizeof(DWORD), 0) != S_OK || TCH.tot[i]->GetData(&t[i], sizeof(DWORD), 0) != S_OK) return;
    }
    TCH.pending = false;
    bool touch = t[0] > 0 && t[1] > 0 && v[0] * 2 > t[0] && v[1] * 5 < t[1];
    if (touch) { TCH.on++; TCH.off = 0; } else { TCH.off++; TCH.on = 0; }
    g_hand_touch = TCH.on >= 3;
    if (getenv("PCVR_TOUCH_LOG") && g_frame_no % 15 == 0)
        logf("mohaa: (prova) tocco: prima %lu/%lu, dopo %lu/%lu, di fila %d", v[0], t[0], v[1], t[1], TCH.on);
    static bool was = false;
    if (g_hand_touch != was) logf("mohaa: mano destra %s una superficie", g_hand_touch ? "su" : "via da");
    was = g_hand_touch;
}

void touch_test(IDirect3DDevice9* dev, const float view[16], const float proj[16]) {
    if (TCH.pending) return;
    if (!C.use_touch || TCH.failed || !L.have_qr || !g_hand_ok[1] || !A.active || !touch_reach()) {
        TCH.on = 0;
        g_hand_touch = false;
        return;
    }
    if (!TCH.ok) {
        for (int i = 0; i < 2; i++)
            if (FAILED(dev->CreateQuery(D3DQUERYTYPE_OCCLUSION, &TCH.vis[i])) || FAILED(dev->CreateQuery(D3DQUERYTYPE_OCCLUSION, &TCH.tot[i]))) {
                TCH.failed = true;
                return;
            }
        TCH.ok = true;
    }
    float upm = cfg().vr_units_per_meter;
    const st::HandInfo& h = g_hand[1];
    vm::Vec3 hf = vm::qrot(vm::Quat{h.q[0], h.q[1], h.q[2], h.q[3]}, {0, 0, 1});
    vm::Vec3 P{(h.p[0] + hf.x * 0.08f) * upm, (h.p[1] + hf.y * 0.08f) * upm, (h.p[2] + hf.z * 0.08f) * upm};
    const float* M = view;
    vm::Vec3 ex{M[0], M[4], M[8]}, ey{M[1], M[5], M[9]};
    vm::Vec3 ep{-(M[12] * M[0] + M[13] * M[1] + M[14] * M[2]), -(M[12] * M[4] + M[13] * M[5] + M[14] * M[6]),
                -(M[12] * M[8] + M[13] * M[9] + M[14] * M[10])};
    vm::Vec3 u = v3norm(v3sub(P, ep));
    // 0: 10 cm davanti all'occhio (deve essere libero), 1: la punta delle dita (nascosta = c'e' una superficie fra
    // occhio e dita: la mano la tocca o ci passa dentro; dopo i passi veri contro la porta la mano entra anche 20 cm)
    vm::Vec3 S[2] = {v3add(ep, v3scale(u, 0.10f * upm)), P};
    float pr[16];
    memcpy(pr, proj, sizeof(pr));
    pr[10] = L.world_q; pr[14] = L.world_r;
    IDirect3DStateBlock9* sb = nullptr;
    if (FAILED(dev->CreateStateBlock(D3DSBT_ALL, &sb))) return;
    D3DMATRIX I = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    dev->SetTransform(D3DTS_WORLD, &I);
    dev->SetTransform(D3DTS_VIEW, (const D3DMATRIX*)view);
    dev->SetTransform(D3DTS_PROJECTION, (const D3DMATRIX*)pr);
    dev->SetVertexShader(nullptr);
    dev->SetPixelShader(nullptr);
    dev->SetFVF(D3DFVF_XYZ);
    dev->SetTexture(0, nullptr);
    dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0);
    dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    dev->SetRenderState(D3DRS_ZENABLE, TRUE);
    dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
    dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    dev->SetRenderState(D3DRS_FOGENABLE, FALSE);
    dev->SetRenderState(D3DRS_LIGHTING, FALSE);
    dev->SetRenderState(D3DRS_CLIPPING, TRUE);
    dev->SetRenderState(D3DRS_STENCILENABLE, TRUE);
    dev->SetRenderState(D3DRS_STENCILFUNC, D3DCMP_NOTEQUAL);
    dev->SetRenderState(D3DRS_STENCILREF, 0x80);
    dev->SetRenderState(D3DRS_STENCILMASK, 0x80);
    dev->SetRenderState(D3DRS_STENCILWRITEMASK, 0);
    dev->SetRenderState(D3DRS_STENCILPASS, D3DSTENCILOP_KEEP);
    dev->SetRenderState(D3DRS_STENCILFAIL, D3DSTENCILOP_KEEP);
    dev->SetRenderState(D3DRS_STENCILZFAIL, D3DSTENCILOP_KEEP);
    for (int i = 0; i < 2; i++) {
        vm::Vec3 c = S[i];
        float s = (i == 0 ? 0.01f : 0.05f) * upm;   // dita: quadrato di 10 cm, oltre la sagoma dell'arma (stencil)
        vm::Vec3 v[4] = {v3sub(v3sub(c, v3scale(ex, s)), v3scale(ey, s)), v3sub(v3add(c, v3scale(ex, s)), v3scale(ey, s)),
                         v3add(v3sub(c, v3scale(ex, s)), v3scale(ey, s)), v3add(v3add(c, v3scale(ex, s)), v3scale(ey, s))};
        dev->SetRenderState(D3DRS_ZFUNC, D3DCMP_ALWAYS);
        TCH.tot[i]->Issue(D3DISSUE_BEGIN);
        pcvr::raw_draw_up(dev, D3DPT_TRIANGLESTRIP, 2, v, sizeof(vm::Vec3));
        TCH.tot[i]->Issue(D3DISSUE_END);
        dev->SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
        TCH.vis[i]->Issue(D3DISSUE_BEGIN);
        pcvr::raw_draw_up(dev, D3DPT_TRIANGLESTRIP, 2, v, sizeof(vm::Vec3));
        TCH.vis[i]->Issue(D3DISSUE_END);
    }
    TCH.pending = true;
    sb->Apply();
    sb->Release();
}

// ------------------------------------------------------------------------------------------------------------
// Binocolo ([mohaa] binoculars = 1). Nel gioco e' un oggetto dell'inventario (models/items/binoculars.tik, classe
// InventoryItem: tabella virtuale RVA 0x1A4958 di gamex86.dll) con "zoom 20 1": in mano il gioco restringe la vista
// e disegna la maschera 2D, nessun modello in prima persona (idle: "surface all +nodraw"). Arma attiva del giocatore:
// Player+0x3E8 (tests\bino2: binocolo -> entita' 219, weapnext -> Colt, weapprev -> di nuovo 219).
// Qui: il modello del gioco (binoculars.skd: un osso, 544 vertici, 592 triangoli, in cm; scala del TIKI 0,52 unita'
// per cm) con la sua texture (textures/models/items/binoculars.tga) letti dai pak a runtime e disegnati nella mano
// sinistra, tenuto per il tubo sinistro; oculari a z -11,1 (centri x -3,7 / +4,0, y 2,83), obiettivi a z +9,3 (x -7,9 /
// +8,2, y 3,5). Due viste in piu', una per obiettivo lungo l'asse del binocolo: ogni oculare ha la sua immagine
// (profondita' come in un binocolo vero). Campo di ogni oculare = quello di un cerchio della maschera 2D del gioco.
// Grilletto = "usa" del gioco (activateitem) verso il centro del binocolo. Note: docs\giochi\MOHAA.md.
struct BinocModel {
    bool tried = false, ok = false;
    struct V { float x, y, z, nx, ny, nz, u, v; };
    std::vector<V> vtx;
    std::vector<uint16_t> idx;
    int tw = 0, th = 0;
    std::vector<uint32_t> pix;      // A8R8G8B8, dall'alto
    IDirect3DTexture9* tex = nullptr;
    IDirect3DDevice9* tex_dev = nullptr;
} BM;

bool tga_decode(const std::vector<uint8_t>& d, int& w, int& h, std::vector<uint32_t>& out) {
    if (d.size() < 18) return false;
    int idl = d[0], type = d[2], bpp = d[16], desc = d[17];
    w = d[12] | (d[13] << 8); h = d[14] | (d[15] << 8);
    if ((type != 2 && type != 10) || (bpp != 24 && bpp != 32) || w <= 0 || h <= 0 || w > 4096 || h > 4096) return false;
    int bp = bpp / 8;
    size_t p = 18 + idl;
    std::vector<uint32_t> px((size_t)w * h);
    auto rd = [&](size_t q) -> uint32_t {
        uint8_t b = d[q], g = d[q + 1], r = d[q + 2], a = bp == 4 ? d[q + 3] : 255;
        return (uint32_t)a << 24 | (uint32_t)r << 16 | (uint32_t)g << 8 | b;
    };
    size_t n = (size_t)w * h, i = 0;
    if (type == 2) {
        if (p + n * bp > d.size()) return false;
        for (; i < n; i++) px[i] = rd(p + i * bp);
    } else {
        while (i < n) {
            if (p >= d.size()) return false;
            int c = d[p++];
            int k = (c & 0x7F) + 1;
            if (c & 0x80) {
                if (p + bp > d.size()) return false;
                uint32_t v = rd(p); p += bp;
                for (int j = 0; j < k && i < n; j++) px[i++] = v;
            } else {
                if (p + (size_t)k * bp > d.size()) return false;
                for (int j = 0; j < k && i < n; j++, p += bp) px[i++] = rd(p);
            }
        }
    }
    out.resize(n);
    bool top = (desc & 0x20) != 0;
    for (int y = 0; y < h; y++) memcpy(&out[(size_t)y * w], &px[(size_t)(top ? y : h - 1 - y) * w], (size_t)w * 4);
    return true;
}

void binoc_load() {
    if (BM.tried) return;
    BM.tried = true;
    std::vector<uint8_t> d;
    if (!pk3::read_file("models/items/binoculars/binoculars.skd", d)) { logf("mohaa: binocolo: binoculars.skd non trovato nei pak"); return; }
    auto I = [&](size_t o) { int v; memcpy(&v, &d[o], 4); return v; };
    auto F = [&](size_t o) { float v; memcpy(&v, &d[o], 4); return v; };
    if (d.size() < 300 || memcmp(d.data(), "SKMD", 4) != 0 || I(4) != 5) { logf("mohaa: binocolo: binoculars.skd di formato inatteso"); return; }
    int nS = I(72), oS = I(84);
    if (nS < 1 || oS <= 0 || (size_t)oS + 100 > d.size()) return;
    size_t o = (size_t)oS;
    int nT = I(o + 68), nV = I(o + 72), oT = I(o + 80), oV = I(o + 84);
    if (nV <= 0 || nV > 65535 || nT <= 0 || o + oT + (size_t)nT * 12 > d.size()) return;
    size_t vo = o + oV;
    for (int v = 0; v < nV; v++) {
        if (vo + 28 > d.size()) return;
        BinocModel::V x{};
        x.nx = F(vo); x.ny = F(vo + 4); x.nz = F(vo + 8); x.u = F(vo + 12); x.v = F(vo + 16);
        int nw = I(vo + 20), nm = I(vo + 24);
        vo += 28 + (size_t)nm * 16;
        if (nw < 1 || vo + (size_t)nw * 20 > d.size()) return;
        // peso: osso (int), peso (float), offset (3 float); un solo osso, peso 1: posizione = offset
        x.x = F(vo + 8); x.y = F(vo + 12); x.z = F(vo + 16);
        vo += (size_t)nw * 20;
        BM.vtx.push_back(x);
    }
    for (int t = 0; t < nT * 3; t++) {
        int k = I(o + oT + (size_t)t * 4);
        if (k < 0 || k >= nV) return;
        BM.idx.push_back((uint16_t)k);
    }
    std::vector<uint8_t> td;
    if (!pk3::read_file("textures/models/items/binoculars.tga", td) || !tga_decode(td, BM.tw, BM.th, BM.pix)) {
        logf("mohaa: binocolo: texture binoculars.tga non letta: modello grigio");
        BM.tw = BM.th = 0;
    }
    BM.ok = true;
    logf("mohaa: binocolo: modello del gioco letto (%d vertici, %d triangoli), texture %dx%d", nV, nT, BM.tw, BM.th);
}

bool binoc_in_hand() {
    if (!C.binoculars || g_noweapon < 10) return false;
    HMODULE gm = GetModuleHandleA("gamex86.dll");
    if (!gm) return false;
    // Spearhead: globals 0x250370, arma in mano Player+0x40C, binocolo tabella RVA 0x1D6C20 (tests\sh_inv1)
    const bool shg = eng::is_spearhead();
    const BYTE* gl = (const BYTE*)gm + (shg ? 0x250370 : 0x215718);
    __try {
        const BYTE* ge = *(const BYTE* const*)(gl + 0x90);
        int sz = *(const int*)(gl + 0x94);
        if (!ge || sz != 0x364) return false;
        const BYTE* pl = *(const BYTE* const*)(ge + 0x308);
        if (!pl) return false;
        const BYTE* w = *(const BYTE* const*)(pl + (shg ? 0x40C : 0x3E8));
        return w && *(const uintptr_t*)w == (uintptr_t)gm + (shg ? 0x1D6C20 : 0x1A4958);
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

struct Binoc {
    int frame = -1;
    bool on = false;
    vm::Vec3 eyep[2], ax, up, rt;   // oculari (spazio del corpo, metri), asse verso gli obiettivi, su, destra
    vm::Vec3 cam[2];                // telecamere: negli obiettivi (sinistro, destro)
    vm::Vec3 mid;                   // in mezzo agli obiettivi: da qui la mira del gioco
    float ipd_u = 0;                // distanza fra gli occhi (unita'), dalle viste degli occhi del fotogramma prima
    vm::Vec3 eye_u[2];
    bool scale_said = false;
    float r = 0.017f;               // raggio del vetro dell'oculare (metri)
    float tan_half = 0;
    bool said = false;
    bool lens = false;              // lenti attaccate al visore (binoc_lens_fov, oculari vicino agli occhi)
    bool have_eyes = false;
} BN;

// punto del modello (cm) -> spazio del corpo (metri): x destra, y su, z del modello (oculari -> obiettivi) = z della
// mano sinistra (avanti; tests\bino4: col segno invertito gli obiettivi stavano verso la faccia)
// grandezza: binoc_scale, oppure (0) i centri degli oculari (7,71 cm del modello) alla distanza fra gli occhi del
// visore (richiesta dell'utente: i centri delle due immagini all'IPD)
float binoc_scale_now() {
    if (C.binoc_scale > 0) return C.binoc_scale;
    float ipd = BN.ipd_u > 0 ? BN.ipd_u : 0.064f * cfg().vr_units_per_meter;
    return ipd / (7.71f * 0.52f) * C.binoc_ipd_ratio;
}
// girato in giu' di binoc_pitch gradi attorno all'asse destra/sinistra della mano: con la mano quasi in verticale il
// binocolo sta orizzontale
vm::Vec3 binoc_tilt(vm::Vec3 a) {
    float p = C.binoc_pitch * RAD, c = cosf(p), sn = sinf(p);
    return vm::Vec3{a.x, a.y * c - a.z * sn, a.y * sn + a.z * c};
}
vm::Vec3 binoc_point(float x, float y, float z) {
    const float s = 0.52f * binoc_scale_now();
    float upm = cfg().vr_units_per_meter;
    const st::HandInfo& h = g_hand[0];
    vm::Quat q{h.q[0], h.q[1], h.q[2], h.q[3]};
    // mancini: binocolo nella mano destra, tenuto per il tubo destro (a sinistra della mano, palmo verso sinistra), come
    // nella sinistra lo si tiene per il tubo sinistro (richiesta dell'utente 21/12/2026). Il modello e' quasi simmetrico
    // attorno a x 0,15: basta prendere il punto della mano a specchio, senza specchiare il modello
    float hx = cfg().vr_left_handed ? 0.3f - C.binoc_hold[0] : C.binoc_hold[0];
    vm::Vec3 a = binoc_tilt({(x - hx) * s / upm, (y - C.binoc_hold[1]) * s / upm, (z - C.binoc_hold[2]) * s / upm});
    vm::Vec3 m = vm::qrot(q, a);
    return vm::Vec3{h.p[0] + m.x, h.p[1] + m.y, h.p[2] + m.z};
}

void binoc_update() {
    if (BN.frame == g_frame_no) return;
    BN.frame = g_frame_no;
    bool on = A.active && g_hand_ok[0] && binoc_in_hand();
    if (on) binoc_load();
    on = on && BM.ok;
    if (on != BN.on) logf("mohaa: binocolo %s", on ? (cfg().vr_left_handed ? "nella mano destra (mancino): modello e oculari" : "nella mano sinistra: modello e oculari") : "via");
    BN.on = on;
    BN.tan_half = 0;
    if (!on) return;
    BN.eyep[0] = binoc_point(-3.70f, 2.83f, -11.2f);
    BN.eyep[1] = binoc_point(4.01f, 2.83f, -11.2f);
    vm::Vec3 a = binoc_point(0.15f, 3.2f, -11.2f), b = binoc_point(0.15f, 3.2f, 9.3f);
    BN.ax = v3norm(v3sub(b, a));
    vm::Vec3 u = v3sub(binoc_point(0.15f, 13.2f, -11.2f), a);
    BN.up = v3norm(v3sub(u, v3scale(BN.ax, dot(u, BN.ax))));
    BN.rt = v3norm(v3cross(BN.up, BN.ax));
    BN.cam[0] = binoc_point(-7.91f, 3.52f, 9.3f);
    BN.cam[1] = binoc_point(8.22f, 3.52f, 9.3f);
    BN.mid = b;
    // vetro: 3/4 della coppa dell'oculare (raggio 2,18 cm del modello)
    BN.r = 0.75f * 2.18f * 0.52f * binoc_scale_now() / cfg().vr_units_per_meter;
    if (!BN.scale_said && BN.ipd_u > 0) {
        BN.scale_said = true;
        logf("mohaa: binocolo: grandezza %.2f (%s), occhi a %.1f mm, girato in giu' di %.1f gradi", binoc_scale_now(),
             C.binoc_scale > 0 ? "binoc_scale" : "oculari all'IPD", BN.ipd_u / cfg().vr_units_per_meter * 1000, C.binoc_pitch);
    }
    // campo di ogni oculare = un cerchio della maschera 2D del gioco: zoom 20 gradi (orizzontali, 800 pixel), cerchi
    // di raggio 194,5 pixel (tests\bino1): tan = tan(10 gradi) * 194,5 / 400 -> 9,8 gradi
    BN.tan_half = tanf(10.0f * RAD) * 194.5f / 400.0f;
    // lenti: occhi del fotogramma prima (draw_binoc) contro gli oculari
    {
        bool was = BN.lens;
        BN.lens = false;
        if (C.binoc_lens_fov > 0 && BN.have_eyes) {
            float upm = cfg().vr_units_per_meter, best = 1e9f;
            for (int e = 0; e < 2; e++) best = (std::min)(best, v3len(v3sub(BN.eye_u[e], v3scale(BN.eyep[e], upm))) / upm);
            BN.lens = best <= C.binoc_lens_cm / 100.0f;
            if (BN.lens != was) logf("mohaa: binocolo: %s (oculare a %.0f cm dall'occhio)", BN.lens ? "lenti davanti agli occhi" : "lenti via, oculari sul modello", best * 100);
        }
    }
    if (!BN.said) {
        BN.said = true;
        logf("mohaa: binocolo: campo di ogni oculare %.1f gradi (come un cerchio del gioco)", 2 * atanf(BN.tan_half) * DEG);
    }
}

bool binoc_on() { binoc_update(); return BN.on; }

// taratura (binoc_adjust = 1): levetta destra su/giu' = oculari piu' larghi/stretti rispetto all'IPD del visore, finche'
// le due crocette si sovrappongono (richiesta dell'utente 21/12/2026: il binocolo non sta proprio sugli occhi). Lasciata
// la levetta il rapporto va in pcvr.ini e nel log, con i mm.
void binoc_adjust_update(float stick_y, float dt) {
    static bool dirty = false;
    if (fabsf(stick_y) > 0.2f) {
        C.binoc_ipd_ratio += stick_y * fabsf(stick_y) * 0.10f * dt;   // al massimo 10% al secondo
        C.binoc_ipd_ratio = (std::max)(0.5f, (std::min)(2.0f, C.binoc_ipd_ratio));
        dirty = true;
    } else if (dirty) {
        dirty = false;
        char v[32];
        sprintf(v, "%.3f", C.binoc_ipd_ratio);
        WritePrivateProfileStringA("mohaa", "binoc_ipd_ratio", v, cfg().ini_path.c_str());
        float ipd_mm = BN.ipd_u / cfg().vr_units_per_meter * 1000;
        logf("mohaa: taratura del binocolo: oculari a %.1f mm con IPD del visore %.1f mm (rapporto %s, scritto in pcvr.ini)",
             ipd_mm * C.binoc_ipd_ratio, ipd_mm, v);
    }
}
void binoc_aim(vm::Vec3& o, vm::Vec3& d) { o = BN.mid; d = BN.ax; }

bool binoc_extra_view(ExtraView& v) {
    binoc_update();
    if (!BN.on || BN.tan_half <= 0) return false;
    float upm = cfg().vr_units_per_meter;
    const vm::Vec3 &r = BN.rt, &u = BN.up, &f = BN.ax;
    for (int i = 0; i < 2; i++) {
        vm::Vec3 o = v3scale(BN.cam[i], upm);
        float m[16] = {r.x, u.x, f.x, 0, r.y, u.y, f.y, 0, r.z, u.z, f.z, 0, -dot(r, o), -dot(u, o), -dot(f, o), 1};
        memcpy(i ? v.view2 : v.view, m, sizeof(m));
    }
    v.count = 2;
    v.tan_half = BN.tan_half;
    v.size = C.scope_size;
    return true;
}

void draw_binoc(IDirect3DDevice9* dev, int eye, const float view[16], const float proj[16]) {
    if (eye > 1) return;
    {
        const float* Mv = view;
        BN.eye_u[eye] = vm::Vec3{-(Mv[12] * Mv[0] + Mv[13] * Mv[1] + Mv[14] * Mv[2]), -(Mv[12] * Mv[4] + Mv[13] * Mv[5] + Mv[14] * Mv[6]),
                                 -(Mv[12] * Mv[8] + Mv[13] * Mv[9] + Mv[14] * Mv[10])};
        if (eye == 1) {
            float d = v3len(v3sub(BN.eye_u[1], BN.eye_u[0]));
            float upm = cfg().vr_units_per_meter;
            if (d > 0.04f * upm && d < 0.09f * upm) BN.ipd_u = d;
            BN.have_eyes = true;
        }
    }
    binoc_update();
    if (!BN.on) return;
    float upm = cfg().vr_units_per_meter;
    if (BM.tw > 0 && (!BM.tex || BM.tex_dev != dev)) {
        if (BM.tex) { BM.tex->Release(); BM.tex = nullptr; }
        if (SUCCEEDED(dev->CreateTexture(BM.tw, BM.th, 1, D3DUSAGE_DYNAMIC, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &BM.tex, nullptr))) {
            D3DLOCKED_RECT lr;
            if (SUCCEEDED(BM.tex->LockRect(0, &lr, nullptr, D3DLOCK_DISCARD))) {
                for (int y = 0; y < BM.th; y++) memcpy((BYTE*)lr.pBits + (size_t)y * lr.Pitch, &BM.pix[(size_t)y * BM.tw], (size_t)BM.tw * 4);
                BM.tex->UnlockRect(0);
            }
            BM.tex_dev = dev;
        }
    }
    struct V { float x, y, z; DWORD col; float tu, tv; };
    // modello
    const st::HandInfo& h = g_hand[0];
    vm::Quat q{h.q[0], h.q[1], h.q[2], h.q[3]};
    vm::Vec3 light = v3norm(vm::Vec3{0.3f, 0.9f, -0.4f});
    std::vector<V> mv;
    mv.reserve(BM.idx.size());
    std::vector<V> pv(BM.vtx.size());
    for (size_t i = 0; i < BM.vtx.size(); i++) {
        const auto& x = BM.vtx[i];
        vm::Vec3 p = v3scale(binoc_point(x.x, x.y, x.z), upm);
        vm::Vec3 n = vm::qrot(q, binoc_tilt(vm::Vec3{x.nx, x.ny, x.nz}));
        float l = 0.45f + 0.55f * (std::max)(0.0f, dot(n, light));
        BYTE c = (BYTE)(255 * (std::min)(1.0f, l));
        pv[i] = V{p.x, p.y, p.z, D3DCOLOR_ARGB(255, c, c, c), x.u, x.v};
    }
    for (uint16_t k : BM.idx) mv.push_back(pv[k]);
    // oculari: disco con l'immagine ingrandita (o vetro scuro), poco fuori dal vetro, visibile solo da dietro
    const float* Mv = view;
    vm::Vec3 ep{-(Mv[12] * Mv[0] + Mv[13] * Mv[1] + Mv[14] * Mv[2]), -(Mv[12] * Mv[4] + Mv[13] * Mv[5] + Mv[14] * Mv[6]),
                -(Mv[12] * Mv[8] + Mv[13] * Mv[9] + Mv[14] * Mv[10])};
    std::vector<V> dvs[2];          // dischi degli oculari: ognuno con la sua immagine
    IDirect3DTexture9* ets[2] = {};
    std::vector<V> cross;           // crocetta piccola al centro di ogni immagine: il punto indicato (richiesta dell'utente)
    const int K = 32;
    for (int e = 0; e < 2; e++) {
        IDirect3DTexture9* et = BN.tan_half > 0 ? pcvr::stereo::extra_view_texture(e) : nullptr;
        ets[e] = et;
        std::vector<V>& dv = dvs[e];
        vm::Vec3 E = v3scale(BN.eyep[e], upm);
        if (getenv("PCVR_BINOC_LOG") && g_frame_no % 60 == 0)
            logf("mohaa: (prova) binocolo occhio %d oculare %d: occhio %.1f %.1f %.1f, oculare %.1f %.1f %.1f, asse %.2f %.2f %.2f, prodotto %.2f",
                 eye, e, ep.x, ep.y, ep.z, E.x, E.y, E.z, BN.ax.x, BN.ax.y, BN.ax.z, dot(v3sub(ep, E), BN.ax));
        if (dot(v3sub(ep, E), BN.ax) >= 0) continue;
        vm::Vec3 c = v3sub(E, v3scale(BN.ax, 0.002f * upm));
        float R = BN.r * upm;
        auto col = [&](float k) { BYTE b = (BYTE)(255 * k * (et ? 1.0f : 0.12f)); return D3DCOLOR_ARGB(255, b, b, b); };
        auto Q = [&](float x, float y, DWORD cc) {
            return V{c.x + (BN.rt.x * x + BN.up.x * y) * R, c.y + (BN.rt.y * x + BN.up.y * y) * R, c.z + (BN.rt.z * x + BN.up.z * y) * R,
                     cc, 0.5f + 0.5f * x, 0.5f - 0.5f * y};
        };
        for (int i = 0; i < K; i++) {
            float a0 = 6.2831853f * i / K, a1 = 6.2831853f * (i + 1) / K;
            float c0 = cosf(a0), s0 = sinf(a0), c1 = cosf(a1), s1 = sinf(a1);
            const float ri = 0.8f;
            dv.push_back(Q(0, 0, col(1))); dv.push_back(Q(c0 * ri, s0 * ri, col(1))); dv.push_back(Q(c1 * ri, s1 * ri, col(1)));
            V a = Q(c0 * ri, s0 * ri, col(1)), b = Q(c1 * ri, s1 * ri, col(1)), a2 = Q(c0, s0, col(0.2f)), b2 = Q(c1, s1, col(0.2f));
            dv.push_back(a); dv.push_back(a2); dv.push_back(b2);
            dv.push_back(a); dv.push_back(b2); dv.push_back(b);
        }
        if (et) {   // bracci lunghi 0,12 del raggio, spessi 0,012: centro di ogni immagine = dove va il "fuoco"
            const DWORD k = 0xFF000000;
            auto rect = [&](float x0, float y0, float x1, float y1) {
                V p0 = Q(x0, y0, k), p1 = Q(x1, y0, k), p2 = Q(x1, y1, k), p3 = Q(x0, y1, k);
                cross.push_back(p0); cross.push_back(p1); cross.push_back(p2);
                cross.push_back(p0); cross.push_back(p2); cross.push_back(p3);
            };
            rect(-0.12f, -0.006f, 0.12f, 0.006f);
            rect(-0.006f, -0.12f, 0.006f, 0.12f);
        }
    }
    IDirect3DStateBlock9* sb = nullptr;
    if (FAILED(dev->CreateStateBlock(D3DSBT_ALL, &sb))) return;
    D3DMATRIX I = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    dev->SetTransform(D3DTS_WORLD, &I);
    dev->SetTransform(D3DTS_VIEW, (const D3DMATRIX*)view);
    // proiezione con il piano vicino 20 volte piu' vicino e la profondita' in una fetta davanti a tutto (come l'arma
    // del gioco): gli oculari agli occhi stanno a 1-3 cm, dentro il piano vicino del gioco (4 unita', ~8 cm) e
    // sparivano tagliati (tests\bino5)
    float pj[16];
    memcpy(pj, proj, sizeof(pj));
    if (fabsf(pj[10]) > 1e-6f) {
        float zn = -pj[14] / pj[10] * 0.05f;                  // z di vista del nuovo piano vicino
        float d2 = (zn * pj[10] + pj[14]) / (zn * pj[11] + pj[15]);
        const float slice = 0.02f;
        for (int i = 0; i < 4; i++) pj[i * 4 + 2] = slice * (pj[i * 4 + 2] - d2 * pj[i * 4 + 3]) / (1 - d2);
    }
    dev->SetTransform(D3DTS_PROJECTION, (const D3DMATRIX*)pj);
    dev->SetVertexShader(nullptr);
    dev->SetPixelShader(nullptr);
    dev->SetFVF(D3DFVF_XYZ | D3DFVF_DIFFUSE | D3DFVF_TEX1);
    dev->SetTexture(1, nullptr);
    dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
    dev->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
    dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
    dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_DIFFUSE);
    dev->SetTextureStageState(0, D3DTSS_TEXCOORDINDEX, 0);
    dev->SetTextureStageState(0, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
    dev->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
    dev->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
    dev->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
    dev->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
    dev->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_WRAP);
    dev->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_WRAP);
    dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
    dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    dev->SetRenderState(D3DRS_FOGENABLE, FALSE);
    dev->SetRenderState(D3DRS_LIGHTING, FALSE);
    dev->SetRenderState(D3DRS_STENCILENABLE, FALSE);
    dev->SetRenderState(D3DRS_CLIPPING, TRUE);
    dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
    dev->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
    // il modello: con la profondita' (nella fetta davanti: si copre da solo, sta sopra al mondo)
    dev->SetRenderState(D3DRS_ZENABLE, TRUE);
    dev->SetRenderState(D3DRS_ZWRITEENABLE, TRUE);
    dev->SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
    dev->SetTexture(0, BM.tex);
    dev->SetTextureStageState(0, D3DTSS_COLOROP, BM.tex ? D3DTOP_MODULATE : D3DTOP_SELECTARG2);
    if (!mv.empty()) pcvr::raw_draw_up(dev, D3DPT_TRIANGLELIST, (UINT)(mv.size() / 3), mv.data(), sizeof(V));
    dev->SetRenderState(D3DRS_ZENABLE, FALSE);
    dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    dev->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
    dev->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
    for (int e = 0; e < 2; e++) {
        if (dvs[e].empty()) continue;
        dev->SetTexture(0, ets[e]);
        dev->SetTextureStageState(0, D3DTSS_COLOROP, ets[e] ? D3DTOP_MODULATE : D3DTOP_SELECTARG2);
        pcvr::raw_draw_up(dev, D3DPT_TRIANGLELIST, (UINT)(dvs[e].size() / 3), dvs[e].data(), sizeof(V));
    }
    if (!cross.empty()) {
        dev->SetTexture(0, nullptr);
        dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG2);
        pcvr::raw_draw_up(dev, D3DPT_TRIANGLELIST, (UINT)(cross.size() / 3), cross.data(), sizeof(V));
    }
    sb->Apply();
    sb->Release();
}

// ------------------------------------------------------------------------------------------------------------
// Selezione rapida delle armi (levetta destra su: "selezione_armi"). Davanti alla mano destra compare un poligono
// regolare con un vertice per arma (4 armi = quadrato, 5 = pentagono...); in ogni vertice il modello del gioco in
// miniatura. Mano sulla miniatura (si illumina) + impugnatura destra = il gioco prende quell'arma (use "nome", il suo
// comando); impugnatura lontano da tutte o levetta su di nuovo = chiuso senza scegliere.
// Armi del giocatore: entita' con proprietario il giocatore (+0x3F0), modello +0x58 (str), nome +0x408 (str), tipo
// +0x4D4 (str: pistol, rifle, smg...); arma in mano Player+0x3E8 (tests\inv1, inv2).
// Modelli: models/weapons/<arma>.tik (con $include) -> path + skelmodel (.skd, SKMD 5) e prima animazione (.skc, SKAN
// 13: posa del primo fotogramma). Ossa: posizione + quaternione per canale; le rotazioni si applicano coniugate (con
// quelle dirette il cannocchiale del Kar98 finiva sotto il calcio). Pezzi nascosti dall'animazione di riposo
// ("entry surface X +nodraw": la lastrina del Kar98). Texture dallo shader (scripts/*.shader, prima "map" non in
// textures/common/), ridotte a 256 punti al massimo.
// Orientamento uniforme: asse lungo = canna, bocca = estremita' piu' sottile, altezza = massima estensione attorno alla
// canna (area dei triangoli), impugnatura/caricatore/calcio sotto la linea della canna (verificato sulle 20 armi dei pak).
struct WMini {
    bool ok = false;
    float len = 0;                                   // lunghezza (cm del modello)
    struct V { float f, u, r, nf, nu, nr, tu, tv; };  // coordinate normalizzate (cm, centro del modello)
    struct Surf {
        std::vector<V> tri;                          // triangoli espansi
        int tw = 0, th = 0;
        std::vector<uint32_t> pix;
        IDirect3DTexture9* tex = nullptr;
        IDirect3DDevice9* tex_dev = nullptr;
    };
    std::vector<Surf> surf;
};
std::unordered_map<std::string, WMini> g_wmini;
std::recursive_mutex g_wmini_mtx;   // g_wmini, shader -> texture: anche dal thread di wheel_preload

std::string tik_text(const std::string& name, int depth = 0) {
    std::vector<uint8_t> d;
    if (depth > 4 || !pk3::read_file(name.c_str(), d)) return "";
    std::string s(d.begin(), d.end()), o;
    for (size_t i = 0; i < s.size(); i++) {   // commenti //
        if (s[i] == '/' && i + 1 < s.size() && s[i + 1] == '/') { while (i < s.size() && s[i] != '\n') i++; }
        if (i < s.size()) o += s[i];
    }
    std::string r;
    size_t p = 0;
    for (;;) {
        size_t q = o.find("$include", p);
        if (q == std::string::npos) { r += o.substr(p); break; }
        r += o.substr(p, q - p);
        size_t a = q + 8;
        while (a < o.size() && isspace((unsigned char)o[a])) a++;
        size_t b = a;
        while (b < o.size() && !isspace((unsigned char)o[b])) b++;
        r += tik_text(o.substr(a, b - a), depth + 1);
        p = b;
    }
    return r;
}
// parole (spazi, a capo; le graffe sono parole a se')
std::vector<std::string> tik_words(const std::string& s) {
    std::vector<std::string> w;
    std::string cur;
    bool quote = false;
    for (char c : s) {
        if (c == '"') { quote = !quote; continue; }
        if (!quote && (isspace((unsigned char)c) || c == '{' || c == '}')) {
            if (!cur.empty()) { w.push_back(cur); cur.clear(); }
            if (c == '{' || c == '}') w.push_back(std::string(1, c));
        } else cur += c;
    }
    if (!cur.empty()) w.push_back(cur);
    return w;
}
std::string lower_s(std::string s) { for (auto& c : s) c = (char)tolower((unsigned char)c); return s; }

// shader -> texture (prima "map" fuori da textures/common/)
std::unordered_map<std::string, std::string> g_shader_map;
// shader con alphaFunc: solo per loro la miniatura usa la trasparenza della texture, come il gioco. La texture della
// granata Mills (Spearhead) ha l'alfa a 0 dappertutto e il suo shader non la usa: nel gioco e' opaca, nella selezione
// rapida spariva il corpo e restava la spoletta ("piccolissima", prova dell'utente 21/12/2026; tests\sh_ruota_mills2)
std::unordered_set<std::string> g_shader_alpha;
bool g_shader_map_ok = false;
void shader_map_load() {
    if (g_shader_map_ok) return;
    g_shader_map_ok = true;
    std::vector<std::string> files;
    pk3::list_files("scripts/", ".shader", files);
    for (const auto& f : files) {
        std::vector<std::string> w = tik_words(tik_text(f));
        int depth = 0;
        std::string name;
        for (size_t i = 0; i < w.size(); i++) {
            if (w[i] == "{") { depth++; continue; }
            if (w[i] == "}") { depth--; if (depth == 0) name.clear(); continue; }
            if (depth == 0) { name = lower_s(w[i]); continue; }
            if (lower_s(w[i]) == "alphafunc" && !name.empty()) g_shader_alpha.insert(name);
            if (depth == 2 && (lower_s(w[i]) == "map" || lower_s(w[i]) == "clampmap") && i + 1 < w.size() && !name.empty()) {
                std::string m = lower_s(w[i + 1]);
                if (m.rfind("textures/common/", 0) == 0 || m[0] == '$') continue;
                if (!g_shader_map.count(name)) g_shader_map[name] = m;
            }
        }
    }
    logf("mohaa: selezione armi: %d shader in %d file", (int)g_shader_map.size(), (int)files.size());
}
// .jpg dai pak con il decoder di Windows (WIC), in A8R8G8B8 dall'alto come tga_decode. Le texture nuove di Spearhead
// sono citate negli shader come .tga ma nei pak ci sono solo .jpg/.dds (il gioco ripiega da solo sul .jpg): Webley e
// fumogeno M18 restavano senza texture nella selezione rapida (tests\sh_ruota_ta1)
bool jpg_decode(const std::vector<uint8_t>& d, int& w, int& h, std::vector<uint32_t>& out) {
    if (d.size() < 4 || d[0] != 0xFF || d[1] != 0xD8) return false;
    HRESULT ci = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool ok = false;
    IWICImagingFactory* f = nullptr; IWICStream* st = nullptr; IWICBitmapDecoder* dec = nullptr;
    IWICBitmapFrameDecode* fr = nullptr; IWICFormatConverter* cv = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f))) &&
        SUCCEEDED(f->CreateStream(&st)) && SUCCEEDED(st->InitializeFromMemory((BYTE*)d.data(), (DWORD)d.size())) &&
        SUCCEEDED(f->CreateDecoderFromStream(st, nullptr, WICDecodeMetadataCacheOnDemand, &dec)) &&
        SUCCEEDED(dec->GetFrame(0, &fr)) && SUCCEEDED(f->CreateFormatConverter(&cv)) &&
        SUCCEEDED(cv->Initialize(fr, GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom))) {
        UINT uw = 0, uh = 0;
        if (SUCCEEDED(cv->GetSize(&uw, &uh)) && uw > 0 && uh > 0 && uw <= 4096 && uh <= 4096) {
            out.assign((size_t)uw * uh, 0);
            if (SUCCEEDED(cv->CopyPixels(nullptr, uw * 4, (UINT)(out.size() * 4), (BYTE*)out.data()))) { w = (int)uw; h = (int)uh; ok = true; }
        }
    }
    if (cv) cv->Release(); if (fr) fr->Release(); if (dec) dec->Release(); if (st) st->Release(); if (f) f->Release();
    if (SUCCEEDED(ci)) CoUninitialize();
    return ok;
}
bool tex_load(const std::string& shader, int& w, int& h, std::vector<uint32_t>& pix) {
    shader_map_load();
    std::string t = g_shader_map.count(lower_s(shader)) ? g_shader_map[lower_s(shader)] : "";
    std::vector<uint8_t> d;
    std::string base = t.empty() ? "" : t.substr(0, t.find_last_of('.'));
    if (base.empty()) return false;
    if (!(pk3::read_file((base + ".tga").c_str(), d) && tga_decode(d, w, h, pix)) &&
        !(pk3::read_file((base + ".jpg").c_str(), d) && jpg_decode(d, w, h, pix))) return false;
    if (!g_shader_alpha.count(lower_s(shader))) for (auto& px : pix) px |= 0xFF000000u;   // shader opaco
    while ((w > 256 || h > 256) && w >= 2 && h >= 2) {   // riduzione 2x (media di 4 punti)
        int nw = w / 2, nh = h / 2;
        std::vector<uint32_t> o((size_t)nw * nh);
        for (int y = 0; y < nh; y++)
            for (int x = 0; x < nw; x++) {
                uint32_t s[4] = {pix[(size_t)(2 * y) * w + 2 * x], pix[(size_t)(2 * y) * w + 2 * x + 1],
                                 pix[(size_t)(2 * y + 1) * w + 2 * x], pix[(size_t)(2 * y + 1) * w + 2 * x + 1]};
                uint32_t r = 0;
                for (int c = 0; c < 32; c += 8) {
                    uint32_t a = 0;
                    for (int k = 0; k < 4; k++) a += (s[k] >> c) & 255;
                    r |= (a / 4) << c;
                }
                o[(size_t)y * nw + x] = r;
            }
        pix.swap(o); w = nw; h = nh;
    }
    return true;
}

WMini& wmini_build(const std::string& tik);
WMini& wmini_get(const std::string& tik) {
    std::lock_guard<std::recursive_mutex> lk(g_wmini_mtx);
    return wmini_build(tik);
}
WMini& wmini_build(const std::string& tik) {
    auto it = g_wmini.find(tik);
    if (it != g_wmini.end()) return it->second;
    WMini& M = g_wmini[tik];
    std::vector<std::string> w = tik_words(tik_text(tik));
    std::string path, skd, skc;
    std::vector<std::pair<std::string, std::string>> shaders;   // superficie -> shader
    std::vector<std::string> hidden;
    for (size_t i = 0; i + 1 < w.size(); i++) {
        std::string k = lower_s(w[i]);
        if (k == "path" && path.empty()) path = w[i + 1];
        else if (k == "skelmodel" && skd.empty()) skd = w[i + 1];
        else if (k == "surface" && i + 3 < w.size() && lower_s(w[i + 2]) == "shader") shaders.push_back({lower_s(w[i + 1]), w[i + 3]});
        else if (k == "animations" && skc.empty() && i + 3 < w.size() && w[i + 1] == "{") {
            skc = w[i + 3];
            // blocco della prima animazione: pezzi nascosti a riposo
            if (i + 4 < w.size() && w[i + 4] == "{") {
                int dep = 0;
                for (size_t j = i + 4; j < w.size(); j++) {
                    if (w[j] == "{") dep++;
                    else if (w[j] == "}") { if (--dep == 0) break; }
                    else if (lower_s(w[j]) == "surface" && j + 2 < w.size() && w[j + 2] == "+nodraw") hidden.push_back(lower_s(w[j + 1]));
                }
            }
        }
    }
    std::vector<uint8_t> d, a;
    if (path.empty() || skd.empty() || skc.empty() || !pk3::read_file((path + "/" + skd).c_str(), d) ||
        !pk3::read_file((path + "/" + skc).c_str(), a) || d.size() < 100 || a.size() < 100 ||
        memcmp(d.data(), "SKMD", 4) != 0 || memcmp(a.data(), "SKAN", 4) != 0) {
        logf("mohaa: selezione armi: modello di %s non letto (%s / %s / %s)", tik.c_str(), path.c_str(), skd.c_str(), skc.c_str());
        return M;
    }
    auto I = [&](const std::vector<uint8_t>& b, size_t o) { int v = 0; if (o + 4 <= b.size()) memcpy(&v, &b[o], 4); return v; };
    auto F = [&](const std::vector<uint8_t>& b, size_t o) { float v = 0; if (o + 4 <= b.size()) memcpy(&v, &b[o], 4); return v; };
    // ossa
    int nB = I(d, 76), oB = I(d, 80), nS = I(d, 72), oS = I(d, 84);
    if (nB <= 0 || nB > 256 || nS <= 0 || nS > 64) return M;
    std::vector<std::string> bn(nB), bp(nB);
    {
        size_t o = (size_t)oB;
        for (int b = 0; b < nB; b++) {
            if (o + 84 > d.size()) return M;
            bn[b] = lower_s(std::string((const char*)&d[o], strnlen((const char*)&d[o], 32)));
            bp[b] = lower_s(std::string((const char*)&d[o + 32], strnlen((const char*)&d[o + 32], 32)));
            int e = I(d, o + 80);
            if (e <= 0) return M;
            o += e;
        }
    }
    // canali del primo fotogramma
    std::unordered_map<std::string, std::array<float, 4>> ch;
    {
        int nC = I(a, 36), oCN = I(a, 40), oc = I(a, 48 + 44);
        for (int c = 0; c < nC && c < 512; c++) {
            size_t no = (size_t)oCN + 32 * c, vo = (size_t)oc + 16 * c;
            if (no + 32 > a.size() || vo + 16 > a.size()) break;
            ch[lower_s(std::string((const char*)&a[no], strnlen((const char*)&a[no], 32)))] = {F(a, vo), F(a, vo + 4), F(a, vo + 8), F(a, vo + 12)};
        }
    }
    auto qconj_rot = [](const vm::Quat& q, vm::Vec3 v) { return vm::qrot(vm::Quat{-q.x, -q.y, -q.z, q.w}, v); };
    auto qmul_ = [](const vm::Quat& a_, const vm::Quat& b_) {
        return vm::Quat{a_.w * b_.x + a_.x * b_.w + a_.y * b_.z - a_.z * b_.y, a_.w * b_.y - a_.x * b_.z + a_.y * b_.w + a_.z * b_.x,
                        a_.w * b_.z + a_.x * b_.y - a_.y * b_.x + a_.z * b_.w, a_.w * b_.w - a_.x * b_.x - a_.y * b_.y - a_.z * b_.z};
    };
    std::vector<vm::Vec3> wp(nB);
    std::vector<vm::Quat> wq(nB);
    std::vector<int> done(nB, 0);
    std::function<void(int)> pose = [&](int b) {
        if (done[b]) return;
        done[b] = 1;
        auto pi = ch.find(bn[b] + " pos");
        auto ri = ch.find(bn[b] + " rot");
        vm::Vec3 p = pi != ch.end() ? vm::Vec3{pi->second[0], pi->second[1], pi->second[2]} : vm::Vec3{0, 0, 0};
        vm::Quat q = ri != ch.end() ? vm::Quat{ri->second[0], ri->second[1], ri->second[2], ri->second[3]} : vm::Quat{};
        for (int k = 0; k < nB; k++)
            if (bn[k] == bp[b] && k != b) {
                pose(k);
                p = v3add(wp[k], qconj_rot(wq[k], p));
                q = qmul_(q, wq[k]);
                break;
            }
        wp[b] = p; wq[b] = q;
    };
    for (int b = 0; b < nB; b++) pose(b);
    // superfici
    struct RawS { std::string name; std::vector<vm::Vec3> p, n; std::vector<float> uv; std::vector<int> idx; };
    std::vector<RawS> raw;
    {
        size_t o = (size_t)oS;
        for (int s = 0; s < nS; s++) {
            if (o + 100 > d.size()) return M;
            RawS r;
            r.name = lower_s(std::string((const char*)&d[o + 4], strnlen((const char*)&d[o + 4], 64)));
            int nT = I(d, o + 68), nV = I(d, o + 72), oT = I(d, o + 80), oV = I(d, o + 84), oN = I(d, o + 92);
            if (nV < 0 || nV > 65535 || nT < 0 || nT > 65535 || oN <= 0) return M;
            size_t vo = o + oV;
            for (int v = 0; v < nV; v++) {
                if (vo + 28 > d.size()) return M;
                vm::Vec3 nrm{F(d, vo), F(d, vo + 4), F(d, vo + 8)};
                float tu = F(d, vo + 12), tv = F(d, vo + 16);
                int nw = I(d, vo + 20), nm = I(d, vo + 24);
                vo += 28 + (size_t)nm * 16;
                if (nw < 1 || nw > 16 || vo + (size_t)nw * 20 > d.size()) return M;
                vm::Vec3 acc{0, 0, 0}, nacc{0, 0, 0};
                for (int k = 0; k < nw; k++) {
                    int bi = I(d, vo + 20 * k);
                    float wt = F(d, vo + 20 * k + 4);
                    vm::Vec3 off{F(d, vo + 20 * k + 8), F(d, vo + 20 * k + 12), F(d, vo + 20 * k + 16)};
                    if (bi < 0 || bi >= nB) continue;
                    acc = v3add(acc, v3scale(v3add(wp[bi], qconj_rot(wq[bi], off)), wt));
                    nacc = v3add(nacc, v3scale(qconj_rot(wq[bi], nrm), wt));
                }
                vo += (size_t)nw * 20;
                r.p.push_back(acc); r.n.push_back(nacc); r.uv.push_back(tu); r.uv.push_back(tv);
            }
            for (int t = 0; t < nT * 3; t++) {
                int k = I(d, o + oT + (size_t)t * 4);
                if (k < 0 || k >= nV) return M;
                r.idx.push_back(k);
            }
            if (std::find(hidden.begin(), hidden.end(), r.name) == hidden.end()) raw.push_back(std::move(r));
            o += oN;
        }
    }
    // orientamento
    vm::Vec3 mn{1e9f, 1e9f, 1e9f}, mx{-1e9f, -1e9f, -1e9f};
    for (auto& r : raw)
        for (auto& p : r.p) {
            mn = {(std::min)(mn.x, p.x), (std::min)(mn.y, p.y), (std::min)(mn.z, p.z)};
            mx = {(std::max)(mx.x, p.x), (std::max)(mx.y, p.y), (std::max)(mx.z, p.z)};
        }
    if (raw.empty() || mx.x < mn.x) return M;
    vm::Vec3 c = v3scale(v3add(mn, mx), 0.5f), ext = v3sub(mx, mn);
    float e3[3] = {ext.x, ext.y, ext.z};
    int ord[3] = {0, 1, 2};
    std::sort(ord, ord + 3, [&](int x, int y) { return e3[x] > e3[y]; });
    auto axis = [](int k) { return vm::Vec3{k == 0 ? 1.0f : 0, k == 1 ? 1.0f : 0, k == 2 ? 1.0f : 0}; };
    vm::Vec3 Fa = axis(ord[0]), e1 = axis(ord[1]), e2 = v3cross(Fa, e1);
    double M2[3] = {0, 0, 0};   // xx, xy, yy attorno alla canna (area dei triangoli)
    for (auto& r : raw)
        for (size_t t = 0; t + 2 < r.idx.size(); t += 3) {
            vm::Vec3 A_ = r.p[r.idx[t]], B_ = r.p[r.idx[t + 1]], C_ = r.p[r.idx[t + 2]];
            float ar = 0.5f * v3len(v3cross(v3sub(B_, A_), v3sub(C_, A_)));
            for (const vm::Vec3* g : {&A_, &B_, &C_}) {
                vm::Vec3 q = v3sub(*g, c);
                double x = dot(q, e1), y = dot(q, e2);
                M2[0] += ar * x * x; M2[1] += ar * x * y; M2[2] += ar * y * y;
            }
        }
    double th = 0.5 * atan2(2 * M2[1], M2[0] - M2[2]);   // direzione di massima estensione
    vm::Vec3 Ua = v3add(v3scale(e1, (float)cos(th)), v3scale(e2, (float)sin(th)));
    float fmin = 1e9f, fmax = -1e9f;
    for (auto& r : raw) for (auto& p : r.p) { float f = dot(v3sub(p, c), Fa); fmin = (std::min)(fmin, f); fmax = (std::max)(fmax, f); }
    float L = fmax - fmin;
    auto uspan = [&](bool hi, float& lo_, float& hi_) {
        lo_ = 1e9f; hi_ = -1e9f;
        for (auto& r : raw) for (auto& p : r.p) {
            vm::Vec3 q = v3sub(p, c);
            float f = dot(q, Fa), u = dot(q, Ua);
            if (hi ? f > fmax - 0.15f * L : f < fmin + 0.15f * L) { lo_ = (std::min)(lo_, u); hi_ = (std::max)(hi_, u); }
        }
    };
    float al, ah, bl, bh;
    uspan(true, al, ah); uspan(false, bl, bh);
    if (ah - al > bh - bl) { Fa = v3scale(Fa, -1); std::swap(al, bl); std::swap(ah, bh); }   // bocca = estremita' piu' sottile
    float ub = 0.5f * (al + ah), umin = 1e9f, umax = -1e9f;
    for (auto& r : raw) for (auto& p : r.p) { float u = dot(v3sub(p, c), Ua); umin = (std::min)(umin, u); umax = (std::max)(umax, u); }
    if (umax - ub > ub - umin) Ua = v3scale(Ua, -1);   // impugnatura / caricatore / calcio sotto la canna
    vm::Vec3 Ra = v3cross(Fa, Ua);
    M.len = L;
    for (auto& r : raw) {
        WMini::Surf S;
        std::string sh;
        for (auto& p : shaders) {   // "surface gun* shader MP40", "surface all shader ..."
            const std::string& k = p.first;
            bool m = k == r.name || k == "all" || (!k.empty() && k.back() == '*' && r.name.compare(0, k.size() - 1, k, 0, k.size() - 1) == 0);
            if (m && sh.empty()) sh = p.second;
        }
        if (!sh.empty() && !tex_load(sh, S.tw, S.th, S.pix)) S.tw = S.th = 0;
        if (S.tw == 0 && r.name != "lens") logf("mohaa: selezione armi: %s pezzo %s senza texture (shader '%s')", tik.c_str(), r.name.c_str(), sh.c_str());
        for (int k : r.idx) {
            vm::Vec3 q = v3sub(r.p[k], c), n = r.n[k];
            S.tri.push_back(WMini::V{dot(q, Fa), dot(q, Ua), dot(q, Ra), dot(n, Fa), dot(n, Ua), dot(n, Ra), r.uv[2 * k], r.uv[2 * k + 1]});
        }
        M.surf.push_back(std::move(S));
    }
    M.ok = true;
    logf("mohaa: selezione armi: modello %s (%d pezzi, %d nascosti, lungo %.0f cm)", tik.c_str(), (int)M.surf.size(), (int)hidden.size(), L);
    return M;
}

struct WheelItem { std::string name, tik, type; bool active = false; };
struct Wheel {
    bool open = false;
    std::vector<WheelItem> items;
    vm::Vec3 c, rt, up, n;            // centro e assi del poligono (spazio delle mani, metri)
    float R = 0.15f;
    float k = 1;                       // scala di dischi e miniature (meno di 1 col poligono grande della calibrazione)
    int hot = -1;                      // miniatura sotto la mano
    bool grip_prev = false, swallow_grip = false;
    int opened_frame = 0;
    bool have_ref = false;             // riferimento del visore all'apertura (o all'ultimo aggiornamento)
    float ref_yaw = 0, ref_pos[3] = {0, 0, 0};
} WH;

// Il poligono e' nello spazio ricentrato (quello delle mani): un ricentro (secondo ricentro ~1 s dopo il caricamento o
// la ripartenza dopo la morte) o uno spostamento dei passi veri cambiano quello spazio e il poligono si spostava
// rispetto alla mano vera (utente 16/12: "appena rinato il poligono appare e dopo un attimo si sposta"). Qui lo si
// riporta dove era nello spazio del visore.
void wheel_follow_ref() {
    float y1, p1[3];
    if (!st::reference(y1, p1)) return;
    if (!WH.have_ref) { WH.have_ref = true; WH.ref_yaw = y1; memcpy(WH.ref_pos, p1, sizeof p1); return; }
    if (y1 == WH.ref_yaw && p1[0] == WH.ref_pos[0] && p1[1] == WH.ref_pos[1] && p1[2] == WH.ref_pos[2]) return;
    vm::Quat q0 = vm::quat_axis(0, 1, 0, WH.ref_yaw), q1i = vm::quat_axis(0, 1, 0, -y1);
    vm::Vec3 raw = vm::qrot(q0, WH.c);
    raw = vm::Vec3{raw.x + WH.ref_pos[0] - p1[0], raw.y + WH.ref_pos[1] - p1[1], raw.z + WH.ref_pos[2] - p1[2]};
    vm::Vec3 c1 = vm::qrot(q1i, raw);
    static int n = 0;
    if (n++ < 40) logf("mohaa: selezione armi: riferimento del visore cambiato (%.1f cm, %.1f gradi): poligono rimesso dov'era",
                       v3len(v3sub(c1, WH.c)) * 100, (y1 - WH.ref_yaw) * DEG);
    WH.c = c1;
    WH.rt = vm::qrot(q1i, vm::qrot(q0, WH.rt));
    WH.up = vm::qrot(q1i, vm::qrot(q0, WH.up));
    WH.n = vm::qrot(q1i, vm::qrot(q0, WH.n));
    WH.ref_yaw = y1;
    memcpy(WH.ref_pos, p1, sizeof p1);
}

// memoria leggibile (VirtualQuery): per non leggere puntatori a caso. La lettura protetta da __try non rompe niente,
// ma ogni volta il gestore delle eccezioni la scrive nel log come errore
bool mem_readable(const void* p, size_t n) {
    if ((uintptr_t)p < 0x10000) return false;
    MEMORY_BASIC_INFORMATION mi;
    if (!VirtualQuery(p, &mi, sizeof mi) || mi.State != MEM_COMMIT) return false;
    if (mi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;
    if (!(mi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                        PAGE_EXECUTE_WRITECOPY)))
        return false;
    return (const BYTE*)p + n <= (const BYTE*)mi.BaseAddress + mi.RegionSize;
}
// copia di una str del gioco (puntatore a strdata con char* in testa) in b; false = non leggibile
// (puntatori controllati prima: poco prima della scena della collinetta di t2l2 tra le entita' col giocatore come
// proprietario ce n'e' una che non e' un'arma, e il campo +0x58 non e' una str: 8 errori di lettura nel log a ogni
// partita, opengl32.DLL+0x6255D da read_inventory, sessioni dell'utente 25/12)
bool game_cstr(const BYTE* e, int off, char* b, int n) {
    b[0] = 0;
    __try {
        if (!mem_readable(e + off, sizeof(void*))) return false;
        const BYTE* sd = *(const BYTE* const*)(e + off);
        if (!sd || !mem_readable(sd, sizeof(void*))) return false;
        const char* t = *(const char* const*)sd;
        if (!t || !mem_readable(t, 1)) return false;
        int k = 0;
        while (k < n - 1 && t[k]) { b[k] = t[k]; k++; }
        b[k] = 0;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { b[0] = 0; return false; }
}
// prova (PCVR_SHINV_LOG, Spearhead): armi del giocatore. Per ogni entita' con modello (+0x58) models/weapons/ o
// models/items/: dove compare il puntatore al giocatore e le str leggibili; nel giocatore, dove compare ciascuna
bool sh_printable(const char* b) { int n = 0; for (; b[n]; n++) if (b[n] < 32 || b[n] > 126) return false; return n >= 2 && n < 60; }
bool sh_inv_frame() {
    char fr[16]; sprintf(fr, "%d", g_frame_no);
    std::string lst = std::string(",") + getenv("PCVR_SHINV_LOG") + ",";
    return lst.find(std::string(",") + fr + ",") != std::string::npos;
}
void sh_inv_probe() {
    static int cnt = 0;
    (void)cnt;
    if (!eng::is_spearhead()) return;
    if (!sh_inv_frame()) return;   // ai fotogrammi indicati (es. 1900,2300)
    HMODULE gm = GetModuleHandleA("gamex86.dll");
    if (!gm) return;
    const BYTE* gl = (const BYTE*)gm + 0x250370;
    const BYTE* ge = nullptr; int sz = 0, n = 0; const BYTE* pl = nullptr;
    __try {
        ge = *(const BYTE* const*)(gl + 0x90); sz = *(const int*)(gl + 0x94); n = *(const int*)(gl + 0x98);
        if (!ge || sz != 0x364 || n < 2 || n > 4096) return;
        pl = *(const BYTE* const*)(ge + 0x308);
    } __except (EXCEPTION_EXECUTE_HANDLER) { return; }
    if (!pl) return;
    {   // occhi del soldato (AA Player+0x708): vettori nel giocatore vicini alla telecamera del gioco
        vm::Vec3 c = cam_pos(g_view);
        char q[600]; int qk = 0;
        for (int j = 0; j < 0x1400 && qk < 560; j += 4) {
            float f[3];
            __try { memcpy(f, pl + j, sizeof f); } __except (EXCEPTION_EXECUTE_HANDLER) { break; }
            if (fabsf(f[0] - c.x) < 3 && fabsf(f[1] - c.y) < 3 && fabsf(f[2] - c.z) < 12)
                qk += sprintf(q + qk, " +%X=%.1f %.1f %.1f", j, f[0], f[1], f[2]);
        }
        logf("mohaa: (prova sh) telecamera %.1f %.1f %.1f; nel giocatore vicino:%s", c.x, c.y, c.z, qk ? q : " -");
    }
    for (int i = 1; i < n; i++) {
        const BYTE* e = nullptr;
        __try { e = *(const BYTE* const*)(ge + (size_t)i * sz + 0x308); } __except (EXCEPTION_EXECUTE_HANDLER) { continue; }
        if (!e) continue;
        char m[128];
        if (!game_cstr(e, 0x58, m, sizeof m)) continue;
        if (_strnicmp(m, "models/weapons/", 15) && _strnicmp(m, "models/items/", 13)) continue;
        char b[900]; int k = 0;
        for (int j = 0; j < 0x900 && k < 850; j += 4) {
            const BYTE* v = nullptr;
            __try { v = *(const BYTE* const*)(e + j); } __except (EXCEPTION_EXECUTE_HANDLER) { break; }
            if (v == pl) { k += sprintf(b + k, " +%X=GIOCATORE", j); continue; }
            char t[64];
            if (j != 0x58 && game_cstr(e, j, t, sizeof t) && sh_printable(t)) k += sprintf(b + k, " +%X='%s'", j, t);
        }
        char q[200]; int qk = 0;
        for (int j = 0; j < 0x1400 && qk < 180; j += 4) {
            const BYTE* v = nullptr;
            __try { v = *(const BYTE* const*)(pl + j); } __except (EXCEPTION_EXECUTE_HANDLER) { break; }
            if (v == e) qk += sprintf(q + qk, " +%X", j);
        }
        logf("mohaa: (prova sh) entita' %d %s tabella +%X:%s; nel giocatore a:%s", i, m, (unsigned)(*(const uintptr_t*)e - (uintptr_t)gm),
             b, qk ? q : " -");
    }
}

// Campi dell'inventario nei due gamex86. Spearhead (tests\sh_inv1, sh_inv3: cambiando arma con use): globals RVA
// 0x250370, proprietario Item+0x418, nome +0x430, tipo +0x528, arma in mano Player+0x40C (+0x464 = l'arma di prima);
// modello +0x58 come in AA. Prima in Spearhead la selezione rapida diceva "nessuna arma trovata".
struct InvOffs { uintptr_t globals; int owner, name, type, active; };
const InvOffs INV_AA = {0x215718, 0x3F0, 0x408, 0x4D4, 0x3E8};
const InvOffs INV_SH = {0x250370, 0x418, 0x430, 0x528, 0x40C};
const InvOffs& inv_offs() { return eng::is_spearhead() ? INV_SH : INV_AA; }
uintptr_t inv_globals() { return inv_offs().globals; }
int inv_raw(const BYTE* out[64], const BYTE** act);
// firma della tabella dal modello dell'arma in mano nel gioco (per varianti del modello non ancora viste); al massimo
// una lettura ogni 15 fotogrammi
// changed: fotogramma (prudente: 15 prima della lettura) in cui il modello dell'arma in mano e' cambiato l'ultima volta
int sig_from_active_model(int* changed, bool fresh) {
    static int last = -100, cached = 0, ch = -1000000;
    static char prev[128] = "";
    if (changed) *changed = ch;
    if (!fresh && g_frame_no - last < 15) return cached;
    last = g_frame_no; cached = 0;
    const BYTE* ents[64]; const BYTE* act = nullptr;
    if (inv_raw(ents, &act) < 0 || !act) return 0;
    char m[128];
    if (!game_cstr(act, 0x58, m, sizeof m)) return 0;
    if (strcmp(m, prev)) { strcpy_s(prev, m); ch = g_frame_no - 15; if (changed) *changed = ch; }
    // nomi che iniziano cosi' (le granate hanno varianti _sp, _start). Con meno dettaglio nelle opzioni del gioco i
    // modelli hanno altri vertici: Springfield 1147 invece di 1080 (issue 3 su GitHub, Quest 3 con Virtual Desktop:
    // cannocchiale mai attivo, "won't zoom"), Thompson 967 invece di 797
    static const struct { const char* model; int sig; } K[] = {
        {"models/weapons/mp40.tik", 1019}, {"models/weapons/m1_garand.tik", 834}, {"models/weapons/colt45.tik", 629},
        {"models/weapons/springfield.tik", 1080}, {"models/weapons/kar98sniper.tik", 1315},
        {"models/weapons/thompsonsmg.tik", 797}, {"models/weapons/mp44.tik", 1035},
        {"models/weapons/silencedpistol.tik", 646}, {"models/weapons/m2frag_grenade", 549},
        {"models/weapons/steilhandgranate", 238},
        // Spearhead (tests\sh_bomba1)
        {"models/weapons/m18_smoke_grenade", 652}, {"models/weapons/mills_grenade", 715},
        {"models/weapons/webley_revolver", 827}, {"models/weapons/g43", 994},
        {"models/weapons/svt_rifle", 856}};
    for (auto& k : K) if (!_strnicmp(m, k.model, strlen(k.model))) { cached = k.sig; break; }
    return cached;
}
// prova (PCVR_INV_NAMES): nomi e modelli degli oggetti del giocatore, ogni 300 fotogrammi (AA e Spearhead)
void inv_names_probe() {
    static const bool on = (getenv)("PCVR_INV_NAMES") != nullptr;
    static int cnt = 0;
    if (!on || cnt++ % 300) return;
    const BYTE* ents[64]; const BYTE* act = nullptr;
    int n = inv_raw(ents, &act);
    for (int i = 0; i < n; i++) {
        char nm[64] = "", md[128] = "";
        game_cstr(ents[i], inv_offs().name, nm, sizeof nm);
        game_cstr(ents[i], 0x58, md, sizeof md);
        logf("mohaa: (prova) oggetto del giocatore: '%s' %s%s", nm, md, ents[i] == act ? " (in mano)" : "");
    }
}
// prova (PCVR_INV_BAD): entita' col giocatore come proprietario e il modello (+0x58) non leggibile. Una volta per
// entita': numero, tabella virtuale (scostamento in gamex86), posizione, e le str leggibili nei primi 0x600 byte
void inv_bad_probe() {
    static const bool on = (getenv)("PCVR_INV_BAD") != nullptr;
    if (!on) return;
    HMODULE gm = GetModuleHandleA("gamex86.dll");
    if (!gm) return;
    const InvOffs& io = inv_offs();
    const BYTE* gl = (const BYTE*)gm + io.globals;
    static const BYTE* seen[32]; static int ns = 0;
    __try {
        const BYTE* ge = *(const BYTE* const*)(gl + 0x90);
        int sz = *(const int*)(gl + 0x94), n = *(const int*)(gl + 0x98);
        if (!ge || sz != 0x364 || n < 2 || n > 4096) return;
        const BYTE* pl = *(const BYTE* const*)(ge + 0x308);
        if (!pl) return;
        for (int i = 1; i < n; i++) {
            const BYTE* e = *(const BYTE* const*)(ge + (size_t)i * sz + 0x308);
            if (!e || !mem_readable(e, 0x600) || *(const BYTE* const*)(e + io.owner) != pl) continue;
            char m[128], nm[64], ty[64];
            bool okm = game_cstr(e, 0x58, m, sizeof m), okn = game_cstr(e, io.name, nm, sizeof nm),
                 okt = game_cstr(e, io.type, ty, sizeof ty);
            if (okm && okn && okt) continue;
            bool old = false;
            for (int k = 0; k < ns; k++) old = old || seen[k] == e;
            if (old || ns >= 32) continue;
            seen[ns++] = e;
            uintptr_t vt = *(const uintptr_t*)e;
            const float* o = (const float*)(e + 0x14);
            logf("mohaa: (prova) oggetto del giocatore non leggibile: entita' %d %p, tabella gamex86+%X, modello %s '%s' (%p), "
                 "nome %s '%s' (%p), tipo %s '%s' (%p), a %.0f %.0f %.0f, fotogramma %d",
                 i, e, (unsigned)(vt - (uintptr_t)gm), okm ? "ok" : "NO", m, *(const void* const*)(e + 0x58), okn ? "ok" : "NO",
                 nm, *(const void* const*)(e + io.name), okt ? "ok" : "NO", ty, *(const void* const*)(e + io.type), o[0], o[1],
                 o[2], g_frame_no);
            for (int off = 4; off < 0x600; off += 4) {
                char s[128];
                if (game_cstr(e, off, s, sizeof s) && sh_printable(s)) logf("mohaa: (prova)   +0x%X '%s'", off, s);
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { return; }
}
// salute dei mezzi vicini (Spearhead, Entity +0x18C: 400 il semicingolato di t2l2, sh_veic9) e del giocatore: ogni
// cambio nel registro, con il grilletto. Per capire se la .30 della jeep li danneggia (l'utente 25/12: "a volte lo
// colpisco, in un'altra partita lo avevo distrutto"). Al massimo 300 righe
void veh_health_watch() {
    if (!eng::is_spearhead() || !mg_mounted()) return;
    HMODULE gm = GetModuleHandleA("gamex86.dll");
    if (!gm) return;
    static int lines = 0;
    if (lines >= 300) return;
    static int ids[16]; static float hp[16]; static int nh = 0;
    static bool once = false;
    __try {
        const BYTE* gl = (const BYTE*)gm + inv_offs().globals;
        const BYTE* ge = *(const BYTE* const*)(gl + 0x90);
        int sz = *(const int*)(gl + 0x94), n = *(const int*)(gl + 0x98);
        if (!ge || sz != 0x364 || n < 2 || n > 4096) return;
        const BYTE* pl = *(const BYTE* const*)(ge + 0x308);
        if (!pl) return;
        if (!once) { once = true; logf("mohaa: salute (+0x18C): giocatore %.1f", *(const float*)(pl + 0x18C)); }
        const float* po = (const float*)(pl + 0x14);
        float upm = cfg().vr_units_per_meter;
        for (int i = 1; i < n; i++) {
            const BYTE* e = *(const BYTE* const*)(ge + (size_t)i * sz + 0x308);
            if (!e || !mem_readable(e, 0x190)) continue;
            const float* o = (const float*)(e + 0x14);
            float dx = o[0] - po[0], dy = o[1] - po[1], dz = o[2] - po[2];
            float d = sqrtf(dx * dx + dy * dy + dz * dz);
            if (d < 150 || d > 80 * upm) continue;
            char m[96];
            if (!game_cstr(e, 0x58, m, sizeof m) || !strstr(m, "vehicles/")) continue;
            float h = *(const float*)(e + 0x18C);
            int k = 0;
            while (k < nh && ids[k] != i) k++;
            if (k == nh) { if (nh < 16) { ids[nh] = i; hp[nh] = h; nh++; } continue; }
            if (h != hp[k]) {
                char tn[64] = "";
                game_cstr(e, 0x34, tn, sizeof tn);
                logf("mohaa: salute del mezzo %d '%s' (%s) a %.1f m: %.1f -> %.1f, grilletto %s", i, tn, m, d / upm, hp[k], h,
                     g_hand[1].trigger > 0.5f ? "premuto" : "no");
                hp[k] = h; lines++;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}
// entita' con proprietario il giocatore (al massimo 64) e arma in mano
int inv_raw(const BYTE* out[64], const BYTE** act) {
    HMODULE gm = GetModuleHandleA("gamex86.dll");
    if (!gm) return -1;
    const InvOffs& io = inv_offs();
    const BYTE* gl = (const BYTE*)gm + io.globals;
    int m = 0;
    __try {
        const BYTE* ge = *(const BYTE* const*)(gl + 0x90);
        int sz = *(const int*)(gl + 0x94), n = *(const int*)(gl + 0x98);
        if (!ge || sz != 0x364 || n < 2 || n > 4096) return -1;
        const BYTE* pl = *(const BYTE* const*)(ge + 0x308);
        if (!pl) return -1;
        *act = *(const BYTE* const*)(pl + io.active);
        for (int i = 1; i < n && m < 64; i++) {
            const BYTE* e = *(const BYTE* const*)(ge + (size_t)i * sz + 0x308);
            if (e && *(const BYTE* const*)(e + io.owner) == pl) out[m++] = e;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
    return m;
}
// prova (PCVR_TANK_LOG): carro armato di m5l2a. Ogni 90 fotogrammi: arma attiva, VehicleTurretGun (proprietario,
// mezzo, direzione voluta) e, la prima volta, le entita' vicine che contengono il puntatore del giocatore
void tank_probe() {
    static int nf = 0;
    if (nf++ % 90 != 0) return;
    HMODULE gm = GetModuleHandleA("gamex86.dll");
    if (!gm) return;
    uintptr_t vvt = (uintptr_t)gm + 0x1A27E8;
    const BYTE* gl = (const BYTE*)gm + 0x215718;
    static bool scanned = false;
    __try {
        const BYTE* ge = *(const BYTE* const*)(gl + 0x90);
        int sz = *(const int*)(gl + 0x94), n = *(const int*)(gl + 0x98);
        if (!ge || sz != 0x364 || n <= 1 || n > 4096) return;
        const BYTE* pl = *(const BYTE* const*)(ge + 0x308);
        if (!pl) return;
        const float* po = (const float*)(pl + 0x14);
        const BYTE* ents[64]; const BYTE* act = nullptr;
        char an[64] = "", at[64] = "";
        if (inv_raw(ents, &act) >= 0 && act) { game_cstr(act, 0x408, an, sizeof an); game_cstr(act, 0x4D4, at, sizeof at); }
        logf("mohaa: (carro) giocatore %p a %.0f %.0f %.0f, angoli %.1f %.1f; arma attiva %p '%s' '%s' (tabella +%X)", pl, po[0], po[1], po[2],
             ((const float*)(pl + 0x20))[0], ((const float*)(pl + 0x20))[1], act, an, at, act ? (unsigned)(*(const uintptr_t*)act - (uintptr_t)gm) : 0);
        for (int i = 1; i < n; i++) {
            const BYTE* e = *(const BYTE* const*)(ge + (size_t)i * sz + 0x308);
            if (!e) continue;
            uintptr_t evt = *(const uintptr_t*)e;
            const float* o = (const float*)(e + 0x14);
            const float* a = (const float*)(e + 0x20);
            float dx = o[0] - po[0], dy = o[1] - po[1], dz = o[2] - po[2];
            float d = sqrtf(dx * dx + dy * dy + dz * dz);
            if (evt == vvt && d < 600) {
                logf("mohaa: (carro)   VehicleTurretGun %d %p a %.0f unita': angoli %.1f %.1f %.1f, proprietario %p, mezzo %p, voluta %.1f %.1f, ultima vista %.1f %.1f, limiti %.0f %.0f %.0f %.0f",
                     i, e, d, a[0], a[1], a[2], *(const void* const*)(e + 0x3F0), *(const void* const*)(e + 0x7AC),
                     *(const float*)(e + 0x68C), *(const float*)(e + 0x690), *(const float*)(e + 0x698), *(const float*)(e + 0x69C),
                     *(const float*)(e + 0x6AC), *(const float*)(e + 0x6B0), *(const float*)(e + 0x6B4), *(const float*)(e + 0x6B8));
            }
            if (!scanned && d < 600 && e != pl) {
                MEMORY_BASIC_INFORMATION mi;
                if (!VirtualQuery(e, &mi, sizeof mi)) continue;
                size_t lim = (size_t)((const BYTE*)mi.BaseAddress + mi.RegionSize - e);
                if (lim > 0x1000) lim = 0x1000;
                char b[300]; int k = 0;
                for (size_t j = 0; j + 4 <= lim && k < 250; j += 4)
                    if (*(const BYTE* const*)(e + j) == pl) k += sprintf(b + k, " +%X", (unsigned)j);
                logf("mohaa: (carro)   entita' %d %p tabella +%X a %.0f unita' (%.0f %.0f %.0f), angoli %.1f %.1f %.1f; giocatore in:%s", i, e,
                     (unsigned)(evt - (uintptr_t)gm), d, o[0], o[1], o[2], a[0], a[1], a[2], k ? b : " -");
                if (k) {   // e il giocatore punta a lei?
                    char c[300]; int q = 0;
                    for (int j = 0; j < 0x1000 && q < 250; j += 4)
                        if (*(const BYTE* const*)(pl + j) == e) q += sprintf(c + q, " +%X", j);
                    logf("mohaa: (carro)     il giocatore la punta in:%s", q ? c : " -");
                }
            }
        }
        scanned = true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { logf("mohaa: (carro) lettura fallita"); }
}
// prova (PCVR_WPN_DIFF): byte dell'arma in mano che cambiano da un fotogramma all'altro (cerca colpi nel caricatore
// e "deve ricaricare")
void wpn_diff_probe() {
    static BYTE prev[0x1000];
    static const BYTE* pw = nullptr;
    const BYTE* ents[64];
    const BYTE* act = nullptr;
    if (inv_raw(ents, &act) < 0 || !act) return;
    BYTE cur[0x1000] = {};
    MEMORY_BASIC_INFORMATION mi;
    if (!VirtualQuery(act, &mi, sizeof mi)) return;
    size_t lim = (size_t)((const BYTE*)mi.BaseAddress + mi.RegionSize - act);
    if (lim > sizeof cur) lim = sizeof cur;
    __try { memcpy(cur, act, lim); } __except (EXCEPTION_EXECUTE_HANDLER) { return; }
    if (act == pw) {
        char b[1500]; int k = 0;
        for (int j = 0x80; j < 0x1000 && k < 1400; j += 4) {
            int a = *(int*)(prev + j), c = *(int*)(cur + j);
            if (a != c && a >= -1 && a < 1000 && c >= -1 && c < 1000) k += sprintf(b + k, " %X:%d>%d", j, a, c);
        }
        if (k) logf("mohaa: (prova) arma %p cambia:%s", act, b);
    }
    memcpy(prev, cur, sizeof cur); pw = act;
}
bool read_inventory(std::vector<WheelItem>& out) {
    const BYTE* ents[64];
    const BYTE* act = nullptr;
    int m = inv_raw(ents, &act);
    if (m < 0) return false;
    for (int i = 0; i < m; i++) {
        char b[128];
        WheelItem it;
        if (!game_cstr(ents[i], 0x58, b, sizeof(b))) continue;
        it.tik = lower_s(b);
        // armi, il binocolo (oggetto dell'inventario, models/items/binoculars.tik: mancava, richiesta dell'utente 15/12)
        // e i documenti (models/items/papers.tik, papers2.tik: "Papers", InventoryItem; richiesta dell'utente 16/12)
        if (it.tik.rfind("models/weapons/", 0) != 0 && it.tik != "models/items/binoculars.tik" &&
            it.tik.rfind("models/items/papers", 0) != 0)
            continue;
        game_cstr(ents[i], inv_offs().name, b, sizeof(b)); it.name = b;
        game_cstr(ents[i], inv_offs().type, b, sizeof(b)); it.type = lower_s(b);
        it.active = ents[i] == act;
        if (it.name.empty()) continue;
        // stesso nome due volte (m2l2a: steilhandgranate_start.tik e steilhandgranate.tik, "Stielhandgranate"): la ruota
        // sceglie col nome (use "..."), quindi una voce sola
        bool dup = false;
        for (WheelItem& o : out)
            if (o.name == it.name) { o.active = o.active || it.active; dup = true; break; }
        if (!dup) out.push_back(it);
    }
    return true;
}

// sessione di calibrazione: l'M1 Garand in mano (o la prima arma che non sia una granata), col nome dell'inventario
// come la selezione armi; false se l'inventario non si legge ancora
bool calib_equip_weapon() {
    std::vector<WheelItem> it;
    if (!read_inventory(it) || it.empty()) return false;
    const WheelItem* pick = nullptr;
    for (auto& w : it) if (w.tik.find("m1_garand") != std::string::npos) { pick = &w; break; }
    if (!pick)
        for (auto& w : it)
            if (w.tik.rfind("models/weapons/", 0) == 0 && w.tik.find("grenade") == std::string::npos &&
                w.tik.find("granate") == std::string::npos) { pick = &w; break; }
    if (!pick) return false;
    std::string cmd = "use \"" + pick->name + "\"";
    eng::cmd(cmd.c_str());
    logf("mohaa: calibrazione: arma in mano all'inizio (%s): braccia e mani visibili", cmd.c_str());
    return true;
}

// arma in mano di tipo "pistol" (Weapon+0x4D4), una lettura per fotogramma
bool pistol_in_hand_now() {
    static int frame = -1;
    static bool r = false;
    if (frame == g_frame_no) return r;
    frame = g_frame_no;
    r = false;
    const BYTE* ents[64];
    const BYTE* act = nullptr;
    if (inv_raw(ents, &act) < 0 || !act) return false;
    char b[32];
    if (game_cstr(act, inv_offs().type, b, sizeof(b))) r = _stricmp(b, "pistol") == 0;
    static int was = -1;
    if ((int)r != was) { logf("mohaa: pistola in mano: %s", r ? "si' (braccio sinistro nascosto)" : "no"); was = r; }
    return r;
}
void wheel_close(const char* why) {
    if (!WH.open) return;
    WH.open = false;
    logf("mohaa: selezione armi chiusa (%s)", why);
}
void wheel_toggle() {
    if (WH.open) return;
    if (!A.active || !g_hand_ok[1]) return;
    std::vector<WheelItem> it;
    if (!read_inventory(it) || it.empty()) { logf("mohaa: selezione armi: nessuna arma trovata"); return; }
    static const char* order[] = {"pistol", "rifle", "smg", "mg", "shotgun", "heavy", "grenade"};
    auto rank = [&](const WheelItem& x) { for (int k = 0; k < 7; k++) if (x.type == order[k]) return k; return 7; };
    std::stable_sort(it.begin(), it.end(), [&](const WheelItem& x, const WheelItem& y) { return rank(x) < rank(y); });
    // piano perpendicolare alla mano (richiesta dell'utente): normale = avanti della mano, centro poco davanti; su =
    // la verticale del mondo sul piano (miniature diritte), quella della mano se la mano punta in su o in giu'
    const st::HandInfo& h = g_hand[1];
    vm::Quat hqq{h.q[0], h.q[1], h.q[2], h.q[3]};
    vm::Vec3 hand{h.p[0], h.p[1], h.p[2]};
    // avanti = la canna (come il laser): l'avanti del controller e' inclinato di ~45 gradi rispetto all'arma e il
    // poligono usciva storto, miniature viste di taglio (tests\ruota5)
    vm::Vec3 fwd = v3norm(vm::qrot(hqq, {0, 0, 1}));
    {
        vm::Vec3 bo, bd;
        barrel_ray(bo, bd, nullptr);
        if (v3len(bd) > 0.5f) fwd = v3norm(bd);
    }
    WH.c = v3add(hand, v3scale(fwd, 0.05f));
    WH.n = v3scale(fwd, -1);                           // verso chi guarda
    vm::Vec3 wup{0, 1, 0};
    WH.up = v3sub(wup, v3scale(WH.n, dot(wup, WH.n)));
    if (v3len(WH.up) < 0.3f) {
        vm::Vec3 hu = vm::qrot(hqq, {0, 1, 0});
        WH.up = v3sub(hu, v3scale(WH.n, dot(hu, WH.n)));
    }
    WH.up = v3norm(WH.up);
    WH.rt = v3cross(WH.n, WH.up);   // destra vista da dietro la mano (con up x n era a sinistra: tests\ruota1)
    WH.items = it;
    WH.R = it.size() <= 4 ? 0.14f : 0.16f;
    WH.k = 1;
    // molte armi (calibrazione con give all: ~20, "sara' un mega poligono"): poligono piu' grande con 13 cm fra un
    // vertice e l'altro, dischi e miniature all'80%. Con le armi di una partita (fino a 7-8) resta com'era
    {
        const float step = 0.13f, n = (float)it.size();
        float R = n * step / 6.2831853f;
        if (R > WH.R) { WH.R = R; WH.k = 0.8f; }
    }
    WH.hot = -1;
    WH.open = true;
    WH.opened_frame = g_frame_no;
    WH.have_ref = st::reference(WH.ref_yaw, WH.ref_pos);
    std::string list;
    for (auto& x : it) { if (!list.empty()) list += ", "; list += x.name; if (x.active) list += " (in mano)"; }
    logf("mohaa: selezione armi aperta: %d armi: %s", (int)it.size(), list.c_str());
    logf("mohaa: selezione armi: centro %.3f %.3f %.3f, destra %.2f %.2f %.2f, su %.2f %.2f %.2f, raggio %.2f m", WH.c.x, WH.c.y, WH.c.z,
         WH.rt.x, WH.rt.y, WH.rt.z, WH.up.x, WH.up.y, WH.up.z, WH.R);
    for (auto& x : it) wmini_get(x.tik);
}
vm::Vec3 wheel_vertex(int k) {
    int n = (int)WH.items.size();
    float a = 1.5707963f - 6.2831853f * k / (std::max)(1, n);   // il primo in alto, poi in senso orario
    return v3add(WH.c, v3add(v3scale(WH.rt, cosf(a) * WH.R), v3scale(WH.up, sinf(a) * WH.R)));
}
// dagli input (update_controls): mano vicina, presa con l'impugnatura destra. true = impugnatura usata qui
// dagli input (update_controls): miniatura sotto la mano. L'impugnatura resta al gioco (si sceglie rilasciando la
// levetta, richiesta dell'utente); false = impugnatura non usata qui
bool wheel_update(bool grip) {
    (void)grip;
    if (!WH.open) return false;
    if (!A.active || !g_hand_ok[1] || A.frames_2d > 0) { wheel_close("gioco non in 3D"); return false; }
    wheel_follow_ref();
    vm::Vec3 hand{g_hand[1].p[0], g_hand[1].p[1], g_hand[1].p[2]};
    if (v3len(v3sub(hand, WH.c)) > (std::max)(0.6f, WH.R + 0.3f)) { wheel_close("mano lontana"); return false; }
    // presa piu' permissiva (richiesta dell'utente 29/12): al posto della sfera di 7,5 cm attorno al disco, una scatola
    // invisibile centrata sul disco: nel piano del poligono larga fino a meta' della distanza dalle armi vicine (almeno
    // 7,5 cm, al massimo 10 cm per lato dal centro, con la scala dei dischi), profonda 15 cm davanti e dietro al
    // poligono. Fra le scatole che contengono la mano vince il disco piu' vicino nel piano
    int n = (int)WH.items.size();
    float half = 0.10f * WH.k;
    if (n >= 2) half = (std::min)(half, (std::max)(0.075f * WH.k, WH.R * sinf(3.1415927f / n)));
    const float depth = 0.15f;
    int best = -1;
    float bd = 1e9f;
    for (int k = 0; k < n; k++) {
        vm::Vec3 d = v3sub(hand, wheel_vertex(k));
        float u = dot(d, WH.rt), v = dot(d, WH.up), w = dot(d, WH.n);
        if (fabsf(u) > half || fabsf(v) > half || fabsf(w) > depth) continue;
        float dd = u * u + v * v;
        if (dd < bd) { bd = dd; best = k; }
    }
    if (best != WH.hot && getenv("PCVR_WHEEL_LOG"))
        logf("mohaa: (prova) selezione armi: mano su %d (%s), scatole di %.1f cm per lato dal centro, %.0f cm di profondita'", best,
             best >= 0 ? WH.items[best].name.c_str() : "-", half * 100, depth * 100);
    WH.hot = best;
    return false;
}
// levetta rilasciata: prende l'arma della miniatura sotto la mano (cerchio giallo), altrimenti chiude e basta
void wheel_release() {
    if (!WH.open) return;
    int k = WH.hot;
    if (k >= 0 && k < (int)WH.items.size()) {
        std::string cmd = "use \"" + WH.items[k].name + "\"";
        eng::cmd(cmd.c_str());
        logf("mohaa: selezione armi: presa %s (%s)", WH.items[k].name.c_str(), cmd.c_str());
        wheel_close("levetta rilasciata sull'arma");
    } else wheel_close("levetta rilasciata lontano dalle armi");
}

// texture delle miniature sulla scheda video (al primo uso o dopo un device nuovo)
void wmini_upload(IDirect3DDevice9* dev, WMini& M) {
    for (auto& S : M.surf) {
        if (S.tw > 0 && (!S.tex || S.tex_dev != dev)) {
            if (S.tex) { S.tex->Release(); S.tex = nullptr; }
            if (SUCCEEDED(dev->CreateTexture(S.tw, S.th, 1, D3DUSAGE_DYNAMIC, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &S.tex, nullptr))) {
                D3DLOCKED_RECT lr;
                if (SUCCEEDED(S.tex->LockRect(0, &lr, nullptr, D3DLOCK_DISCARD))) {
                    for (int y = 0; y < S.th; y++) memcpy((BYTE*)lr.pBits + (size_t)y * lr.Pitch, &S.pix[(size_t)y * S.tw], (size_t)S.tw * 4);
                    S.tex->UnlockRect(0);
                }
                S.tex_dev = dev;
            }
        }
    }
}

// Miniature preparate prima della prima apertura (utente 16/12: "la prima volta il poligono ci mette un po' ad
// apparire"): col poligono chiuso, ogni 15 fotogrammi si guarda l'inventario; le miniature mai lette si leggono dai pak
// in un thread a parte (la prima volta ~0,8 s con l'indice degli shader: sul thread del gioco era uno scatto appena
// rinati, tests\ruota_presto1), poi le texture si caricano sulla scheda video qui, una miniatura per volta.
std::atomic<bool> g_wmini_busy{false};
void wheel_preload(IDirect3DDevice9* dev) {
    static int tick = 0;
    if (WH.open || !A.active || ++tick % 15 != 0) return;
    std::vector<WheelItem> it;
    if (!read_inventory(it)) return;
    std::unique_lock<std::recursive_mutex> lk(g_wmini_mtx, std::try_to_lock);
    if (!lk.owns_lock()) return;   // il thread sta leggendo
    std::vector<std::string> missing;
    for (auto& x : it) {
        auto f = g_wmini.find(x.tik);
        if (f == g_wmini.end()) { missing.push_back(x.tik); continue; }
        WMini& M = f->second;
        bool up = true;
        for (auto& S : M.surf) if (S.tw > 0 && (!S.tex || S.tex_dev != dev)) up = false;
        if (!up) { wmini_upload(dev, M); return; }
    }
    if (missing.empty() || g_wmini_busy.exchange(true)) return;
    std::thread([missing] {
        for (const auto& t : missing) {
            ULONGLONG t0 = GetTickCount64();
            wmini_get(t);
            static int n = 0;
            if (n++ < 60) logf("mohaa: selezione armi: miniatura di %s preparata prima (%u ms, thread a parte)", t.c_str(), (unsigned)(GetTickCount64() - t0));
        }
        g_wmini_busy = false;
    }).detach();
}

// nome dell'arma nel disco, sotto la miniatura (richiesta dell'utente 29/12): testo bianco su fondo scuro
// semitrasparente, una texture per nome (GDI come il pannello delle opzioni), larghezza / altezza in aspect
struct WLabel { IDirect3DTexture9* tex = nullptr; IDirect3DDevice9* dev = nullptr; float aspect = 4; };
std::unordered_map<std::string, WLabel> g_wlabels;
WLabel* wlabel_get(IDirect3DDevice9* dev, const std::string& name) {
    WLabel& L = g_wlabels[name];
    if (L.tex && L.dev == dev) return &L;
    if (L.tex) { L.tex->Release(); L.tex = nullptr; }
    const int W = 512, H = 64;
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = W;
    bi.bmiHeader.biHeight = -H;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    void* bits = nullptr;
    HDC dc = CreateCompatibleDC(nullptr);
    HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!bmp || !bits) { if (bmp) DeleteObject(bmp); DeleteDC(dc); return nullptr; }
    HGDIOBJ ob = SelectObject(dc, bmp);
    RECT all{0, 0, W, H};
    FillRect(dc, &all, (HBRUSH)GetStockObject(BLACK_BRUSH));
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(255, 255, 255));
    HFONT f = CreateFontW(-44, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Segoe UI");
    HGDIOBJ of = SelectObject(dc, f);
    wchar_t wn[128];
    MultiByteToWideChar(CP_ACP, 0, name.c_str(), -1, wn, 128);
    SIZE sz{};
    GetTextExtentPoint32W(dc, wn, (int)wcslen(wn), &sz);
    int tw = (std::min)(W, (int)sz.cx + 24);
    RECT tr{(W - tw) / 2, 0, (W + tw) / 2, H};
    DrawTextW(dc, wn, -1, &tr, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    GdiFlush();
    SelectObject(dc, of);
    DeleteObject(f);
    // testo -> alfa; fondo scuro (alfa 150) solo nella striscia del testo, il resto trasparente
    std::vector<uint32_t> px((size_t)W * H);
    const uint32_t* s = (const uint32_t*)bits;
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            uint32_t c = s[(size_t)y * W + x];
            int lum = (std::max)((int)(c & 255), (std::max)((int)((c >> 8) & 255), (int)((c >> 16) & 255)));
            bool in = x >= tr.left && x < tr.right;
            int a = in ? 150 + lum * 105 / 255 : 0;
            int g = lum;
            px[(size_t)y * W + x] = ((uint32_t)a << 24) | ((uint32_t)g << 16) | ((uint32_t)g << 8) | (uint32_t)g;
        }
    SelectObject(dc, ob);
    DeleteObject(bmp);
    DeleteDC(dc);
    // si tiene solo la striscia del testo: texture W x H, coordinate dal bordo sinistro al destro della striscia
    if (FAILED(dev->CreateTexture(W, H, 1, D3DUSAGE_DYNAMIC, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &L.tex, nullptr))) { L.tex = nullptr; return nullptr; }
    D3DLOCKED_RECT lr;
    if (SUCCEEDED(L.tex->LockRect(0, &lr, nullptr, D3DLOCK_DISCARD))) {
        for (int y = 0; y < H; y++) memcpy((BYTE*)lr.pBits + (size_t)y * lr.Pitch, &px[(size_t)y * W], (size_t)W * 4);
        L.tex->UnlockRect(0);
    }
    L.dev = dev;
    L.aspect = (float)tw / H;
    return &L;
}

void draw_wheel(IDirect3DDevice9* dev, int eye, const float view[16], const float proj[16]) {
    if (!WH.open || eye > 1) return;
    wheel_follow_ref();
    float upm = cfg().vr_units_per_meter;
    struct V { float x, y, z; DWORD col; float tu, tv; };
    std::vector<V> g_wheel_discs;
    vm::Vec3 light = v3norm(vm::Vec3{0.3f, 0.9f, -0.4f});
    IDirect3DStateBlock9* sb = nullptr;
    if (FAILED(dev->CreateStateBlock(D3DSBT_ALL, &sb))) return;
    D3DMATRIX I = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    dev->SetTransform(D3DTS_WORLD, &I);
    dev->SetTransform(D3DTS_VIEW, (const D3DMATRIX*)view);
    float pj[16];   // come il binocolo: fetta di profondita' davanti a tutto (il poligono sta sopra al mondo)
    memcpy(pj, proj, sizeof(pj));
    if (fabsf(pj[10]) > 1e-6f) {
        float zn = -pj[14] / pj[10] * 0.05f;
        float d2 = (zn * pj[10] + pj[14]) / (zn * pj[11] + pj[15]);
        const float slice = 0.02f;
        for (int i = 0; i < 4; i++) pj[i * 4 + 2] = slice * (pj[i * 4 + 2] - d2 * pj[i * 4 + 3]) / (1 - d2);
    }
    dev->SetTransform(D3DTS_PROJECTION, (const D3DMATRIX*)pj);
    dev->SetVertexShader(nullptr);
    dev->SetPixelShader(nullptr);
    dev->SetFVF(D3DFVF_XYZ | D3DFVF_DIFFUSE | D3DFVF_TEX1);
    dev->SetTexture(1, nullptr);
    dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
    dev->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
    dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_MODULATE);
    dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
    dev->SetTextureStageState(0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);
    dev->SetTextureStageState(0, D3DTSS_TEXCOORDINDEX, 0);
    dev->SetTextureStageState(0, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
    dev->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
    dev->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
    dev->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
    dev->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
    dev->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_WRAP);
    dev->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_WRAP);
    dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    dev->SetRenderState(D3DRS_FOGENABLE, FALSE);
    dev->SetRenderState(D3DRS_LIGHTING, FALSE);
    dev->SetRenderState(D3DRS_STENCILENABLE, FALSE);
    dev->SetRenderState(D3DRS_CLIPPING, TRUE);
    dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
    dev->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
    // poligono: bordi sottili semitrasparenti, senza profondita'
    {
        std::vector<V> v, dv;
        int n = (int)WH.items.size();
        auto P = [&](vm::Vec3 p, DWORD c) { p = v3scale(p, upm); return V{p.x, p.y, p.z, c, 0, 0}; };
        const DWORD ce = D3DCOLOR_ARGB(110, 255, 255, 255);
        const float w = 0.0025f;
        for (int k = 0; k < n && n >= 2 && false; k++) {   // linee del poligono tolte (richiesta dell'utente)
            vm::Vec3 a = wheel_vertex(k), b = wheel_vertex((k + 1) % n);
            vm::Vec3 s = v3norm(v3cross(v3sub(b, a), WH.n));
            V p0 = P(v3add(a, v3scale(s, w)), ce), p1 = P(v3add(b, v3scale(s, w)), ce), p2 = P(v3sub(b, v3scale(s, w)), ce),
              p3 = P(v3sub(a, v3scale(s, w)), ce);
            v.push_back(p0); v.push_back(p1); v.push_back(p2); v.push_back(p0); v.push_back(p2); v.push_back(p3);
            if (n == 2) break;
        }
        // dischi dietro le miniature (quello sotto la mano piu' chiaro): a parte, sotto
        for (int k = 0; k < n; k++) {
            vm::Vec3 cc = v3sub(wheel_vertex(k), v3scale(WH.n, 0.01f));
            float r = (k == WH.hot ? 0.09f : 0.07f) * WH.k;
            DWORD col = k == WH.hot ? D3DCOLOR_ARGB(150, 255, 220, 120) : (WH.items[k].active ? D3DCOLOR_ARGB(90, 120, 200, 255) : D3DCOLOR_ARGB(70, 0, 0, 0));
            for (int i = 0; i < 24; i++) {
                float a0 = 6.2831853f * i / 24, a1 = 6.2831853f * (i + 1) / 24;
                dv.push_back(P(cc, col));
                dv.push_back(P(v3add(cc, v3add(v3scale(WH.rt, cosf(a0) * r), v3scale(WH.up, sinf(a0) * r))), col));
                dv.push_back(P(v3add(cc, v3add(v3scale(WH.rt, cosf(a1) * r), v3scale(WH.up, sinf(a1) * r))), col));
            }
        }
        dev->SetRenderState(D3DRS_ZENABLE, FALSE);
        dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
        dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
        dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
        dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
        dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
        dev->SetTexture(0, nullptr);
        dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG2);
        dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG2);
        if (!v.empty()) pcvr::raw_draw_up(dev, D3DPT_TRIANGLELIST, (UINT)(v.size() / 3), v.data(), sizeof(V));
        // dischi: colore qui (sotto le miniature, senza profondita'); la profondita' piu' vicina la scrivono dopo le
        // miniature (sotto), perche' il braccio del gioco arriva DOPO questi disegni e copriva le miniature (ruota4)
        if (!dv.empty()) pcvr::raw_draw_up(dev, D3DPT_TRIANGLELIST, (UINT)(dv.size() / 3), dv.data(), sizeof(V));
        g_wheel_discs.swap(dv);
        g_wheel_discs.insert(g_wheel_discs.end(), v.begin(), v.end());   // anche i bordi
        dev->SetTransform(D3DTS_PROJECTION, (const D3DMATRIX*)pj);
        dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_MODULATE);
    }
    // miniature: con la profondita' (si coprono da sole), alpha test per le texture con i buchi (tacca di mira)
    dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
    dev->SetRenderState(D3DRS_ALPHATESTENABLE, TRUE);
    dev->SetRenderState(D3DRS_ALPHAREF, 128);
    dev->SetRenderState(D3DRS_ALPHAFUNC, D3DCMP_GREATEREQUAL);
    dev->SetRenderState(D3DRS_ZENABLE, TRUE);
    dev->SetRenderState(D3DRS_ZWRITEENABLE, TRUE);
    dev->SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
    float spin = 0;
    for (int k = 0; k < (int)WH.items.size(); k++) {
        WMini& M = wmini_get(WH.items[k].tik);
        if (!M.ok || M.len <= 0) continue;
        // lunghezza: 7 cm (pistole, granate) .. 13 cm (fucili lunghi); quella sotto la mano 30% piu' grande
        const std::string& ty = WH.items[k].type;
        float size = ty == "pistol" || ty == "grenade" ? 0.08f : (std::max)(0.09f, (std::min)(0.13f, M.len * 0.0012f));
        if (k == WH.hot) size *= 1.3f;
        size *= WH.k;
        float s = size / M.len;
        vm::Vec3 c = wheel_vertex(k);
        (void)spin;
        wmini_upload(dev, M);
        for (auto& S : M.surf) {
            std::vector<V> v;
            v.reserve(S.tri.size());
            float bright = k == WH.hot ? 1.35f : 1.0f;
            for (const auto& x : S.tri) {
                // canna verso destra, su in su, fianco verso la testa
                // (canna, su, fianco) -> (destra, su, -verso la testa): rotazione vera, niente specchio (destra x su = -n)
                vm::Vec3 p = v3add(c, v3add(v3scale(WH.rt, x.f * s), v3sub(v3scale(WH.up, x.u * s), v3scale(WH.n, x.r * s))));
                vm::Vec3 nn = v3add(v3scale(WH.rt, x.nf), v3sub(v3scale(WH.up, x.nu), v3scale(WH.n, x.nr)));
                float l = (0.5f + 0.5f * fabsf(dot(v3norm(nn), light))) * bright;
                BYTE cb = (BYTE)(255 * (std::min)(1.0f, l));
                p = v3scale(p, upm);
                v.push_back(V{p.x, p.y, p.z, D3DCOLOR_ARGB(255, cb, cb, cb), x.tu, x.tv});
            }
            dev->SetTexture(0, S.tex);
            dev->SetTextureStageState(0, D3DTSS_COLOROP, S.tex ? D3DTOP_MODULATE : D3DTOP_SELECTARG2);
            dev->SetTextureStageState(0, D3DTSS_ALPHAOP, S.tex ? D3DTOP_SELECTARG1 : D3DTOP_SELECTARG2);
            if (!v.empty()) pcvr::raw_draw_up(dev, D3DPT_TRIANGLELIST, (UINT)(v.size() / 3), v.data(), sizeof(V));
        }
    }
    // nomi delle armi: sopra le miniature, senza profondita', sotto il centro del disco
    {
        dev->SetRenderState(D3DRS_ZENABLE, FALSE);
        dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
        dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
        dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
        dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
        dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
        dev->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
        dev->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
        dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
        dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_MODULATE);
        for (int k = 0; k < (int)WH.items.size(); k++) {
            WLabel* L = wlabel_get(dev, WH.items[k].name);
            if (!L || !L->tex) continue;
            float hgt = (k == WH.hot ? 0.017f : 0.014f) * WH.k, wid = hgt * L->aspect;
            float maxw = (k == WH.hot ? 0.16f : 0.13f) * WH.k;
            if (wid > maxw) { hgt *= maxw / wid; wid = maxw; }
            vm::Vec3 c = v3add(wheel_vertex(k), v3sub(v3scale(WH.n, 0.004f), v3scale(WH.up, (k == WH.hot ? 0.058f : 0.047f) * WH.k)));
            float u0 = 0.5f - L->aspect * 64 / 512 * 0.5f, u1 = 1 - u0;
            auto P = [&](float x, float y, float tu, float tv) {
                vm::Vec3 p = v3scale(v3add(c, v3add(v3scale(WH.rt, x * wid / 2), v3scale(WH.up, y * hgt / 2))), upm);
                return V{p.x, p.y, p.z, D3DCOLOR_ARGB(255, 255, 255, 255), tu, tv};
            };
            V q[6] = {P(-1, 1, u0, 0), P(1, 1, u1, 0), P(1, -1, u1, 1), P(-1, 1, u0, 0), P(1, -1, u1, 1), P(-1, -1, u0, 1)};
            dev->SetTexture(0, L->tex);
            pcvr::raw_draw_up(dev, D3DPT_TRIANGLELIST, 2, q, sizeof(V));
        }
        dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
        dev->SetRenderState(D3DRS_ZENABLE, TRUE);
    }
    // dischi: solo profondita', la piu' vicina, sempre: il braccio del gioco (disegnato dopo) non copre le miniature
    if (!g_wheel_discs.empty()) {
        float pd[16];
        memcpy(pd, pj, sizeof(pd));
        for (int i = 0; i < 4; i++) pd[i * 4 + 2] = 0.0f;
        dev->SetTransform(D3DTS_PROJECTION, (const D3DMATRIX*)pd);
        dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
        dev->SetRenderState(D3DRS_ZFUNC, D3DCMP_ALWAYS);
        dev->SetRenderState(D3DRS_ZWRITEENABLE, TRUE);
        dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0);
        pcvr::raw_draw_up(dev, D3DPT_TRIANGLELIST, (UINT)(g_wheel_discs.size() / 3), g_wheel_discs.data(), sizeof(V));
        dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
    }
    sb->Apply();
    sb->Release();
}

// Maschera antigas attaccata al visore (richiesta dell'utente 16/12): nel gioco e' gasmask_overlay.tga (512x256, due
// lenti) stirata a tutto schermo. Qui ogni occhio vede la sua lente centrata davanti a se' (come una maschera vera),
// fissa rispetto alla testa: quadrato in coordinate dell'occhio (tangenti), proiettato con la proiezione dell'occhio.
// Lenti rotonde (scala verticale 109/88 rispetto all'orizzontale); fuori dalla texture il bordo (scuro) si
// allunga (CLAMP). Lenti nella texture: centri x 140 / 372, y 129, meta' larghezza 110 pixel (alfa < 40).
// Per occhio un'immagine preparata (utente: "devo vedere solo attraverso le due aperture rotonde"; prima, con la
// texture intera, ogni occhio vedeva anche l'altra lente e oltre il bordo righe stirate, tests\maschera5): la lente
// dell'occhio, rotonda, con il lato verso il naso preso a specchio da quello esterno (anello chiuso, niente ponte e
// niente altra lente), fuori dalla texture un colore scuro uniforme (il bordo dell'immagine, allungato da CLAMP).
struct GasMask {
    bool tried = false;
    int sw = 0, sh = 0; std::vector<uint32_t> src;
    static const int N = 512;          // immagine preparata N x N, +-R raggi della lente
    std::vector<uint32_t> pix[2];
    IDirect3DTexture9* tex[2] = {};
    IDirect3DDevice9* dev = nullptr;
} GM;
const float GM_R = 2.5f;
void gasmask_bake() {
    // lenti nella texture 512x256: centri x 140 / 372, y 129; raggio 109 in orizzontale, 88 in verticale (alfa < 40)
    float sx = GM.sw / 512.0f, sy = GM.sh / 256.0f;
    // colore fuori: media dei pixel quasi opachi della cornice esterna (16 pixel) della texture
    double acc[4] = {0, 0, 0, 0}; int n = 0;
    int bw = (int)(16 * sx);
    for (int y = 0; y < GM.sh; y++)
    for (int x = 0; x < GM.sw; x++) {
        if (x >= bw && x < GM.sw - bw && y >= bw && y < GM.sh - bw) continue;
        uint32_t c = GM.src[(size_t)y * GM.sw + x];
        if ((c >> 24) < 200) continue;
        for (int k = 0; k < 4; k++) acc[k] += (c >> (8 * k)) & 255;
        n++;
    }
    uint32_t solid = 0xFF141210;
    if (n) solid = 0xFF000000u | ((uint32_t)(acc[2] / n) << 16) | ((uint32_t)(acc[1] / n) << 8) | (uint32_t)(acc[0] / n);
    auto fetch = [&](int x, int y) { return GM.src[(size_t)y * GM.sw + x]; };
    for (int e = 0; e < 2; e++) {
        float cx = (e == 0 ? 140.0f : 372.0f) * sx, cy = 129.0f * sy, side = e == 0 ? -1.0f : 1.0f;   // lato esterno
        std::vector<uint32_t>& o = GM.pix[e];
        o.assign((size_t)GasMask::N * GasMask::N, solid);
        for (int j = 0; j < GasMask::N; j++)
            for (int i = 0; i < GasMask::N; i++) {
                float u = ((i + 0.5f) / GasMask::N * 2 - 1) * GM_R, v = ((j + 0.5f) / GasMask::N * 2 - 1) * GM_R;
                float x = cx + side * fabsf(u) * 109.0f * sx, y = cy + v * 88.0f * sy;
                float edge = (std::min)((std::min)(x, GM.sw - 1 - x), (std::min)(y, GM.sh - 1 - y));
                if (edge <= 0) continue;
                int x0 = (int)x, y0 = (int)y;
                int x1 = (std::min)(x0 + 1, GM.sw - 1), y1 = (std::min)(y0 + 1, GM.sh - 1);
                float fx = x - x0, fy = y - y0;
                uint32_t c00 = fetch(x0, y0), c10 = fetch(x1, y0), c01 = fetch(x0, y1), c11 = fetch(x1, y1);
                float w = (std::min)(1.0f, edge / (40.0f * sx));
                w = w * w * (3 - 2 * w);   // vicino al bordo della texture: verso il colore uniforme
                uint32_t r = 0;
                for (int k = 0; k < 32; k += 8) {
                    float a = ((c00 >> k) & 255) * (1 - fx) * (1 - fy) + ((c10 >> k) & 255) * fx * (1 - fy) +
                              ((c01 >> k) & 255) * (1 - fx) * fy + ((c11 >> k) & 255) * fx * fy;
                    float s = (float)((solid >> k) & 255);
                    r |= (uint32_t)(std::min)(255.0f, a * w + s * (1 - w) + 0.5f) << k;
                }
                o[(size_t)j * GasMask::N + i] = r;
            }
    }
}
void draw_gasmask(IDirect3DDevice9* dev, int eye, const float proj[16]) {
    if (C.gasmask_fov <= 0 || g_frame_no - g_gasmask_frame > 2 || eye > 1) return;
    if (!GM.tried) {
        GM.tried = true;
        std::vector<uint8_t> d;
        if (!pk3::read_file("textures/hud/gasmask_overlay.tga", d) || !tga_decode(d, GM.sw, GM.sh, GM.src) || GM.sw < 64 || GM.sh < 32) {
            logf("mohaa: maschera antigas: gasmask_overlay.tga non letta");
            GM.sw = GM.sh = 0;
        } else {
            gasmask_bake();
            logf("mohaa: maschera antigas: texture %dx%d, una lente per occhio attaccata al visore (raggio %.0f gradi)", GM.sw, GM.sh, C.gasmask_fov);
        }
    }
    if (GM.sw <= 0) return;
    if (GM.dev != dev) {
        for (auto& x : GM.tex) if (x) { x->Release(); x = nullptr; }
        GM.dev = dev;
    }
    if (!GM.tex[eye]) {
        if (FAILED(dev->CreateTexture(GasMask::N, GasMask::N, 1, D3DUSAGE_DYNAMIC, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &GM.tex[eye], nullptr))) return;
        D3DLOCKED_RECT lr;
        if (SUCCEEDED(GM.tex[eye]->LockRect(0, &lr, nullptr, D3DLOCK_DISCARD))) {
            for (int y = 0; y < GasMask::N; y++)
                memcpy((BYTE*)lr.pBits + (size_t)y * lr.Pitch, &GM.pix[eye][(size_t)y * GasMask::N], (size_t)GasMask::N * 4);
            GM.tex[eye]->UnlockRect(0);
        }
    }
    D3DVIEWPORT9 vp;
    dev->GetViewport(&vp);
    float tr = tanf(C.gasmask_fov * RAD);          // raggio della lente (tangente)
    float zs = proj[11] >= 0 ? 1.0f : -1.0f;       // avanti dell'occhio (+z o -z secondo la proiezione)
    struct V { float x, y, z, rhw, u, v; };
    V q[4];
    const float T = 4.0f;   // quadrato grande (tangenti +-4): fuori dall'immagine il colore uniforme (CLAMP)
    const float cs[4][2] = {{-T, T}, {T, T}, {-T, -T}, {T, -T}};
    for (int i = 0; i < 4; i++) {
        float X = cs[i][0], Y = cs[i][1], Z = zs;
        float cxp = X * proj[0] + Y * proj[4] + Z * proj[8] + proj[12];
        float cyp = X * proj[1] + Y * proj[5] + Z * proj[9] + proj[13];
        float w = X * proj[3] + Y * proj[7] + Z * proj[11] + proj[15];
        if (w <= 1e-4f) return;
        q[i].x = vp.X + (cxp / w + 1) * 0.5f * vp.Width - 0.5f;
        q[i].y = vp.Y + (1 - cyp / w) * 0.5f * vp.Height - 0.5f;
        q[i].z = 0; q[i].rhw = 1 / w;
        q[i].u = 0.5f + X / (tr * 2 * GM_R);
        q[i].v = 0.5f - Y / (tr * 2 * GM_R);
    }
    IDirect3DStateBlock9* sb = nullptr;
    if (FAILED(dev->CreateStateBlock(D3DSBT_ALL, &sb))) return;
    dev->SetVertexShader(nullptr);
    dev->SetPixelShader(nullptr);
    dev->SetFVF(D3DFVF_XYZRHW | D3DFVF_TEX1);
    dev->SetTexture(0, GM.tex[eye]);
    dev->SetTexture(1, nullptr);
    dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
    dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
    dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
    dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
    dev->SetTextureStageState(0, D3DTSS_TEXCOORDINDEX, 0);
    dev->SetTextureStageState(0, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
    dev->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
    dev->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
    dev->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
    dev->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
    dev->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
    dev->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
    dev->SetRenderState(D3DRS_ZENABLE, FALSE);
    dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    dev->SetRenderState(D3DRS_STENCILENABLE, FALSE);
    dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
    dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
    dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
    dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    dev->SetRenderState(D3DRS_LIGHTING, FALSE);
    dev->SetRenderState(D3DRS_FOGENABLE, FALSE);
    dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
    dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
    pcvr::raw_draw_up(dev, D3DPT_TRIANGLESTRIP, 2, q, sizeof(V));
    sb->Apply();
    sb->Release();
}

// (prova, controller_marker = 1) crocetta nel punto del controller destro (posa del controller che usa la mod): x rosso
// (destra), y verde (su), z blu (avanti), 6 cm l'uno, piu' una pallina bianca nell'origine; sopra a tutto (anche alla mano)
// per vedere con lo screenshot del tasto Create dove sta la mano del gioco rispetto al controller vero (utente 25/12)
void draw_ctrl_marker(IDirect3DDevice9* dev, const float view[16], const float proj[16]) {
    if (!C.ctrl_marker || !g_hand_ok[1]) return;
    const st::HandInfo& h = g_hand[1];
    float upm = cfg().vr_units_per_meter;
    vm::Quat q{h.q[0], h.q[1], h.q[2], h.q[3]};
    vm::Vec3 c{h.p[0] * upm, h.p[1] * upm, h.p[2] * upm};
    const float* M = view;
    vm::Vec3 ep{-(M[12] * M[0] + M[13] * M[1] + M[14] * M[2]), -(M[12] * M[4] + M[13] * M[5] + M[14] * M[6]),
                -(M[12] * M[8] + M[13] * M[9] + M[14] * M[10])};
    vm::Vec3 ex{M[0], M[4], M[8]}, ey{M[1], M[5], M[9]};
    struct V { float x, y, z; DWORD col; };
    V v[3 * 6 + 2 * 12 * 3];
    int n = 0;
    const vm::Vec3 ax[3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
    const DWORD col[3] = {0xFFFF2020, 0xFF20FF20, 0xFF4080FF};
    for (int i = 0; i < 3; i++) {
        vm::Vec3 b = v3add(c, v3scale(vm::qrot(q, ax[i]), 0.06f * upm));
        vm::Vec3 side = v3cross(v3sub(b, c), v3sub(c, ep));
        float sl = v3len(side);
        if (sl < 1e-6f) continue;
        side = v3scale(side, 0.002f * upm / sl);
        V a0{c.x - side.x, c.y - side.y, c.z - side.z, col[i]}, a1{c.x + side.x, c.y + side.y, c.z + side.z, col[i]};
        V b0{b.x - side.x, b.y - side.y, b.z - side.z, col[i]}, b1{b.x + side.x, b.y + side.y, b.z + side.z, col[i]};
        v[n++] = a0; v[n++] = a1; v[n++] = b0; v[n++] = a1; v[n++] = b1; v[n++] = b0;
    }
    const float s = 0.006f * upm;
    for (int b = 0; b < 2; b++) {   // pallina bianca: punto del controller (mira); gialla: palmo (posa grip)
        vm::Vec3 o = c;
        if (b == 1) {
            if (!h.grip_ok) break;
            o = v3add(c, v3scale(vm::qrot(q, vm::Vec3{h.gp[0], h.gp[1], h.gp[2]}), upm));
        }
        DWORD cl = b ? 0xFFFFE020 : 0xFFFFFFFF;
        for (int i = 0; i < 12; i++) {
            float a0 = 6.2831853f * i / 12, a1 = 6.2831853f * (i + 1) / 12;
            auto Q = [&](float x, float y) { return V{o.x + (ex.x * x + ey.x * y) * s, o.y + (ex.y * x + ey.y * y) * s, o.z + (ex.z * x + ey.z * y) * s, cl}; };
            v[n++] = Q(0, 0); v[n++] = Q(cosf(a0), sinf(a0)); v[n++] = Q(cosf(a1), sinf(a1));
        }
    }
    IDirect3DStateBlock9* sb = nullptr;
    if (FAILED(dev->CreateStateBlock(D3DSBT_ALL, &sb))) return;
    D3DMATRIX I = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    dev->SetTransform(D3DTS_WORLD, &I);
    dev->SetTransform(D3DTS_VIEW, (const D3DMATRIX*)view);
    dev->SetTransform(D3DTS_PROJECTION, (const D3DMATRIX*)proj);
    dev->SetVertexShader(nullptr);
    dev->SetPixelShader(nullptr);
    dev->SetFVF(D3DFVF_XYZ | D3DFVF_DIFFUSE);
    dev->SetTexture(0, nullptr);
    dev->SetTexture(1, nullptr);
    dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
    dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_DIFFUSE);
    dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
    dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_DIFFUSE);
    dev->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
    dev->SetRenderState(D3DRS_ZENABLE, FALSE);
    dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
    dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    dev->SetRenderState(D3DRS_FOGENABLE, FALSE);
    dev->SetRenderState(D3DRS_LIGHTING, FALSE);
    dev->SetRenderState(D3DRS_STENCILENABLE, FALSE);
    dev->SetRenderState(D3DRS_CLIPPING, TRUE);
    dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
    pcvr::raw_draw_up(dev, D3DPT_TRIANGLELIST, n / 3, v, sizeof(V));
    sb->Apply();
    sb->Release();
}

// Mirino come la maschera antigas (richiesta dell'utente 28/12): con scope_view 1/2 e l'oculare vicino all'occhio
// scelto, quell'occhio vede solo la lente, attaccata al visore e centrata davanti a lui (raggio scope_lens_fov): dentro
// l'immagine del cannocchiale (la telecamera del mirino, girata col fucile) con bordo scurito e reticolo, fuori nero.
// L'altro occhio vede normale.
// lente attaccata al visore davanti all'occhio: raggio fov_deg, dentro tex (bordo scurito), fuori nero.
// reticle 0 = M84 del mirino, 1 = crocetta piccola del binocolo
// rot: immagine (e reticolo) girata in senso orario di rot radianti
void draw_eye_lens(IDirect3DDevice9* dev, const float proj[16], IDirect3DTexture9* tex, float fov_deg, int reticle, float rot = 0);
void draw_scope_lens(IDirect3DDevice9* dev, int eye, const float proj[16]) {
    if (!SC.lens || eye != C.scope_view - 1) return;
    // lente attaccata al visore, telecamera del mirino girata col fucile: ruotando il fucile in senso orario il mondo
    // nella lente girava in senso antiorario e il reticolo restava fermo (utente 29/12). Come in un cannocchiale vero:
    // l'immagine si gira dell'inclinazione della telecamera rispetto all'occhio, il mondo resta dritto e il reticolo
    // (disegnato nell'immagine) gira col fucile
    const vm::Vec3 &er = SC.eye_r[eye], &eu = SC.eye_u[eye];
    float rot = atan2f(dot(SC.u, er) - dot(SC.rt, eu), dot(SC.u, eu) + dot(SC.rt, er));
    static int nl = 0;
    if (getenv("PCVR_AIM_LOG") && nl++ % 60 == 0) logf("mohaa: (prova) lente del mirino: immagine girata di %.1f gradi", rot * DEG);
    draw_eye_lens(dev, proj, SC.tan_half > 0 ? pcvr::stereo::extra_view_texture() : nullptr, C.scope_lens_fov, 0, rot);
}
// binocolo come la maschera antigas: ogni occhio la lente col suo obiettivo (sinistro -> immagine 0, destro -> 1)
void draw_binoc_lens(IDirect3DDevice9* dev, int eye, const float proj[16]) {
    if (eye > 1 || !binoc_on() || !BN.lens || C.binoc_lens_fov <= 0) return;
    draw_eye_lens(dev, proj, BN.tan_half > 0 ? pcvr::stereo::extra_view_texture(eye) : nullptr, C.binoc_lens_fov, 1);
}
void draw_eye_lens(IDirect3DDevice9* dev, const float proj[16], IDirect3DTexture9* tex, float fov_deg, int reticle, float rot) {
    D3DVIEWPORT9 vp;
    dev->GetViewport(&vp);
    float tr = tanf(fov_deg * RAD);
    float zs = proj[11] >= 0 ? 1.0f : -1.0f;
    struct V { float x, y, z, rhw; DWORD col; float u, v; };
    bool bad = false;
    const float rc = cosf(rot), rs = sinf(rot);
    auto Q = [&](float x, float y, DWORD cc) {   // x, y: raggi della lente (tangenti / tr), nell'immagine
        float X = (x * rc + y * rs) * tr, Y = (-x * rs + y * rc) * tr, Z = zs;   // girati in senso orario di rot
        float cxp = X * proj[0] + Y * proj[4] + Z * proj[8] + proj[12];
        float cyp = X * proj[1] + Y * proj[5] + Z * proj[9] + proj[13];
        float w = X * proj[3] + Y * proj[7] + Z * proj[11] + proj[15];
        if (w <= 1e-4f) { bad = true; w = 1e-4f; }
        return V{vp.X + (cxp / w + 1) * 0.5f * vp.Width - 0.5f, vp.Y + (1 - cyp / w) * 0.5f * vp.Height - 0.5f, 0, 1 / w, cc,
                 0.5f + 0.5f * x, 0.5f - 0.5f * y};
    };
    auto gray = [&](float k) { BYTE c = (BYTE)(255 * k); return D3DCOLOR_ARGB(255, c, c, c); };
    // fuori dalla lente: nero (anello fino a 4 raggi... e oltre: quadrato grande)
    std::vector<V> bg, v;
    const int K = 48;
    const float big = 4.0f / tr + 8.0f;
    for (int i = 0; i < K; i++) {
        float a0 = 6.2831853f * i / K, a1 = 6.2831853f * (i + 1) / K;
        float c0 = cosf(a0), s0 = sinf(a0), c1 = cosf(a1), s1 = sinf(a1);
        V a = Q(c0, s0, 0xFF000000), b2 = Q(c1, s1, 0xFF000000), A2 = Q(c0 * big, s0 * big, 0xFF000000), B2 = Q(c1 * big, s1 * big, 0xFF000000);
        bg.push_back(a); bg.push_back(A2); bg.push_back(B2);
        bg.push_back(a); bg.push_back(B2); bg.push_back(b2);
        const float ri = 0.82f;
        DWORD in = tex ? gray(1) : gray(0.12f), out = tex ? gray(0.2f) : gray(0.05f);
        v.push_back(Q(0, 0, in)); v.push_back(Q(c0 * ri, s0 * ri, in)); v.push_back(Q(c1 * ri, s1 * ri, in));
        V p = Q(c0 * ri, s0 * ri, in), q2 = Q(c1 * ri, s1 * ri, in), p2 = Q(c0, s0, out), q3 = Q(c1, s1, out);
        v.push_back(p); v.push_back(p2); v.push_back(q3);
        v.push_back(p); v.push_back(q3); v.push_back(q2);
    }
    auto rect = [&](float x0, float y0, float x1, float y1, DWORD cc) {
        V a = Q(x0, y0, cc), b3 = Q(x1, y0, cc), d = Q(x1, y1, cc), e = Q(x0, y1, cc);
        v.push_back(a); v.push_back(b3); v.push_back(d); v.push_back(a); v.push_back(d); v.push_back(e);
    };
    if (tex && reticle == 0) {   // reticolo M84 come sul fucile: palo dal basso fino al centro, linea orizzontale, punto rosso
        rect(-0.015f, -1.0f, 0.015f, 0.0f, 0xFF000000);
        rect(-1.0f, -0.004f, 1.0f, 0.004f, 0xFF000000);
        rect(-0.008f, -0.008f, 0.008f, 0.008f, 0xFFFF2020);
    }
    if (tex && reticle == 1) {   // crocetta del binocolo come sugli oculari del modello (0,12 del raggio)
        rect(-0.12f, -0.006f, 0.12f, 0.006f, 0xFF000000);
        rect(-0.006f, -0.12f, 0.006f, 0.12f, 0xFF000000);
    }
    if (bad) return;
    IDirect3DStateBlock9* sb = nullptr;
    if (FAILED(dev->CreateStateBlock(D3DSBT_ALL, &sb))) return;
    dev->SetVertexShader(nullptr);
    dev->SetPixelShader(nullptr);
    dev->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX1);
    dev->SetTexture(1, nullptr);
    dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
    dev->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
    dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
    dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_DIFFUSE);
    dev->SetTextureStageState(0, D3DTSS_TEXCOORDINDEX, 0);
    dev->SetTextureStageState(0, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
    dev->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
    dev->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
    dev->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
    dev->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
    dev->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
    dev->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
    dev->SetRenderState(D3DRS_ZENABLE, FALSE);
    dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    dev->SetRenderState(D3DRS_STENCILENABLE, FALSE);
    dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
    dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    dev->SetRenderState(D3DRS_LIGHTING, FALSE);
    dev->SetRenderState(D3DRS_FOGENABLE, FALSE);
    dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
    dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
    dev->SetTexture(0, nullptr);
    dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG2);
    pcvr::raw_draw_up(dev, D3DPT_TRIANGLELIST, (UINT)(bg.size() / 3), bg.data(), sizeof(V));
    dev->SetTexture(0, tex);
    dev->SetTextureStageState(0, D3DTSS_COLOROP, tex ? D3DTOP_MODULATE : D3DTOP_SELECTARG2);
    pcvr::raw_draw_up(dev, D3DPT_TRIANGLELIST, (UINT)(v.size() / 3), v.data(), sizeof(V));
    sb->Apply();
    sb->Release();
}

// dissolvenza del gioco (vedi classify) su tutta l'immagine dell'occhio, davanti a tutto
void draw_fade(IDirect3DDevice9* dev) {
    if (g_frame_no - g_fade_frame > 1 || (g_fade_color >> 24) == 0) return;
    D3DVIEWPORT9 vp;
    dev->GetViewport(&vp);
    struct V { float x, y, z, rhw; DWORD c; };
    float x0 = vp.X - 0.5f, y0 = vp.Y - 0.5f, x1 = vp.X + vp.Width - 0.5f, y1 = vp.Y + vp.Height - 0.5f;
    V q[4] = {{x0, y0, 0, 1, g_fade_color}, {x1, y0, 0, 1, g_fade_color}, {x0, y1, 0, 1, g_fade_color}, {x1, y1, 0, 1, g_fade_color}};
    IDirect3DStateBlock9* sb = nullptr;
    if (FAILED(dev->CreateStateBlock(D3DSBT_ALL, &sb))) return;
    dev->SetVertexShader(nullptr);
    dev->SetPixelShader(nullptr);
    dev->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
    dev->SetTexture(0, nullptr);
    dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
    dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_DIFFUSE);
    dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
    dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_DIFFUSE);
    dev->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
    dev->SetRenderState(D3DRS_ZENABLE, FALSE);
    dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    dev->SetRenderState(D3DRS_STENCILENABLE, FALSE);
    dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
    dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
    dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
    dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    dev->SetRenderState(D3DRS_LIGHTING, FALSE);
    dev->SetRenderState(D3DRS_FOGENABLE, FALSE);
    dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
    dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
    pcvr::raw_draw_up(dev, D3DPT_TRIANGLESTRIP, 2, q, sizeof(V));
    sb->Apply();
    sb->Release();
}

void draw_eye_extras_inner(IDirect3DDevice9* dev, int eye, const float view[16], const float proj[16]);
void draw_eye_extras(IDirect3DDevice9* dev, int eye, const float view[16], const float proj[16]) {
    draw_eye_extras_inner(dev, eye, view, proj);
    draw_scope_lens(dev, eye, proj);
    draw_binoc_lens(dev, eye, proj);
    draw_gasmask(dev, eye, proj);   // davanti a tutto
    draw_ctrl_marker(dev, view, proj);
    draw_fade(dev);                 // dissolvenza del gioco: sopra anche alla maschera
}
void draw_eye_extras_inner(IDirect3DDevice9* dev, int eye, const float view[16], const float proj[16]) {
    draw_binoc(dev, eye, view, proj);
    draw_wheel(dev, eye, view, proj);
    draw_scope(dev, eye, view, proj);
    if (eye == 1) { touch_read(); touch_test(dev, view, proj); }
    draw_mg_zones(dev, view, proj);
    draw_sh_handle(dev, view, proj);
    calib_draw(dev, view, proj);
    if (!laser_on()) { if (eye == 1) L.have_hit = false; return; }
    // misura del laser sulla profondita' dell'occhio destro; con l'occhio destro nel mirino il raggio della canna e'
    // tutto dietro al fucile (nessun campione: la mira restava a crosshair_distance) -> si misura sull'altro occhio
    scope_update();
    int test_eye = SC.ok && SC.scoped ? 1 - SC.near_eye : 1;
    if (eye == test_eye) {
        L.age++;
        laser_read();
        laser_test(dev, view, proj);
        L.st_frames++;
        L.st_max_age = (std::max)(L.st_max_age, L.age);
        if (L.st_frames >= 600) {
            logf("mohaa: laser: %d misure in %d fotogrammi, %d attese, eta' massima %d fotogrammi", L.st_reads, L.st_frames,
                 L.st_waits, L.st_max_age);
            L.st_reads = L.st_frames = L.st_waits = L.st_max_age = 0;
        }
        // a ogni colpo (grilletto): dove mira il gioco rispetto al laser
        bool trig = g_hand[1].trigger > 0.5f;
        if (trig && !L.trig) {
            ViewAxes va = axes_of(g_view);
            logf("mohaa: colpo: laser %s%.2f m (misura di %d fotogrammi fa), arma %s, vista disegnata - mira %.2f %.2f gradi, scarto aggiornato %d fotogrammi fa",
                 L.have_hit ? "" : "non misurato, ", aim_distance(), L.age, g_cur_grip ? g_cur_grip->name : "?",
                 wrap180(va.yaw - A.tgt_yaw), va.pitch - A.tgt_pitch, g_frame_no - H.off_frame);
            // postazione della jeep: dove puntano le mani (nel mondo) e se il gioco sta dando uno scatto all'arma (per
            // capire dai log dell'utente se un colpo storto e' uno scatto del gioco o la mira)
            // (nel sistema della jeep: la mira delle mani e' rispetto alla jeep; confrontata con la vista nel mondo, con la
            // jeep in salita a 14 gradi dopo la scena ogni colpo risultava 13-14 gradi storto in verticale, sessione 22:35)
            if (mg_mounted() && MG.veh && g_mg_have_e)
                logf("mohaa: colpo dalla jeep: vista - mira delle mani (nella jeep) %.2f %.2f gradi%s", g_mg_ey, g_mg_ep,
                     g_mg_kick ? " (scatto dell'arma dato dal gioco in corso)" : "");
        }
        L.trig = trig;
    }
    // guardando nel mirino il punto del laser (non ingrandito) cadrebbe sul vetro lontano dal centro del reticolo
    // granate: niente laser (richiesta dell'utente 29/12): si lanciano col braccio, la linea dritta non dice dove cadono.
    // Anche quelle non in tabella (Spearhead: F1 firma 505, RDG-1): dal nome del modello del gioco (tests\sh_gran_laser1)
    auto grenade_model = [] { const char* m = active_weapon_model(); return strstr(m, "grenade") || strstr(m, "granate"); };
    if (!(SC.ok && SC.scoped) && !g_aim_hidden && !grenade_in_hand() && !grenade_model()) draw_laser(dev, view, proj);
}

} // namespace game
