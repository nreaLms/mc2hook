#include "ShaderManager.h"
#include "PlusDebug.h"
#include <windows.h>
#include "ShaderBytecode.h"
namespace ShaderManager {
HRESULT Create(IDirect3DDevice9* device, Id id, IDirect3DPixelShader9** out) {
    if (!device || !out || *out) return E_INVALIDARG;
    const DWORD* code=nullptr;
    const char* name=nullptr;
    switch(id) {
        case Id::VehicleMask: code=g_VehicleMask; name="VehicleMask"; break;
        case Id::MotionBlur: code=g_MotionBlur; name="MotionBlur"; break;
        case Id::CarShadow: code=g_CarShadow; name="CarShadowFix"; break;
        case Id::TrafficShadow: code=g_TrafficShadow; name="TrafficShadow"; break;
        case Id::ContactAO: code=g_CSMain; name="ContactAO"; break;
        case Id::ContactBlur: code=g_CSBlur; name="ContactBlur"; break;
        case Id::ContactCompose: code=g_CSCompose; name="ContactCompose"; break;
        default: return E_INVALIDARG;
    }
    LARGE_INTEGER start={}, end={}, freq={};
    const bool timed=QueryPerformanceFrequency(&freq)&&freq.QuadPart>0&&QueryPerformanceCounter(&start);
    HRESULT hr=device->CreatePixelShader(code,out);
    double ms=-1.0;
    if(timed&&QueryPerformanceCounter(&end)) ms=1000.0*double(end.QuadPart-start.QuadPart)/double(freq.QuadPart);
    PlusDebug::Log(PlusDebug::Core,SUCCEEDED(hr)?PlusDebug::Info:PlusDebug::Warning,
        "[ShaderManager] %s precompiled HR=0x%08X create_ms=%.3f",name,unsigned(hr),ms);
    return hr;
}
}
