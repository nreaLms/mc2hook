#pragma once
#include <d3d9.h>
namespace ShaderManager {
    enum class Id { VehicleMask, MotionBlur, CarShadow, ContactAO, ContactBlur, ContactCompose, TrafficShadow };
    // Caller owns the returned COM reference and releases it on reset/device change.
    // Must run on the device's render thread; out must point to a null pointer.
    HRESULT Create(IDirect3DDevice9* device, Id id, IDirect3DPixelShader9** out);
}
