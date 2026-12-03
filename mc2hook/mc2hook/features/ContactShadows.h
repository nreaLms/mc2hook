#pragma once
#include <d3d9.h>
namespace ContactShadows {
    bool WantsDepth();
    void Reset();
    void Render(IDirect3DDevice9* dev, IDirect3DTexture9* depth, IDirect3DSurface9* surface,
                unsigned frame, const float* invProjection, const D3DMATRIX& projection);
}
