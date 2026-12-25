// Backend OpenXR: D3D11 nello stesso processo (32 bit), immagini dal device D3D9Ex del gioco tramite texture
// condivise. openxr_loader.dll e d3dcompiler_47.dll si caricano a runtime: se mancano il gioco parte
// lo stesso, senza VR (il log dice perche').
#define XR_NO_PROTOTYPES
#define XR_USE_PLATFORM_WIN32
#define XR_USE_GRAPHICS_API_D3D11
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <d3dcompiler.h>
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include <map>
#include <string>
#include <vector>
#include "backend.h"
#include "config.h"
#include "log.h"

namespace pcvr::vr {

namespace {

// --- funzioni OpenXR (caricate con xrGetInstanceProcAddr)
#define XR_FUNCS(X) \
    X(xrDestroyInstance) X(xrGetSystem) X(xrGetInstanceProperties) X(xrCreateSession) X(xrDestroySession) \
    X(xrBeginSession) X(xrEndSession) X(xrPollEvent) X(xrCreateReferenceSpace) X(xrEnumerateViewConfigurationViews) \
    X(xrEnumerateSwapchainFormats) X(xrCreateSwapchain) X(xrEnumerateSwapchainImages) X(xrAcquireSwapchainImage) \
    X(xrWaitSwapchainImage) X(xrReleaseSwapchainImage) X(xrWaitFrame) X(xrBeginFrame) X(xrEndFrame) X(xrLocateViews) \
    X(xrRequestExitSession) X(xrResultToString) \
    X(xrStringToPath) X(xrPathToString) X(xrCreateActionSet) X(xrCreateAction) X(xrSuggestInteractionProfileBindings) \
    X(xrCreateActionSpace) X(xrAttachSessionActionSets) X(xrSyncActions) X(xrGetActionStateBoolean) \
    X(xrGetActionStateFloat) X(xrGetActionStateVector2f) X(xrLocateSpace) X(xrGetCurrentInteractionProfile) \
    X(xrApplyHapticFeedback)

PFN_xrGetInstanceProcAddr p_xrGetInstanceProcAddr;
PFN_xrCreateInstance p_xrCreateInstance;
PFN_xrEnumerateInstanceExtensionProperties p_xrEnumerateInstanceExtensionProperties;
PFN_xrGetD3D11GraphicsRequirementsKHR p_xrGetD3D11GraphicsRequirementsKHR;
#define DECL(f) PFN_##f p_##f;
XR_FUNCS(DECL)
#undef DECL

pD3DCompile p_D3DCompile;

const char* BLIT_HLSL = R"(
Texture2D src : register(t0);
SamplerState smp : register(s0);
cbuffer P : register(b0) { float4 params; };   // x: 1 = da sRGB a lineare (swapchain sRGB)
void vs(uint id : SV_VertexID, out float4 pos : SV_Position, out float2 uv : TEXCOORD0) {
    uv = float2((id << 1) & 2, id & 2);
    pos = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
float3 lin(float3 c) { return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4); }
float4 ps(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    float4 c = src.Sample(smp, uv);
    if (params.x > 0.5) c.rgb = lin(c.rgb);
    return c;
}
)";

// Dove il caricatore OpenXR cerca il runtime, scritto nel log prima di xrCreateInstance: la variabile
// XR_RUNTIME_JSON (se c'e' vince lei), la chiave ActiveRuntime vista da un processo a 32 bit
// (HKLM\SOFTWARE\WOW6432Node\Khronos\OpenXR\1, diversa da quella a 64 bit che mostra SteamVR), se il file
// .json esiste e se esiste la dll che indica (library_path). Serve a capire l'errore -51 (RUNTIME_UNAVAILABLE).
bool file_exists(const std::string& p) {
    DWORD a = GetFileAttributesA(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

void log_runtime_manifest(const std::string& json) {
    bool ok = file_exists(json);
    logf("openxr: file del runtime %s: %s", json.c_str(), ok ? "esiste" : "NON ESISTE");
    if (!ok) return;
    HANDLE f = CreateFileA(json.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) { logf("openxr: file del runtime non leggibile (errore %lu)", GetLastError()); return; }
    char buf[8192] = {};
    DWORD n = 0;
    ReadFile(f, buf, sizeof(buf) - 1, &n, nullptr);
    CloseHandle(f);
    std::string s(buf, n);
    size_t k = s.find("\"library_path\"");
    size_t q1 = k == std::string::npos ? k : s.find('"', s.find(':', k) + 1);
    size_t q2 = q1 == std::string::npos ? q1 : s.find('"', q1 + 1);
    if (q2 == std::string::npos) { logf("openxr: library_path non trovato nel file del runtime"); return; }
    std::string lib;
    for (size_t i = q1 + 1; i < q2; i++) {   // toglie l'escape JSON delle barre
        if (s[i] == '\\' && i + 1 < q2 && (s[i + 1] == '\\' || s[i + 1] == '/')) i++;
        lib += s[i];
    }
    std::string full = lib;
    bool absolute = lib.size() > 1 && (lib[1] == ':' || (lib[0] == '\\' && lib[1] == '\\'));
    if (!absolute) {
        size_t sl = json.find_last_of("\\/");
        full = (sl == std::string::npos ? std::string() : json.substr(0, sl + 1)) + lib;
    }
    logf("openxr: dll del runtime %s: %s", full.c_str(), file_exists(full) ? "esiste" : "NON ESISTE");
}

void log_runtime_search() {
    char env[MAX_PATH * 2] = {};
    DWORD n = GetEnvironmentVariableA("XR_RUNTIME_JSON", env, sizeof(env));
    if (n > 0 && n < sizeof(env)) {
        logf("openxr: variabile XR_RUNTIME_JSON = %s (il caricatore usa questa, non il registro)", env);
        log_runtime_manifest(env);
        return;
    }
    logf("openxr: variabile XR_RUNTIME_JSON assente (normale)");
    HKEY h;
    const char* key = "SOFTWARE\\Khronos\\OpenXR\\1";
    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, key, 0, KEY_READ | KEY_WOW64_32KEY, &h) != ERROR_SUCCESS) {
        logf("openxr: chiave HKLM\\SOFTWARE\\WOW6432Node\\Khronos\\OpenXR\\1 assente: nessun runtime OpenXR per i "
             "programmi a 32 bit (in SteamVR: Impostazioni > OpenXR > imposta SteamVR come runtime OpenXR)");
        return;
    }
    char val[MAX_PATH * 2] = {};
    DWORD sz = sizeof(val) - 1, type = 0;
    LONG r = RegQueryValueExA(h, "ActiveRuntime", nullptr, &type, (BYTE*)val, &sz);
    RegCloseKey(h);
    if (r != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ)) {
        logf("openxr: valore ActiveRuntime assente nella chiave a 32 bit (WOW6432Node\\Khronos\\OpenXR\\1)");
        return;
    }
    std::string path = val;
    if (type == REG_EXPAND_SZ) {
        char ex[MAX_PATH * 2] = {};
        if (ExpandEnvironmentStringsA(val, ex, sizeof(ex))) path = ex;
    }
    logf("openxr: runtime per i programmi a 32 bit (WOW6432Node\\Khronos\\OpenXR\\1 ActiveRuntime) = %s", path.c_str());
    log_runtime_manifest(path);
}

