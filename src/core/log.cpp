#include "log.h"
#include <windows.h>
#include <cstdio>
#include <cstdarg>
#include <mutex>

namespace pcvr {

unsigned g_frame = 0;
static FILE* g_log = nullptr;
static std::mutex g_mtx;

void log_open(const char* path) {
    std::lock_guard<std::mutex> l(g_mtx);
    if (g_log) return;
    g_log = fopen(path, "w");
}

void logf(const char* fmt, ...) {
    std::lock_guard<std::mutex> l(g_mtx);
    if (!g_log) return;
    char buf[4096];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    fprintf(g_log, "[%6u] %s\n", g_frame, buf);
    fflush(g_log);
}

} // namespace pcvr
