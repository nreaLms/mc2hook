#pragma once
#include <d3d9.h>
struct BoostVignette {
    static void Install(); // configuration only; shares MotionBlur's PreHUD hook
    static bool Enabled();
    static void Render(IDirect3DDevice9* dev);
    static void Reset();
};
