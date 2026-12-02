#include "ControllerVibration.h"
#include "PlusConfig.h"
#include "PlusDebug.h"
#include <mccar/carsim.h>
#include <veh_dyna/transmission.h>
#include <age/vehicle/nitro.h>
#include <age/vehicle/carSSTurbo.h>
#include <Windows.h>
#include <Xinput.h>
#include <cmath>
#include <cstring>
#include <initializer_list>

namespace {
    using GetStateFn = DWORD (WINAPI*)(DWORD, XINPUT_STATE*);
    using SetStateFn = DWORD (WINAPI*)(DWORD, XINPUT_VIBRATION*);
    GetStateFn getState = nullptr;
    SetStateFn setState = nullptr;
    SRWLOCK outputLock = SRWLOCK_INIT;
    struct Output { WORD left=0, right=0; ULONGLONG tick=0; } output;
    bool workerReady=false;
    struct Settings {
        bool enabled=false, debug=false;
        float master=0.75f, collision=.85f, landing=.65f, boost=.35f,
              burnout=.35f, drift=.30f, shift=.20f, speed=.12f;
    } cfg;
    float Clamp(float x,float lo=0,float hi=1) { return x<lo?lo:x>hi?hi:x; }
    float Gain(const char* key,float def) { return Clamp(PlusConfig::GetFloat("ControllerVibration",key,def)); }
    void Reload() {
        static unsigned generation=~0u;
        unsigned g=PlusConfig::Generation(); if(g==generation)return; generation=g;
        cfg.enabled=PlusConfig::GetBool("ControllerVibration","EnableControllerVibration",false);
        cfg.debug=PlusConfig::GetBool("ControllerVibration","Debug",false);
        cfg.master=Gain("Intensity",.75f);cfg.collision=Gain("CollisionIntensity",.85f);
        cfg.landing=Gain("LandingIntensity",.65f);cfg.boost=Gain("BoostIntensity",.35f);
        cfg.burnout=Gain("BurnoutIntensity",.35f);cfg.drift=Gain("DriftIntensity",.30f);
        cfg.shift=Gain("ShiftIntensity",.20f);cfg.speed=Gain("SpeedIntensity",.12f);
    }
    void Publish(float left,float right) {
        AcquireSRWLockExclusive(&outputLock);
        output.left=static_cast<WORD>(Clamp(left)*65535.f+.5f);
        output.right=static_cast<WORD>(Clamp(right)*65535.f+.5f);
        output.tick=GetTickCount64(); ReleaseSRWLockExclusive(&outputLock);
    }
    bool Foreground() { DWORD pid=0; GetWindowThreadProcessId(GetForegroundWindow(),&pid); return pid==GetCurrentProcessId(); }
    DWORD WINAPI OutputWorker(void*) {
        DWORD selected=XUSER_MAX_COUNT;
        WORD lastL=0,lastR=0;
        ULONGLONG retry=0;
        for (;;) {
            Output request; AcquireSRWLockShared(&outputLock);request=output;ReleaseSRWLockShared(&outputLock);
            auto now=GetTickCount64();
            bool live=request.tick && now-request.tick<=150 && Foreground();
            WORD l=live?request.left:0,r=live?request.right:0;
            if(selected==XUSER_MAX_COUNT && live && now>=retry) {
                retry=now+500;
                for(DWORD i=0;i<XUSER_MAX_COUNT;++i) { XINPUT_STATE s={}; if(getState(i,&s)==ERROR_SUCCESS){selected=i;lastL=lastR=0;break;} }
            }
            if(selected<XUSER_MAX_COUNT) {
                XINPUT_STATE s={};
                if(getState(selected,&s)!=ERROR_SUCCESS) {
                    XINPUT_VIBRATION zero={};setState(selected,&zero);selected=XUSER_MAX_COUNT;retry=now+500;
                } else if(l!=lastL || r!=lastR) {
                    XINPUT_VIBRATION v={l,r};
                    if(setState(selected,&v)==ERROR_SUCCESS){lastL=l;lastR=r;}
                    else {XINPUT_VIBRATION zero={};setState(selected,&zero);selected=XUSER_MAX_COUNT;retry=now+500;}
                }
            }
            Sleep(10);
        }
    }
    bool Start() {
        if(workerReady)return true;
        static bool attempted=false;if(attempted)return false;attempted=true;
        wchar_t dir[MAX_PATH];UINT len=GetSystemDirectoryW(dir,MAX_PATH);
        if(!len||len>=MAX_PATH-32)return false;
        for(const wchar_t* name:{L"xinput1_4.dll",L"xinput1_3.dll",L"xinput9_1_0.dll"}) {
            wchar_t path[MAX_PATH];lstrcpyW(path,dir);lstrcatW(path,L"\\");lstrcatW(path,name);
            HMODULE m=LoadLibraryW(path);if(!m)continue;
            getState=reinterpret_cast<GetStateFn>(GetProcAddress(m,"XInputGetState"));
            setState=reinterpret_cast<SetStateFn>(GetProcAddress(m,"XInputSetState"));
            if(getState&&setState)break;FreeLibrary(m);getState=nullptr;setState=nullptr;
        }
        if(!getState||!setState)return false;
        // Process-lifetime plugin: pin code before starting the watchdog thread.
        HMODULE self=nullptr;
        if(!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_PIN,
            reinterpret_cast<LPCWSTR>(&outputLock),&self))return false;
        HANDLE thread=CreateThread(nullptr,0,OutputWorker,nullptr,0,nullptr);
        if(!thread)return false;CloseHandle(thread);workerReady=true;
        PlusDebug::Log(PlusDebug::Core,PlusDebug::Info,"[ControllerVibration] v0.1 XInput watchdog ready");return true;
    }
    struct Pulse { float value=0, age=0, duration=1;
        void Trigger(float v,float d){value=v;age=0;duration=d;}
        float Step(float dt){float w=value*Clamp(1-age/duration);age+=dt;return w;}
    } collision,landing,shift,boostKick;
    const mcCarSim* previousCar=nullptr;
    const vehNitro* previousNitro=nullptr;
    unsigned short previousCharges=0;
    bool ready=false, previousGround=false, previousBoost=false, previousSST=false;
    int previousGear=-1;
    float air=0,down=0,cooldown=0,driftWeight=0;
    Vector3 previousVelocity(0,0,0);
    ULONGLONG previousTick=0;
    void Clear() {
        previousCar=nullptr;previousNitro=nullptr;previousCharges=0;ready=false;
        previousGround=previousBoost=previousSST=false;previousGear=-1;air=down=cooldown=driftWeight=0;
        previousTick=0;collision=Pulse{};landing=Pulse{};shift=Pulse{};boostKick=Pulse{};
    }
}
bool ControllerVibration::Enabled(){Reload();return cfg.enabled;}
void ControllerVibration::Reset(){Clear();if(workerReady)Publish(0,0);}
void ControllerVibration::Update(uintptr_t address,const Vector3& velocity) {
    if(!Enabled()||!address||!Foreground()){Reset();return;}
    if(!Start())return;
    const auto* sim=reinterpret_cast<const mcCarSim*>(address);
    auto now=GetTickCount64();
    if(previousCar!=sim||!previousTick||now-previousTick>150){Clear();previousCar=sim;}
    if(previousTick==now)return;
    float dt=previousTick?Clamp(float(now-previousTick)*.001f,0,.05f):0;
    previousTick=now;
    bool grounded=false;float slip=0;
    if(sim->m_NumWheels<1||sim->m_NumWheels>4){Reset();return;}
    for(int i=0;i<sim->m_NumWheels;++i){const auto* w=sim->m_Wheels[i];if(!w){Reset();return;}
        if(w->m_OnGround){grounded=true;if(w->m_IsSliding&&std::isfinite(w->m_SlidingStrength))slip=Clamp(fmaxf(slip,w->m_SlidingStrength));}}
    const auto* nitro=sim->m_Nitro;
    bool n=nitro&&(static_cast<unsigned>(nitro->dword_40)&255u);
    bool s=sim->m_SSTurbo&&(static_cast<unsigned>(sim->m_SSTurbo->dword_70)&255u);
    unsigned short charges=0;if(nitro)std::memcpy(&charges,reinterpret_cast<const unsigned char*>(&nitro->m_NitrosMax)+2,sizeof(charges));
    int gear=sim->m_Transmission?sim->m_Transmission->m_CurrentGear:-1;
    float speed=sqrtf(velocity.X*velocity.X+velocity.Z*velocity.Z)*3.6f;
    if(!std::isfinite(speed)||!std::isfinite(velocity.Y)){Reset();return;}
    if(ready){
        cooldown=fmaxf(0,cooldown-dt);
        float dx=velocity.X-previousVelocity.X,dz=velocity.Z-previousVelocity.Z;
        float impact=sqrtf(dx*dx+dz*dz);
        if(impact>=3&&cooldown<=0){collision.Trigger(Clamp((impact-3)/22,.15f,1),.30f);cooldown=.12f;}
        if(!grounded){if(previousGround){air=down=0;}air+=dt;down=fmaxf(down,-velocity.Y);}
        else if(!previousGround){if(air>=.08f&&down>=1.5f)landing.Trigger(Clamp(down/8,.25f,1),.24f);air=down=0;}
        if(gear>=2&&gear<=7&&previousGear>=2&&previousGear<=7&&gear!=previousGear&&speed>15)shift.Trigger(1,.085f);
        if((n&&(!previousBoost||nitro!=previousNitro))||(s&&!previousSST)||(nitro&&nitro==previousNitro&&charges<previousCharges))boostKick.Trigger(1,.22f);
    }
    ready=true;previousVelocity=velocity;previousGround=grounded;previousGear=gear;previousNitro=nitro;previousCharges=charges;previousBoost=n;previousSST=s;
    float c=collision.Step(dt)*cfg.collision,a=landing.Step(dt)*cfg.landing,g=shift.Step(dt)*cfg.shift;
    float b=boostKick.Step(dt)*cfg.boost+(n||s?.50f*cfg.boost:0);
    float u=sim->m_BurnoutCharging?cfg.burnout:0;
    float target=grounded&&speed>20&&!sim->m_BurnoutCharging?slip:0;
    driftWeight+=(target-driftWeight)*(1-expf(-12*dt));
    float d=driftWeight*cfg.drift,v=grounded?Clamp((speed-100)/150)*cfg.speed:0;
    float left=Clamp(c+a+.65f*b+.35f*u+.25f*d+.65f*g+.65f*v)*cfg.master;
    float right=Clamp(.65f*c+.45f*a+.75f*b+u+d+g+v)*cfg.master;
    Publish(left,right);
    if(cfg.debug){static ULONGLONG last=0;if(now-last>=500){last=now;PlusDebug::Log(PlusDebug::Core,PlusDebug::Info,"[ControllerVibration] left=%.2f right=%.2f collision=%.2f landing=%.2f boost=%.2f burnout=%.2f drift=%.2f shift=%.2f speed=%.2f",left,right,c,a,b,u,d,g,v);}}
}
