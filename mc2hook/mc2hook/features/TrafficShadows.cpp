#include "TrafficShadows.h"
#include "PlusConfig.h"
#include "PlusDebug.h"
#include "ShaderManager.h"
#include <Windows.h>
#include <cmath>
#include <cstdint>
#include <cstring>
namespace {
    constexpr uintptr_t siteAddress=0x4ECF96;
    bool installed=false, enabled=false, debug=true;
    unsigned generation=~0u, frameId=~0u, epochId=~0u, rendered=~0u, count=0, renderedCount=0;
    unsigned calls=0, accepted=0, rejected=0, autoSized=0, fallbackSized=0, invalidMatrix=0, mismatchedCamera=0, outsideDistance=0;
    bool autoSize=true;
    float widthScale=1.f,lengthScale=1.f;
    struct Dimensions { float width,length,centerZ; bool native; };
    thread_local Dimensions currentSize={1.1f,2.4f,0.f,false};
    int maxVehicles=16;
    float intensity=.65f, halfWidth=1.1f, halfLength=2.4f, heightRange=.45f, heightOffset=0.f, maxDistance=150.f, fadeDistance=120.f;
    D3DMATRIX vehicles[64]={}, cameraView={}, cameraProjection={};
    Dimensions sizes[64]={};
    IDirect3DPixelShader9* shader=nullptr;
    IDirect3DDevice9* shaderDevice=nullptr;
    ULONGLONG nextPoll=0,nextReport=0,nextCompile=0;
    template<class T> void Release(T*& p) { if(p) { p->Release(); p=nullptr; } }
    float Limit(float v,float lo,float hi,float def) { return !std::isfinite(v)?def:v<lo?lo:v>hi?hi:v; }
    void Refresh() {
        auto now=GetTickCount64(); if(now<nextPoll) return; nextPoll=now+250;
        auto g=PlusConfig::Generation(); if(g==generation) return; generation=g;
        enabled=PlusConfig::GetBool("TrafficShadows","EnableTrafficShadows",false);
        debug=PlusConfig::GetBool("TrafficShadows","Debug",true);
        autoSize=PlusConfig::GetBool("TrafficShadows","AutoSize",true);
#define TS_FLOAT(var,key,def,lo,hi) var=Limit(PlusConfig::GetFloat("TrafficShadows",key,def),lo,hi,def)
        TS_FLOAT(intensity,"Intensity",.65f,0.f,1.f);
        TS_FLOAT(widthScale,"WidthScale",1.f,.5f,2.f);
        TS_FLOAT(lengthScale,"LengthScale",1.f,.5f,2.f);
        TS_FLOAT(halfWidth,"HalfWidth",1.1f,.3f,3.f);
        TS_FLOAT(halfLength,"HalfLength",2.4f,.5f,6.f);
        TS_FLOAT(heightRange,"HeightRange",.45f,.1f,1.5f);
        TS_FLOAT(heightOffset,"HeightOffset",0.f,-2.f,2.f);
        TS_FLOAT(maxDistance,"MaxDistance",150.f,5.f,300.f);
        TS_FLOAT(fadeDistance,"FadeDistance",120.f,0.f,maxDistance-1.f);
#undef TS_FLOAT
        maxVehicles=int(Limit(PlusConfig::GetFloat("TrafficShadows","MaxVehicles",16.f),1.f,64.f,16.f));
        count=0; frameId=epochId=~0u;
    }
    bool Finite(const D3DMATRIX& m) { for(int i=0;i<4;i++) for(int j=0;j<4;j++) if(!std::isfinite(m.m[i][j])) return false; return true; }
    bool ValidWorld(const D3DMATRIX& m) {
        if(!Finite(m)||m._22<.5f) return false;
        for(int i=0;i<3;i++) for(int j=0;j<3;j++) { float dot=0; for(int k=0;k<3;k++) dot+=m.m[i][k]*m.m[j][k]; if(std::fabs(dot-(i==j?1.f:0.f))>.04f) return false; }
        return std::fabs(m._14)+std::fabs(m._24)+std::fabs(m._34)+std::fabs(m._44-1)<.01f;
    }
    // Native model initialization at 004F4C24 stores half X/Z extents and
    // positive/negative Z bounds. ESI at the verified draw call is the traffic instance.
    bool ReadNativeDimensions(const void* owner, Dimensions* result) {
        __try {
            auto* instance=static_cast<const unsigned char*>(owner);
            if(!instance) return false;
            auto* type=*reinterpret_cast<const unsigned char* const*>(instance+0x164);
            if(!type) return false;
            const float maxZ=*reinterpret_cast<const float*>(type+0x1C0);
            const float negMinZ=*reinterpret_cast<const float*>(type+0x1C4);
            const float w=*reinterpret_cast<const float*>(type+0x1C8);
            const float l=*reinterpret_cast<const float*>(type+0x1CC);
            if(!std::isfinite(w)||!std::isfinite(l)||!std::isfinite(maxZ)||!std::isfinite(negMinZ)||
               w<.3f||w>4.f||l<.5f||l>15.f||std::fabs((maxZ+negMinZ)*.5f-l)>.05f) return false;
            const float center=(maxZ-negMinZ)*.5f;
            if(std::fabs(center)>l) return false;
            *result={w*widthScale,l*lengthScale,center,true};
            return true;
        } __except(EXCEPTION_EXECUTE_HANDLER) { return false; }
    }
    void __cdecl CaptureDraw(const void* owner) {
        if(!TrafficShadows::WantsDepth()) return;
        ++calls;
        currentSize={halfWidth,halfLength,0.f,false};
        if(autoSize) ReadNativeDimensions(owner,&currentSize);
        auto* dev=*reinterpret_cast<IDirect3DDevice9**>(0x85836C);
        if(dev) TrafficShadowBridge::Capture(dev);
    }
    // Preserve native arguments, registers and flags; tail-jump to original thiscall.
    __declspec(naked) void Draw() {
        __asm {
            pushfd
            pushad
            push esi
            call CaptureDraw
            add esp, 4
            popad
            popfd
            push 005F25C0h
            ret
        }
    }
    bool EnsureShader(IDirect3DDevice9* dev) {
        if(shaderDevice!=dev) { Release(shader); shaderDevice=dev; nextCompile=0; }
        if(shader) return true;
        auto now=GetTickCount64(); if(now<nextCompile) return false; nextCompile=now+5000;
        return SUCCEEDED(ShaderManager::Create(dev,ShaderManager::Id::TrafficShadow,&shader))&&shader;
    }
    float Depth(const D3DMATRIX& m) { return m._41*cameraView._13+m._42*cameraView._23+m._43*cameraView._33+cameraView._43; }
    // Bounding screen rectangle of a conservative oriented shadow volume.
    bool Bounds(const D3DMATRIX& m,const D3DMATRIX& vp,const D3DVIEWPORT9& v,const Dimensions& dim,RECT& r) {
        float minx=1e9f,miny=1e9f,maxx=-1e9f,maxy=-1e9f;
        unsigned front=0, behind=0;
        for(int i=0;i<8;i++) {
            float a=(i&1?1.f:-1.f)*dim.width*1.1f,b=(i&2?1.f:-1.f)*(heightRange+.45f),c=(i&4?1.f:-1.f)*dim.length*1.1f;
            float q[4]={m._41+a*m._11+b*m._21+c*m._31,m._42+a*m._12+b*m._22+c*m._32,m._43+a*m._13+b*m._23+c*m._33,1};
            float p[4]={}; for(int j=0;j<4;j++) for(int k=0;k<4;k++) p[j]+=q[k]*vp.m[k][j];
            if(!std::isfinite(p[3])) return false;
            if(p[3]<=.001f) { ++behind; continue; }
            ++front;
            float x=(p[0]/p[3]*.5f+.5f)*v.Width,y=(.5f-p[1]/p[3]*.5f)*v.Height;
            if(!std::isfinite(x)||!std::isfinite(y)) return false;
            if(x<minx)minx=x; if(x>maxx)maxx=x; if(y<miny)miny=y; if(y>maxy)maxy=y;
        }
        if(!front) return false;
        // A volume crossing the eye plane can cover the viewport even when
        // some corners project behind it. Let the pixel shader clip its footprint.
        if(behind) { r={0,0,LONG(v.Width),LONG(v.Height)}; return true; }
        if(maxx<-8||maxy<-8||minx>v.Width+8.f||miny>v.Height+8.f) return false;
        r.left=LONG(Limit(minx-8,0,float(v.Width),0)); r.top=LONG(Limit(miny-8,0,float(v.Height),0));
        r.right=LONG(Limit(maxx+8,0,float(v.Width),0)); r.bottom=LONG(Limit(maxy+8,0,float(v.Height),0));
        return r.right>r.left&&r.bottom>r.top;
    }
}
void TrafficShadows::Install() {
    static_assert(sizeof(void*)==4,"Win32 only"); if(installed||reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr))!=0x400000) return;
    auto* site=reinterpret_cast<unsigned char*>(siteAddress);
    const unsigned char expected[]={0xe8,0x25,0x56,0x10,0x00};
    MEMORY_BASIC_INFORMATION mbi={};
    if(!VirtualQuery(site,&mbi,sizeof(mbi))||mbi.State!=MEM_COMMIT||(mbi.Protect&(PAGE_NOACCESS|PAGE_GUARD))||memcmp(site,expected,5)) {
        PlusDebug::Log(PlusDebug::Core,PlusDebug::Warning,"[TrafficShadows] call signature mismatch; disabled"); return;
    }
    DWORD old=0; if(!VirtualProtect(site,5,PAGE_EXECUTE_READWRITE,&old)) return;
    unsigned char patch[5]={0xe8}; uint32_t rel=uint32_t(reinterpret_cast<uintptr_t>(&Draw)-siteAddress-5); memcpy(patch+1,&rel,4); memcpy(site,patch,5);
    FlushInstructionCache(GetCurrentProcess(),site,5); DWORD ignored=0; VirtualProtect(site,5,old,&ignored);
    installed=true; PlusDebug::Log(PlusDebug::Core,PlusDebug::Info,"[TrafficShadows] v0.5 visibility early composition body draw hook installed at 004ECF96");
}
bool TrafficShadows::WantsDepth() { Refresh(); return installed&&enabled&&intensity>0; }
void TrafficShadows::Report(unsigned frame,unsigned epoch,const char* reason) {
    if(!WantsDepth()||!debug) return;
    if(rendered==frame&&frameId==frame&&epochId==epoch&&count==renderedCount) return;
    auto now=GetTickCount64(); if(now<nextReport) return; nextReport=now+1500;
    PlusDebug::Log(PlusDebug::Core,PlusDebug::Info,"[TrafficShadows] frame=%u epoch=%u calls=%u accepted=%u rejected=%u queued=%u earlyQueued=%u skip=%s",frame,epoch,calls,accepted,rejected,(frameId==frame&&epochId==epoch)?count:0,rendered==frame?renderedCount:0,reason);
}
void TrafficShadows::Reset() { Release(shader); shaderDevice=nullptr; nextCompile=0; frameId=epochId=rendered=~0u; count=renderedCount=0; }
void TrafficShadows::Capture(const D3DMATRIX& world,const D3DMATRIX& view,const D3DMATRIX& projection,unsigned frame,unsigned epoch) {
    if(!WantsDepth()||!ValidWorld(world)||!Finite(view)||!Finite(projection)) { ++rejected; ++invalidMatrix; return; }
    if(frameId!=frame||epochId!=epoch) { count=0; frameId=frame; epochId=epoch; cameraView=view; cameraProjection=projection; }
    if(memcmp(&view,&cameraView,sizeof(view))||memcmp(&projection,&cameraProjection,sizeof(projection))) { ++rejected; ++mismatchedCamera; return; }
    const Dimensions dim=currentSize;
    D3DMATRIX m=world; m._41+=heightOffset*m._21+dim.centerZ*m._31; m._42+=heightOffset*m._22+dim.centerZ*m._32; m._43+=heightOffset*m._23+dim.centerZ*m._33;
    float d=-Depth(m); if(d<-(dim.width+dim.length)||d>maxDistance) { ++rejected; ++outsideDistance; return; }
    for(unsigned i=0;i<count;i++) if(std::fabs(vehicles[i]._41-m._41)+std::fabs(vehicles[i]._42-m._42)+std::fabs(vehicles[i]._43-m._43)<.1f) return;
    if(count<unsigned(maxVehicles)) { sizes[count]=dim; vehicles[count++]=m; }
    else { unsigned farthestIndex=0; for(unsigned i=1;i<count;i++) if(Depth(vehicles[i])<Depth(vehicles[farthestIndex])) farthestIndex=i; if(d>=-Depth(vehicles[farthestIndex])) return; vehicles[farthestIndex]=m; sizes[farthestIndex]=dim; }
    ++accepted; if(dim.native) ++autoSized; else ++fallbackSized;
}
bool TrafficShadows::GetViewProjection(unsigned frame,unsigned epoch,D3DMATRIX& view,D3DMATRIX& projection) {
    if(!WantsDepth()||frameId!=frame||epochId!=epoch||!count) return false;
    view=cameraView; projection=cameraProjection; return true;
}
void TrafficShadows::Render(IDirect3DDevice9* dev,IDirect3DTexture9* depth,IDirect3DSurface9* depthSurface,IDirect3DTexture9* mask,unsigned frame,unsigned epoch,const float* invVP,const D3DMATRIX& viewProjection) {
    if(rendered==frame||!WantsDepth()||frameId!=frame||epochId!=epoch||!count||!dev||!depth||!depthSurface||!mask||!invVP||!EnsureShader(dev)) return;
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
    const float range[]={vp.MinZ,1.f/(vp.MaxZ-vp.MinZ),0,0};
    const float texel[]={1.f/float(vp.Width),1.f/float(vp.Height),0,0};
    SH_SET(SetPixelShaderConstantF(0,invVP,4)); SH_SET(SetPixelShaderConstantF(9,range,1)); SH_SET(SetPixelShaderConstantF(10,texel,1));
    SH_SET(SetRenderState(D3DRS_SCISSORTESTENABLE,TRUE));
    struct Vertex { float x,y,z,rhw,u,v; };
    float w=float(vp.Width)-.5f,h=float(vp.Height)-.5f;
    const Vertex quad[]={{-.5f,-.5f,0,1,0,0},{w,-.5f,0,1,1,0},{-.5f,h,0,1,0,1},{w,h,0,1,1,1}};
    unsigned drawn=0, boundsSkipped=0; float nearestDrawn=maxDistance, farthestDrawn=0.f;
    for(unsigned i=0;i<count&&ready;i++) {
        const auto& m=vehicles[i]; RECT rect={}; if(!Bounds(m,viewProjection,vp,sizes[i],rect)) { ++boundsSkipped; continue; }
        const float center[]={m._41,m._42,m._43,0};
        const float axes[]={m._11,m._12,m._13,0,m._21,m._22,m._23,0,m._31,m._32,m._33,0};
        const float fade=Limit((maxDistance+Depth(m))/(maxDistance-fadeDistance),0.f,1.f,0.f);
        const float params[]={sizes[i].width,sizes[i].length,heightRange,intensity*fade};
        // World-space size of a two-pixel step at the vehicle depth; grazing
        // road surfaces can span much more than this in the depth buffer.
        const float distance=Limit(-Depth(m),.1f,maxDistance,.1f);
        const float pixelSpan=4.f*distance/(float(vp.Height)*Limit(std::fabs(cameraProjection._22),.1f,20.f,1.f));
        const float adaptive[]={pixelSpan, distance, 0.f, 0.f};
        SH_SET(SetPixelShaderConstantF(11,adaptive,1));
        SH_SET(SetScissorRect(&rect)); SH_SET(SetPixelShaderConstantF(4,center,1)); SH_SET(SetPixelShaderConstantF(5,axes,3)); SH_SET(SetPixelShaderConstantF(8,params,1));
        SH_SET(DrawPrimitiveUP(D3DPT_TRIANGLESTRIP,2,quad,sizeof(Vertex))); if(ready) { ++drawn; if(distance<nearestDrawn) nearestDrawn=distance; if(distance>farthestDrawn) farthestDrawn=distance; }
    }
#undef SH_SET
    const HRESULT drawHr=hr;
    bool restored=SUCCEEDED(dev->SetTexture(0,nullptr));
    restored=SUCCEEDED(dev->SetTexture(1,nullptr))&&restored;
    if(detached) restored=SUCCEEDED(dev->SetDepthStencilSurface(bound))&&restored;
    restored=SUCCEEDED(state->Apply())&&restored;
    restored=SUCCEEDED(dev->SetViewport(&vp))&&restored;
    restored=SUCCEEDED(dev->SetScissorRect(&scissor))&&restored;
    Release(bound); Release(state);
    if(ready&&restored&&drawn) { rendered=frame; renderedCount=count; }
    auto now=GetTickCount64();
    if(debug&&now>=nextReport) { nextReport=now+1500; PlusDebug::Log(PlusDebug::Core,PlusDebug::Info,"[TrafficShadows] frame=%u epoch=%u calls=%u accepted=%u rejected=%u queued=%u drawn=%u ready=%d restored=%d hr=0x%08X",frame,epoch,calls,accepted,rejected,count,drawn,int(ready),int(restored),unsigned(drawHr));
        PlusDebug::Log(PlusDebug::Core,PlusDebug::Info,"[TrafficShadows] distance near=%.1f far=%.1f max=%.1f fade=%.1f boundsSkipped=%u",drawn?nearestDrawn:0.f,farthestDrawn,maxDistance,fadeDistance,boundsSkipped);
        PlusDebug::Log(PlusDebug::Core,PlusDebug::Info,"[TrafficShadows] dimensions auto=%u fallback=%u matrixRejected=%u cameraRejected=%u distanceRejected=%u firstSize=%.3fx%.3f centerZ=%.3f",autoSized,fallbackSized,invalidMatrix,mismatchedCamera,outsideDistance,sizes[0].width*2.f,sizes[0].length*2.f,sizes[0].centerZ); }
}