struct Chain {
    XrSwapchain sc = XR_NULL_HANDLE;
    int w = 0, h = 0;
    std::vector<ID3D11RenderTargetView*> rtv;
};

class OpenXR : public Backend {
public:
    LUID luid_;
    XrInstance inst = XR_NULL_HANDLE;
    XrSystemId sys = XR_NULL_SYSTEM_ID;
    XrSession sess = XR_NULL_HANDLE;
    XrSpace local = XR_NULL_HANDLE;
    XrSessionState state = XR_SESSION_STATE_UNKNOWN;
    bool running = false;
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* ps = nullptr;
    ID3D11SamplerState* smp = nullptr;
    ID3D11Buffer* cb = nullptr;
    ID3D11BlendState* noblend = nullptr;
    int64_t fmt = 0;
    bool srgb = false;
    Chain eye[2], hud, screen;
    int rec_w = 0, rec_h = 0;
    std::map<HANDLE, ID3D11ShaderResourceView*> shared;
    // fotogramma
    bool frame_begun = false, should_render = false;
    XrTime display_time = 0;
    XrView views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
    // controller: azioni per mano (sottoazioni /user/hand/left e /right)
    struct Input {
        bool ok = false;
        XrActionSet set = XR_NULL_HANDLE;
        XrAction grip = XR_NULL_HANDLE;   // posa del palmo (per mettere le mani del gioco dove sono quelle vere)
        XrSpace grip_space[2] = {XR_NULL_HANDLE, XR_NULL_HANDLE};
        XrAction aim = XR_NULL_HANDLE, stick = XR_NULL_HANDLE, trigger = XR_NULL_HANDLE, squeeze = XR_NULL_HANDLE;
        XrAction primary = XR_NULL_HANDLE, secondary = XR_NULL_HANDLE, stick_click = XR_NULL_HANDLE, menu = XR_NULL_HANDLE;
        XrAction haptic = XR_NULL_HANDLE;   // vibrazione (uscita)
        XrPath hand[2] = {XR_NULL_PATH, XR_NULL_PATH};
        XrSpace aim_space[2] = {XR_NULL_HANDLE, XR_NULL_HANDLE};
        bool profile_logged = false;
    } in;

    const char* name() const override { return "openxr"; }
    bool needs_shared_textures() const override { return true; }

    void eye_size(int& w, int& h) override {
        float s = cfg().vr_render_scale;
        w = (int)(rec_w * s);
        h = (int)(rec_h * s);
    }

    bool check(XrResult r, const char* what) {
        if (XR_SUCCEEDED(r)) return true;
        char buf[XR_MAX_RESULT_STRING_SIZE] = {};
        if (inst && p_xrResultToString) p_xrResultToString(inst, r, buf);
        logf("openxr: %s fallito: %d %s", what, (int)r, buf);
        return false;
    }

