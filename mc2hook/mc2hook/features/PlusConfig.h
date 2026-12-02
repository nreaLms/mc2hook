#pragma once

namespace PlusConfig {
    unsigned Generation(); // Poll file metadata; call from update/render paths.
    bool GetBool(const char* section, const char* key, bool fallback);
    float GetFloat(const char* section, const char* key, float fallback);
}
