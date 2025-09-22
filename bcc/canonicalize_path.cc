#include "bcc/canonicalize_path.hpp"

#include <cstdio>
#include <filesystem>
#include <iostream>
#include <string_view>
#include <unordered_map>

namespace bcc {

namespace {

/// starts_with for pre C++20
bool
starts_with(std::string_view const& sv, std::string_view const& prefix)
{
  return std::string_view(sv.data(), std::min(sv.size(), prefix.size())) == prefix;
}

} // namespace

/// Check if include path contains any symlinks that point into the workspace root
bool
has_symlinks_to_workspace(std::filesystem::path const& include_path, std::filesystem::path const& workspace_root)
{
  try {
    auto canonical_workspace_root = std::filesystem::canonical(workspace_root);
    auto canonical_include = std::filesystem::canonical(include_path);
    if (!std::filesystem::exists(canonical_include))
      return false;
    for (auto const& dir_entry : std::filesystem::recursive_directory_iterator(canonical_include)) {
      if (dir_entry.is_symlink()) {
        auto target = std::filesystem::read_symlink(dir_entry.path());
        auto resolved_target = std::filesystem::canonical(target);
        if (starts_with(resolved_target.string(), canonical_workspace_root.string())) {
          return true;
        }
      }
    }
    return false;
  } catch (...) {
    return false;
  }
}

/// Simple canonicalization for external library include paths (returns absolute path)
std::optional<std::filesystem::path>
canonicalize_external_include_path(std::filesystem::path const& include_path)
{
  try {
    auto canonical_include = std::filesystem::canonical(include_path);
    if (!std::filesystem::exists(canonical_include))
      return std::nullopt;
    return canonical_include;
  } catch (...) {
    return std::nullopt;
  }
}

std::optional<std::filesystem::path>
simple_canonicalize(std::filesystem::path const& path, std::filesystem::path const& workspace_root, std::filesystem::path const& canonical_workspace_root)
{
  try {
    auto canonical_path = std::filesystem::canonical(path);
    if (starts_with(canonical_path.string(), canonical_workspace_root.string())) {
      return workspace_root / std::filesystem::relative(canonical_path, canonical_workspace_root);
    }
    return canonical_path;
  } catch (...) {
    return std::nullopt;
  }
}

/// Canonicalize an include path by resolving symlinks to find common base directory
std::optional<std::filesystem::path>
canonicalize_symlink_path(std::filesystem::path const& include_path,
                          std::filesystem::path const& execution_root,
                          std::filesystem::path const& workspace_root)
{
  // This kind of include resolves to a path under /home/em/.cache/bazel/...
  // that is a directory tree with many symlinks into the workspace. I think this is
  // done as a kind of isolation/sandboxing, to prevent build commands from accessing
  // files that are not declared as inputs.
  // Resolving this to the actual workspace path is theoretically simple:
  //   - Walk the directory tree of the include path
  //   - For each symlink, resolve it to the actual path - ${include_path}/.../symlink -> ${workspace_root}/.../target
  //   - Find the target base directory that contains the target at the same relative path, if it exists
  //     - this means: if we have ${include_path}/foo/bar/symlink -> ${workspace_root}/.../foo/bar/target
  //       then the target base is ${workspace_root}/... (the parent of foo)
  //   - If all base dirs exist and are the same, we have the canonical include path
  try {
    auto canonical_workspace_root = std::filesystem::canonical(workspace_root);

    auto canonical_include = std::filesystem::canonical(include_path);

    if (!std::filesystem::exists(canonical_include))
      return std::nullopt;

    if (!starts_with(canonical_include.string(), execution_root.string()))
      return std::nullopt;

    std::optional<std::filesystem::path> common_base;

    for (auto const& dir_entry : std::filesystem::recursive_directory_iterator(canonical_include)) {

      if (dir_entry.is_symlink()) {
        auto target = std::filesystem::read_symlink(dir_entry.path());
        auto resolved_target = std::filesystem::canonical(target);
        auto relative_path = std::filesystem::relative(dir_entry.path(), canonical_include);

        // Find the directory that contains the resolved target at the same relative path
        auto base_candidate = resolved_target;
        size_t depth = std::distance(relative_path.begin(), relative_path.end());
        for (size_t j = 0; j < depth; ++j) {
          if (!base_candidate.has_parent_path())
            return std::nullopt;
          base_candidate = base_candidate.parent_path();
        }

        if (!common_base.has_value()) {
          common_base = base_candidate;
        } else if (common_base.value() != base_candidate) {
          // Different base directories - can't replace this include
          return std::nullopt;
        }
      } else if (!dir_entry.is_directory()) {
        return std::nullopt;
      }
    }

    if (!common_base.has_value())
      return std::nullopt;

    auto canonical_base = std::filesystem::canonical(common_base.value());

    if (!starts_with(canonical_base.string(), canonical_workspace_root.string()))
      return std::nullopt;

    return std::filesystem::relative(canonical_base, canonical_workspace_root);
  } catch (...) {
    return std::nullopt;
  }
}

std::optional<std::filesystem::path>
canonicalize_include_path(std::filesystem::path const& include_path,
                          std::filesystem::path const& execution_root,
                          std::filesystem::path const& workspace_root)
{
  // Static cache to memoize results
  static std::unordered_map<std::string, std::optional<std::filesystem::path>> cache;

  auto cache_key = include_path.string() + "|" + execution_root.string() + "|" + workspace_root.string();
  auto cached = cache.find(cache_key);
  if (cached != cache.end()) {
    return cached->second;
  }

  std::optional<std::filesystem::path> result;

  // Two cases
  // - path has symlinks into workspace (walk directory tree, find common base dir)
  // - anything else (just canonicalize to absolute path)
  if (has_symlinks_to_workspace(include_path, workspace_root)) {
    auto resolved_path = canonicalize_symlink_path(include_path, execution_root, workspace_root);
    if (resolved_path.has_value()) {
      // Relativize workspace-pointing paths to workspace root
      // std::error_code ec;
      // auto relative_base = std::filesystem::relative(resolved_path.value(), workspace_root, ec);
      // if (!ec) {
      //   result = relative_base;
      // }
      result = resolved_path.value();
    }
  } else {
    // External library - use absolute canonical path
    result = canonicalize_external_include_path(include_path);
  }

  cache[cache_key] = result;
  return result;
}

} // namespace bcc