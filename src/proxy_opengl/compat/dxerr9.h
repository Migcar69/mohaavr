// Sostituto di <dxerr9.h> (DirectX SDK) per QindieGL: il codice HRESULT in esadecimale.
#pragma once
#include <windows.h>
#include <stdio.h>
inline const char* DXGetErrorString9(HRESULT hr) {
    static char buf[4][16];
    static int n = 0;
    char* b = buf[n++ & 3];
    sprintf_s(b, 16, "0x%08X", (unsigned)hr);
    return b;
}
