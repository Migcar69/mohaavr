// Errori gravi del gioco (accesso a memoria non valida...): scritti in pcvr.log con modulo+offset, registri e
// catena di chiamate, per capire dove si ferma un gioco che si chiude da solo. [test] log_crashes = 0 li spegne.
#pragma once
namespace pcvr { namespace crash {
void install();
} }
