#include "ExhaustVFX.h"
#include "PlusConfig.h"
#include "PlusDebug.h"
#include "../core/ResourceManager.h"
#include <mc2hook/mc2hook.h>
#include <age/age.h>
#include <age/data/timemgr.h>
#include <age/gfx/rstate.h>
#include <veh_dyna/engine.h>
#include <veh_dyna/transmission.h>
#include <Windows.h>
#include <d3d9.h>
#include <dsound.h>
#include <random>
#pragma comment(lib, "dsound.lib")
#include <cstdint>
#include <cstddef>
#include <cstdio>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

namespace {
// Single-player backfire with native exhaust outlets. Read-only game sampling; no native
// emitter or boost structure is modified. Row-vector matrices as in the SDK.
static_assert(sizeof(void*)==4,"ExhaustVFX requires Win32");
struct Vec { float x,y,z; };
struct Mat34 { Vec row[4]; };
struct Mat44 { float m[4][4]; };
static_assert(sizeof(Mat34)==48,"MTX layout");
struct Vertex { float x,y,z,rhw; DWORD color; float u,v; };
struct Config { bool enabled=false, up=true, down=false, release=false; float rpm=.75f, throttle=.65f, duration=.20f, size=.25f, intensity=1, cooldown=.18f; bool flash=true; float flashDuration=.10f, flashSize=.15f, flashIntensity=.80f; bool sound=true; float soundVolume=.80f; } cfg;
bool turboEnabled=true, turboDown=false, datReady=false;
float turboVolume=.80f;
Mat34 viperPivots[2]={};
int previousCar=-1;
uintptr_t previousModel=0;
IDirect3DDevice9* textureDevice=nullptr;
constexpr unsigned FlameFrameCount=14;
IDirect3DTexture9* flameFrames[FlameFrameCount]={};
constexpr unsigned FlashFrameCount=14;
IDirect3DTexture9* flashFrames[FlashFrameCount]={};
bool flashReady=false;
bool viperPivotsReady=false, attemptedTextures=false, texturesReady=false;
uintptr_t previousEntity=0,previousSim=0;
bool sampleReady=false, frameReady=false;
unsigned previousFrame=0;
int previousGear=0;
float previousRPM=0,previousThrottle=0, flameAge=100, lockout=0;
ULONGLONG previousTick=0, lastStatus=0;
float Clamp(float x,float lo,float hi){return x<lo?lo:(x>hi?hi:x);}
float Setting(const char* key,float def,float lo,float hi){return Clamp(PlusConfig::GetFloat("Backfire",key,def),lo,hi);}
bool Finite(Vec v){return std::isfinite(v.x)&&std::isfinite(v.y)&&std::isfinite(v.z);}
Vec Add(Vec a,Vec b){return {a.x+b.x,a.y+b.y,a.z+b.z};}
float Dot(Vec a,Vec b){return a.x*b.x+a.y*b.y+a.z*b.z;}
Vec Cross(Vec a,Vec b){return {a.y*b.z-a.z*b.y,a.z*b.x-a.x*b.z,a.x*b.y-a.y*b.x};}
Vec Scale(Vec a,float s){return {a.x*s,a.y*s,a.z*s};}
Vec Unit(Vec a){const float n=std::sqrt(a.x*a.x+a.y*a.y+a.z*a.z);return std::isfinite(n)&&n>.001f?Scale(a,1/n):Vec{0,0,0};}
Vec Rotate(const Mat34& m,Vec v){return Add(Add(Scale(m.row[0],v.x),Scale(m.row[1],v.y)),Scale(m.row[2],v.z));}
Vec Transform(const Mat34& m,Vec v){return Add(Rotate(m,v),m.row[3]);}
bool ValidMatrix(const Mat34& m){for(auto v:m.row)if(!Finite(v))return false;for(int i=0;i<3;++i){auto v=m.row[i];float n=v.x*v.x+v.y*v.y+v.z*v.z;if(n<.01f||n>25)return false;}return true;}
template<class T> bool Read(uintptr_t a,T& v){SIZE_T got=0;return a&&ReadProcessMemory(GetCurrentProcess(),reinterpret_cast<const void*>(a),&v,sizeof(v),&got)&&got==sizeof(v);}
template<class T> void Release(T*& p){if(p){p->Release();p=nullptr;}}
void ResetSample(){sampleReady=false;previousEntity=previousSim=previousModel=0;previousCar=-1;previousTick=0;flameAge=100;lockout=0;}
void Status(const char* msg){auto now=GetTickCount64();if(!lastStatus||now-lastStatus>=2000){lastStatus=now;PlusDebug::Log(PlusDebug::Exhaust,PlusDebug::Verbose,"%s",msg);}}
bool ReadPivot(const char* name,Mat34& m){std::vector<unsigned char> bytes;if(!ResourceManager::Read(name,bytes)||bytes.size()!=sizeof(m))return false;std::memcpy(&m,bytes.data(),sizeof(m));return ValidMatrix(m);}
// DAT payload preserves the validated BGRA layout: width, height, texels.
IDirect3DTexture9* LoadTexture(IDirect3DDevice9* dev,const char* name){
    std::vector<unsigned char> bytes;if(!ResourceManager::Read(std::string("textures/exhaust/")+name,bytes)||bytes.size()<8)return nullptr;
    uint32_t wh[2]={};std::memcpy(wh,bytes.data(),8);if(!wh[0]||!wh[1]||wh[0]>512||wh[1]>512||bytes.size()!=8+size_t(wh[0])*wh[1]*4)return nullptr;
    const unsigned char* data=bytes.data()+8;
    IDirect3DTexture9* tex=nullptr;if(FAILED(dev->CreateTexture(wh[0],wh[1],1,0,D3DFMT_A8R8G8B8,D3DPOOL_MANAGED,&tex,nullptr))||!tex)return nullptr;
    D3DLOCKED_RECT lr={};if(FAILED(tex->LockRect(0,&lr,nullptr,0))){Release(tex);return nullptr;}
    for(unsigned y=0;y<wh[1];++y)std::memcpy(static_cast<unsigned char*>(lr.pBits)+y*lr.Pitch,data+size_t(y)*wh[0]*4,wh[0]*4);
    if(FAILED(tex->UnlockRect(0))){Release(tex);return nullptr;}return tex;
}
bool EnsureTextures(IDirect3DDevice9* dev){
    if(textureDevice!=dev){for(auto& tex:flameFrames)Release(tex);for(auto& tex:flashFrames)Release(tex);flashReady=false;textureDevice=dev;attemptedTextures=texturesReady=false;}
    if(attemptedTextures)return texturesReady;attemptedTextures=true;
    texturesReady=true;
    for(unsigned i=0;i<FlameFrameCount;++i){
        char name[64];sprintf_s(name,"backfire_flame_%02u.bgra",i);
        flameFrames[i]=LoadTexture(dev,name);
        if(!flameFrames[i]){texturesReady=false;PlusDebug::Log(PlusDebug::Exhaust,PlusDebug::Error,"Missing flame frame %u: %s",i,name);break;}
    }
    if(!texturesReady)for(auto& tex:flameFrames)Release(tex);
    if(texturesReady&&cfg.flash){
        flashReady=true;
        for(unsigned i=0;i<FlashFrameCount;++i){
            char name[64];sprintf_s(name,"backfire_flash_%02u.bgra",i);
            flashFrames[i]=LoadTexture(dev,name);
            if(!flashFrames[i]){flashReady=false;PlusDebug::Log(PlusDebug::Exhaust,PlusDebug::Warning,"Missing flash frame %u; secondary flash disabled",i);break;}
        }
        if(!flashReady)for(auto& tex:flashFrames)Release(tex);
    }
    if(!texturesReady)PlusDebug::Log(PlusDebug::Exhaust,PlusDebug::Error,"Flame texture unavailable; rendering disabled");
    return texturesReady;
}
struct Player {uintptr_t entity=0,sim=0,modelPtr=0;Mat34 model={};Mat34 pivots[2]={};unsigned pivotCount=0;int car=-1,gear=0;float rpm=0, throttle=0;};
// Native model initialization at 4CE121..4CE199 registers flame0/flame1
// via 5134A0. Constructor 513E00 allocates exactly two local Matrix34s
// at +2D0 and +300; signed outlet count at +2BC, owning sim at +2B8.
// Read only: no loader call, native allocation, or additional hook.
bool NativeOutlets(Player& p){
    uintptr_t exhaust=0,owner=0,vt=0; int16_t count=0;
    if(!Read(p.entity+0x4C,p.modelPtr)||!p.modelPtr)return false;
    if(p.car==9&&viperPivotsReady){p.pivots[0]=viperPivots[0];p.pivots[1]=viperPivots[1];p.pivotCount=2;return true;}
    if(!Read(p.modelPtr+0x70,exhaust)||!exhaust||!Read(exhaust,vt)||vt!=0x648E00||
       !Read(exhaust+0x2B8,owner)||owner!=p.sim||!Read(exhaust+0x2BC,count)||count<1||count>2)return false;
    for(int i=0;i<count;++i){Mat34 m={};
        if(!Read(exhaust+0x2D0+sizeof(Mat34)*i,m)||!ValidMatrix(m))continue;
        const Vec t=m.row[3]; if(Dot(t,t)>100.0f||Dot(t,t)<0.0001f)continue;
        p.pivots[p.pivotCount++]=m;
    }
    return p.pivotCount!=0;
}
bool Sample(Player& p){
    uintptr_t state=0,manager=0,player=0,collider=0,parent=0,engine=0,trans=0;int mode=0,count=0,car=0;unsigned char network=0,pause1=0,pause2=0;
    if(!Read(0x6C3421,network)||network||!Read(0x6C3890,state)||!state||!Read(state+4,mode)||mode!=2||!Read(state+8,pause1)||pause1||!Read(state+9,pause2)||pause2||datTimeManager::SpeedrunMode)return false;
    if(!Read(0x6C2FF4,car))return false;
    p.car=car;
    if(!Read(0x69585C,manager)||!manager||!Read(manager+0x28,count)||count!=1||!Read(manager+8,player)||!player||!Read(player+0x10,p.entity)||!p.entity||!Read(p.entity+0x48,p.sim)||!p.sim||!Read(p.sim+0x6C,collider)||!collider||!Read(collider+4,parent)||!parent||!Read(parent+0x10,p.model)||!ValidMatrix(p.model)){Status("Player/model transform unavailable");return false;}
    // Model Init in the SDK's ghost path uses this parent transform. Do not
    // substitute center-of-mass transform, which would offset the exhausts.
    float rpm=0,maxRPM=0;
    if(!Read(p.sim+0x14,engine)||!engine||!Read(p.sim+0x18,trans)||!trans||!Read(trans+offsetof(vehTransmission,m_CurrentGear),p.gear)||!Read(engine+offsetof(vehEngine,m_CurrentRPM),rpm)||!Read(engine+offsetof(vehEngine,m_MaxRPM),maxRPM)||!Read(p.sim+0x74,p.throttle)){Status("Engine/transmission sample unavailable");return false;}
    if(p.gear<0||p.gear>7||!std::isfinite(rpm)||!std::isfinite(maxRPM)||maxRPM<500||maxRPM>30000||!std::isfinite(p.throttle)){Status("Engine/transmission sample out of range");return false;}
    p.rpm=Clamp(rpm/maxRPM,0,2);p.throttle=Clamp(p.throttle,0,1);
    if(!NativeOutlets(p)){Status("No valid native exhaust outlets for player vehicle");return false;}
    return true;
}
// Native SFX category gain, verified against the supplied MC2 executable.
// 4277E0: SfxVolumeVar callback -> 53E1A0(category 0, slider/10).
// 53DF10: squares raw category gain at 6C2C9C into 6C2E70.
// 52BDB0: native sound volume computation consumes the squared category gain.
bool NativeSFXGain(float& gain){
    static const bool supported=[](){
        const unsigned char expected[]={0x8b,0x44,0x24,0x04,0x56,0x8b,0xf1,0x8b,0x08,0xe8,0x32,0x48,0x02,0x00,0x8b,0x08,0xdb,0x41,0x1c,0x51,0xb9,0x70,0x2c,0x6c,0x00,0xda,0x35,0x0c,0x10,0x63,0x00,0xd9,0x1c,0x24,0x6a,0x00,0xe8,0x97,0x69,0x11,0x00};
        const unsigned char curve[]={0xd9,0x41,0x2c,0xd9,0xc0,0xd8,0xc9,0xd9,0x99,0x00,0x02,0x00,0x00,0xdd,0xd8};
        unsigned char actual[sizeof(expected)]={},actualCurve[sizeof(curve)]={};
        return reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr))==0x400000 &&
            Read(0x4277E0,actual)&&std::memcmp(actual,expected,sizeof(expected))==0&&
            Read(0x53DF1A,actualCurve)&&std::memcmp(actualCurve,curve,sizeof(curve))==0;
    }();
    uintptr_t manager=0;
    float raw=0,effective=0;
    if(!supported||!Read(0x6CE2E4,manager)||!manager||
       !Read(0x6C2C9C,raw)||!Read(0x6C2E70,effective)||
       !std::isfinite(raw)||!std::isfinite(effective)||raw<0||raw>1.001f||effective<0||effective>1.001f||
       std::fabs(effective-raw*raw)>.015f)return false;
    gain=Clamp(effective,0,1);return true;
}
// Independent DirectSound playback with native SFX gain synchronization.
// PCM resources are signed 16-bit little-endian, mono, 22050 Hz.
struct PopAudio {
    bool turbo=false;
    explicit PopAudio(bool isTurbo=false):turbo(isTurbo){}
    bool Enabled() const { return turbo?turboEnabled:cfg.sound; }
    float Volume() const { return turbo?turboVolume:cfg.soundVolume; }
    IDirectSound8* device=nullptr;
    IDirectSoundBuffer* voices[5][2]={};
    unsigned nextVoice[5]={};
    std::vector<unsigned> available;
    std::mt19937 rng{static_cast<unsigned>(GetTickCount64())};
    bool attempted=false;
    LONG lastVolume=1; // sentinel above DirectSound maximum
    bool warnedGain=false;
    float CurrentGain(){
        float native=0;
        if(!NativeSFXGain(native)){
            if(!warnedGain){PlusDebug::Log(PlusDebug::Exhaust,PlusDebug::Warning,"Native SFX gain unavailable; backfire audio muted");warnedGain=true;}
            return 0;
        }
        warnedGain=false;return Clamp(native*Volume(),0,1);
    }
    void Init(){
        if(attempted||!Enabled()||Volume()<=0)return; attempted=true;
        HWND window=GetForegroundWindow(); DWORD pid=0;
        if(window)GetWindowThreadProcessId(window,&pid);
        if(!window||pid!=GetCurrentProcessId())window=GetDesktopWindow();
        if(FAILED(DirectSoundCreate8(nullptr,&device,nullptr))||!device||
           FAILED(device->SetCooperativeLevel(window,DSSCL_NORMAL))){
            PlusDebug::Log(PlusDebug::Exhaust,PlusDebug::Warning,"Backfire audio initialization failed; VFX unaffected");return;
        }
        WAVEFORMATEX fmt={};fmt.wFormatTag=WAVE_FORMAT_PCM;fmt.nChannels=1;
        fmt.nSamplesPerSec=22050;fmt.wBitsPerSample=16;fmt.nBlockAlign=2;fmt.nAvgBytesPerSec=44100;
        for(unsigned i=0;i<(turbo?1u:5u);++i){
            char name[80];if(turbo) sprintf_s(name,"sounds/turbo/dump_valve.pcm"); else sprintf_s(name,"sounds/exhaust/backfire_pop_%02u.pcm",i+1);
            std::vector<unsigned char> data;
            if(!ResourceManager::Read(name,data)||data.size()<4||data.size()>44100||data.size()%2)continue;
            DSBUFFERDESC desc={};desc.dwSize=sizeof(desc);desc.dwFlags=DSBCAPS_CTRLVOLUME|DSBCAPS_GETCURRENTPOSITION2;
            desc.dwBufferBytes=static_cast<DWORD>(data.size());desc.lpwfxFormat=&fmt;
            for(auto& voice:voices[i]){
                if(FAILED(device->CreateSoundBuffer(&desc,&voice,nullptr))||!voice)continue;
                void *a=nullptr,*b=nullptr;DWORD na=0,nb=0;
                if(FAILED(voice->Lock(0,desc.dwBufferBytes,&a,&na,&b,&nb,0))){Release(voice);continue;}
                if(na)std::memcpy(a,data.data(),na);if(nb)std::memcpy(b,data.data()+na,nb);
                if(FAILED(voice->Unlock(a,na,b,nb))){Release(voice);continue;}
                if(FAILED(voice->SetVolume(DSBVOLUME_MIN))){Release(voice);continue;}
            }
            if(voices[i][0]||voices[i][1])available.push_back(i);
        }
        PlusDebug::Log(PlusDebug::Exhaust,PlusDebug::Info,"%s audio: %u samples ready",turbo?"Knight turbo":"Backfire",static_cast<unsigned>(available.size()));
    }
    bool SyncVolume(){
        if(!Enabled()||available.empty())return false;
        const float gain=CurrentGain();
        const LONG volume=gain<=0.00001f?DSBVOLUME_MIN:static_cast<LONG>(Clamp(2000.0f*std::log10(gain),float(DSBVOLUME_MIN),0));
        if(volume!=lastVolume){
            for(auto& sample:voices)for(auto* voice:sample)if(voice){
                if(FAILED(voice->SetVolume(volume)))voice->Stop();
            }
            lastVolume=volume;
            PlusDebug::Log(PlusDebug::Exhaust,PlusDebug::Info,"Backfire audio gain=%.3f DirectSound=%ld",gain,volume);
        }
        if(gain<=0.00001f){Stop();return false;}
        return true;
    }
    void Play(){
        Init();if(available.empty()||!SyncVolume())return;
        unsigned i=available[std::uniform_int_distribution<size_t>(0,available.size()-1)(rng)];
        unsigned slot=nextVoice[i]++%2;auto* voice=voices[i][slot];if(!voice)voice=voices[i][1-slot];if(!voice)return;
        voice->Stop();if(FAILED(voice->SetVolume(lastVolume)))return;voice->SetCurrentPosition(0);
        HRESULT hr=voice->Play(0,0,0);
        if(FAILED(hr))PlusDebug::Log(PlusDebug::Exhaust,PlusDebug::Warning,"Backfire sound playback failed: 0x%08X",static_cast<unsigned>(hr));
    }
    void Stop(){for(auto& sample:voices)for(auto* voice:sample)if(voice)voice->Stop();}
} popAudio, turboAudio(true);
void UpdateTurbo(){
    static uintptr_t oldEntity=0,oldSim=0,oldTrans=0;
    static int oldGear=-1;
    static ULONGLONG oldTick=0;
    static unsigned oldFrame=0;
    static bool seenFrame=false;
    uintptr_t state=0,manager=0,player=0,entity=0,sim=0,trans=0;
    int mode=0,count=0,car=0,gear=0; unsigned char network=0,pause1=0,pause2=0;
    if(!turboEnabled||!Read(0x6C3421,network)||network||!Read(0x6C3890,state)||!state||!Read(state+4,mode)||mode!=2||!Read(state+8,pause1)||pause1||!Read(state+9,pause2)||pause2||datTimeManager::SpeedrunMode||
       !Read(0x6C2FF4,car)||car!=23||!Read(0x69585C,manager)||!manager||!Read(manager+0x28,count)||count!=1||!Read(manager+8,player)||!player||!Read(player+0x10,entity)||!entity||!Read(entity+0x48,sim)||!sim||!Read(sim+0x18,trans)||!trans||!Read(trans+offsetof(vehTransmission,m_CurrentGear),gear)||gear<0||gear>7){
        oldEntity=oldSim=oldTrans=0;oldGear=-1;oldTick=0;seenFrame=false;turboAudio.Stop();return;
    }
    unsigned frame=Timer::s_LastFrameTick.get();if(seenFrame&&frame==oldFrame)return;seenFrame=true;oldFrame=frame;
    const auto now=GetTickCount64();
    turboAudio.SyncVolume();
    if(oldEntity==entity&&oldSim==sim&&oldTrans==trans&&oldTick&&now-oldTick<=250&&oldGear>=2&&gear>=2&&gear!=oldGear&&(gear>oldGear||turboDown)){
        turboAudio.Play();
        PlusDebug::Log(PlusDebug::Exhaust,PlusDebug::Info,"Knight turbo shift %d -> %d",oldGear,gear);
    }
    oldEntity=entity;oldSim=sim;oldTrans=trans;oldGear=gear;oldTick=now;
}
void Emit(){
    flameAge=0;lockout=cfg.cooldown;
    if(cfg.sound)popAudio.Play();
}
struct Guard {
    IDirect3DDevice9* dev; IDirect3DStateBlock9* state=nullptr; IDirect3DVertexBuffer9* stream=nullptr; UINT offset=0,stride=0; bool ready=false;
    explicit Guard(IDirect3DDevice9* d):dev(d){ready=SUCCEEDED(d->CreateStateBlock(D3DSBT_ALL,&state))&&state&&SUCCEEDED(d->GetStreamSource(0,&stream,&offset,&stride));}
    ~Guard(){if(ready){state->Apply();dev->SetStreamSource(0,stream,offset,stride);}Release(stream);Release(state);}
};
bool MainTarget(IDirect3DDevice9* d,D3DVIEWPORT9& vp){
    IDirect3DSurface9 *rt=nullptr,*bb=nullptr,*depth=nullptr;D3DSURFACE_DESC a={},b={},z={};
    bool ok=SUCCEEDED(d->GetViewport(&vp))&&vp.Width&&vp.Height&&!vp.X&&!vp.Y&&SUCCEEDED(d->GetRenderTarget(0,&rt))&&rt&&SUCCEEDED(d->GetBackBuffer(0,0,D3DBACKBUFFER_TYPE_MONO,&bb))&&bb&&SUCCEEDED(d->GetDepthStencilSurface(&depth))&&depth&&SUCCEEDED(rt->GetDesc(&a))&&SUCCEEDED(bb->GetDesc(&b))&&SUCCEEDED(depth->GetDesc(&z))&&a.Width==b.Width&&a.Height==b.Height&&a.Width==vp.Width&&a.Height==vp.Height&&z.Width>=a.Width&&z.Height>=a.Height;
    Release(depth);Release(bb);Release(rt);return ok;
}
bool Setup(IDirect3DDevice9* d){bool ok=true;
#define SET(c) do{if(FAILED(d->c))ok=false;}while(0)
    SET(SetVertexShader(nullptr));SET(SetPixelShader(nullptr));SET(SetFVF(D3DFVF_XYZRHW|D3DFVF_DIFFUSE|D3DFVF_TEX1));
    SET(SetTextureStageState(0,D3DTSS_COLOROP,D3DTOP_MODULATE));SET(SetTextureStageState(0,D3DTSS_COLORARG1,D3DTA_TEXTURE));SET(SetTextureStageState(0,D3DTSS_COLORARG2,D3DTA_DIFFUSE));
    SET(SetTextureStageState(0,D3DTSS_ALPHAOP,D3DTOP_MODULATE));SET(SetTextureStageState(0,D3DTSS_ALPHAARG1,D3DTA_TEXTURE));SET(SetTextureStageState(0,D3DTSS_ALPHAARG2,D3DTA_DIFFUSE));SET(SetTextureStageState(0,D3DTSS_TEXCOORDINDEX,0));SET(SetTextureStageState(0,D3DTSS_TEXTURETRANSFORMFLAGS,D3DTTFF_DISABLE));SET(SetTextureStageState(1,D3DTSS_COLOROP,D3DTOP_DISABLE));SET(SetTextureStageState(1,D3DTSS_ALPHAOP,D3DTOP_DISABLE));
    SET(SetSamplerState(0,D3DSAMP_ADDRESSU,D3DTADDRESS_CLAMP));SET(SetSamplerState(0,D3DSAMP_ADDRESSV,D3DTADDRESS_CLAMP));SET(SetSamplerState(0,D3DSAMP_MINFILTER,D3DTEXF_LINEAR));SET(SetSamplerState(0,D3DSAMP_MAGFILTER,D3DTEXF_LINEAR));SET(SetSamplerState(0,D3DSAMP_MIPFILTER,D3DTEXF_NONE));SET(SetSamplerState(0,D3DSAMP_SRGBTEXTURE,FALSE));
    SET(SetRenderState(D3DRS_SRGBWRITEENABLE,FALSE));SET(SetRenderState(D3DRS_ALPHABLENDENABLE,TRUE));SET(SetRenderState(D3DRS_SRCBLEND,D3DBLEND_SRCALPHA));SET(SetRenderState(D3DRS_BLENDOP,D3DBLENDOP_ADD));SET(SetRenderState(D3DRS_SEPARATEALPHABLENDENABLE,FALSE));SET(SetRenderState(D3DRS_ALPHATESTENABLE,FALSE));SET(SetRenderState(D3DRS_CULLMODE,D3DCULL_NONE));SET(SetRenderState(D3DRS_FILLMODE,D3DFILL_SOLID));SET(SetRenderState(D3DRS_FOGENABLE,FALSE));SET(SetRenderState(D3DRS_LIGHTING,FALSE));SET(SetRenderState(D3DRS_STENCILENABLE,FALSE));SET(SetRenderState(D3DRS_SCISSORTESTENABLE,FALSE));SET(SetRenderState(D3DRS_COLORWRITEENABLE,0xf));SET(SetRenderState(D3DRS_ZENABLE,D3DZB_TRUE));SET(SetRenderState(D3DRS_ZWRITEENABLE,FALSE));SET(SetRenderState(D3DRS_ZFUNC,D3DCMP_LESSEQUAL));SET(SetRenderState(D3DRS_DEPTHBIAS,0));SET(SetRenderState(D3DRS_SLOPESCALEDEPTHBIAS,0));
#undef SET
    return ok;
}
bool Project(Vec p,const Mat44& m,const D3DVIEWPORT9& vp,Vertex& out,DWORD col,float u,float v){
    float c[4]={};for(int j=0;j<4;++j)c[j]=p.x*m.m[0][j]+p.y*m.m[1][j]+p.z*m.m[2][j]+m.m[3][j];
    if(!std::isfinite(c[3])||c[3]<.02f)return false;float x=c[0]/c[3],y=c[1]/c[3],z=c[2]/c[3];
    if(!std::isfinite(x)||!std::isfinite(y)||!std::isfinite(z)||z<0||z>1||std::fabs(x)>8||std::fabs(y)>8)return false;
    out={(1+x)*vp.Width*.5f-.5f,(1-y)*vp.Height*.5f-.5f,vp.MinZ+z*(vp.MaxZ-vp.MinZ),1/c[3],col,u,v};return true;
}
// Four world-space corners. Depth is projected separately for every corner.
bool Quad(IDirect3DDevice9* d,const Mat44& m,const D3DVIEWPORT9& vp,Vec a,Vec b,Vec c,Vec e,DWORD color,float uMax=1.0f){
    Vertex v[4];if(!Project(a,m,vp,v[0],color,0,0)||!Project(b,m,vp,v[1],color,uMax,0)||!Project(c,m,vp,v[2],color,0,1)||!Project(e,m,vp,v[3],color,uMax,1))return false;
    return SUCCEEDED(d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP,2,v,sizeof(Vertex)));
}
DWORD Tint(float alpha){return (DWORD(Clamp(alpha,0,1)*255+.5f)<<24)|0x00ffffff;}
}

