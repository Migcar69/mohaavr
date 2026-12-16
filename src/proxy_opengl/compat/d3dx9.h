// Sostituto minimo di <d3dx9.h> (DirectX SDK, non installato) per compilare QindieGL: solo i tipi e le funzioni
// che usa. La matematica e' scritta qui; D3DXLoadSurfaceFromSurface / D3DXLoadVolumeFromVolume vengono da
// d3dx9_43.dll di Windows (caricata quando serve, come fa il proxy d3d8).
#pragma once
#include <windows.h>
#include <d3d9.h>
#include <math.h>
#include <string.h>

#define D3DX_PI 3.141592654f
#define D3DXToRadian(deg) ((deg) * (D3DX_PI / 180.0f))
#define D3DX_FILTER_NONE 1

struct D3DXVECTOR3 : public D3DVECTOR {
    D3DXVECTOR3() {}
    D3DXVECTOR3(float fx, float fy, float fz) { x = fx; y = fy; z = fz; }
};

struct D3DXPLANE {
    float a, b, c, d;
    D3DXPLANE() {}
    D3DXPLANE(float fa, float fb, float fc, float fd) : a(fa), b(fb), c(fc), d(fd) {}
};

struct D3DXMATRIX : public D3DMATRIX {
    D3DXMATRIX() {}
    D3DXMATRIX(const float* f) { memcpy(&_11, f, sizeof(float) * 16); }
    D3DXMATRIX(const D3DMATRIX& o) { memcpy(&_11, &o._11, sizeof(float) * 16); }
    operator float*() { return &_11; }
    operator const float*() const { return &_11; }
};

