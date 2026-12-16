// Scrittura di immagini senza dipendenze: BMP a 32 bit e DDS (per i formati compressi DXTn).
#pragma once
#include <d3d9.h>
#include <string>
#include <vector>
#include <cstdint>

namespace pcvr {

// Converte una riga di pixel D3D non compressi in BGRA 8:8:8:8. false se il formato non e' gestito.
bool row_to_bgra(D3DFORMAT fmt, const uint8_t* src, uint32_t* dst, int width);
bool is_dxt(D3DFORMAT fmt);
const char* format_name(D3DFORMAT fmt);

// BMP 32 bit dall'alto in basso; scale > 1 riduce con media a blocchi.
bool write_bmp(const std::string& path, const uint32_t* bgra, int w, int h, int scale = 1);
// DDS grezzo (DXT1..5) con i dati del livello 0 cosi' come sono in memoria.
bool write_dds_dxt(const std::string& path, D3DFORMAT fmt, int w, int h, const uint8_t* data, int pitch);

// Legge una superficie bloccabile (sysmem o managed) in BGRA. false se non riesce.
bool surface_to_bgra(IDirect3DSurface9* s, std::vector<uint32_t>& out, int& w, int& h);

} // namespace pcvr
