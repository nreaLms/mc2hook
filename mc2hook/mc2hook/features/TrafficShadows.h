#pragma once
#include <d3d9.h>
namespace TrafficShadows {
    void Install();
    bool WantsDepth();
    void Reset();
    void Report(unsigned frame, unsigned epoch, const char* reason);
    void Capture(const D3DMATRIX& world, const D3DMATRIX& view, const D3DMATRIX& projection, unsigned frame, unsigned epoch);
    bool GetViewProjection(unsigned frame, unsigned epoch, D3DMATRIX& view, D3DMATRIX& projection);
    void Render(IDirect3DDevice9* dev, IDirect3DTexture9* depth, IDirect3DSurface9* depthSurface, IDirect3DTexture9* mask, unsigned frame, unsigned epoch, const float* invVP, const D3DMATRIX& vp);
}
namespace TrafficShadowBridge { void Capture(IDirect3DDevice9* dev); }
