#include "compat.h"
#include "config.h"
#include "iat.h"
#include "log.h"
#include <map>
#include <mutex>
#include <string>

namespace pcvr::compat {

namespace {

const char* VIRT_ROOT = "Software\\PCVRMODTOOL\\HKLM\\";

std::mutex g_mtx;
std::map<HKEY, std::string> g_keys;  // chiavi HKLM aperte dal gioco -> percorso (per il log)

decltype(&RegOpenKeyExA) o_RegOpenKeyExA;
decltype(&RegOpenKeyExW) o_RegOpenKeyExW;
decltype(&RegOpenKeyA) o_RegOpenKeyA;
decltype(&RegCreateKeyExA) o_RegCreateKeyExA;
decltype(&RegQueryValueExA) o_RegQueryValueExA;
decltype(&RegQueryValueExW) o_RegQueryValueExW;
decltype(&RegCloseKey) o_RegCloseKey;
decltype(&CreateFileA) o_CreateFileA;
decltype(&CreateFileW) o_CreateFileW;

std::string narrow(const wchar_t* w) {
    if (!w) return "";
    int n = WideCharToMultiByte(CP_ACP, 0, w, -1, nullptr, 0, nullptr, nullptr);
    std::string s(n > 0 ? n - 1 : 0, '\0');
    if (n > 1) WideCharToMultiByte(CP_ACP, 0, w, -1, &s[0], n, nullptr, nullptr);
    return s;
}

// Prova la chiave virtuale: ritorna true (e *out) se esiste in HKCU\Software\PCVRMODTOOL\HKLM\...
bool open_virtual(const std::string& sub, REGSAM sam, PHKEY out) {
    if (!cfg().registry_redirect || sub.empty()) return false;
    std::string v = VIRT_ROOT + sub;
    REGSAM s = sam & ~(KEY_WOW64_64KEY | KEY_WOW64_32KEY);
    return o_RegOpenKeyExA(HKEY_CURRENT_USER, v.c_str(), 0, s, out) == ERROR_SUCCESS;
}

void remember(HKEY k, const std::string& path, LONG r, bool virt) {
    if (!cfg().log_registry) return;
    logf("registro: apre HKLM\\%s -> %s%s", path.c_str(), r == ERROR_SUCCESS ? "ok" : "non trovata",
         virt ? " (virtuale, da HKCU\\Software\\PCVRMODTOOL\\HKLM)" : "");
    if (r == ERROR_SUCCESS) {
        std::lock_guard<std::mutex> l(g_mtx);
        g_keys[k] = path;
    }
}

LONG WINAPI hk_RegOpenKeyExA(HKEY k, LPCSTR sub, DWORD opt, REGSAM sam, PHKEY out) {
    if (k != HKEY_LOCAL_MACHINE || !sub) return o_RegOpenKeyExA(k, sub, opt, sam, out);
    if (open_virtual(sub, sam, out)) { remember(*out, sub, ERROR_SUCCESS, true); return ERROR_SUCCESS; }
    LONG r = o_RegOpenKeyExA(k, sub, opt, sam, out);
    remember(r == ERROR_SUCCESS ? *out : nullptr, sub, r, false);
    return r;
}

LONG WINAPI hk_RegOpenKeyExW(HKEY k, LPCWSTR sub, DWORD opt, REGSAM sam, PHKEY out) {
    if (k != HKEY_LOCAL_MACHINE || !sub) return o_RegOpenKeyExW(k, sub, opt, sam, out);
    std::string s = narrow(sub);
    if (open_virtual(s, sam, out)) { remember(*out, s, ERROR_SUCCESS, true); return ERROR_SUCCESS; }
    LONG r = o_RegOpenKeyExW(k, sub, opt, sam, out);
    remember(r == ERROR_SUCCESS ? *out : nullptr, s, r, false);
    return r;
}

LONG WINAPI hk_RegOpenKeyA(HKEY k, LPCSTR sub, PHKEY out) {
    if (k != HKEY_LOCAL_MACHINE || !sub) return o_RegOpenKeyA(k, sub, out);
    if (open_virtual(sub, KEY_ALL_ACCESS, out)) { remember(*out, sub, ERROR_SUCCESS, true); return ERROR_SUCCESS; }
    LONG r = o_RegOpenKeyA(k, sub, out);
    remember(r == ERROR_SUCCESS ? *out : nullptr, sub, r, false);
    return r;
}

// Scritture del gioco in HKLM (impostazioni salvate): con il registro virtuale vanno in HKCU.
LONG WINAPI hk_RegCreateKeyExA(HKEY k, LPCSTR sub, DWORD res, LPSTR cls, DWORD opt, REGSAM sam,
                               const LPSECURITY_ATTRIBUTES sa, PHKEY out, LPDWORD disp) {
    if (k != HKEY_LOCAL_MACHINE || !sub || !cfg().registry_redirect) return o_RegCreateKeyExA(k, sub, res, cls, opt, sam, sa, out, disp);
    std::string v = std::string(VIRT_ROOT) + sub;
    LONG r = o_RegCreateKeyExA(HKEY_CURRENT_USER, v.c_str(), res, cls, opt, sam & ~(KEY_WOW64_64KEY | KEY_WOW64_32KEY), sa, out, disp);
    remember(r == ERROR_SUCCESS ? *out : nullptr, sub, r, true);
    return r;
}

void log_query(HKEY k, const std::string& name, LONG r, DWORD type, const BYTE* data, DWORD size) {
    if (!cfg().log_registry) return;
    std::string path;
    {
        std::lock_guard<std::mutex> l(g_mtx);
        auto it = g_keys.find(k);
        if (it == g_keys.end()) return;  // solo le chiavi HKLM
        path = it->second;
    }
    std::string val = "-";
    if (r == ERROR_SUCCESS && data) {
        if (type == REG_DWORD && size >= 4) val = "dword " + std::to_string(*(const DWORD*)data);
        else if (type == REG_SZ || type == REG_EXPAND_SZ) val = "\"" + std::string((const char*)data, strnlen((const char*)data, size)) + "\"";
        else val = "tipo " + std::to_string(type) + ", " + std::to_string(size) + " byte";
    }
    logf("registro: legge HKLM\\%s : %s -> %s %s", path.c_str(), name.c_str(), r == ERROR_SUCCESS ? "ok" : "MANCA", val.c_str());
}

LONG WINAPI hk_RegQueryValueExA(HKEY k, LPCSTR name, LPDWORD res, LPDWORD type, LPBYTE data, LPDWORD size) {
    DWORD t = 0;
    if (!type) type = &t;
    LONG r = o_RegQueryValueExA(k, name, res, type, data, size);
    log_query(k, name ? name : "(predefinito)", r, *type, data, size ? *size : 0);
    return r;
}

LONG WINAPI hk_RegQueryValueExW(HKEY k, LPCWSTR name, LPDWORD res, LPDWORD type, LPBYTE data, LPDWORD size) {
    DWORD t = 0;
    if (!type) type = &t;
    LONG r = o_RegQueryValueExW(k, name, res, type, data, size);
    if (r == ERROR_SUCCESS && data && *type == REG_DWORD) log_query(k, narrow(name), r, *type, data, size ? *size : 0);
    else if (cfg().log_registry) log_query(k, narrow(name), r, REG_BINARY, nullptr, 0);
    return r;
}

LONG WINAPI hk_RegCloseKey(HKEY k) {
    {
        std::lock_guard<std::mutex> l(g_mtx);
        g_keys.erase(k);
    }
    return o_RegCloseKey(k);
}

void log_file(const std::string& path, DWORD access, DWORD disp, HANDLE h) {
    const char* mode = (access & GENERIC_WRITE) ? (disp == OPEN_EXISTING ? "rw" : "scrive") : "legge";
    if (h == INVALID_HANDLE_VALUE) logf("file: %s %s -> ERRORE %u", mode, path.c_str(), GetLastError());
    else logf("file: %s %s", mode, path.c_str());
}

HANDLE WINAPI hk_CreateFileA(LPCSTR p, DWORD a, DWORD s, LPSECURITY_ATTRIBUTES sa, DWORD d, DWORD f, HANDLE t) {
    HANDLE h = o_CreateFileA(p, a, s, sa, d, f, t);
    DWORD e = GetLastError();
    log_file(p ? p : "", a, d, h);
    SetLastError(e);
    return h;
}

HANDLE WINAPI hk_CreateFileW(LPCWSTR p, DWORD a, DWORD s, LPSECURITY_ATTRIBUTES sa, DWORD d, DWORD f, HANDLE t) {
    HANDLE h = o_CreateFileW(p, a, s, sa, d, f, t);
    DWORD e = GetLastError();
    log_file(narrow(p), a, d, h);
    SetLastError(e);
    return h;
}

} // namespace

void install(HMODULE exe) {
    const Config& c = cfg();
    // gli originali servono comunque (open_virtual usa o_RegOpenKeyExA)
    HMODULE adv = GetModuleHandleA("advapi32.dll");
    if (!adv) adv = LoadLibraryA("advapi32.dll");
    o_RegOpenKeyExA = (decltype(o_RegOpenKeyExA))GetProcAddress(adv, "RegOpenKeyExA");
    int n = 0;
    if (c.registry_redirect || c.log_registry) {
        n += hook_iat(exe, "advapi32.dll", "RegOpenKeyExA", (void*)hk_RegOpenKeyExA, (void**)&o_RegOpenKeyExA);
        n += hook_iat(exe, "advapi32.dll", "RegOpenKeyExW", (void*)hk_RegOpenKeyExW, (void**)&o_RegOpenKeyExW);
        n += hook_iat(exe, "advapi32.dll", "RegOpenKeyA", (void*)hk_RegOpenKeyA, (void**)&o_RegOpenKeyA);
        n += hook_iat(exe, "advapi32.dll", "RegCreateKeyExA", (void*)hk_RegCreateKeyExA, (void**)&o_RegCreateKeyExA);
        n += hook_iat(exe, "advapi32.dll", "RegQueryValueExA", (void*)hk_RegQueryValueExA, (void**)&o_RegQueryValueExA);
        n += hook_iat(exe, "advapi32.dll", "RegQueryValueExW", (void*)hk_RegQueryValueExW, (void**)&o_RegQueryValueExW);
        n += hook_iat(exe, "advapi32.dll", "RegCloseKey", (void*)hk_RegCloseKey, (void**)&o_RegCloseKey);
    }
    if (c.log_files) {
        n += hook_iat(exe, "kernel32.dll", "CreateFileA", (void*)hk_CreateFileA, (void**)&o_CreateFileA);
        n += hook_iat(exe, "kernel32.dll", "CreateFileW", (void*)hk_CreateFileW, (void**)&o_CreateFileW);
    }
    logf("compatibilita': %d funzioni agganciate nell'exe (registro virtuale=%d, log registro=%d, log file=%d)",
         n, c.registry_redirect, c.log_registry, c.log_files);
}

} // namespace pcvr::compat
