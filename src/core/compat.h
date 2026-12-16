// Compatibilita' per far partire vecchi giochi copiati senza installer, e log delle risorse usate.
// Agganci sulla IAT dell'exe del gioco, installati quando la DLL proxy viene caricata.
//  - registro virtuale: HKLM\<chiave> viene cercata prima in HKCU\Software\PCVRMODTOOL\HKLM\<chiave>
//    (scrivibile senza amministratore; tools\regvirt.py la riempie)
//  - log_registry: chiavi e valori HKLM letti dal gioco (per sapere cosa scriveva l'installer)
//  - log_files: file aperti dal gioco (CreateFile), con l'esito
#pragma once
#include <windows.h>

namespace pcvr::compat {
void install(HMODULE game_exe);
}
