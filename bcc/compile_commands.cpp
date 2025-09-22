#include "bcc/compile_commands.hpp"

#include <iostream>
#include <optional>
#include <sstream>
#include <string_view>
#include <unordered_map>

#include <boost/json.hpp>

#include "bcc/artifacts.hpp"
#include "bcc/canonicalize_path.hpp"
#include "bcc/dep_set_of_files.hpp"
#include "bcc/path_fragments.hpp"
#include "third_party/tqdm/tqdm.h"

namespace bcc {

namespace {

/// starts_with for pre C++20
bool
starts_with(std::string_view const& sv, std::string_view const& prefix)
{
  return std::string_view(sv.data(), std::min(sv.size(), prefix.size())) == prefix;
}
/// ends_with for pre C++20
bool
ends_with(std::string_view const& sv, std::string_view const& suffix)
{
  return sv.size() >= suffix.size() && sv.compare(sv.size() - suffix.size(), std::string_view::npos, suffix) == 0;
}

bool
is_cc_suffix(std::string_view const& v)
{
  return ends_with(v, ".C") || ends_with(v, ".c") || ends_with(v, ".cc") || ends_with(v, ".cxx") ||
         ends_with(v, ".c++") || ends_with(v, ".cpp") || ends_with(v, ".m") || ends_with(v, ".mm");
}


/// Join an array of arguments into a commands string.
std::string
join_arguments(boost::json::array const& args)
{
  auto cmd = std::stringstream();
  bool need_sep = false;
  for (auto const& arg : args) {
    if (need_sep) {
      cmd << " ";
    }
    auto const has_space = arg.as_string().find(' ') == std::string_view::npos;
    auto const has_quote = arg.as_string().find('"') == std::string_view::npos;
    if (has_space || has_quote) {
      // no need to quote
      cmd << arg.as_string().c_str();
    } else {
      // json::string will be quoted correctly when streamed
      cmd << arg.as_string();
    }
    need_sep = true;
  }
  return cmd.str();
}

boost::json::object
normalize(std::filesystem::path workspace_root, std::filesystem::path execution_root, boost::json::object entry)
{
  // Entry is a compile_commands.json entry with the usual fields: directory, command/arguments, file, output.
  // The entry often contains paths that exist below ~/.cache/bazel and are symlinks to the actual source location.
  // We need to follow the following algorithm to resolve symlinks, so that navigation with clangd works correctly.

  // Resolve symlinks for the source file and used the resolved path if it is below the workspace root.
  //     This also means updating the directory field to the correct location, probably the workspace root works fine,
  //     if we relativize all file paths to the workspace root after canonicalization (those that are under the
  //     workspace root).
  // For each compiler argument we do some patching:
  //     If it starts with -I or is after -iquote or -isystem:
  //         If that include path is not inside the execution root after canonicalization: don't replace this include
  //         path. If the resolved include path doesn't exist on the file system, don't replace (boost triggers this, I
  //         didn't dig into why). Walk the directory tree of that include path:
  //             Check if all entries in it are either directories or symlinks. If not, don't replace this include path.
  //             Track which common prefix all symlinks in the directory point to, if they are not the same for all
  //             symlinks: don't replace this include path.
  //         Canonicalize the common prefix we found (which will be in ~/.cache/...) and see if it is actually somewhere
  //         in the workspace. If not: don't replace the include path Replace the -I/-iquote/-isystem argument with
  //         canonical path we found.

  std::error_code ec;
  auto result = entry;
  std::filesystem::path original_directory = entry["directory"].as_string().c_str();
  std::filesystem::path canonical_workspace_root = std::filesystem::canonical(workspace_root, ec);
  if (ec) {
    return result;
  }

  // Step 1: Resolve symlinks for the source file
  if (auto file_it = result.find("file"); file_it != result.end()) {
    std::string file_path = file_it->value().as_string().c_str();

    // Resolve relative paths against the original working directory
    std::filesystem::path absolute_file_path = std::filesystem::path(file_path);
    if (!absolute_file_path.is_absolute()) {
      absolute_file_path = original_directory / absolute_file_path;
    }

    auto canonical_file = simple_canonicalize(absolute_file_path, workspace_root, canonical_workspace_root);
    if(canonical_file.has_value()) {
      result["file"] = canonical_file.value().string();
      // // Update directory to workspace root since we're using relative paths
      // result["directory"] = workspace_root.string();
    }
  }

  // Step 2: Process compiler arguments for include paths
  auto process_arguments = [&](boost::json::array& args) {
    for (size_t i = 0; i < args.size(); ++i) {
      auto& arg = args[i];
      std::string arg_str = arg.as_string().c_str();

      bool is_include_flag = false;
      std::string include_path;

      // Check for -I prefix
      if (starts_with(arg_str, "-I") && arg_str.size() > 2) {
        is_include_flag = true;
        include_path = arg_str.substr(2);
      }
      // Check for separate -iquote, -isystem arguments
      else if ((arg_str == "-iquote" || arg_str == "-isystem" || arg_str == "--sysroot") && i + 1 < args.size()) {
        is_include_flag = true;
        include_path = args[i + 1].as_string().c_str();
      } else if (starts_with(arg_str, "-isystem ") && arg_str.size() > 9) {
        is_include_flag = true;
        include_path = arg_str.substr(9);
      }

      if (is_include_flag && !include_path.empty()) {
        // Resolve relative paths against the original working directory
        std::filesystem::path absolute_include_path = std::filesystem::path(include_path);
        if (!absolute_include_path.is_absolute()) {
          absolute_include_path = original_directory / include_path;
        }

        auto resolved_path = bcc::canonicalize_include_path(absolute_include_path, execution_root, workspace_root);
        if (resolved_path.has_value()) {
          // Replace the include path
          if (starts_with(arg_str, "-I")) {
            args[i] = boost::json::string("-I" + resolved_path.value().string());
          } else if (arg_str == "-iquote" || arg_str == "-isystem" || arg_str == "--sysroot") {
            args[i + 1] = boost::json::string(resolved_path.value().string());
          } else if (starts_with(arg_str, "-isystem ")) {
            args[i] = boost::json::string("-isystem " + resolved_path.value().string());
          }
        }
      }
    }
  };

  // Process arguments array if it exists
  if (auto args_it = result.find("arguments"); args_it != result.end() && args_it->value().is_array()) {
    auto args = args_it->value().as_array();
    process_arguments(args);
    // Bazel produces some arguments that look like '-isystem path' (one argument).
    // clangd seems to have trouble with those, so we split them up into two arguments.
    auto new_args = boost::json::array();
    for (auto const& arg : args) {
      std::string arg_str = arg.as_string().c_str();
      if (starts_with(arg_str, "-isystem ") && arg_str.size() > 9) {
        new_args.push_back(boost::json::string("-isystem"));
        new_args.push_back(boost::json::string(arg_str.substr(9)));
      } else {
        new_args.push_back(arg);
      }
    }
    result["arguments"] = std::move(new_args);
  }

  return result;
}

} // namespace

compile_commands_builder&
compile_commands_builder::command(bool value)
{
  command_ = value;
  return *this;
}

compile_commands_builder&
compile_commands_builder::resolve(bool value)
{
  resolve_ = value;
  return *this;
}

compile_commands_builder&
compile_commands_builder::compiler(std::optional<std::string> value)
{
  compiler_ = std::move(value);
  return *this;
}

compile_commands_builder&
compile_commands_builder::replacements(bcc::replacements value)
{
  replacements_ = std::move(value);
  return *this;
}

compile_commands_builder&
compile_commands_builder::workspace_path(std::filesystem::path value)
{
  workspace_path_ = std::move(value);
  return *this;
}

compile_commands_builder&
compile_commands_builder::execution_root(std::filesystem::path value)
{
  execution_root_ = std::move(value);
  return *this;
}

boost::json::array
compile_commands_builder::build(analysis::ActionGraphContainer const& action_graph) const
{
  auto const fragements = path_fragments(action_graph.path_fragments());
  auto const art = artifacts(action_graph.artifacts(), fragements);
  auto const dep_set = dep_set_of_files(action_graph.dep_set_of_files(), art);

  // the root element of a compile_commands.json document is an array of objects
  auto json = boost::json::array();

  for (auto const& action : tqdm::tqdm(action_graph.actions())) {
    auto const action_args = action.arguments();
    if (!action_args.empty()) {
      // arguments are optional in the action graph
      auto args = boost::json::array();
      auto action_args_begin = std::begin(action_args);
      if (compiler_.has_value()) {
        args.push_back(boost::json::string(compiler_.value()));
        std::advance(action_args_begin, 1); ///< skip over the real compiler
      }
      std::transform(action_args_begin, std::end(action_args), std::back_inserter(args), [&](auto a) {
        return boost::json::string(replacements_.apply(a));
      });
      auto const output = art.path_of_artifact(action.primary_output_id());
      auto file = std::optional<std::string>{};
      for (auto const& k : action.input_dep_set_ids()) {
        auto const set = dep_set.get(k);
        file = set.find_if(is_cc_suffix);
        if (file.has_value()) {
          break;
        }
      }

      // input file is required
      if (file.has_value()) {
        if (resolve_) {
          std::error_code ec;
          auto const resolved = std::filesystem::canonical(execution_root_ / file.value(), ec);
          if (!ec && starts_with(resolved.string(), workspace_path_.string())) {
            file = resolved.string();
          }
        }
        auto obj = boost::json::object();
        obj.insert(boost::json::object::value_type{ "directory", execution_root_.string() });
        if (command_) {
          obj.insert(boost::json::object::value_type{ "command", join_arguments(args) });
        } else {
          obj.insert(boost::json::object::value_type{ "arguments", args });
        }
        obj.insert(boost::json::object::value_type{ "file", file.value() });
        obj.insert(boost::json::object::value_type{ "output", output });

        json.push_back(normalize(workspace_path_, execution_root_, obj));
      }
    }
  }
  return json;
}

} // namespace bcc
