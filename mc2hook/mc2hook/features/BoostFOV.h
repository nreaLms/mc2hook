#pragma once
struct BoostFOV {
    static void Install();
    static float Compose(const void* trackedCar, float baseFov, float nativeFov);
};
