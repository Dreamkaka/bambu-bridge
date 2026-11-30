#pragma once

#include <atomic>
#include <chrono>
#include <filesystem>
#include <string>
#include <string_view>

namespace bambu {

enum class SliceModelKind { stl, project, invalid };
SliceModelKind slice_model_kind(std::string_view model);

// Copy an inbox model to model.stl or model.3mf in a caller-owned private
// workspace. Returns nullptr on success, or a stable service error code.
const char* snapshot_slicer_model(const std::filesystem::path& inbox,
                                  std::string_view model,
                                  const std::filesystem::path& workspace,
                                  std::chrono::steady_clock::time_point deadline,
                                  const std::atomic<bool>& cancelled);

// The Windows plug-in opens narrow ANSI paths, unlike the slicer itself.
// An empty result means the path cannot be passed safely through the ABI.
std::string slicer_abi_path(const std::filesystem::path& path);

} // namespace bambu
