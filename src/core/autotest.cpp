#include "autotest.h"
#include "config.h"
#include "imagefile.h"
#include "capture.h"
#include "../vr/stereo.h"
#include "log.h"
#include "../game/game.h"
#include <windows.h>
#include <cstdio>
#include <string>
#include <climits>
#include <vector>

namespace pcvr::autotest {

namespace {

enum class Act { Key, Click, RClick, Mouse, Move, Wait, Capture, CaptureSteps, Exit, Head, Game };
struct Press { unsigned frame; Act act; int vk; unsigned hold; std::string name; int x = 0, y = 0; float h[5] = {}; };
std::vector<Press> g_script;
size_t g_next = 0;
unsigned g_base = 0;        // fotogramma da cui contano i numeri dello script (cambia dopo ogni WAIT)
unsigned g_wait_ok = 0;     // fotogrammi consecutivi in cui la condizione del WAIT e' vera
struct Held { int vk; unsigned release_at; DWORD release_ms; };  // rilascio: dopo N fotogrammi E almeno 150 ms (giochi che leggono a polling)
std::vector<Held> g_held;

int key_from_name(const std::string& n) {
    std::string s;
    for (char c : n) s += (char)toupper((unsigned char)c);
    struct { const char* n; int vk; } t[] = {
        {"ESC", VK_ESCAPE}, {"ESCAPE", VK_ESCAPE}, {"RETURN", VK_RETURN}, {"ENTER", VK_RETURN}, {"SPACE", VK_SPACE},
        {"UP", VK_UP}, {"DOWN", VK_DOWN}, {"LEFT", VK_LEFT}, {"RIGHT", VK_RIGHT}, {"TAB", VK_TAB},
        {"SHIFT", VK_SHIFT}, {"CTRL", VK_CONTROL}, {"ALT", VK_MENU}, {"BACKSPACE", VK_BACK},
    };
    for (auto& k : t) if (s == k.n) return k.vk;
    return parse_key(n);
}

bool extended(int vk) {
    return vk == VK_UP || vk == VK_DOWN || vk == VK_LEFT || vk == VK_RIGHT || vk == VK_INSERT || vk == VK_DELETE ||
           vk == VK_HOME || vk == VK_END || vk == VK_PRIOR || vk == VK_NEXT || vk == VK_RCONTROL || vk == VK_RMENU;
}

void send_mouse(DWORD flags, int dx = 0, int dy = 0) {
    INPUT in = {};
    in.type = INPUT_MOUSE;
    in.mi.dx = dx;
    in.mi.dy = dy;
    in.mi.dwFlags = flags;
    SendInput(1, &in, sizeof(in));
}

// x, y in pixel del backbuffer (= area client della finestra) -> cursore di sistema
void mouse_to(HWND w, int x, int y) {
    POINT pt = {x, y};
    if (w) ClientToScreen(w, &pt);
    SetCursorPos(pt.x, pt.y);
    send_mouse(MOUSEEVENTF_MOVE, 0, 0);  // un evento di movimento, per chi legge i messaggi
}

void send_key(int vk, bool up) {
    if (vk == VK_LBUTTON) { send_mouse(up ? MOUSEEVENTF_LEFTUP : MOUSEEVENTF_LEFTDOWN); return; }
    if (vk == VK_RBUTTON) { send_mouse(up ? MOUSEEVENTF_RIGHTUP : MOUSEEVENTF_RIGHTDOWN); return; }
    INPUT in = {};
    in.type = INPUT_KEYBOARD;
    in.ki.wVk = (WORD)vk;
    in.ki.wScan = (WORD)MapVirtualKeyA(vk, MAPVK_VK_TO_VSC);
    in.ki.dwFlags = KEYEVENTF_SCANCODE | (up ? KEYEVENTF_KEYUP : 0) | (extended(vk) ? KEYEVENTF_EXTENDEDKEY : 0);
    SendInput(1, &in, sizeof(in));
}

unsigned g_focus_settle = 0;
bool g_just_focused = false;

bool game_in_foreground(HWND w) {
    HWND fg = GetForegroundWindow();
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    if (pid == GetCurrentProcessId()) return true;
    if (w && cfg().input_take_focus) {
        // Windows non lascia prendere il focus a un processo in secondo piano: ci si aggancia
        // all'input del thread che ce l'ha (solo per gli script di prova, input_take_focus=1)
        DWORD fg_thread = GetWindowThreadProcessId(fg, nullptr), me = GetCurrentThreadId();
        if (fg_thread && fg_thread != me) AttachThreadInput(fg_thread, me, TRUE);
        ShowWindow(w, SW_RESTORE);
        BringWindowToTop(w);
        SetForegroundWindow(w);
        if (fg_thread && fg_thread != me) AttachThreadInput(fg_thread, me, FALSE);
        fg = GetForegroundWindow();
        GetWindowThreadProcessId(fg, &pid);
        if (pid == GetCurrentProcessId()) {
            logf("input: finestra del gioco portata in primo piano");
            g_just_focused = true;
        }
    }
    return pid == GetCurrentProcessId();
}

} // namespace

void load() {
    const Config& c = cfg();
    if (c.input_file.empty()) return;
    std::string path = c.input_file.find(':') == std::string::npos ? c.work_dir + c.input_file : c.input_file;
    FILE* f = fopen(path.c_str(), "r");
    if (!f) { logf("input_file %s non trovato", path.c_str()); return; }
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        char key[64] = {};
        unsigned frame = 0;
        int a = 0, b = 0, c3 = 0;
        if (line[0] == '#') continue;
        char w1[16] = {}, w2[16] = {};
        if (sscanf(line, "%15s %15s %d %d", w1, w2, &a, &b) >= 3 && _stricmp(w1, "WAIT") == 0 && _stricmp(w2, "draws") == 0) {
            Press p{0, Act::Wait, 0, b > 0 ? (unsigned)b : 30u, "WAIT", a, 0};
            g_script.push_back(p);
            continue;
        }
        {
            // <fotogramma> HEAD yaw pitch [x y z]: testa finta della preview (gradi, metri)
            float h[5] = {};
            char w[16] = {};
            int nh = sscanf(line, "%u %15s %f %f %f %f %f", &frame, w, &h[0], &h[1], &h[2], &h[3], &h[4]);
            if (nh >= 4 && _stricmp(w, "HEAD") == 0) {
                Press p{frame, Act::Head, 0, 0, "HEAD"};
                memcpy(p.h, h, sizeof(h));
                g_script.push_back(p);
                continue;
            }
        }
        {
            // <fotogramma> GAME <testo>: comando per il modulo del gioco (game::script_command)
            char w[16] = {};
            int pos = 0;
            if (sscanf(line, "%u %15s %n", &frame, w, &pos) >= 2 && _stricmp(w, "GAME") == 0) {
                std::string rest = line + pos;
                while (!rest.empty() && (rest.back() == '\n' || rest.back() == '\r' || rest.back() == ' ')) rest.pop_back();
                g_script.push_back({frame, Act::Game, 0, 0, rest});
                continue;
            }
        }
        a = b = 0;
        int n = sscanf(line, "%u %63s %d %d %d", &frame, key, &a, &b, &c3);
        if (n < 2) continue;
        std::string k = key;
        for (auto& ch : k) ch = (char)toupper((unsigned char)ch);
        if (k == "CAPTURE" || k == "CAPTURESTEPS" || k == "EXIT") {
            Act act = k == "CAPTURE" ? Act::Capture : k == "CAPTURESTEPS" ? Act::CaptureSteps : Act::Exit;
            g_script.push_back({frame, act, 0, 0, k});
            continue;
        }
        if (k == "CLICK" || k == "RCLICK" || k == "MOUSE" || k == "MOVE") {
            bool here = n < 4;  // CLICK senza coordinate: clic dove si trova il cursore (mouse relativo)
            if (here && (k == "MOUSE" || k == "MOVE")) { logf("input_file: '%s' vuole x y", key); continue; }
            if (here) a = b = INT_MIN;
            Act act = k == "CLICK" ? Act::Click : k == "RCLICK" ? Act::RClick : k == "MOUSE" ? Act::Mouse : Act::Move;
            Press p{frame, act, act == Act::RClick ? VK_RBUTTON : VK_LBUTTON, 15, key, a, b};
            g_script.push_back(p);
            continue;
        }
        int vk = key_from_name(key);
        if (!vk) { logf("input_file: tasto sconosciuto '%s'", key); continue; }
        g_script.push_back({frame, Act::Key, vk, (n >= 3 && a > 0) ? (unsigned)a : 6u, key});
    }
    fclose(f);
    logf("input_file %s: %zu pressioni", path.c_str(), g_script.size());
}