    bool init() {
        std::string path = cfg().module_dir + "openxr_loader.dll";
        HMODULE lib = LoadLibraryA(path.c_str());
        if (!lib) lib = LoadLibraryA("openxr_loader.dll");
        if (!lib) { logf("openxr: openxr_loader.dll non trovata (va accanto all'exe del gioco)"); return false; }
        p_xrGetInstanceProcAddr = (PFN_xrGetInstanceProcAddr)GetProcAddress(lib, "xrGetInstanceProcAddr");
        if (!p_xrGetInstanceProcAddr) return false;
        p_xrGetInstanceProcAddr(XR_NULL_HANDLE, "xrCreateInstance", (PFN_xrVoidFunction*)&p_xrCreateInstance);
        p_xrGetInstanceProcAddr(XR_NULL_HANDLE, "xrEnumerateInstanceExtensionProperties", (PFN_xrVoidFunction*)&p_xrEnumerateInstanceExtensionProperties);

        XrInstanceCreateInfo ci{XR_TYPE_INSTANCE_CREATE_INFO};
        const char* exts[] = {XR_KHR_D3D11_ENABLE_EXTENSION_NAME};
        ci.enabledExtensionCount = 1;
        ci.enabledExtensionNames = exts;
        strcpy(ci.applicationInfo.applicationName, "PCVRMODTOOL");
        ci.applicationInfo.applicationVersion = 1;
        strcpy(ci.applicationInfo.engineName, "PCVRMODTOOL");
        ci.applicationInfo.apiVersion = XR_API_VERSION_1_0;
        log_runtime_search();
        XrResult cr = p_xrCreateInstance(&ci, &inst);
        if (cr == XR_ERROR_RUNTIME_UNAVAILABLE)
            logf("openxr: -51 = XR_ERROR_RUNTIME_UNAVAILABLE: nessun runtime OpenXR a 32 bit caricabile (vedi le righe "
                 "sopra: variabile, chiave del registro, file .json e dll)");
        if (!check(cr, "xrCreateInstance")) return false;
#define LOAD(f) p_xrGetInstanceProcAddr(inst, #f, (PFN_xrVoidFunction*)&p_##f);
        XR_FUNCS(LOAD)
#undef LOAD
        p_xrGetInstanceProcAddr(inst, "xrGetD3D11GraphicsRequirementsKHR", (PFN_xrVoidFunction*)&p_xrGetD3D11GraphicsRequirementsKHR);
        XrInstanceProperties ip{XR_TYPE_INSTANCE_PROPERTIES};
        p_xrGetInstanceProperties(inst, &ip);
        logf("openxr: runtime %s %u.%u.%u", ip.runtimeName, XR_VERSION_MAJOR(ip.runtimeVersion),
             XR_VERSION_MINOR(ip.runtimeVersion), XR_VERSION_PATCH(ip.runtimeVersion));

        XrSystemGetInfo sg{XR_TYPE_SYSTEM_GET_INFO};
        sg.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
        if (!check(p_xrGetSystem(inst, &sg, &sys), "xrGetSystem (visore collegato e SteamVR acceso?)")) return false;

        XrGraphicsRequirementsD3D11KHR req{XR_TYPE_GRAPHICS_REQUIREMENTS_D3D11_KHR};
        if (!check(p_xrGetD3D11GraphicsRequirementsKHR(inst, sys, &req), "xrGetD3D11GraphicsRequirementsKHR")) return false;
        if (memcmp(&req.adapterLuid, &luid_, sizeof(LUID)) != 0)
            logf("openxr: ATTENZIONE: il visore e' su un'altra scheda video rispetto al gioco: le texture condivise potrebbero non funzionare");
        if (!create_d3d11(req.adapterLuid)) return false;

        XrGraphicsBindingD3D11KHR gb{XR_TYPE_GRAPHICS_BINDING_D3D11_KHR};
        gb.device = dev;
        XrSessionCreateInfo sci{XR_TYPE_SESSION_CREATE_INFO};
        sci.next = &gb;
        sci.systemId = sys;
        if (!check(p_xrCreateSession(inst, &sci, &sess), "xrCreateSession")) return false;

        XrReferenceSpaceCreateInfo rs{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
        rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
        rs.poseInReferenceSpace.orientation.w = 1;
        if (!check(p_xrCreateReferenceSpace(sess, &rs, &local), "xrCreateReferenceSpace")) return false;
        in.ok = create_actions();
        logf("openxr: controller %s", in.ok ? "pronti (azioni per Touch, Index, Vive, simple)" : "NON disponibili");

        uint32_t n = 0;
        XrViewConfigurationView vcv[2] = {{XR_TYPE_VIEW_CONFIGURATION_VIEW}, {XR_TYPE_VIEW_CONFIGURATION_VIEW}};
        p_xrEnumerateViewConfigurationViews(inst, sys, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 2, &n, vcv);
        rec_w = (int)vcv[0].recommendedImageRectWidth;
        rec_h = (int)vcv[0].recommendedImageRectHeight;

        uint32_t nf = 0;
        p_xrEnumerateSwapchainFormats(sess, 0, &nf, nullptr);
        std::vector<int64_t> fmts(nf);
        p_xrEnumerateSwapchainFormats(sess, nf, &nf, fmts.data());
        fmt = 0;
        for (int64_t f : fmts)
            if (f == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || f == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) { fmt = f; break; }
        if (!fmt)
            for (int64_t f : fmts)
                if (f == DXGI_FORMAT_R8G8B8A8_UNORM || f == DXGI_FORMAT_B8G8R8A8_UNORM) { fmt = f; break; }
        if (!fmt && !fmts.empty()) fmt = fmts[0];
        srgb = fmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || fmt == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
        int ew, eh;
        eye_size(ew, eh);
        logf("openxr: occhi consigliati %dx%d, usati %dx%d (render_scale %.2f), formato %d (sRGB=%d)", rec_w, rec_h, ew, eh,
             cfg().vr_render_scale, (int)fmt, srgb);
        return make_chain(eye[0], ew, eh) && make_chain(eye[1], ew, eh);
    }

    bool create_d3d11(LUID luid) {
        IDXGIFactory1* f = nullptr;
        if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void**)&f))) return false;
        IDXGIAdapter1* ad = nullptr;
        for (UINT i = 0; f->EnumAdapters1(i, &ad) != DXGI_ERROR_NOT_FOUND; i++) {
            DXGI_ADAPTER_DESC1 d;
            ad->GetDesc1(&d);
            if (memcmp(&d.AdapterLuid, &luid, sizeof(LUID)) == 0) break;
            ad->Release();
            ad = nullptr;
        }
        f->Release();
        D3D_FEATURE_LEVEL fl[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
        HRESULT hr = D3D11CreateDevice(ad, ad ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, fl, 3,
                                       D3D11_SDK_VERSION, &dev, nullptr, &ctx);
        if (ad) ad->Release();
        if (FAILED(hr)) { logf("openxr: D3D11CreateDevice fallito 0x%08X", (unsigned)hr); return false; }

        HMODULE dc = LoadLibraryA("d3dcompiler_47.dll");
        p_D3DCompile = dc ? (pD3DCompile)GetProcAddress(dc, "D3DCompile") : nullptr;
        if (!p_D3DCompile) { logf("openxr: d3dcompiler_47.dll non trovata"); return false; }
        ID3DBlob *bv = nullptr, *bp = nullptr, *err = nullptr;
        if (FAILED(p_D3DCompile(BLIT_HLSL, strlen(BLIT_HLSL), "blit", nullptr, nullptr, "vs", "vs_4_0", 0, 0, &bv, &err)) ||
            FAILED(p_D3DCompile(BLIT_HLSL, strlen(BLIT_HLSL), "blit", nullptr, nullptr, "ps", "ps_4_0", 0, 0, &bp, &err))) {
            logf("openxr: shader: %s", err ? (const char*)err->GetBufferPointer() : "?");
            return false;
        }
        dev->CreateVertexShader(bv->GetBufferPointer(), bv->GetBufferSize(), nullptr, &vs);
        dev->CreatePixelShader(bp->GetBufferPointer(), bp->GetBufferSize(), nullptr, &ps);
        bv->Release();
        bp->Release();
        D3D11_SAMPLER_DESC sd = {};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        dev->CreateSamplerState(&sd, &smp);
        D3D11_BUFFER_DESC bd = {16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER};
        dev->CreateBuffer(&bd, nullptr, &cb);
        D3D11_BLEND_DESC bl = {};
        bl.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        dev->CreateBlendState(&bl, &noblend);
        return true;
    }

    XrPath path(const char* str) {
        XrPath r = XR_NULL_PATH;
        p_xrStringToPath(inst, str, &r);
        return r;
    }

    XrAction make_action(XrActionType t, const char* name, const char* label) {
        XrActionCreateInfo ci{XR_TYPE_ACTION_CREATE_INFO};
        ci.actionType = t;
        ci.countSubactionPaths = 2;
        ci.subactionPaths = in.hand;
        strcpy(ci.actionName, name);
        strcpy(ci.localizedActionName, label);
        XrAction a = XR_NULL_HANDLE;
        check(p_xrCreateAction(in.set, &ci, &a), name);
        return a;
    }

    // binding suggeriti: "l/..." e "r/..." = /user/hand/left|right/input/...
    void suggest(const char* profile, const std::vector<std::pair<XrAction, std::string>>& b) {
        std::vector<XrActionSuggestedBinding> v;
        for (auto& x : b) {
            std::string rest = x.second.substr(2);   // "output/..." = uscita (vibrazione), altrimenti ingresso
            std::string full = std::string("/user/hand/") + (x.second[0] == 'l' ? "left" : "right") +
                               (rest.compare(0, 7, "output/") == 0 ? "/" : "/input/") + rest;
            v.push_back({x.first, path(full.c_str())});
        }
        XrInteractionProfileSuggestedBinding sb{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
        sb.interactionProfile = path(profile);
        sb.countSuggestedBindings = (uint32_t)v.size();
        sb.suggestedBindings = v.data();
        XrResult r = p_xrSuggestInteractionProfileBindings(inst, &sb);
        if (XR_FAILED(r)) logf("openxr: binding per %s rifiutati (%d)", profile, (int)r);
    }

    bool create_actions() {
        XrActionSetCreateInfo si{XR_TYPE_ACTION_SET_CREATE_INFO};
        strcpy(si.actionSetName, "gioco");
        strcpy(si.localizedActionSetName, "Gioco");
        if (!check(p_xrCreateActionSet(inst, &si, &in.set), "xrCreateActionSet")) return false;
        in.hand[0] = path("/user/hand/left");
        in.hand[1] = path("/user/hand/right");
        in.aim = make_action(XR_ACTION_TYPE_POSE_INPUT, "mira", "Mira (mano)");
        in.grip = make_action(XR_ACTION_TYPE_POSE_INPUT, "palmo", "Palmo (mano)");
        in.stick = make_action(XR_ACTION_TYPE_VECTOR2F_INPUT, "levetta", "Levetta");
        in.trigger = make_action(XR_ACTION_TYPE_FLOAT_INPUT, "grilletto", "Grilletto");
        in.squeeze = make_action(XR_ACTION_TYPE_FLOAT_INPUT, "impugnatura", "Impugnatura");
        in.primary = make_action(XR_ACTION_TYPE_BOOLEAN_INPUT, "tasto_basso", "Tasto in basso (A/X, Croce/Quadrato)");
        in.secondary = make_action(XR_ACTION_TYPE_BOOLEAN_INPUT, "tasto_alto", "Tasto in alto (B/Y, Cerchio/Triangolo)");
        in.stick_click = make_action(XR_ACTION_TYPE_BOOLEAN_INPUT, "levetta_premuta", "Levetta premuta");
        in.menu = make_action(XR_ACTION_TYPE_BOOLEAN_INPUT, "menu", "Menu");
        in.haptic = make_action(XR_ACTION_TYPE_VIBRATION_OUTPUT, "vibrazione", "Vibrazione");
        auto both = [&](std::vector<std::pair<XrAction, std::string>> v, const char* trig, const char* sq, const char* stk) {
            for (const char* h : {"l/", "r/"}) {
                std::string H = h;
                v.push_back({in.aim, H + "aim/pose"});
                v.push_back({in.grip, H + "grip/pose"});
                v.push_back({in.haptic, H + "output/haptic"});
                v.push_back({in.trigger, H + trig});
                if (sq) v.push_back({in.squeeze, H + sq});
                if (stk) {
                    v.push_back({in.stick, H + stk});
                    v.push_back({in.stick_click, H + stk + "/click"});
                }
            }
            return v;
        };
        // PS VR2 Sense su SteamVR: SteamVR adatta i controller ai profili suggeriti (di solito quello Touch)
        suggest("/interaction_profiles/oculus/touch_controller", both({
            {in.primary, "l/x/click"}, {in.secondary, "l/y/click"}, {in.menu, "l/menu/click"},
            {in.primary, "r/a/click"}, {in.secondary, "r/b/click"}}, "trigger/value", "squeeze/value", "thumbstick"));
        suggest("/interaction_profiles/valve/index_controller", both({
            {in.primary, "l/a/click"}, {in.secondary, "l/b/click"}, {in.primary, "r/a/click"}, {in.secondary, "r/b/click"}},
            "trigger/value", "squeeze/value", "thumbstick"));
        suggest("/interaction_profiles/htc/vive_controller", both({{in.menu, "l/menu/click"}, {in.secondary, "r/menu/click"}},
            "trigger/value", "squeeze/click", "trackpad"));
        suggest("/interaction_profiles/khr/simple_controller", {
            {in.aim, "l/aim/pose"}, {in.aim, "r/aim/pose"}, {in.grip, "l/grip/pose"}, {in.grip, "r/grip/pose"}, {in.trigger, "l/select/click"}, {in.trigger, "r/select/click"},
            {in.menu, "l/menu/click"}, {in.secondary, "r/menu/click"}, {in.haptic, "l/output/haptic"}, {in.haptic, "r/output/haptic"}});
        for (int h = 0; h < 2; h++) {
            XrActionSpaceCreateInfo asi{XR_TYPE_ACTION_SPACE_CREATE_INFO};
            asi.action = in.aim;
            asi.subactionPath = in.hand[h];
            asi.poseInActionSpace.orientation.w = 1;
            check(p_xrCreateActionSpace(sess, &asi, &in.aim_space[h]), "xrCreateActionSpace");
            asi.action = in.grip;
            check(p_xrCreateActionSpace(sess, &asi, &in.grip_space[h]), "xrCreateActionSpace (palmo)");
        }
        XrSessionActionSetsAttachInfo at{XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO};
        at.countActionSets = 1;
        at.actionSets = &in.set;
        return check(p_xrAttachSessionActionSets(sess, &at), "xrAttachSessionActionSets");
    }

    bool get_bool(XrAction a, int h) {
        XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
        gi.action = a;
        gi.subactionPath = in.hand[h];
        XrActionStateBoolean st{XR_TYPE_ACTION_STATE_BOOLEAN};
        return XR_SUCCEEDED(p_xrGetActionStateBoolean(sess, &gi, &st)) && st.isActive && st.currentState;
    }
    float get_float(XrAction a, int h) {
        XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
        gi.action = a;
        gi.subactionPath = in.hand[h];
        XrActionStateFloat st{XR_TYPE_ACTION_STATE_FLOAT};
        return XR_SUCCEEDED(p_xrGetActionStateFloat(sess, &gi, &st)) && st.isActive ? st.currentState : 0.0f;
    }

    void haptic(int hand, float amplitude, float seconds) override {
        if (!in.ok || !running || !in.haptic || hand < 0 || hand > 1) return;
        XrHapticVibration v{XR_TYPE_HAPTIC_VIBRATION};
        v.amplitude = amplitude;
        v.duration = (XrDuration)(seconds * 1e9);
        v.frequency = XR_FREQUENCY_UNSPECIFIED;
        XrHapticActionInfo hi{XR_TYPE_HAPTIC_ACTION_INFO};
        hi.action = in.haptic;
        hi.subactionPath = in.hand[hand];
        XrResult r = p_xrApplyHapticFeedback(sess, &hi, (const XrHapticBaseHeader*)&v);
        static int bad = 0;
        if (XR_FAILED(r) && bad++ < 3) logf("openxr: vibrazione rifiutata (%d)", (int)r);
    }

    bool hands(HandState out[2]) override {
        if (!in.ok || !running || !frame_begun) return false;
        XrActiveActionSet as{in.set, XR_NULL_PATH};
        XrActionsSyncInfo sync{XR_TYPE_ACTIONS_SYNC_INFO};
        sync.countActiveActionSets = 1;
        sync.activeActionSets = &as;
        if (XR_FAILED(p_xrSyncActions(sess, &sync))) return false;   // (senza focus: XR_SESSION_NOT_FOCUSED)
        if (!in.profile_logged) {
            for (int h = 0; h < 2; h++) {
                XrInteractionProfileState ps{XR_TYPE_INTERACTION_PROFILE_STATE};
                if (XR_SUCCEEDED(p_xrGetCurrentInteractionProfile(sess, in.hand[h], &ps)) && ps.interactionProfile) {
                    char buf[256] = {};
                    uint32_t n = 0;
                    p_xrPathToString(inst, ps.interactionProfile, sizeof(buf), &n, buf);
                    logf("openxr: mano %s: profilo %s", h ? "destra" : "sinistra", buf);
                    in.profile_logged = true;
                }
            }
        }
        for (int h = 0; h < 2; h++) {
            HandState& o = out[h];
            o = HandState{};
            XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
            if (XR_SUCCEEDED(p_xrLocateSpace(in.aim_space[h], local, display_time, &loc)) &&
                (loc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT) && (loc.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT)) {
                o.active = true;
                o.q = vm::from_xr_q(loc.pose.orientation.x, loc.pose.orientation.y, loc.pose.orientation.z, loc.pose.orientation.w);
                o.p = vm::from_xr(loc.pose.position.x, loc.pose.position.y, loc.pose.position.z);
                // palmo rispetto alla mira (spazio del controller)
                XrSpaceLocation gl{XR_TYPE_SPACE_LOCATION};
                if (in.grip_space[h] && XR_SUCCEEDED(p_xrLocateSpace(in.grip_space[h], in.aim_space[h], display_time, &gl)) &&
                    (gl.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT)) {
                    o.grip_ok = true;
                    o.gp = vm::from_xr(gl.pose.position.x, gl.pose.position.y, gl.pose.position.z);
                    static int said[2] = {};
                    if (said[h]++ == 200)
                        logf("openxr: mano %s: palmo (grip) rispetto alla mira %.3f %.3f %.3f m (x destra, y su, z avanti)",
                             h ? "destra" : "sinistra", o.gp.x, o.gp.y, o.gp.z);
                }
            }
            XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
            gi.action = in.stick;
            gi.subactionPath = in.hand[h];
            XrActionStateVector2f v{XR_TYPE_ACTION_STATE_VECTOR2F};
            if (XR_SUCCEEDED(p_xrGetActionStateVector2f(sess, &gi, &v)) && v.isActive) { o.stick_x = v.currentState.x; o.stick_y = v.currentState.y; }
            o.trigger = get_float(in.trigger, h);
            o.squeeze = get_float(in.squeeze, h);
            o.primary = get_bool(in.primary, h);
            o.secondary = get_bool(in.secondary, h);
            o.stick_click = get_bool(in.stick_click, h);
            o.menu = get_bool(in.menu, h);
        }
        return true;
    }

    bool make_chain(Chain& c, int w, int h) {
        XrSwapchainCreateInfo sc{XR_TYPE_SWAPCHAIN_CREATE_INFO};
        sc.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
        sc.format = fmt;
        sc.sampleCount = 1;
        sc.width = w;
        sc.height = h;
        sc.faceCount = 1;
        sc.arraySize = 1;
        sc.mipCount = 1;
        if (!check(p_xrCreateSwapchain(sess, &sc, &c.sc), "xrCreateSwapchain")) return false;
        uint32_t n = 0;
        p_xrEnumerateSwapchainImages(c.sc, 0, &n, nullptr);
        std::vector<XrSwapchainImageD3D11KHR> imgs(n, {XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR});
        p_xrEnumerateSwapchainImages(c.sc, n, &n, (XrSwapchainImageBaseHeader*)imgs.data());
        for (auto& im : imgs) {
            D3D11_RENDER_TARGET_VIEW_DESC rd = {};
            rd.Format = (DXGI_FORMAT)fmt;
            rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
            ID3D11RenderTargetView* v = nullptr;
            dev->CreateRenderTargetView(im.texture, &rd, &v);
            c.rtv.push_back(v);
        }
        c.w = w;
        c.h = h;
        return true;
    }

    void forget_shared() override {
        for (auto& kv : shared) if (kv.second) kv.second->Release();
        shared.clear();
    }

    ID3D11ShaderResourceView* open_shared(HANDLE h) {
        if (!h) return nullptr;
        auto it = shared.find(h);
        if (it != shared.end()) return it->second;
        ID3D11Texture2D* t = nullptr;
        ID3D11ShaderResourceView* srv = nullptr;
        if (SUCCEEDED(dev->OpenSharedResource(h, __uuidof(ID3D11Texture2D), (void**)&t))) {
            dev->CreateShaderResourceView(t, nullptr, &srv);
            t->Release();
        } else {
            logf("openxr: OpenSharedResource fallito per %p", h);
        }
        shared[h] = srv;
        return srv;
    }

    void blit(Chain& c, HANDLE src) {
        ID3D11ShaderResourceView* srv = open_shared(src);
        uint32_t idx = 0;
        if (!XR_SUCCEEDED(p_xrAcquireSwapchainImage(c.sc, nullptr, &idx))) return;
        XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
        wi.timeout = XR_INFINITE_DURATION;
        p_xrWaitSwapchainImage(c.sc, &wi);
        if (srv) {
            float params[4] = {srgb ? 1.0f : 0.0f, 0, 0, 0};
            ctx->UpdateSubresource(cb, 0, nullptr, params, 0, 0);
            D3D11_VIEWPORT vp = {0, 0, (float)c.w, (float)c.h, 0, 1};
            ctx->OMSetRenderTargets(1, &c.rtv[idx], nullptr);
            ctx->OMSetBlendState(noblend, nullptr, 0xFFFFFFFF);
            ctx->RSSetViewports(1, &vp);
            ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            ctx->IASetInputLayout(nullptr);
            ctx->VSSetShader(vs, nullptr, 0);
            ctx->PSSetShader(ps, nullptr, 0);
            ctx->PSSetShaderResources(0, 1, &srv);
            ctx->PSSetSamplers(0, 1, &smp);
            ctx->PSSetConstantBuffers(0, 1, &cb);
            ctx->Draw(3, 0);
            ID3D11ShaderResourceView* none = nullptr;
            ctx->PSSetShaderResources(0, 1, &none);
        }
        XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        p_xrReleaseSwapchainImage(c.sc, &ri);
    }

    bool exit_req = false;
    bool exit_requested() const override { return exit_req; }
    bool space_changed = false;
    bool take_space_changed() override { bool r = space_changed; space_changed = false; return r; }

    void poll() {
        XrEventDataBuffer ev{XR_TYPE_EVENT_DATA_BUFFER};
        while (p_xrPollEvent(inst, &ev) == XR_SUCCESS) {
            if (ev.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
                auto* s = (XrEventDataSessionStateChanged*)&ev;
                state = s->state;
                static const char* names[] = {"?", "IDLE", "READY", "SYNCHRONIZED (in attesa che il visore mostri l'app)", "VISIBLE", "FOCUSED (immagini nel visore)", "STOPPING", "LOSS_PENDING", "EXITING"};
                logf("openxr: sessione %s", state >= 0 && state <= 8 ? names[state] : "?");
                if (state == XR_SESSION_STATE_READY) {
                    XrSessionBeginInfo bi{XR_TYPE_SESSION_BEGIN_INFO};
                    bi.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                    running = check(p_xrBeginSession(sess, &bi), "xrBeginSession");
                } else if (state == XR_SESSION_STATE_EXITING || state == XR_SESSION_STATE_LOSS_PENDING) {
                    exit_req = true;
                } else if (state == XR_SESSION_STATE_STOPPING) {
                    p_xrEndSession(sess);
                    running = false;
                }
            } else if (ev.type == XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING) {
                auto* r = (XrEventDataReferenceSpaceChangePending*)&ev;
                logf("openxr: il sistema ha cambiato il riferimento (spazio %d, ricentro di SteamVR o del visore): ricentro anche la mod",
                     (int)r->referenceSpaceType);
                space_changed = true;
            } else if (ev.type == XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING) {
                logf("openxr: il runtime si sta chiudendo");
                running = false;
                exit_req = true;
            }
            ev = {XR_TYPE_EVENT_DATA_BUFFER};
        }
    }

    bool begin_frame(EyeView out[2]) override {
        poll();
        frame_begun = false;
        if (!running) return false;
        XrFrameState fs{XR_TYPE_FRAME_STATE};
        XrFrameWaitInfo fw{XR_TYPE_FRAME_WAIT_INFO};
        if (!check(p_xrWaitFrame(sess, &fw, &fs), "xrWaitFrame")) return false;
        XrFrameBeginInfo fb{XR_TYPE_FRAME_BEGIN_INFO};
        if (!check(p_xrBeginFrame(sess, &fb), "xrBeginFrame")) return false;
        frame_begun = true;
        display_time = fs.predictedDisplayTime;
        should_render = fs.shouldRender == XR_TRUE;
        if (!should_render) return false;
        XrViewLocateInfo li{XR_TYPE_VIEW_LOCATE_INFO};
        li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
        li.displayTime = display_time;
        li.space = local;
        XrViewState vs{XR_TYPE_VIEW_STATE};
        uint32_t n = 0;
        if (!check(p_xrLocateViews(sess, &li, &vs, 2, &n, views), "xrLocateViews") || n != 2) { should_render = false; return false; }
        if (!(vs.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT)) { should_render = false; return false; }  // tracking perso
        for (int e = 0; e < 2; e++) {
            const XrPosef& p = views[e].pose;
            out[e].q = vm::from_xr_q(p.orientation.x, p.orientation.y, p.orientation.z, p.orientation.w);
            out[e].p = vm::from_xr(p.position.x, p.position.y, p.position.z);
            out[e].tl = tanf(views[e].fov.angleLeft);
            out[e].tr = tanf(views[e].fov.angleRight);
            out[e].td = tanf(views[e].fov.angleDown);
            out[e].tu = tanf(views[e].fov.angleUp);
        }
        return true;
    }

    // posa di un pannello davanti al giocatore ricentrato (in coordinate OpenXR)
    XrPosef panel_pose(float yaw, const vm::Vec3& pos, float dist, float down) {
        float s = sinf(yaw), c = cosf(yaw);
        vm::Vec3 lh{pos.x + s * dist, pos.y - down, pos.z + c * dist};
        XrPosef p;
        p.position = {lh.x, lh.y, -lh.z};
        p.orientation = {0, -sinf(yaw / 2), 0, cosf(yaw / 2)};
        return p;
    }

    void end_frame(const FrameSubmit& f) override {
        if (!frame_begun) return;
        const Config& c = cfg();
        XrCompositionLayerProjectionView pv[2] = {{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}, {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}};
        XrCompositionLayerProjection proj{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
        XrCompositionLayerQuad quad_hud{XR_TYPE_COMPOSITION_LAYER_QUAD}, quad_screen{XR_TYPE_COMPOSITION_LAYER_QUAD};
        std::vector<XrCompositionLayerBaseHeader*> layers;
        if (should_render && f.eye[0]) {
            if (!hud.sc && f.bb_w) { make_chain(hud, f.bb_w, f.bb_h); make_chain(screen, f.bb_w, f.bb_h); }
            if (f.is3d) {
                for (int e = 0; e < 2; e++) {
                    blit(eye[e], f.eye[e]);
                    pv[e].pose = views[e].pose;
                    pv[e].fov = views[e].fov;
                    pv[e].subImage.swapchain = eye[e].sc;
                    pv[e].subImage.imageRect = {{0, 0}, {eye[e].w, eye[e].h}};
                }
                proj.space = local;
                proj.viewCount = 2;
                proj.views = pv;
                layers.push_back((XrCompositionLayerBaseHeader*)&proj);
                if (hud.sc && !f.hud_in_eyes) {
                    blit(hud, f.hud);
                    quad_hud.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
                    quad_hud.space = local;
                    quad_hud.subImage.swapchain = hud.sc;
                    quad_hud.subImage.imageRect = {{0, 0}, {hud.w, hud.h}};
                    quad_hud.pose = panel_pose(f.hud_yaw, f.hud_pos, c.vr_hud_distance, c.vr_hud_down);
                    quad_hud.size = {c.vr_hud_width, c.vr_hud_width * hud.h / hud.w};
                    layers.push_back((XrCompositionLayerBaseHeader*)&quad_hud);
                }
            } else if (screen.sc) {
                blit(screen, f.screen);
                quad_screen.space = local;
                quad_screen.subImage.swapchain = screen.sc;
                quad_screen.subImage.imageRect = {{0, 0}, {screen.w, screen.h}};
                quad_screen.pose = panel_pose(f.screen_yaw, f.screen_pos, c.vr_screen_distance, 0);
                quad_screen.size = {c.vr_screen_width, c.vr_screen_width * screen.h / screen.w};
                layers.push_back((XrCompositionLayerBaseHeader*)&quad_screen);
            }
            ctx->Flush();
        }
        XrFrameEndInfo fe{XR_TYPE_FRAME_END_INFO};
        fe.displayTime = display_time;
        fe.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        fe.layerCount = (uint32_t)layers.size();
        fe.layers = layers.data();
        check(p_xrEndFrame(sess, &fe), "xrEndFrame");
        frame_begun = false;
    }
};

} // namespace

Backend* create_openxr(LUID adapter) {
    auto* b = new OpenXR();
    b->luid_ = adapter;
    if (!b->init()) {
        delete b;  // (le risorse create restano: succede una volta sola, all'avvio)
        return nullptr;
    }
    return b;
}

} // namespace pcvr::vr
