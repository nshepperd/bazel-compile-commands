#pragma once

#include <filesystem>
#include <optional>

namespace bcc {

/// Check if include path contains any symlinks that point into the workspace root
bool
has_symlinks_to_workspace(std::filesystem::path const& include_path, 
                         std::filesystem::path const& workspace_root);

/// Simple canonicalization for external library include paths (returns absolute path)
std::optional<std::filesystem::path>
canonicalize_external_include_path(std::filesystem::path const& include_path);

std::optional<std::filesystem::path>
simple_canonicalize(std::filesystem::path const& path, std::filesystem::path const& workspace_root, std::filesystem::path const& canonical_workspace_root);

/// Canonicalize an include path by resolving symlinks to find common base directory
std::optional<std::filesystem::path>
canonicalize_symlink_path(std::filesystem::path const& include_path, 
                         std::filesystem::path const& execution_root,
                         std::filesystem::path const& workspace_root);

/// Resolve include path - either via complex symlink resolution or simple canonicalization
std::optional<std::filesystem::path>
canonicalize_include_path(std::filesystem::path const& include_path,
                    std::filesystem::path const& execution_root,
                    std::filesystem::path const& workspace_root);

} // namespace bcc