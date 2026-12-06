// SPDX-License-Identifier: Apache-2.0
//
// fs_edit.cpp — register_edit_tool: the `edit` tool (fuzzy line-level splice).
// Faithful port of agentty's src/tool/tools/edit.cpp. The inline unified diff
// + FileChange use the internal diff engine (diff.hpp). FileChange is carried
// to the host's diff-review UI via the detail::lower() meta bridge.

#include "tool_shell.hpp"
#include "call_state.hpp"
#include "tool_body.hpp"
#include <mcp/tools/util/regex_guard.hpp>
#include "diff.hpp"

#include <mcp/tools/util/arg_reader.hpp>
#include <mcp/tools/util/fs_helpers.hpp>
#include <mcp/tools/util/fuzzy_match.hpp>
#include <mcp/tools/util/find_bytes.hpp>
#include <mcp/tools/util/error.hpp>

#include <algorithm>
#include <cstring>
#include <cstdint>
#include <cstdio>
#include <expected>
#include <filesystem>
#include <format>
#include <limits>
#include <optional>
#include <regex>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <nlohmann/json.hpp>

namespace mcp::tools::detail {

using json = nlohmann::json;
namespace fs = std::filesystem;
using util::ToolError;
using util::ToolOutput;
using util::ExecResult;

namespace {

inline bool is_utf8_cont(unsigned char c) { return (c & 0xC0) == 0x80; }

// Replace buf[region_pos, region_pos+region_len) with `repl`, IN PLACE, and
// only the bytes that actually differ (a common prefix/suffix of the matched
// region and the replacement is left alone, UTF-8 boundaries respected).
// In place matters: building a fresh copy of a 1 MiB buffer per edit was
// most of an edit's cost on a large file.
void minimal_splice(std::string& buf,
                    std::size_t region_pos,
                    std::size_t region_len,
                    std::string_view repl) {
    // `repl` may alias `buf` (it never does today, but replace() with an
    // aliased source is UB-adjacent): copy it out in that case.
    std::string own;
    if (repl.data() >= buf.data() && repl.data() < buf.data() + buf.size()) {
        own.assign(repl);
        repl = own;
    }
    std::string_view matched{buf.data() + region_pos, region_len};
    std::size_t pre = 0;
    const std::size_t maxpre = std::min(matched.size(), repl.size());
    while (pre < maxpre && matched[pre] == repl[pre]) ++pre;
    while (pre > 0 && is_utf8_cont(static_cast<unsigned char>(
               pre < matched.size() ? matched[pre] : '\0')))
        --pre;
    std::size_t suf = 0;
    const std::size_t maxsuf = std::min(matched.size() - pre, repl.size() - pre);
    while (suf < maxsuf
           && matched[matched.size() - 1 - suf] == repl[repl.size() - 1 - suf])
        ++suf;
    while (suf > 0
           && is_utf8_cont(static_cast<unsigned char>(matched[matched.size() - suf])))
        --suf;
    if (pre + suf >= matched.size() && pre + suf >= repl.size()) return;
    const std::size_t cut_begin = region_pos + pre;
    const std::size_t cut_len   = region_len - pre - suf;
    buf.replace(cut_begin, cut_len, repl.data() + pre, repl.size() - pre - suf);
}

struct OneEdit {
    std::string old_text;
    std::string new_text;
    bool        replace_all = false;
    bool        regex = false;   // old_text is ECMAScript regex; new_text may
                                 // use $1-$9 / $& backrefs (sed s/…/…/ class)
    int         expected_replacements = 0;
    std::uint32_t line_hint = std::numeric_limits<std::uint32_t>::max();
};

// One substitution as a model writes it. The same spec reads an item of
// `edits: [...]` and the flat single-edit form at the top level.
struct EditItem {
    std::string old_text;
    std::string new_text;
    int         expected = 0;      // expected_replacements; >=2 means replace_all
    std::optional<int> count;      // alias of expected
    bool        replace_all = false;
    bool        regex = false;
    std::optional<int> line, line_hint, at_line;   // 1-based; first one set wins
};

const util::ArgSpec<EditItem>& kEditItem() {
    static const util::ArgSpec<EditItem> spec{
        util::arg(&EditItem::old_text, "old_string"),   // old_text and other spellings are aliases
        util::arg(&EditItem::new_text, "new_string"),
        util::arg(&EditItem::expected, "expected_replacements"),
        util::arg(&EditItem::count, "count"),
        util::arg(&EditItem::replace_all, "replace_all"),
        util::arg(&EditItem::regex, "regex"),
        util::arg(&EditItem::line, "line"),
        util::arg(&EditItem::line_hint, "line_hint"),
        util::arg(&EditItem::at_line, "at_line"),
    };
    return spec;
}

OneEdit to_one_edit(const EditItem& e) {
    const int expected = e.expected ? e.expected : e.count.value_or(0);
    std::uint32_t line_hint = std::numeric_limits<std::uint32_t>::max();
    for (const auto& l : {e.line, e.line_hint, e.at_line})
        if (l && *l > 0) { line_hint = static_cast<std::uint32_t>(*l - 1); break; }
    return OneEdit{e.old_text, e.new_text, e.replace_all || expected >= 2, e.regex,
                   expected, line_hint};
}

struct EditArgs {
    std::string           raw_path;
    std::string           display_description;
    json                  edits_in;   // the array; each item decodes via kEditItem()
    json                  raw;        // the flat single-edit form, when no array came
    std::optional<util::WorkspacePath> path;
    std::vector<OneEdit>  edits;
};

// Resolve the path and turn either form into OneEdits.
std::expected<EditArgs, ToolError> check_edit_args(EditArgs a, const util::Bounds& b) {
    auto wp = util::make_workspace_path_checked(a.raw_path, "edit", b);
    if (!wp) return std::unexpected(std::move(wp.error()));
    if (a.edits_in.is_array()) {
        for (std::size_t i = 0; i < a.edits_in.size(); ++i) {
            if (!a.edits_in[i].is_object())
                return std::unexpected(ToolError::invalid_args(
                    std::format("edits[{}]: expected object", i)));
            auto e = kEditItem().decode(a.edits_in[i]);
            if (!e) return std::unexpected(std::move(e.error()));
            if (e->old_text.empty())
                return std::unexpected(ToolError::invalid_args(
                    std::format("edits[{}]: old_text required", i)));
            a.edits.push_back(to_one_edit(*e));
        }
    } else {
        auto e = kEditItem().decode(a.raw);
        if (!e) return std::unexpected(std::move(e.error()));
        if (e->old_text.empty())
            return std::unexpected(ToolError::invalid_args(
                "no edits provided — pass either `edits: [...]` or "
                "`old_string`/`new_string` at top level"));
        a.edits.push_back(to_one_edit(*e));
    }
    if (a.edits.empty())
        return std::unexpected(ToolError::invalid_args("edits array is empty — nothing to change"));
    a.path = std::move(*wp);
    return a;
}

int line_of_offset(std::string_view s, std::size_t off) noexcept {
    // memchr is SIMD in every libc; a byte loop here ran twice per edit over
    // up to the whole 1 MiB buffer.
    int line = 1;
    const char* p = s.data();
    const char* const e = s.data() + std::min(off, s.size());
    while (p < e) {
        const void* nl = std::memchr(p, '\n', static_cast<std::size_t>(e - p));
        if (!nl) break;
        ++line;
        p = static_cast<const char*>(nl) + 1;
    }
    return line;
}

// Length of the common prefix / suffix of a and b, a block of memcmp at a
// time before the byte loop: the edit loop asks this of two ~1 MiB buffers
// that differ in a few bytes.
std::size_t common_prefix(std::string_view a, std::string_view b) noexcept {
    const std::size_t n = std::min(a.size(), b.size());
    constexpr std::size_t kBlock = 4096;
    std::size_t i = 0;
    while (i + kBlock <= n && std::memcmp(a.data() + i, b.data() + i, kBlock) == 0) i += kBlock;
    while (i < n && a[i] == b[i]) ++i;
    return i;
}
std::size_t common_suffix(std::string_view a, std::string_view b, std::size_t limit) noexcept {
    const std::size_t n = std::min({a.size(), b.size(), limit});
    constexpr std::size_t kBlock = 4096;
    std::size_t i = 0;
    while (i + kBlock <= n
           && std::memcmp(a.data() + a.size() - i - kBlock, b.data() + b.size() - i - kBlock, kBlock) == 0)
        i += kBlock;
    while (i < n && a[a.size() - 1 - i] == b[b.size() - 1 - i]) ++i;
    return i;
}

std::vector<int> hit_lines(std::string_view buf, std::string_view needle,
                           std::size_t cap = 5) {
    std::vector<int> out;
    if (needle.empty()) return out;
    std::size_t p = 0;
    while (out.size() < cap) {
        auto pos = buf.find(needle, p);
        if (pos == std::string_view::npos) break;
        out.push_back(line_of_offset(buf, pos));
        p = pos + needle.size();
    }
    return out;
}

std::string join_ints(const std::vector<int>& v) {
    std::string out;
    for (std::size_t i = 0; i < v.size(); ++i) {
        if (i) out += ", ";
        out += std::to_string(v[i]);
    }
    return out;
}

int closest_line_hint(std::string_view buf, std::string_view needle) noexcept {
    std::string_view probe;
    std::size_t i = 0;
    while (i < needle.size()) {
        std::size_t s = i;
        while (i < needle.size() && needle[i] != '\n') ++i;
        std::size_t e = i;
        if (i < needle.size()) ++i;
        while (s < e && (needle[s] == ' ' || needle[s] == '\t' || needle[s] == '\r')) ++s;
        while (e > s && (needle[e-1] == ' ' || needle[e-1] == '\t' || needle[e-1] == '\r')) --e;
        if (e > s) { probe = needle.substr(s, e - s); break; }
    }
    if (probe.size() < 4) return 0;
    int best_ln = 0;
    std::size_t best_score = 0;
    std::size_t pos = 0;
    int ln = 1;
    while (pos < buf.size()) {
        std::size_t le = pos;
        while (le < buf.size() && buf[le] != '\n') ++le;
        std::string_view line = buf.substr(pos, le - pos);
        while (!line.empty() && (line.front() == ' ' || line.front() == '\t' || line.front() == '\r'))
            line.remove_prefix(1);
        while (!line.empty() && (line.back() == ' ' || line.back() == '\t' || line.back() == '\r'))
            line.remove_suffix(1);
        std::size_t score = 0;
        if (!line.empty()) {
            for (std::size_t plen = probe.size(); plen >= 4; --plen) {
                if (line.find(probe.substr(0, plen)) != std::string_view::npos) {
                    score = plen; break;
                }
            }
        }
        if (score > best_score) { best_score = score; best_ln = ln; }
        pos = (le < buf.size()) ? le + 1 : le;
        ++ln;
    }
    return (best_score * 2 >= probe.size()) ? best_ln : 0;
}

std::string render_context_window(std::string_view buf, int line_1based, int radius = 2) {
    if (line_1based <= 0) return {};
    int lo = std::max(1, line_1based - radius);
    int hi = line_1based + radius;
    std::string out;
    int ln = 1;
    std::size_t pos = 0;
    while (pos < buf.size() && ln <= hi) {
        std::size_t le = pos;
        while (le < buf.size() && buf[le] != '\n') ++le;
        if (ln >= lo) {
            char prefix[16];
            std::snprintf(prefix, sizeof(prefix), "%4d %s ",
                          ln, ln == line_1based ? ">" : " ");
            out += prefix;
            out.append(buf.data() + pos, le - pos);
            out.push_back('\n');
        }
        pos = (le < buf.size()) ? le + 1 : le;
        ++ln;
    }
    return out;
}

struct CandidateRegion { int start_line; int end_line; double score; };

double score_region(const std::vector<std::string_view>& file_lines,
                    std::size_t file_line_idx,
                    const std::vector<std::string_view>& needle_lines) {
    if (needle_lines.empty()) return 0.0;
    std::size_t matched = 0;
    std::size_t fi = file_line_idx;
    for (const auto& nl : needle_lines) {
        if (fi >= file_lines.size()) break;
        const auto& fl = file_lines[fi];
        if (nl == fl) {
            ++matched;
        } else {
            auto shorter = (nl.size() < fl.size()) ? nl : fl;
            auto longer  = (nl.size() < fl.size()) ? fl : nl;
            if (!shorter.empty() && longer.find(shorter) != std::string_view::npos) {
                matched += 1;
            } else if (shorter.size() >= 4) {
                std::size_t overlap = 0;
                std::size_t check = std::min(shorter.size(), longer.size());
                for (std::size_t i = 0; i < check && shorter[i] == longer[i]; ++i)
                    ++overlap;
                if (overlap * 2 >= shorter.size()) matched += 1;
            }
        }
        ++fi;
    }
    return static_cast<double>(matched) / static_cast<double>(needle_lines.size());
}

std::string_view trim_line(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r'))
        s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r'))
        s.remove_suffix(1);
    return s;
}

std::vector<std::string_view> split_trimmed_lines(std::string_view s) {
    std::vector<std::string_view> out;
    std::size_t pos = 0;
    while (pos < s.size()) {
        std::size_t end = pos;
        while (end < s.size() && s[end] != '\n') ++end;
        auto line = s.substr(pos, end - pos);
        out.push_back(trim_line(line));
        pos = (end < s.size()) ? end + 1 : end;
    }
    return out;
}

std::optional<CandidateRegion> find_best_candidate(std::string_view buf,
                                                    std::string_view needle) {
    auto file_lines = split_trimmed_lines(buf);
    auto needle_lines = split_trimmed_lines(needle);
    if (needle_lines.empty() || file_lines.empty()) return std::nullopt;
    std::size_t first_nonblank = 0;
    while (first_nonblank < needle_lines.size() && needle_lines[first_nonblank].empty())
        ++first_nonblank;
    if (first_nonblank >= needle_lines.size()) return std::nullopt;
    const auto& anchor = needle_lines[first_nonblank];
    if (anchor.size() < 4) return std::nullopt;
    CandidateRegion best{0, 0, 0.0};
    for (std::size_t i = 0; i < file_lines.size(); ++i) {
        const auto& fl = file_lines[i];
        bool might_match = false;
        if (fl == anchor) {
            might_match = true;
        } else if (anchor.size() >= 8) {
            auto prefix = anchor.substr(0, std::min(anchor.size(), std::size_t{8}));
            auto suffix = anchor.substr(anchor.size() > 8 ? anchor.size() - 8 : 0);
            might_match = (fl.find(prefix) != std::string_view::npos ||
                           fl.find(suffix) != std::string_view::npos);
        } else {
            might_match = (fl.find(anchor) != std::string_view::npos);
        }
        if (!might_match) continue;
        std::size_t start_idx = (i >= first_nonblank) ? i - first_nonblank : 0;
        double score = score_region(file_lines, start_idx, needle_lines);
        if (score > best.score) {
            best.start_line = static_cast<int>(start_idx) + 1;
            best.end_line = static_cast<int>(
                std::min(start_idx + needle_lines.size(), file_lines.size()));
            best.score = score;
        }
    }
    if (best.score < 0.3) return std::nullopt;
    return best;
}

std::string render_did_you_mean(std::string_view buf, std::string_view needle,
                                 const std::string& path_str) {
    auto candidate = find_best_candidate(buf, needle);
    if (!candidate) return {};
    std::string out;
    out += std::format(
        "\n\nDid you mean to match some of these actual lines from {}?\n\n", path_str);
    out += "```\n";
    int ln = 1;
    std::size_t pos = 0;
    while (pos < buf.size()) {
        std::size_t le = pos;
        while (le < buf.size() && buf[le] != '\n') ++le;
        if (ln >= candidate->start_line && ln <= candidate->end_line) {
            out.append(buf.data() + pos, le - pos);
            out.push_back('\n');
        }
        pos = (le < buf.size()) ? le + 1 : le;
        ++ln;
        if (ln > candidate->end_line) break;
    }
    out += "```\n\n";
    out += "The old_text must exactly match an existing block of lines ";
    out += "including all whitespace, comments, and indentation.";
    return out;
}

constexpr int kIdempotentNoOp = -1;

// How an edit landed. `pos`/`len` name the matched region in the buffer the
// edit was applied to (npos when not tracked, e.g. regex / replace_all).
struct MatchInfo {
    std::string strategy = "exact";
    bool        exact = true;
    double      ratio = 1.0;
    std::size_t pos = std::string::npos;
    std::size_t len = 0;
};

std::vector<std::string_view> ws_tokens(std::string_view s) {
    std::vector<std::string_view> out;
    std::size_t i = 0;
    auto ws = [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; };
    while (i < s.size()) {
        while (i < s.size() && ws(s[i])) ++i;
        std::size_t b = i;
        while (i < s.size() && !ws(s[i])) ++i;
        if (i > b) out.push_back(s.substr(b, i - b));
    }
    return out;
}

// Classify a successful fuzzy_find hit.
void classify_fuzzy(MatchInfo& mi, std::string_view buf, std::string_view needle,
                    const util::FuzzyMatch& fm) {
    mi.pos = fm.pos; mi.len = fm.len;
    if (buf.substr(fm.pos, fm.len) == needle) {
        mi.strategy = "exact"; mi.exact = true; mi.ratio = 1.0;
    } else if (fm.strategy == 1) {
        mi.strategy = "indent-relative"; mi.exact = false; mi.ratio = 1.0;
    } else {
        mi.exact = false;
        mi.ratio = fm.ratio;
        mi.strategy = std::format("fuzzy {}%", static_cast<int>(fm.ratio * 100 + 0.5));
    }
}

int apply_one(std::string& buf, const OneEdit& e,
              const std::string& path_str, std::string& err, MatchInfo& mi) {
    mi = MatchInfo{};
    // ── regex mode: sed s/pattern/replacement/[g] without the bash trip ──
    // old_text is an ECMAScript regex matched against the WHOLE buffer
    // (multiline: ^ $ anchor per line), new_text may use $1-$9 / $& backrefs.
    // replace_all ⇒ every match; otherwise the match must be UNIQUE (same
    // ambiguity contract as literal edits — a regex that hits twice without
    // replace_all is an error, not a silent first-hit edit).
    // expected_replacements still enforces an exact count.
    if (e.regex) {
        // Guarded: length cap (the compiler recurses) and no nested unbounded
        // quantifier like (a+)+, which std::regex can take forever on.
        auto compiled = util::compile_model_regex(
            e.old_text, std::regex::ECMAScript | std::regex::multiline, "old_text");
        if (!compiled) { err = std::move(compiled.error()); return 0; }
        std::regex re = std::move(*compiled);
        // Count matches first (also powers the uniqueness + expected gates).
        // The whole match+replace runs inside a try: std::regex can throw
        // error_complexity/error_stack AT MATCH TIME on catastrophic
        // backtracking — that must surface as a tool error, not a crash.
        try {
        int n = 0;
        for (auto it = std::sregex_iterator(buf.begin(), buf.end(), re),
                  end = std::sregex_iterator(); it != end; ++it) {
            // Reject a pattern that matches empty (".*" class) — it would
            // splice between every byte and is never what an edit means.
            if (it->length(0) == 0) {
                err = "regex matches the empty string — anchor it (a pattern "
                      "like `x?` or `.*` alone would edit between every byte)";
                return 0;
            }
            if (++n > 10000) {
                err = "regex matched >10000 times — narrow the pattern";
                return 0;
            }
        }
        if (n == 0) {
            // CRLF fallback: on a \r\n file, `$` anchors before the \n but
            // the \r is in the way, and multi-line literals in the pattern
            // won't cross \r\n. Match+replace on an LF-normalized copy, then
            // restore CRLF — same strategy the literal path uses.
            if (buf.find('\r') != std::string::npos) {
                std::string lf;
                lf.reserve(buf.size());
                for (char c : buf) if (c != '\r') lf.push_back(c);
                int m = 0;
                for (auto it = std::sregex_iterator(lf.begin(), lf.end(), re),
                          end = std::sregex_iterator(); it != end; ++it) {
                    if (it->length(0) == 0) { m = 0; break; }
                    if (++m > 10000) break;
                }
                bool count_ok =
                    m > 0
                    && (e.expected_replacements > 0
                            ? m == e.expected_replacements
                            : (e.replace_all || m == 1));
                if (count_ok) {
                    std::string out2 = std::regex_replace(
                        lf, re, e.new_text,
                        (e.replace_all || m > 1)
                            ? std::regex_constants::format_default
                            : std::regex_constants::format_first_only);
                    // Restore CRLF line endings.
                    std::string crlf;
                    crlf.reserve(out2.size() + out2.size() / 16);
                    for (char c : out2) {
                        if (c == '\n') crlf.push_back('\r');
                        crlf.push_back(c);
                    }
                    if (crlf != buf) { buf = std::move(crlf); return m; }
                    return kIdempotentNoOp;
                }
            }
            err = "regex matched nothing in " + path_str
                + ". Test the pattern with `grep` first (same ECMAScript "
                  "syntax), or use a literal old_text.";
            return 0;
        }
        if (e.expected_replacements > 0 && n != e.expected_replacements) {
            err = std::format(
                "regex matched {} time{} but expected_replacements={} — "
                "refusing. Adjust the pattern or the expected count.",
                n, n == 1 ? "" : "s", e.expected_replacements);
            return 0;
        }
        if (!e.replace_all && e.expected_replacements == 0 && n > 1) {
            err = std::format(
                "regex matched {} times — pass replace_all:true to replace "
                "every occurrence, or expected_replacements:{} to assert the "
                "count, or anchor the pattern to a unique site.", n, n);
            return 0;
        }
        std::string out;
        if (e.replace_all || n > 1 || e.expected_replacements == n) {
            out = std::regex_replace(buf, re, e.new_text);
        } else {
            // Single unique match: format_first_only.
            out = std::regex_replace(buf, re, e.new_text,
                                     std::regex_constants::format_first_only);
        }
        if (out == buf) return kIdempotentNoOp;
        buf = std::move(out);
        return n;
        } catch (const std::regex_error& ex) {
            err = std::format(
                "regex blew the matcher's complexity budget on {} ({}) — "
                "simplify the pattern (avoid nested quantifiers like (a+)+).",
                path_str, ex.what());
            return 0;
        }
    }

    auto replace_exact = [&](std::string_view needle,
                             std::string_view replacement) -> int {
        auto pos = util::find_bytes(buf, needle);
        if (pos == std::string::npos) return 0;
        // One hit (the common case): splice in place, no second buffer.
        if (util::find_bytes(buf, needle, pos + needle.size()) == std::string::npos) {
            buf.replace(pos, needle.size(), replacement);
            return 1;
        }
        std::string out;
        out.reserve(buf.size());
        std::size_t cursor = 0;
        int n = 0;
        for (; pos != std::string::npos; pos = util::find_bytes(buf, needle, cursor)) {
            out.append(buf, cursor, pos - cursor);
            out.append(replacement);
            cursor = pos + needle.size();
            ++n;
        }
        out.append(buf, cursor, std::string::npos);
        buf = std::move(out);
        return n;
    };
    auto without_cr = [](std::string_view s) {
        std::string out;
        out.reserve(s.size());
        for (char c : s) if (c != '\r') out.push_back(c);
        return out;
    };
    auto with_crlf = [](std::string_view s) {
        std::string out;
        out.reserve(s.size() + s.size() / 40);
        for (std::size_t i = 0; i < s.size(); ++i) {
            char c = s[i];
            if (c == '\n' && (i == 0 || s[i-1] != '\r'))
                out.push_back('\r');
            out.push_back(c);
        }
        return out;
    };

    // "Already applied": old_text is gone and new_text is here, so a retry of
    // an edit that already landed reports success instead of a confusing
    // no-match. Worth having -- but it has to be a real signal.
    //
    // Presence ANYWHERE used to be enough, which laundered a MISTYPED
    // old_text into a success: any new_text of 8+ bytes that happens to be a
    // common line (`return false;`, `    });`, `#include <string>`) is
    // already somewhere in the file, so the tool answered "identical content
    // (file unchanged on disk)" and the model carried on believing its edit
    // had landed. Nothing was written and nothing said so.
    //
    // Requiring new_text to occur EXACTLY ONCE keeps the case this is for --
    // a distinctive replacement, present once, because it was applied -- and
    // drops the coincidence.
    if (!e.new_text.empty()
        && e.new_text.size() >= 8
        && e.new_text != e.old_text
        && util::find_bytes(buf, e.old_text) == std::string::npos)
    {
        const auto first = util::find_bytes(buf, e.new_text);
        if (first != std::string::npos
            && util::find_bytes(buf, e.new_text, first + 1) == std::string::npos)
        {
            err.clear();
            return kIdempotentNoOp;
        }
    }

    if (e.replace_all) {
        int n = replace_exact(e.old_text, e.new_text);
        if (n > 0) return n;
        if (buf.find('\r') != std::string::npos
            || e.old_text.find('\r') != std::string::npos) {
            std::string alt_needle = with_crlf(without_cr(e.old_text));
            std::string alt_new    = with_crlf(without_cr(e.new_text));
            if (alt_needle != e.old_text) {
                n = replace_exact(alt_needle, alt_new);
                if (n > 0) return n;
            }
            std::string plain_needle = without_cr(e.old_text);
            std::string plain_new    = without_cr(e.new_text);
            if (plain_needle != e.old_text) {
                n = replace_exact(plain_needle, plain_new);
                if (n > 0) return n;
            }
        }
        // replace_all / expected_replacements never fuzzy-match: only an
        // exact-modulo-indentation hit (DP cost 0) is accepted.
        auto fm = util::fuzzy_find(buf, e.old_text, e.new_text, e.line_hint);
        if (fm.ok && fm.strategy == 1) {
            classify_fuzzy(mi, buf, e.old_text, fm);
            std::string_view repl = fm.adjusted_new_text.empty()
                ? std::string_view{e.new_text}
                : std::string_view{fm.adjusted_new_text};
            minimal_splice(buf, fm.pos, fm.len, repl);
            return 1;
        }
        if (int ln = closest_line_hint(buf, e.old_text); ln > 0) {
            auto window = render_context_window(buf, ln, 2);
            err = std::format(
                "old_text not found in {} (replace_all / expected_replacements "
                "accept only exact, CRLF and indentation-relative matches — "
                "never fuzzy). The closest matching line is around "
                "line {} — here are the actual bytes at that location:\n"
                "```\n{}```\n"
                "Copy the snippet byte-for-byte from above and retry.",
                path_str, ln, window);
        }
        else
            err = "old_text not found in " + path_str
                + " (replace_all / expected_replacements accept only exact, "
                  "CRLF and indentation-relative matches — never fuzzy). "
                  "Re-read the file and copy the snippet byte-for-byte.";
        return 0;
    }

    if (!e.replace_all
        && (buf.find('\r') != std::string::npos
            || e.old_text.find('\r') != std::string::npos))
    {
        std::string plain_needle = without_cr(e.old_text);
        std::string plain_new    = without_cr(e.new_text);
        if (plain_needle != e.old_text) {
            std::string plain_buf = without_cr(buf);
            std::size_t first = plain_buf.find(plain_needle);
            if (first != std::string::npos) {
                std::size_t next = plain_buf.find(plain_needle, first + plain_needle.size());
                if (next == std::string::npos) {
                    std::string crlf_needle = with_crlf(plain_needle);
                    std::string crlf_new    = with_crlf(plain_new);
                    int n = replace_exact(crlf_needle, crlf_new);
                    if (n == 1) return 1;
                    n = replace_exact(plain_needle, plain_new);
                    if (n == 1) return 1;
                }
            }
        }
    }

    auto m = util::fuzzy_find(buf, e.old_text, e.new_text, e.line_hint);
    const bool counted = e.expected_replacements > 0;
    if (m.ok && counted && m.strategy != 1) {
        int ln = line_of_offset(buf, m.pos);
        err = std::format(
            "old_text has no exact match in {}; the closest candidate (fuzzy "
            "{}%) is at line {}, but expected_replacements never applies a "
            "fuzzy match.\n\n{}\n\nCopy old_text byte-for-byte and retry.",
            path_str, static_cast<int>(m.ratio * 100 + 0.5), ln,
            render_context_window(buf, ln));
        return 0;
    }
    if (!m.ok) {
        if (m.far_from_hint_line) {
            // We DID find something; we declined to trust it. Saying "no
            // match" here would be a lie that costs the caller a blind
            // retry, so name the line and let them decide.
            err = std::format(
                "old_text has no exact match, and the closest approximate one "
                "is at line {} \xe2\x80\x94 far from the line {} you gave. A fuzzy "
                "match that far from where you said to look is usually a "
                "different region that reads similarly, so it was not "
                "applied.{}\n\nIf line {} is right, re-send with line: {}. "
                "Otherwise re-read {} and copy old_text exactly.",
                m.far_from_hint_line, e.line_hint + 1,
                render_context_window(buf, static_cast<int>(m.far_from_hint_line))
                    .empty()
                    ? std::string{}
                    : "\n\n" + render_context_window(
                          buf, static_cast<int>(m.far_from_hint_line)),
                m.far_from_hint_line, m.far_from_hint_line, path_str);
            return 0;
        }
        if (m.count >= 2) {
            auto lines = hit_lines(buf, e.old_text, 5);
            std::string at;
            if (!lines.empty()) {
                at = " Matches at line";
                if (lines.size() > 1) at += "s";
                at += " " + join_ints(lines);
                if (m.count > static_cast<int>(lines.size()))
                    at += std::format(" (and {} more)", m.count - static_cast<int>(lines.size()));
                at += ".";
            }
            err = std::format(
                "old_text appears {} times in {}.{} Add surrounding context "
                "to make it unique, or pass replace_all=true.",
                m.count, path_str, at);
        } else {
            std::string hint;
            std::string squashed_old, squashed_buf;
            squashed_old.reserve(e.old_text.size());
            squashed_buf.reserve(buf.size());
            for (char c : e.old_text)
                if (c != ' ' && c != '\t' && c != '\n' && c != '\r')
                    squashed_old += c;
            for (char c : buf)
                if (c != ' ' && c != '\t' && c != '\n' && c != '\r')
                    squashed_buf += c;
            if (!squashed_old.empty()
                && squashed_buf.find(squashed_old) != std::string::npos) {
                auto sq_pos = squashed_buf.find(squashed_old);
                std::size_t consumed = 0, byte_pos = 0;
                for (; byte_pos < buf.size() && consumed < sq_pos; ++byte_pos) {
                    char c = buf[byte_pos];
                    if (c != ' ' && c != '\t' && c != '\n' && c != '\r')
                        ++consumed;
                }
                // If the squashed needle occurs EXACTLY ONCE, the location is
                // unambiguous — the only difference from the file is
                // whitespace/newline layout the line-DP couldn't reconcile
                // (e.g. the model collapsed a wrapped call onto one line, or
                // tab/space drift the reindenter didn't catch). Apply the edit
                // there rather than bouncing the model with a re-read hint:
                // the text really is present and the target is unique.
                if (squashed_buf.find(squashed_old, sq_pos + 1)
                        == std::string::npos) {
                    // Walk forward to the byte AFTER the last non-ws char of
                    // the matched region so the splice length is exact.
                    std::size_t need = squashed_old.size();
                    std::size_t got = 0, byte_end = byte_pos;
                    for (; byte_end < buf.size() && got < need; ++byte_end) {
                        char c = buf[byte_end];
                        if (c != ' ' && c != '\t' && c != '\n' && c != '\r')
                            ++got;
                    }
                    // Squashing ALL whitespace would let `foo bar` match
                    // `foobar`: require identical whitespace-split tokens.
                    if (got == need && byte_end > byte_pos && !counted
                        && ws_tokens(std::string_view(buf).substr(
                               byte_pos, byte_end - byte_pos))
                           == ws_tokens(e.old_text)) {
                        mi.strategy = "whitespace-normalised";
                        mi.exact = false;
                        mi.pos = byte_pos; mi.len = byte_end - byte_pos;
                        minimal_splice(buf, byte_pos,
                                             byte_end - byte_pos, e.new_text);
                        return 1;
                    }
                }
                int ln = line_of_offset(buf, byte_pos);
                hint = std::format(
                    " The text appears around line {} but differs in "
                    "whitespace/punctuation in a way fuzzy matching "
                    "couldn't reconcile — re-read the file at that line "
                    "and copy the snippet byte-for-byte.", ln);
            }
            if (hint.empty())
                hint = render_did_you_mean(buf, e.old_text, path_str);
            if (hint.empty()) {
                if (int ln = closest_line_hint(buf, e.old_text); ln > 0) {
                    auto window = render_context_window(buf, ln, 2);
                    hint = std::format(
                        " The closest matching line is around line {} — "
                        "here are the actual bytes at that location:\n"
                        "```\n{}```\n"
                        "Copy the snippet byte-for-byte from above and retry.",
                        ln, window);
                }
            }
            err = "old_text not found in " + path_str + "." + hint;
        }
        return 0;
    }
    std::string_view repl =
        m.adjusted_new_text.empty()
            ? std::string_view{e.new_text}
            : std::string_view{m.adjusted_new_text};
    classify_fuzzy(mi, buf, e.old_text, m);
    minimal_splice(buf, m.pos, m.len, repl);
    return 1;
}

// Dominant line ending: CRLF only when \r\n outnumbers bare \n.
bool dominant_crlf(std::string_view s) noexcept {
    // No '\r' at all (nearly every file): LF, decided by one SIMD memchr
    // instead of a byte loop over the whole buffer.
    if (std::memchr(s.data(), '\r', s.size()) == nullptr) return false;
    std::size_t crlf = 0, lf = 0;
    const char* p = s.data();
    const char* const e = s.data() + s.size();
    while (const char* nl = static_cast<const char*>(std::memchr(p, '\n', static_cast<std::size_t>(e - p)))) {
        if (nl > s.data() && nl[-1] == '\r') ++crlf; else ++lf;
        p = nl + 1;
    }
    return crlf > lf;
}

constexpr std::string_view kBom = "\xEF\xBB\xBF";

// True when every line of `s` starts with read's `cat -n` prefix (spaces,
// digits, one tab); strips the prefixes in place. Anything else is left alone.
bool strip_read_line_numbers(std::string& s) {
    if (s.empty()) return false;
    std::string out;
    out.reserve(s.size());
    std::size_t pos = 0;
    while (pos < s.size()) {
        std::size_t eol = s.find('\n', pos);
        if (eol == std::string::npos) eol = s.size();
        std::size_t k = pos;
        while (k < eol && s[k] == ' ') ++k;
        const std::size_t digits = k;
        while (k < eol && s[k] >= '0' && s[k] <= '9') ++k;
        if (k == digits || k >= eol || s[k] != '\t') {
            // A trailing empty line (text ending in '\n') is fine.
            if (pos == eol && eol == s.size()) break;
            return false;
        }
        out.append(s, k + 1, eol - k - 1);
        if (eol < s.size()) out.push_back('\n');
        pos = eol + 1;
    }
    s = std::move(out);
    return true;
}

ExecResult run_edit(const Call& call, const EditArgs& a) {
    const auto& p = a.path->path();
    std::error_code ec;
    if (!call.fs().stat(p).exists) {
        auto parent = p.parent_path();
        bool parent_ok = !parent.empty() && call.fs().stat(parent).exists;
        if (!parent_ok)
            return std::unexpected(ToolError::not_found(
                "file not found: " + a.path->string()
                + " (parent directory doesn't exist either). "
                  "Re-check the path — try `list_dir` on a directory you "
                  "know exists, or `glob` by filename."));
        return std::unexpected(ToolError::not_found(
            "file not found: " + a.path->string()
            + ". To create a new file use the `write` tool; "
              "`edit` only modifies existing files."));
    }
    if (!call.fs().stat(p).regular)
        return std::unexpected(ToolError::not_a_file(
            "not a regular file: " + a.path->string()
            + " (is it a directory or symlink to one?)"));
    constexpr std::uintmax_t kMaxEditBytes = 1024u * 1024u;
    const std::uintmax_t size = call.fs().stat(p).size;
    if (ec)
        return std::unexpected(ToolError::io(
            "cannot determine file size before editing: " + a.path->string()
            + " (" + ec.message() + ")"));
    if (size > kMaxEditBytes)
        return std::unexpected(ToolError::too_large(std::format(
            "file is {} KiB (> 1 MiB edit cap). `edit` must load the whole "
            "target to match and apply replacements, so it was rejected before "
            "reading. Use `read` with offset/limit to inspect it, then use a "
            "streaming/scripted transformation (for example via `bash`) or split "
            "the file into smaller files.",
            size / 1024)));
    if (util::is_binary_file(call.fs(), p))
        return std::unexpected(ToolError::binary(
            "refusing to edit binary file: " + a.path->string()
            + " (contains NUL bytes — likely an image, archive, or compiled "
              "artifact). If this is a text file with a stray NUL, use "
              "`write` to rewrite it whole."));

    std::string staleness_warning;
    const bool is_stale = staleness(call, p) == util::StaleVerdict::Stale;
    if (is_stale) {
        staleness_warning =
            "\xe2\x9a\xa0  The file has changed on disk since the last time a tool "
            "observed it this session. The edit was applied to the CURRENT "
            "bytes; if the result looks wrong, re-read the file before "
            "making further edits.\n\n";
    }

    // Read through a hard cap as well as checking metadata above. The path may
    // grow or be replaced between stat and open; a size-only preflight is not
    // a memory bound. Reading at most cap+1 makes that race fail closed.
    // What the file looked like when we read it, so a write by someone else
    // (a formatter on save, a build step, the user in their editor) between
    // our read and our write is noticed instead of silently overwritten.
    const auto read_stat = call.fs().stat(p);
    auto bounded = call.fs().read_prefix(p, static_cast<std::size_t>(kMaxEditBytes) + 1);
    if (!bounded)
        return std::unexpected(ToolError::io(
            "cannot open file for bounded edit read: " + a.path->string()));
    std::string original = std::move(*bounded);
    if (original.size() > kMaxEditBytes)
        return std::unexpected(ToolError::too_large(
            "file exceeded the 1 MiB edit cap while being opened/read; edit "
            "was aborted without applying changes. Re-read the target and use "
            "a streaming transformation or split it into smaller files."));
    if (original.find('\0') != std::string::npos)
        return std::unexpected(ToolError::binary(
            "refusing to edit binary file: " + a.path->string()
            + " (the bounded read contains NUL bytes)."));
    // A leading UTF-8 BOM is not part of any old_text: strip it before
    // matching and restore it on write.
    std::string bom;
    if (std::string_view(original).starts_with(kBom)) {
        bom = std::string(kBom);
        original.erase(0, kBom.size());
    }
    std::string updated  = original;

    struct EditOutcome {
        std::size_t index;
        int  applied;
        bool exact_count_mismatch;
        std::string err;
        std::string strategy = {};
        bool exact = true;
        int  line_lo = 0, line_hi = 0;
    };
    // Byte ranges (in `updated`) written by earlier edits of this call.
    std::vector<std::pair<std::size_t, std::size_t>> written;
    bool any_inexact = false;
    std::vector<EditOutcome> outcomes;
    outcomes.reserve(a.edits.size());
    std::size_t skipped_noop = 0;
    std::size_t applied = 0;
    std::size_t idempotent = 0;
    // A CRLF file keeps CRLF: the model writes \n, so give its text the file's
    // endings before matching. Otherwise an exact hit spliced bare \n lines in.
    const bool file_crlf = dominant_crlf(original);
    const auto to_crlf = [](std::string_view s) {
        std::string out;
        out.reserve(s.size() + s.size() / 40);
        for (std::size_t k = 0; k < s.size(); ++k) {
            if (s[k] == '\n' && (k == 0 || s[k - 1] != '\r')) out.push_back('\r');
            out.push_back(s[k]);
        }
        return out;
    };
    std::vector<OneEdit> crlf_edits;
    const auto edit_at = [&](std::size_t k) -> const OneEdit& {
        return crlf_edits.empty() ? a.edits[k] : crlf_edits[k];
    };
    if (file_crlf)
        for (const auto& e : a.edits) {
            OneEdit c = e;
            if (!c.regex) { c.old_text = to_crlf(c.old_text); c.new_text = to_crlf(c.new_text); }
            crlf_edits.push_back(std::move(c));
        }
    // The bytes from before the current edit, so a failed count or an
    // overlapping fuzzy match can be undone exactly. ONE buffer reused for
    // every edit: assign() keeps its capacity, so after the first edit this
    // is a memcpy into warm pages instead of a fresh 1 MiB allocation.
    std::string before_this;
    before_this.reserve(updated.size() + 4096);
    for (std::size_t i = 0; i < a.edits.size(); ++i) {
        const auto& ed = edit_at(i);
        if (ed.old_text == ed.new_text) { ++skipped_noop; continue; }
        std::string err;
        before_this.assign(updated);
        MatchInfo mi;
        int n = apply_one(updated, ed, a.path->string(), err, mi);
        // old_text copied straight out of a read keeps its "   12\t" prefixes.
        // Strip them from both sides and try once more.
        if (n == 0 && !ed.regex) {
            OneEdit bare = ed;
            if (strip_read_line_numbers(bare.old_text)) {
                (void)strip_read_line_numbers(bare.new_text);
                std::string retry_err;
                updated.assign(before_this);
                const int m = apply_one(updated, bare, a.path->string(), retry_err, mi);
                if (m != 0) n = m;
                else updated.assign(before_this);
            }
        }
        if (n == kIdempotentNoOp) {
            ++idempotent;
            outcomes.push_back({i, kIdempotentNoOp, false, {}});
            continue;
        }
        bool count_mismatch =
            (n > 0 && ed.expected_replacements > 0 && n != ed.expected_replacements);
        if (count_mismatch) {
            // Undo exactly this edit. Recorded as FAILED (applied 0) so it
            // is counted and reported; it used to keep its match count, which
            // hid it from both the failure count and the message. (The undo
            // used to re-run the earlier edits' matchers on the original,
            // which could land them somewhere else.)
            updated.assign(before_this);
            outcomes.push_back({i, 0, true, std::format(
                "expected_replacements={} but matched {} occurrence(s); not applied",
                ed.expected_replacements, n)});
            continue;
        }
        if (n == 0) {
            bool was_in_original = !original.empty()
                && original.find(ed.old_text) != std::string::npos;
            if (was_in_original && applied > 0) {
                err = std::format(
                    "{} The text WAS present in the file before this batch, "
                    "but {} earlier edit(s) altered the region. Re-order "
                    "this edit before the conflicting ones, OR merge them "
                    "into a single larger old_text.",
                    err, applied);
            }
            outcomes.push_back({i, 0, false, std::move(err)});
            continue;
        }
        // Changed byte range of this edit, in the post-edit buffer.
        const std::size_t pre = common_prefix(before_this, updated);
        const std::size_t suf = common_suffix(before_this, updated,
                                              std::min(before_this.size(), updated.size()) - pre);
        const std::size_t old_end = before_this.size() - suf;
        const std::size_t new_end = updated.size() - suf;
        if (!mi.exact && mi.pos != std::string::npos) {
            const std::size_t lo = mi.pos, hi = mi.pos + mi.len;
            bool overlap = false;
            for (auto [wlo, whi] : written)
                if (lo < std::max(whi, wlo + 1) && wlo < std::max(hi, lo + 1)) { overlap = true; break; }
            if (overlap) {
                updated.assign(before_this);
                outcomes.push_back({i, 0, false, std::format(
                    "edit {} only matched non-exactly ({}) and that region "
                    "overlaps text written by an earlier edit in this call; "
                    "refusing to guess. Merge the overlapping edits into one, "
                    "or give an exact old_text.", i, mi.strategy)});
                continue;
            }
        }
        const std::ptrdiff_t delta = static_cast<std::ptrdiff_t>(new_end)
                                   - static_cast<std::ptrdiff_t>(old_end);
        for (auto& [wlo, whi] : written)
            if (wlo >= old_end) { wlo += delta; whi += delta; }
        written.emplace_back(pre, new_end);
        EditOutcome oc{i, n, false, {}};
        oc.strategy = mi.strategy;
        oc.exact = mi.exact;
        if (!mi.exact) any_inexact = true;
        if (mi.pos != std::string::npos) {
            oc.line_lo = line_of_offset(before_this, mi.pos);
            oc.line_hi = line_of_offset(before_this, mi.pos + (mi.len ? mi.len - 1 : 0));
        } else {
            oc.line_lo = line_of_offset(updated, pre);
            oc.line_hi = line_of_offset(updated, new_end > pre ? new_end - 1 : pre);
        }
        outcomes.push_back(std::move(oc));
        ++applied;
    }

    if (is_stale && any_inexact)
        return std::unexpected(ToolError::invalid_args(
            "the file changed on disk since you last read it; re-read it "
            "before editing (exact, unique matches are still allowed). "
            "Nothing was written."));

    std::size_t failed = 0;
    for (const auto& o : outcomes) if (o.applied == 0) ++failed;

    if (applied == 0 && skipped_noop == a.edits.size()) {
        return ToolOutput{std::format(
            "{}No edits were applied — all {} edit(s) had identical "
            "old_text and new_text (nothing to change). File on disk is "
            "unchanged.", staleness_warning, a.edits.size()), std::nullopt};
    }
    if (applied == 0 && idempotent > 0 && failed == 0) {
        // Report the OBSERVATION, not a conclusion. This branch is a
        // heuristic -- old_text absent, new_text present exactly once -- and
        // a mistyped old_text whose new_text happens to be in the file
        // produces the identical signal. "The desired state is already in
        // place; move on" told the model to carry on building on a change
        // that may never have happened, which is the one outcome worse than
        // a plain failure.
        return ToolOutput{std::format(
            "{}No write needed \xe2\x80\x94 for all {} edit(s) the old_text was "
            "NOT found and the new_text is already present, so the edit looks "
            "already applied. Nothing was written. If you expected a change, "
            "read the file back and check: a mistyped or stale old_text gives "
            "this same answer.",
            staleness_warning, idempotent), std::nullopt};
    }
    if (applied == 0 && failed > 0) {
        std::string msg;
        if (a.edits.size() == 1) {
            msg = outcomes.front().err;
        } else {
            msg = std::format(
                "All {} edit(s) failed; file on disk is unchanged.", a.edits.size());
            for (const auto& o : outcomes) {
                if (o.applied == 0 && !o.err.empty())
                    msg += std::format("\n  edits[{}]: {}", o.index, o.err);
            }
        }
        for (const auto& o : outcomes) {
            if (o.applied == 0 && o.err.find("appears") != std::string::npos)
                return std::unexpected(ToolError::ambiguous(std::move(msg)));
        }
        return std::unexpected(ToolError::no_match(std::move(msg)));
    }
    if (original == updated)
        return ToolOutput{staleness_warning
            + "No edits were made \xe2\x80\x94 every old_text / new_text pair "
              "produced identical content (file unchanged on disk). If you "
              "expected a change, read the file back before continuing: the "
              "usual cause is an old_text that no longer matches what is "
              "there.", std::nullopt};

    auto d = diff::compute(a.path->string(), original, updated);
    // Someone else wrote the file between our read and now (a formatter on
    // save, a build step, the user's editor): writing would silently throw
    // their change away. Refuse instead; the model re-reads and retries.
    {
        const auto now = call.fs().stat(p);
        if (now.mtime != read_stat.mtime || now.size != read_stat.size)
            return std::unexpected(ToolError::io(
                "the file changed on disk while this edit was being applied (another "
                "process wrote it). Nothing was written, so that change is kept. "
                "Re-read the file and retry the edit."));
    }
    // The bytes going to disk, built ONCE and reused for the write, the
    // seen-hash and the FileChange (it used to be rebuilt three times).
    std::string on_disk = bom.empty() ? updated : bom + updated;
    if (auto werr = util::write_file(*a.path, on_disk); !werr.empty())
        return std::unexpected(ToolError::io(werr));
    {
        auto new_mtime = call.fs().stat(p).mtime;
        record_written(call, p, new_mtime, static_cast<std::uintmax_t>(on_disk.size()),
                    util::cheap_content_hash(on_disk));
    }

    std::string unified = diff::render_unified(d);
    // Live line locator: point at the FIRST CHANGED line of each hunk, not the
    // hunk's context start. new_start is where the hunk (incl. leading context)
    // begins; walk past the leading ' ' context lines in the patch body to the
    // first '+'/'-' so the number names the actual edit. Computed from
    // original-on-disk vs the fully-applied buffer, so it stays live across
    // multiple edits that shift lines.
    auto first_changed_line = [](const auto& h) -> int {
        int ln = h.new_start;
        std::size_t pos = 0;
        const std::string& body = h.patch;
        while (pos < body.size()) {
            std::size_t eol = body.find('\n', pos);
            if (eol == std::string::npos) eol = body.size();
            char c = body[pos];
            if (c == '+' || c == '-') break;      // first change
            if (c == ' ') ++ln;                    // context line advances new-side
            pos = eol + 1;
        }
        return ln;
    };
    std::string where;
    {
        std::vector<int> starts;
        for (const auto& h : d.hunks) starts.push_back(first_changed_line(h));
        if (starts.size() == 1) {
            where = std::format(" at line {}", starts[0]);
        } else if (!starts.empty()) {
            where = std::format(" at lines ");
            const std::size_t show = std::min<std::size_t>(starts.size(), 6);
            for (std::size_t i = 0; i < show; ++i)
                where += (i ? ", " : "") + std::to_string(starts[i]);
            if (starts.size() > show)
                where += std::format(", +{} more", starts.size() - show);
        }
    }
    std::ostringstream msg;
    if (!staleness_warning.empty()) msg << staleness_warning;
    msg << "Edited " << a.path->string() << " (" << d.added << "+ "
        << d.removed << "-" << where;
    if (a.edits.size() > 1) {
        msg << ", " << applied << "/" << a.edits.size() << " edits applied";
        if (idempotent > 0)   msg << ", " << idempotent   << " already present";
        if (skipped_noop > 0) msg << ", " << skipped_noop << " no-op";
        if (failed > 0)       msg << ", " << failed       << " failed";
    }
    msg << "):\n\n```diff\n" << unified;
    if (unified.empty() || unified.back() != '\n') msg << "\n";
    msg << "```";

    {
        std::string warn, info;
        for (const auto& o : outcomes) {
            if (o.applied <= 0 || o.strategy.empty()) continue;
            info += std::format("\n  edits[{}]: {} at L{}-L{}", o.index,
                                o.strategy, o.line_lo, o.line_hi);
            if (!o.exact)
                warn += std::format("\n\u26a0 edit {} matched {} at L{}-L{} \u2014 "
                                    "verify the diff", o.index,
                                    o.strategy.starts_with("fuzzy")
                                        ? std::format("fuzzily ({})", o.strategy.substr(6))
                                        : o.strategy,
                                    o.line_lo, o.line_hi);
        }
        if (!info.empty()) msg << "\n\nMatch:" << info;
        if (!warn.empty()) msg << "\n" << warn;
    }

    if (a.edits.size() > 1 && (failed > 0 || idempotent > 0)) {
        msg << "\n\nPer-edit results:";
        for (const auto& o : outcomes) {
            msg << std::format("\n  edits[{}]: ", o.index);
            if (o.applied == kIdempotentNoOp)
                msg << "already present (no-op)";
            else if (o.applied > 0)
                msg << std::format("applied ({} replacement(s))", o.applied);
            else
                msg << "FAILED — " << o.err;
        }
        if (failed > 0) {
            msg << "\n\nThe successful edits have been written. To fix the "
                   "failed edits, retry ONLY those entries (don't re-emit "
                   "the ones already applied).";
        }
    }

    // Carry the FileChange (before/after + counts) to the host diff-review UI.
    // The counts come from the diff already computed above.
    FileChange change = make_change(a.path->string(), bom + original, std::move(on_disk),
                                    d.added, d.removed);
    return ToolOutput{msg.str(), std::move(change)};
}

json edits_shape() {
    return json{
                {"type","array"},
                {"items", {
                    {"type","object"},
                    {"required", {"old_text","new_text"}},
                    {"properties", {
                        {"old_text",  {{"type","string"},
                            {"description","Snippet to find. Matched "
                                "fuzzily by line edit-distance — minor "
                                "whitespace/indent drift and single-char "
                                "typos are tolerated. Should be unique "
                                "in the file OR accompanied by `line` "
                                "to disambiguate."}}},
                        {"new_text",  {{"type","string"},
                            {"description","Replacement text. "
                                "Indentation is auto-adjusted to match "
                                "the surrounding file convention when "
                                "old_text was at a different indent "
                                "level."}}},
                        {"replace_all",{{"type","boolean"},
                            {"default", false},
                            {"description","Replace every occurrence "
                                "instead of exactly one."}}},
                        {"regex",{{"type","boolean"},
                            {"default", false},
                            {"description","Treat old_text as an "
                                "ECMAScript REGEX (multiline: ^ $ anchor "
                                "per line) and new_text as its replacement "
                                "template — $1-$9 insert capture groups, "
                                "$& the whole match ('sed s/…/…/' without "
                                "the shell trip, and it participates in the "
                                "diff-review flow unlike bash). A multi-hit "
                                "pattern still needs replace_all or "
                                "expected_replacements — same ambiguity "
                                "contract as literal edits. Empty-matching "
                                "patterns are rejected. Example: pattern "
                                "'log_(\\w+)\\(' → replacement "
                                "'logger.$1(' renames every log_* call "
                                "keeping the level."}}},
                        {"expected_replacements",{{"type","integer"},
                            {"description","If set, edit must match "
                                "exactly this many times or it fails. "
                                "Safer than replace_all for known-count "
                                "refactors — surfaces mismatches as "
                                "errors instead of silent over-replace."}}},
                        {"line",{{"type","integer"},
                            {"description","1-based line number anchor "
                                "for ambiguous matches. If old_text "
                                "could match multiple regions, the one "
                                "closest to this line (within ~200 "
                                "lines) wins. Optional."}}},
                    }},
                }},
    };
}

const util::ArgSpec<EditArgs>& kEditArgs() {
    static const util::ArgSpec<EditArgs> spec = [] {
        util::ArgSpec<EditArgs> s{
            util::arg(&EditArgs::raw_path, "path",
                      "Absolute or relative path of the existing file. Stream this FIRST.")
                .required("path required"),
            util::arg(&EditArgs::display_description, "display_description",
                      "One-line summary shown in the card while edits stream — e.g. "
                      "'Fix null-deref in auth.cpp'. Stream second."),
            // The flat single-edit form is accepted too (check_edit_args).
            util::arg(&EditArgs::edits_in, "edits", "One or more edits, applied in order.")
                .shape(edits_shape()).advertise_required(),
        };
        s.raw(&EditArgs::raw);
        return s;}();
    return spec;
}

constexpr const char* kEditDescription =
    "Modify an EXISTING file by applying one or more targeted text "
    "substitutions. PREFER this tool over `write` whenever you are "
    "changing only part of a file — it streams less data and produces "
    "a reviewable diff. Pass `edits: [{old_text, new_text}, ...]`; "
    "every edit is applied in order. `old_text` is matched FUZZILY "
    "using line-level edit-distance — minor whitespace, indentation, "
    "smart-quote / dash, and single-character typo drift between the "
    "snippet you saw and the file on disk are tolerated automatically. "
    "Match the snippet as faithfully as you can; if `old_text` could "
    "plausibly refer to more than one region of the file, add "
    "surrounding context to disambiguate, OR pass `line: N` (1-based) "
    "to anchor the match near a known line. To replace multiple "
    "occurrences pass either `replace_all: true` (replace every hit) "
    "or `expected_replacements: N` (replace exactly N hits, fail if "
    "the count differs — safer for refactors). No-op edits (old_text "
    "== new_text) are silently skipped, not errors. Include a brief "
    "`display_description` (e.g. 'Fix null-deref in auth.cpp') — it "
    "shows in the card while edits stream.";

} // namespace (edit)

// ═══════════════════════════════════════════════════════════════════════════
//  apply_patch — apply a unified-diff patch to ONE file, fuzzy-located.
// ═══════════════════════════════════════════════════════════════════════════
//
// Models are fluent in unified diff; this is the multi-hunk editing idiom
// `edit` can't express as a single call. Each hunk's context+`-` lines become
// a fuzzy `needle` and its context+`+` lines the replacement, then we reuse
// the EXACT fuzzy_find machinery `edit` uses — so a hunk still lands after the
// file has drifted from the line numbers in its `@@` header (the header line
// numbers become hints, not hard requirements). All hunks apply atomically:
// if ANY hunk can't be located unambiguously, nothing is written.

namespace {

struct Hunk {
    std::string before;   // context + removed lines (the match target)
    std::string after;    // context + added lines (the replacement)
    long        old_start = 0;  // from @@ -old_start,.. (1-based line hint)
    int         index = 0;      // 1-based hunk number for diagnostics
    bool        old_no_eol = false;  // "\ No newline" after a -/space line
    bool        new_no_eol = false;  // "\ No newline" after a +/space line
};

struct ApplyPatchArgs {
    std::string         raw_path;
    std::string         display_description;
    std::string         patch;
    std::optional<util::WorkspacePath> path;
    util::Bounds        bounds{};      // multi-file mode: resolve per-op paths
};

// A unified-diff body line: strip the leading marker, keep the text. Handles
// the "\ No newline at end of file" sentinel by ignoring it.
[[nodiscard]] std::vector<Hunk> parse_hunks(std::string_view patch,
                                            std::string& err) {
    std::vector<Hunk> hunks;
    std::vector<std::string> lines;
    { std::size_t s = 0, n;
      while ((n = patch.find('\n', s)) != std::string_view::npos) {
          lines.emplace_back(patch.substr(s, n - s)); s = n + 1; }
      if (s < patch.size()) lines.emplace_back(patch.substr(s)); }

    int hunk_no = 0;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        const std::string& ln = lines[i];
        // Skip file headers (---, +++, diff, index) — single-file tool.
        if (ln.rfind("@@", 0) != 0) continue;
        // Parse `@@ -a,b +c,d @@` for the old_start hint.
        Hunk h; h.index = ++hunk_no;
        { auto minus = ln.find('-');
          if (minus != std::string::npos)
              h.old_start = std::strtol(ln.c_str() + minus + 1, nullptr, 10); }
        // Consume body lines until the next @@ or EOF.
        for (++i; i < lines.size(); ++i) {
            const std::string& b = lines[i];
            if (b.rfind("@@", 0) == 0) { --i; break; }
            if (b.rfind("\\ No newline", 0) == 0) {   // sentinel
                const std::string& prev = lines[i - 1];
                const char pm = prev.empty() ? ' ' : prev[0];
                auto chop = [](std::string& s) {
                    if (!s.empty() && s.back() == '\n') s.pop_back(); };
                if (pm == '-' || pm == ' ') { chop(h.before); h.old_no_eol = true; }
                if (pm == '+' || pm == ' ') { chop(h.after);  h.new_no_eol = true; }
                continue;
            }
            if (b.empty()) { h.before += "\n"; h.after += "\n"; continue; }
            char mk = b[0];
            std::string body = b.substr(1);
            if      (mk == ' ') { h.before += body; h.before += "\n";
                                  h.after  += body; h.after  += "\n"; }
            else if (mk == '-') { h.before += body; h.before += "\n"; }
            else if (mk == '+') { h.after  += body; h.after  += "\n"; }
            else {
                // A line with no marker inside a hunk is malformed unified
                // diff; treat as context to be forgiving (some tools emit
                // bare lines for blank context).
                h.before += b; h.before += "\n";
                h.after  += b; h.after  += "\n";
            }
        }
        if (h.before.empty() && h.after.empty()) continue;   // empty hunk
        hunks.push_back(std::move(h));
    }
    if (hunks.empty())
        err = "no @@ hunks found in the patch. Provide a unified diff "
              "(hunks starting with `@@ -a,b +c,d @@`); file headers "
              "(--- / +++) are optional and ignored — this tool patches the "
              "single file given by `path`.";
    return hunks;
}

struct HunkMatch { int index; std::string strategy; bool exact; int lo, hi; };
struct HunksApplied { std::string updated; std::vector<HunkMatch> matches; };

const char* const kStaleInexact =
    "the file changed on disk since you last read it; re-read it "
    "before editing (exact, unique matches are still allowed). "
    "Nothing was written.";

// Apply parsed hunks to `file` (raw bytes, BOM/CRLF/EOF handled here).
// Pure: no IO. `disp` names the file in diagnostics.
std::expected<HunksApplied, ToolError>
apply_hunks(std::string file, std::vector<Hunk> hunks, std::string_view disp,
            bool stale) {
    std::string bom;
    if (std::string_view(file).starts_with(kBom)) {
        bom = std::string(kBom); file.erase(0, kBom.size());
    }
    bool markers = false;
    for (const auto& h : hunks) markers |= h.old_no_eol || h.new_no_eol;
    // No markers: keep the file's trailing-newline state. Pad a missing final
    // newline so \n-terminated hunk lines match, and strip it afterwards.
    const bool pad = !markers && !file.empty() && file.back() != '\n';
    const bool file_crlf = dominant_crlf(file);
    if (pad) file += file_crlf ? "\r\n" : "\n";
    const std::string& original = file;

    struct Span { std::size_t pos, len; std::string replacement; int hunk; };
    std::vector<Span> spans;
    std::vector<HunkMatch> matches;
    spans.reserve(hunks.size());
    if (file_crlf) {
        const auto to_crlf = [](const std::string& s) {
            std::string out;
            out.reserve(s.size() + s.size() / 40);
            for (std::size_t k = 0; k < s.size(); ++k) {
                if (s[k] == '\n' && (k == 0 || s[k - 1] != '\r')) out.push_back('\r');
                out.push_back(s[k]);
            }
            return out;
        };
        for (auto& h : hunks) { h.before = to_crlf(h.before); h.after = to_crlf(h.after); }
    }
    bool any_inexact = false;
    for (const auto& h : hunks) {
        // A pure-insertion hunk (no `before`) has nothing to fuzzy-match;
        // reject rather than guess a location.
        if (h.before.empty())
            return std::unexpected(ToolError::invalid_args(std::format(
                "hunk #{} is a pure insertion with no context lines \u2014 "
                "apply_patch can't place it unambiguously. Add a few context "
                "lines around the insertion, or use `edit`.", h.index)));
        auto fm = util::fuzzy_find(original, h.before, h.after,
                                   static_cast<std::uint32_t>(
                                       h.old_start > 0 ? h.old_start : 0));
        if (!fm.ok) {
            if (fm.count > 1)
                return std::unexpected(ToolError::ambiguous(std::format(
                    "hunk #{} matched {} locations \xe2\x80\x94 its context isn't "
                    "unique. Widen the context lines in that hunk.",
                    h.index, fm.count)));
            if (fm.far_from_hint_line)
                return std::unexpected(ToolError::no_match(std::format(
                    "hunk #{} says it belongs near line {}, but the only "
                    "approximate match is at line {} \xe2\x80\x94 too far to trust. "
                    "Either the patch is stale or that is a different region "
                    "that happens to look similar. Re-read {} and regenerate "
                    "the diff; if line {} really is the target, say so with an "
                    "accurate @@ header.",
                    h.index, h.old_start, fm.far_from_hint_line,
                    disp, fm.far_from_hint_line)));
            return std::unexpected(ToolError::no_match(std::format(
                "hunk #{} did not match the file (context/removed lines not "
                "found, even fuzzily). The file may have moved on from the "
                "patch's base \u2014 re-read {} and regenerate the diff.",
                h.index, disp)));
        }
        if (h.old_no_eol && (fm.pos + fm.len != original.size()
                             || original.ends_with('\n')))
            return std::unexpected(ToolError::no_match(std::format(
                "hunk #{} says the old side has no newline at end of file, but "
                "it did not match at a newline-less EOF of {}.", h.index, disp)));
        MatchInfo mi;
        classify_fuzzy(mi, original, h.before, fm);
        any_inexact |= !mi.exact;
        matches.push_back({h.index, mi.strategy, mi.exact,
                           line_of_offset(original, fm.pos),
                           line_of_offset(original, fm.pos + (fm.len ? fm.len - 1 : 0))});
        std::string repl = fm.adjusted_new_text.empty() ? h.after
                                                         : fm.adjusted_new_text;
        spans.push_back({fm.pos, fm.len, std::move(repl), h.index});
    }
    if (stale && any_inexact)
        return std::unexpected(ToolError::invalid_args(kStaleInexact));

    // Reject overlapping hunks (two hunks that located to the same region).
    std::sort(spans.begin(), spans.end(),
              [](const Span& x, const Span& y){ return x.pos < y.pos; });
    for (std::size_t i = 1; i < spans.size(); ++i)
        if (spans[i].pos < spans[i-1].pos + spans[i-1].len)
            return std::unexpected(ToolError::ambiguous(std::format(
                "hunks #{} and #{} located to overlapping regions \u2014 the "
                "patch is inconsistent with the file. Regenerate it from the "
                "current contents.", spans[i-1].hunk, spans[i].hunk)));

    // Splice bottom-up so earlier offsets stay valid.
    std::string updated = original;
    for (auto it = spans.rbegin(); it != spans.rend(); ++it)
        updated.replace(it->pos, it->len, it->replacement);
    if (pad) {
        if (updated.ends_with("\r\n") && file_crlf) updated.resize(updated.size() - 2);
        else if (updated.ends_with('\n')) updated.pop_back();
    }
    return HunksApplied{bom + updated, std::move(matches)};
}

// Validate + read an existing file for patching (same checks for single- and
// multi-file mode).
std::expected<std::string, ToolError>
load_for_patch(const Call& call, const util::WorkspacePath& wp) {
    const auto& p = wp.path();
    const auto st = call.fs().stat(p);
    if (!st.exists)
        return std::unexpected(ToolError::not_found(
            "file not found: " + wp.string()
            + ". apply_patch modifies an existing file; use `write` to create "
              "a new one."));
    if (!st.regular)
        return std::unexpected(ToolError::not_a_file(
            "not a regular file: " + wp.string()));
    constexpr std::uintmax_t kMaxBytes = 1024u * 1024u;
    if (st.size > kMaxBytes)
        return std::unexpected(ToolError::too_large(std::format(
            "file is {} KiB (> 1 MiB apply_patch cap).", st.size / 1024)));
    if (util::is_binary_file(call.fs(), p))
        return std::unexpected(ToolError::binary(
            "refusing to patch binary file: " + wp.string()));
    std::string original;
    try { original = util::read_file(call.fs(), p); }
    catch (...) { return std::unexpected(ToolError::io(
        "cannot read " + wp.string())); }
    if (original.find('\0') != std::string::npos)
        return std::unexpected(ToolError::binary(
            "refusing to patch binary file: " + wp.string()));
    return original;
}

std::expected<std::vector<Hunk>, ToolError> parse_hunks_checked(std::string_view patch) {
    std::string err;
    auto hunks = parse_hunks(std::string(patch), err);
    if (hunks.empty())
        return std::unexpected(ToolError::invalid_args(std::move(err)));
    // Cap the hunk count: each runs a bounded fuzzy_find, but thousands of
    // hunks multiply that into a minutes-long apply.
    constexpr std::size_t kMaxHunks = 256;
    if (hunks.size() > kMaxHunks)
        return std::unexpected(ToolError::invalid_args(std::format(
            "patch has {} hunks (> {} cap) — that's far more than a real edit to "
            "a file this size. Split it into smaller patches, or use `edit` for "
            "targeted changes.", hunks.size(), kMaxHunks)));
    return hunks;
}

std::string render_matches(const std::vector<HunkMatch>& ms) {
    std::string info, warn;
    for (const auto& m : ms) {
        info += std::format("\n  hunk #{}: {} (lines {}-{})", m.index, m.strategy,
                            m.lo, m.hi);
        if (!m.exact)
            warn += std::format("\n\xe2\x9a\xa0  hunk #{} matched {} at lines {}-{} "
                                "\u2014 verify the diff.", m.index, m.strategy,
                                m.lo, m.hi);
    }
    std::string out = "\n\nMatch:" + info;
    if (!warn.empty()) out += "\n" + warn;
    return out;
}

ExecResult run_apply_patch_multi(const Call& call, const ApplyPatchArgs& a);

ExecResult run_apply_patch(const Call& call, const ApplyPatchArgs& a) {
    if (!a.path) return run_apply_patch_multi(call, a);
    const auto& p = a.path->path();
    auto orig_r = load_for_patch(call, *a.path);
    if (!orig_r) return std::unexpected(std::move(orig_r.error()));
    const std::string original = std::move(*orig_r);
    auto hunks_r = parse_hunks_checked(a.patch);
    if (!hunks_r) return std::unexpected(std::move(hunks_r.error()));
    const auto& hunks = *hunks_r;

    const bool is_stale = staleness(call, p) == util::StaleVerdict::Stale;
    std::string stale_note;
    if (is_stale)
        stale_note =
            "\xe2\x9a\xa0  The file changed on disk since a tool last observed "
            "it this session. The patch was applied to the CURRENT bytes; "
            "re-read if the result looks wrong.\n\n";
    auto res = apply_hunks(original, hunks, a.path->string(), is_stale);
    if (!res) return std::unexpected(std::move(res.error()));
    const std::string updated = std::move(res->updated);

    if (updated == original)
        return ToolOutput{stale_note + "Patch produced no change \u2014 the file "
            "already matches the patched state.", std::nullopt};

    auto d = diff::compute(a.path->string(), original, updated);
    if (auto werr = util::write_file(*a.path, updated); !werr.empty())
        return std::unexpected(ToolError::io(werr));
    { std::error_code mt; auto nm = call.fs().stat(p).mtime;
      if (!mt) record_written(call, p, nm,
                   static_cast<std::uintmax_t>(updated.size()),
                   util::cheap_content_hash(updated)); }

    std::string unified = diff::render_unified(d);
    // Live line locator: first changed line of each hunk (skip leading context).
    auto first_changed_line = [](const auto& h) -> int {
        int ln = h.new_start;
        std::size_t pos = 0;
        const std::string& body = h.patch;
        while (pos < body.size()) {
            std::size_t eol = body.find('\n', pos);
            if (eol == std::string::npos) eol = body.size();
            char c = body[pos];
            if (c == '+' || c == '-') break;
            if (c == ' ') ++ln;
            pos = eol + 1;
        }
        return ln;
    };
    std::string where;
    {
        std::vector<int> starts;
        for (const auto& h : d.hunks) starts.push_back(first_changed_line(h));
        if (starts.size() == 1) {
            where = std::format(" at line {}", starts[0]);
        } else if (!starts.empty()) {
            where = " at lines ";
            const std::size_t show = std::min<std::size_t>(starts.size(), 6);
            for (std::size_t i = 0; i < show; ++i)
                where += (i ? ", " : "") + std::to_string(starts[i]);
            if (starts.size() > show)
                where += std::format(", +{} more", starts.size() - show);
        }
    }
    std::ostringstream msg;
    if (!stale_note.empty()) msg << stale_note;
    msg << "Patched " << a.path->string() << " (" << d.added << "+ "
        << d.removed << "-, " << hunks.size() << " hunk"
        << (hunks.size()==1?"":"s") << where << "):\n\n```diff\n" << unified;
    if (unified.empty() || unified.back() != '\n') msg << "\n";
    msg << "```" << render_matches(res->matches);

    FileChange change = make_change(a.path->string(), original, updated);
    return ToolOutput{msg.str(), std::move(change)};
}

// ---- multi-file envelope --------------------------------------------------
struct FileOp {
    enum Kind { Add, Update, Delete } kind = Update;
    std::string path, move_to;
    std::string body;   // Add: content; Update: hunk text (@@ ...)
};

std::vector<std::string> split_lines_keep(std::string_view s) {
    std::vector<std::string> out;
    std::size_t pos = 0;
    while (pos < s.size()) {
        auto eol = s.find('\n', pos);
        if (eol == std::string_view::npos) eol = s.size();
        std::string l(s.substr(pos, eol - pos));
        if (!l.empty() && l.back() == '\r') l.pop_back();
        out.push_back(std::move(l));
        pos = eol + 1;
    }
    return out;
}

std::expected<std::vector<FileOp>, ToolError> parse_v4a(std::string_view patch) {
    std::vector<FileOp> ops;
    FileOp* cur = nullptr;
    auto starts = [](const std::string& l, std::string_view p) { return l.rfind(p, 0) == 0; };
    for (const auto& l : split_lines_keep(patch)) {
        if (starts(l, "*** Begin Patch") || starts(l, "*** End of File")) continue;
        if (starts(l, "*** End Patch")) break;
        if (starts(l, "*** Add File: "))    { ops.push_back({FileOp::Add, l.substr(14), {}, {}}); cur = &ops.back(); continue; }
        if (starts(l, "*** Update File: ")) { ops.push_back({FileOp::Update, l.substr(17), {}, {}}); cur = &ops.back(); continue; }
        if (starts(l, "*** Delete File: ")) { ops.push_back({FileOp::Delete, l.substr(17), {}, {}}); cur = nullptr; continue; }
        if (starts(l, "*** Move to: ")) {
            if (!cur || cur->kind != FileOp::Update)
                return std::unexpected(ToolError::invalid_args("`*** Move to:` must follow `*** Update File:`"));
            cur->move_to = l.substr(13); continue;
        }
        if (!cur) { if (l.empty()) continue;
            return std::unexpected(ToolError::invalid_args("unexpected line outside a file section: " + l)); }
        if (cur->kind == FileOp::Add) {
            if (!l.empty() && l[0] != '+')
                return std::unexpected(ToolError::invalid_args(
                    "`*** Add File: " + cur->path + "` lines must start with '+'"));
            cur->body += (l.empty() ? "" : l.substr(1)) + "\n";
        } else {
            if (cur->body.empty() && !starts(l, "@@")) cur->body += "@@\n";
            cur->body += l + "\n";
        }
    }
    if (ops.empty()) return std::unexpected(ToolError::invalid_args("patch envelope has no file sections"));
    return ops;
}

std::expected<std::vector<FileOp>, ToolError> parse_unified_multi(std::string_view patch) {
    std::vector<FileOp> ops;
    auto lines = split_lines_keep(patch);
    auto strip = [](std::string p) {
        if (auto t = p.find('\t'); t != std::string::npos) p.resize(t);
        if (p.rfind("a/", 0) == 0 || p.rfind("b/", 0) == 0) p.erase(0, 2);
        return p;
    };
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (lines[i].rfind("--- ", 0) != 0 || i + 1 >= lines.size()
            || lines[i + 1].rfind("+++ ", 0) != 0) {
            if (!ops.empty()) ops.back().body += lines[i] + "\n";
            continue;
        }
        std::string from = strip(lines[i].substr(4)), to = strip(lines[i + 1].substr(4));
        ++i;
        FileOp op;
        if (from == "/dev/null") { op.kind = FileOp::Add; op.path = to; }
        else if (to == "/dev/null") { op.kind = FileOp::Delete; op.path = from; }
        else { op.path = from; if (to != from) op.move_to = to; }
        ops.push_back(std::move(op));
    }
    if (ops.empty()) return std::unexpected(ToolError::invalid_args("no `---`/`+++` file headers found"));
    for (auto& op : ops) {
        if (op.kind != FileOp::Add) continue;
        std::string content; bool no_eol = false;
        for (const auto& l : split_lines_keep(op.body)) {
            if (l.rfind("\\ No newline", 0) == 0) { no_eol = true; continue; }
            if (!l.empty() && l[0] == '+') content += l.substr(1) + "\n";
        }
        if (no_eol && !content.empty()) content.pop_back();
        op.body = std::move(content);
    }
    return ops;
}

