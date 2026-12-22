// git-style include / ignore rules.
//
// Patterns:
//   *.pdb       no '/': matches the name of a file or directory at any depth
//   docs/*.md   contains '/': matched against the path relative to the
//               directory holding the .bup/config.json ('/' prefix anchors too)
//   build/      trailing '/': matches directories only
//   *  ?  [a-z] wildcards within one path component; ** spans components
//   !pattern    negates (re-includes an ignored path, or un-includes)
// On Windows and macOS matching ignores case, and patterns still use '/'.
//
// Evaluation for a path:
//   * Ignore lists are walked from the global list (~/.bup/config.json
//     "global_ignore") through each .bup/config.json from the outermost tree
//     down to the innermost; the last matching pattern decides, so nested
//     configs override their parents and the global list.
//   * A file is backed up if the include lists (same order, last match wins)
//     select it or one of its parent directories, and it is not ignored.
//   * A directory is descended into unless it is ignored. '.bup' directories
//     are never backed up.
//   * Where "back_up_hidden" is false, files and directories with the hidden
//     attribute are left out whatever the patterns say. The innermost config
//     that sets it decides.
#pragma once

#include <optional>
#include <string>
#include <vector>

struct RuleLevel {
    std::string base;  // absolute directory the patterns are relative to
    std::vector<std::string> include;
    std::vector<std::string> ignore;
    std::optional<bool> back_up_hidden;
};

struct RuleChain {
    std::vector<RuleLevel> levels;  // [0] = global ignores (base "/"), then outermost..innermost
    bool has_includes() const;
};

// Glob match. In path mode '*' and '?' do not cross '/', '**' does.
bool glob_match(const char* pattern, const char* text);

// Does `pattern` (one rule, '!' already stripped) match `abs_path` relative to `base`?
bool rule_matches(const std::string& pattern, const std::string& base, const std::string& abs_path, bool is_dir);

bool rules_is_ignored(const RuleChain& chain, const std::string& abs_path, bool is_dir);
bool rules_is_included(const RuleChain& chain, const std::string& abs_path);
// Is `abs_path` left out if it has the hidden attribute?
bool rules_excludes_hidden(const RuleChain& chain, const std::string& abs_path);

// Builds the chain for `dir`: global ignores plus every .bup/config.json
// found in `dir` and its ancestors. Returns false on a malformed config.
bool rules_build_chain(const std::string& dir, const std::vector<std::string>& global_ignore, RuleChain* chain,
                       std::string* err);
// Adds the config of `dir` (if it has one) as the innermost level.
bool rules_push_dir(RuleChain* chain, const std::string& dir, std::string* err);
