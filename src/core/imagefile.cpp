#include "imagefile.h"
#include <cstdio>
#include <cstring>

namespace pcvr {

static inline uint32_t expand(uint32_t v, int bits) {
    if (bits == 0) return 255;
    uint32_t max = (1u << bits) - 1;
    return (v * 255 + max / 2) / max;
}

bool is_dxt(D3DFORMAT f) {
    return f == D3DFMT_DXT1 || f == D3DFMT_DXT2 || f == D3DFMT_DXT3 || f == D3DFMT_DXT4 || f == D3DFMT_DXT5;
}

const char* format_name(D3DFORMAT f) {
    switch (f) {
    case D3DFMT_A8R8G8B8: return "A8R8G8B8";
    case D3DFMT_X8R8G8B8: return "X8R8G8B8";
    case D3DFMT_R8G8B8: return "R8G8B8";
    case D3DFMT_R5G6B5: return "R5G6B5";
    case D3DFMT_X1R5G5B5: return "X1R5G5B5";
    case D3DFMT_A1R5G5B5: return "A1R5G5B5";
    case D3DFMT_A4R4G4B4: return "A4R4G4B4";
    case D3DFMT_X4R4G4B4: return "X4R4G4B4";
    case D3DFMT_A8: return "A8";
    case D3DFMT_L8: return "L8";
    case D3DFMT_A8L8: return "A8L8";
    case D3DFMT_A4L4: return "A4L4";
    case D3DFMT_P8: return "P8";
    case D3DFMT_A8P8: return "A8P8";
    case D3DFMT_A8B8G8R8: return "A8B8G8R8";
    case D3DFMT_X8B8G8R8: return "X8B8G8R8";
    case D3DFMT_DXT1: return "DXT1";
    case D3DFMT_DXT2: return "DXT2";
    case D3DFMT_DXT3: return "DXT3";
    case D3DFMT_DXT4: return "DXT4";
    case D3DFMT_DXT5: return "DXT5";
    case D3DFMT_D16: return "D16";
    case D3DFMT_D24S8: return "D24S8";
    case D3DFMT_D24X8: return "D24X8";
    case D3DFMT_D32: return "D32";
    case D3DFMT_INDEX16: return "INDEX16";
    case D3DFMT_INDEX32: return "INDEX32";
    case D3DFMT_UNKNOWN: return "UNKNOWN";
    default: return "OTHER";
    }
}

bool row_to_bgra(D3DFORMAT fmt, const uint8_t* s, uint32_t* d, int w) {
    switch (fmt) {
    case D3DFMT_A8R8G8B8:
        memcpy(d, s, (size_t)w * 4);
        return true;
    case D3DFMT_X8R8G8B8:
        for (int i = 0; i < w; i++) d[i] = ((const uint32_t*)s)[i] | 0xFF000000u;
        return true;
    case D3DFMT_A8B8G8R8:
    case D3DFMT_X8B8G8R8:
        for (int i = 0; i < w; i++) {
            uint32_t v = ((const uint32_t*)s)[i];
            uint32_t a = fmt == D3DFMT_X8B8G8R8 ? 0xFF000000u : (v & 0xFF000000u);
            d[i] = a | ((v & 0xFF) << 16) | (v & 0xFF00) | ((v >> 16) & 0xFF);
        }
        return true;
    case D3DFMT_R8G8B8:
        for (int i = 0; i < w; i++) d[i] = 0xFF000000u | (s[i*3+2] << 16) | (s[i*3+1] << 8) | s[i*3];
        return true;
    case D3DFMT_R5G6B5:
        for (int i = 0; i < w; i++) {
            uint32_t v = ((const uint16_t*)s)[i];
            d[i] = 0xFF000000u | (expand(v >> 11, 5) << 16) | (expand((v >> 5) & 63, 6) << 8) | expand(v & 31, 5);
        }
        return true;
    case D3DFMT_X1R5G5B5:
    case D3DFMT_A1R5G5B5:
        for (int i = 0; i < w; i++) {
            uint32_t v = ((const uint16_t*)s)[i];
            uint32_t a = (fmt == D3DFMT_X1R5G5B5 || (v & 0x8000)) ? 0xFF000000u : 0;
            d[i] = a | (expand((v >> 10) & 31, 5) << 16) | (expand((v >> 5) & 31, 5) << 8) | expand(v & 31, 5);
        }
        return true;
    case D3DFMT_A4R4G4B4:
    case D3DFMT_X4R4G4B4:
        for (int i = 0; i < w; i++) {
            uint32_t v = ((const uint16_t*)s)[i];
            uint32_t a = fmt == D3DFMT_X4R4G4B4 ? 255 : expand(v >> 12, 4);
            d[i] = (a << 24) | (expand((v >> 8) & 15, 4) << 16) | (expand((v >> 4) & 15, 4) << 8) | expand(v & 15, 4);
        }
        return true;
    case D3DFMT_L8:
        for (int i = 0; i < w; i++) d[i] = 0xFF000000u | s[i] * 0x010101u;
        return true;
    case D3DFMT_A8:
        // alfa visualizzato come grigio (altrimenti l'immagine sarebbe tutta trasparente)
        for (int i = 0; i < w; i++) d[i] = 0xFF000000u | s[i] * 0x010101u;
        return true;
    case D3DFMT_A8L8:
        for (int i = 0; i < w; i++) d[i] = ((uint32_t)s[i*2+1] << 24) | s[i*2] * 0x010101u;
        return true;
    case D3DFMT_A4L4:
        for (int i = 0; i < w; i++) d[i] = (expand(s[i] >> 4, 4) << 24) | expand(s[i] & 15, 4) * 0x010101u;
        return true;
    default:
        return false;
    }
}

bool write_bmp(const std::string& path, const uint32_t* px, int w, int h, int scale) {
    if (scale < 1) scale = 1;
    int ow = w / scale, oh = h / scale;
    if (ow < 1 || oh < 1) { ow = w; oh = h; scale = 1; }
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) return false;
    uint32_t img = (uint32_t)ow * oh * 4;
    uint8_t hdr[54] = {'B', 'M'};
    auto put32 = [&](int o, uint32_t v) { memcpy(hdr + o, &v, 4); };
    auto put16 = [&](int o, uint16_t v) { memcpy(hdr + o, &v, 2); };
    put32(2, 54 + img);
    put32(10, 54);
    put32(14, 40);
    put32(18, (uint32_t)ow);
    put32(22, (uint32_t)(-oh));  // negativo = dall'alto in basso
    put16(26, 1);
    put16(28, 32);
    put32(34, img);
    fwrite(hdr, 1, 54, f);
    std::vector<uint32_t> row(ow);
    for (int y = 0; y < oh; y++) {
        for (int x = 0; x < ow; x++) {
            if (scale == 1) { row[x] = px[(size_t)y * w + x]; continue; }
            uint32_t acc[4] = {};
            for (int yy = 0; yy < scale; yy++)
                for (int xx = 0; xx < scale; xx++) {
                    uint32_t v = px[(size_t)(y * scale + yy) * w + x * scale + xx];
                    for (int c = 0; c < 4; c++) acc[c] += (v >> (c * 8)) & 255;
                }
            uint32_t n = scale * scale, o = 0;
            for (int c = 0; c < 4; c++) o |= (acc[c] / n) << (c * 8);
            row[x] = o;
        }
        fwrite(row.data(), 4, ow, f);
    }
    fclose(f);
    return true;
}

