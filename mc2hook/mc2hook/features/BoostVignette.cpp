#include "BoostVignette.h"
#include "PlusConfig.h"
#include "PlusDebug.h"
#include <mc2hook/mc2hook.h>
#include <windows.h>
#include <cmath>
#include <cstdint>

namespace {
    bool enabled=false, running=false, previousNitroActive=false, previousSSTActive=false;
    float intensity=.45f, attack=.75f, hold=0.f, release=2.25f, inner=.55f, softness=.45f;
    float age=0, current=0, start=0;
    uintptr_t previousCar=0, previousNitro=0;
    unsigned short previousCharges=0;
    ULONGLONG lastTick=0,lastError=0;
    float Clamp(float x,float lo,float hi) { return x<lo?lo:x>hi?hi:x; }
    float F(const char* key,float def,float lo,float hi) { float x=PlusConfig::GetFloat("BoostVignette",key,def); return std::isfinite(x)?Clamp(x,lo,hi):def; }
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
    void Error(HRESULT hr) {
        auto now=GetTickCount64();
        if(!lastError||now-lastError>=1500) { lastError=now; PlusDebug::Log(PlusDebug::Vignette,PlusDebug::Warning,"Vignette draw/state error: 0x%08X",unsigned(hr)); }
    }
    struct Vertex { float x,y,z,rhw; DWORD color; };
}
void BoostVignette::Reset() {
    previousCar=previousNitro=0; previousCharges=0;
    previousNitroActive=previousSSTActive=false;
    age=current=start=0; running=false; lastTick=0;
}
bool BoostVignette::Enabled() { return enabled; }
void BoostVignette::Install() {
    static unsigned seen=~0u; auto gen=PlusConfig::Generation(); if(seen==gen)return; seen=gen;
    const bool wasEnabled=enabled;
    enabled=PlusConfig::GetBool("BoostVignette","EnableBoostVignette",false)&&!HookConfig::GetBool("General","SpeedrunMode",false)&&!HookConfig::GetBool("Graphics","MirrorMode",false);
    if(!enabled) { if(wasEnabled) Reset(); return; }
    intensity=F("Intensity",.45f,0,1); attack=F("AttackTime",.75f,.03f,5); hold=F("HoldTime",0,0,10); release=F("ReleaseTime",2.25f,.03f,10);
    inner=F("InnerRadius",.55f,0,1.3f); softness=F("Falloff",.45f,.05f,1.4f);
    if(!wasEnabled) Reset(); PlusDebug::Log(PlusDebug::Vignette,PlusDebug::Info,"Vignette enabled: intensity %.3f attack %.3f hold %.3f release %.3f",intensity,attack,hold,release);
}
void BoostVignette::Render(IDirect3DDevice9* dev) {
    Install();
    if(!enabled||!dev) return;
    PlusDebug::Scope stage(PlusDebug::VignetteRender);
    uintptr_t car=0,nitro=0; unsigned short charges=0; bool n=false,s=false;
    if(!ReadBoost(car,nitro,charges,n,s)) { Reset(); return; }
    auto now=GetTickCount64();
    if(car!=previousCar||(lastTick&&now-lastTick>500)) { Reset(); previousCar=car; }
    float dt=lastTick?Clamp(float(now-lastTick)*.001f,0,.05f):1.f/60.f; lastTick=now;
    bool consumed=nitro&&nitro==previousNitro&&charges<previousCharges;
    bool trigger=consumed||(n&&(!previousNitroActive||nitro!=previousNitro))||(s&&!previousSSTActive);
    if(running) {
        age=Clamp(age+dt,0,attack+hold+release);
        if(age<attack) { float r=1-age/attack; current=start+(1-start)*(1-r*r*r); }
        else if(age<attack+hold) current=1;
        else { float u=Clamp((age-attack-hold)/release,0,1); current=1-std::pow(u,1.5f); if(u>=1) {current=0; running=false;} }
    }
    if(trigger) { start=current; age=0; running=true; PlusDebug::Log(PlusDebug::Vignette,PlusDebug::Info,"Impulse: nitro=%d sst=%d consumed=%d charges=%u",int(n),int(s),int(consumed),unsigned(charges)); }
    previousNitro=nitro; previousCharges=charges; previousNitroActive=n; previousSSTActive=s;
    float opacity=intensity*current; if(opacity<.001f) return;
    D3DVIEWPORT9 vp={}; IDirect3DSurface9* rt=nullptr; IDirect3DSurface9* bb=nullptr; D3DSURFACE_DESC d={},b={};
    bool full=SUCCEEDED(dev->GetViewport(&vp))&&SUCCEEDED(dev->GetRenderTarget(0,&rt))&&rt&&SUCCEEDED(rt->GetDesc(&d))&&SUCCEEDED(dev->GetBackBuffer(0,0,D3DBACKBUFFER_TYPE_MONO,&bb))&&bb&&SUCCEEDED(bb->GetDesc(&b))&&vp.X==0&&vp.Y==0&&vp.Width==d.Width&&vp.Height==d.Height&&d.Width==b.Width&&d.Height==b.Height&&d.Width&&d.Height;
    if(rt) rt->Release(); if(bb) bb->Release(); if(!full) return;
    D3DCAPS9 caps={}; if(FAILED(dev->GetDeviceCaps(&caps))) return;
    for(UINT i=1;i<caps.NumSimultaneousRTs;++i) { IDirect3DSurface9* extra=nullptr; HRESULT r=dev->GetRenderTarget(i,&extra); if(extra) {extra->Release();return;} if(FAILED(r)&&r!=D3DERR_NOTFOUND) return; }
    IDirect3DStateBlock9* state=nullptr; HRESULT hr=dev->CreateStateBlock(D3DSBT_ALL,&state);
    if(SUCCEEDED(hr)&&state) hr=state->Capture();
    if(FAILED(hr)||!state) {if(state) state->Release(); Error(FAILED(hr)?hr:E_FAIL);return;}
    RECT scissor={}; if(FAILED(dev->GetScissorRect(&scissor))) {state->Release();return;}
    // Black alpha-blended elliptical gradient, no scene copy or persistent GPU resources.
    constexpr int N=32; Vertex vertices[N*N*6]; unsigned count=0;
    auto vertex=[&](int x,int y) { float u=float(x)/N,v=float(y)/N; float px=2*u-1,py=2*v-1; float r=std::sqrt(px*px+py*py); float t=Clamp((r-inner)/softness,0,1); float a=opacity*t*t*(3-2*t); return Vertex{u*vp.Width-.5f,v*vp.Height-.5f,0,1,DWORD(Clamp(a,0,1)*255+.5f)<<24}; };
    for(int y=0;y<N;++y) for(int x=0;x<N;++x) { auto a=vertex(x,y),b=vertex(x+1,y),c=vertex(x,y+1),d=vertex(x+1,y+1); vertices[count++]=a; vertices[count++]=b; vertices[count++]=c; vertices[count++]=c; vertices[count++]=b; vertices[count++]=d; }
    bool ok=true;
#define V_SET(call) do { if(ok) { HRESULT r=dev->call; if(FAILED(r)) {Error(r);ok=false;} } } while(0)
    V_SET(SetVertexShader(nullptr)); V_SET(SetPixelShader(nullptr)); V_SET(SetFVF(D3DFVF_XYZRHW|D3DFVF_DIFFUSE));
    V_SET(SetTexture(0,nullptr)); V_SET(SetTextureStageState(0,D3DTSS_COLOROP,D3DTOP_SELECTARG1)); V_SET(SetTextureStageState(0,D3DTSS_COLORARG1,D3DTA_DIFFUSE));
    V_SET(SetTextureStageState(0,D3DTSS_ALPHAOP,D3DTOP_SELECTARG1)); V_SET(SetTextureStageState(0,D3DTSS_ALPHAARG1,D3DTA_DIFFUSE)); V_SET(SetTextureStageState(1,D3DTSS_COLOROP,D3DTOP_DISABLE)); V_SET(SetTextureStageState(1,D3DTSS_ALPHAOP,D3DTOP_DISABLE));
    V_SET(SetRenderState(D3DRS_ZENABLE,FALSE)); V_SET(SetRenderState(D3DRS_ZWRITEENABLE,FALSE)); V_SET(SetRenderState(D3DRS_ALPHATESTENABLE,FALSE)); V_SET(SetRenderState(D3DRS_ALPHABLENDENABLE,TRUE)); V_SET(SetRenderState(D3DRS_SRCBLEND,D3DBLEND_SRCALPHA)); V_SET(SetRenderState(D3DRS_DESTBLEND,D3DBLEND_INVSRCALPHA)); V_SET(SetRenderState(D3DRS_BLENDOP,D3DBLENDOP_ADD)); V_SET(SetRenderState(D3DRS_SEPARATEALPHABLENDENABLE,FALSE));
    V_SET(SetRenderState(D3DRS_STENCILENABLE,FALSE)); V_SET(SetRenderState(D3DRS_SCISSORTESTENABLE,FALSE)); V_SET(SetRenderState(D3DRS_CULLMODE,D3DCULL_NONE)); V_SET(SetRenderState(D3DRS_FILLMODE,D3DFILL_SOLID)); V_SET(SetRenderState(D3DRS_FOGENABLE,FALSE)); V_SET(SetRenderState(D3DRS_LIGHTING,FALSE)); V_SET(SetRenderState(D3DRS_CLIPPLANEENABLE,0)); V_SET(SetRenderState(D3DRS_COLORWRITEENABLE,7)); V_SET(SetRenderState(D3DRS_MULTISAMPLEMASK,0xffffffffu)); V_SET(SetRenderState(D3DRS_SRGBWRITEENABLE,FALSE));
    V_SET(DrawPrimitiveUP(D3DPT_TRIANGLELIST,count/3,vertices,sizeof(Vertex)));
#undef V_SET
    hr=state->Apply(); if(FAILED(hr)) Error(hr); state->Release();
    hr=dev->SetViewport(&vp); if(FAILED(hr)) Error(hr); hr=dev->SetScissorRect(&scissor); if(FAILED(hr)) Error(hr);
}
