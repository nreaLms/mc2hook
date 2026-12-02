#include "CarShadowFix.h"
#include "PlusConfig.h"
#include "PlusDebug.h"
#include <Windows.h>
#include <d3d9.h>
#include <cstdint>
#include <cstring>
#include <cmath>
#include <d3dcompiler.h>

namespace {
    constexpr std::uintptr_t ShadowCall = 0x004CAF4E;
    constexpr std::uintptr_t NativeDraw = 0x005F25C0;
    using DrawFn = void (__thiscall*)(void*, void*, int);
    bool enabled = false, hide = false, debug = true, replacement = true;
    float halfWidth=1.05f, halfLength=2.35f, intensity=.65f, heightRange=.45f;
    bool autoSize=true;
    float widthScale=1.10f, lengthScale=1.10f, drawHalfWidth=1.05f, drawHalfLength=2.35f;
    bool sizedFromBounds=false;
    unsigned renderedFrame=~0u, renderedEpoch=~0u;
    bool installed=false;
    unsigned capturedFrame=~0u, capturedEpoch=~0u, armedFrame=~0u;
    bool suppressed=false;
    D3DMATRIX shadowWorld={};
    IDirect3DPixelShader9* shader=nullptr;
    IDirect3DDevice9* shaderDevice=nullptr;
    ULONGLONG nextDrawReport=0, nextCompile=0;
    unsigned projected=0, nativeFallback=0;
    template<class T> void Release(T*& p) { if(p) { p->Release(); p=nullptr; } }
    float Limit(float v,float lo,float hi,float def) { return !std::isfinite(v)?def:v<lo?lo:v>hi?hi:v; }
    unsigned generation = ~0u;
    ULONGLONG nextPoll = 0, nextReport = 0;
    unsigned calls = 0, hidden = 0;

    void Refresh(ULONGLONG now) {
        if (now < nextPoll) return;
        nextPoll = now + 250;
        const unsigned g = PlusConfig::Generation();
        if (g == generation) return;
        generation = g;
        enabled = PlusConfig::GetBool("CarShadowFix", "EnableCarShadowFix", false);
        hide = PlusConfig::GetBool("CarShadowFix", "HideNativeShadow", false);
        debug = PlusConfig::GetBool("CarShadowFix", "Debug", true);
        replacement = PlusConfig::GetBool("CarShadowFix", "EnableDepthShadow", true);
        halfWidth=Limit(PlusConfig::GetFloat("CarShadowFix","HalfWidth",1.05f),.3f,3.f,1.05f);
        halfLength=Limit(PlusConfig::GetFloat("CarShadowFix","HalfLength",2.35f),.5f,6.f,2.35f);
        autoSize=PlusConfig::GetBool("CarShadowFix","AutoSize",true);
        widthScale=Limit(PlusConfig::GetFloat("CarShadowFix","WidthScale",1.10f),.5f,2.f,1.10f);
        lengthScale=Limit(PlusConfig::GetFloat("CarShadowFix","LengthScale",1.10f),.5f,2.f,1.10f);
        intensity=Limit(PlusConfig::GetFloat("CarShadowFix","Intensity",.65f),0.f,1.f,.65f);
        heightRange=Limit(PlusConfig::GetFloat("CarShadowFix","HeightRange",.45f),.1f,1.5f,.45f);
        armedFrame=~0u;
        PlusDebug::Log(PlusDebug::Core, PlusDebug::Info,
            "[CarShadowFix] enabled=%d hide=%d debug=%d", int(enabled), int(hide), int(debug));
    }

