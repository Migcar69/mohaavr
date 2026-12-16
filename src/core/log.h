// pcvr.log accanto alla DLL. Ogni riga ha il numero del fotogramma; il file viene svuotato a ogni avvio.
#pragma once

namespace pcvr {
void log_open(const char* path);
void logf(const char* fmt, ...);
extern unsigned g_frame;  // fotogramma corrente (Present contati)
}
