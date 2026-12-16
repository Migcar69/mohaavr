#include "vtable.h"
#include "config.h"
#include "log.h"
#include <windows.h>
#include <map>

namespace pcvr {

// --- aggancio "inline" ([display] hook_mode = inline): si modifica l'inizio della funzione vera (d3d9 di sistema)
// invece della voce della vtable. Serve quando il gioco o un suo componente (anti-cheat, VCStarter di Vietcong)
// costruisce una vtable sua con i puntatori originali: le chiamate arrivano comunque alla funzione, quindi a noi.
// Per il resto del nucleo non cambia niente: *orig e' un trampolino che esegue la funzione originale.
namespace {

std::map<void*, void*> g_inline;   // funzione vera -> nostro aggancio

// lunghezza delle istruzioni del prologo che sappiamo copiare (nessun indirizzo relativo): 0 = sconosciuta
int insn_len(const BYTE* p) {
    switch (p[0]) {
    case 0x50: case 0x51: case 0x52: case 0x53: case 0x55: case 0x56: case 0x57: return 1;   // push reg
    case 0x6A: return 2;                                                                      // push imm8
    case 0x68: case 0xB8: case 0xB9: case 0xBA: return 5;                                     // push/mov imm32
    case 0x8B: if (p[1] == 0xFF || p[1] == 0xEC || p[1] == 0xC0 || p[1] == 0xF1 || p[1] == 0xF9) return 2; return 0;   // mov reg,reg
    case 0x33: if (p[1] == 0xC0) return 2; return 0;                                          // xor eax,eax
    case 0x83: if (p[1] == 0xE4 || p[1] == 0xEC) return 3; return 0;                          // and/sub esp,imm8
    case 0x81: if (p[1] == 0xEC) return 6; return 0;                                          // sub esp,imm32
    }
    return 0;
}

void* inline_hook(void* target, void* fn) {
    BYTE* t = (BYTE*)target;
    DWORD old;
    // 1) prologo "hotpatch" di Microsoft: 5 byte liberi prima e mov edi,edi: due salti, trampolino = funzione + 2
    bool pad = true;
    for (int i = 1; i <= 5; i++) pad &= (t[-i] == 0xCC || t[-i] == 0x90);
    if (pad && t[0] == 0x8B && t[1] == 0xFF) {
        if (!VirtualProtect(t - 5, 7, PAGE_EXECUTE_READWRITE, &old)) return nullptr;
        t[-5] = 0xE9;
        *(DWORD*)(t - 4) = (DWORD)((BYTE*)fn - t);   // jmp fn (dalla fine del salto: t)
        *(WORD*)t = 0xF9EB;                           // jmp short -5
        VirtualProtect(t - 5, 7, old, &old);
        FlushInstructionCache(GetCurrentProcess(), t - 5, 7);
        return t + 2;
    }
    // 2) prologo copiabile: le prime istruzioni (>= 5 byte) nel trampolino, poi salto al resto della funzione
    int n = 0;
    while (n < 5) {
        int l = insn_len(t + n);
        if (!l) return nullptr;
        n += l;
    }
    BYTE* tr = (BYTE*)VirtualAlloc(nullptr, 32, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!tr) return nullptr;
    memcpy(tr, t, n);
    tr[n] = 0xE9;
    *(DWORD*)(tr + n + 1) = (DWORD)((t + n) - (tr + n + 5));
    if (!VirtualProtect(t, n, PAGE_EXECUTE_READWRITE, &old)) return nullptr;
    t[0] = 0xE9;
    *(DWORD*)(t + 1) = (DWORD)((BYTE*)fn - (t + 5));
    for (int i = 5; i < n; i++) t[i] = 0x90;
    VirtualProtect(t, n, old, &old);
    FlushInstructionCache(GetCurrentProcess(), t, n);
    return tr;
}

} // namespace

bool hook_method(void* com_object, int index, void* fn, void** orig) {
    if (!com_object) return false;
    void** vtbl = *reinterpret_cast<void***>(com_object);
    if (vtbl[index] == fn) return true;  // gia' agganciata (vtable)
    if (cfg().hook_inline) {
        void* target = vtbl[index];
        auto it = g_inline.find(target);
        if (it != g_inline.end()) return it->second == fn;   // gia' agganciata (inline)
        void* tramp = inline_hook(target, fn);
        if (tramp) {
            g_inline[target] = fn;
            if (orig && !*orig) *orig = tramp;
            return true;
        }
        const BYTE* b = (const BYTE*)target;
        logf("hook_mode inline: prologo sconosciuto a %p (%02X %02X %02X %02X %02X %02X %02X %02X): uso la vtable",
             target, b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7]);
    }
    return hook_vtable(com_object, index, fn, orig);
}

bool hook_code(void* target, void* fn, void** orig) {
    if (!target) return false;
    auto it = g_inline.find(target);
    if (it != g_inline.end()) return it->second == fn;
    void* tramp = inline_hook(target, fn);
    if (!tramp) {
        const BYTE* b = (const BYTE*)target;
        logf("hook_code: prologo sconosciuto a %p (%02X %02X %02X %02X %02X %02X %02X %02X)", target, b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7]);
        return false;
    }
    g_inline[target] = fn;
    if (orig && !*orig) *orig = tramp;
    return true;
}

bool hook_vtable(void* com_object, int index, void* fn, void** orig) {
    if (!com_object) return false;
    void** vtbl = *reinterpret_cast<void***>(com_object);
    if (vtbl[index] == fn) return true;  // gia' agganciata
    DWORD old;
    if (!VirtualProtect(&vtbl[index], sizeof(void*), PAGE_EXECUTE_READWRITE, &old)) return false;
    if (orig && !*orig) *orig = vtbl[index];
    vtbl[index] = fn;
    VirtualProtect(&vtbl[index], sizeof(void*), old, &old);
    FlushInstructionCache(GetCurrentProcess(), &vtbl[index], sizeof(void*));
    return true;
}

} // namespace pcvr