ExecResult run_apply_patch_multi(const Call& call, const ApplyPatchArgs& a) {
    const bool v4a = a.patch.find("*** Begin Patch") != std::string::npos;
    auto ops_r = v4a ? parse_v4a(a.patch) : parse_unified_multi(a.patch);
    if (!ops_r) return std::unexpected(std::move(ops_r.error()));
    auto fail = [](const std::string& path, const ToolError& e) {
        ToolError out = e;
        out.detail = std::format("{}: {} Nothing was written.", path, e.detail);
        return std::unexpected(std::move(out));
    };
    struct Planned {
        FileOp op;
        util::WorkspacePath src, dst;
        bool existed = false;
        std::string original, updated;
        std::vector<HunkMatch> matches;
    };
    std::vector<Planned> plan;
    for (auto& op : *ops_r) {
        auto src = util::make_workspace_path_checked(op.path, "apply_patch", a.bounds);
        if (!src) return fail(op.path, src.error());
        Planned pl{op, *src, *src};
        if (!op.move_to.empty()) {
            auto dst = util::make_workspace_path_checked(op.move_to, "apply_patch", a.bounds);
            if (!dst) return fail(op.move_to, dst.error());
            pl.dst = *dst;
        }
        if (op.kind == FileOp::Add) {
            if (call.fs().stat(src->path()).exists)
                return fail(op.path, ToolError::invalid_args("file already exists; use Update."));
            pl.updated = op.body;
        } else {
            auto orig = load_for_patch(call, *src);
            if (!orig) return fail(op.path, orig.error());
            pl.existed = true;
            pl.original = *orig;
            if (op.kind == FileOp::Update && op.body.find("\n-") == std::string::npos
                && op.body.find("\n+") == std::string::npos) {
                pl.updated = pl.original;      // pure move
            } else if (op.kind == FileOp::Update) {
                auto hunks = parse_hunks_checked(op.body);
                if (!hunks) return fail(op.path, hunks.error());
                const bool stale = staleness(call, src->path()) == util::StaleVerdict::Stale;
                auto res = apply_hunks(pl.original, *hunks, op.path, stale);
                if (!res) return fail(op.path, res.error());
                pl.updated = std::move(res->updated);
                pl.matches = std::move(res->matches);
            }
        }
        plan.push_back(std::move(pl));
    }

    // Commit phase. Track what was done so a failure can roll back.
    std::vector<std::size_t> done;
    auto rollback = [&] {
        for (auto it = done.rbegin(); it != done.rend(); ++it) {
            const auto& pl = plan[*it];
            std::error_code ec;
            if (pl.op.kind == FileOp::Add) { call.fs().remove(pl.src.path(), ec); continue; }
            (void)util::write_file(pl.src, pl.original);
            if (pl.dst.path() != pl.src.path()) call.fs().remove(pl.dst.path(), ec);
        }
    };
    for (std::size_t i = 0; i < plan.size(); ++i) {
        auto& pl = plan[i];
        std::string werr;
        if (pl.op.kind == FileOp::Delete) {
            std::error_code ec;
            call.fs().remove(pl.src.path(), ec);
            if (ec) werr = ec.message();
        } else {
            werr = util::write_file(pl.dst, pl.updated);
            if (werr.empty() && pl.dst.path() != pl.src.path()) {
                std::error_code ec;
                call.fs().remove(pl.src.path(), ec);
                if (ec) { werr = ec.message(); done.push_back(i); }
            }
        }
        if (!werr.empty()) {
            rollback();
            return std::unexpected(ToolError::io(std::format(
                "writing {} failed: {}; earlier files were restored.", pl.op.path, werr)));
        }
        done.push_back(i);
        if (pl.op.kind != FileOp::Delete) {
            const auto& q = pl.dst.path();
            record_written(call, q, call.fs().stat(q).mtime,
                        static_cast<std::uintmax_t>(pl.updated.size()),
                        util::cheap_content_hash(pl.updated));
        }
    }

    std::ostringstream sum, diffs;
    for (const auto& pl : plan) {
        const std::string shown = pl.dst.string();
        auto d = diff::compute(shown, pl.original, pl.updated);
        const char* verb = pl.op.kind == FileOp::Add ? "Added"
                         : pl.op.kind == FileOp::Delete ? "Deleted"
                         : pl.dst.path() != pl.src.path() ? "Moved" : "Updated";
        sum << verb << " " << pl.src.string();
        if (pl.dst.path() != pl.src.path()) sum << " -> " << shown;
        sum << " (+" << d.added << " -" << d.removed << ")\n";
        std::string u = diff::render_unified(d);
        if (!u.empty()) {
            diffs << "\n```diff\n" << u;
            if (u.back() != '\n') diffs << "\n";
            diffs << "```";
        }
        if (!pl.matches.empty()) diffs << render_matches(pl.matches);
    }
    return ToolOutput{std::format("Applied patch to {} file{}:\n{}{}", plan.size(),
                                  plan.size() == 1 ? "" : "s", sum.str(), diffs.str()),
                      std::nullopt};
}

