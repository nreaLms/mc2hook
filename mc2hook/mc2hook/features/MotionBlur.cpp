#include "MotionBlur.h"
#include "CarShadowFix.h"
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
        bool boostEnabled=false;
        float boostIntensity=.12f, fadeIn=.15f, fadeOut=.40f, kickIntensity=.04f, kickDuration=.30f;
        float depthEdgeThreshold=.20f;
        int debug=0;
        bool depthDebug=false;
        float depthPower=.25f;
        bool velocityDebug=false;
        float velocityScale=16.f;
        bool cameraEnabled=false, protectVehicle=true, depthView=false;
        float cameraIntensity=1.f, shutterAngle=180.f, maxBlurPixels=32.f;
        int cameraSamples=16;
    } cfg;
    bool installed=false, attempted=false, busy=false, shaderFailed=false;
    ULONGLONG lastTick=0, lastLog=0, lastError=0, lastDraw=0;
    float boostWeight=0, kickAge=1;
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
    using ClearFn=HRESULT(WINAPI*)(IDirect3DDevice9*,DWORD,const D3DRECT*,DWORD,D3DCOLOR,float,DWORD);
    ClearFn originalClear=nullptr;
    using SetDepthFn=HRESULT(WINAPI*)(IDirect3DDevice9*,IDirect3DSurface9*);
    SetDepthFn originalSetDepth=nullptr;
    unsigned depthClears=0, fullClears=0, capturedClears=0, redirectedBinds=0;
    unsigned targetMatches=0, viewportMatches=0, targetSwitches=0;
    unsigned long long clearSignatures[32]={};
    unsigned clearSignatureCount=0;
    ULONGLONG lastDepthDiagnostic=0;
    IDirect3DDevice9* depthDevice=nullptr;
    IDirect3DTexture9* depthTexture=nullptr;
    IDirect3DSurface9* depthSurface=nullptr;
    IDirect3DSurface9* nativeDepth=nullptr;
    IDirect3DSurface9* captureTarget=nullptr;
    bool depthCleared=false, depthFailed=false;
    // Vehicle geometry mask: replay opaque player draw calls into an independent target.
    using CullFn=void(__thiscall*)(void*,int);
    using DrawFn=HRESULT(WINAPI*)(IDirect3DDevice9*,D3DPRIMITIVETYPE,UINT,UINT);
    using DrawIndexedFn=HRESULT(WINAPI*)(IDirect3DDevice9*,D3DPRIMITIVETYPE,INT,UINT,UINT,UINT,UINT);
    CullFn originalCarCull=nullptr;
    DrawFn originalDraw=nullptr;
    DrawIndexedFn originalDrawIndexed=nullptr;
    thread_local bool playerCull=false;
    bool maskFailed=false;
    DWORD maskThread=0;
    IDirect3DDevice9* maskDevice=nullptr;
    IDirect3DTexture9* vehicleMaskTexture=nullptr;
    IDirect3DSurface9* vehicleMaskSurface=nullptr;
    IDirect3DSurface9* maskSceneTarget=nullptr;
    IDirect3DPixelShader9* vehicleMaskShader=nullptr;
    UINT maskWidth=0,maskHeight=0;
    unsigned maskFrame=~0u,maskEpoch=~0u,maskDraws=0,maskPasses=0;
    unsigned playerCullCalls=0,maskReplayCalls=0,maskReplayFailures=0;
    unsigned maskSeen=0,maskSkipDepth=0,maskSkipState=0,maskSkipTarget=0,maskSkipAlloc=0;
    ULONGLONG lastMaskLog=0, lastMaskWarning=0;
    struct MVMatrix { float m[4][4]; };
    MVMatrix previousVP={};
    bool historyValid=false;
    uintptr_t historyCar=0;
    unsigned frameSerial=0, historyFrame=0;
    ULONGLONG historyTime=0, lastVelocityLog=0;
    UINT historyWidth=0, historyHeight=0;
    float historyMinZ=0, historyMaxZ=1;
    MVMatrix MultiplyMV(const MVMatrix& a,const MVMatrix& b) {
        MVMatrix r={};
        for(int i=0;i<4;++i) for(int j=0;j<4;++j) for(int k=0;k<4;++k) r.m[i][j]+=a.m[i][k]*b.m[k][j];
        return r;
    }
    bool FiniteMV(const MVMatrix& a) {
        for(int i=0;i<4;++i) for(int j=0;j<4;++j) if(!std::isfinite(a.m[i][j])) return false;
        return true;
    }
    bool InvertMV(const MVMatrix& a,MVMatrix& out) {
        double t[4][8]={};
        for(int i=0;i<4;++i) { for(int j=0;j<4;++j) t[i][j]=a.m[i][j]; t[i][i+4]=1; }
        for(int i=0;i<4;++i) {
            int p=i; for(int j=i+1;j<4;++j) if(std::fabs(t[j][i])>std::fabs(t[p][i])) p=j;
            if(std::fabs(t[p][i])<1e-10) return false;
            for(int j=0;j<8;++j) { double v=t[i][j]; t[i][j]=t[p][j]; t[p][j]=v; }
            double d=t[i][i]; for(int j=0;j<8;++j) t[i][j]/=d;
            for(int k=0;k<4;++k) if(k!=i) { double f=t[k][i]; for(int j=0;j<8;++j) t[k][j]-=f*t[i][j]; }
        }
        for(int i=0;i<4;++i) for(int j=0;j<4;++j) out.m[i][j]=float(t[i][j+4]);
        return FiniteMV(out);
    }
    constexpr D3DFORMAT Intz=static_cast<D3DFORMAT>(MAKEFOURCC('I','N','T','Z'));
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
    void ReleaseVehicleMask() {
        Release(vehicleMaskSurface); Release(vehicleMaskTexture); Release(maskSceneTarget); Release(vehicleMaskShader);
        maskDevice=nullptr; maskWidth=maskHeight=0; maskFrame=maskEpoch=~0u; maskDraws=0; maskPasses=0; maskFailed=false;
    }
    void ReleaseDepth() {
        ReleaseVehicleMask();
        Release(depthSurface); Release(depthTexture); Release(nativeDepth); Release(captureTarget);
        depthDevice=nullptr; depthCleared=false; depthFailed=false; historyValid=false;
        depthClears=fullClears=capturedClears=redirectedBinds=0;
        targetMatches=viewportMatches=clearSignatureCount=targetSwitches=0;
    }
    bool MainTarget(IDirect3DDevice9* dev, D3DSURFACE_DESC& desc) {
        IDirect3DSurface9* rt=nullptr; IDirect3DSurface9* bb=nullptr;
        D3DSURFACE_DESC bd={};
        bool ok=SUCCEEDED(dev->GetRenderTarget(0,&rt))&&rt&&
            SUCCEEDED(dev->GetBackBuffer(0,0,D3DBACKBUFFER_TYPE_MONO,&bb))&&bb&&
            SUCCEEDED(rt->GetDesc(&desc))&&SUCCEEDED(bb->GetDesc(&bd))&&
            desc.Width==bd.Width&&desc.Height==bd.Height&&desc.Format==bd.Format&&
            desc.MultiSampleType==bd.MultiSampleType;
        Release(rt); Release(bb); return ok;
    }
    void TraceDepthClear(IDirect3DDevice9* dev,DWORD count,const D3DRECT* rects,DWORD flags,float z) {
        // Log distinct clear layouts only, never every frame.
        if(!cfg.depthView || clearSignatureCount>=32) return;
        IDirect3DSurface9 *rt=nullptr,*bb=nullptr,*ds=nullptr;
        D3DSURFACE_DESC r={},b={},d={}; D3DVIEWPORT9 vp={};
        HRESULT rh=dev->GetRenderTarget(0,&rt), bh=dev->GetBackBuffer(0,0,D3DBACKBUFFER_TYPE_MONO,&bb);
        HRESULT dh=dev->GetDepthStencilSurface(&ds), vh=dev->GetViewport(&vp);
        if(rt) rh=rt->GetDesc(&r); if(bb) bh=bb->GetDesc(&b); if(ds) dh=ds->GetDesc(&d);
        D3DRECT rect={}; if(count&&rects) rect=rects[0];
        DWORD values[]={flags,count,r.Width,r.Height,(DWORD)r.Format,(DWORD)r.MultiSampleType,b.Width,b.Height,(DWORD)b.Format,
            d.Width,d.Height,(DWORD)d.Format,(DWORD)d.MultiSampleType,vp.X,vp.Y,vp.Width,vp.Height,
            (DWORD)rect.x1,(DWORD)rect.y1,(DWORD)rect.x2,(DWORD)rect.y2,(DWORD)(rt&&rt==bb),(DWORD)rh,(DWORD)bh,(DWORD)dh,(DWORD)vh};
        unsigned long long sig=14695981039346656037ull;
        for(DWORD v:values) { sig^=v; sig*=1099511628211ull; }
        bool seen=false; for(unsigned i=0;i<clearSignatureCount;++i) if(clearSignatures[i]==sig) seen=true;
        if(!seen) {
            clearSignatures[clearSignatureCount++]=sig;
            PlusDebug::Log(PlusDebug::Blur,PlusDebug::Info,
                "DepthClear: flags=0x%X count=%u z=%.3f rt=%ux%u fmt=%u msaa=%u bb=%ux%u fmt=%u same=%d ds=%ux%u fmt=%u msaa=%u vp=%u,%u %ux%u rect=%ld,%ld,%ld,%ld hr=%08X/%08X/%08X/%08X",
                (unsigned)flags,(unsigned)count,z,r.Width,r.Height,(unsigned)r.Format,(unsigned)r.MultiSampleType,b.Width,b.Height,(unsigned)b.Format,rt&&rt==bb,d.Width,d.Height,(unsigned)d.Format,(unsigned)d.MultiSampleType,vp.X,vp.Y,vp.Width,vp.Height,rect.x1,rect.y1,rect.x2,rect.y2,(unsigned)rh,(unsigned)bh,(unsigned)dh,(unsigned)vh);
        }
        Release(rt); Release(bb); Release(ds);
    }
    bool CreateDepth(IDirect3DDevice9* dev, IDirect3DSurface9* current, const D3DSURFACE_DESC& rt) {
        D3DSURFACE_DESC d={}; D3DDEVICE_CREATION_PARAMETERS cp={}; D3DDISPLAYMODE mode={};
        IDirect3D9* api=nullptr;
        bool supported=SUCCEEDED(current->GetDesc(&d))&&d.Width==rt.Width&&d.Height==rt.Height&&
            d.MultiSampleType==D3DMULTISAMPLE_NONE&&rt.MultiSampleType==D3DMULTISAMPLE_NONE&&
            (d.Format==D3DFMT_D24S8||d.Format==D3DFMT_D24X8)&&
            SUCCEEDED(dev->GetCreationParameters(&cp))&&SUCCEEDED(dev->GetDirect3D(&api))&&api&&
            SUCCEEDED(api->GetAdapterDisplayMode(cp.AdapterOrdinal,&mode))&&
            SUCCEEDED(api->CheckDeviceFormat(cp.AdapterOrdinal,cp.DeviceType,mode.Format,D3DUSAGE_DEPTHSTENCIL,D3DRTYPE_TEXTURE,Intz))&&
            SUCCEEDED(api->CheckDepthStencilMatch(cp.AdapterOrdinal,cp.DeviceType,mode.Format,rt.Format,Intz));
        Release(api);
        HRESULT hr=supported?dev->CreateTexture(d.Width,d.Height,1,D3DUSAGE_DEPTHSTENCIL,Intz,D3DPOOL_DEFAULT,&depthTexture,nullptr):D3DERR_NOTAVAILABLE;
        if(SUCCEEDED(hr)) hr=depthTexture->GetSurfaceLevel(0,&depthSurface);
        if(FAILED(hr)||!depthSurface) {
            ReleaseDepth(); depthFailed=true; Error("DepthCapture INTZ unavailable",hr); return false;
        }
        current->AddRef(); nativeDepth=current; depthDevice=dev;
        dev->GetRenderTarget(0,&captureTarget);
        PlusDebug::Log(PlusDebug::Blur,PlusDebug::Info,"DepthCapture: INTZ allocated %ux%u",d.Width,d.Height);
        return true;
    }
    bool FullDepthClear(DWORD count,const D3DRECT* rects,const D3DSURFACE_DESC& rt,const D3DVIEWPORT9& vp) {
        if(vp.X||vp.Y||vp.Width!=rt.Width||vp.Height!=rt.Height) return false;
        return count==0 || (count==1 && rects && rects[0].x1==0 && rects[0].y1==0 &&
            rects[0].x2==static_cast<LONG>(rt.Width) && rects[0].y2==static_cast<LONG>(rt.Height));
    }
    bool IsCaptureTarget(IDirect3DDevice9* dev) {
        IDirect3DSurface9* rt=nullptr;
        bool same=SUCCEEDED(dev->GetRenderTarget(0,&rt))&&rt&&rt==captureTarget;
        Release(rt); return same;
    }
    HRESULT WINAPI SetDepth(IDirect3DDevice9* dev,IDirect3DSurface9* surface) {
        // Only redirect an already identified native surface, after a successful full clear.
        if(!busy && cfg.depthDebug && !depthFailed && depthCleared && dev==depthDevice &&
           surface && surface==nativeDepth && depthSurface && IsCaptureTarget(dev)) {
            HRESULT hr=originalSetDepth(dev,depthSurface);
            if(SUCCEEDED(hr)) { ++redirectedBinds; return hr; }
            depthCleared=false; Error("DepthCapture redirect",hr);
        }
        return originalSetDepth(dev,surface);
    }
    HRESULT WINAPI Clear(IDirect3DDevice9* dev,DWORD count,const D3DRECT* rects,DWORD flags,D3DCOLOR color,float z,DWORD stencil) {
        if(!cfg.depthDebug&&!depthTexture) return originalClear(dev,count,rects,flags,color,z,stencil);
        bool full=false, main=false;
        if(flags&D3DCLEAR_ZBUFFER) {
            ++depthClears;
            TraceDepthClear(dev,count,rects,flags,z);
            D3DSURFACE_DESC rt={}; D3DVIEWPORT9 vp={}; IDirect3DSurface9* current=nullptr;
            main=MainTarget(dev,rt);
            if(main) ++targetMatches;
            const bool validViewport=main&&SUCCEEDED(dev->GetViewport(&vp));
            if(validViewport&&!vp.X&&!vp.Y&&vp.Width==rt.Width&&vp.Height==rt.Height) ++viewportMatches;
            full=validViewport&&FullDepthClear(count,rects,rt,vp);
            if(full) ++fullClears;
            if(full && SUCCEEDED(dev->GetDepthStencilSurface(&current))&&current) {
                if(cfg.depthDebug&&!depthFailed&&!depthTexture) CreateDepth(dev,current,rt);
                // The engine may alternate full-size color targets while sharing depth.
                // Adopt a new target only at a full clear, with the known compatible depth.
                if(cfg.depthDebug&&!depthFailed&&depthDevice==dev&&depthSurface&&
                   (current==nativeDepth||current==depthSurface)) {
                    D3DSURFACE_DESC dd={};
                    if(SUCCEEDED(depthSurface->GetDesc(&dd))&&dd.Width==rt.Width&&
                       dd.Height==rt.Height&&dd.MultiSampleType==rt.MultiSampleType) {
                        IDirect3DSurface9* next=nullptr;
                        if(SUCCEEDED(dev->GetRenderTarget(0,&next))&&next) {
                            if(next!=captureTarget) {
                                Release(captureTarget); captureTarget=next; next=nullptr;
                                depthCleared=false; ++targetSwitches;
                            }
                        }
                        Release(next);
                    }
                }
                if(depthDevice==dev&&nativeDepth&&depthSurface&&
                   (IsCaptureTarget(dev)||((!cfg.depthDebug||depthFailed)&&current==depthSurface))) {
                    if(cfg.depthDebug&&!depthFailed&&current==nativeDepth) {
                        HRESULT hr=originalSetDepth?originalSetDepth(dev,depthSurface):dev->SetDepthStencilSurface(depthSurface);
                        if(FAILED(hr)) { depthFailed=true; Error("DepthCapture bind",hr); }
                    } else if((!cfg.depthDebug||depthFailed)&&current==depthSurface) {
                        HRESULT hr=originalSetDepth?originalSetDepth(dev,nativeDepth):dev->SetDepthStencilSurface(nativeDepth);
                        if(FAILED(hr)) Error("DepthCapture restore native",hr);
                    }
                }
            }
            Release(current);
        }
        if((flags&D3DCLEAR_ZBUFFER)&&depthDevice==dev&&depthSurface&&!IsCaptureTarget(dev)) {
            IDirect3DSurface9* other=nullptr;
            if(SUCCEEDED(dev->GetDepthStencilSurface(&other))&&other==depthSurface) depthCleared=false;
            Release(other);
        }
        HRESULT hr=originalClear(dev,count,rects,flags,color,z,stencil);
        if(main && depthDevice==dev&&depthSurface&&IsCaptureTarget(dev)) {
            IDirect3DSurface9* current=nullptr;
            bool onCapture=SUCCEEDED(dev->GetDepthStencilSurface(&current))&&current==depthSurface;
            if(SUCCEEDED(hr)&&full&&onCapture) { depthCleared=true; ++capturedClears; }
            else if(!onCapture || FAILED(hr)) depthCleared=false;
            if(FAILED(hr)&&onCapture&&SUCCEEDED(originalSetDepth?originalSetDepth(dev,nativeDepth):dev->SetDepthStencilSurface(nativeDepth))) {
                depthFailed=true; depthCleared=false; Error("DepthCapture clear failed; native restored",hr);
                hr=originalClear(dev,count,rects,flags,color,z,stencil);
            }
            Release(current);
        }
        return hr;
    }
    bool WantGeometryMask() { return CarShadowFix::WantsDepth() || cfg.debug || (cfg.protectVehicle && (cfg.cameraEnabled || cfg.boostEnabled)); }
    bool GetPlayerModel(uintptr_t& model) {
        uintptr_t state=0,manager=0,player=0,entity=0; int mode=0,count=0;
        unsigned char pause=0,localPause=0,network=0;
        return Read(0x6C3421,network)&&!network&&Read(0x6C3890,state)&&state&&
            Read(state+4,mode)&&mode==2&&Read(state+8,localPause)&&!localPause&&Read(state+9,pause)&&!pause&&
            Read(0x69585C,manager)&&manager&&Read(manager+0x28,count)&&count>=1&&count<=8&&
            Read(manager+8,player)&&player&&Read(player+0x10,entity)&&entity&&Read(entity+0x4C,model)&&model;
    }
    // Candidate early composition point: after the player main geometry pass.
    // Use actual D3D view/projection, not the native scratch WVP at 0x858480.
    void RenderEarlyShadow() {
        if(busy||!CarShadowFix::WantsDepth()||cfg.depthView||cfg.velocityDebug||cfg.debug||
           depthFailed||!depthCleared||!depthTexture||!depthSurface||!vehicleMaskTexture||maskFailed||
           maskFrame!=frameSerial||maskEpoch!=capturedClears||!maskDraws||datTimeManager::SpeedrunMode) return;
        auto* dev=depthDevice;
        if(!dev||maskDevice!=dev||!IsCaptureTarget(dev)) return;
        IDirect3DSurface9* rt=nullptr; IDirect3DSurface9* ds=nullptr;
        const bool valid=SUCCEEDED(dev->GetRenderTarget(0,&rt))&&rt&&rt==maskSceneTarget&&
            SUCCEEDED(dev->GetDepthStencilSurface(&ds))&&ds==depthSurface;
        Release(rt); Release(ds);
        if(!valid) return;
        D3DMATRIX view={},projection={}; MVMatrix v={},p={},inv={};
        if(FAILED(dev->GetTransform(D3DTS_VIEW,&view))||FAILED(dev->GetTransform(D3DTS_PROJECTION,&projection))) return;
        memcpy(&v,&view,sizeof(v)); memcpy(&p,&projection,sizeof(p));
        const MVMatrix vp=MultiplyMV(v,p);
        if(!FiniteMV(vp)||!InvertMV(vp,inv)) return;
        // Avoid drawing into the vehicle mask or redirecting depth while composing.
        busy=true;
        CarShadowFix::Render(dev,depthTexture,depthSurface,vehicleMaskTexture,frameSerial,capturedClears,&inv.m[0][0]);
        busy=false;
    }
    void __fastcall PlayerCarCull(void* self,void*,int pass) {
        if(maskThread!=GetCurrentThreadId() || !WantGeometryMask()) { originalCarCull(self,pass); return; }
        static unsigned cachedFrame=~0u;
        static uintptr_t cachedModel=0;
        if(cachedFrame!=frameSerial) { cachedFrame=frameSerial; cachedModel=0; GetPlayerModel(cachedModel); }
        const bool old=playerCull;
        playerCull=cachedModel&&reinterpret_cast<uintptr_t>(self)==cachedModel+0xC;
        if(playerCull) { ++playerCullCalls; maskPasses|=static_cast<unsigned>(pass); }
        const bool early=playerCull&&pass==0x20;
        originalCarCull(self,pass);
        playerCull=old;
        if(early) RenderEarlyShadow();
    }
    void InstallVehicleCull() {
        // rmcCarModel's secondary vtable at model+0xC; slot 1 is a thiscall with one stack argument.
        constexpr uintptr_t slot=0x6443E0, target=0x4CAC00;
        const unsigned char expected[]={0x81,0xEC,0x0C,0x04,0x00,0x00,0x53,0x55};
        unsigned char actual[sizeof(expected)]={}; uintptr_t entry=0;
        if(!Read(slot,entry)||entry!=target||!Read(target,actual)||memcmp(actual,expected,sizeof(expected))) {
            PlusDebug::Log(PlusDebug::Blur,PlusDebug::Warning,"VehicleMask: incompatible model cull signature; protected blur unavailable"); return;
        }
        DWORD protect=0;
        auto* address=reinterpret_cast<uintptr_t*>(slot);
        if(!VirtualProtect(address,sizeof(*address),PAGE_READWRITE,&protect)) { Error("VehicleMask cull protect",HRESULT_FROM_WIN32(GetLastError())); return; }
        originalCarCull=reinterpret_cast<CullFn>(entry);
        *address=reinterpret_cast<uintptr_t>(&PlayerCarCull);
        DWORD ignored=0; VirtualProtect(address,sizeof(*address),protect,&ignored);
        PlusDebug::Log(PlusDebug::Blur,PlusDebug::Info,"VehicleMask: native player model cull hook installed at %08X",(unsigned)slot);
    }
    bool EnsureVehicleMask(IDirect3DDevice9* dev,const D3DSURFACE_DESC& d) {
        if(maskFailed) return false;
        if(maskDevice && (maskDevice!=dev||maskWidth!=d.Width||maskHeight!=d.Height)) ReleaseVehicleMask();
        if(vehicleMaskSurface&&vehicleMaskShader) return true;
        maskDevice=dev; maskWidth=d.Width; maskHeight=d.Height;
        HRESULT hr=dev->CreateTexture(d.Width,d.Height,1,D3DUSAGE_RENDERTARGET,D3DFMT_A8R8G8B8,D3DPOOL_DEFAULT,&vehicleMaskTexture,nullptr);
        if(SUCCEEDED(hr)) hr=vehicleMaskTexture->GetSurfaceLevel(0,&vehicleMaskSurface);
        if(SUCCEEDED(hr)) {
            wchar_t path[MAX_PATH]={}; UINT n=GetSystemDirectoryW(path,MAX_PATH);
            HMODULE compiler=(n&&n<MAX_PATH&&!wcscat_s(path,L"\\d3dcompiler_47.dll"))?LoadLibraryW(path):nullptr;
            const char white[]="float4 main():COLOR0{return float4(1,1,1,1);}";
            using CompileFn=decltype(&D3DCompile);
            auto compile=compiler?reinterpret_cast<CompileFn>(GetProcAddress(compiler,"D3DCompile")):nullptr;
            ID3DBlob* code=nullptr; ID3DBlob* errors=nullptr;
            hr=compile?compile(white,sizeof(white)-1,"MC2PlusVehicleMask",nullptr,nullptr,"main","ps_3_0",0,0,&code,&errors):E_FAIL;
            if(SUCCEEDED(hr)&&code) hr=dev->CreatePixelShader(static_cast<const DWORD*>(code->GetBufferPointer()),&vehicleMaskShader);
            Release(code); Release(errors); if(compiler) FreeLibrary(compiler);
        }
        if(FAILED(hr)||!vehicleMaskSurface||!vehicleMaskShader) { ReleaseVehicleMask(); maskFailed=true; Error("VehicleMask allocation",hr); return false; }
        PlusDebug::Log(PlusDebug::Blur,PlusDebug::Info,"VehicleMask: mask allocated %ux%u",d.Width,d.Height);
        return true;
    }
    template<class Replay> void ReplayVehicleDraw(IDirect3DDevice9* dev,Replay replay) {
        if(!playerCull||busy||maskFailed||maskThread!=GetCurrentThreadId()) return;
        ++maskSeen;
        if(!depthCleared||depthFailed||dev!=depthDevice||!originalClear) { ++maskSkipDepth; return; }
        if(!IsCaptureTarget(dev)) { ++maskSkipTarget; return; }
        DWORD z=0,write=0,blend=0,alphaTest=0,stencil=0,color=0,src=0,dst=0,op=0;
        const HRESULT rz=dev->GetRenderState(D3DRS_ZENABLE,&z);
        const HRESULT rw=dev->GetRenderState(D3DRS_ZWRITEENABLE,&write);
        const HRESULT rb=dev->GetRenderState(D3DRS_ALPHABLENDENABLE,&blend);
        const HRESULT ra=dev->GetRenderState(D3DRS_ALPHATESTENABLE,&alphaTest);
        const HRESULT rs=dev->GetRenderState(D3DRS_STENCILENABLE,&stencil);
        const HRESULT rc=dev->GetRenderState(D3DRS_COLORWRITEENABLE,&color);
        bool opaqueBlend=!blend;
        if(blend) opaqueBlend=SUCCEEDED(dev->GetRenderState(D3DRS_SRCBLEND,&src))&&
            SUCCEEDED(dev->GetRenderState(D3DRS_DESTBLEND,&dst))&&
            SUCCEEDED(dev->GetRenderState(D3DRS_BLENDOP,&op))&&
            op==D3DBLENDOP_ADD&&((src==D3DBLEND_ONE&&dst==D3DBLEND_ZERO)||
                (alphaTest&&write&&src==D3DBLEND_SRCALPHA&&dst==D3DBLEND_INVSRCALPHA));
        unsigned rejected=0;
        if(FAILED(rz)||FAILED(rw)||FAILED(rb)||FAILED(ra)||FAILED(rs)||FAILED(rc)) rejected|=1;
        if(z!=D3DZB_TRUE&&z!=D3DZB_USEW) rejected|=2;
        if(!write) rejected|=4;
        if(!opaqueBlend) rejected|=8;
        if(stencil) rejected|=16;
        if(!(color&7)) rejected|=32;
        if(rejected) { ++maskSkipState; return; }
        IDirect3DSurface9* rt=nullptr; IDirect3DSurface9* ds=nullptr;
        D3DSURFACE_DESC desc={}; D3DVIEWPORT9 vp={}; RECT scissor={}; D3DCAPS9 caps={};
        bool ok=SUCCEEDED(dev->GetRenderTarget(0,&rt))&&rt&&SUCCEEDED(rt->GetDesc(&desc))&&
            desc.MultiSampleType==D3DMULTISAMPLE_NONE&&SUCCEEDED(dev->GetDepthStencilSurface(&ds))&&ds==depthSurface&&
            SUCCEEDED(dev->GetViewport(&vp))&&vp.X==0&&vp.Y==0&&vp.Width==desc.Width&&vp.Height==desc.Height&&
            SUCCEEDED(dev->GetScissorRect(&scissor))&&SUCCEEDED(dev->GetDeviceCaps(&caps));
        for(UINT i=1;ok&&i<caps.NumSimultaneousRTs;++i) {
            IDirect3DSurface9* extra=nullptr; HRESULT r=dev->GetRenderTarget(i,&extra);
            if(extra||(FAILED(r)&&r!=D3DERR_NOTFOUND)) ok=false;
            Release(extra);
        }
        if(!ok) { ++maskSkipTarget; Release(ds); Release(rt); return; }
        if(!EnsureVehicleMask(dev,desc)) { ++maskSkipAlloc; Release(ds); Release(rt); return; }
        bool fresh=maskFrame!=frameSerial||maskEpoch!=capturedClears||maskSceneTarget!=rt;
        IDirect3DStateBlock9* state=nullptr;
        HRESULT hr=dev->CreateStateBlock(D3DSBT_ALL,&state);
        if(SUCCEEDED(hr)&&state) hr=state->Capture();
        if(FAILED(hr)||!state) { ++maskReplayFailures; Release(state); Release(ds); Release(rt); return; }
        ++maskReplayCalls;
        // Do not touch the live depth contents; replay only fragments passing the existing Z test.
        bool changed=false;
        hr=dev->SetRenderTarget(0,vehicleMaskSurface); changed=SUCCEEDED(hr);
#define VM_SET(call) do { if(SUCCEEDED(hr)) hr=dev->call; } while(0)
        // Confirm that the compatible scene depth remains bound after the target change.
        IDirect3DSurface9* replayDepth=nullptr;
        if(SUCCEEDED(hr)) {
            hr=dev->GetDepthStencilSurface(&replayDepth);
            if(SUCCEEDED(hr)&&replayDepth!=ds) hr=E_FAIL;
        }
        Release(replayDepth);
        VM_SET(SetViewport(&vp)); VM_SET(SetScissorRect(&scissor));
        if(SUCCEEDED(hr)&&fresh) hr=originalClear(dev,0,nullptr,D3DCLEAR_TARGET,0,1.0f,0);
        VM_SET(SetPixelShader(vehicleMaskShader));
        VM_SET(SetRenderState(D3DRS_ALPHATESTENABLE,FALSE));
        VM_SET(SetRenderState(D3DRS_ALPHABLENDENABLE,FALSE));
        VM_SET(SetRenderState(D3DRS_ZWRITEENABLE,FALSE));
        VM_SET(SetRenderState(D3DRS_ZFUNC,D3DCMP_EQUAL));
        VM_SET(SetRenderState(D3DRS_COLORWRITEENABLE,15));
        VM_SET(SetRenderState(D3DRS_SRGBWRITEENABLE,FALSE));
        if(SUCCEEDED(hr)) hr=replay();
#undef VM_SET
        HRESULT rtRestore=changed?dev->SetRenderTarget(0,rt):S_OK;
        // SetRenderTarget does not normally alter depth, but restore explicitly if it did.
        IDirect3DSurface9* restoredDepth=nullptr;
        HRESULT dsRestore=dev->GetDepthStencilSurface(&restoredDepth);
        if(FAILED(dsRestore)||restoredDepth!=ds) dsRestore=originalSetDepth?originalSetDepth(dev,ds):dev->SetDepthStencilSurface(ds);
        Release(restoredDepth);
        HRESULT restore=state->Apply();
        HRESULT vpRestore=dev->SetViewport(&vp), scissorRestore=dev->SetScissorRect(&scissor);
        if(SUCCEEDED(hr)&&SUCCEEDED(rtRestore)&&SUCCEEDED(dsRestore)&&SUCCEEDED(restore)&&SUCCEEDED(vpRestore)&&SUCCEEDED(scissorRestore)) {
            if(fresh) { Release(maskSceneTarget); rt->AddRef(); maskSceneTarget=rt; maskFrame=frameSerial; maskEpoch=capturedClears; maskDraws=0; }
            ++maskDraws;
        } else {
            ++maskReplayFailures; maskDraws=0; maskFailed=true;
            Error("VehicleMask replay/restore",FAILED(hr)?hr:FAILED(rtRestore)?rtRestore:FAILED(dsRestore)?dsRestore:FAILED(restore)?restore:FAILED(vpRestore)?vpRestore:scissorRestore);
        }
        Release(state); Release(ds); Release(rt);
    }
    HRESULT WINAPI VehicleDraw(IDirect3DDevice9* dev,D3DPRIMITIVETYPE type,UINT start,UINT count) {
        HRESULT hr=originalDraw(dev,type,start,count);
        if(SUCCEEDED(hr)&&playerCull&&count&&maskThread==GetCurrentThreadId()) ReplayVehicleDraw(dev,[&](){return originalDraw(dev,type,start,count);});
        return hr;
    }
    HRESULT WINAPI VehicleDrawIndexed(IDirect3DDevice9* dev,D3DPRIMITIVETYPE type,INT base,UINT min,UINT vertices,UINT start,UINT count) {
        HRESULT hr=originalDrawIndexed(dev,type,base,min,vertices,start,count);
        if(SUCCEEDED(hr)&&playerCull&&count&&maskThread==GetCurrentThreadId()) ReplayVehicleDraw(dev,[&](){return originalDrawIndexed(dev,type,base,min,vertices,start,count);});
        return hr;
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
    void ResetEnvelope() { lastTick=0; ResetBoost(); SetNativeSSTSuppressed(false); }
    float UpdateBoost(uintptr_t car,float dt) {
        if(!cfg.boostEnabled) return 0.f;
        if(car!=previousCar) { ResetBoost(); previousCar=car; }
        // SDK mcCarSim: m_Nitro +0x1D0, m_SSTurbo +0x1D4.
        uintptr_t nitro=0,sst=0; unsigned char n=0,t=0; unsigned short charges=0;
        if(!Read(car+0x1D0,nitro)||!Read(car+0x1D4,sst)||
           (nitro&&(!Read(nitro+0x40,n)||!Read(nitro+0x0E,charges)))||
           (sst&&!Read(sst+0x70,t))) { ResetBoost(); SetNativeSSTSuppressed(false); return 0.f; }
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
        float sustained=cfg.boostIntensity*w;
        return Clamp(sustained+cfg.kickIntensity*k*k,0,.20f);
    }
    void ReleaseSource() { Release(sourceSurface); Release(source); rtWidth=rtHeight=0;rtFormat=D3DFMT_UNKNOWN; }
    void ReleaseResources() { ReleaseSource(); Release(shader); resourceDevice=nullptr; shaderFailed=false; }
    // Single fullscreen pass: depth-reprojected camera blur and radial boost,
    // with an optional player-geometry mask.
    const char shaderText[]=R"HLSL(
        sampler2D scene : register(s0);
        sampler2D depth : register(s1);
        sampler2D vehicleMask : register(s2);
        float4 vehicleParams : register(c10); // mask valid, inverse width, inverse height, protect
        float4 depthParams : register(c2);
        row_major float4x4 reprojection : register(c3);
        float4 velocityParams : register(c7); // history valid, scale, viewport minZ, inverse range
        float4 cameraParams : register(c8); // exposure gain, max pixels, samples, protect vehicle
        float4 screenParams : register(c9); // width, height, radial boost, relative depth-edge threshold
        float4 blurParams : register(c1); // boost amount, reserved, samples, debug
        float4 main(float2 uv : TEXCOORD0) : COLOR0 {
            if(depthParams.x>0.5 && depthParams.x<2.5) {
                float d=tex2D(depth,uv).r;
                if(depthParams.x>1.5) {
                    if(velocityParams.x<0.5 || d>=0.999999 || d<0.0) return float4(0.5,0.5,0,1);
                    float2 ndc=float2(uv.x*2-1,1-uv.y*2);
                    float4 old=mul(float4(ndc,(d-velocityParams.z)*velocityParams.w,1),reprojection);
                    if(old.w<=0.00001) return float4(0.5,0.5,0,1);
                    float2 oldUV=old.xy/old.w*float2(0.5,-0.5)+0.5;
                    float2 vel=(uv-oldUV)*velocityParams.y;
                    return float4(saturate(0.5+vel),saturate(length(vel)),1);
                }
                float v=pow(saturate(1.0-d),depthParams.y);
                return float4(v,v,v,1.0);
            }
            float4 original=tex2D(scene,uv);
            float geometry=0.0;
            if(vehicleParams.x>0.5) geometry=tex2D(vehicleMask,uv).r;
            if(blurParams.w>0.5) return float4(geometry,geometry,geometry,1);
            float mask=1.0;
            if(vehicleParams.w>0.5) {
                // No approximate fallback: keep the original frame if protection is unavailable.
                if(vehicleParams.x<0.5) return original;
                mask=1.0-step(0.5,geometry);
            }
            if(depthParams.x>2.5) {
                float2 vel=0;
                float d=tex2D(depth,uv).r;
                if(velocityParams.x>0.5 && d>=0.0 && d<0.999999) {
                    float2 ndc=float2(uv.x*2-1,1-uv.y*2);
                    float4 old=mul(float4(ndc,(d-velocityParams.z)*velocityParams.w,1),reprojection);
                    if(old.w>0.00001) {
                        float2 oldUV=old.xy/old.w*float2(0.5,-0.5)+0.5;
                        vel=(uv-oldUV)*cameraParams.x;
                        vel*=min(1.0,cameraParams.y/max(length(vel*screenParams.xy),0.0001));
                    }
                }
                float cameraMask=lerp(1.0,mask,cameraParams.w);
                float2 direction=vel*cameraMask;
                // Preserve the existing radial boost as a separate displacement contribution.
                float2 boostDirection=(0.5-uv)*screenParams.z*mask;
                if(length(direction*screenParams.xy)+length(boostDirection*screenParams.xy)<0.05) return original;
                float3 acc=original.rgb;
                float total=1.0;
                [loop] for(int j=0;j<32;++j) {
                    if(j>=int(cameraParams.z)) break;
                    float t=(float(j)+0.5)/cameraParams.z;
                    float2 p=uv+direction*(t-0.5)+boostDirection*t;
                    // Reject samples across strong depth discontinuities (perspective depth proxy).
                    float sampleDepth=tex2Dlod(depth,float4(saturate(p),0,0)).r;
                    float a=max(1.0-d,0.000001);
                    float b=max(1.0-sampleDepth,0.000001);
                    float relative=abs(a-b)/max(a,b);
                    float weight=1.0-smoothstep(screenParams.w, min(1.0,screenParams.w*2.0),relative);
                    if(vehicleParams.x>0.5 && vehicleParams.w>0.5)
                        weight*=1.0-step(0.5,tex2Dlod(vehicleMask,float4(saturate(p),0,0)).r);
                    acc+=tex2Dlod(scene,float4(p,0,0)).rgb*weight;
                    total+=weight;
                }
                return float4(acc/total,original.a);
            }
            if(mask<=0.0 || blurParams.x<0.0005) return original;
            float3 sum=original.rgb;
            [loop] for(int i=0;i<32;++i) {
                if(i>=int(blurParams.z)) break;
                float t=(float(i)+0.5)/blurParams.z;
                float2 p=0.5+(uv-0.5)*(1.0-blurParams.x*t);
                float4 tap=tex2Dlod(scene,float4(p,0,0));
                if(vehicleParams.x>0.5 && vehicleParams.w>0.5 && tex2Dlod(vehicleMask,float4(saturate(p),0,0)).r>0.5) tap=original;
                sum+=tap.rgb;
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
        if(FAILED(hr)||!shader) { Error("Create camera/boost shader",hr); return false; }
        shaderFailed=false;
        PlusDebug::Log(PlusDebug::Blur,PlusDebug::Info,"Camera / boost motion blur ps_3_0 shader ready");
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
        ++frameSerial; depthCleared=false; attempted=false; maskDraws=0; maskPasses=0; return originalPresent(dev,a,b,wnd,dirty);
    }
    HRESULT WINAPI Reset(IDirect3DDevice9* dev,D3DPRESENT_PARAMETERS* p) {
        if(dev==resourceDevice) { ReleaseResources(); ResetEnvelope(); }
        if(dev==depthDevice) {
            IDirect3DSurface9* current=nullptr;
            if(SUCCEEDED(dev->GetDepthStencilSurface(&current))&&current==depthSurface) { if(originalSetDepth) originalSetDepth(dev,nativeDepth); else dev->SetDepthStencilSurface(nativeDepth); }
            Release(current);
        }
        ReleaseDepth();
        CarShadowFix::Reset();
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
        DWORD clearProtect=0;
        if(table[43]&&VirtualProtect(table+43,sizeof(void*),PAGE_EXECUTE_READWRITE,&clearProtect)) {
            originalClear=reinterpret_cast<ClearFn>(table[43]); table[43]=reinterpret_cast<void*>(&Clear);
            DWORD old=0; VirtualProtect(table+43,sizeof(void*),clearProtect,&old);
        } else Error("DepthCapture Clear hook unavailable",E_FAIL);
        DWORD depthProtect=0;
        if(table[39]&&VirtualProtect(table+39,sizeof(void*),PAGE_EXECUTE_READWRITE,&depthProtect)) {
            originalSetDepth=reinterpret_cast<SetDepthFn>(table[39]); table[39]=reinterpret_cast<void*>(&SetDepth);
            DWORD old=0; VirtualProtect(table+39,sizeof(void*),depthProtect,&old);
        } else Error("DepthCapture SetDepth hook unavailable",E_FAIL);
        DWORD drawProtect=0;
        if(originalCarCull&&table[81]&&table[82]&&VirtualProtect(table+81,2*sizeof(void*),PAGE_EXECUTE_READWRITE,&drawProtect)) {
            originalDraw=reinterpret_cast<DrawFn>(table[81]);
            originalDrawIndexed=reinterpret_cast<DrawIndexedFn>(table[82]);
            table[81]=reinterpret_cast<void*>(&VehicleDraw); table[82]=reinterpret_cast<void*>(&VehicleDrawIndexed);
            DWORD old=0; VirtualProtect(table+81,2*sizeof(void*),drawProtect,&old);
            maskThread=GetCurrentThreadId();
            PlusDebug::Log(PlusDebug::Blur,PlusDebug::Info,"VehicleMask: D3D9 DrawPrimitive/DrawIndexedPrimitive hooks installed");
        } else if(originalCarCull) Error("VehicleMask draw hooks unavailable",E_FAIL);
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
        if(datTimeManager::SpeedrunMode || !ReadSpeed(speed,car)) { historyValid=false; ResetEnvelope(); return; }
        auto now=GetTickCount64();
        float dt=lastTick?Clamp(float(now-lastTick)*.001f,0,.05f):1.f/60.f; lastTick=now;
        float finalAmount=UpdateBoost(car,dt);
        if(!lastLog||now-lastLog>=1000) { lastLog=now; PlusDebug::Log(PlusDebug::Blur,PlusDebug::Verbose,"speed=%.1f boostAmount=%.4f boost=%.3f camera=%d samples=%d",speed,finalAmount,boostWeight,cfg.cameraEnabled,cfg.cameraSamples); }
        IDirect3DSurface9* bound=nullptr;
        HRESULT boundHr=dev->GetDepthStencilSurface(&bound);
        const bool captureBound=SUCCEEDED(boundHr)&&bound==depthSurface&&bound;
        // A completed capture can be sampled even when the game has detached it.
        // If another depth surface is bound, keep it bound and do not modify it.
        bool showDepth=cfg.depthDebug&&!depthFailed&&depthCleared&&depthDevice==dev&&depthTexture&&IsCaptureTarget(dev);
        if(cfg.depthDebug&&(!lastDepthDiagnostic||now-lastDepthDiagnostic>=1500)) {
            lastDepthDiagnostic=now;
            PlusDebug::Log(PlusDebug::Blur,PlusDebug::Verbose,
                "DepthCapture: clears=%u target=%u viewport=%u full=%u captured=%u redirects=%u switches=%u allocated=%d cleared=%d bound=%d native=%d failed=%d hr=0x%08X",
                depthClears,targetMatches,viewportMatches,fullClears,capturedClears,redirectedBinds,targetSwitches,depthTexture!=nullptr,depthCleared,captureBound,
                bound&&bound==nativeDepth,depthFailed,(unsigned)boundHr);
        }
        Release(bound);
        if(!showDepth || (!cfg.velocityDebug&&!cfg.cameraEnabled)) historyValid=false;
        if(!showDepth&&!cfg.debug && finalAmount<.0005f) return;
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
        bool detached=false;
        if(showDepth&&ready&&captureBound) {
            HRESULT r=dev->SetDepthStencilSurface(nullptr);
            detached=SUCCEEDED(r); if(!detached) { Error("DepthCapture detach",r); ready=false; }
        }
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
        if(showDepth) {
            MB_SET(SetTexture(1,depthTexture));
            MB_SET(SetSamplerState(1,D3DSAMP_ADDRESSU,D3DTADDRESS_CLAMP));
            MB_SET(SetSamplerState(1,D3DSAMP_ADDRESSV,D3DTADDRESS_CLAMP));
            MB_SET(SetSamplerState(1,D3DSAMP_MINFILTER,D3DTEXF_POINT));
            MB_SET(SetSamplerState(1,D3DSAMP_MAGFILTER,D3DTEXF_POINT));
            MB_SET(SetSamplerState(1,D3DSAMP_MIPFILTER,D3DTEXF_NONE));
            MB_SET(SetSamplerState(1,D3DSAMP_SRGBTEXTURE,FALSE));
        }
        const bool geometryValid=WantGeometryMask()&&!maskFailed&&vehicleMaskTexture&&maskDevice==dev&&
            maskFrame==frameSerial&&maskEpoch==capturedClears&&maskSceneTarget==rt&&maskDraws>0;
        if(WantGeometryMask()&&(!lastMaskLog||now-lastMaskLog>=1500)) {
            lastMaskLog=now;
            PlusDebug::Log(PlusDebug::Blur,PlusDebug::Verbose,"VehicleMask: geometry=%d draws=%u passes=0x%X culls=%u seen=%u replays=%u failures=%u skipDepth=%u skipState=%u skipTarget=%u skipAlloc=%u frame=%u epoch=%u",geometryValid,maskDraws,maskPasses,playerCullCalls,maskSeen,maskReplayCalls,maskReplayFailures,maskSkipDepth,maskSkipState,maskSkipTarget,maskSkipAlloc,frameSerial,capturedClears);
        }
        if(WantGeometryMask()&&!geometryValid&&frameSerial>1&&(!lastMaskWarning||now-lastMaskWarning>=5000)) {
            lastMaskWarning=now;
            PlusDebug::Log(PlusDebug::Blur,PlusDebug::Warning,"VehicleMask unavailable: protected blur skipped (debug mask black)");
        }
        if(geometryValid) {
            MB_SET(SetTexture(2,vehicleMaskTexture));
            MB_SET(SetSamplerState(2,D3DSAMP_ADDRESSU,D3DTADDRESS_CLAMP)); MB_SET(SetSamplerState(2,D3DSAMP_ADDRESSV,D3DTADDRESS_CLAMP));
            MB_SET(SetSamplerState(2,D3DSAMP_MINFILTER,D3DTEXF_POINT)); MB_SET(SetSamplerState(2,D3DSAMP_MAGFILTER,D3DTEXF_POINT));
            MB_SET(SetSamplerState(2,D3DSAMP_MIPFILTER,D3DTEXF_NONE)); MB_SET(SetSamplerState(2,D3DSAMP_SRGBTEXTURE,FALSE));
        }
        float vehicleConstants[4]={geometryValid?1.f:0.f,1.f/desc.Width,1.f/desc.Height,cfg.protectVehicle?1.f:0.f};
        MB_SET(SetPixelShaderConstantF(10,vehicleConstants,1));
        MVMatrix reproj={};
        bool vectorsValid=false;
        if(showDepth&&(cfg.velocityDebug||cfg.cameraEnabled)) {
            MVMatrix current={},inv={};
            // Same engine world-to-clip matrix used by LightTrails, not the HUD transform.
            bool matrixOK=Read(0x858480,current)&&FiniteMV(current)&&InvertMV(current,inv)&&vp.MaxZ>vp.MinZ;
            vectorsValid=matrixOK&&historyValid&&historyCar==car&&frameSerial-historyFrame==1u&&
                now-historyTime<100&&historyWidth==desc.Width&&historyHeight==desc.Height&&
                historyMinZ==vp.MinZ&&historyMaxZ==vp.MaxZ;
            if(vectorsValid) { reproj=MultiplyMV(inv,previousVP); vectorsValid=FiniteMV(reproj); }
            if(!lastVelocityLog||now-lastVelocityLog>=1500) {
                lastVelocityLog=now;
                PlusDebug::Log(PlusDebug::Blur,PlusDebug::Verbose,"MotionVectors: matrix=%d history=%d frame=%u depthRange=%.3f..%.3f scale=%.2f",matrixOK,vectorsValid,frameSerial,vp.MinZ,vp.MaxZ,cfg.velocityScale);
            }
            if(matrixOK&&ready) {
                previousVP=current; historyFrame=frameSerial; historyCar=car; historyTime=now;
                historyWidth=desc.Width; historyHeight=desc.Height; historyMinZ=vp.MinZ; historyMaxZ=vp.MaxZ;
                historyValid=true;
            } else historyValid=false;
        }
        float velocityConstants[4]={vectorsValid?1.f:0.f,cfg.velocityScale,vp.MinZ,vp.MaxZ>vp.MinZ?1.f/(vp.MaxZ-vp.MinZ):1.f};
        MB_SET(SetPixelShaderConstantF(3,&reproj.m[0][0],4));
        MB_SET(SetPixelShaderConstantF(7,velocityConstants,1));
        const bool cameraDraw=showDepth&&cfg.cameraEnabled&&!cfg.velocityDebug&&!cfg.depthView;
        const bool debugDraw=showDepth&&(cfg.velocityDebug||cfg.depthView);
        float depthConstants[4]={showDepth?(cfg.velocityDebug?2.f:cfg.depthView?1.f:cameraDraw?3.f:0.f):0.f,cfg.depthPower,0,0};
        float cameraConstants[4]={cfg.cameraIntensity*cfg.shutterAngle/360.f,cfg.maxBlurPixels,float(cfg.cameraSamples),cfg.protectVehicle?1.f:0.f};
        float screenConstants[4]={float(desc.Width),float(desc.Height),finalAmount,cfg.depthEdgeThreshold};
        MB_SET(SetPixelShaderConstantF(8,cameraConstants,1));
        MB_SET(SetPixelShaderConstantF(9,screenConstants,1));
        MB_SET(SetPixelShaderConstantF(2,depthConstants,1));
        float constants[4]={finalAmount,0.f,float(cfg.cameraSamples),float(cfg.debug)};
        MB_SET(SetPixelShaderConstantF(1,constants,1));
        const float w=float(desc.Width)-.5f,h=float(desc.Height)-.5f;
        const Vertex vertices[]={{-.5f,-.5f,0,1,0,0},{w,-.5f,0,1,1,0},{-.5f,h,0,1,0,1},{w,h,0,1,1,1}};
        MB_SET(DrawPrimitiveUP(D3DPT_TRIANGLESTRIP,2,vertices,sizeof(Vertex)));
        if(!ready) historyValid=false;
        if(debugDraw&&ready&&(!lastDraw||now-lastDraw>=2000)) PlusDebug::Log(PlusDebug::Blur,PlusDebug::Info,"DepthCapture: debug draw OK");
        const bool protectionReady=!cfg.protectVehicle||geometryValid;
        sstGuard.drawn=ready&&!debugDraw&&!cfg.debug&&protectionReady;
        if(sstGuard.drawn&&cfg.boostEnabled) SetNativeSSTSuppressed(true);
        if(ready&&(!lastDraw||now-lastDraw>=2000)) { lastDraw=now; PlusDebug::Log(PlusDebug::Blur,PlusDebug::Verbose,"PreHUD draw OK: %ux%u camera=%d history=%d exposure=%.3f samples=%d boost=%.4f debug=%d mask=%d protectionReady=%d",desc.Width,desc.Height,int(cameraDraw),int(vectorsValid),cameraConstants[0],cfg.cameraSamples,finalAmount,cfg.debug,int(geometryValid),int(protectionReady)); }
#undef MB_SET
        if(geometryValid) { hr=dev->SetTexture(2,nullptr); if(FAILED(hr)) Error("VehicleMask unbind texture",hr); }
        if(showDepth) {
            hr=dev->SetTexture(1,nullptr); if(FAILED(hr)) Error("DepthCapture unbind texture",hr);
        }
        if(detached) {
            hr=dev->SetDepthStencilSurface(depthSurface); if(FAILED(hr)) Error("DepthCapture rebind",hr);
        }
        hr=state->Apply(); if(FAILED(hr)) Error("Restore state",hr);
        hr=dev->SetViewport(&vp); if(FAILED(hr)) Error("Restore viewport",hr);
        hr=dev->SetScissorRect(&scissor); if(FAILED(hr)) Error("Restore scissor",hr);
        Release(state);Release(rt);
    }
    void ReloadBlurSettings() {
        static unsigned seen=~0u; auto gen=PlusConfig::Generation(); if(seen==gen)return; seen=gen;
        const bool oldBoost=cfg.boostEnabled; const float oldDuration=cfg.kickDuration;
    cfg.velocityDebug=PlusConfig::GetBool("MotionVectors","EnableVelocityDebug",false);
    cfg.velocityScale=F("MotionVectors","DisplayScale",16.f,1.f,256.f);
    cfg.cameraEnabled=PlusConfig::GetBool("CameraMotionBlur","EnableCameraMotionBlur",false);
    cfg.cameraIntensity=F("CameraMotionBlur","Intensity",1.f,0.f,8.f);
    cfg.shutterAngle=F("CameraMotionBlur","ShutterAngle",180.f,0.f,360.f);
    cfg.maxBlurPixels=F("CameraMotionBlur","MaxBlurPixels",32.f,0.f,128.f);
    cfg.cameraSamples=int(F("CameraMotionBlur","Samples",16,2,32));
    cfg.protectVehicle=PlusConfig::GetBool("CameraMotionBlur","ProtectVehicle",true);
    cfg.depthView=PlusConfig::GetBool("DepthCapture","EnableDepthDebug",false);
    cfg.depthPower=F("DepthCapture","DisplayPower",.25f,.05f,2.f);
    cfg.boostEnabled=PlusConfig::GetBool("BoostBlur","EnableBoostBlur",false);
    cfg.boostIntensity=F("BoostBlur","Intensity",.12f,0,.20f);
    cfg.fadeIn=F("BoostBlur","FadeIn",.15f,.01f,3);
    cfg.fadeOut=F("BoostBlur","FadeOut",.40f,.01f,3);
    cfg.kickIntensity=F("BoostBlur","KickIntensity",.04f,0,.20f);
    cfg.kickDuration=F("BoostBlur","KickDuration",.30f,.01f,3);
    cfg.depthEdgeThreshold=F("CameraMotionBlur","DepthEdgeThreshold",.20f,.01f,.49f);
    cfg.debug=int(F("CameraMotionBlur","DebugMask",0,0,1));
    cfg.depthDebug=CarShadowFix::WantsDepth()||cfg.depthView||cfg.velocityDebug||cfg.cameraEnabled||(cfg.protectVehicle&&cfg.boostEnabled)||cfg.debug;
        if(oldBoost!=cfg.boostEnabled) ResetBoost();
        else if(kickAge>=oldDuration) kickAge=cfg.kickDuration;
        if(!cfg.cameraEnabled&&!cfg.boostEnabled&&!cfg.depthDebug) ResetEnvelope();
        if(!cfg.boostEnabled) SetNativeSSTSuppressed(false);
    }
    void __cdecl HudSetup() {
        ReloadBlurSettings();
        if(!busy&&!attempted) {
            auto* dev=gfxState::lpD3DDevice.get();
            if(dev&&EnsureDeviceHooks(dev)) { attempted=true; if(cfg.boostEnabled||cfg.depthDebug||cfg.debug) Render(dev); if(!cfg.depthView&&!cfg.velocityDebug) BoostVignette::Render(dev); }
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
    if(reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr))!=0x400000) return;
    unsigned char opcode=0; int32_t rel=0;
    if(!Read(HudCall,opcode)||opcode!=0xE8||!Read(HudCall+1,rel)||HudCall+5+rel!=NativeHud) {
        PlusDebug::Log(PlusDebug::Blur,PlusDebug::Error,"PreHUD signature mismatch; blur disabled (no Present fallback)"); return;
    }
    InstallCallback("MotionBlur::HudSetup","Camera and boost blur before HUD",&HudSetup,{cb::call(HudCall)});
    InstallVehicleCull();
    installed=true;
    PlusDebug::Log(PlusDebug::Blur,PlusDebug::Info,"CameraMotionBlur v1.0 PreHUD hook installed at 0x%08X; camera=%d samples=%d",(unsigned)HudCall,cfg.cameraEnabled,cfg.cameraSamples);
}

// Called from the native shadow draw; only the real player cull and current scene depth qualify.
bool ShadowDepthBridge::Capture(IDirect3DDevice9* dev) {
    if(!playerCull || busy || cfg.depthView || cfg.velocityDebug || cfg.debug || depthFailed || !depthCleared ||
       dev!=depthDevice || !depthSurface || !IsCaptureTarget(dev) || datTimeManager::SpeedrunMode) return false;
    IDirect3DSurface9* bound=nullptr;
    bool ok=SUCCEEDED(dev->GetDepthStencilSurface(&bound)) && bound==depthSurface;
    Release(bound);
    if(!ok) return false;
    uintptr_t model=0, sim=0;
    float size[3]={};
    // rmcCarModel::m_CarSim at 0x74; vehChassis::m_Size at 0xBC.
    if(!GetPlayerModel(model)||!Read(model+0x74,sim)||!sim||!Read(sim+0xBC,size)) {
        size[0]=size[2]=0.f;
    }
    return CarShadowFix::Capture(dev,frameSerial,capturedClears,size[0],size[2]);
}