    // Original callee is thiscall, with two stack arguments and ret 8.
    // The unused EDX argument preserves the original x86 call layout.
    void __fastcall ShadowDraw(void* self, void*, void* materials, int flags) {
        const auto now = GetTickCount64();
        Refresh(now);
        ++calls;
        auto* device = *reinterpret_cast<IDirect3DDevice9**>(0x0085836C);
        const bool suppress = enabled && (hide || (replacement && device && ShadowDepthBridge::Capture(device)));
        if (suppress) ++hidden;
        if (enabled && debug && now >= nextReport) {
            nextReport = now + 1500;
            auto* dev = *reinterpret_cast<IDirect3DDevice9**>(0x0085836C);
            D3DMATRIX world = {};
            DWORD z = 0xffffffff, zw = 0xffffffff, zfunc = 0xffffffff;
            HRESULT matrixHr = E_FAIL;
            if (dev) {
                matrixHr = dev->GetTransform(D3DTS_WORLD, &world);
                dev->GetRenderState(D3DRS_ZENABLE, &z);
                dev->GetRenderState(D3DRS_ZWRITEENABLE, &zw);
                dev->GetRenderState(D3DRS_ZFUNC, &zfunc);
            }
            PlusDebug::Log(PlusDebug::Core, PlusDebug::Info,
                "[CarShadowFix] calls=%u hidden=%u model=%p z=%u zwrite=%u zfunc=%u worldHR=0x%08X",
                calls, hidden, self, unsigned(z), unsigned(zw), unsigned(zfunc), unsigned(matrixHr));
            if (SUCCEEDED(matrixHr)) {
                PlusDebug::Log(PlusDebug::Core, PlusDebug::Info,
                    "[CarShadowFix] world X=(%.4f,%.4f,%.4f) Y=(%.4f,%.4f,%.4f) Z=(%.4f,%.4f,%.4f) pos=(%.4f,%.4f,%.4f)",
                    world._11,world._12,world._13,world._21,world._22,world._23,
                    world._31,world._32,world._33,world._41,world._42,world._43);
            }
        }
        if (!suppress) reinterpret_cast<DrawFn>(NativeDraw)(self, materials, flags);
    }
}

void CarShadowFixHandler::Install() {
    static_assert(sizeof(void*) == 4, "CarShadowFix requires Win32");
    // Fail closed on any other executable or already-patched call site.
    const unsigned char expected[] = {0xE8,0x6D,0x76,0x12,0x00};
    auto* site = reinterpret_cast<unsigned char*>(ShadowCall);
    MEMORY_BASIC_INFORMATION mbi = {};
    if (!VirtualQuery(site, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT ||
        (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) ||
        std::memcmp(site, expected, sizeof(expected)) != 0) {
        PlusDebug::Log(PlusDebug::Core, PlusDebug::Error, "[CarShadowFix] native call signature mismatch; not installed");
        return;
    }
    unsigned char patch[5] = {0xE8};
    const auto rel = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(&ShadowDraw) - (ShadowCall + 5));
    std::memcpy(patch + 1, &rel, sizeof(rel));
    DWORD previous = 0;
    if (!VirtualProtect(site, sizeof(patch), PAGE_EXECUTE_READWRITE, &previous)) {
        PlusDebug::Log(PlusDebug::Core, PlusDebug::Error, "[CarShadowFix] VirtualProtect failed; not installed");
        return;
    }
    std::memcpy(site, patch, sizeof(patch));
    FlushInstructionCache(GetCurrentProcess(), site, sizeof(patch));
    DWORD ignored = 0;
    if (!VirtualProtect(site, sizeof(patch), previous, &ignored))
        PlusDebug::Log(PlusDebug::Core, PlusDebug::Warning, "[CarShadowFix] page protection restore failed");
    installed=true;
    PlusDebug::Log(PlusDebug::Core, PlusDebug::Info, "[CarShadowFix] v0.4 edge-aware depth projection installed at 004CAF4E");
}

