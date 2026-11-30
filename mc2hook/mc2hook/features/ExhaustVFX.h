#pragma once

class ExhaustVFX {
public:
    static void Install(); // configuration only; shares the native glow render call
    static bool Enabled();
    static void Render(int mode);
};
