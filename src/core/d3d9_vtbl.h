// Indici delle vtable di IDirect3D9 / IDirect3DDevice9, calcolati dal compilatore C
// a partire da d3d9.h (d3d9_vtbl.c): niente numeri scritti a mano.
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

struct D3D9Idx {
    int CreateDevice;
};

struct D3D9DevIdx {
    int Reset, Present, BeginScene, EndScene, Clear;
    int DrawPrimitive, DrawIndexedPrimitive, DrawPrimitiveUP, DrawIndexedPrimitiveUP;
    int CreateTexture, CreateVolumeTexture, CreateCubeTexture, CreateVertexBuffer, CreateIndexBuffer;
};

extern const struct D3D9Idx g_d3d9_idx;
extern const struct D3D9DevIdx g_d3d9dev_idx;

#ifdef __cplusplus
}
#endif
