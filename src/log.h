#pragma once
// ログ: コンソール + <exe dir>\debug.log (CWDに依らない)
#include <cstdio>
#include <cstdarg>
#include <string>
#include <windows.h>

inline const std::string& dbglogPath() {
    static std::string p = [] {
        char mp[MAX_PATH] = {};
        GetModuleFileNameA(NULL, mp, MAX_PATH);
        std::string d(mp);
        auto i = d.find_last_of("\\/");
        return (i == std::string::npos ? std::string("debug.log")
                                       : d.substr(0, i + 1) + "debug.log");
    }();
    return p;
}

inline void dbglog(const char* fmt, ...) {
    char b[1024];
    va_list ap; va_start(ap, fmt);
    vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    fputs(b, stdout);
    fflush(stdout);
    if (FILE* f = fopen(dbglogPath().c_str(), "a")) { fputs(b, f); fclose(f); }
}
