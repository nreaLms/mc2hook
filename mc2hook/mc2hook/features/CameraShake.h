#pragma once
#include <cstdint>
class Matrix34;
struct Vector3;
class CameraShake {
public:
    static void Install(); // configuration only; OrbitCamera owns the native hooks
    static bool Enabled();
    static void Reset();
    static Matrix34 Apply(const Matrix34& base, uintptr_t sim, const Vector3& velocity, float dt, bool orbitActive);
    static bool GetMatrices(Matrix34& base, Matrix34& shaken);
};