std::expected<ApplyPatchArgs, ToolError> check_apply_patch_args(ApplyPatchArgs a,
                                                                const util::Bounds& b) {
    if (a.raw_path.empty()) {
        const bool v4a = a.patch.find("*** Begin Patch") != std::string::npos;
        const bool uni = a.patch.find("+++ ") != std::string::npos
                      && a.patch.find("--- ") != std::string::npos;
        if (!v4a && !uni)
            return std::unexpected(ToolError::invalid_args(
                "`path` is required unless the patch carries file headers "
                "(`*** Begin Patch` envelope or `--- a/x` / `+++ b/x`)."));
        a.bounds = b;
        return a;
    }
    auto wp = util::make_workspace_path_checked(a.raw_path, "apply_patch", b);
    if (!wp) return std::unexpected(std::move(wp.error()));
    a.path = std::move(*wp);
    return a;
}

const util::ArgSpec<ApplyPatchArgs>& kApplyPatchArgs() {
    static const util::ArgSpec<ApplyPatchArgs> spec = [] {
        util::ArgSpec<ApplyPatchArgs> s{
            util::arg(&ApplyPatchArgs::raw_path, "path", "File to patch. Stream FIRST. Omit only for a multi-file patch (`*** Begin Patch` envelope or `---`/`+++` headers)."),
            util::arg(&ApplyPatchArgs::display_description, "display_description",
                      "One-line summary shown in the card. Stream second."),
            util::arg(&ApplyPatchArgs::patch, "patch", "A unified diff for THIS file: one or more hunks starting with `@@ -a,b +c,d @@`, body lines prefixed ` ` (context), `-` (remove), `+` (add). File headers (--- / +++) are optional and ignored. Hunks are fuzzy-located (the @@ line numbers are hints), so a patch still applies after the file drifts; every hunk needs \u22651 context line and all hunks apply atomically (any miss \u2192 nothing written).")
                .required("`patch` is required"),
        };
        return s;}();
    return spec;
}

} // namespace

