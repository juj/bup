#include "client/rules.h"
#include "client/config.h"
#include "common/util.h"

bool RuleChain::has_includes() const
{
    for (const RuleLevel& l : levels)
        if (!l.include.empty()) return true;
    return false;
}

static bool match_class(const char*& p, char c)
{
    // p points just past '['.
    bool negate = false, matched = false;
    if (*p == '!' || *p == '^') {
        negate = true;
        p++;
    }
    bool first = true;
    while (*p && (*p != ']' || first)) {
        char lo = *p;
        if (lo == '\\' && p[1]) lo = *++p;
        char hi = lo;
        if (p[1] == '-' && p[2] && p[2] != ']') {
            hi = p[2];
            if (hi == '\\' && p[3]) {
                hi = p[3];
                p++;
            }
            p += 2;
        }
        if (c >= lo && c <= hi) matched = true;
        p++;
        first = false;
    }
    if (*p == ']') p++;
    return matched != negate;
}

bool glob_match(const char* p, const char* t)
{
    while (*p) {
        if (p[0] == '*' && p[1] == '*') {
            // "**/" also matches zero directories.
            const char* rest = p + 2;
            if (*rest == '/') {
                if (glob_match(rest + 1, t)) return true;
            }
            for (const char* s = t;; s++) {
                if (glob_match(rest, s)) return true;
                if (!*s) return false;
            }
        }
        if (*p == '*') {
            const char* rest = p + 1;
            for (const char* s = t;; s++) {
                if (glob_match(rest, s)) return true;
                if (!*s || *s == '/') return false;
            }
        }
        if (!*t) return false;
        if (*p == '?') {
            if (*t == '/') return false;
            p++;
            t++;
            continue;
        }
        if (*p == '[') {
            const char* q = p + 1;
            if (*t == '/' || !match_class(q, *t)) return false;
            p = q;
            t++;
            continue;
        }
        if (*p == '\\' && p[1]) p++;
        if (*p != *t) return false;
        p++;
        t++;
    }
    return *t == '\0';
}

bool rule_matches(const std::string& pattern_in, const std::string& base, const std::string& abs_path, bool is_dir)
{
    std::string pattern = pattern_in;
    bool dir_only = false;
    if (pattern.size() > 1 && pattern.back() == '/') {
        dir_only = true;
        pattern.pop_back();
    }
    if (pattern.empty()) return false;
    if (dir_only && !is_dir) return false;
    if (!path_is_within(abs_path, base) || path_equal(abs_path, base)) return false;
    std::string rel = os_fold_case(path_below(abs_path, base));
    pattern = os_fold_case(pattern);
    bool anchored = pattern.find('/') != std::string::npos;
    if (anchored) {
        if (pattern[0] == '/') pattern.erase(0, 1);
        return glob_match(pattern.c_str(), rel.c_str());
    }
    return glob_match(pattern.c_str(), path_basename(rel).c_str());
}

// Walks one list of patterns; returns +1 (matched positive), -1 (matched a
// '!' pattern) or 0 (no match), honoring last-match-wins.
static int eval_list(const std::vector<std::string>& list, const std::string& base, const std::string& path,
                     bool is_dir, int current)
{
    for (const std::string& raw : list) {
        bool neg = !raw.empty() && raw[0] == '!';
        std::string pat = neg ? raw.substr(1) : raw;
        if (rule_matches(pat, base, path, is_dir)) current = neg ? -1 : 1;
    }
    return current;
}

bool rules_is_ignored(const RuleChain& chain, const std::string& abs_path, bool is_dir)
{
    if (path_basename(abs_path) == ".bup") return true;
    int state = 0;
    for (const RuleLevel& l : chain.levels) state = eval_list(l.ignore, l.base, abs_path, is_dir, state);
    return state == 1;
}

bool rules_is_included(const RuleChain& chain, const std::string& abs_path)
{
    int state = 0;
    for (const RuleLevel& l : chain.levels) {
        if (l.include.empty() || !path_is_within(abs_path, l.base)) continue;
        // A pattern selects the file itself or any of its parent directories
        // below the rule base ("bup include docs" takes all of docs/).
        for (const std::string& raw : l.include) {
            bool neg = !raw.empty() && raw[0] == '!';
            std::string pat = neg ? raw.substr(1) : raw;
            bool m = rule_matches(pat, l.base, abs_path, false);
            for (std::string d = path_dirname(abs_path); !m && !path_equal(d, l.base) && path_is_within(d, l.base);
                 d = path_dirname(d))
                m = rule_matches(pat, l.base, d, true);
            if (m) state = neg ? -1 : 1;
        }
    }
    return state == 1;
}

bool rules_excludes_hidden(const RuleChain& chain, const std::string& abs_path)
{
    bool back_up = true;
    for (const RuleLevel& l : chain.levels)
        if (l.back_up_hidden && path_is_within(abs_path, l.base) && !path_equal(abs_path, l.base))
            back_up = *l.back_up_hidden;
    return !back_up;
}

bool rules_push_dir(RuleChain* chain, const std::string& dir, std::string* err)
{
    if (!has_bup_dir(dir)) return true;
    DirConfig dc;
    if (!load_dir_config(dir, &dc, err)) return false;
    // Only offered, and so only honored, on NTFS.
    if (dc.back_up_hidden && !os_is_ntfs(dir)) dc.back_up_hidden.reset();
    if (dc.include.empty() && dc.ignore.empty() && !dc.back_up_hidden) return true;
    RuleLevel l;
    l.base = dir;
    l.include = dc.include;
    l.ignore = dc.ignore;
    l.back_up_hidden = dc.back_up_hidden;
    chain->levels.push_back(l);
    return true;
}

bool rules_build_chain(const std::string& dir, const std::vector<std::string>& global_ignore, RuleChain* chain,
                       std::string* err)
{
    chain->levels.clear();
    RuleLevel g;
    g.base = "/";
    g.ignore = global_ignore;
    chain->levels.push_back(g);
    for (const std::string& d : path_chain(dir))
        if (!rules_push_dir(chain, d, err)) return false;
    return true;
}