namespace {
    const char shaderText[] = R"HLSL(
        sampler2D depthTex : register(s0);
        sampler2D maskTex : register(s1);
        row_major float4x4 invVP : register(c0);
        float4 center : register(c4);
        float4 axisX : register(c5);
        float4 axisY : register(c6);
        float4 axisZ : register(c7);
        float4 params : register(c8); // half width, half length, height range, opacity
        float4 depthRange : register(c9); // min Z, reciprocal range
        float4 texel : register(c10); // inverse viewport dimensions
        float4 reconstruct(float2 uv) {
            float d=tex2D(depthTex,uv).r;
            float4 hp=mul(float4(uv.x*2-1,1-uv.y*2,(d-depthRange.x)*depthRange.y,1),invVP);
            float valid=step(0.000001,hp.w)*(1-step(.999999,d))*step(0,d);
            return float4(hp.xyz/max(hp.w,0.000001),valid);
        }
        float neighborOK(float2 uv, float4 q, float3 delta) {
            return q.w*(1-step(.5,tex2D(maskTex,uv).r))*
                (1-step(.35,dot(delta,delta)))*
                step(0,uv.x)*step(uv.x,1)*step(0,uv.y)*step(uv.y,1);
        }
        float3 tangent(float3 neg, float3 pos, float okNeg, float okPos) {
            // Favor the continuous side at depth discontinuities; average when both agree.
            float ln=dot(neg,neg), lp=dot(pos,pos);
            float both=okNeg*okPos;
            float agree=step(max(ln,lp),min(ln,lp)*2.25+1e-8);
            float3 nearest=lerp(pos,neg,step(ln,lp));
            return (1-both)*(neg*okNeg+pos*okPos)+both*lerp(nearest,(neg+pos)*.5,agree);
        }
        float4 main(float2 uv : TEXCOORD0) : COLOR0 {
            float4 q=reconstruct(uv);
            float3 delta=q.xyz-center.xyz;
            float x=abs(dot(delta,axisX.xyz))/params.x;
            float z=abs(dot(delta,axisZ.xyz))/params.y;
            float y=abs(dot(delta,axisY.xyz));
            float r=sqrt(x*x*x*x+z*z*z*z);
            float vehicle=1-step(.5,tex2D(maskTex,uv).r);
            // Keep the center sample authoritative. Never borrow opacity across the vehicle.
            if(q.w*vehicle<.5 || r>=1 || y>=params.z || params.w<=0) return 0;
            float2 h=float2(texel.x*2,0), v=float2(0,texel.y*2);
            float4 l=reconstruct(uv-h), rr=reconstruct(uv+h);
            float4 t=reconstruct(uv-v), b=reconstruct(uv+v);
            float3 dl=q.xyz-l.xyz, dr=rr.xyz-q.xyz, dt=q.xyz-t.xyz, db=b.xyz-q.xyz;
            float ol=neighborOK(uv-h,l,dl), orr=neighborOK(uv+h,rr,dr);
            float ot=neighborOK(uv-v,t,dt), ob=neighborOK(uv+v,b,db);
            float3 dx=tangent(dl,dr,ol,orr), dy=tangent(dt,db,ot,ob);
            float3 n=cross(dx,dy);
            float nn=dot(n,n);
            float slope=abs(dot(n,axisY.xyz))*rsqrt(max(nn,1e-18));
            float facing=smoothstep(.35,.75,slope);
            float valid=step(.5,ol+orr)*step(.5,ot+ob)*step(1e-18,nn);
            float footprint=1-smoothstep(.42,1.0,r);
            float vertical=1-smoothstep(params.z*.55,params.z,y);
            return float4(0,0,0,params.w*footprint*vertical*facing*valid);
        }
    )HLSL";
    bool EnsureShader(IDirect3DDevice9* dev) {
        if(shaderDevice!=dev) { Release(shader); shaderDevice=dev; nextCompile=0; }
        if(shader) return true;
        auto now=GetTickCount64(); if(now<nextCompile) return false; nextCompile=now+5000;
        HMODULE compiler=LoadLibraryExW(L"d3dcompiler_47.dll",nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32);
        if(!compiler) return false;
        auto compile=reinterpret_cast<decltype(&D3DCompile)>(GetProcAddress(compiler,"D3DCompile"));
        ID3DBlob* code=nullptr; ID3DBlob* errors=nullptr;
        HRESULT hr=compile?compile(shaderText,sizeof(shaderText)-1,"MC2PlusCarShadow",nullptr,nullptr,"main","ps_3_0",D3DCOMPILE_OPTIMIZATION_LEVEL3,0,&code,&errors):E_FAIL;
        if(FAILED(hr)&&errors) PlusDebug::Log(PlusDebug::Core,PlusDebug::Error,"[CarShadowFix] shader: %s",static_cast<const char*>(errors->GetBufferPointer()));
        if(SUCCEEDED(hr)&&code) hr=dev->CreatePixelShader(static_cast<const DWORD*>(code->GetBufferPointer()),&shader);
        Release(code); Release(errors); FreeLibrary(compiler);
        PlusDebug::Log(PlusDebug::Core,SUCCEEDED(hr)&&shader?PlusDebug::Info:PlusDebug::Warning,"[CarShadowFix] depth shader HR=0x%08X",unsigned(hr));
        return SUCCEEDED(hr)&&shader;
    }
    bool ValidWorld(const D3DMATRIX& m) {
        for(int i=0;i<4;++i) for(int j=0;j<4;++j) if(!std::isfinite(m.m[i][j])) return false;
        for(int i=0;i<3;++i) for(int j=0;j<3;++j) {
            float dot=0; for(int k=0;k<3;++k) dot+=m.m[i][k]*m.m[j][k];
            if(std::fabs(dot-(i==j?1.f:0.f))>.02f) return false;
        }
        return std::fabs(m._14)+std::fabs(m._24)+std::fabs(m._34)+std::fabs(m._44-1)<.01f && m._22>.5f;
    }
}

bool CarShadowFix::WantsDepth() {
    Refresh(GetTickCount64()); return installed&&enabled&&replacement&&!hide;
}

