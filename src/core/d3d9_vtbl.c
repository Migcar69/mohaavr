/* Compilato in C con CINTERFACE: d3d9.h espone le vtable come struct e offsetof da' gli indici. */
#define CINTERFACE
#include <windows.h>
#include <d3d9.h>
#include <stddef.h>
#include "d3d9_vtbl.h"

#define IDX(T, m) (int)(offsetof(T##Vtbl, m) / sizeof(void*))

const struct D3D9Idx g_d3d9_idx = {
    IDX(IDirect3D9, CreateDevice),
};

const struct D3D9DevIdx g_d3d9dev_idx = {
    IDX(IDirect3DDevice9, Reset),
    IDX(IDirect3DDevice9, Present),
    IDX(IDirect3DDevice9, BeginScene),
    IDX(IDirect3DDevice9, EndScene),
    IDX(IDirect3DDevice9, Clear),
    IDX(IDirect3DDevice9, DrawPrimitive),
    IDX(IDirect3DDevice9, DrawIndexedPrimitive),
    IDX(IDirect3DDevice9, DrawPrimitiveUP),
    IDX(IDirect3DDevice9, DrawIndexedPrimitiveUP),
    IDX(IDirect3DDevice9, CreateTexture),
    IDX(IDirect3DDevice9, CreateVolumeTexture),
    IDX(IDirect3DDevice9, CreateCubeTexture),
    IDX(IDirect3DDevice9, CreateVertexBuffer),
    IDX(IDirect3DDevice9, CreateIndexBuffer),
};
