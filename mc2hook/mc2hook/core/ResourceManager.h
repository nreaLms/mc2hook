#pragma once
#include <string>
#include <vector>
namespace ResourceManager {
// Single game/render thread. Open once at initialization; read on demand.
bool Open(const std::string& path);
bool Read(const std::string& name, std::vector<unsigned char>& bytes);
}
