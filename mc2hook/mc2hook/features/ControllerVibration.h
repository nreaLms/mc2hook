#pragma once
#include <cstdint>
struct Vector3;
namespace ControllerVibration {
    bool Enabled();
    void Update(uintptr_t sim, const Vector3& velocity);
    void Reset();
}
