// Matematica minima per la VR, convenzione Direct3D: vettori riga, v' = v * M, sistema sinistrorso
// (x destra, y su, z avanti). OpenXR e' destrorso (z indietro): le pose si convertono con from_xr().
#pragma once
#include <cmath>
#include <cstring>

namespace pcvr::vm {

struct Vec3 { float x = 0, y = 0, z = 0; };
struct Quat { float x = 0, y = 0, z = 0, w = 1; };

struct Mat4 {
    float m[4][4];
    static Mat4 identity() { Mat4 r{}; for (int i = 0; i < 4; i++) r.m[i][i] = 1; return r; }
    static Mat4 from(const float* p) { Mat4 r; memcpy(r.m, p, sizeof(r.m)); return r; }
    Mat4 operator*(const Mat4& b) const {
        Mat4 r{};
        for (int i = 0; i < 4; i++)
            for (int j = 0; j < 4; j++) {
                float s = 0;
                for (int k = 0; k < 4; k++) s += m[i][k] * b.m[k][j];
                r.m[i][j] = s;
            }
        return r;
    }
    Mat4 transposed() const {
        Mat4 r;
        for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++) r.m[i][j] = m[j][i];
        return r;
    }
};

inline Quat qmul(const Quat& a, const Quat& b) {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
            a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
            a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}
inline Quat qconj(const Quat& q) { return {-q.x, -q.y, -q.z, q.w}; }
inline Vec3 qrot(const Quat& q, const Vec3& v) {
    Quat p{v.x, v.y, v.z, 0};
    Quat r = qmul(qmul(q, p), qconj(q));
    return {r.x, r.y, r.z};
}
inline Quat quat_axis(float ax, float ay, float az, float angle) {
    float s = sinf(angle / 2);
    return {ax * s, ay * s, az * s, cosf(angle / 2)};
}
// angolo di imbardata (attorno a y) di una rotazione, nel sistema sinistrorso
inline float yaw_of(const Quat& q) {
    Vec3 f = qrot(q, {0, 0, 1});
    return atan2f(f.x, f.z);
}

// Rotazione come matrice per vettori riga (v * M ruota v con q)
inline Mat4 rotation(const Quat& q) {
    Vec3 x = qrot(q, {1, 0, 0}), y = qrot(q, {0, 1, 0}), z = qrot(q, {0, 0, 1});
    Mat4 r = Mat4::identity();
    r.m[0][0] = x.x; r.m[0][1] = x.y; r.m[0][2] = x.z;
    r.m[1][0] = y.x; r.m[1][1] = y.y; r.m[1][2] = y.z;
    r.m[2][0] = z.x; r.m[2][1] = z.y; r.m[2][2] = z.z;
    return r;
}
inline Mat4 translation(const Vec3& t) {
    Mat4 r = Mat4::identity();
    r.m[3][0] = t.x; r.m[3][1] = t.y; r.m[3][2] = t.z;
    return r;
}

// Posa (rotazione + posizione) -> matrice che porta dallo spazio della posa allo spazio padre,
// e la sua inversa (padre -> posa): quella che serve come "view" dell'occhio.
inline Mat4 pose_matrix(const Quat& q, const Vec3& p) { return rotation(q) * translation(p); }
inline Mat4 pose_inverse(const Quat& q, const Vec3& p) {
    Quat c = qconj(q);
    Vec3 ip = qrot(c, {-p.x, -p.y, -p.z});
    return rotation(c) * translation(ip);
}

// OpenXR (destrorso, -z avanti) -> Direct3D (sinistrorso, +z avanti): specchio su z
inline Vec3 from_xr(float x, float y, float z) { return {x, y, -z}; }
inline Quat from_xr_q(float x, float y, float z, float w) { return {-x, -y, z, w}; }

// Proiezione sinistrorsa fuori asse dalle tangenti degli angoli (left/down negativi), con la stessa
// profondita' del gioco: z_clip = q * z + r, w_clip = z. Matrice per vettori riga.
inline Mat4 projection_tangents(float tl, float tr, float td, float tu, float q, float r) {
    Mat4 p{};
    p.m[0][0] = 2 / (tr - tl);
    p.m[1][1] = 2 / (tu - td);
    p.m[2][0] = -(tr + tl) / (tr - tl);
    p.m[2][1] = -(tu + td) / (tu - td);
    p.m[2][2] = q;
    p.m[2][3] = 1;
    p.m[3][2] = r;
    return p;
}

} // namespace pcvr::vm
