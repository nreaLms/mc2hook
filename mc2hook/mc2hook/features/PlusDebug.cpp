#include "PlusDebug.h"
#include "PlusConfig.h"
#include <mc2hook/mc2hook.h>
#include <age/data/stack.h>
#include <handlers/CustomExceptionHandler.h>
#include <Windows.h>
#include <DbgHelp.h>
#include <cstdio>
#include <cstdarg>
#include <cstring>

namespace {
    bool enabled=false, capture=false, dump=false;
    int level=2;
    bool channels[PlusDebug::Count]={};
    const char* names[]={"Core","OrbitCamera","LightTrails","SpeedShake","LandingShake","BoostShake","BurnoutShake","CollisionShake","MotionBlur","BoostFOV","BoostVignette","ExhaustVFX"};
    const char* levels[]={"ERROR","WARN","INFO","VERBOSE"};
    const char* stages[]={"Idle","OrbitUpdate","ShakeUpdate","NativeCamera","SecondaryCamera","Sky","TrailNative","TrailRender","LandingRead","BoostRead","BurnoutRead","CollisionUpdate","ShakeMatrix","BlurRender","FovProjection","VignetteRender","ExhaustRender"};
    __declspec(thread) LONG stage=PlusDebug::Idle;
    __declspec(thread) LONG lastStage=PlusDebug::Idle;
    SRWLOCK lock=SRWLOCK_INIT;
    constexpr unsigned Capacity=512;
    char ring[Capacity][512]={};
    unsigned next=0, used=0;
    HANDLE logFile=INVALID_HANDLE_VALUE;
    char folder[MAX_PATH]={};
    volatile LONG reporting=0;
    using DumpFn=BOOL(WINAPI*)(HANDLE,DWORD,HANDLE,MINIDUMP_TYPE,PMINIDUMP_EXCEPTION_INFORMATION,PMINIDUMP_USER_STREAM_INFORMATION,PMINIDUMP_CALLBACK_INFORMATION);
    DumpFn writeDump=nullptr;
    void Write(HANDLE file,const char* s) { if(file!=INVALID_HANDLE_VALUE) { DWORD n; WriteFile(file,s,static_cast<DWORD>(strlen(s)),&n,nullptr); } }
    HANDLE Open(const char* name,DWORD creation) {
        char path[MAX_PATH]={};
        if(!folder[0] || sprintf_s(path,"%s%s",folder,name)<0) return INVALID_HANDLE_VALUE;
        return CreateFileA(path,GENERIC_WRITE,FILE_SHARE_READ,nullptr,creation,FILE_ATTRIBUTE_NORMAL,nullptr);
    }
    void Report(EXCEPTION_POINTERS* ep) {
        if(!capture || !ep || !ep->ExceptionRecord || !ep->ContextRecord || InterlockedCompareExchange(&reporting,1,0)!=0) return;
        HANDLE f=Open("mc2plus_crash.log",CREATE_ALWAYS);
        if(f!=INVALID_HANDLE_VALUE) {
            char line[1024]; auto* e=ep->ExceptionRecord; auto* c=ep->ContextRecord;
            sprintf_s(line,"MC2Plus crash report\r\nException=%08lX EIP=%08lX thread=%lu tick=%llu\r\nStage=%s LastStage=%s\r\nEAX=%08lX EBX=%08lX ECX=%08lX EDX=%08lX ESI=%08lX EDI=%08lX EBP=%08lX ESP=%08lX\r\n",e->ExceptionCode,c->Eip,GetCurrentThreadId(),GetTickCount64(),stages[stage],stages[lastStage],c->Eax,c->Ebx,c->Ecx,c->Edx,c->Esi,c->Edi,c->Ebp,c->Esp); Write(f,line);
            if(e->ExceptionCode==EXCEPTION_ACCESS_VIOLATION && e->NumberParameters>=2) { sprintf_s(line,"Access type=%llu (0=read,1=write,8=execute) address=%p\r\n",static_cast<unsigned long long>(e->ExceptionInformation[0]),reinterpret_cast<void*>(e->ExceptionInformation[1])); Write(f,line); }
            // Bounded raw EBP walk; no symbol engine or unsafe direct dereference.
            DWORD bp=c->Ebp; Write(f,"Raw EBP chain (may be incomplete):\r\n");
            for(int i=0;i<16 && bp;++i) { DWORD pair[2]={}; SIZE_T got=0; if(!ReadProcessMemory(GetCurrentProcess(),reinterpret_cast<void*>(bp),pair,sizeof(pair),&got)||got!=sizeof(pair)||!pair[1]) break; sprintf_s(line,"  %08lX\r\n",pair[1]); Write(f,line); if(pair[0]<=bp || pair[0]-bp>0x100000) break; bp=pair[0]; }
            Write(f,"Recent events:\r\n");
            if(TryAcquireSRWLockShared(&lock)) { for(unsigned i=0;i<used;++i) Write(f,ring[(next+Capacity-used+i)%Capacity]); ReleaseSRWLockShared(&lock); } else Write(f,"Ring busy; snapshot skipped. See mc2plus.log.\r\n");
            FlushFileBuffers(f); CloseHandle(f);
        }
        if(dump && writeDump) { HANDLE d=Open("mc2plus_crash.dmp",CREATE_ALWAYS); if(d!=INVALID_HANDLE_VALUE) { MINIDUMP_EXCEPTION_INFORMATION info={GetCurrentThreadId(),ep,FALSE}; BOOL ok=writeDump(GetCurrentProcess(),GetCurrentProcessId(),d,MiniDumpNormal,&info,nullptr,nullptr); CloseHandle(d); if(!ok) { char path[MAX_PATH]; if(sprintf_s(path,"%smc2plus_crash.dmp",folder)>0) DeleteFileA(path); } } }
        InterlockedExchange(&reporting,0);
    }
    int __cdecl ExceptionHook(EXCEPTION_POINTERS* ep) { Report(ep); return datStack::ExceptionFilterCombined(ep); }
}