bool CarShadowFix::Capture(IDirect3DDevice9* dev,unsigned frame,unsigned epoch,float width,float length) {
    if(!WantsDepth()) return false;
    D3DMATRIX m={};
    if(FAILED(dev->GetTransform(D3DTS_WORLD,&m))||!ValidWorld(m)) { ++nativeFallback; return false; }
    // Do not suppress a second native draw for an incompatible capture epoch.
    if(capturedFrame==frame&&capturedEpoch==epoch) return suppressed;
    sizedFromBounds=autoSize&&std::isfinite(width)&&std::isfinite(length)&&width>=.25f&&width<=6.f&&length>=.6f&&length<=12.f;
    drawHalfWidth=sizedFromBounds?width*.5f*widthScale:halfWidth;
    drawHalfLength=sizedFromBounds?length*.5f*lengthScale:halfLength;
    shadowWorld=m; capturedFrame=frame; capturedEpoch=epoch;
    suppressed=armedFrame==frame && shader && shaderDevice==dev;
    if(!suppressed) ++nativeFallback;
    return suppressed;
}

void CarShadowFix::Reset() {
    Release(shader); shaderDevice=nullptr; nextCompile=0; capturedFrame=capturedEpoch=armedFrame=renderedFrame=renderedEpoch=~0u; suppressed=false;
}

