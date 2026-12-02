#include "BoostFOV.h"
#include "PlusConfig.h"
#include "PlusDebug.h"
#include <mc2hook/mc2hook.h>
#include <Windows.h>
#include <cmath>
#include <cstdint>

static_assert(sizeof(void*) == 4, "BoostFOV requires Win32");
namespace {
    struct Settings { float increase=8.0f, attack=.75f, hold=0.f, release=2.25f; } cfg;
    bool installed=false;
    uintptr_t previousCar=0, previousNitro=0;
    unsigned short previousCharges=0;
    bool previousNitroActive=false, previousSSTActive=false;
    ULONGLONG lastTick=0, lastLog=0;
    float age=0, current=0, start=0;
    bool running=false;
    float Clamp(float x,float lo,float hi) { return x<lo?lo:x>hi?hi:x; }
    float F(const char* key,float def,float lo,float hi) { return Clamp(PlusConfig::GetFloat("BoostFOV",key,def),lo,hi); }
    template<class T> bool Read(uintptr_t address,T& v) {
        SIZE_T n=0;
        return address && ReadProcessMemory(GetCurrentProcess(),reinterpret_cast<const void*>(address),&v,sizeof(v),&n) && n==sizeof(v);
    }
    bool ReadBoost(uintptr_t& car,uintptr_t& nitro,unsigned short& charges,bool& nitroActive,bool& sstActive) {
        uintptr_t state=0,manager=0,player=0,entity=0,sst=0;
        int mode=0,count=0; unsigned char pause=0,localPause=0,network=0,n=0,t=0;
        if(!Read(0x6C3421,network)||network||!Read(0x6C3890,state)||!state||
           !Read(state+4,mode)||mode!=2||!Read(state+8,localPause)||localPause||!Read(state+9,pause)||pause||
           !Read(0x69585C,manager)||!manager||!Read(manager+0x28,count)||count!=1||
           !Read(manager+8,player)||!player||!Read(player+0x10,entity)||!entity||
           !Read(entity+0x48,car)||!car||!Read(car+0x1D0,nitro)||!Read(car+0x1D4,sst)||
           (nitro&&(!Read(nitro+0x40,n)||!Read(nitro+0x0E,charges)))||
           (sst&&!Read(sst+0x70,t))) return false;
        nitroActive=nitro&&n; sstActive=sst&&t;
        return true;
    }
    void Reset() {
        previousCar=previousNitro=0; previousCharges=0;
        previousNitroActive=previousSSTActive=false;
        age=current=start=0; running=false; lastTick=0;
    }
    bool enabled=false;
    void ReloadFovSettings() {
        static unsigned seen=~0u; auto gen=PlusConfig::Generation(); if(seen==gen)return; seen=gen;
        enabled=PlusConfig::GetBool("BoostFOV","EnableBoostFOV",false);
    cfg.increase=F("FOVIncrease",8,0,20);
    cfg.attack=F("AttackTime",.75f,.03f,5); cfg.hold=F("HoldTime",0.f,0.f,10.f); cfg.release=F("ReleaseTime",2.25f,.03f,10);
    }
    float Update(uintptr_t trackedCar,float baseFov,float nativeFov) {
        uintptr_t car=0,nitro=0; unsigned short charges=0; bool n=false,s=false;
        if(!std::isfinite(baseFov)||baseFov<5||baseFov>150||!ReadBoost(car,nitro,charges,n,s)) { Reset(); return nativeFov; }
        if(trackedCar!=car) return nativeFov; // Other cameras retain native behavior.
        const auto now=GetTickCount64();
        if(car!=previousCar||(lastTick&&now-lastTick>500)) { Reset(); previousCar=car; }
        const float dt=lastTick?Clamp(float(now-lastTick)*.001f,0,.05f):1.f/60.f;
        lastTick=now;
        const bool consumed=nitro&&nitro==previousNitro&&charges<previousCharges;
        const bool trigger=consumed||(n&&(!previousNitroActive||nitro!=previousNitro))||(s&&!previousSSTActive);
        // Advance the existing envelope before retriggering so the FOV is
        // continuous when a new charge is consumed during a previous pulse.
        if(running) {
            age=Clamp(age+dt,0,cfg.attack+cfg.hold+cfg.release);
            if(age<cfg.attack) {
                const float u=age/cfg.attack;
                const float remaining=1-u;
                current=start+(cfg.increase-start)*(1-remaining*remaining*remaining);
            } else if(age<cfg.attack+cfg.hold) {
                current=cfg.increase;
            } else {
                const float u=Clamp((age-cfg.attack-cfg.hold)/cfg.release,0,1);
                current=cfg.increase*(1-std::pow(u,1.5f));
                if(u>=1) { current=0; running=false; }
            }
        }
        if(trigger) {
            start=current;
            age=0;
            running=true;
            PlusDebug::Log(PlusDebug::Fov,PlusDebug::Info,"FOV impulse: nitro=%d sst=%d consumed=%d charges=%u start=%.3f",int(n),int(s),int(consumed),unsigned(charges),start);
        }
        previousNitro=nitro; previousCharges=charges; previousNitroActive=n; previousSSTActive=s;
        const float extra=current;
        const float result=baseFov+Clamp(extra,0,Clamp(150-baseFov,0,30));
        if(PlusDebug::Enabled(PlusDebug::Fov,PlusDebug::Verbose)&&(!lastLog||now-lastLog>=500)) {
            lastLog=now; PlusDebug::Log(PlusDebug::Fov,PlusDebug::Verbose,"base=%.3f nativeBoost=%.3f customBoost=%.3f final=%.3f age=%.3f",baseFov,nativeFov-baseFov,result-baseFov,result,age);
        }
        return result;
    }
}

float BoostFOV::Compose(const void* trackedCar,float baseFov,float nativeFov) {
    if(!installed) return nativeFov;
    ReloadFovSettings();
    if(!enabled) { Reset(); return nativeFov; }
    PlusDebug::Scope scope(PlusDebug::FovProjection);
    return Update(reinterpret_cast<uintptr_t>(trackedCar),baseFov,nativeFov);
}

void BoostFOV::Install() {
    if(installed||!PlusConfig::GetBool("BoostFOV","EnableBoostFOV",false)) return;
    if(HookConfig::GetBool("General","SpeedrunMode",false)||HookConfig::GetBool("Graphics","MirrorMode",false)) return;
    ReloadFovSettings();
    Reset();
    installed=true;
    PlusDebug::Log(PlusDebug::Fov,PlusDebug::Info,"Impulse FOV enabled: peak %.2f degrees, attack %.3fs, hold %.3fs, release %.3fs",cfg.increase,cfg.attack,cfg.hold,cfg.release);
}
