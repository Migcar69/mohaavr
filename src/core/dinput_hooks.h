// DirectInput 8: aggancio di DirectInput8Create nell'exe del gioco e dei metodi di IDirectInput8 /
// IDirectInputDevice8 (vtable condivise da tastiera, mouse e joystick).
//  - log ([input] log_dinput = 1): dispositivi enumerati e creati, formato dati, proprieta', mappe di azioni,
//    prime letture di ogni dispositivo. Serve a capire come un gioco legge il joystick.
//  - IDirectInput8A e IDirectInput8W (Vietcong usa W); DirectInput8Create agganciata nell'exe o, se l'exe non la
//    importa (la usa una DLL del gioco), direttamente in dinput8.dll.
//  - filtro (set_filter): il modulo del gioco cambia i dati letti (tasti e mouse dai controller VR o da un pad),
//    anche quando la finestra del gioco non e' in primo piano (in VR il primo piano lo ha SteamVR).
#pragma once
#include <windows.h>
#ifndef DIRECTINPUT_VERSION
#define DIRECTINPUT_VERSION 0x0800
#endif
#include <dinput.h>

namespace pcvr::dinput {

enum class DevKind { Unknown, Keyboard, Mouse, Joystick };

void install(HMODULE game_exe);

// Filtro dei dati letti dal gioco, chiamato dopo la lettura vera. hr = risultato vero; si ritorna quello da dare al
// gioco (es. DI_OK al posto di DIERR_NOTACQUIRED quando la finestra non e' in primo piano, con dati del filtro).
//  state: GetDeviceState (tastiera: 256 byte; mouse: DIMOUSESTATE / DIMOUSESTATE2)
//  data:  GetDeviceData (eventi bufferizzati): *n eventi letti, capacity = spazio dato dal gioco (od puo' essere nullptr
//         per contare o svuotare il buffer; flags DIGDD_PEEK = non consumarli). Il filtro puo' aggiungere eventi.
struct Filter {
    HRESULT (*state)(DevKind kind, DWORD size, void* data, HRESULT hr) = nullptr;
    HRESULT (*data)(DevKind kind, DWORD objsize, DIDEVICEOBJECTDATA* od, DWORD* n, DWORD capacity, DWORD flags, HRESULT hr) = nullptr;
};
void set_filter(const Filter& f);

}  // namespace pcvr::dinput