void CarShadowFix::Render(IDirect3DDevice9* dev,IDirect3DTexture9* depth,IDirect3DSurface9* depthSurface,
        IDirect3DTexture9* mask,unsigned frame,unsigned epoch,const float* invVP) {
    if(renderedFrame==frame&&renderedEpoch==epoch) return;
    armedFrame=~0u;
    if(!WantsDepth()||!depth||!depthSurface||!mask||!invVP||capturedFrame!=frame||capturedEpoch!=epoch||!EnsureShader(dev)) return;
    D3DVIEWPORT9 vp={}; RECT scissor={}; D3DSURFACE_DESC dd={}, md={};
    if(FAILED(dev->GetViewport(&vp))||FAILED(dev->GetScissorRect(&scissor))||FAILED(depth->GetLevelDesc(0,&dd))||FAILED(mask->GetLevelDesc(0,&md))||
        vp.X||vp.Y||vp.Width!=dd.Width||vp.Height!=dd.Height||md.Width!=dd.Width||md.Height!=dd.Height||vp.MaxZ<=vp.MinZ) return;
    for(int i=0;i<16;++i) if(!std::isfinite(invVP[i])) return;
    IDirect3DStateBlock9* state=nullptr;
    HRESULT hr=dev->CreateStateBlock(D3DSBT_ALL,&state);
    if(SUCCEEDED(hr)&&state) hr=state->Capture();
    if(FAILED(hr)||!state) { Release(state); return; }
    IDirect3DSurface9* bound=nullptr;
    HRESULT boundHr=dev->GetDepthStencilSurface(&bound);
    bool ready=SUCCEEDED(boundHr)||boundHr==D3DERR_NOTFOUND, detached=false;
    if(ready&&bound==depthSurface) { hr=dev->SetDepthStencilSurface(nullptr); detached=SUCCEEDED(hr); ready=detached; }
#define SH_SET(call) do { if(ready) { hr=dev->call; if(FAILED(hr)) ready=false; } } while(0)
    SH_SET(SetVertexShader(nullptr)); SH_SET(SetPixelShader(shader));
    SH_SET(SetFVF(D3DFVF_XYZRHW|D3DFVF_TEX1));
    SH_SET(SetRenderState(D3DRS_ZENABLE,FALSE)); SH_SET(SetRenderState(D3DRS_ZWRITEENABLE,FALSE));
    SH_SET(SetRenderState(D3DRS_ALPHABLENDENABLE,TRUE)); SH_SET(SetRenderState(D3DRS_SRCBLEND,D3DBLEND_SRCALPHA));
    SH_SET(SetRenderState(D3DRS_DESTBLEND,D3DBLEND_INVSRCALPHA)); SH_SET(SetRenderState(D3DRS_BLENDOP,D3DBLENDOP_ADD));
    SH_SET(SetRenderState(D3DRS_SEPARATEALPHABLENDENABLE,FALSE)); SH_SET(SetRenderState(D3DRS_ALPHATESTENABLE,FALSE));
    SH_SET(SetRenderState(D3DRS_STENCILENABLE,FALSE)); SH_SET(SetRenderState(D3DRS_SCISSORTESTENABLE,FALSE));
    SH_SET(SetRenderState(D3DRS_CULLMODE,D3DCULL_NONE)); SH_SET(SetRenderState(D3DRS_FILLMODE,D3DFILL_SOLID));
    SH_SET(SetRenderState(D3DRS_FOGENABLE,FALSE)); SH_SET(SetRenderState(D3DRS_LIGHTING,FALSE));
    SH_SET(SetRenderState(D3DRS_CLIPPLANEENABLE,0)); SH_SET(SetRenderState(D3DRS_COLORWRITEENABLE,7));
    SH_SET(SetRenderState(D3DRS_SRGBWRITEENABLE,FALSE)); SH_SET(SetRenderState(D3DRS_MULTISAMPLEMASK,0xffffffffu));
    SH_SET(SetTexture(0,depth)); SH_SET(SetTexture(1,mask));
    for(DWORD i=0;i<2;++i) {
        SH_SET(SetSamplerState(i,D3DSAMP_ADDRESSU,D3DTADDRESS_CLAMP)); SH_SET(SetSamplerState(i,D3DSAMP_ADDRESSV,D3DTADDRESS_CLAMP));
        SH_SET(SetSamplerState(i,D3DSAMP_MINFILTER,D3DTEXF_POINT)); SH_SET(SetSamplerState(i,D3DSAMP_MAGFILTER,D3DTEXF_POINT));
        SH_SET(SetSamplerState(i,D3DSAMP_MIPFILTER,D3DTEXF_NONE)); SH_SET(SetSamplerState(i,D3DSAMP_SRGBTEXTURE,FALSE));
    }
    SH_SET(SetTextureStageState(0,D3DTSS_TEXCOORDINDEX,0)); SH_SET(SetTextureStageState(0,D3DTSS_TEXTURETRANSFORMFLAGS,D3DTTFF_DISABLE));
    const float center[]={shadowWorld._41,shadowWorld._42,shadowWorld._43,0};
    const float axes[]={shadowWorld._11,shadowWorld._12,shadowWorld._13,0,shadowWorld._21,shadowWorld._22,shadowWorld._23,0,shadowWorld._31,shadowWorld._32,shadowWorld._33,0};
    // First frame is a transparent probe; only suppress native on the next frame after a successful draw.
    const float params[]={drawHalfWidth,drawHalfLength,heightRange,suppressed?intensity:0.f};
    const float range[]={vp.MinZ,1.f/(vp.MaxZ-vp.MinZ),0,0};
    const float texel[]={1.f/float(vp.Width),1.f/float(vp.Height),0,0};
    SH_SET(SetPixelShaderConstantF(0,invVP,4)); SH_SET(SetPixelShaderConstantF(4,center,1));
    SH_SET(SetPixelShaderConstantF(5,axes,3)); SH_SET(SetPixelShaderConstantF(8,params,1)); SH_SET(SetPixelShaderConstantF(9,range,1)); SH_SET(SetPixelShaderConstantF(10,texel,1));
    struct Vertex { float x,y,z,rhw,u,v; };
    float w=float(vp.Width)-.5f,h=float(vp.Height)-.5f;
    const Vertex quad[]={{-.5f,-.5f,0,1,0,0},{w,-.5f,0,1,1,0},{-.5f,h,0,1,0,1},{w,h,0,1,1,1}};
    SH_SET(DrawPrimitiveUP(D3DPT_TRIANGLESTRIP,2,quad,sizeof(Vertex)));
#undef SH_SET
    const HRESULT drawHr=hr;
    bool restored=SUCCEEDED(dev->SetTexture(0,nullptr));
    restored=SUCCEEDED(dev->SetTexture(1,nullptr))&&restored;
    if(detached) restored=SUCCEEDED(dev->SetDepthStencilSurface(bound))&&restored;
    restored=SUCCEEDED(state->Apply())&&restored;
    restored=SUCCEEDED(dev->SetViewport(&vp))&&restored;
    restored=SUCCEEDED(dev->SetScissorRect(&scissor))&&restored;
    Release(bound); Release(state);
    if(ready&&restored) { renderedFrame=frame; renderedEpoch=epoch; armedFrame=frame+1; if(suppressed) ++projected; }
    auto now=GetTickCount64();
    if(debug&&now>=nextDrawReport) {
        nextDrawReport=now+1500;
        PlusDebug::Log(PlusDebug::Core,PlusDebug::Info,"[CarShadowFix] early projected=%u fallback=%u frame=%u epoch=%u suppressed=%d ready=%d restored=%d hr=0x%08X auto=%d size=%.3fx%.3f",projected,nativeFallback,frame,epoch,int(suppressed),int(ready),int(restored),unsigned(drawHr),int(sizedFromBounds),drawHalfWidth*2,drawHalfLength*2);
    }
}
