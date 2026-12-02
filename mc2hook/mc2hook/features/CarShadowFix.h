#pragma once
#include <d3d9.h>
struct CarShadowFixHandler { static void Install(); };
namespace CarShadowFix {
    bool WantsDepth();
    bool Capture(IDirect3DDevice9* dev, unsigned frame, unsigned epoch, float width, float length);
    void Render(IDirect3DDevice9* dev, IDirect3DTexture9* depth, IDirect3DSurface9* depthSurface,
        IDirect3DTexture9* mask, unsigned frame, unsigned epoch, const float* invVP);
    void Reset();
}
namespace ShadowDepthBridge {
    bool Capture(IDirect3DDevice9* dev);
}
