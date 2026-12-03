#include "ContactShadows.h"
#include "PlusConfig.h"
#include "PlusDebug.h"
#include <windows.h>
#include "ShaderManager.h"
#include <cmath>
#include <cstring>
namespace {
    template<class T> void Release(T*& p) { if(p) { p->Release(); p=nullptr; } }
    float F(const char* key,float def,float lo,float hi) {
        float x=PlusConfig::GetFloat("ContactShadows",key,def);
        return !std::isfinite(x)?def:x<lo?lo:x>hi?hi:x;
    }
    bool enabled=false; int debug=0;
    float intensity=.45f,radius=.5f,bias=.025f,sharpness=2.f,maxDistance=80.f;
    int samples=16; float blurRadius=5.f, blurDepth=.18f;
    unsigned seen=~0u, lastFrame=~0u;
    IDirect3DPixelShader9* shader=nullptr;
    IDirect3DPixelShader9* blurShader=nullptr; IDirect3DPixelShader9* composeShader=nullptr;
    IDirect3DTexture9* ao[2]={}; IDirect3DSurface9* target[2]={};
    unsigned width=0,height=0;
    void ReleaseTargets() { for(int i=0;i<2;++i) { Release(target[i]); Release(ao[i]); } width=height=0; }
    void ReleaseShaders() { Release(shader); Release(blurShader); Release(composeShader); }
    bool EnsureTargets(IDirect3DDevice9* dev,unsigned w,unsigned h) {
        if(width==w&&height==h&&ao[0]&&ao[1]) return true;
        ReleaseTargets();
        const D3DFORMAT formats[]={D3DFMT_A16B16G16R16F,D3DFMT_A8R8G8B8};
        for(auto format:formats) {
            bool ok=true;
            for(int i=0;i<2&&ok;++i) {
                ok=SUCCEEDED(dev->CreateTexture(w,h,1,D3DUSAGE_RENDERTARGET,format,D3DPOOL_DEFAULT,&ao[i],nullptr));
                if(ok) ok=SUCCEEDED(ao[i]->GetSurfaceLevel(0,&target[i]));
            }
            if(ok) { width=w;height=h; PlusDebug::Log(PlusDebug::Core,PlusDebug::Info,"[ContactShadows] AO targets %ux%u format=%u",w,h,unsigned(format)); return true; }
            ReleaseTargets();
        }
        return false;
    }
    IDirect3DDevice9* device=nullptr;
    ULONGLONG retry=0,report=0;
    void Refresh() {
        unsigned gen=PlusConfig::Generation(); if(gen==seen) return; seen=gen;
        enabled=PlusConfig::GetBool("ContactShadows","EnableContactShadows",false);
        debug=int(F("Debug",0,0,5));
        intensity=F("Intensity",.45f,0,1); radius=F("Radius",.5f,.05f,2.f);
        bias=F("Bias",.025f,.001f,.2f); sharpness=F("Sharpness",2.f,.5f,4.f);
        maxDistance=F("MaxDistance",80.f,5.f,150.f); samples=int(F("Samples",32,8,64)); samples=(samples/8)*8;
        blurRadius=F("BlurRadius",5.f,1.f,12.f); blurDepth=F("BlurDepth",.18f,.02f,1.f);
    }
    bool Ensure(IDirect3DDevice9* dev) {
        if(device!=dev) { ReleaseShaders(); ReleaseTargets(); device=dev; retry=0; }
        if(shader&&blurShader&&composeShader) return true;
        auto now=GetTickCount64(); if(now<retry) return false; retry=now+5000;
        const auto started=GetTickCount64();
        ReleaseShaders();
        HRESULT hr=ShaderManager::Create(dev, ShaderManager::Id::ContactAO,&shader);
        if(SUCCEEDED(hr)) hr=ShaderManager::Create(dev, ShaderManager::Id::ContactBlur,&blurShader);
        if(SUCCEEDED(hr)) hr=ShaderManager::Create(dev, ShaderManager::Id::ContactCompose,&composeShader);
        if(FAILED(hr)) ReleaseShaders();
        PlusDebug::Log(PlusDebug::Core,SUCCEEDED(hr)?PlusDebug::Info:PlusDebug::Warning,"[ContactShadows] v0.7 GTAO Quality precompiled shaders HR=0x%08X create_ms=%u",unsigned(hr),unsigned(GetTickCount64()-started));
        return shader&&blurShader&&composeShader;
    }
}
bool ContactShadows::WantsDepth() { Refresh(); return enabled&&(debug||intensity>0); }
void ContactShadows::Reset() { ReleaseShaders(); ReleaseTargets(); device=nullptr; retry=0; lastFrame=~0u; }
void ContactShadows::Render(IDirect3DDevice9* dev,IDirect3DTexture9* depth,IDirect3DSurface9* surface,unsigned frame,const float* invProjection,const D3DMATRIX& projection) {
    if(lastFrame==frame||!WantsDepth()||!dev||!depth||!surface||!invProjection||!Ensure(dev)) return;
    D3DVIEWPORT9 vp={}; RECT scissor={}; D3DSURFACE_DESC dd={};
    if(FAILED(dev->GetViewport(&vp))||FAILED(dev->GetScissorRect(&scissor))||FAILED(depth->GetLevelDesc(0,&dd))||vp.X||vp.Y||vp.Width!=dd.Width||vp.Height!=dd.Height||vp.MaxZ<=vp.MinZ) return;
    IDirect3DSurface9* bound=nullptr;
    if(FAILED(dev->GetDepthStencilSurface(&bound))||bound!=surface) { Release(bound); return; }
    const bool diagnostic=debug>=2&&debug<=4;
    if(!diagnostic&&!EnsureTargets(dev,vp.Width,vp.Height)) { Release(bound); return; }
    IDirect3DSurface9* originalRT=nullptr;
    if(FAILED(dev->GetRenderTarget(0,&originalRT))||!originalRT) { Release(bound); Release(originalRT); return; }
    IDirect3DStateBlock9* state=nullptr;
    HRESULT hr=dev->CreateStateBlock(D3DSBT_ALL,&state);
    if(SUCCEEDED(hr)&&state) hr=state->Capture();
    if(FAILED(hr)||!state) { Release(bound); Release(state); Release(originalRT); return; }
    IDirect3DVertexBuffer9* stream=nullptr; UINT offset=0,stride=0;
    if(FAILED(dev->GetStreamSource(0,&stream,&offset,&stride))) { Release(bound); Release(state); Release(originalRT); return; }
    bool ready=SUCCEEDED(hr=dev->SetDepthStencilSurface(nullptr)); bool detached=ready;
#define AO_SET(call) do { if(ready) { hr=dev->call; if(FAILED(hr)) ready=false; } } while(0)
    AO_SET(SetVertexShader(nullptr)); AO_SET(SetPixelShader(shader)); AO_SET(SetFVF(D3DFVF_XYZRHW|D3DFVF_TEX1));
    AO_SET(SetRenderState(D3DRS_ZENABLE,FALSE)); AO_SET(SetRenderState(D3DRS_ZWRITEENABLE,FALSE));
    AO_SET(SetRenderState(D3DRS_ALPHABLENDENABLE,TRUE)); AO_SET(SetRenderState(D3DRS_SRCBLEND,D3DBLEND_SRCALPHA)); AO_SET(SetRenderState(D3DRS_DESTBLEND,D3DBLEND_INVSRCALPHA)); AO_SET(SetRenderState(D3DRS_BLENDOP,D3DBLENDOP_ADD));
    AO_SET(SetRenderState(D3DRS_SEPARATEALPHABLENDENABLE,FALSE)); AO_SET(SetRenderState(D3DRS_ALPHATESTENABLE,FALSE)); AO_SET(SetRenderState(D3DRS_STENCILENABLE,FALSE)); AO_SET(SetRenderState(D3DRS_SCISSORTESTENABLE,FALSE));
    AO_SET(SetRenderState(D3DRS_CULLMODE,D3DCULL_NONE)); AO_SET(SetRenderState(D3DRS_FILLMODE,D3DFILL_SOLID)); AO_SET(SetRenderState(D3DRS_FOGENABLE,FALSE)); AO_SET(SetRenderState(D3DRS_LIGHTING,FALSE)); AO_SET(SetRenderState(D3DRS_CLIPPLANEENABLE,0)); AO_SET(SetRenderState(D3DRS_COLORWRITEENABLE,7)); AO_SET(SetRenderState(D3DRS_SRGBWRITEENABLE,FALSE));
    AO_SET(SetTexture(0,depth)); AO_SET(SetSamplerState(0,D3DSAMP_ADDRESSU,D3DTADDRESS_CLAMP)); AO_SET(SetSamplerState(0,D3DSAMP_ADDRESSV,D3DTADDRESS_CLAMP)); AO_SET(SetSamplerState(0,D3DSAMP_MINFILTER,D3DTEXF_POINT)); AO_SET(SetSamplerState(0,D3DSAMP_MAGFILTER,D3DTEXF_POINT)); AO_SET(SetSamplerState(0,D3DSAMP_MIPFILTER,D3DTEXF_NONE)); AO_SET(SetSamplerState(0,D3DSAMP_SRGBTEXTURE,FALSE));
    AO_SET(SetTextureStageState(0,D3DTSS_TEXCOORDINDEX,0)); AO_SET(SetTextureStageState(0,D3DTSS_TEXTURETRANSFORMFLAGS,D3DTTFF_DISABLE));
    const float texel[]={1.f/vp.Width,1.f/vp.Height,vp.MinZ,1.f/(vp.MaxZ-vp.MinZ)};
    const float params[]={radius,bias,intensity,sharpness}; const float scale[]={projection._11,projection._22,maxDistance,float(debug)}; const float count[]={float(samples),0,0,0};
    AO_SET(SetPixelShaderConstantF(0,invProjection,4)); AO_SET(SetPixelShaderConstantF(4,texel,1)); AO_SET(SetPixelShaderConstantF(5,params,1)); AO_SET(SetPixelShaderConstantF(6,scale,1)); AO_SET(SetPixelShaderConstantF(7,count,1));
    struct Vertex {float x,y,z,rhw,u,v;}; float w=float(vp.Width)-.5f,h=float(vp.Height)-.5f;
    const Vertex quad[]={{-.5f,-.5f,0,1,0,0},{w,-.5f,0,1,1,0},{-.5f,h,0,1,0,1},{w,h,0,1,1,1}};
    const float aoGrid[]={diagnostic?texel[0]:1.f/width,diagnostic?texel[1]:1.f/height,diagnostic?float(vp.Width):float(width),diagnostic?float(vp.Height):float(height)};
    AO_SET(SetPixelShaderConstantF(9,aoGrid,1));
    if(diagnostic) {
        AO_SET(DrawPrimitiveUP(D3DPT_TRIANGLESTRIP,2,quad,sizeof(Vertex)));
    } else {
        D3DVIEWPORT9 avp=vp; avp.Width=width; avp.Height=height;
        float aw=float(width)-.5f,ah=float(height)-.5f;
        const Vertex smallQuad[]={{-.5f,-.5f,0,1,0,0},{aw,-.5f,0,1,1,0},{-.5f,ah,0,1,0,1},{aw,ah,0,1,1,1}};
        AO_SET(SetTexture(1,nullptr));
        AO_SET(SetRenderTarget(0,target[0])); AO_SET(SetViewport(&avp));
        AO_SET(SetRenderState(D3DRS_ALPHABLENDENABLE,FALSE));
        AO_SET(DrawPrimitiveUP(D3DPT_TRIANGLESTRIP,2,smallQuad,sizeof(Vertex)));
        AO_SET(SetPixelShader(blurShader));
        AO_SET(SetSamplerState(1,D3DSAMP_ADDRESSU,D3DTADDRESS_CLAMP)); AO_SET(SetSamplerState(1,D3DSAMP_ADDRESSV,D3DTADDRESS_CLAMP));
        AO_SET(SetSamplerState(1,D3DSAMP_MINFILTER,D3DTEXF_POINT)); AO_SET(SetSamplerState(1,D3DSAMP_MAGFILTER,D3DTEXF_POINT)); AO_SET(SetSamplerState(1,D3DSAMP_MIPFILTER,D3DTEXF_NONE)); AO_SET(SetSamplerState(1,D3DSAMP_SRGBTEXTURE,FALSE));
        for(int axis=0;axis<2;++axis) {
            AO_SET(SetTexture(1,nullptr)); AO_SET(SetRenderTarget(0,target[1-axis])); AO_SET(SetViewport(&avp));
            AO_SET(SetTexture(1,ao[axis]));
            const float filter[]={axis==0?1.f/width:0.f,axis==1?1.f/height:0.f,blurDepth,std::fmax(.65f,blurRadius/2.f)};
            AO_SET(SetPixelShaderConstantF(8,filter,1));
            AO_SET(DrawPrimitiveUP(D3DPT_TRIANGLESTRIP,2,smallQuad,sizeof(Vertex)));
        }
        AO_SET(SetTexture(1,nullptr)); AO_SET(SetRenderTarget(0,originalRT)); AO_SET(SetViewport(&vp));
        AO_SET(SetTexture(1,ao[0])); AO_SET(SetPixelShader(composeShader));
        AO_SET(SetRenderState(D3DRS_ALPHABLENDENABLE,TRUE));
        AO_SET(DrawPrimitiveUP(D3DPT_TRIANGLESTRIP,2,quad,sizeof(Vertex)));
    }
#undef AO_SET
    bool restored=SUCCEEDED(dev->SetTexture(0,nullptr));
    restored=SUCCEEDED(dev->SetTexture(1,nullptr))&&restored;
    restored=SUCCEEDED(dev->SetRenderTarget(0,originalRT))&&restored;
    if(detached) restored=SUCCEEDED(dev->SetDepthStencilSurface(bound))&&restored;
    restored=SUCCEEDED(state->Apply())&&restored;
    restored=SUCCEEDED(dev->SetStreamSource(0,stream,offset,stride))&&restored;
    restored=SUCCEEDED(dev->SetViewport(&vp))&&restored; restored=SUCCEEDED(dev->SetScissorRect(&scissor))&&restored;
    Release(stream); Release(state); Release(bound); Release(originalRT);
    lastFrame=frame;
    auto now=GetTickCount64(); if(now>=report) { report=now+1500; PlusDebug::Log(PlusDebug::Core,ready&&restored?PlusDebug::Info:PlusDebug::Warning,"[ContactShadows] early frame=%u samples=%d radius=%.3f ready=%d restored=%d hr=0x%08X debug=%d",frame,samples,radius,int(ready),int(restored),unsigned(hr),int(debug));
        PlusDebug::Log(PlusDebug::Core,PlusDebug::Info,"[ContactShadows] projection p11=%.6f p22=%.6f p33=%.6f p34=%.6f p43=%.6f p44=%.6f inv33=%.6f inv34=%.6f inv43=%.6f inv44=%.6f",projection._11,projection._22,projection._33,projection._34,projection._43,projection._44,invProjection[10],invProjection[11],invProjection[14],invProjection[15]); }
}