bool screenshot(IDirect3DDevice9* dev, const char* path) {
    IDirect3DSurface9* bb = nullptr;
    if (FAILED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb))) return false;
    D3DSURFACE_DESC d;
    bb->GetDesc(&d);
    IDirect3DSurface9* src = bb;
    IDirect3DSurface9* rt = nullptr;
    IDirect3DSurface9* sys = nullptr;
    bool ok = false;
    if (d.MultiSampleType != D3DMULTISAMPLE_NONE &&
        SUCCEEDED(dev->CreateRenderTarget(d.Width, d.Height, d.Format, D3DMULTISAMPLE_NONE, 0, FALSE, &rt, nullptr)) &&
        SUCCEEDED(dev->StretchRect(bb, nullptr, rt, nullptr, D3DTEXF_NONE)))
        src = rt;
    if (SUCCEEDED(dev->CreateOffscreenPlainSurface(d.Width, d.Height, d.Format, D3DPOOL_SYSTEMMEM, &sys, nullptr)) &&
        SUCCEEDED(dev->GetRenderTargetData(src, sys))) {
        std::vector<uint32_t> px;
        int w, h;
        if (surface_to_bgra(sys, px, w, h)) {
            for (auto& p : px) p |= 0xFF000000u;
            ok = write_bmp(path, px.data(), w, h, 1);
        }
    }
    if (sys) sys->Release();
    if (rt) rt->Release();
    bb->Release();
    return ok;
}

