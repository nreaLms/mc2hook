#include "MotionBlur.h"
#include "BoostVignette.h"
#include "PlusConfig.h"
#include "PlusDebug.h"
#include <mc2hook/mc2hook.h>
#include <age/gfx/rstate.h>
#include <age/data/timemgr.h>
#include <windows.h>
#include <d3d9.h>
#include <d3dcompiler.h>
#include <cmath>
#include <cstdint>
#include <cwchar>
#include <cstring>

static_assert(sizeof(void*) == 4, "MotionBlur requires Win32");
namespace {
    constexpr uintptr_t HudCall=0x4996C3, NativeHud=0x5EE9F0;
    struct Settings {
        float minSpeed=100, maxSpeed=250, intensity=.060f, smoothing=5, curve=1.6f;
        bool speedEnabled=false, boostEnabled=false;
        float boostIntensity=.12f, fadeIn=.15f, fadeOut=.40f, kickIntensity=.04f, kickDuration=.30f;
        float width=.16f, height=.20f, bottom=.52f, falloff=.40f;
        int samples=16, debug=0;
    } cfg;
    bool installed=false, attempted=false, busy=false, shaderFailed=false;
    ULONGLONG lastTick=0, lastLog=0, lastError=0, lastDraw=0;
    float amount=0, boostWeight=0, kickAge=1;
    uintptr_t previousCar=0, previousNitro=0;
    unsigned short previousCharges=0;
    bool previousNitroActive=false, previousSSTActive=false;
    bool sstPatched=false, sstPatchFailed=false;
    constexpr uintptr_t sstA=0x4D479A, sstB=0x4D49CF;
    const unsigned char expectedA[]={0xD8,0x64,0x24,0x14,0xD9,0x1C,0x82};
    const unsigned char expectedB[]={0xD8,0xE1,0xD9,0x1C,0x82,0xDD,0xD8};
    const unsigned char patchA[]={0xD8,0xE0,0x90,0x90}, patchB[]={0xD8,0xE0};
    using PresentFn=HRESULT(WINAPI*)(IDirect3DDevice9*,const RECT*,const RECT*,HWND,const RGNDATA*);
    using ResetFn=HRESULT(WINAPI*)(IDirect3DDevice9*,D3DPRESENT_PARAMETERS*);
    PresentFn originalPresent=nullptr;
    ResetFn originalReset=nullptr;
    void** hookedTable=nullptr;
    IDirect3DDevice9* resourceDevice=nullptr; // non-owning, resources released before Reset
    IDirect3DTexture9* source=nullptr;
    IDirect3DSurface9* sourceSurface=nullptr;
    IDirect3DPixelShader9* shader=nullptr;
    UINT rtWidth=0,rtHeight=0;
    D3DFORMAT rtFormat=D3DFMT_UNKNOWN;
    template<class T> void Release(T*& p) { if(p) { p->Release(); p=nullptr; } }
    float Clamp(float x,float lo,float hi) { return x<lo?lo:x>hi?hi:x; }
    float F(const char* section,const char* key,float def,float lo,float hi) {
        return Clamp(PlusConfig::GetFloat(section,key,def),lo,hi);
    }
    void Error(const char* where,HRESULT hr) {
        auto now=GetTickCount64();
        if(!lastError || now-lastError>=1500) {
            lastError=now;
            PlusDebug::Log(PlusDebug::Blur,PlusDebug::Warning,"%s: 0x%08X",where,(unsigned)hr);
        }
    }
    template<class T> bool Read(uintptr_t address,T& v) {
        SIZE_T n=0;
        return address && ReadProcessMemory(GetCurrentProcess(),reinterpret_cast<const void*>(address),&v,sizeof(v),&n) && n==sizeof(v);
    }
    // Same verified Win32 pointer chain as OrbitCamera; no writes to the car.
    bool ReadSpeed(float& speed, uintptr_t& car) {
        uintptr_t state=0,manager=0,player=0,entity=0,sim=0,collider=0,ics=0;
        int mode=0,count=0; unsigned char pause=0,localPause=0,network=0;
        float v[3]={};
        if(!Read(0x6C3421,network)||network||!Read(0x6C3890,state)||!state||
           !Read(state+4,mode)||mode!=2||!Read(state+8,localPause)||localPause||!Read(state+9,pause)||pause||
           !Read(0x69585C,manager)||!manager||!Read(manager+0x28,count)||count<1||count>8||
           !Read(manager+8,player)||!player||!Read(player+0x10,entity)||!entity||
           !Read(entity+0x48,sim)||!sim||!Read(sim+0x6C,collider)||!collider||
           !Read(collider+0x10,ics)||!ics||!Read(ics+0x7C,v)) return false;
        for(float x:v) if(!std::isfinite(x)) return false;
        car=sim;
        speed=3.6f*std::sqrt(v[0]*v[0]+v[1]*v[1]+v[2]*v[2]);
        return std::isfinite(speed) && speed<=2000.f;
    }
    // Only replace the two native SST blur subtractions, as in the older module.
    bool SetNativeSSTSuppressed(bool enable) {
        if(enable==sstPatched) return true;
        if(enable&&sstPatchFailed) return false;
        unsigned char a[sizeof(expectedA)]={}, b[sizeof(expectedB)]={};
        if(!Read(sstA,a)||!Read(sstB,b)||
           (enable?(std::memcmp(a,expectedA,sizeof(a))||std::memcmp(b,expectedB,sizeof(b))):
             (std::memcmp(a,patchA,sizeof(patchA))||std::memcmp(b,patchB,sizeof(patchB))))) {
            if(enable) sstPatchFailed=true;
            PlusDebug::Log(PlusDebug::Blur,PlusDebug::Warning,"Native SST blur signature mismatch; patch skipped"); return false;
        }
        DWORD protection=0; auto* page=reinterpret_cast<void*>(0x4D4000);
        if(!VirtualProtect(page,0x1000,PAGE_EXECUTE_READWRITE,&protection)) {
            if(enable) sstPatchFailed=true; Error("Native SST patch protection",HRESULT_FROM_WIN32(GetLastError())); return false;
        }
        std::memcpy(reinterpret_cast<void*>(sstA),enable?patchA:expectedA,sizeof(patchA));
        std::memcpy(reinterpret_cast<void*>(sstB),enable?patchB:expectedB,sizeof(patchB));
        FlushInstructionCache(GetCurrentProcess(),page,0x1000);
        DWORD ignored=0; VirtualProtect(page,0x1000,protection,&ignored);
        sstPatched=enable;
        PlusDebug::Log(PlusDebug::Blur,PlusDebug::Info,"Native SST blur suppressed=%d",int(enable));
        return true;
    }
    void ResetBoost() {
        boostWeight=0; kickAge=cfg.kickDuration; previousCar=previousNitro=0;
        previousCharges=0; previousNitroActive=previousSSTActive=false;
    }
    void ResetEnvelope() { amount=0; lastTick=0; ResetBoost(); SetNativeSSTSuppressed(false); }
    float UpdateBoost(uintptr_t car,float dt,float speedAmount) {
        if(!cfg.boostEnabled) return speedAmount;
        if(car!=previousCar) { ResetBoost(); previousCar=car; }
        // SDK mcCarSim: m_Nitro +0x1D0, m_SSTurbo +0x1D4.
        uintptr_t nitro=0,sst=0; unsigned char n=0,t=0; unsigned short charges=0;
        if(!Read(car+0x1D0,nitro)||!Read(car+0x1D4,sst)||
           (nitro&&(!Read(nitro+0x40,n)||!Read(nitro+0x0E,charges)))||
           (sst&&!Read(sst+0x70,t))) { ResetBoost(); SetNativeSSTSuppressed(false); return speedAmount; }
        bool nitroActive=nitro&&n, sstActive=sst&&t&&!sstPatchFailed;
        bool consumed=nitro&&nitro==previousNitro&&charges<previousCharges;
        bool kick=consumed||(nitroActive&&(!previousNitroActive||nitro!=previousNitro))||(sstActive&&!previousSSTActive);
        if(kick) { kickAge=0; PlusDebug::Log(PlusDebug::Blur,PlusDebug::Info,"Boost kick: nitro=%d sst=%d consumed=%d charges=%u",int(nitroActive),int(sstActive),int(consumed),unsigned(charges)); }
        previousNitro=nitro; previousCharges=charges; previousNitroActive=nitroActive; previousSSTActive=sstActive;
        bool active=nitroActive||sstActive;
        boostWeight=Clamp(boostWeight+(active?dt/cfg.fadeIn:-dt/cfg.fadeOut),0,1);
        float w=boostWeight*boostWeight*(3-2*boostWeight);
        float k=std::sin(3.14159265f*Clamp(kickAge/cfg.kickDuration,0,1));
        kickAge=Clamp(kickAge+dt,0,cfg.kickDuration);
        float sustained=speedAmount+( (cfg.boostIntensity>speedAmount?cfg.boostIntensity:speedAmount)-speedAmount)*w;
        return Clamp(sustained+cfg.kickIntensity*k*k,0,.20f);
    }
    void ReleaseSource() { Release(sourceSurface); Release(source); rtWidth=rtHeight=0;rtFormat=D3DFMT_UNKNOWN; }
    void ReleaseResources() { ReleaseSource(); Release(shader); resourceDevice=nullptr; shaderFailed=false; }
    // Single fullscreen pass. U-shaped mask is an open rounded rectangle,
    // measured in screen-height units; no temporal history or HUD cutouts.
    const char shaderText[]=R"HLSL(
        sampler2D scene : register(s0);
        float4 maskParams : register(c0); // half width, height, bottom, feather
        float4 blurParams : register(c1); // amount, aspect, samples, debug
        float4 main(float2 uv : TEXCOORD0) : COLOR0 {
            float halfW=maskParams.x*blurParams.y;
            float radius=min(maskParams.y,halfW);
            float2 q=float2(abs(uv.x-0.5)*blurParams.y-(halfW-radius),uv.y-maskParams.z);
            float distance=length(max(q,0.0))+min(max(q.x,q.y),0.0)-radius;
            float mask=smoothstep(0.0,maskParams.w,distance);
            float4 original=tex2D(scene,uv);
            if(blurParams.w>0.5) return float4(lerp(original.rgb,float3(1,0,0),mask*0.65),original.a);
            if(mask<=0.0) return original;
            float3 sum=original.rgb;
            [loop] for(int i=0;i<32;++i) {
                if(i>=int(blurParams.z)) break;
                float t=(float(i)+0.5)/blurParams.z;
                float2 p=0.5+(uv-0.5)*(1.0-blurParams.x*t);
                sum+=tex2Dlod(scene,float4(p,0,0)).rgb;
            }
            return float4(lerp(original.rgb,sum/(blurParams.z+1.0),mask),original.a);
        }
    )HLSL";
    bool EnsureShader(IDirect3DDevice9* dev) {
        if(shader) return true;
        if(shaderFailed) return false;
        shaderFailed=true;
        D3DCAPS9 caps={};
        if(FAILED(dev->GetDeviceCaps(&caps)) || caps.PixelShaderVersion<D3DPS_VERSION(3,0)) {
            PlusDebug::Log(PlusDebug::Blur,PlusDebug::Error,"Pixel shader 3.0 unavailable; effect skipped"); return false;
        }
        // Dynamically load the OS compiler; no additional linker library or bundled DLL.
        wchar_t path[MAX_PATH]={}; UINT n=GetSystemDirectoryW(path,MAX_PATH);
        if(!n || n>=MAX_PATH || wcscat_s(path,L"\\d3dcompiler_47.dll")) { Error("Resolve shader compiler path",E_FAIL); return false; }
        HMODULE compiler=LoadLibraryW(path);
        if(!compiler) { Error("Load d3dcompiler_47.dll",HRESULT_FROM_WIN32(GetLastError())); return false; }
        using CompileFn=decltype(&D3DCompile);
        auto compile=reinterpret_cast<CompileFn>(GetProcAddress(compiler,"D3DCompile"));
        ID3DBlob* code=nullptr; ID3DBlob* errors=nullptr;
        HRESULT hr=compile?compile(shaderText,sizeof(shaderText)-1,"MC2PlusMotionBlur",nullptr,nullptr,"main","ps_3_0",D3DCOMPILE_OPTIMIZATION_LEVEL3,0,&code,&errors):E_FAIL;
        if(FAILED(hr) && errors) PlusDebug::Log(PlusDebug::Blur,PlusDebug::Error,"Shader compile: %s",static_cast<const char*>(errors->GetBufferPointer()));
        if(SUCCEEDED(hr)&&code) hr=dev->CreatePixelShader(static_cast<const DWORD*>(code->GetBufferPointer()),&shader);
        Release(errors); Release(code); FreeLibrary(compiler);
        if(FAILED(hr)||!shader) { Error("Create radial shader",hr); return false; }
        shaderFailed=false;
        PlusDebug::Log(PlusDebug::Blur,PlusDebug::Info,"Radial ps_3_0 shader ready");
        return true;
    }
    bool EnsureSource(IDirect3DDevice9* dev,const D3DSURFACE_DESC& d) {
        if(source && rtWidth==d.Width && rtHeight==d.Height && rtFormat==d.Format) return true;
        ReleaseSource();
        HRESULT hr=dev->CreateTexture(d.Width,d.Height,1,D3DUSAGE_RENDERTARGET,d.Format,D3DPOOL_DEFAULT,&source,nullptr);
        if(SUCCEEDED(hr)) hr=source->GetSurfaceLevel(0,&sourceSurface);
        if(FAILED(hr)) { Error("Allocate source",hr); ReleaseSource(); return false; }
        rtWidth=d.Width;rtHeight=d.Height;rtFormat=d.Format;
        return true;
    }
    HRESULT WINAPI Present(IDirect3DDevice9* dev,const RECT* a,const RECT* b,HWND wnd,const RGNDATA* dirty) {
        attempted=false; return originalPresent(dev,a,b,wnd,dirty);
    }
    HRESULT WINAPI Reset(IDirect3DDevice9* dev,D3DPRESENT_PARAMETERS* p) {
        if(dev==resourceDevice) { ReleaseResources(); ResetEnvelope(); }
        BoostVignette::Reset();
        attempted=false; return originalReset(dev,p);
    }
    bool EnsureDeviceHooks(IDirect3DDevice9* dev) {
        void** table=*reinterpret_cast<void***>(dev);
        if(!table) return false;
        if(hookedTable) return hookedTable==table && table[16]==reinterpret_cast<void*>(&Reset) && table[17]==reinterpret_cast<void*>(&Present);
        DWORD protect=0;
        if(!VirtualProtect(table+16,2*sizeof(void*),PAGE_EXECUTE_READWRITE,&protect)) { Error("Protect D3D9 vtable",HRESULT_FROM_WIN32(GetLastError())); return false; }
        originalReset=reinterpret_cast<ResetFn>(table[16]); originalPresent=reinterpret_cast<PresentFn>(table[17]);
        if(!originalReset || !originalPresent) { DWORD ignored; VirtualProtect(table+16,2*sizeof(void*),protect,&ignored); return false; }
        table[16]=reinterpret_cast<void*>(&Reset); table[17]=reinterpret_cast<void*>(&Present);
        hookedTable=table; DWORD ignored; VirtualProtect(table+16,2*sizeof(void*),protect,&ignored);
        PlusDebug::Log(PlusDebug::Blur,PlusDebug::Info,"D3D9 Reset/Present hooks installed on render thread");
        return true;
    }
    struct Vertex { float x,y,z,rhw,u,v; };
    struct BusyGuard { BusyGuard(){busy=true;} ~BusyGuard(){busy=false;} };
    void Render(IDirect3DDevice9* dev) {
        PlusDebug::Scope stage(PlusDebug::BlurRender);
        BusyGuard guard;
        struct SSTGuard { bool drawn=false; ~SSTGuard(){ if(!drawn) SetNativeSSTSuppressed(false); } } sstGuard;
        float speed=0; uintptr_t car=0;
        if(datTimeManager::SpeedrunMode || !ReadSpeed(speed,car)) { ResetEnvelope(); return; }
        auto now=GetTickCount64();
        float dt=lastTick?Clamp(float(now-lastTick)*.001f,0,.05f):1.f/60.f; lastTick=now;
        float target=(cfg.speedEnabled?cfg.intensity:0.f)*std::pow(Clamp((speed-cfg.minSpeed)/(cfg.maxSpeed-cfg.minSpeed),0,1),cfg.curve);
        amount+=(target-amount)*(1-std::exp(-cfg.smoothing*dt));
        float finalAmount=UpdateBoost(car,dt,amount);
        if(!lastLog||now-lastLog>=1000) { lastLog=now; PlusDebug::Log(PlusDebug::Blur,PlusDebug::Verbose,"speed=%.1f target=%.4f amount=%.4f final=%.4f boost=%.3f debug=%d",speed,target,amount,finalAmount,boostWeight,cfg.debug); }
        if(!cfg.debug && finalAmount<.0005f) return;
        if(resourceDevice!=dev) { ReleaseResources(); resourceDevice=dev; }
        IDirect3DSurface9* rt=nullptr; IDirect3DSurface9* bb=nullptr;
        D3DSURFACE_DESC desc={}, bd={}; D3DVIEWPORT9 vp={}; RECT scissor={};
        HRESULT hr=dev->GetRenderTarget(0,&rt);
        if(FAILED(hr)||!rt) { Error("GetRenderTarget",hr);return; }
        hr=dev->GetBackBuffer(0,0,D3DBACKBUFFER_TYPE_MONO,&bb);
        bool full=SUCCEEDED(hr)&&bb&&SUCCEEDED(rt->GetDesc(&desc))&&SUCCEEDED(bb->GetDesc(&bd))&&desc.Width==bd.Width&&desc.Height==bd.Height;
        Release(bb);
        if(!full||!desc.Width||!desc.Height||FAILED(dev->GetViewport(&vp))||FAILED(dev->GetScissorRect(&scissor))||vp.X||vp.Y||vp.Width!=desc.Width||vp.Height!=desc.Height) { Release(rt); Error("Non-fullscreen PreHUD target",E_FAIL);return; }
        if(desc.Format!=D3DFMT_A8R8G8B8&&desc.Format!=D3DFMT_X8R8G8B8) { Release(rt);Error("Unsupported target format",E_FAIL);return; }
        D3DCAPS9 caps={}; bool safe=SUCCEEDED(dev->GetDeviceCaps(&caps));
        for(UINT i=1;safe&&i<caps.NumSimultaneousRTs;++i) { IDirect3DSurface9* extra=nullptr; auto r=dev->GetRenderTarget(i,&extra); if(extra) { safe=false; Release(extra); } else if(FAILED(r)&&r!=D3DERR_NOTFOUND) safe=false; }
        if(!safe||!EnsureShader(dev)||!EnsureSource(dev,desc)) { Release(rt);return; }
        IDirect3DStateBlock9* state=nullptr;
        hr=dev->CreateStateBlock(D3DSBT_ALL,&state);
        if(SUCCEEDED(hr)&&state) hr=state->Capture();
        if(FAILED(hr)||!state) { Release(state);Release(rt);Error("Capture state",hr);return; }
        // StretchRect outside the scene. Resume before drawing and leave the engine scene active.
        hr=dev->EndScene();
        if(FAILED(hr)) { Error("PreHUD EndScene",hr);Release(state);Release(rt);return; }
        const HRESULT copy=dev->StretchRect(rt,nullptr,sourceSurface,nullptr,D3DTEXF_NONE);
        const HRESULT resume=dev->BeginScene();
        bool ready=SUCCEEDED(copy)&&SUCCEEDED(resume);
        if(FAILED(copy)) Error("PreHUD StretchRect",copy);
        if(FAILED(resume)) Error("PreHUD BeginScene",resume);
#define MB_SET(call) do { if(ready) { HRESULT r=dev->call; if(FAILED(r)) { Error(#call,r); ready=false; } } } while(0)
        MB_SET(SetVertexShader(nullptr)); MB_SET(SetPixelShader(shader));
        MB_SET(SetFVF(D3DFVF_XYZRHW|D3DFVF_TEX1));
        MB_SET(SetRenderState(D3DRS_ZENABLE,FALSE)); MB_SET(SetRenderState(D3DRS_ZWRITEENABLE,FALSE));
        MB_SET(SetRenderState(D3DRS_ALPHABLENDENABLE,FALSE)); MB_SET(SetRenderState(D3DRS_ALPHATESTENABLE,FALSE));
        MB_SET(SetRenderState(D3DRS_STENCILENABLE,FALSE)); MB_SET(SetRenderState(D3DRS_SCISSORTESTENABLE,FALSE));
        MB_SET(SetRenderState(D3DRS_CULLMODE,D3DCULL_NONE)); MB_SET(SetRenderState(D3DRS_FILLMODE,D3DFILL_SOLID));
        MB_SET(SetRenderState(D3DRS_FOGENABLE,FALSE)); MB_SET(SetRenderState(D3DRS_LIGHTING,FALSE));
        MB_SET(SetRenderState(D3DRS_CLIPPLANEENABLE,0)); MB_SET(SetRenderState(D3DRS_COLORWRITEENABLE,15));
        MB_SET(SetRenderState(D3DRS_MULTISAMPLEMASK,0xffffffffu)); MB_SET(SetRenderState(D3DRS_SRGBWRITEENABLE,FALSE));
        MB_SET(SetTexture(0,source)); MB_SET(SetTextureStageState(0,D3DTSS_TEXCOORDINDEX,0));
        MB_SET(SetTextureStageState(0,D3DTSS_TEXTURETRANSFORMFLAGS,D3DTTFF_DISABLE));
        MB_SET(SetSamplerState(0,D3DSAMP_ADDRESSU,D3DTADDRESS_CLAMP)); MB_SET(SetSamplerState(0,D3DSAMP_ADDRESSV,D3DTADDRESS_CLAMP));
        MB_SET(SetSamplerState(0,D3DSAMP_MINFILTER,D3DTEXF_LINEAR)); MB_SET(SetSamplerState(0,D3DSAMP_MAGFILTER,D3DTEXF_LINEAR));
        MB_SET(SetSamplerState(0,D3DSAMP_MIPFILTER,D3DTEXF_NONE)); MB_SET(SetSamplerState(0,D3DSAMP_SRGBTEXTURE,FALSE));
        float constants[8]={cfg.width,cfg.height,cfg.bottom,cfg.falloff,finalAmount,float(desc.Width)/float(desc.Height),float(cfg.samples),float(cfg.debug)};
        MB_SET(SetPixelShaderConstantF(0,constants,2));
        const float w=float(desc.Width)-.5f,h=float(desc.Height)-.5f;
        const Vertex vertices[]={{-.5f,-.5f,0,1,0,0},{w,-.5f,0,1,1,0},{-.5f,h,0,1,0,1},{w,h,0,1,1,1}};
        MB_SET(DrawPrimitiveUP(D3DPT_TRIANGLESTRIP,2,vertices,sizeof(Vertex)));
        sstGuard.drawn=ready;
        if(ready&&cfg.boostEnabled&&!cfg.debug) SetNativeSSTSuppressed(true);
        if(ready&&(!lastDraw||now-lastDraw>=2000)) { lastDraw=now; PlusDebug::Log(PlusDebug::Blur,PlusDebug::Verbose,"PreHUD draw OK: %ux%u amount=%.4f samples=%d debug=%d",desc.Width,desc.Height,finalAmount,cfg.samples,cfg.debug); }
#undef MB_SET
        hr=state->Apply(); if(FAILED(hr)) Error("Restore state",hr);
        hr=dev->SetViewport(&vp); if(FAILED(hr)) Error("Restore viewport",hr);
        hr=dev->SetScissorRect(&scissor); if(FAILED(hr)) Error("Restore scissor",hr);
        Release(state);Release(rt);
    }
    void ReloadBlurSettings() {
        static unsigned seen=~0u; auto gen=PlusConfig::Generation(); if(seen==gen)return; seen=gen;
        const bool oldBoost=cfg.boostEnabled; const float oldDuration=cfg.kickDuration;
    cfg.speedEnabled=PlusConfig::GetBool("SpeedBlur","EnableSpeedBlur",false);
    cfg.boostEnabled=PlusConfig::GetBool("BoostBlur","EnableBoostBlur",false);
    cfg.minSpeed=F("SpeedBlur","MinSpeed",100,0,400);
    cfg.maxSpeed=F("SpeedBlur","MaxSpeed",250,cfg.minSpeed+1,600);
    cfg.intensity=F("SpeedBlur","Intensity",.060f,0,.20f);
    cfg.smoothing=F("SpeedBlur","Smoothing",5,.1f,20);
    cfg.curve=F("SpeedBlur","SpeedCurve",1.6f,.25f,4);
    cfg.boostIntensity=F("BoostBlur","Intensity",.12f,0,.20f);
    cfg.fadeIn=F("BoostBlur","FadeIn",.15f,.01f,3);
    cfg.fadeOut=F("BoostBlur","FadeOut",.40f,.01f,3);
    cfg.kickIntensity=F("BoostBlur","KickIntensity",.04f,0,.20f);
    cfg.kickDuration=F("BoostBlur","KickDuration",.30f,.01f,3);
    cfg.samples=int(F("BlurSettings","Samples",16,2,32));
    cfg.width=F("BlurSettings","MaskWidth",.16f,.08f,.40f);
    cfg.height=F("BlurSettings","MaskHeight",.20f,.06f,.34f);
    cfg.bottom=F("BlurSettings","MaskBottomBias",.52f,.35f,.92f);
    cfg.falloff=F("BlurSettings","MaskFalloff",.40f,.02f,1.5f);
    cfg.debug=int(F("BlurSettings","DebugMode",0,0,1));
        if(oldBoost!=cfg.boostEnabled) ResetBoost();
        else if(kickAge>=oldDuration) kickAge=cfg.kickDuration;
        if(!cfg.speedEnabled&&!cfg.boostEnabled) ResetEnvelope();
        if(!cfg.boostEnabled) SetNativeSSTSuppressed(false);
    }
    void __cdecl HudSetup() {
        ReloadBlurSettings();
        if(!busy&&!attempted) {
            auto* dev=gfxState::lpD3DDevice.get();
            if(dev&&EnsureDeviceHooks(dev)) { attempted=true; if(cfg.speedEnabled||cfg.boostEnabled) Render(dev); BoostVignette::Render(dev); }
            else SetNativeSSTSuppressed(false);
        }
        reinterpret_cast<void(__cdecl*)()>(NativeHud)();
    }
}
void MotionBlur::Install() {
    if(installed) return;
    ReloadBlurSettings();
    ResetBoost();
    BoostVignette::Install();
    if(!cfg.speedEnabled&&!cfg.boostEnabled&&!BoostVignette::Enabled()) return;
    if(reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr))!=0x400000) return;
    unsigned char opcode=0; int32_t rel=0;
    if(!Read(HudCall,opcode)||opcode!=0xE8||!Read(HudCall+1,rel)||HudCall+5+rel!=NativeHud) {
        PlusDebug::Log(PlusDebug::Blur,PlusDebug::Error,"PreHUD signature mismatch; blur disabled (no Present fallback)"); return;
    }
    InstallCallback("MotionBlur::HudSetup","Speed and boost blur before HUD",&HudSetup,{cb::call(HudCall)});
    installed=true;
    PlusDebug::Log(PlusDebug::Blur,PlusDebug::Info,"PreHUD hook installed at 0x%08X; speed %.1f-%.1f samples=%d",(unsigned)HudCall,cfg.minSpeed,cfg.maxSpeed,cfg.samples);
}
