#include "pk3.h"
#include "../core/log.h"
#include <windows.h>
#include <cstdio>
#include <cstring>
#include <string>
#include <algorithm>
#include <mutex>

namespace game { namespace pk3 {
namespace {

// ---- inflate (RFC 1951), decodifica bit per bit come puff.c di zlib: lenta ma piccola; i file letti sono pochi KB ----
struct Bits {
    const uint8_t* p; size_t n, pos = 0; uint32_t buf = 0; int cnt = 0; bool bad = false;
    int need(int k) {
        uint32_t v = buf;
        while (cnt < k) {
            if (pos >= n) { bad = true; return 0; }
            v |= (uint32_t)p[pos++] << cnt;
            cnt += 8;
        }
        buf = v >> k; cnt -= k;
        return (int)(v & ((1u << k) - 1));
    }
};
struct Huff { short count[16]; short sym[320]; };

int build(Huff& h, const short* len, int n) {
    memset(h.count, 0, sizeof(h.count));
    for (int s = 0; s < n; s++) h.count[len[s]]++;
    if (h.count[0] == n) return 0;
    int left = 1;
    for (int l = 1; l < 16; l++) { left <<= 1; left -= h.count[l]; if (left < 0) return left; }
    short offs[16]; offs[1] = 0;
    for (int l = 1; l < 15; l++) offs[l + 1] = offs[l] + h.count[l];
    for (int s = 0; s < n; s++) if (len[s]) h.sym[offs[len[s]]++] = (short)s;
    return left;
}
int decode(Bits& b, const Huff& h) {
    int code = 0, first = 0, index = 0;
    for (int l = 1; l < 16; l++) {
        code |= b.need(1);
        if (b.bad) return -1;
        int c = h.count[l];
        if (code - c < first) return h.sym[index + (code - first)];
        index += c; first += c; first <<= 1; code <<= 1;
    }
    return -1;
}
const short LBASE[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
const short LEXT[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
const short DBASE[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073,
                         4097, 6145, 8193, 12289, 16385, 24577};
const short DEXT[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

bool codes(Bits& b, std::vector<uint8_t>& out, const Huff& lc, const Huff& dc) {
    for (;;) {
        int s = decode(b, lc);
        if (s < 0) return false;
        if (s < 256) { out.push_back((uint8_t)s); continue; }
        if (s == 256) return true;
        s -= 257;
        if (s >= 29) return false;
        int len = LBASE[s] + b.need(LEXT[s]);
        int d = decode(b, dc);
        if (d < 0 || d >= 30) return false;
        size_t dist = (size_t)DBASE[d] + b.need(DEXT[d]);
        if (b.bad || dist > out.size()) return false;
        size_t from = out.size() - dist;
        for (int i = 0; i < len; i++) out.push_back(out[from + i]);
    }
}

std::string lower(std::string s) {
    for (auto& c : s) c = (char)tolower((unsigned char)c);
    return s;
}

// cerca name in un pak; true = trovato (out riempito)
bool from_pak(const std::string& path, const std::string& want, std::vector<uint8_t>& out, bool& found) {
    found = false;
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    long tail = (std::min)(size, 65536L + 22);
    std::vector<uint8_t> t(tail);
    fseek(f, size - tail, SEEK_SET);
    if (fread(t.data(), 1, tail, f) != (size_t)tail) { fclose(f); return false; }
    long eocd = -1;
    for (long i = tail - 22; i >= 0; i--)
        if (t[i] == 0x50 && t[i + 1] == 0x4B && t[i + 2] == 5 && t[i + 3] == 6) { eocd = i; break; }
    if (eocd < 0) { fclose(f); return false; }
    uint32_t cd_size, cd_ofs;
    memcpy(&cd_size, &t[eocd + 12], 4);
    memcpy(&cd_ofs, &t[eocd + 16], 4);
    std::vector<uint8_t> cd(cd_size);
    fseek(f, (long)cd_ofs, SEEK_SET);
    if (fread(cd.data(), 1, cd_size, f) != cd_size) { fclose(f); return false; }
    for (size_t p = 0; p + 46 <= cd.size();) {
        uint32_t sig; memcpy(&sig, &cd[p], 4);
        if (sig != 0x02014B50) break;
        uint16_t method, nlen, elen, clen; uint32_t csize, usize, lofs;
        memcpy(&method, &cd[p + 10], 2); memcpy(&csize, &cd[p + 20], 4); memcpy(&usize, &cd[p + 24], 4);
        memcpy(&nlen, &cd[p + 28], 2); memcpy(&elen, &cd[p + 30], 2); memcpy(&clen, &cd[p + 32], 2);
        memcpy(&lofs, &cd[p + 42], 4);
        std::string nm((const char*)&cd[p + 46], nlen);
        p += 46 + nlen + elen + clen;
        if (lower(nm) != want) continue;
        found = true;
        uint8_t lh[30];
        fseek(f, (long)lofs, SEEK_SET);
        if (fread(lh, 1, 30, f) != 30) break;
        uint16_t ln, le; memcpy(&ln, lh + 26, 2); memcpy(&le, lh + 28, 2);
        std::vector<uint8_t> data(csize);
        fseek(f, (long)(lofs + 30 + ln + le), SEEK_SET);
        if (fread(data.data(), 1, csize, f) != csize) break;
        fclose(f);
        if (method == 0) { out = data; return true; }
        if (method == 8) return inflate(data.data(), data.size(), out, usize);
        return false;
    }
    fclose(f);
    return false;
}

} // namespace

bool inflate(const uint8_t* src, size_t n, std::vector<uint8_t>& out, size_t expect) {
    out.clear();
    out.reserve(expect);
    Bits b{src, n};
    static Huff fl, fd;
    static bool fixed = false;
    if (!fixed) {
        short l[320];
        int s = 0;
        for (; s < 144; s++) l[s] = 8;
        for (; s < 256; s++) l[s] = 9;
        for (; s < 280; s++) l[s] = 7;
        for (; s < 288; s++) l[s] = 8;
        build(fl, l, 288);
        for (s = 0; s < 30; s++) l[s] = 5;
        build(fd, l, 30);
        fixed = true;
    }
    int last;
    do {
        last = b.need(1);
        int type = b.need(2);
        if (b.bad) return false;
        if (type == 0) {
            b.buf = 0; b.cnt = 0;
            if (b.pos + 4 > n) return false;
            unsigned len = src[b.pos] | (src[b.pos + 1] << 8);
            b.pos += 4;
            if (b.pos + len > n) return false;
            out.insert(out.end(), src + b.pos, src + b.pos + len);
            b.pos += len;
        } else if (type == 1) {
            if (!codes(b, out, fl, fd)) return false;
        } else if (type == 2) {
            static const short ord[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
            int nlen = b.need(5) + 257, ndist = b.need(5) + 1, ncode = b.need(4) + 4;
            if (b.bad || nlen > 286 || ndist > 30) return false;
            short len[320] = {};
            for (int i = 0; i < ncode; i++) len[ord[i]] = (short)b.need(3);
            Huff lc, dc;
            if (build(lc, len, 19) != 0) return false;
            int i = 0;
            short ll[320] = {};
            while (i < nlen + ndist) {
                int s = decode(b, lc);
                if (s < 0) return false;
                if (s < 16) { ll[i++] = (short)s; continue; }
                short v = 0; int rep;
                if (s == 16) { if (i == 0) return false; v = ll[i - 1]; rep = 3 + b.need(2); }
                else if (s == 17) rep = 3 + b.need(3);
                else rep = 11 + b.need(7);
                if (i + rep > nlen + ndist) return false;
                while (rep--) ll[i++] = v;
            }
            int e1 = build(lc, ll, nlen);
            if (e1 < 0 || (e1 > 0 && nlen - lc.count[0] != 1)) return false;
            int e2 = build(dc, ll + nlen, ndist);
            if (e2 < 0 || (e2 > 0 && ndist - dc.count[0] != 1)) return false;
            if (!codes(b, out, lc, dc)) return false;
        } else {
            return false;
        }
    } while (!last);
    return expect == 0 || out.size() == expect;
}

std::recursive_mutex g_pk3_mtx;   // letture anche dal thread delle miniature della selezione armi (tabelle statiche di inflate)

// pak in ordine di precedenza (il primo vince), percorsi completi. Come il gioco: main\, poi la cartella
// dell'espansione sopra (Spearhead: mainta\, Breakthrough: maintt\); in ogni cartella vince l'ultimo in ordine
// alfabetico. Prima solo main\: le armi nuove di Spearhead (Webley, Enfield, Sten...) stanno in mainta\ e la
// selezione rapida le mostrava senza miniatura ("modello ... non letto", prova dell'utente 19/12/2026)
std::vector<std::string> pak_paths() {
    char exe[MAX_PATH] = {};
    GetModuleFileNameA(nullptr, exe, MAX_PATH);
    std::string base(exe), ename = lower(base.substr(base.find_last_of("\\/") + 1));
    base = base.substr(0, base.find_last_of("\\/") + 1);
    std::vector<std::string> dirs;
    if (ename.find("spearhead") != std::string::npos) dirs.push_back("mainta\\");
    else if (ename.find("breakthrough") != std::string::npos) dirs.push_back("maintt\\");
    dirs.push_back("main\\");
    std::vector<std::string> all;
    for (const auto& d : dirs) {
        std::vector<std::string> paks;
        WIN32_FIND_DATAA fd;
        HANDLE h = FindFirstFileA((base + d + "*.pk3").c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do paks.push_back(fd.cFileName); while (FindNextFileA(h, &fd));
            FindClose(h);
        }
        std::sort(paks.begin(), paks.end(), [](const std::string& a, const std::string& b) { return lower(a) > lower(b); });
        for (const auto& p : paks) all.push_back(base + d + p);
    }
    return all;
}

bool read_file(const char* name, std::vector<uint8_t>& out) {
    std::lock_guard<std::recursive_mutex> lk(g_pk3_mtx);
    static std::vector<std::string> paks = pak_paths();
    std::string want = lower(name);
    for (const auto& p : paks) {
        bool found = false;
        if (from_pak(p, want, out, found)) return true;
        if (found) { pcvr::logf("pk3: %s in %s non leggibile", name, p.c_str()); return false; }
    }
    return false;
}

bool read_file_base(const char* name, std::vector<uint8_t>& out) {
    std::lock_guard<std::recursive_mutex> lk(g_pk3_mtx);
    static std::vector<std::string> paks = pak_paths();
    std::string want = lower(name);
    for (const auto& p : paks) {
        if (lower(p.substr(p.find_last_of("\\/") + 1)).compare(0, 3, "pak") != 0) continue;
        bool found = false;
        if (from_pak(p, want, out, found)) return true;
        if (found) return false;
    }
    return false;
}

// nomi dei file nei pak che iniziano con prefix e finiscono con ext (minuscoli, senza ripetizioni)
void list_files(const char* prefix, const char* ext, std::vector<std::string>& out) {
    std::lock_guard<std::recursive_mutex> lk(g_pk3_mtx);
    std::string pre = lower(prefix), ex = lower(ext);
    for (const auto& pak : pak_paths()) {
        FILE* f = fopen(pak.c_str(), "rb");
        if (!f) continue;
        fseek(f, 0, SEEK_END);
        long size = ftell(f);
        long tail = (std::min)(size, 65536L + 22);
        std::vector<uint8_t> t(tail);
        fseek(f, size - tail, SEEK_SET);
        long eocd = -1;
        if (fread(t.data(), 1, tail, f) == (size_t)tail)
            for (long i = tail - 22; i >= 0; i--)
                if (t[i] == 0x50 && t[i + 1] == 0x4B && t[i + 2] == 5 && t[i + 3] == 6) { eocd = i; break; }
        if (eocd >= 0) {
            uint32_t cd_size, cd_ofs;
            memcpy(&cd_size, &t[eocd + 12], 4);
            memcpy(&cd_ofs, &t[eocd + 16], 4);
            std::vector<uint8_t> cd(cd_size);
            fseek(f, (long)cd_ofs, SEEK_SET);
            if (fread(cd.data(), 1, cd_size, f) == cd_size)
                for (size_t p = 0; p + 46 <= cd.size();) {
                    uint32_t sig; memcpy(&sig, &cd[p], 4);
                    if (sig != 0x02014B50) break;
                    uint16_t nlen, elen, clen;
                    memcpy(&nlen, &cd[p + 28], 2); memcpy(&elen, &cd[p + 30], 2); memcpy(&clen, &cd[p + 32], 2);
                    std::string nm = lower(std::string((const char*)&cd[p + 46], nlen));
                    p += 46 + nlen + elen + clen;
                    if (nm.size() >= pre.size() + ex.size() && nm.compare(0, pre.size(), pre) == 0 &&
                        nm.compare(nm.size() - ex.size(), ex.size(), ex) == 0 &&
                        std::find(out.begin(), out.end(), nm) == out.end())
                        out.push_back(nm);
                }
        }
        fclose(f);
    }
}

} }
