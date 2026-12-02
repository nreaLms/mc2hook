#include "PlusDebug.h"
#include "CameraShake.h"
#include "PlusConfig.h"
#include <mc2hook/mc2hook.h>
#include <age/vector/matrix34.h>
#include <mccar/carsim.h>
#include <age/vehicle/nitro.h>
#include <age/vehicle/carSSTurbo.h>
#include <veh_dyna/wheel.h>
#include <Windows.h>
#include <cmath>
#include <cstring>

namespace {
    bool landingEnabled = false, landingDebug = false;
    float landingIntensity = 0.8f, landingDuration = 0.24f;
    float landingAir = 0.0f, landingDown = 0.0f;
    float landingAge = 0.0f, landingStrength = 0.0f;
    bool landingWasGrounded = false, landingReady = false;
    bool boostShakeEnabled = false, boostWasActive = false;
    bool nitroWasActive = false, sstWasActive = false;
    const vehNitro* previousNitro = nullptr;
    unsigned short previousNitroCharges = 0;
    float boostFrequency = 13.0f;
    float boostIntensity = 1.0f, boostKickIntensity = 2.5f, boostKickDuration = 0.30f;
    float boostShakeWeight = 0.0f, boostKickAge = 1.0f, boostShakeTime = 0.0f;
    bool burnoutEnabled = false;
    float burnoutIntensity = 0.35f, burnoutFrequency = 16.0f, burnoutSmoothing = 12.0f;
    float burnoutWeight = 0.0f, burnoutPhase = 0.0f;
    float burnoutFadeIn = 0.8f, burnoutFadeOut = 0.25f, burnoutEnvelope = 0.0f;
    bool collisionEnabled = false, collisionDebug = false;
    float collisionMinImpact = 3.0f, collisionMaxImpact = 25.0f;
    float collisionIntensity = 2.0f, collisionDuration = 0.30f, collisionCooldown = 0.12f;
    bool collisionReady = false;
    Vector3 collisionPreviousVelocity(0.0f, 0.0f, 0.0f);
    Vector3 collisionDirection(0.0f, 0.0f, 0.0f);
    float collisionAge = 0.0f, collisionStrength = 0.0f, collisionLockout = 0.0f;
    bool shakeEnabled = false;
    float shakeMinSpeed = 100.0f, shakeMaxSpeed = 280.0f;
    float shakeIntensity = 0.15f, shakeFrequency = 12.0f, shakeSmoothing = 5.0f;
    float shakeTime = 0.0f, shakeAmount = 0.0f;
    const mcCarSim* shakeLastCar = nullptr;
    bool shakeActive = false;
    Matrix34 shakeMatrix = Matrix34::I;
    Matrix34 shakeBaseMatrix = Matrix34::I;
    float OrbitClamp(float x, float lo, float hi) {
        return x < lo ? lo : (x > hi ? hi : x);
    }
    Vector3 RotateVector(const Vector3& v, const Vector3& axis, float angle) {
        const float c = cosf(angle), s = sinf(angle), t = 1.0f - c;
        const float d = axis.X*v.X + axis.Y*v.Y + axis.Z*v.Z;
        return Vector3(
            c*v.X + s*(axis.Y*v.Z-axis.Z*v.Y) + t*d*axis.X,
            c*v.Y + s*(axis.Z*v.X-axis.X*v.Z) + t*d*axis.Y,
            c*v.Z + s*(axis.X*v.Y-axis.Y*v.X) + t*d*axis.Z);
    }
    void LandingDiagnostic(const char* stage, mcCarSim* sim = nullptr, float distanceSq = 0.0f, float dt = 0.0f) {
        if (!landingDebug) return;
        static ULONGLONG last = 0;
        const ULONGLONG now = GetTickCount64();
        if (last && now - last < 750) return;
        last = now;
        hook_output("[LandingShake] stage=%s enabled=%d wheels=%d distanceSq=%.2f dt=%.5f", stage, int(landingEnabled), sim ? int(sim->m_NumWheels) : -1, distanceSq, dt);
    }
    void ResetShake() {
        shakeActive = false;
        shakeTime = shakeAmount = 0.0f;
        shakeLastCar = nullptr;
        burnoutWeight = burnoutPhase = burnoutEnvelope = 0.0f;
        boostWasActive = false;
        nitroWasActive = sstWasActive = false;
        previousNitro = nullptr;
        previousNitroCharges = 0;
        boostShakeWeight = boostShakeTime = 0.0f;
        boostKickAge = boostKickDuration;
        landingAir = landingDown = landingAge = landingStrength = 0.0f;
        landingWasGrounded = landingReady = false;
        collisionReady = false;
        collisionPreviousVelocity.Set(0.0f, 0.0f, 0.0f);
        collisionDirection.Set(0.0f, 0.0f, 0.0f);
        collisionAge = collisionStrength = collisionLockout = 0.0f;
    }
    // Require a genuine airborne interval and downward speed before touchdown.
    float UpdateLanding(mcCarSim* sim, float vy, float dt) {
        if (!landingEnabled || !std::isfinite(vy) || sim->m_NumWheels < 1 || sim->m_NumWheels > 4) {
            LandingDiagnostic("invalid landing input", sim, 0.0f, dt);
            landingReady = false;
            landingAir = landingDown = landingStrength = 0.0f;
            return 0.0f;
        }
        bool grounded = false;
        unsigned groundMask = 0;
        for (int i = 0; i < sim->m_NumWheels; ++i) {
            if (!sim->m_Wheels[i]) { LandingDiagnostic("null wheel", sim, 0.0f, dt); landingReady = false; landingAir = landingDown = landingStrength = 0.0f; return 0.0f; }
            if (sim->m_Wheels[i]->m_OnGround) groundMask |= (1u << i);
            grounded = groundMask != 0;
        }
        if (landingDebug) {
            static ULONGLONG last = 0;
            const ULONGLONG now = GetTickCount64();
            if (!last || now-last >= 500 || (landingReady && grounded != landingWasGrounded)) {
                last = now;
                hook_output("[LandingShake] ground=%d mask=0x%X wheels=%d vy=%.2f air=%.3f peakDown=%.2f strength=%.3f remaining=%.3f dt=%.5f", int(grounded), groundMask, int(sim->m_NumWheels), vy, landingAir, landingDown, landingStrength, landingStrength > 0.0f ? OrbitClamp(landingDuration-landingAge,0.0f,landingDuration) : 0.0f, dt);
            }
        }
        if (!landingReady) {
            landingReady = true;
            landingWasGrounded = grounded;
            landingAir = landingDown = landingStrength = 0.0f;
            return 0.0f;
        }
        if (!grounded) {
            if (landingWasGrounded) { landingAir = landingDown = 0.0f; }
            landingAir += dt;
            const float down = OrbitClamp(-vy, 0.0f, 30.0f);
            if (down > landingDown) landingDown = down;
        } else if (!landingWasGrounded) {
            const bool trigger = landingAir >= 0.08f && landingDown >= 1.5f;
            if (landingDebug) hook_output("[LandingShake] touchdown: air=%.3fs peakDown=%.2f m/s trigger=%d", landingAir, landingDown, int(trigger));
            if (trigger) {
                PlusDebug::Log(PlusDebug::Landing,PlusDebug::Info,"Touchdown air=%.3f peakDown=%.2f",landingAir,landingDown);
                landingStrength = OrbitClamp(landingDown / 8.0f, 0.25f, 1.0f);
                landingAge = 0.0f;
            }
            landingAir = landingDown = 0.0f;
        }
        landingWasGrounded = grounded;
        if (landingStrength <= 0.0f) return 0.0f;
        landingAge += dt;
        const float t = landingAge / landingDuration;
        if (t >= 1.0f) { landingStrength = 0.0f; return 0.0f; }
        const float envelope = 1.0f - t;
        return landingIntensity * landingStrength * envelope * sinf(t * 6.28318530718f) * 0.01745329252f;
    }
    // Native burnout charging state, not generic wheel slip or boost release.
    void UpdateBurnout(const mcCarSim* sim, float dt, float& yaw, float& pitch) {
        yaw = pitch = 0.0f;
        if (!burnoutEnabled) return;
        const float charge = std::isfinite(sim->m_BurnoutValue)
            ? OrbitClamp(sim->m_BurnoutValue, 0.0f, 1.0f) : 0.0f;
        const bool charging = sim->m_BurnoutCharging != 0;
        burnoutEnvelope = OrbitClamp(burnoutEnvelope + (charging ? dt / burnoutFadeIn : -dt / burnoutFadeOut), 0.0f, 1.0f);
        // Smoothstep envelope: zero slope at the beginning and end of the ramp.
        const float envelope = burnoutEnvelope * burnoutEnvelope * (3.0f - 2.0f * burnoutEnvelope);
        if (charging) {
            const float target = 0.4f + 0.6f * charge;
            burnoutWeight += (target - burnoutWeight) * (1.0f - expf(-burnoutSmoothing * dt));
        }
        if (burnoutEnvelope <= 0.0f) { burnoutWeight = 0.0f; burnoutPhase = 0.0f; return; }
        burnoutPhase = fmodf(burnoutPhase + dt * burnoutFrequency * 6.28318530718f, 12.56637061436f);
        const float amp = burnoutIntensity * burnoutWeight * envelope * 0.01745329252f;
        yaw = amp * (0.65f * sinf(burnoutPhase) + 0.35f * sinf(1.5f * burnoutPhase));
        pitch = amp * (0.65f * cosf(burnoutPhase) + 0.35f * sinf(0.5f * burnoutPhase));
    }
    // Estimate a horizontal impact from consecutive native world velocities.
    // This is a kinematic detector, not a native collision event callback.
    void UpdateCollision(const Matrix34& camera, const Vector3& velocity, float dt,
        bool landingInProgress, float& yaw, float& pitch) {
        yaw = pitch = 0.0f;
        if (!collisionEnabled) return;
        if (!std::isfinite(velocity.X) || !std::isfinite(velocity.Y) || !std::isfinite(velocity.Z)) {
            collisionReady = false;
            collisionStrength = collisionLockout = 0.0f;
            return;
        }
        if (!collisionReady) {
            collisionPreviousVelocity = velocity;
            collisionReady = true;
            return;
        }
        collisionLockout = OrbitClamp(collisionLockout - dt, 0.0f, collisionCooldown);
        const float dx = velocity.X - collisionPreviousVelocity.X;
        const float dz = velocity.Z - collisionPreviousVelocity.Z;
        const float dy = velocity.Y - collisionPreviousVelocity.Y;
        collisionPreviousVelocity = velocity;
        const float impact = sqrtf(dx * dx + dz * dz);
        // LandingShake already handles vertical touchdowns; reject a mixed impact
        // only if vertical motion dominates while a landing impulse is active.
        const bool landingDominates = landingInProgress && fabsf(dy) > impact;
        if (std::isfinite(impact) && impact >= collisionMinImpact && !landingDominates) {
            const float strength = OrbitClamp(impact / collisionMaxImpact, 0.0f, 1.0f);
            // Avoid restarting the same contact on successive physics samples.
            // A distinctly stronger impact may interrupt an existing one.
            const float remaining = collisionStrength * OrbitClamp(1.0f - collisionAge / collisionDuration, 0.0f, 1.0f);
            if (collisionLockout <= 0.0f || strength > remaining + 0.25f) {
                collisionDirection.Set(-dx / impact, 0.0f, -dz / impact);
                collisionStrength = strength;
                collisionAge = 0.0f;
                collisionLockout = collisionCooldown;
                PlusDebug::Log(PlusDebug::Collision,PlusDebug::Info,"impact=%.2f dx=%.2f dy=%.2f dz=%.2f strength=%.3f dt=%.5f",impact,dx,dy,dz,strength,dt);
                if (collisionDebug) hook_output("[CollisionShake] impact=%.2f m/s dx=%.2f dy=%.2f dz=%.2f strength=%.3f dt=%.5f\n", impact, dx, dy, dz, strength, dt);
            }
        } else if (collisionDebug && std::isfinite(impact) && impact >= collisionMinImpact && landingDominates) {
            hook_output("[CollisionShake] suppressed landing: horizontal=%.2f vertical=%.2f\n", impact, dy);
        }
        if (collisionStrength <= 0.0f) return;
        // Sample at the middle of the frame interval for a fast initial kick.
        const float t = OrbitClamp((collisionAge + 0.5f * dt) / collisionDuration, 0.0f, 1.0f);
        collisionAge += dt;
        const float decay = 1.0f - t;
        const float wave = 1.65f * sinf(6.28318530718f * t) * decay * decay;
        const float amp = collisionIntensity * collisionStrength * wave * 0.01745329252f;
        // Reproject the world-space impact direction into the current camera,
        // so orbit movement does not rotate the physical direction of the hit.
        const Vector3 right = camera.GetRow(0);
        const Vector3 forward = camera.GetRow(2);
        yaw = amp * OrbitClamp(collisionDirection.X * right.X + collisionDirection.Z * right.Z, -1.0f, 1.0f);
        pitch = amp * OrbitClamp(collisionDirection.X * forward.X + collisionDirection.Z * forward.Z, -1.0f, 1.0f);
        if (collisionAge >= collisionDuration) collisionStrength = 0.0f;
    }
    // Rotate a copy of the final camera, leaving its collision-tested position intact.
    void UpdateShake(const Matrix34& original, mcCarSim* sim, const Vector3& velocity, float dt, bool orbitActive) {
        shakeActive = false;
        if ((!shakeEnabled && !landingEnabled && !boostShakeEnabled && !burnoutEnabled && !collisionEnabled) || !sim) { ResetShake(); return; }
        if (sim != shakeLastCar) { ResetShake(); shakeLastCar = sim; }
        const float speed = sqrtf(velocity.X * velocity.X + velocity.Z * velocity.Z) * 3.6f;
        if (!std::isfinite(speed) || !std::isfinite(dt) || dt <= 0.0f) { ResetShake(); return; }
        float landingPitch; { PlusDebug::Scope scope(PlusDebug::LandingRead); landingPitch = UpdateLanding(sim, velocity.Y, dt); }
        if (landingDebug && fabsf(landingPitch) > 0.000001f) {
            static ULONGLONG lastPitch = 0;
            const ULONGLONG now = GetTickCount64();
            if (!lastPitch || now-lastPitch >= 100) {
                lastPitch = now;
                hook_output("[LandingShake] applied pitch=%.3f deg remaining=%.3f", landingPitch * 57.2957795f, OrbitClamp(landingDuration-landingAge,0.0f,landingDuration));
            }
        }
        float t = shakeEnabled ? OrbitClamp((speed - shakeMinSpeed) / (shakeMaxSpeed - shakeMinSpeed), 0.0f, 1.0f) : 0.0f;
        t = t * t * (3.0f - 2.0f * t);
        shakeAmount += (t - shakeAmount) * (1.0f - expf(-shakeSmoothing * dt));
        shakeTime = fmodf(shakeTime + dt * shakeFrequency * 6.28318530718f, 628.318530718f);
        if (shakeAmount < 0.0001f) shakeAmount = 0.0f;
        float boostYaw = 0.0f, boostPitch = 0.0f;
        if (boostShakeEnabled) {
            PlusDebug::Scope scope(PlusDebug::BoostRead);
            const auto* nitro = sim->m_Nitro;
            const bool nitroActive = nitro && ((static_cast<unsigned>(nitro->dword_40) & 0xffu) != 0);
            const bool sstActive = sim->m_SSTurbo && ((static_cast<unsigned>(sim->m_SSTurbo->dword_70) & 0xffu) != 0);
            unsigned short charges = 0;
            // Native Nitro activation consumes the 16-bit charge counter at +0x0e.
            // This is the upper half of the SDK's m_NitrosMax field at +0x0c.
            if (nitro) std::memcpy(&charges, reinterpret_cast<const unsigned char*>(&nitro->m_NitrosMax) + 2, sizeof(charges));
            const bool consumed = nitro && nitro == previousNitro && charges < previousNitroCharges;
            const bool nitroStart = nitroActive && (!nitroWasActive || nitro != previousNitro);
            const bool sstStart = sstActive && !sstWasActive;
            const bool active = !orbitActive && (nitroActive || sstActive);
            if (!orbitActive && (consumed || nitroStart || sstStart || (active && !boostWasActive))) {
                boostKickAge = 0.0f;
                PlusDebug::Log(PlusDebug::Boost,PlusDebug::Info,"kick: nitroStart=%d sstStart=%d consumed=%d charges=%u previous=%u",int(nitroStart),int(sstStart),int(consumed),static_cast<unsigned>(charges),static_cast<unsigned>(previousNitroCharges));
            }
            if(active != boostWasActive) PlusDebug::Log(PlusDebug::Boost,PlusDebug::Info,"active=%d",int(active));
            previousNitro = nitro;
            previousNitroCharges = charges;
            nitroWasActive = nitroActive;
            sstWasActive = sstActive;
            boostWasActive = active;
            boostShakeWeight += ((active ? 1.0f : 0.0f) - boostShakeWeight) * (1.0f - expf(-(active ? 14.0f : 7.0f) * dt));
            if (boostShakeWeight < 0.0001f) boostShakeWeight = 0.0f;
            boostKickAge = OrbitClamp(boostKickAge + dt, 0.0f, boostKickDuration);
            const float kickT = boostKickAge / boostKickDuration;
            const float kick = kickT < 1.0f ? boostKickIntensity * sinf(3.14159265f * kickT) * sinf(3.14159265f * kickT) : 0.0f;
            boostShakeTime = fmodf(boostShakeTime + dt * (boostFrequency / 13.0f) * 6.28318530718f, 6.28318530718f);
            const float amp = (boostIntensity * boostShakeWeight + kick) * 0.01745329252f;
            boostYaw = amp * (0.55f * sinf(boostShakeTime * 11.0f) + 0.30f * sinf(boostShakeTime * 7.0f));
            boostPitch = amp * (0.65f * sinf(boostShakeTime * 13.0f) + 0.35f * sinf(boostShakeTime * 9.0f));
        }
        float burnoutYaw = 0.0f, burnoutPitch = 0.0f;
        { PlusDebug::Scope scope(PlusDebug::BurnoutRead); UpdateBurnout(sim, dt, burnoutYaw, burnoutPitch); }
        float collisionYaw = 0.0f, collisionPitch = 0.0f;
        { PlusDebug::Scope scope(PlusDebug::CollisionUpdate); UpdateCollision(original, velocity, dt, landingStrength > 0.0f, collisionYaw, collisionPitch); }
        static ULONGLONG lastSample=0; const auto tick=GetTickCount64();
        if ((PlusDebug::Enabled(PlusDebug::Speed,PlusDebug::Verbose)||PlusDebug::Enabled(PlusDebug::Burnout,PlusDebug::Verbose)||PlusDebug::Enabled(PlusDebug::Collision,PlusDebug::Verbose)) && tick-lastSample>=500) {
            lastSample=tick;
            PlusDebug::Log(PlusDebug::Speed,PlusDebug::Verbose,"speed=%.2f weight=%.3f dt=%.5f",speed,shakeAmount,dt);
            PlusDebug::Log(PlusDebug::Burnout,PlusDebug::Verbose,"envelope=%.3f weight=%.3f",burnoutEnvelope,burnoutWeight);
            PlusDebug::Log(PlusDebug::Collision,PlusDebug::Verbose,"velocity=(%.2f,%.2f,%.2f) strength=%.3f age=%.3f dt=%.5f",velocity.X,velocity.Y,velocity.Z,collisionStrength,collisionAge,dt);
        }
        if (shakeAmount == 0.0f && fabsf(landingPitch) < 0.000001f && fabsf(boostYaw) < 0.000001f && fabsf(boostPitch) < 0.000001f && fabsf(burnoutYaw) < 0.000001f && fabsf(burnoutPitch) < 0.000001f && fabsf(collisionYaw) < 0.000001f && fabsf(collisionPitch) < 0.000001f) return;
        PlusDebug::Scope scope(PlusDebug::ShakeMatrix);
        shakeBaseMatrix = original;
        shakeMatrix = shakeBaseMatrix;
        Vector3 position = shakeMatrix.GetRow(3);
        float amplitude = shakeIntensity * shakeAmount * 0.01745329252f;
        // Continuous blended waves, no random jumps or position changes.
        float yaw = amplitude * (0.65f * sinf(shakeTime * 0.73f) + 0.35f * sinf(shakeTime * 1.31f)) + boostYaw + burnoutYaw + collisionYaw;
        float pitch = amplitude * (0.65f * sinf(shakeTime) + 0.35f * sinf(shakeTime * 1.57f)) + landingPitch + boostPitch + burnoutPitch + collisionPitch;
        const float limit = 5.0f * 0.01745329252f;
        yaw = OrbitClamp(yaw, -limit, limit);
        pitch = OrbitClamp(pitch, -limit, limit);
        const Vector3 up = shakeMatrix.GetRow(1);
        for (int i=0; i<3; ++i) shakeMatrix.SetRow(i, RotateVector(shakeMatrix.GetRow(i), up, yaw));
        const Vector3 right = shakeMatrix.GetRow(0);
        for (int i=0; i<3; ++i) shakeMatrix.SetRow(i, RotateVector(shakeMatrix.GetRow(i), right, pitch));
        shakeMatrix.SetRow(3, position);
        shakeActive = true;
    }

 }
