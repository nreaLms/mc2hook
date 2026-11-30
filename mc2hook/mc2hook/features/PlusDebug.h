#pragma once
namespace PlusDebug {
    enum Channel { Core, Orbit, Trails, Speed, Landing, Boost, Burnout, Collision, Blur, Fov, Vignette, Exhaust, Count };
    enum Level { Error, Warning, Info, Verbose };
    enum StageId { Idle, OrbitUpdate, ShakeUpdate, NativeCameraCall, SecondaryCamera, Sky, TrailNative, TrailRender, LandingRead, BoostRead, BurnoutRead, CollisionUpdate, ShakeMatrix, BlurRender, FovProjection, VignetteRender, ExhaustRender };
    void Install();
    bool Enabled(Channel channel, Level level);
    void Log(Channel channel, Level level, const char* format, ...);
    void Stage(StageId stage);
    struct Scope { StageId prior; explicit Scope(StageId stage); ~Scope(); };
}

struct PlusDebugHandler { static void Install() { PlusDebug::Install(); } };
