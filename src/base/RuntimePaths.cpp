#include "veyra/RuntimePaths.h"
#include "veyra/base/PortableLayout.h"

#include <windows.h>

namespace veyra::runtime {
namespace {
std::filesystem::path executableDirectory()
{
    wchar_t path[32768]{};
    const DWORD length = GetModuleFileNameW(nullptr, path, static_cast<DWORD>(std::size(path)));
    if (length == 0 || length >= std::size(path)) return std::filesystem::current_path();
    return std::filesystem::path(path).parent_path();
}

const std::filesystem::path& executableManagedRoot()
{
    static const auto root = portable::rootFromVersionDirectory(executableDirectory());
    return root;
}

// CertiFried build: setRuntimeRoot(). Written once at start-up, before other threads.
struct RuntimeRootOverride {
    std::filesystem::path root;     // the version folder used instead of the executable's
    std::filesystem::path managed;  // its managed install root, or empty
};
RuntimeRootOverride& runtimeRootOverride()
{
    static RuntimeRootOverride value;
    return value;
}

const std::filesystem::path& managedRoot()
{
    const auto& o = runtimeRootOverride();
    return o.root.empty() ? executableManagedRoot() : o.managed;
}
}

void setRuntimeRoot(std::filesystem::path root)
{
    // "...\versions\2.2.5\" must still be recognised as a managed version folder.
    while (!root.has_filename() && root.has_relative_path()) root = root.parent_path();
    auto& o = runtimeRootOverride();
    o.managed = root.empty() ? std::filesystem::path{} : portable::rootFromVersionDirectory(root);
    o.root = std::move(root);
}

std::filesystem::path runtimeRoot() { return runtimeRootOverride().root; }

std::filesystem::path applicationRoot()
{
    if (const auto& o = runtimeRootOverride(); !o.root.empty()) return o.root;
    auto candidate = executableDirectory();
    if (!managedRoot().empty()) return candidate;
    for (unsigned depth = 0; depth != 6; ++depth) {
        if (std::filesystem::exists(candidate / "runtime_local")) return candidate;
        const auto parent = candidate.parent_path();
        if (parent.empty() || parent == candidate) break;
        candidate = parent;
    }
    return executableDirectory();
}

std::filesystem::path shaderDirectory()
{
    const auto besideExecutable = executableDirectory() / "shaders";
    if (std::filesystem::exists(besideExecutable)) return besideExecutable;
    return applicationRoot() / "shaders";
}

std::filesystem::path localRuntimeDirectory() {
    const auto root=applicationRoot();
    return std::filesystem::exists(root/"runtime")?root/"runtime"/"experimental":root/"runtime_local"/"nvidia";
}
std::filesystem::path localDataDirectory() { return applicationRoot() / "runtime_local"; }
std::filesystem::path userDataDirectory() {
    const auto& root = managedRoot();
    return root.empty() ? localDataDirectory() : root / "runtime_local";
}
std::filesystem::path logsDirectory() {
    // CertiFried build: with a runtime root, logs stay with the executable (nothing is
    // written into the Veyra install).
    if (!runtimeRootOverride().root.empty()) return executableDirectory() / "logs";
    const auto& root = managedRoot();
    return (root.empty() ? applicationRoot() : root) / "logs";
}

} // namespace veyra::runtime