bool PlusDebug::Enabled(Channel ch,Level l) { return enabled && ch>=Core && ch<Count && channels[ch] && l<=level; }
void PlusDebug::Log(Channel ch,Level l,const char* format,...) {
    if(!Enabled(ch,l)) return;
    char message[384]; va_list args; va_start(args,format); _vsnprintf_s(message,sizeof(message),_TRUNCATE,format,args); va_end(args);
    char line[512]; SYSTEMTIME t; GetLocalTime(&t);
    _snprintf_s(line,sizeof(line),_TRUNCATE,"%02u:%02u:%02u.%03u [%s] [%s] [T%lu] %s\r\n",t.wHour,t.wMinute,t.wSecond,t.wMilliseconds,levels[l],names[ch],GetCurrentThreadId(),message);
    AcquireSRWLockExclusive(&lock); strcpy_s(ring[next],line); next=(next+1)%Capacity; if(used<Capacity) ++used; Write(logFile,line); ReleaseSRWLockExclusive(&lock);
}
void PlusDebug::Stage(StageId s) { if(enabled && capture) { stage=s; if(s!=Idle) lastStage=s; } }
PlusDebug::Scope::Scope(StageId s):prior(static_cast<StageId>(stage)) { Stage(s); }
PlusDebug::Scope::~Scope() { if(enabled && capture) stage=prior; }
void PlusDebug::Install() {
    enabled=PlusConfig::GetBool("Debug","EnableDebug",false);
    if(!enabled) { CustomExceptionHandler::Install(); return; }
    float v=PlusConfig::GetFloat("Debug","LogLevel",2); level=v<0?0:v>3?3:static_cast<int>(v);
    channels[Core]=true;
    for(int i=1;i<Count;++i) { char key[64]; sprintf_s(key,"Log%s",names[i]); channels[i]=PlusConfig::GetBool("Debug",key,false); }
    capture=PlusConfig::GetBool("Debug","EnableCrashReport",true);
    dump=capture && PlusConfig::GetBool("Debug","EnableMiniDump",false);
    DWORD n=GetModuleFileNameA(nullptr,folder,MAX_PATH); if(n && n<MAX_PATH) { char* slash=strrchr(folder,'\\'); if(slash) slash[1]=0; else folder[0]=0; } else folder[0]=0;
    logFile=Open("mc2plus.log",CREATE_ALWAYS);
    if(dump) { HMODULE module=GetModuleHandleA("dbghelp.dll"); if(module) writeDump=reinterpret_cast<DumpFn>(GetProcAddress(module,"MiniDumpWriteDump")); }
    if(capture) InstallCallback("ExceptMain", "MC2Plus diagnostics then native exception filter", &ExceptionHook, {cb::call(0x618232)});
    else CustomExceptionHandler::Install();
    Log(Core,Info,"MC2Plus debug initialized: level=%d crash=%d minidump=%d",level,int(capture),int(writeDump!=nullptr));
}