static void ReloadExhaustSettings(){
    static unsigned seen=~0u; auto gen=PlusConfig::Generation(); if(seen==gen)return; seen=gen;
    turboEnabled=PlusConfig::GetBool("TurboSound","EnableTurboSound",true);
    turboDown=PlusConfig::GetBool("TurboSound","OnDownshift",false);
    turboVolume=Clamp(PlusConfig::GetFloat("TurboSound","SoundVolume",.80f),0,1);
    cfg.enabled=PlusConfig::GetBool("ExhaustVFX","EnableExhaustVFX",false)&&PlusConfig::GetBool("Backfire","EnableBackfire",true);
    cfg.up=PlusConfig::GetBool("Backfire","OnUpshift",true);cfg.down=PlusConfig::GetBool("Backfire","OnDownshift",false);cfg.release=PlusConfig::GetBool("Backfire","OnThrottleRelease",false);
    cfg.rpm=Setting("MinRPMRatio",.75f,0,1.5f);cfg.throttle=Setting("MinThrottle",.65f,0,1);cfg.duration=Setting("FlameDuration",.20f,.02f,1);cfg.size=Setting("FlameSize",.25f,.03f,2);cfg.intensity=Setting("FlameIntensity",1,0,1);cfg.cooldown=Setting("Cooldown",.18f,.05f,2);
    cfg.sound=PlusConfig::GetBool("Backfire","EnableSound",true);
    cfg.soundVolume=Setting("SoundVolume",.80f,0,1);
    cfg.flash=PlusConfig::GetBool("Backfire","EnableFlash",true);
    cfg.flashDuration=Setting("FlashDuration",.10f,.02f,1);
    cfg.flashSize=Setting("FlashSize",.15f,.03f,2);
    cfg.flashIntensity=Setting("FlashIntensity",.80f,0,1);
}
void ExhaustVFX::Install(){
    ReloadExhaustSettings();
    // Open resources even if backfire is disabled, for independent turbo audio.
    if(!cfg.enabled&&!turboEnabled)return;
    char path[MAX_PATH]={};DWORD len=GetModuleFileNameA(nullptr,path,MAX_PATH);if(!len||len>=MAX_PATH){cfg.enabled=false;return;}
    std::string root(path,len);auto slash=root.find_last_of("\\/");if(slash==std::string::npos){cfg.enabled=false;return;}root=root.substr(0,slash+1)+"mc2plus.dat";
    if(!ResourceManager::Open(root)){cfg.enabled=false;PlusDebug::Log(PlusDebug::Exhaust,PlusDebug::Error,"Cannot open mc2plus.dat (missing or invalid archive); disabled");return;}
    datReady=true;
    viperPivotsReady=ReadPivot("pivots/vp_viper_flame0.mtx",viperPivots[0])&&ReadPivot("pivots/vp_viper_flame1.mtx",viperPivots[1]);
    PlusDebug::Log(PlusDebug::Exhaust,PlusDebug::Info,"All-vehicle backfire initialized; native outlets; Viper DAT pivots=%d; up=%d down=%d release=%d",int(viperPivotsReady),int(cfg.up),int(cfg.down),int(cfg.release));
}
bool ExhaustVFX::Enabled(){return datReady&&(cfg.enabled||turboEnabled);}
void ExhaustVFX::Render(int mode){
    if(mode!=1||!datReady)return;
    ReloadExhaustSettings();
    UpdateTurbo();
    if(!cfg.enabled){popAudio.Stop();ResetSample();frameReady=false;return;}
    if(!cfg.sound)popAudio.Stop();
    PlusDebug::Scope scope(PlusDebug::ExhaustRender);
    popAudio.SyncVolume();
    Player p;if(!Sample(p)){popAudio.Stop();ResetSample();frameReady=false;return;}

    auto* dev=gfxState::lpD3DDevice.get();D3DVIEWPORT9 vp={};if(!dev||!MainTarget(dev,vp)){Status("No compatible full-size depth target");return;}
    unsigned frame=Timer::s_LastFrameTick.get();if(frameReady&&frame==previousFrame)return;frameReady=true;previousFrame=frame;
    ULONGLONG now=GetTickCount64();
    if(!sampleReady||previousEntity!=p.entity||previousSim!=p.sim||previousModel!=p.modelPtr||previousCar!=p.car||!previousTick||now-previousTick>250){ResetSample();sampleReady=true;previousEntity=p.entity;previousSim=p.sim;previousModel=p.modelPtr;previousCar=p.car;previousGear=p.gear;previousRPM=p.rpm;previousThrottle=p.throttle;previousTick=now;PlusDebug::Log(PlusDebug::Exhaust,PlusDebug::Info,"Player sample ready: car=%d outlets=%u gear=%d rpmRatio=%.2f throttle=%.2f",p.car,p.pivotCount,p.gear,p.rpm,p.throttle);return;}
    float dt=float(now-previousTick)*.001f;previousTick=now;flameAge+=dt;lockout=Clamp(lockout-dt,0,2);
    bool shift=(p.gear!=previousGear&&p.gear>=2&&previousGear>=2);
    bool trigger=(shift&&((cfg.up&&p.gear>previousGear)||(cfg.down&&p.gear<previousGear))&&previousRPM>=cfg.rpm&&previousThrottle>=cfg.throttle)||(cfg.release&&p.gear>=2&&previousRPM>=cfg.rpm&&previousThrottle>=cfg.throttle&&p.throttle<.15f);
    if(shift)PlusDebug::Log(PlusDebug::Exhaust,PlusDebug::Verbose,"Gear %d -> %d previousRPM=%.3f previousThrottle=%.3f trigger=%d",previousGear,p.gear,previousRPM,previousThrottle,int(trigger));
    if(trigger&&lockout<=0){Emit();PlusDebug::Log(PlusDebug::Exhaust,PlusDebug::Info,"Backfire emitted gear=%d -> %d rpmRatio=%.3f throttle=%.3f",previousGear,p.gear,previousRPM,previousThrottle);}
    previousGear=p.gear;previousRPM=p.rpm;previousThrottle=p.throttle;
    bool flame=flameAge<cfg.duration, flash=cfg.flash&&flameAge<cfg.flashDuration, any=flame||flash;if(!any||!EnsureTextures(dev))return;
    Mat44 projection={};if(!Read(0x858480,projection))return;for(auto& row:projection.m)for(float x:row)if(!std::isfinite(x))return;
    Guard guard(dev);if(!guard.ready||!Setup(dev)){Status("Cannot configure depth-tested render state");return;}
    unsigned drawn=0;
    const float t=Clamp(flameAge/cfg.duration,0,1);
    const unsigned frameIndex=static_cast<unsigned>(Clamp(t*FlameFrameCount,0,float(FlameFrameCount-1)));
    if(flame&&SUCCEEDED(dev->SetTexture(0,flameFrames[frameIndex]))&&SUCCEEDED(dev->SetRenderState(D3DRS_DESTBLEND,D3DBLEND_ONE))){
        // Source frames already contain growth and decay. Black contributes zero in additive blending.
        const float radius=cfg.size*.5f;
        const Matrix44 camera=gfxState::GetCameraMatrix();
        const Vec x=Scale(Unit({camera.m00,camera.m01,camera.m02}),radius);
        const Vec y=Scale(Unit({camera.m10,camera.m11,camera.m12}),radius*.8f);
        for(unsigned outlet=0;outlet<p.pivotCount;++outlet){
                const auto& pivot=p.pivots[outlet];
            const Vec dir=Unit(Rotate(p.model,Scale(pivot.row[2],-1)));
            const Vec pos=Add(Transform(p.model,pivot.row[3]),Scale(dir,.025f));
            if(Quad(dev,projection,vp,Add(Add(pos,Scale(x,-1)),y),Add(Add(pos,x),y),Add(Add(pos,Scale(x,-1)),Scale(y,-1)),Add(Add(pos,x),Scale(y,-1)),Tint(cfg.intensity),80.0f/128.0f))++drawn;
        }
    }
    // Independent short additive flash at the same exhaust outlets.
    if(flash&&flashReady){
        const float ft=Clamp(flameAge/cfg.flashDuration,0,1);
        const unsigned fi=static_cast<unsigned>(Clamp(ft*FlashFrameCount,0,float(FlashFrameCount-1)));
        if(SUCCEEDED(dev->SetTexture(0,flashFrames[fi]))&&SUCCEEDED(dev->SetRenderState(D3DRS_DESTBLEND,D3DBLEND_ONE))){
            const float radius=cfg.flashSize*.5f;
            const Matrix44 camera=gfxState::GetCameraMatrix();
            const Vec x=Scale(Unit({camera.m00,camera.m01,camera.m02}),radius);
            const Vec y=Scale(Unit({camera.m10,camera.m11,camera.m12}),radius);
            for(unsigned outlet=0;outlet<p.pivotCount;++outlet){
                const auto& pivot=p.pivots[outlet];
                const Vec dir=Unit(Rotate(p.model,Scale(pivot.row[2],-1)));
                const Vec pos=Add(Transform(p.model,pivot.row[3]),Scale(dir,.025f));
                if(Quad(dev,projection,vp,Add(Add(pos,Scale(x,-1)),y),Add(Add(pos,x),y),Add(Add(pos,Scale(x,-1)),Scale(y,-1)),Add(Add(pos,x),Scale(y,-1)),Tint(cfg.flashIntensity)))++drawn;
            }
        }
    }
    if(!drawn)Status("Backfire active but no projected quad submitted");
}