static void ReloadShakeSettings() {
    static unsigned seen=~0u;
    const unsigned generation=PlusConfig::Generation();
    if(seen==generation)return;
    const bool first=seen==~0u; seen=generation;
    const float oldKickDuration=boostKickDuration;
        landingEnabled = PlusConfig::GetBool("LandingShake", "EnableLandingShake", false);
        landingDebug = PlusConfig::GetBool("LandingShake", "Debug", false);

        landingIntensity = OrbitClamp(PlusConfig::GetFloat("LandingShake", "Intensity", 0.8f), 0.0f, 5.0f);
        landingDuration = OrbitClamp(PlusConfig::GetFloat("LandingShake", "Duration", 0.24f), 0.10f, 0.80f);
        hook_output("[LandingShake] v0.5.2b enabled=%d debug=%d intensity=%.2f duration=%.2f", int(landingEnabled), int(landingDebug), landingIntensity, landingDuration);
        boostShakeEnabled = PlusConfig::GetBool("BoostShake", "EnableBoostShake", false);
        boostIntensity = PlusConfig::GetFloat("BoostShake", "Intensity", 1.0f);
        boostFrequency = PlusConfig::GetFloat("BoostShake", "Frequency", 13.0f);
        boostFrequency = std::isfinite(boostFrequency) ? OrbitClamp(boostFrequency, 0.1f, 20.0f) : 13.0f;
        boostKickIntensity = PlusConfig::GetFloat("BoostShake", "KickIntensity", 2.5f);
        boostKickDuration = PlusConfig::GetFloat("BoostShake", "KickDuration", 0.30f);
        boostIntensity = std::isfinite(boostIntensity) ? OrbitClamp(boostIntensity, 0.0f, 3.0f) : 1.0f;
        boostKickIntensity = std::isfinite(boostKickIntensity) ? OrbitClamp(boostKickIntensity, 0.0f, 5.0f) : 2.5f;
        boostKickDuration = std::isfinite(boostKickDuration) ? OrbitClamp(boostKickDuration, 0.10f, 1.0f) : 0.30f;
        if(first || boostKickAge >= oldKickDuration) boostKickAge = boostKickDuration;
        shakeEnabled = PlusConfig::GetBool("SpeedShake", "EnableSpeedShake", false);
        shakeMinSpeed = OrbitClamp(PlusConfig::GetFloat("SpeedShake", "MinSpeed", 100.0f), 0.0f, 999.0f);
        shakeMaxSpeed = OrbitClamp(PlusConfig::GetFloat("SpeedShake", "MaxSpeed", 250.0f), shakeMinSpeed + 1.0f, 1000.0f);
        shakeIntensity = OrbitClamp(PlusConfig::GetFloat("SpeedShake", "Intensity", 0.09f), 0.0f, 3.0f);
        shakeFrequency = OrbitClamp(PlusConfig::GetFloat("SpeedShake", "Frequency", 12.0f), 0.1f, 20.0f);
        shakeSmoothing = OrbitClamp(PlusConfig::GetFloat("SpeedShake", "Smoothing", 3.0f), 0.1f, 30.0f);

    burnoutEnabled = PlusConfig::GetBool("BurnoutShake", "EnableBurnoutShake", false);
    burnoutIntensity = PlusConfig::GetFloat("BurnoutShake", "Intensity", 0.35f);
    burnoutFrequency = PlusConfig::GetFloat("BurnoutShake", "Frequency", 16.0f);
    burnoutSmoothing = PlusConfig::GetFloat("BurnoutShake", "Smoothing", 12.0f);
    burnoutIntensity = std::isfinite(burnoutIntensity) ? OrbitClamp(burnoutIntensity, 0.0f, 3.0f) : 0.35f;
    burnoutFrequency = std::isfinite(burnoutFrequency) ? OrbitClamp(burnoutFrequency, 0.1f, 20.0f) : 16.0f;
    burnoutSmoothing = std::isfinite(burnoutSmoothing) ? OrbitClamp(burnoutSmoothing, 0.1f, 30.0f) : 12.0f;
    burnoutFadeIn = PlusConfig::GetFloat("BurnoutShake", "FadeIn", 0.8f);
    burnoutFadeOut = PlusConfig::GetFloat("BurnoutShake", "FadeOut", 0.25f);
    burnoutFadeIn = std::isfinite(burnoutFadeIn) ? OrbitClamp(burnoutFadeIn, 0.01f, 5.0f) : 0.8f;
    burnoutFadeOut = std::isfinite(burnoutFadeOut) ? OrbitClamp(burnoutFadeOut, 0.01f, 5.0f) : 0.25f;
    collisionEnabled = PlusConfig::GetBool("CollisionShake", "EnableCollisionShake", false);
    collisionDebug = PlusConfig::GetBool("CollisionShake", "Debug", false);
    collisionMinImpact = PlusConfig::GetFloat("CollisionShake", "MinImpact", 3.0f);
    collisionMaxImpact = PlusConfig::GetFloat("CollisionShake", "MaxImpact", 25.0f);
    collisionIntensity = PlusConfig::GetFloat("CollisionShake", "Intensity", 2.0f);
    collisionDuration = PlusConfig::GetFloat("CollisionShake", "Duration", 0.30f);
    collisionCooldown = PlusConfig::GetFloat("CollisionShake", "Cooldown", 0.12f);
    collisionMinImpact = std::isfinite(collisionMinImpact) ? OrbitClamp(collisionMinImpact, 0.1f, 100.0f) : 3.0f;
    collisionMaxImpact = std::isfinite(collisionMaxImpact) ? OrbitClamp(collisionMaxImpact, collisionMinImpact + 0.1f, 200.0f) : OrbitClamp(25.0f, collisionMinImpact + 0.1f, 200.0f);
    collisionIntensity = std::isfinite(collisionIntensity) ? OrbitClamp(collisionIntensity, 0.0f, 5.0f) : 2.0f;
    collisionDuration = std::isfinite(collisionDuration) ? OrbitClamp(collisionDuration, 0.05f, 2.0f) : 0.30f;
    collisionCooldown = std::isfinite(collisionCooldown) ? OrbitClamp(collisionCooldown, 0.0f, 2.0f) : 0.12f;
    PlusDebug::Log(PlusDebug::Core,PlusDebug::Info,"Shake configuration: speed=%d landing=%d boost=%d burnout=%d collision=%d",int(shakeEnabled),int(landingEnabled),int(boostShakeEnabled),int(burnoutEnabled),int(collisionEnabled));
    hook_output("[CameraShake] Speed=%d Landing=%d Boost=%d Burnout=%d Collision=%d (shared camera pipeline)\n", int(shakeEnabled), int(landingEnabled), int(boostShakeEnabled), int(burnoutEnabled), int(collisionEnabled));
    if (collisionEnabled) hook_output("[CollisionShake] velocity-delta detector min=%.2f max=%.2f intensity=%.2f duration=%.2f cooldown=%.2f debug=%d\n", collisionMinImpact, collisionMaxImpact, collisionIntensity, collisionDuration, collisionCooldown, int(collisionDebug));
}
void CameraShake::Install() { ReloadShakeSettings(); }
bool CameraShake::Enabled() { ReloadShakeSettings(); return shakeEnabled || landingEnabled || boostShakeEnabled || burnoutEnabled || collisionEnabled; }
void CameraShake::Reset() { ResetShake(); }
Matrix34 CameraShake::Apply(const Matrix34& base, uintptr_t sim, const Vector3& velocity, float dt, bool orbitActive) {
    PlusDebug::Scope scope(PlusDebug::ShakeUpdate);
    UpdateShake(base, reinterpret_cast<mcCarSim*>(sim), velocity, dt, orbitActive);
    return shakeActive ? shakeMatrix : base;
}
bool CameraShake::GetMatrices(Matrix34& base, Matrix34& shaken) {
    if (!shakeActive) return false;
    base = shakeBaseMatrix; shaken = shakeMatrix; return true;
}
