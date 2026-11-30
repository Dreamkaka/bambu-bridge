#pragma once

#include <atomic>
#include <chrono>
#include <filesystem>
#include <set>
#include <string>
#include <string_view>

namespace bambu {

// A custom parent must already be an owner-private directory. The caller owns
// the returned directory and its cleanup; an empty path means creation failed.
bool is_private_slicing_root(const std::filesystem::path& path);
std::filesystem::path create_private_temp_dir(const std::filesystem::path& parent = {});
std::string slicing_random_id();

enum class SlicerExit { ok, failed, timeout, cancelled };

SlicerExit run_slicer_helper(const std::filesystem::path& python,
                            const std::filesystem::path& helper,
                            const std::filesystem::path& cwd,
                            std::string_view mode,
                            const std::set<std::string>& excluded_env,
                            std::chrono::steady_clock::time_point deadline,
                            const std::atomic<bool>& cancelled);

} // namespace bambu
