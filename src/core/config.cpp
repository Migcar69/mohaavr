#include "config.h"
#include "log.h"
#include <windows.h>
#include <cstdlib>
#include <cctype>

namespace pcvr {

static Config g_cfg;
Config& cfg() { return g_cfg; }

static std::string trim(std::string s) {
    while (!s.empty() && isspace((unsigned char)s.back())) s.pop_back();
    size_t i = 0;
    while (i < s.size() && isspace((unsigned char)s[i])) ++i;
    return s.substr(i);
}

static std::string lower(std::string s) {
    for (auto& c : s) c = (char)tolower((unsigned char)c);
    return s;
}

// "F11", "f1".."f24", "0x7A", "122", "Home", "Insert"... -> codice VK
int parse_key(const std::string& in) {
    std::string s = lower(trim(in));
    if (s.empty() || s == "none" || s == "0") return 0;
    if (s[0] == 'f' && s.size() >= 2 && isdigit((unsigned char)s[1])) {
        int n = atoi(s.c_str() + 1);
        if (n >= 1 && n <= 24) return VK_F1 + n - 1;
    }
    if (s.rfind("0x", 0) == 0) return (int)strtol(s.c_str(), nullptr, 16);
    if (isdigit((unsigned char)s[0])) return atoi(s.c_str());
    struct { const char* n; int vk; } names[] = {
        {"home", VK_HOME}, {"end", VK_END}, {"insert", VK_INSERT}, {"delete", VK_DELETE},
        {"pageup", VK_PRIOR}, {"pagedown", VK_NEXT}, {"pause", VK_PAUSE}, {"scrolllock", VK_SCROLL},
        {"numpad0", VK_NUMPAD0}, {"multiply", VK_MULTIPLY}, {"add", VK_ADD}, {"subtract", VK_SUBTRACT},
    };
    for (auto& k : names) if (s == k.n) return k.vk;
    if (s.size() == 1 && isalnum((unsigned char)s[0])) return toupper((unsigned char)s[0]);
    return 0;
}

static std::string ini_get(const std::string& path, const char* sec, const char* key, const char* def) {
    char buf[1024];
    GetPrivateProfileStringA(sec, key, def, buf, sizeof(buf), path.c_str());
    // commenti a fine riga:  valore ; commento
    std::string v = buf;
    size_t c = v.find(';');
    if (c != std::string::npos) v = v.substr(0, c);
    return trim(v);
}

static bool to_bool(const std::string& v, bool def) {
    std::string s = lower(v);
    if (s.empty()) return def;
    return s == "1" || s == "true" || s == "yes" || s == "on" || s == "si";
}

static int to_int(const std::string& v, int def) {
    if (v.empty()) return def;
    return atoi(v.c_str());
}

void load_config(void* module_handle) {
    char path[MAX_PATH] = {};
    GetModuleFileNameA((HMODULE)module_handle, path, MAX_PATH);
    std::string dir = path;
    dir = dir.substr(0, dir.find_last_of("\\/") + 1);
    g_cfg.module_dir = dir;

    std::string ini = dir + "pcvr.ini";
    if (const char* e = getenv("PCVR_INI")) if (*e) ini = e;
    g_cfg.ini_path = ini;
    {
        char full[MAX_PATH] = {};
        GetFullPathNameA(ini.c_str(), MAX_PATH, full, nullptr);
        std::string f = full;
        g_cfg.work_dir = f.substr(0, f.find_last_of("\\/") + 1);
    }

    auto S = [&](const char* sec, const char* key, const char* def = "") { return ini_get(ini, sec, key, def); };
    Config& c = g_cfg;
    c.windowed            = to_bool(S("display", "windowed"), c.windowed);
    c.window_border       = to_bool(S("display", "window_border"), c.window_border);
    c.strip_pure_device   = to_bool(S("display", "strip_pure_device"), c.strip_pure_device);
    c.d3d9_dll            = S("display", "d3d9_dll");
    c.fps_limit           = to_int(S("display", "fps_limit"), c.fps_limit);
    c.dpi_aware           = to_bool(S("display", "dpi_aware"), c.dpi_aware);
    c.hook_inline         = S("display", "hook_mode") == "inline";
    c.always_active       = to_bool(S("display", "always_active"), c.always_active);
    c.log_crashes         = to_bool(S("test", "log_crashes"), c.log_crashes);
    c.game_gamma          = to_bool(S("display", "game_gamma"), c.game_gamma);

    std::string k = S("capture", "key");
    if (!k.empty()) c.capture_key = parse_key(k);
    k = S("capture", "steps_key");
    if (!k.empty()) c.capture_steps_key = parse_key(k);
    {
        std::string v = S("capture", "at_frame");
        c.capture_frames.clear();
        for (size_t p = 0; p < v.size();) {
            size_t e = v.find(',', p);
            std::string item = trim(v.substr(p, e == std::string::npos ? std::string::npos : e - p));
            if (!item.empty() && atoi(item.c_str()) >= 0) c.capture_frames.push_back(atoi(item.c_str()));
            if (e == std::string::npos) break;
            p = e + 1;
        }
        c.capture_at_frame = c.capture_frames.empty() ? -1 : c.capture_frames[0];
    }
    c.capture_steps       = to_bool(S("capture", "steps"), c.capture_steps);
    c.capture_steps_scale = to_int(S("capture", "steps_scale"), c.capture_steps_scale);
    c.capture_steps_max   = to_int(S("capture", "steps_max"), c.capture_steps_max);
    c.capture_vertices    = to_bool(S("capture", "vertices"), c.capture_vertices);
    c.capture_textures    = to_bool(S("capture", "textures"), c.capture_textures);
    c.capture_dir         = S("capture", "dir");
    if (c.capture_dir.empty()) c.capture_dir = c.work_dir + "pcvr_captures";
    if (c.capture_steps_scale < 1) c.capture_steps_scale = 1;

    c.registry_redirect   = to_bool(S("compat", "registry_redirect"), c.registry_redirect);
    c.log_registry        = to_bool(S("compat", "log_registry"), c.log_registry);
    c.log_files           = to_bool(S("compat", "log_files"), c.log_files);
    c.log_dinput          = to_bool(S("input", "log_dinput"), c.log_dinput);

    c.vr_enabled          = to_bool(S("vr", "enabled"), c.vr_enabled);
    { std::string b = lower(S("vr", "backend")); if (!b.empty()) c.vr_backend = b; }
    auto F = [&](const char* sec, const char* key, float def) { std::string v = S(sec, key); return v.empty() ? def : (float)atof(v.c_str()); };
    c.vr_render_scale     = F("vr", "render_scale", c.vr_render_scale);
    c.vr_units_per_meter  = F("vr", "units_per_meter", c.vr_units_per_meter);
    c.vr_shader_wvp       = to_int(S("vr", "shader_wvp"), c.vr_shader_wvp);
    c.vr_min_3d_draws     = to_int(S("vr", "min_3d_draws"), c.vr_min_3d_draws);
    c.vr_background_2d    = to_bool(S("vr", "background_2d"), c.vr_background_2d);
    c.vr_hud_distance     = F("vr", "hud_distance", c.vr_hud_distance);
    c.vr_hud_width        = F("vr", "hud_width", c.vr_hud_width);
    c.vr_hud_down         = F("vr", "hud_down", c.vr_hud_down);
    c.vr_hud_follow       = F("vr", "hud_follow", c.vr_hud_follow ? 1.0f : 0.0f) != 0;
    {
        std::string a = lower(S("vr", "hud_attach"));
        if (a == "mano_sinistra" || a == "sinistra" || a == "1") c.vr_hud_attach = 1;
        else if (a == "mano_destra" || a == "destra" || a == "2") c.vr_hud_attach = 2;
        else if (!a.empty()) c.vr_hud_attach = 0;
        c.vr_hud_hand_width = F("vr", "hud_hand_width", c.vr_hud_hand_width);
        c.vr_hud_hand_tilt = F("vr", "hud_hand_tilt", c.vr_hud_hand_tilt);
        std::string o = S("vr", "hud_hand_offset");
        if (!o.empty()) sscanf(o.c_str(), "%f %f %f", &c.vr_hud_hand_offset[0], &c.vr_hud_hand_offset[1], &c.vr_hud_hand_offset[2]);
    }
    c.vr_screen_follow    = (int)F("vr", "screen_follow", (float)c.vr_screen_follow);
    c.vr_screen_distance  = F("vr", "screen_distance", c.vr_screen_distance);
    c.vr_screen_width     = F("vr", "screen_width", c.vr_screen_width);
    c.vr_mirror           = to_bool(S("vr", "mirror"), c.vr_mirror);
    c.vr_left_handed      = to_bool(S("vr", "left_handed"), c.vr_left_handed);
    c.vr_keep_eye_target  = to_bool(S("vr", "keep_eye_target"), c.vr_keep_eye_target);
    c.vr_lh_swap_sticks   = to_bool(S("vr", "left_handed_swap_sticks"), c.vr_lh_swap_sticks);
    c.vr_lh_swap_buttons  = to_bool(S("vr", "left_handed_swap_buttons"), c.vr_lh_swap_buttons);
    c.vr_gamma            = F("vr", "gamma", c.vr_gamma);
    c.vr_brightness       = F("vr", "brightness", c.vr_brightness);
    c.vr_black_lift       = F("vr", "black_lift", c.vr_black_lift);
    c.vr_vignette_radius  = F("vr", "vignette_radius", c.vr_vignette_radius);
    c.window_gamma        = F("display", "window_gamma", c.window_gamma);
    c.vr_cockpit_near     = F("vr", "cockpit_near", c.vr_cockpit_near);
    c.vr_cockpit_far      = F("vr", "cockpit_far", c.vr_cockpit_far);
    c.vr_cockpit_depth    = F("vr", "cockpit_depth", c.vr_cockpit_depth);
    c.vr_pret             = to_bool(S("vr", "pretransformed"), c.vr_pret);
    c.vr_pret_fov         = F("vr", "pretransformed_fov", c.vr_pret_fov);
    c.vr_pret_near        = F("vr", "pretransformed_near", c.vr_pret_near);
    c.vr_pret_far         = F("vr", "pretransformed_far", c.vr_pret_far);
    c.vr_pret_2d_z        = F("vr", "pretransformed_2d_z", c.vr_pret_2d_z);
    { std::string k2 = S("vr", "recenter_key"); if (!k2.empty()) c.vr_recenter_key = parse_key(k2); }
    c.preview_eye_w       = to_int(S("vr_preview", "eye_width"), c.preview_eye_w);
    c.preview_eye_h       = to_int(S("vr_preview", "eye_height"), c.preview_eye_h);
    c.preview_fov         = F("vr_preview", "fov", c.preview_fov);
    c.preview_ipd         = F("vr_preview", "ipd", c.preview_ipd);
    c.preview_yaw         = F("vr_preview", "yaw", c.preview_yaw);
    c.preview_pitch       = F("vr_preview", "pitch", c.preview_pitch);
    c.preview_x           = F("vr_preview", "x", c.preview_x);
    c.preview_y           = F("vr_preview", "y", c.preview_y);
    c.preview_z           = F("vr_preview", "z", c.preview_z);
    // PCVR_VR=off (Gioca su PC.bat) | openxr | preview: sostituisce [vr] enabled/backend
    if (const char* e = getenv("PCVR_VR")) {
        std::string v = lower(e);
        if (v == "off" || v == "0") c.vr_enabled = false;
        else { c.vr_enabled = true; c.vr_backend = v; }
    }
#if defined(PCVR_AA_ONLY) || defined(PCVR_NO_BREAKTHROUGH)
    // release (CMake): PCVR_AA_ONLY = solo Allied Assault (con Spearhead / Breakthrough niente VR, gioco normale a
    // monitor, anche con PCVR_VR); PCVR_NO_BREAKTHROUGH = Allied Assault e Spearhead, Breakthrough no (mai provato)
    {
        char ep[MAX_PATH] = {};
        GetModuleFileNameA(nullptr, ep, MAX_PATH);
        std::string en = lower(ep);
        if (en.find("breakthrough") != std::string::npos) c.vr_enabled = false;
#ifdef PCVR_AA_ONLY
        if (en.find("spearhead") != std::string::npos) c.vr_enabled = false;
#endif
    }
#endif

    c.exit_after_frame    = to_int(S("test", "exit_after_frame"), c.exit_after_frame);
    c.log_every_seconds   = to_int(S("test", "log_every_seconds"), c.log_every_seconds);
    c.input_file          = S("test", "input_file");
    c.input_take_focus    = to_bool(S("test", "input_take_focus"), c.input_take_focus);
    c.screenshot_every    = to_int(S("test", "screenshot_every"), c.screenshot_every);

    // variabili d'ambiente per le prove automatiche (hanno la precedenza sull'ini)
    if (const char* e = getenv("PCVR_CAPTURE_AT_FRAME")) { c.capture_at_frame = atoi(e); c.capture_frames = {c.capture_at_frame}; }
    if (const char* e = getenv("PCVR_CAPTURE_STEPS")) c.capture_steps = to_bool(e, c.capture_steps);
    if (const char* e = getenv("PCVR_EXIT_AFTER_FRAME")) c.exit_after_frame = atoi(e);
    if (const char* e = getenv("PCVR_CAPTURE_DIR")) if (*e) c.capture_dir = e;
}

} // namespace pcvr
