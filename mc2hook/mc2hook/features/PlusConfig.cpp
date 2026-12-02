#include "PlusConfig.h"
#include <Windows.h>
#include <string>
#include <cstdlib>
#include <cmath>
#include <cerrno>
#include <cstring>
#include <cctype>
#include <map>
#include <mutex>
#include <fstream>
#include <sstream>
#include <limits>
#include <iterator>
#include "PlusDebug.h"

namespace {
    // Resolve beside the game executable, independently of the working directory.
    const std::string& IniPath() {
        static const std::string path = []() -> std::string {
            char buffer[MAX_PATH] = {};
            const DWORD length = GetModuleFileNameA(nullptr, buffer, MAX_PATH);
            if (!length || length >= MAX_PATH) return {};
            std::string exe(buffer, length);
            const auto slash = exe.find_last_of("\\/");
            if (slash == std::string::npos) return {};
            return exe.substr(0, slash + 1) + "mc2plus.ini";
        }();
        return path;
    }

    using Values = std::map<std::string,std::string>;
    std::mutex configMutex;
    Values values;
    std::map<std::string,bool> knownTypes;
    unsigned generation=0;
    ULONGLONG nextCheck=0;
    WIN32_FILE_ATTRIBUTE_DATA stamp={};
    bool loaded=false, hot=true;
    DWORD interval=500;
    std::string Trim(std::string s) {
        auto a=s.find_first_not_of(" \t\r\n"), b=s.find_last_not_of(" \t\r\n");
        return a==std::string::npos ? std::string() : s.substr(a,b-a+1);
    }
    std::string Lower(std::string s) { for(auto& c:s) c=static_cast<char>(std::tolower(static_cast<unsigned char>(c))); return s; }
    bool Boolean(const std::string& s,bool& out) {
        auto x=Lower(s); if(x=="1"||x=="true"||x=="yes"||x=="on") {out=true;return true;}
        if(x=="0"||x=="false"||x=="no"||x=="off") {out=false;return true;} return false;
    }
    bool Number(const std::string& s,float& out) {
        char* end=nullptr; errno=0; out=std::strtof(s.c_str(),&end);
        return end!=s.c_str() && !*end && errno!=ERANGE && std::isfinite(out);
    }
    bool Same(const WIN32_FILE_ATTRIBUTE_DATA& a,const WIN32_FILE_ATTRIBUTE_DATA& b) {
        return CompareFileTime(&a.ftLastWriteTime,&b.ftLastWriteTime)==0 && a.nFileSizeHigh==b.nFileSizeHigh && a.nFileSizeLow==b.nFileSizeLow;
    }
    void Poll() { // mutex held; no hooks or effect state touched here
        auto now=GetTickCount64(); if(loaded&&(!hot||now<nextCheck)) return;
        if(now<nextCheck)return; nextCheck=now+interval;
        const auto& path=IniPath(); WIN32_FILE_ATTRIBUTE_DATA before={},after={};
        if(path.empty()||!GetFileAttributesExA(path.c_str(),GetFileExInfoStandard,&before)||before.nFileSizeHigh||before.nFileSizeLow>1048576||!before.nFileSizeLow)return;
        if(loaded&&Same(before,stamp))return;
        std::ifstream in(path,std::ios::binary); if(!in)return;
        std::string data((std::istreambuf_iterator<char>(in)),std::istreambuf_iterator<char>());
        if(in.bad()||data.size()!=before.nFileSizeLow||!GetFileAttributesExA(path.c_str(),GetFileExInfoStandard,&after)||!Same(before,after))return;
        if(data.compare(0,3,"\xef\xbb\xbf")==0)data.erase(0,3);
        Values candidate; std::string section,line; std::istringstream lines(data);
        while(std::getline(lines,line)) {
            line=Trim(line.substr(0,line.find(';'))); if(line.empty()||line[0]=='#')continue;
            if(line.front()=='[') {if(line.back()!=']')return;section=Lower(Trim(line.substr(1,line.size()-2)));if(section.empty())return;continue;}
            auto eq=line.find('=');if(eq==std::string::npos||section.empty())return;
            auto key=Lower(Trim(line.substr(0,eq))), val=Trim(line.substr(eq+1));
            if(key.empty()||val.empty())return;
            candidate[section+"/"+key]=val;
        }
        if(candidate.empty())return;
        // A known key must retain its last valid type; reject the whole edit.
        for(const auto& item:knownTypes) {
            auto it=candidate.find(item.first); if(it==candidate.end())continue;
            bool b; float n;
            if(item.second ? !Boolean(it->second,b) : !Number(it->second,n))return;
        }
        auto h=candidate.find("hotreload/enablehotreload"); bool enabled=true;
        if(h!=candidate.end()&&!Boolean(h->second,enabled))return;
        auto i=candidate.find("hotreload/checkinterval"); float ms=500;
        if(i!=candidate.end()&&!Number(i->second,ms))return;
        interval=static_cast<DWORD>(ms<100?100:ms>10000?10000:ms);hot=enabled;
        values.swap(candidate);stamp=after;loaded=true;++generation;
        // Avoid recursive logging through configuration getters.
        OutputDebugStringA("[MC2Plus] HotReload: configuration loaded.\n");
    }
    bool ReadValue(const char* section, const char* key, char (&value)[128], bool isBool) {
        std::lock_guard<std::mutex> lock(configMutex);
        if(!loaded)Poll();
        const auto name=Lower(section)+"/"+Lower(key);
        knownTypes[name]=isBool;
        auto it=values.find(name);
        if(it==values.end()||it->second.size()>=sizeof(value))return false;
        std::memcpy(value,it->second.c_str(),it->second.size()+1);
        // Accept the documented INI syntax: value ; comment
        if (char* comment = std::strchr(value, ';')) *comment = '\0';
        size_t end = std::strlen(value);
        while (end && std::isspace(static_cast<unsigned char>(value[end-1]))) value[--end] = '\0';
        size_t begin = 0;
        while (value[begin] && std::isspace(static_cast<unsigned char>(value[begin]))) ++begin;
        if (begin) std::memmove(value, value+begin, std::strlen(value+begin)+1);
        return value[0] != '\0';
    }
}

bool PlusConfig::GetBool(const char* section, const char* key, bool fallback) {
    char value[128] = {};
    if (!ReadValue(section, key, value, true)) return fallback;
    if (!std::strcmp(value, "1") || !_stricmp(value, "true") ||
        !_stricmp(value, "yes") || !_stricmp(value, "on")) return true;
    if (!std::strcmp(value, "0") || !_stricmp(value, "false") ||
        !_stricmp(value, "no") || !_stricmp(value, "off")) return false;
    return fallback;
}

float PlusConfig::GetFloat(const char* section, const char* key, float fallback) {
    char value[128] = {};
    if (!ReadValue(section, key, value, false)) return fallback;
    char* end = nullptr;
    errno = 0;
    const float result = std::strtof(value, &end);
    if (end == value || errno == ERANGE || !std::isfinite(result)) return fallback;
    while (*end && std::isspace(static_cast<unsigned char>(*end))) ++end;
    return *end == '\0' ? result : fallback;
}

unsigned PlusConfig::Generation() {
    unsigned before, after;
    { std::lock_guard<std::mutex> lock(configMutex); before=generation; Poll(); after=generation; }
    if(after!=before) PlusDebug::Log(PlusDebug::Core,PlusDebug::Info,"HotReload: configuration reloaded (generation %u)",after);
    return after;
}
