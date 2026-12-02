#pragma once
namespace AnimationFix { void Install(); }
struct AnimationFixHandler { static void Install() { AnimationFix::Install(); } };
