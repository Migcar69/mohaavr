// Aggancio dei metodi COM sostituendo la voce nella vtable dell'oggetto.
// La vtable e' condivisa da tutti gli oggetti della stessa classe: si aggancia una volta sola.
#pragma once

namespace pcvr {
// Sostituisce vtable[index] con fn. *orig riceve la funzione originale (solo la prima volta:
// se la voce punta gia' a fn non cambia nulla). Ritorna false se non riesce.
bool hook_vtable(void* com_object, int index, void* fn, void** orig);
// Come hook_vtable, ma con [display] hook_mode = inline aggancia la funzione stessa (inizio del codice) invece
// della voce della vtable: per i giochi che si costruiscono vtable proprie. Usata per Direct3D 9.
bool hook_method(void* com_object, int index, void* fn, void** orig);
// Aggancio inline di una funzione qualsiasi (inizio del codice): *orig = trampolino che esegue l'originale.
// Per le funzioni che il gioco importa da una sua DLL e non dall'exe (Vietcong: DirectInput8Create in LOGS.DLL).
bool hook_code(void* target, void* fn, void** orig);
}