bool write_dds_dxt(const std::string& path, D3DFORMAT fmt, int w, int h, const uint8_t* data, int pitch) {
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) return false;
    int block = (fmt == D3DFMT_DXT1) ? 8 : 16;
    int bw = (w + 3) / 4, bh = (h + 3) / 4;
    uint32_t hdr[32] = {};
    hdr[0] = 0x20534444;            // "DDS "
    hdr[1] = 124;                   // dimensione dell'intestazione
    hdr[2] = 0x1 | 0x2 | 0x4 | 0x1000 | 0x80000;  // CAPS|HEIGHT|WIDTH|PIXELFORMAT|LINEARSIZE
    hdr[3] = (uint32_t)h;
    hdr[4] = (uint32_t)w;
    hdr[5] = (uint32_t)(bw * bh * block);
    hdr[19] = 32;                   // ddspf.dwSize
    hdr[20] = 0x4;                  // DDPF_FOURCC
    hdr[21] = (uint32_t)fmt;        // il valore D3DFORMAT dei DXTn e' gia' il FOURCC
    hdr[27] = 0x1000;               // DDSCAPS_TEXTURE
    fwrite(hdr, 4, 32, f);
    for (int y = 0; y < bh; y++) fwrite(data + (size_t)y * pitch, 1, (size_t)bw * block, f);
    fclose(f);
    return true;
}

bool surface_to_bgra(IDirect3DSurface9* s, std::vector<uint32_t>& out, int& w, int& h) {
    D3DSURFACE_DESC d;
    if (FAILED(s->GetDesc(&d))) return false;
    D3DLOCKED_RECT lr;
    if (FAILED(s->LockRect(&lr, nullptr, D3DLOCK_READONLY))) return false;
    w = (int)d.Width;
    h = (int)d.Height;
    out.resize((size_t)w * h);
    bool ok = true;
    for (int y = 0; y < h && ok; y++)
        ok = row_to_bgra(d.Format, (const uint8_t*)lr.pBits + (size_t)y * lr.Pitch, out.data() + (size_t)y * w, w);
    s->UnlockRect();
    return ok;
}

} // namespace pcvr
