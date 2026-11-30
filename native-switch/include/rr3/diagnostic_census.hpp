#pragma once
#include <cstdio>
#include <cstring>

namespace rr3 {
// Suspending a live guest is a diagnostic, not part of normal gameplay.
inline bool diagnosticCensusRequested(const char* env, const char* path) {
    if (env && !std::strcmp(env,"0")) return false;
    bool on = env && !std::strcmp(env,"1");
    std::FILE* f = std::fopen(path,"r");
    if (!f) return on;
    char line[128];
    while (std::fgets(line,sizeof(line),f)) {
        char* p=line+std::strspn(line," \t");
        p[std::strcspn(p,"#\r\n")]=0;
        size_t n=std::strlen(p);
        while(n && (p[n-1]==' ' || p[n-1]=='\t')) p[--n]=0;
        if (!std::strcmp(p,"census=off") || !std::strcmp(p,"census=0")) {on=false; break;}
        if (!std::strcmp(p,"census=on") || !std::strcmp(p,"census=1")) on=true;
    }
    std::fclose(f); return on;
}
}
