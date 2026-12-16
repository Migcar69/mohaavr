// Aggancio di funzioni importate da un modulo (Import Address Table).
#pragma once
#include <windows.h>

namespace pcvr {
// Sostituisce nella IAT di `module` la funzione `func` importata da `dll` (nome senza distinzione
// di maiuscole). *orig riceve l'originale. Ritorna false se il modulo non la importa.
bool hook_iat(HMODULE module, const char* dll, const char* func, void* fn, void** orig);
}