inline D3DXMATRIX* D3DXMatrixIdentity(D3DXMATRIX* o) {
    memset(o, 0, sizeof(*o));
    o->_11 = o->_22 = o->_33 = o->_44 = 1.0f;
    return o;
}
inline D3DXMATRIX* D3DXMatrixTranspose(D3DXMATRIX* o, const D3DXMATRIX* m) {
    D3DXMATRIX t;
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++) t.m[i][j] = m->m[j][i];
    *o = t;
    return o;
}
inline D3DXMATRIX* D3DXMatrixMultiply(D3DXMATRIX* o, const D3DXMATRIX* a, const D3DXMATRIX* b) {
    D3DXMATRIX t;
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++)
            t.m[i][j] = a->m[i][0] * b->m[0][j] + a->m[i][1] * b->m[1][j] + a->m[i][2] * b->m[2][j] + a->m[i][3] * b->m[3][j];
    *o = t;
    return o;
}
inline D3DXMATRIX* D3DXMatrixInverse(D3DXMATRIX* o, float* det_out, const D3DXMATRIX* mm) {
    const float* m = &mm->_11;
    float inv[16];
    inv[0] = m[5] * m[10] * m[15] - m[5] * m[11] * m[14] - m[9] * m[6] * m[15] + m[9] * m[7] * m[14] + m[13] * m[6] * m[11] - m[13] * m[7] * m[10];
    inv[4] = -m[4] * m[10] * m[15] + m[4] * m[11] * m[14] + m[8] * m[6] * m[15] - m[8] * m[7] * m[14] - m[12] * m[6] * m[11] + m[12] * m[7] * m[10];
    inv[8] = m[4] * m[9] * m[15] - m[4] * m[11] * m[13] - m[8] * m[5] * m[15] + m[8] * m[7] * m[13] + m[12] * m[5] * m[11] - m[12] * m[7] * m[9];
    inv[12] = -m[4] * m[9] * m[14] + m[4] * m[10] * m[13] + m[8] * m[5] * m[14] - m[8] * m[6] * m[13] - m[12] * m[5] * m[10] + m[12] * m[6] * m[9];
    inv[1] = -m[1] * m[10] * m[15] + m[1] * m[11] * m[14] + m[9] * m[2] * m[15] - m[9] * m[3] * m[14] - m[13] * m[2] * m[11] + m[13] * m[3] * m[10];
    inv[5] = m[0] * m[10] * m[15] - m[0] * m[11] * m[14] - m[8] * m[2] * m[15] + m[8] * m[3] * m[14] + m[12] * m[2] * m[11] - m[12] * m[3] * m[10];
    inv[9] = -m[0] * m[9] * m[15] + m[0] * m[11] * m[13] + m[8] * m[1] * m[15] - m[8] * m[3] * m[13] - m[12] * m[1] * m[11] + m[12] * m[3] * m[9];
    inv[13] = m[0] * m[9] * m[14] - m[0] * m[10] * m[13] - m[8] * m[1] * m[14] + m[8] * m[2] * m[13] + m[12] * m[1] * m[10] - m[12] * m[2] * m[9];
    inv[2] = m[1] * m[6] * m[15] - m[1] * m[7] * m[14] - m[5] * m[2] * m[15] + m[5] * m[3] * m[14] + m[13] * m[2] * m[7] - m[13] * m[3] * m[6];
    inv[6] = -m[0] * m[6] * m[15] + m[0] * m[7] * m[14] + m[4] * m[2] * m[15] - m[4] * m[3] * m[14] - m[12] * m[2] * m[7] + m[12] * m[3] * m[6];
    inv[10] = m[0] * m[5] * m[15] - m[0] * m[7] * m[13] - m[4] * m[1] * m[15] + m[4] * m[3] * m[13] + m[12] * m[1] * m[7] - m[12] * m[3] * m[5];
    inv[14] = -m[0] * m[5] * m[14] + m[0] * m[6] * m[13] + m[4] * m[1] * m[14] - m[4] * m[2] * m[13] - m[12] * m[1] * m[6] + m[12] * m[2] * m[5];
    inv[3] = -m[1] * m[6] * m[11] + m[1] * m[7] * m[10] + m[5] * m[2] * m[11] - m[5] * m[3] * m[10] - m[9] * m[2] * m[7] + m[9] * m[3] * m[6];
    inv[7] = m[0] * m[6] * m[11] - m[0] * m[7] * m[10] - m[4] * m[2] * m[11] + m[4] * m[3] * m[10] + m[8] * m[2] * m[7] - m[8] * m[3] * m[6];
    inv[11] = -m[0] * m[5] * m[11] + m[0] * m[7] * m[9] + m[4] * m[1] * m[11] - m[4] * m[3] * m[9] - m[8] * m[1] * m[7] + m[8] * m[3] * m[5];
    inv[15] = m[0] * m[5] * m[10] - m[0] * m[6] * m[9] - m[4] * m[1] * m[10] + m[4] * m[2] * m[9] + m[8] * m[1] * m[6] - m[8] * m[2] * m[5];
    float det = m[0] * inv[0] + m[1] * inv[4] + m[2] * inv[8] + m[3] * inv[12];
    if (det_out) *det_out = det;
    if (det == 0.0f) return nullptr;
    float* d = &o->_11;
    for (int i = 0; i < 16; i++) d[i] = inv[i] / det;
    return o;
}
inline D3DXMATRIX* D3DXMatrixTranslation(D3DXMATRIX* o, float x, float y, float z) {
    D3DXMatrixIdentity(o);
    o->_41 = x; o->_42 = y; o->_43 = z;
    return o;
}
inline D3DXMATRIX* D3DXMatrixScaling(D3DXMATRIX* o, float x, float y, float z) {
    D3DXMatrixIdentity(o);
    o->_11 = x; o->_22 = y; o->_33 = z;
    return o;
}
inline D3DXVECTOR3* D3DXVec3Normalize(D3DXVECTOR3* o, const D3DXVECTOR3* v) {
    float l = sqrtf(v->x * v->x + v->y * v->y + v->z * v->z);
    if (l > 0) { o->x = v->x / l; o->y = v->y / l; o->z = v->z / l; } else *o = *v;
    return o;
}
// come D3DX: rotazione attorno a un asse (normalizzato), vettori riga
inline D3DXMATRIX* D3DXMatrixRotationAxis(D3DXMATRIX* o, const D3DXVECTOR3* axis, float angle) {
    D3DXVECTOR3 a;
    D3DXVec3Normalize(&a, axis);
    float c = cosf(angle), s = sinf(angle), t = 1.0f - c;
    D3DXMatrixIdentity(o);
    o->_11 = t * a.x * a.x + c;       o->_12 = t * a.x * a.y + s * a.z; o->_13 = t * a.x * a.z - s * a.y;
    o->_21 = t * a.x * a.y - s * a.z; o->_22 = t * a.y * a.y + c;       o->_23 = t * a.y * a.z + s * a.x;
    o->_31 = t * a.x * a.z + s * a.y; o->_32 = t * a.y * a.z - s * a.x; o->_33 = t * a.z * a.z + c;
    return o;
}
inline D3DXMATRIX* D3DXMatrixPerspectiveOffCenterRH(D3DXMATRIX* o, float l, float r, float b, float t, float zn, float zf) {
    memset(o, 0, sizeof(*o));
    o->_11 = 2 * zn / (r - l);
    o->_22 = 2 * zn / (t - b);
    o->_31 = (l + r) / (r - l);
    o->_32 = (t + b) / (t - b);
    o->_33 = zf / (zn - zf);
    o->_34 = -1.0f;
    o->_43 = zn * zf / (zn - zf);
    return o;
}
inline D3DXMATRIX* D3DXMatrixOrthoOffCenterRH(D3DXMATRIX* o, float l, float r, float b, float t, float zn, float zf) {
    D3DXMatrixIdentity(o);
    o->_11 = 2 / (r - l);
    o->_22 = 2 / (t - b);
    o->_33 = 1 / (zn - zf);
    o->_41 = (l + r) / (l - r);
    o->_42 = (t + b) / (b - t);
    o->_43 = zn / (zn - zf);
    return o;
}
inline D3DXVECTOR3* D3DXVec3TransformCoord(D3DXVECTOR3* o, const D3DXVECTOR3* v, const D3DXMATRIX* m) {
    float x = v->x * m->_11 + v->y * m->_21 + v->z * m->_31 + m->_41;
    float y = v->x * m->_12 + v->y * m->_22 + v->z * m->_32 + m->_42;
    float z = v->x * m->_13 + v->y * m->_23 + v->z * m->_33 + m->_43;
    float w = v->x * m->_14 + v->y * m->_24 + v->z * m->_34 + m->_44;
    if (w == 0) w = 1;
    o->x = x / w; o->y = y / w; o->z = z / w;
    return o;
}
inline D3DXVECTOR3* D3DXVec3TransformNormal(D3DXVECTOR3* o, const D3DXVECTOR3* v, const D3DXMATRIX* m) {
    float x = v->x * m->_11 + v->y * m->_21 + v->z * m->_31;
    float y = v->x * m->_12 + v->y * m->_22 + v->z * m->_32;
    float z = v->x * m->_13 + v->y * m->_23 + v->z * m->_33;
    o->x = x; o->y = y; o->z = z;
    return o;
}
// piano * matrice (la matrice passata e' gia' l'inversa trasposta, come in D3DX)
inline D3DXPLANE* D3DXPlaneTransform(D3DXPLANE* o, const D3DXPLANE* p, const D3DXMATRIX* m) {
    D3DXPLANE r;
    r.a = p->a * m->_11 + p->b * m->_21 + p->c * m->_31 + p->d * m->_41;
    r.b = p->a * m->_12 + p->b * m->_22 + p->c * m->_32 + p->d * m->_42;
    r.c = p->a * m->_13 + p->b * m->_23 + p->c * m->_33 + p->d * m->_43;
    r.d = p->a * m->_14 + p->b * m->_24 + p->c * m->_34 + p->d * m->_44;
    *o = r;
    return o;
}

// da d3dx9_43.dll (src/proxy_opengl/opengl_entry.cpp)
HRESULT WINAPI D3DXLoadSurfaceFromSurface(IDirect3DSurface9* dst, const PALETTEENTRY* dpal, const RECT* drect,
                                          IDirect3DSurface9* src, const PALETTEENTRY* spal, const RECT* srect,
                                          DWORD filter, D3DCOLOR key);
HRESULT WINAPI D3DXLoadVolumeFromVolume(IDirect3DVolume9* dst, const PALETTEENTRY* dpal, const D3DBOX* dbox,
                                        IDirect3DVolume9* src, const PALETTEENTRY* spal, const D3DBOX* sbox,
                                        DWORD filter, D3DCOLOR key);