void on_frame(IDirect3DDevice9* dev, HWND window, unsigned draws) {
    const Config& c = cfg();
    // rilascio dei tasti tenuti
    for (size_t i = 0; i < g_held.size();) {
        if (g_frame >= g_held[i].release_at && (LONG)(GetTickCount() - g_held[i].release_ms) >= 0) { send_key(g_held[i].vk, true); g_held.erase(g_held.begin() + i); }
        else i++;
    }
    while (g_next < g_script.size()) {
        const Press& p = g_script[g_next];
        if (p.act == Act::Wait) {
            g_wait_ok = draws >= (unsigned)p.x ? g_wait_ok + 1 : 0;
            if (g_wait_ok < p.hold) break;
            g_base = g_frame;
            g_wait_ok = 0;
            g_next++;
            logf("input: WAIT draws %d soddisfatto (da %u fotogrammi): lo script riparte da 0", p.x, p.hold);
            continue;
        }
        if (g_base + p.frame > g_frame) break;
        bool is_input = p.act != Act::Capture && p.act != Act::CaptureSteps && p.act != Act::Exit && p.act != Act::Head && p.act != Act::Game;
        if (is_input) {
            // finestra appena riportata in primo piano: DirectInput riacquisisce i dispositivi e perde
            // l'input dei primi fotogrammi. Aspettiamo, spostando avanti il resto dello script.
            if (g_frame < g_focus_settle) break;
            if (!game_in_foreground(window)) {
                logf("input: %s SALTATO (la finestra del gioco non e' in primo piano)", p.name.c_str());
                g_next++;
                continue;
            }
            if (g_just_focused) {
                g_just_focused = false;
                g_focus_settle = g_frame + 20;
                g_base += 20;
                logf("input: aspetto 20 fotogrammi che il gioco riprenda l'input");
                break;
            }
        }
        g_next++;
        if (p.act == Act::Capture || p.act == Act::CaptureSteps) {
            capture::request(p.act == Act::CaptureSteps);
            logf("input: %s", p.name.c_str());
            continue;
        }
        if (p.act == Act::Head) {
            Config& cw = cfg();
            cw.preview_yaw = p.h[0]; cw.preview_pitch = p.h[1];
            cw.preview_x = p.h[2]; cw.preview_y = p.h[3]; cw.preview_z = p.h[4];
            logf("input: HEAD yaw %.0f pitch %.0f pos %.2f %.2f %.2f (testa finta della preview)", p.h[0], p.h[1], p.h[2], p.h[3], p.h[4]);
            continue;
        }
        if (p.act == Act::Game) {
            logf("input: GAME %s", p.name.c_str());
            game::script_command(p.name.c_str());
            continue;
        }
        if (p.act == Act::Exit) {
            logf("input: EXIT: chiudo il processo");
            TerminateProcess(GetCurrentProcess(), 0);
        }

        if (p.act == Act::Move) {
            send_mouse(MOUSEEVENTF_MOVE, p.x, p.y);
            logf("input: mouse spostato di %d,%d", p.x, p.y);
            continue;
        }
        if (p.act != Act::Key && p.x != INT_MIN) {
            mouse_to(window, p.x, p.y);
            if (p.act == Act::Mouse) { logf("input: mouse a %d,%d", p.x, p.y); continue; }
        }
        if (p.act != Act::Key && p.x == INT_MIN && window) {
            // clic "dove sta il cursore" del gioco (mouse relativo): i MOVE hanno spostato anche il cursore
            // di Windows, che puo' essere uscito dalla finestra. Lo rimettiamo dentro con SetCursorPos,
            // che non produce movimento per DirectInput.
            POINT pt;
            RECT rc;
            GetCursorPos(&pt);
            if (WindowFromPoint(pt) != window && GetClientRect(window, &rc)) {
                POINT c = {rc.right / 2, rc.bottom / 2};
                ClientToScreen(window, &c);
                SetCursorPos(c.x, c.y);
            }
        }
        send_key(p.vk, false);
        g_held.push_back({p.vk, g_frame + p.hold, GetTickCount() + 150});
        if (p.act == Act::Key) logf("input: %s per %u fotogrammi", p.name.c_str(), p.hold);
        else if (p.x == INT_MIN) logf("input: %s dove sta il cursore", p.name.c_str());
        else logf("input: %s a %d,%d", p.name.c_str(), p.x, p.y);
    }
}

void before_present(IDirect3DDevice9* dev) {
    const Config& c = cfg();
    unsigned f = g_frame + 1;  // numero che il fotogramma avra' dopo il Present
    if (c.screenshot_every > 0 && f % (unsigned)c.screenshot_every == 0) {
        std::string dir = c.work_dir + "pcvr_shots";
        CreateDirectoryA(dir.c_str(), nullptr);
        char path[MAX_PATH];
        snprintf(path, sizeof(path), "%s/%06u.bmp", dir.c_str(), f);
        screenshot(dev, path);
        if (stereo::enabled()) {
            snprintf(path, sizeof(path), "%s/%06u", dir.c_str(), f);
            stereo::request_dump(path);
        }
    }
}

} // namespace pcvr::autotest