void register_edit_tool(Shells& sh) {
    sh.add("edit", kEditDescription, kEditArgs().schema(),
           EffectSet{Effect::ReadFs, Effect::WriteFs},
           body<EditArgs>(run_edit, kEditArgs(), check_edit_args), 40'000);

    sh.add("apply_patch",
        "Apply a unified-diff PATCH to one existing file \u2014 the multi-hunk "
        "editing idiom `edit` can't express in a single call. Give a `patch` "
        "whose hunks start with `@@ \u2026 @@` and whose body lines are ` `/"
        "`-`/`+`; each hunk is FUZZY-located by its context + removed lines "
        "(reusing edit's matcher), so the diff still applies after the file "
        "has drifted from the line numbers in its headers. All hunks apply "
        "atomically: if any can't be placed unambiguously, nothing is "
        "written. Produces a reviewable diff card like `edit`. Use `edit` for "
        "a one-off substitution, `apply_patch` when you already have a diff. "
        "MULTI-FILE: omit `path` and pass either a Codex envelope "
        "(`*** Begin Patch` / `*** Add File: p` (+lines) / `*** Update File: p` "
        "[+ `*** Move to: q`] with `@@` hunks / `*** Delete File: p` / "
        "`*** End Patch`) or a unified diff with `--- a/x` / `+++ b/x` headers "
        "(/dev/null = add/delete). Every file is computed first; if any fails "
        "nothing is written.",
        kApplyPatchArgs().schema(),
        EffectSet{Effect::ReadFs, Effect::WriteFs},
        body<ApplyPatchArgs>(run_apply_patch, kApplyPatchArgs(), check_apply_patch_args), 40'000);
}

} // namespace mcp::tools::detail
