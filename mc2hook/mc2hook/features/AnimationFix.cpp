#include "AnimationFix.h"
#include "PlusConfig.h"
#include "PlusDebug.h"
#include <mc2hook/mc2hook.h>
#include <Windows.h>
#include <cstdint>
#include <cstring>

static_assert(sizeof(void*) == 4, "AnimationFix requires Win32");
namespace {
constexpr uintptr_t kCall = 0x54229C;
constexpr uintptr_t kDecode = 0x5DDE10;
bool diagnostics = true;
unsigned long rejected = 0;

// Probe the exact input range consumed by the native decoder. No writes.
// A volatile byte probe per page plus both endpoints avoids a kernel call per bone.
bool Readable(uintptr_t p, size_t n) {
    if (p < 0x10000 || !n || n - 1 > UINTPTR_MAX - p) return false;
    __try {
        volatile unsigned char value = *reinterpret_cast<volatile unsigned char*>(p);
        const uintptr_t end = p + n - 1;
        uintptr_t next = (p | uintptr_t(4095));
        while (next < end) {
            ++next;
            value = *reinterpret_cast<volatile unsigned char*>(next);
            next |= uintptr_t(4095);
        }
        value = *reinterpret_cast<volatile unsigned char*>(end);
        (void)value;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// Guarded reads also catch inaccessible object fields.
bool ReadPtr(uintptr_t p, uintptr_t* out) {
    if (p < 0x10000 || p > UINTPTR_MAX - 3) return false;
    __try { *out = *reinterpret_cast<volatile uintptr_t*>(p); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
bool ReadCount(uintptr_t p, unsigned char* out) {
    if (p < 0x10000) return false;
    __try { *out = *reinterpret_cast<volatile unsigned char*>(p); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// Called only from the verified pedestrian update call site.
// sample is ECX; skeleton is the first stack argument; owner is EDI.
int __cdecl ValidateFrame(uintptr_t sample, uintptr_t skeleton, uintptr_t owner) {
    uintptr_t source = 0, descriptor = 0, destination = 0;
    unsigned char count = 0;
    const char* reason = nullptr;
    if (sample > UINTPTR_MAX - 4 || !ReadPtr(sample + 4, &source)) reason = "sample";
    else if (skeleton > UINTPTR_MAX - 8 || !ReadPtr(skeleton + 4, &descriptor) || !ReadCount(descriptor, &count)) reason = "descriptor";
    else if (!ReadPtr(skeleton + 8, &destination) || destination < 0x10000) reason = "destination";
    else if (!Readable(source, 6u + 6u * count)) reason = "animation_data";
    if (!reason) return 1;
    ++rejected;
    if (diagnostics && (rejected <= 32 || (rejected % 256) == 0)) {
        PlusDebug::Log(PlusDebug::Core, PlusDebug::Warning,
            "[AnimationFix] rejected=%lu reason=%s owner=%p sample=%p source=%p skeleton=%p descriptor=%p destination=%p bones=%u call=0054229C",
            rejected, reason, reinterpret_cast<void*>(owner), reinterpret_cast<void*>(sample),
            reinterpret_cast<void*>(source), reinterpret_cast<void*>(skeleton), reinterpret_cast<void*>(descriptor),
            reinterpret_cast<void*>(destination), unsigned(count));
        void* frames[12] = {};
        const USHORT n = CaptureStackBackTrace(0, 12, frames, nullptr);
        for (USHORT i = 0; i < n; ++i)
            PlusDebug::Log(PlusDebug::Core, PlusDebug::Info, "[AnimationFix] stack[%u]=%p", unsigned(i), frames[i]);
    }
    return 0;
}

// Native caller layout at 54229C is verified against the supplied executable.
// On rejection unwind just this update's saved registers and use its epilogue.
// Normal path is a tail transfer, preserving original arguments and registers.
__declspec(naked) void GuardDecode() {
    __asm {
        pushfd
        pushad
        mov eax, [esp+40]
        push edi
        push eax
        push ecx
        call ValidateFrame
        add esp, 12
        test eax, eax
        jz reject_frame
        popad
        popfd
        push 005DDE10h
        ret
    reject_frame:
        popad
        popfd
        add esp, 12
        pop ebp
        pop ebx
        pop esi
        push 00542300h
        ret
    }
}

template<size_t N> bool Matches(uintptr_t address, const unsigned char (&expected)[N]) {
    unsigned char actual[N] = {};
    SIZE_T n = 0;
    return ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(address), actual, N, &n)
        && n == N && std::memcmp(actual, expected, N) == 0;
}
}
void AnimationFix::Install() {
    static bool installed = false;
    if (installed || !PlusConfig::GetBool("AnimationFix", "EnableAnimationFix", false)) return;
    diagnostics = PlusConfig::GetBool("AnimationFix", "EnableDiagnostics", true);
    const unsigned char call[] = {0xE8,0x6F,0xBB,0x09,0x00,0x8B,0xCF};
    const unsigned char start[] = {0x83,0xEC,0x2C,0x57,0x8B,0xF9};
    const unsigned char epilogue[] = {0x5F,0x83,0xC4,0x2C,0xC3};
    const unsigned char setup[] = {0x8D,0x77,0x20,0x56,0xD9,0x5C,0x24,0x28};
    const unsigned char decoder[] = {0x51,0x8B,0x44,0x24,0x08,0x89,0x4C,0x24,0x00,0x8B,0x48,0x04};
    if (reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr)) != 0x400000 ||
        !Matches(kCall, call) || !Matches(0x542200, start) || !Matches(0x542294, setup) ||
        !Matches(0x542300, epilogue) || !Matches(kDecode, decoder)) {
        PlusDebug::Log(PlusDebug::Core, PlusDebug::Warning, "[AnimationFix] incompatible executable; hook not installed");
        return;
    }
    InstallCallback("Animation Fix", "Guard native animation frame", &GuardDecode, {cb::call(kCall)});
    installed = true;
    PlusDebug::Log(PlusDebug::Core, PlusDebug::Info, "[AnimationFix] installed at 0054229C; diagnostics=%d", int(diagnostics));
}
