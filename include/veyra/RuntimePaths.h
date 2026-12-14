#pragma once

#include <filesystem>

namespace veyra::runtime {

std::filesystem::path applicationRoot();
std::filesystem::path shaderDirectory();
std::filesystem::path localRuntimeDirectory();
std::filesystem::path localDataDirectory();
// Writable presets and LUTs are shared by a managed ZIP's installed versions.
std::filesystem::path userDataDirectory();
std::filesystem::path logsDirectory();

// CertiFried build (veyra-headless --runtime-root): resolve the paths above as if the
// executable were in `root` (a Veyra version folder), so the vendor runtimes (NGX,
// FidelityFX, XeSS, Magewell, RIFE, models) come from that install. Shaders still come
// from next to the executable first, and logs stay with the executable. An empty path
// switches it off. Call it at start-up, before any other thread uses these paths.
void setRuntimeRoot(std::filesystem::path root);
// The folder set by setRuntimeRoot; empty when none.
std::filesystem::path runtimeRoot();

} // namespace veyra::runtime
