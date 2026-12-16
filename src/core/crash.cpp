#include "crash.h"
#include "log.h"
#include "config.h"
#include <windows.h>
#include <psapi.h>

namespace pcvr { namespace crash {
namespace {

LONG g_count = 0;

// "modulo+offset" per un indirizzo di codice
void where(DWORD addr, char* out, size_t n) {
    HMODULE m = nullptr;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCSTR)(UINT_PTR)addr, &m) && m) {
        char path[MAX_PATH] = {};
        GetModuleFileNameA(m, path, MAX_PATH);
        const char* name = strrchr(path, 92);
        _snprintf_s(out, n, _TRUNCATE, "%s+0x%X", name ? name + 1 : path, (unsigned)(addr - (DWORD)(UINT_PTR)m));
    } else {
        _snprintf_s(out, n, _TRUNCATE, "0x%08X (fuori dai moduli)", (unsigned)addr);
    }
}

bool readable(const void* p, size_t n) {
    MEMORY_BASIC_INFORMATION mbi;
    if (!VirtualQuery(p, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT) return false;
    if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;
    return (const char*)p + n <= (const char*)mbi.BaseAddress + mbi.RegionSize;
}

LONG CALLBACK handler(EXCEPTION_POINTERS* ep) {
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_ILLEGAL_INSTRUCTION &&
        code != EXCEPTION_INT_DIVIDE_BY_ZERO && code != EXCEPTION_STACK_OVERFLOW && code != EXCEPTION_PRIV_INSTRUCTION)
        return EXCEPTION_CONTINUE_SEARCH;
    if (InterlockedIncrement(&g_count) > 8) return EXCEPTION_CONTINUE_SEARCH;   // solo le prime
    CONTEXT* c = ep->ContextRecord;
    char at[300];
    where(c->Eip, at, sizeof(at));
    const ULONG_PTR* info = ep->ExceptionRecord->ExceptionInformation;
    if (code == EXCEPTION_ACCESS_VIOLATION)
        logf("ERRORE 0x%08X a %s: %s dell'indirizzo 0x%08X (thread %u; se il gioco lo gestisce continua)", (unsigned)code,
             at, info[0] == 0 ? "lettura" : info[0] == 1 ? "scrittura" : "esecuzione", (unsigned)info[1], GetCurrentThreadId());
    else
        logf("ERRORE 0x%08X a %s (thread %u)", (unsigned)code, at, GetCurrentThreadId());
    logf("  eax=%08X ebx=%08X ecx=%08X edx=%08X esi=%08X edi=%08X ebp=%08X esp=%08X", c->Eax, c->Ebx, c->Ecx, c->Edx,
         c->Esi, c->Edi, c->Ebp, c->Esp);
    // catena dei frame (ebp) e indirizzi di ritorno trovati sullo stack
    DWORD* fp = (DWORD*)(UINT_PTR)c->Ebp;
    for (int i = 0; i < 12 && readable(fp, 8); i++) {
        where(fp[1], at, sizeof(at));
        logf("  chiamato da %s", at);
        DWORD* next = (DWORD*)(UINT_PTR)fp[0];
        if (next <= fp) break;
        fp = next;
    }
    DWORD* sp = (DWORD*)(UINT_PTR)c->Esp;
    if (readable(sp, 32))
        logf("  [esp] %08X %08X %08X %08X %08X %08X %08X %08X", sp[0], sp[1], sp[2], sp[3], sp[4], sp[5], sp[6], sp[7]);
    int shown = 0;
    for (int i = 0; i < 256 && shown < 10 && readable(sp + i, 4); i++) {
        HMODULE m = nullptr;
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               (LPCSTR)(UINT_PTR)sp[i], &m) && m && sp[i] - (DWORD)(UINT_PTR)m > 0x1000) {
            where(sp[i], at, sizeof(at));
            logf("  stack[esp+0x%X] = %s", i * 4, at);
            shown++;
        }
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

} // namespace

void install() {
    if (!cfg().log_crashes) return;
    AddVectoredExceptionHandler(0, handler);   // in coda agli altri gestori vettoriali; non cambia cosa succede dopo
    // spazio di stack garantito al gestore quando lo stack del thread finisce (stack overflow): senza, il gestore stesso
    // faceva un secondo errore e il processo moriva senza nulla nel log (MOHAA, tests\crash15: codice 0xC0000005 e
    // log vuoto). Vale per il thread che carica la DLL (il thread principale del gioco).
    ULONG guarantee = 64 * 1024;
    if (!SetThreadStackGuarantee(&guarantee)) logf("crash: SetThreadStackGuarantee non riuscito (%lu)", GetLastError());
}

} }
