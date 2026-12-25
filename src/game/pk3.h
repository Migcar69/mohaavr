// Lettura di un file dai pak del gioco (main\*.pk3, zip; in Spearhead prima mainta\*.pk3): i pak si cercano dall'ultimo in ordine alfabetico al primo
// (come il gioco: i pak dopo sostituiscono quelli prima). Solo lettura, a runtime: la mod non contiene file del gioco.
#pragma once
#include <cstdint>
#include <vector>
#include <string>

namespace game { namespace pk3 {
// name: percorso nel pak (es. "models/items/binoculars/binoculars.skd"), maiuscole indifferenti. false = non trovato.
bool read_file(const char* name, std::vector<uint8_t>& out);
// come read_file ma solo dai pak del gioco (nomi "pak*.pk3"): non da pack di texture come zzzz_2xp1.pk3
bool read_file_base(const char* name, std::vector<uint8_t>& out);
// zip in memoria -> dati: inflate di uno stream deflate grezzo (RFC 1951). false = dati non validi.
bool inflate(const uint8_t* src, size_t n, std::vector<uint8_t>& out, size_t expect);
// nomi (minuscoli) dei file nei pak con quel prefisso e quell'estensione (es. "scripts/", ".shader")
void list_files(const char* prefix, const char* ext, std::vector<std::string>& out);
} }
