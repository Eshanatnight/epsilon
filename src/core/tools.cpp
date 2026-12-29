#include "core/tools.hpp"
#include "core/image.hpp"
#include "core/json_util.hpp"
#include "core/process.hpp"
#include "core/truncate.hpp"

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <fcntl.h>
#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>
#endif
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <regex>
#include <sstream>

static std::mutex& file_mutex_for(const std::string& canonical_path) {
  static std::mutex map_mtx;
  static std::map<std::string, std::shared_ptr<std::mutex>> mutexes;
  std::lock_guard<std::mutex> lock(map_mtx);
  auto& ptr = mutexes[canonical_path];
  if (!ptr) ptr = std::make_shared<std::mutex>();
  return *ptr;
}

template <typename Fn>
static auto with_file_mutation_lock(const std::string& canonical_path, Fn&& fn) {
  std::lock_guard<std::mutex> lock(file_mutex_for(canonical_path));
  return fn();
}

static ToolResult make_tool_error(const std::string& msg) {
  return {.content = {{.type = "text", .text = msg}}, .details = nullptr, .is_error = true};
}

static ToolResult make_tool_text(const std::string& msg, const nlohmann::json& details = nullptr) {
  return {.content = {{.type = "text", .text = msg}}, .details = details, .is_error = false};
}

static std::string resolve_tool_path(const std::string& raw, const std::string& cwd) {
  std::filesystem::path p(expand_tilde(raw));
  if (p.is_relative()) {
    p = std::filesystem::path(cwd.empty() ? std::filesystem::current_path().string() : cwd) / p;
  }
  return p.lexically_normal().string();
}

static std::string detect_image_mime(const std::filesystem::path& p) {
  const std::string ext = to_lower_str(p.extension().string());
  if (ext == ".jpg" || ext == ".jpeg") return "image/jpeg";
  if (ext == ".png") return "image/png";
  if (ext == ".gif") return "image/gif";
  if (ext == ".webp") return "image/webp";
  if (ext == ".bmp") return "image/bmp";
  return "";
}

static std::string read_file_bytes(const std::filesystem::path& p, std::error_code& ec) {
  std::ifstream ifs(p, std::ios::binary | std::ios::ate);
  if (!ifs) {
    ec = std::make_error_code(std::errc::io_error);
    return {};
  }
  const auto size = ifs.tellg();
  if (size < 0) return {};
  std::string buf(static_cast<std::size_t>(size), '\0');
  ifs.seekg(0);
  if (!ifs.read(buf.data(), size)) {
    ec = std::make_error_code(std::errc::io_error);
    return {};
  }
  return buf;
}

static bool glob_match(std::string_view pattern, std::string_view text) {
  std::size_t pi = 0, ti = 0, star = std::string_view::npos, match = 0;
  while (ti < text.size()) {
    if (pi < pattern.size() && (pattern[pi] == '?' || pattern[pi] == text[ti])) {
      ++pi;
      ++ti;
    } else if (pi < pattern.size() && pattern[pi] == '*') {
      star = pi++;
      match = ti;
    } else if (star != std::string_view::npos) {
      pi = star + 1;
      ti = ++match;
    } else {
      return false;
    }
  }
  while (pi < pattern.size() && pattern[pi] == '*') ++pi;
  return pi == pattern.size();
}

static bool command_exists(const std::string& name) {
  const char* path_env = std::getenv("PATH");
  if (!path_env) return false;
  const std::string_view pv(path_env);
#if defined(_WIN32)
  constexpr char kSep = ';';
#else
  constexpr char kSep = ':';
#endif
  std::size_t pos = 0;
  while (pos <= pv.size()) {
    std::size_t sep = pv.find(kSep, pos);
    if (sep == std::string_view::npos) sep = pv.size();
    const std::string_view dir = pv.substr(pos, sep - pos);
    if (!dir.empty()) {
#if defined(_WIN32)
      static constexpr const char* kExts[] = {"", ".exe", ".cmd", ".bat", ".com"};
      std::error_code ec;
      for (const char* ext : kExts) {
        if (std::filesystem::exists(std::filesystem::path(dir) / (name + ext), ec)) return true;
      }
#else
      if (::access((std::filesystem::path(dir) / name).c_str(), X_OK) == 0) return true;
#endif
    }
    if (sep == pv.size()) break;
    pos = sep + 1;
  }
  return false;
}

std::string build_unified_diff(const std::string& old_text, const std::string& new_text, int context_lines,
                               int* first_changed_line) {
  auto split = [](const std::string& s) {
    std::vector<std::string> v;
    std::size_t start = 0;
    while (start <= s.size()) {
      const std::size_t nl = s.find('\n', start);
      if (nl == std::string::npos) {
        std::string line = s.substr(start);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (start != s.size() || !line.empty()) v.push_back(std::move(line));
        break;
      }
      std::string line = s.substr(start, nl - start);
      if (!line.empty() && line.back() == '\r') line.pop_back();
      v.push_back(std::move(line));
      start = nl + 1;
    }
    return v;
  };

  const auto old_lines = split(old_text);
  const auto new_lines = split(new_text);

  std::size_t prefix = 0;
  while (prefix < old_lines.size() && prefix < new_lines.size() && old_lines[prefix] == new_lines[prefix]) ++prefix;
  std::size_t suffix = 0;
  while (suffix + prefix < old_lines.size() && suffix + prefix < new_lines.size() &&
         old_lines[old_lines.size() - 1 - suffix] == new_lines[new_lines.size() - 1 - suffix]) {
    ++suffix;
  }

  if (prefix == old_lines.size() && prefix == new_lines.size()) {
    if (first_changed_line) *first_changed_line = 0;
    return "";
  }

  struct DiffOp {
    char op; // ' ', '-', '+'
    int old_idx; // 0-based
    int new_idx; // 0-based
    std::string text;
  };
  std::vector<DiffOp> ops;
  ops.reserve(old_lines.size() + new_lines.size());

  for (std::size_t i = 0; i < prefix; ++i) {
    ops.push_back({' ', static_cast<int>(i), static_cast<int>(i), old_lines[i]});
  }

  const std::size_t m = old_lines.size() - prefix - suffix;
  const std::size_t n = new_lines.size() - prefix - suffix;
  if (m > 0 && n > 0 && m <= 4000000 / n) {
    std::vector<int> dp((m + 1) * (n + 1), 0);
    auto at = [&](std::size_t i, std::size_t j) -> int& {
      return dp[i * (n + 1) + j];
    };
    for (std::size_t i = m; i > 0; --i) {
      for (std::size_t j = n; j > 0; --j) {
        if (old_lines[prefix + i - 1] == new_lines[prefix + j - 1]) {
          at(i - 1, j - 1) = 1 + at(i, j);
        } else {
          at(i - 1, j - 1) = std::max(at(i, j - 1), at(i - 1, j));
        }
      }
    }
    std::size_t i = 0, j = 0;
    while (i < m && j < n) {
      if (old_lines[prefix + i] == new_lines[prefix + j]) {
        ops.push_back({' ', static_cast<int>(prefix + i), static_cast<int>(prefix + j), old_lines[prefix + i]});
        ++i;
        ++j;
      } else if (at(i + 1, j) >= at(i, j + 1)) {
        ops.push_back({'-', static_cast<int>(prefix + i), static_cast<int>(prefix + j), old_lines[prefix + i]});
        ++i;
      } else {
        ops.push_back({'+', static_cast<int>(prefix + i), static_cast<int>(prefix + j), new_lines[prefix + j]});
        ++j;
      }
    }
    while (i < m) {
      ops.push_back({'-', static_cast<int>(prefix + i), static_cast<int>(prefix + j), old_lines[prefix + i]});
      ++i;
    }
    while (j < n) {
      ops.push_back({'+', static_cast<int>(prefix + i), static_cast<int>(prefix + j), new_lines[prefix + j]});
      ++j;
    }
  } else {
    for (std::size_t i = 0; i < m; ++i) {
      ops.push_back({'-', static_cast<int>(prefix + i), static_cast<int>(prefix), old_lines[prefix + i]});
    }
    for (std::size_t j = 0; j < n; ++j) {
      ops.push_back({'+', static_cast<int>(prefix + m), static_cast<int>(prefix + j), new_lines[prefix + j]});
    }
  }

  for (std::size_t k = 0; k < suffix; ++k) {
    const int oi = static_cast<int>(old_lines.size() - suffix + k);
    const int ni = static_cast<int>(new_lines.size() - suffix + k);
    ops.push_back({' ', oi, ni, old_lines[static_cast<std::size_t>(oi)]});
  }

  if (first_changed_line) {
    *first_changed_line = 0;
    for (const auto& op : ops) {
      if (op.op != ' ') {
        *first_changed_line = op.new_idx + 1;
        break;
      }
    }
  }

  const int ctx = std::max(0, context_lines);
  std::vector<std::pair<std::size_t, std::size_t>> hunks;
  for (std::size_t i = 0; i < ops.size(); ++i) {
    if (ops[i].op == ' ') continue;
    const std::size_t start = (i > static_cast<std::size_t>(ctx)) ? (i - static_cast<std::size_t>(ctx)) : 0;
    const std::size_t end = std::min(ops.size(), i + static_cast<std::size_t>(ctx) + 1);
    if (!hunks.empty() && start <= hunks.back().second) {
      hunks.back().second = std::max(hunks.back().second, end);
    } else {
      hunks.emplace_back(start, end);
    }
  }

  std::ostringstream oss;
  for (const auto& [hstart, hend] : hunks) {
    int old_start = ops[hstart].old_idx + 1;
    int new_start = ops[hstart].new_idx + 1;
    int old_cnt = 0;
    int new_cnt = 0;
    for (std::size_t k = hstart; k < hend; ++k) {
      if (ops[k].op != '+') ++old_cnt;
      if (ops[k].op != '-') ++new_cnt;
    }
    oss << "@@ -" << old_start << "," << old_cnt << " +" << new_start << "," << new_cnt << " @@\n";
    for (std::size_t k = hstart; k < hend; ++k) {
      oss << ops[k].op << ops[k].text << "\n";
    }
  }
  return oss.str();
}

static std::string normalize_lf(const std::string& s) {
  std::string out;
  out.reserve(s.size());
  for (std::size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '\r' && i + 1 < s.size() && s[i + 1] == '\n') continue;
    out.push_back(s[i]);
  }
  return out;
}

static std::string restore_crlf(const std::string& s) {
  std::string out;
  out.reserve(s.size() + s.size() / 16);
  for (char c : s) {
    if (c == '\n') out.push_back('\r');
    out.push_back(c);
  }
  return out;
}

std::vector<std::string> all_builtin_tool_names() {
  return {"read", "bash", "powershell", "edit", "write", "grep", "find", "ls", "ask_question"};
}

std::vector<std::string> coding_tool_names() {
  return {"read", "bash", "edit", "write", "ask_question"};
}

std::vector<std::string> readonly_tool_names() {
  return {"read", "grep", "find", "ls"};
}

ToolResult tool_read(const nlohmann::json& args, ToolContext& ctx) {
  if (!args.contains("path") || !args["path"].is_string()) {
    return make_tool_error("Missing required parameter: path");
  }
  const std::string path_str = resolve_tool_path(args["path"].get<std::string>(), ctx.cwd);
  const std::filesystem::path p(path_str);
  std::error_code ec;
  if (!std::filesystem::exists(p, ec)) return make_tool_error("File not found: " + path_str);
  if (std::filesystem::is_directory(p, ec)) return make_tool_error("Path is a directory, not a file: " + path_str);

  const std::string mime = detect_image_mime(p);
  if (!mime.empty()) {
    const ProcessedImage img = process_image_file(p, mime, 2000, true);
    if (img.data.empty()) return make_tool_error("Failed to read image file: " + path_str);
    std::string note = "Read image file [" + img.mime_type + "]";
    if (img.width > 0 && img.height > 0) {
      note +=
          " (" + std::to_string(img.width) + "x" + std::to_string(img.height) + (img.resized ? ", resized" : "") + ")";
    }
    return {.content = {{.type = "text", .text = note},
                        {.type = "image", .data = base64_encode(img.data), .mime_type = img.mime_type}},
            .is_error = false};
  }

  std::ifstream ifs(p, std::ios::binary);
  if (!ifs) return make_tool_error("Failed to read file: " + path_str);

  std::size_t start_line = 1;
  if (args.contains("offset") && args["offset"].is_number_integer()) {
    const auto off = args["offset"].get<std::int64_t>();
    if (off < 1) return make_tool_error("offset must be >= 1");
    start_line = static_cast<std::size_t>(off);
  }

  bool has_limit = false;
  std::size_t req_limit = SIZE_MAX;
  if (args.contains("limit") && args["limit"].is_number_integer()) {
    const auto lim = args["limit"].get<std::int64_t>();
    if (lim < 0) return make_tool_error("limit must be >= 0");
    has_limit = true;
    req_limit = static_cast<std::size_t>(lim);
  }

  const std::size_t max_collect_lines =
      has_limit ? std::min(req_limit, DEFAULT_MAX_LINES + 1) : (DEFAULT_MAX_LINES + 1);
  std::string slice;
  std::size_t total_file_lines = 0;
  std::size_t collected_lines = 0;
  std::size_t first_line_bytes = 0;

  std::string cur_line;
  bool any_byte = false;
  bool ended_with_nl = false;
  char chunk[65536];
  while (ifs.read(chunk, sizeof(chunk)) || ifs.gcount() > 0) {
    any_byte = true;
    const std::streamsize n = ifs.gcount();
    ended_with_nl = (n > 0 && chunk[n - 1] == '\n');
    for (std::streamsize k = 0; k < n; ++k) {
      const char ch = chunk[k];
      if (ch == '\n') {
        ++total_file_lines;
        const std::size_t line_no = total_file_lines;
        if (line_no >= start_line && collected_lines < max_collect_lines && slice.size() <= DEFAULT_MAX_BYTES * 2) {
          if (collected_lines == 0) first_line_bytes = cur_line.size();
          else slice.push_back('\n');
          slice.append(cur_line);
          ++collected_lines;
        }
        cur_line.clear();
      } else {
        if (total_file_lines + 1 >= start_line && collected_lines < max_collect_lines &&
            cur_line.size() <= DEFAULT_MAX_BYTES * 2) {
          cur_line.push_back(ch);
        }
      }
    }
  }
  if (!any_byte || ended_with_nl || !cur_line.empty()) {
    ++total_file_lines;
    const std::size_t line_no = total_file_lines;
    if (line_no >= start_line && collected_lines < max_collect_lines && slice.size() <= DEFAULT_MAX_BYTES * 2) {
      if (collected_lines == 0) first_line_bytes = cur_line.size();
      else slice.push_back('\n');
      slice.append(cur_line);
      ++collected_lines;
    }
  }

  if (start_line > total_file_lines) {
    return make_tool_error("Offset " + std::to_string(start_line) + " is beyond end of file (" +
                           std::to_string(total_file_lines) + " lines total)");
  }

  const std::size_t end_line = has_limit ? std::min(total_file_lines, start_line - 1 + req_limit) : total_file_lines;

  const auto trunc = truncate_head(slice);
  if (trunc.first_line_exceeds_limit) {
    return make_tool_text("[Line " + std::to_string(start_line) + " is " + format_size(first_line_bytes) +
                          ", exceeds 50.0KB limit. Use bash: sed -n '" + std::to_string(start_line) + "p' " + path_str +
                          " | head -c 50.0KB]");
  }

  std::string out = trunc.content;
  const std::size_t shown_end = start_line + trunc.output_lines - (trunc.output_lines > 0 ? 1 : 0);
  if (trunc.truncated) {
    const std::string limit_note = (trunc.truncated_by && *trunc.truncated_by == "bytes") ? " (50.0KB limit)" : "";
    out += "\n\n[Showing lines " + std::to_string(start_line) + "-" + std::to_string(shown_end) + " of " +
           std::to_string(total_file_lines) + limit_note + ". Use offset=" + std::to_string(shown_end + 1) +
           " to continue.]";
  } else if (has_limit && end_line < total_file_lines) {
    const std::size_t remaining = total_file_lines - end_line;
    out += "\n\n[" + std::to_string(remaining) + " more lines in file. Use offset=" + std::to_string(end_line + 1) +
           " to continue.]";
  }
  return make_tool_text(out);
}

ToolResult tool_write(const nlohmann::json& args, ToolContext& ctx) {
  if (!args.contains("path") || !args["path"].is_string()) return make_tool_error("Missing required parameter: path");
  if (!args.contains("content") || !args["content"].is_string())
    return make_tool_error("Missing required parameter: content");
  const std::string raw_path = args["path"].get<std::string>();
  const std::string path_str = resolve_tool_path(raw_path, ctx.cwd);
  const std::string content = args["content"].get<std::string>();

  return with_file_mutation_lock(path_str, [&]() -> ToolResult {
    const std::filesystem::path p(path_str);
    std::error_code ec;
    if (p.has_parent_path()) {
      std::filesystem::create_directories(p.parent_path(), ec);
      if (ec) return make_tool_error("Failed to create parent directories: " + ec.message());
    }
    std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
    if (!ofs) return make_tool_error("Failed to open file for writing: " + path_str);
    ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
    if (!ofs) return make_tool_error("Failed to write file: " + path_str);
    return make_tool_text("Successfully wrote to " + raw_path);
  });
}

ToolResult tool_edit(const nlohmann::json& args, ToolContext& ctx) {
  if (!args.contains("path") || !args["path"].is_string()) return make_tool_error("Missing required parameter: path");
  const std::string raw_path = args["path"].get<std::string>();
  const std::string path_str = resolve_tool_path(raw_path, ctx.cwd);

  struct EditOp {
    std::string old_text;
    std::string new_text;
  };
  std::vector<EditOp> edits;

  if (args.contains("edits")) {
    nlohmann::json edits_json = args["edits"];
    if (edits_json.is_string()) {
      try {
        edits_json = nlohmann::json::parse(edits_json.get<std::string>());
      } catch (const nlohmann::json::exception&) {
        return make_tool_error("Invalid JSON in edits parameter");
      }
    }
    if (edits_json.is_object()) {
      edits.push_back({edits_json.value("oldText", ""), edits_json.value("newText", "")});
    } else if (edits_json.is_array()) {
      for (const auto& item : edits_json) {
        if (!item.is_object() || !item.contains("oldText") || !item.contains("newText")) {
          return make_tool_error("Each edit must have oldText and newText strings");
        }
        edits.push_back({item["oldText"].get<std::string>(), item["newText"].get<std::string>()});
      }
    } else {
      return make_tool_error("edits must be an array of {oldText, newText}");
    }
  } else if (args.contains("oldText") && args.contains("newText")) {
    edits.push_back({args["oldText"].get<std::string>(), args["newText"].get<std::string>()});
  } else {
    return make_tool_error("Missing required parameter: edits");
  }
  if (edits.empty()) return make_tool_error("edits array must not be empty");

  return with_file_mutation_lock(path_str, [&]() -> ToolResult {
    const std::filesystem::path p(path_str);
    std::error_code ec;
    if (!std::filesystem::exists(p, ec)) return make_tool_error("File not found: " + raw_path);
    const std::string raw = read_file_bytes(p, ec);
    if (ec) return make_tool_error("Failed to read file: " + raw_path);

    const bool has_bom = raw.size() >= 3 && static_cast<unsigned char>(raw[0]) == 0xEF &&
                         static_cast<unsigned char>(raw[1]) == 0xBB && static_cast<unsigned char>(raw[2]) == 0xBF;
    const std::string body = has_bom ? raw.substr(3) : raw;
    const bool uses_crlf = body.find("\r\n") != std::string::npos;
    const std::string norm = normalize_lf(body);

    struct MatchSpan {
      std::size_t start;
      std::size_t len;
      std::string replacement;
    };
    std::vector<MatchSpan> spans;
    spans.reserve(edits.size());

    for (std::size_t i = 0; i < edits.size(); ++i) {
      const std::string needle = normalize_lf(edits[i].old_text);
      if (needle.empty()) return make_tool_error("edits[" + std::to_string(i) + "].oldText must not be empty");
      const std::size_t first = norm.find(needle);
      if (first == std::string::npos) {
        return make_tool_error("Could not find exact match for edits[" + std::to_string(i) + "].oldText in " +
                               raw_path);
      }
      if (norm.find(needle, first + 1) != std::string::npos) {
        return make_tool_error("Found multiple matches for edits[" + std::to_string(i) + "].oldText in " + raw_path +
                               ". Provide more surrounding context to make it unique.");
      }
      spans.push_back({first, needle.size(), normalize_lf(edits[i].new_text)});
    }

    std::sort(spans.begin(), spans.end(), [](const MatchSpan& a, const MatchSpan& b) { return a.start < b.start; });
    for (std::size_t i = 1; i < spans.size(); ++i) {
      if (spans[i].start < spans[i - 1].start + spans[i - 1].len)
        return make_tool_error("Edits overlap in " + raw_path);
    }

    std::string updated;
    updated.reserve(norm.size());
    std::size_t cursor = 0;
    const std::size_t first_changed_line =
        1 + static_cast<std::size_t>(
                std::count(norm.begin(), norm.begin() + static_cast<std::ptrdiff_t>(spans[0].start), '\n'));
    for (const auto& sp : spans) {
      updated.append(norm.data() + cursor, sp.start - cursor);
      updated.append(sp.replacement);
      cursor = sp.start + sp.len;
    }
    updated.append(norm.data() + cursor, norm.size() - cursor);

    const std::string diff = build_unified_diff(norm, updated, 4);
    std::string final_bytes;
    if (has_bom) final_bytes.append("\xEF\xBB\xBF");
    final_bytes.append(uses_crlf ? restore_crlf(updated) : updated);

    std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
    if (!ofs) return make_tool_error("Failed to open file for writing: " + raw_path);
    ofs.write(final_bytes.data(), static_cast<std::streamsize>(final_bytes.size()));
    if (!ofs) return make_tool_error("Failed to write file: " + raw_path);

    return make_tool_text("Successfully replaced " + std::to_string(edits.size()) + " block(s) in " + raw_path + ".",
                          {{"diff", diff}, {"firstChangedLine", first_changed_line}});
  });
}

#if defined(_WIN32)

namespace {

std::vector<std::pair<std::string, std::string>> session_env_overrides(const ToolContext& ctx) {
  std::vector<std::pair<std::string, std::string>> overrides;
  if (!ctx.expose_session_env) return overrides;
  if (!ctx.session_id.empty()) overrides.emplace_back("PI_SESSION_ID", ctx.session_id);
  if (!ctx.session_file.empty()) overrides.emplace_back("PI_SESSION_FILE", ctx.session_file);
  if (!ctx.provider.empty()) overrides.emplace_back("PI_PROVIDER", ctx.provider);
  if (!ctx.model_id.empty()) overrides.emplace_back("PI_MODEL", ctx.model_id);
  if (!ctx.thinking_level.empty()) overrides.emplace_back("PI_REASONING_LEVEL", ctx.thinking_level);
  return overrides;
}

// Spawns argv with stdout+stderr redirected to `output_handle`, suspended and placed in a
// fresh Job Object so the whole subprocess tree (not just the direct child) can be killed
// in one shot later -- the Windows equivalent of `setpgid(0,0)` + `kill(-pid, SIGKILL)`.
bool spawn_shell_job(const std::vector<std::string>& argv, const std::string& cwd,
                     const std::vector<std::pair<std::string, std::string>>& env_overrides, HANDLE output_handle,
                     HANDLE& job_out, PROCESS_INFORMATION& pi_out) {
  std::wstring cmdline = win_build_command_line(argv);
  std::vector<wchar_t> env_block = win_build_environment_block(env_overrides);

  STARTUPINFOW si{};
  si.cb = sizeof(si);
  si.dwFlags = STARTF_USESTDHANDLES;
  si.hStdInput = ::GetStdHandle(STD_INPUT_HANDLE);
  si.hStdOutput = output_handle;
  si.hStdError = output_handle;

  const std::wstring wcwd = cwd.empty() ? std::wstring() : utf8_to_wide(cwd);
  const BOOL ok = ::CreateProcessW(nullptr, cmdline.data(), nullptr, nullptr, TRUE,
                                   CREATE_SUSPENDED | CREATE_NEW_PROCESS_GROUP | CREATE_UNICODE_ENVIRONMENT,
                                   env_block.data(), cwd.empty() ? nullptr : wcwd.c_str(), &si, &pi_out);
  if (!ok) return false;

  job_out = ::CreateJobObjectW(nullptr, nullptr);
  if (job_out) {
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    ::SetInformationJobObject(job_out, JobObjectExtendedLimitInformation, &limits, sizeof(limits));
    ::AssignProcessToJobObject(job_out, pi_out.hProcess);
  }
  ::ResumeThread(pi_out.hThread);
  return true;
}

} // namespace

ShellRunResult run_shell_command(const std::string& shell_bin, const std::vector<std::string>& shell_args,
                                 const std::string& command, double timeout_seconds, ToolContext& ctx,
                                 const std::string& log_prefix) {
  ShellRunResult res;
  HANDLE child_out, parent_out;
  if (!win_create_pipe(child_out, parent_out, false)) {
    res.exit_code = 1;
    res.output = "Failed to create pipe";
    return res;
  }
  UniqueFd read_fd(::_open_osfhandle(reinterpret_cast<intptr_t>(parent_out), _O_RDONLY));

  std::vector<std::string> argv = {shell_bin};
  argv.insert(argv.end(), shell_args.begin(), shell_args.end());
  argv.push_back(command);
  const auto env_overrides = session_env_overrides(ctx);

  HANDLE job = nullptr;
  PROCESS_INFORMATION pi{};
  bool spawned = spawn_shell_job(argv, ctx.cwd, env_overrides, child_out, job, pi);
  if (!spawned && to_lower_str(shell_bin) != "cmd.exe" && to_lower_str(shell_bin) != "cmd") {
    argv = {"cmd.exe", "/c", command};
    spawned = spawn_shell_job(argv, ctx.cwd, env_overrides, child_out, job, pi);
  }
  ::CloseHandle(child_out);
  if (!spawned) {
    res.exit_code = 1;
    res.output = "Failed to start shell";
    return res;
  }
  ::CloseHandle(pi.hThread);

  std::string raw_output;
  const auto start_time = std::chrono::steady_clock::now();
  bool eof = false;

  while (!eof) {
    if (ctx.cancel_flag && ctx.cancel_flag->load()) {
      res.cancelled = true;
      if (job) ::TerminateJobObject(job, 1);
      break;
    }
    if (timeout_seconds > 0.0) {
      const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start_time).count();
      if (elapsed >= timeout_seconds) {
        res.timed_out = true;
        if (job) ::TerminateJobObject(job, 1);
        break;
      }
    }

    const std::size_t before = raw_output.size();
    const auto status = win_read_pipe_nonblocking(read_fd.get(), raw_output);
    if (status == PipeReadStatus::Closed) {
      eof = true;
    } else if (status == PipeReadStatus::Data) {
      if (ctx.on_stream_output) ctx.on_stream_output(raw_output.substr(before));
    } else {
      ::Sleep(50);
    }
  }
  read_fd.reset();

  ::WaitForSingleObject(pi.hProcess, INFINITE);
  DWORD exit_code = 0;
  ::GetExitCodeProcess(pi.hProcess, &exit_code);
  res.exit_code = static_cast<int>(exit_code);
  ::CloseHandle(pi.hProcess);
  if (job) ::CloseHandle(job);

#else

ShellRunResult run_shell_command(const std::string& shell_bin, const std::vector<std::string>& shell_args,
                                 const std::string& command, double timeout_seconds, ToolContext& ctx,
                                 const std::string& log_prefix) {
  ShellRunResult res;
  int pipefd[2];
  if (::pipe(pipefd) != 0) {
    res.exit_code = 1;
    res.output = "Failed to create pipe";
    return res;
  }
  UniqueFd read_fd(pipefd[0]);
  UniqueFd write_fd(pipefd[1]);

  std::vector<char*> argv;
  argv.reserve(shell_args.size() + 3);
  argv.push_back(const_cast<char*>(shell_bin.c_str()));
  for (const auto& a : shell_args) argv.push_back(const_cast<char*>(a.c_str()));
  argv.push_back(const_cast<char*>(command.c_str()));
  argv.push_back(nullptr);

  pid_t pid = ::fork();
  if (pid < 0) {
    res.exit_code = 1;
    res.output = "Failed to fork";
    return res;
  }

  if (pid == 0) {
    ::setpgid(0, 0);
    ::close(read_fd.get());
    ::dup2(write_fd.get(), STDOUT_FILENO);
    ::dup2(write_fd.get(), STDERR_FILENO);
    ::close(write_fd.get());

    if (!ctx.cwd.empty()) ::chdir(ctx.cwd.c_str());

    if (ctx.expose_session_env) {
      if (!ctx.session_id.empty()) ::setenv("PI_SESSION_ID", ctx.session_id.c_str(), 1);
      if (!ctx.session_file.empty()) ::setenv("PI_SESSION_FILE", ctx.session_file.c_str(), 1);
      if (!ctx.provider.empty()) ::setenv("PI_PROVIDER", ctx.provider.c_str(), 1);
      if (!ctx.model_id.empty()) ::setenv("PI_MODEL", ctx.model_id.c_str(), 1);
      if (!ctx.thinking_level.empty()) ::setenv("PI_REASONING_LEVEL", ctx.thinking_level.c_str(), 1);
    }

    ::execvp(shell_bin.c_str(), argv.data());
    _exit(127);
  }

  write_fd.reset();
  const int rfd = read_fd.get();
  ::fcntl(rfd, F_SETFL, ::fcntl(rfd, F_GETFL, 0) | O_NONBLOCK);

  std::string raw_output;
  const auto start_time = std::chrono::steady_clock::now();
  bool eof = false;
  char buf[8192];

  while (!eof) {
    if (ctx.cancel_flag && ctx.cancel_flag->load()) {
      res.cancelled = true;
      ::kill(-pid, SIGKILL);
      break;
    }
    if (timeout_seconds > 0.0) {
      const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start_time).count();
      if (elapsed >= timeout_seconds) {
        res.timed_out = true;
        ::kill(-pid, SIGKILL);
        break;
      }
    }

    struct pollfd pfd{rfd, POLLIN, 0};
    if (::poll(&pfd, 1, 50) > 0) {
      const ssize_t n = ::read(rfd, buf, sizeof(buf));
      if (n > 0) {
        raw_output.append(buf, static_cast<std::size_t>(n));
        if (ctx.on_stream_output) ctx.on_stream_output(std::string(buf, static_cast<std::size_t>(n)));
      } else if (n == 0) {
        eof = true;
      } else if (errno != EAGAIN && errno != EWOULDBLOCK) {
        eof = true;
      }
    }
  }
  read_fd.reset();

  int status = 0;
  ::waitpid(pid, &status, 0);
  if (WIFEXITED(status)) res.exit_code = WEXITSTATUS(status);
  else if (WIFSIGNALED(status)) res.exit_code = 128 + WTERMSIG(status);
#endif

  const auto trunc = truncate_tail(raw_output);
  res.truncated = trunc.truncated;
  if (trunc.truncated) {
    const std::filesystem::path tmp_path =
        std::filesystem::temp_directory_path() / (log_prefix + generate_short_id() + ".log");
    std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
    if (ofs) {
      ofs.write(raw_output.data(), static_cast<std::streamsize>(raw_output.size()));
      res.full_output_path = tmp_path.string();
    }
    std::string out = trunc.content;
    const std::size_t start_line = trunc.total_lines - trunc.output_lines + 1;
    const std::string limit_note = (trunc.truncated_by && *trunc.truncated_by == "bytes") ? " (50.0KB limit)" : "";
    out += "\n\n[Showing lines " + std::to_string(start_line) + "-" + std::to_string(trunc.total_lines) + " of " +
           std::to_string(trunc.total_lines) + limit_note + "]";
    if (res.full_output_path) out += ". Full output: " + *res.full_output_path;
    res.output = std::move(out);
  } else {
    res.output = raw_output.empty() ? "(no output)" : raw_output;
  }
  return res;
}

ToolResult tool_bash(const nlohmann::json& args, ToolContext& ctx) {
  if (!args.contains("command") || !args["command"].is_string())
    return make_tool_error("Missing required parameter: command");
  const std::string cmd = args["command"].get<std::string>();
  double timeout = 0.0;
  if (args.contains("timeout") && args["timeout"].is_number()) {
    timeout = args["timeout"].get<double>();
    if (timeout <= 0.0) return make_tool_error("timeout must be > 0");
  }

  const char* shell = std::getenv("SHELL");
#if defined(_WIN32)
  const std::string shell_bin = (shell && *shell) ? shell : "bash";
#else
  const std::string shell_bin = (shell && *shell) ? shell : "/bin/bash";
#endif
  const auto run = run_shell_command(shell_bin, {"-c"}, cmd, timeout, ctx, "epsilon-bash-");

  if (run.cancelled) return make_tool_error(run.output + "\n\nCommand aborted");
  if (run.timed_out)
    return make_tool_error(run.output + "\n\nCommand timed out after " + std::to_string(timeout) + " seconds");

  nlohmann::json details = {{"exitCode", run.exit_code}, {"truncated", run.truncated}};
  if (run.full_output_path) details["fullOutputPath"] = *run.full_output_path;
  if (run.exit_code != 0) {
    ToolResult r = make_tool_error(run.output + "\n\nCommand exited with code " + std::to_string(run.exit_code));
    r.details = std::move(details);
    return r;
  }
  return make_tool_text(run.output, std::move(details));
}

ToolResult tool_powershell(const nlohmann::json& args, ToolContext& ctx) {
  if (!args.contains("command") || !args["command"].is_string())
    return make_tool_error("Missing required parameter: command");
  if (!command_exists("pwsh")) return make_tool_error("PowerShell (pwsh) is not installed on this system.");
  const std::string cmd = args["command"].get<std::string>();
  double timeout = 0.0;
  if (args.contains("timeout") && args["timeout"].is_number()) timeout = args["timeout"].get<double>();

  const auto run =
      run_shell_command("pwsh", {"-NoLogo", "-NoProfile", "-Command"}, cmd, timeout, ctx, "epsilon-powershell-");
  if (run.cancelled) return make_tool_error(run.output + "\n\nCommand aborted");
  if (run.timed_out) return make_tool_error(run.output + "\n\nCommand timed out");
  if (run.exit_code != 0)
    return make_tool_error(run.output + "\n\nCommand exited with code " + std::to_string(run.exit_code));
  return make_tool_text(run.output);
}

ToolResult tool_grep(const nlohmann::json& args, ToolContext& ctx) {
  if (!args.contains("pattern") || !args["pattern"].is_string())
    return make_tool_error("Missing required parameter: pattern");
  const std::string pattern = args["pattern"].get<std::string>();
  const std::string search_path = resolve_tool_path(args.value("path", "."), ctx.cwd);
  const std::string glob_pat = args.value("glob", "");
  const bool ignore_case = args.value("ignoreCase", false);
  const bool literal = args.value("literal", false);
  const int context_lines = std::max(0, args.value("context", 0));
  const int limit = std::max(1, args.value("limit", 100));

  std::error_code ec;
  if (!std::filesystem::exists(search_path, ec)) return make_tool_error("Path not found: " + search_path);

  std::vector<std::string> out_lines;
  int match_count = 0;
  bool any_line_truncated = false;
  bool hit_limit = false;

  if (command_exists("rg")) {
    auto sq_escape = [](std::string_view s) {
      std::string out = "'";
      for (char c : s) out += (c == '\'') ? "'\\''" : std::string(1, c);
      out += '\'';
      return out;
    };
    std::ostringstream cmd;
    cmd << "rg --no-config --line-number --color=never --hidden --no-heading --with-filename";
    if (ignore_case) cmd << " -i";
    if (literal) cmd << " -F";
    if (context_lines > 0) cmd << " -C " << context_lines;
    if (!glob_pat.empty()) cmd << " --glob " << sq_escape(glob_pat);
    cmd << " -e " << sq_escape(pattern) << " " << sq_escape(search_path);

    ToolContext sub_ctx = ctx;
    sub_ctx.expose_session_env = false;
#if defined(_WIN32)
    const auto res = run_shell_command("bash", {"-c"}, cmd.str(), 30.0, sub_ctx);
#else
    const auto res = run_shell_command("/bin/sh", {"-c"}, cmd.str(), 30.0, sub_ctx);
#endif
    if (res.output != "(no output)") {
      const std::string_view out_sv(res.output);
      std::size_t pos = 0;
      while (pos < out_sv.size()) {
        std::size_t nl = out_sv.find('\n', pos);
        if (nl == std::string_view::npos) nl = out_sv.size();
        std::string_view line = out_sv.substr(pos, nl - pos);
        pos = nl + 1;
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (line == "--") continue;
        const auto [tline, was_trunc] = truncate_line(std::string(line), GREP_MAX_LINE_LENGTH);
        if (was_trunc) any_line_truncated = true;
        out_lines.push_back(tline);
        if (++match_count >= limit) {
          hit_limit = true;
          break;
        }
      }
    }
  } else {
    std::regex::flag_type flags = std::regex::ECMAScript;
    if (ignore_case) flags |= std::regex::icase;
    std::regex re;
    if (!literal) {
      try {
        re = std::regex(pattern, flags);
      } catch (const std::regex_error& e) {
        return make_tool_error(std::string("Invalid regex: ") + e.what());
      }
    }
    auto process_file = [&](const std::filesystem::path& fp) {
      if (hit_limit) return;
      if (!glob_pat.empty() && !glob_match(glob_pat, fp.filename().string())) return;
      std::ifstream ifs(fp);
      if (!ifs) return;
      std::string line;
      std::size_t ln = 0;
      std::string rel = std::filesystem::relative(fp, search_path, ec).string();
      if (rel.empty() || rel == ".") rel = fp.filename().string();
      while (std::getline(ifs, line)) {
        ++ln;
        const bool matched = literal
                                 ? (ignore_case ? to_lower_str(line).find(to_lower_str(pattern)) != std::string::npos
                                                : line.find(pattern) != std::string::npos)
                                 : std::regex_search(line, re);
        if (matched) {
          const auto [tline, was_trunc] =
              truncate_line(rel + ":" + std::to_string(ln) + ": " + line, GREP_MAX_LINE_LENGTH);
          if (was_trunc) any_line_truncated = true;
          out_lines.push_back(tline);
          if (++match_count >= limit) {
            hit_limit = true;
            break;
          }
        }
      }
    };
    if (std::filesystem::is_regular_file(search_path, ec)) {
      process_file(search_path);
    } else {
      for (auto it = std::filesystem::recursive_directory_iterator(
               search_path, std::filesystem::directory_options::skip_permission_denied, ec);
           it != std::filesystem::recursive_directory_iterator() && !hit_limit; ++it) {
        if (it->path().filename() == ".git") {
          it.disable_recursion_pending();
          continue;
        }
        if (it->is_regular_file(ec)) process_file(it->path());
      }
    }
  }

  if (out_lines.empty()) return make_tool_text("No matches found");

  std::string joined;
  for (std::size_t i = 0; i < out_lines.size(); ++i) {
    if (i > 0) joined.push_back('\n');
    joined.append(out_lines[i]);
  }
  const auto trunc = truncate_head(joined, {.max_lines = SIZE_MAX, .max_bytes = DEFAULT_MAX_BYTES});
  std::string result = trunc.content;
  std::vector<std::string> notices;
  if (hit_limit)
    notices.push_back(std::to_string(limit) + " matches limit reached. Use limit=" + std::to_string(limit * 2) +
                      " for more, or refine pattern");
  if (trunc.truncated) notices.push_back("50.0KB limit reached");
  if (any_line_truncated) notices.push_back("Some lines truncated to 500 chars. Use read tool to see full lines");
  if (!notices.empty()) {
    result += "\n\n[";
    for (std::size_t i = 0; i < notices.size(); ++i) {
      if (i > 0) result += ". ";
      result += notices[i];
    }
    result += ']';
  }
  return make_tool_text(result);
}

static std::vector<std::string> load_gitignore_patterns(const std::filesystem::path& root) {
  std::vector<std::string> pats;
  std::error_code ec;
  const std::filesystem::path gi = root / ".gitignore";
  if (!std::filesystem::exists(gi, ec)) return pats;
  std::ifstream ifs(gi);
  std::string line;
  while (std::getline(ifs, line)) {
    line = trim_str(line);
    if (line.empty() || line.front() == '#' || line.front() == '!') continue;
    while (!line.empty() && line.back() == '/') line.pop_back();
    if (!line.empty()) pats.push_back(line);
  }
  return pats;
}

static bool matches_gitignore(const std::vector<std::string>& pats, const std::string& rel, const std::string& fname) {
  for (const auto& pat : pats) {
    const std::string target = (pat.find('/') != std::string::npos) ? rel : fname;
    if (glob_match(pat, target)) return true;
  }
  return false;
}

std::vector<std::string> find_workspace_files(const std::string& cwd, const std::string& query, std::size_t max_items) {
  std::vector<std::string> matches;
  const std::string q = to_lower_str(query);
  if (command_exists("fd")) {
    const std::vector<std::string> args = {"fd",
                                           "--type",
                                           "f",
                                           "--hidden",
                                           "--no-require-git",
                                           "--exclude",
                                           ".git",
                                           "--max-results",
                                           std::to_string(std::max<std::size_t>(max_items * 4, 64)),
                                           ".",
                                           cwd};
    if (auto out = run_argv_capture(args)) {
      const std::string_view out_sv(*out);
      std::size_t pos = 0;
      std::error_code ec;
      while (pos < out_sv.size()) {
        std::size_t nl = out_sv.find('\n', pos);
        if (nl == std::string_view::npos) nl = out_sv.size();
        std::string p = trim_str(out_sv.substr(pos, nl - pos));
        pos = nl + 1;
        if (p.empty()) continue;
        std::string rel = std::filesystem::relative(p, cwd, ec).generic_string();
        if (rel.empty()) rel = p;
        if (q.empty() || to_lower_str(rel).contains(q)) {
          matches.push_back(rel);
          if (matches.size() >= max_items) break;
        }
      }
      if (!matches.empty()) {
        std::ranges::sort(matches);
        return matches;
      }
    }
  }

  const auto gi = load_gitignore_patterns(cwd);
  std::error_code ec;
  for (auto it = std::filesystem::recursive_directory_iterator(
           cwd, std::filesystem::directory_options::skip_permission_denied, ec);
       it != std::filesystem::recursive_directory_iterator(); ++it) {
    const std::string fname = it->path().filename().string();
    const std::string rel = std::filesystem::relative(it->path(), cwd, ec).generic_string();
    if (fname == ".git" || fname == "node_modules" || matches_gitignore(gi, rel, fname)) {
      it.disable_recursion_pending();
      continue;
    }
    if (!it->is_regular_file(ec)) continue;
    if (q.empty() || to_lower_str(rel).find(q) != std::string::npos) {
      matches.push_back(rel);
      if (matches.size() >= max_items) break;
    }
  }
  std::sort(matches.begin(), matches.end());
  return matches;
}

ToolResult tool_find(const nlohmann::json& args, ToolContext& ctx) {
  if (!args.contains("pattern") || !args["pattern"].is_string())
    return make_tool_error("Missing required parameter: pattern");
  const std::string pattern = args["pattern"].get<std::string>();
  const std::string search_path = resolve_tool_path(args.value("path", "."), ctx.cwd);
  const int limit = std::max(1, args.value("limit", 1000));

  std::error_code ec;
  if (!std::filesystem::exists(search_path, ec)) return make_tool_error("Path not found: " + search_path);

  std::vector<std::string> results;
  bool hit_limit = false;

  if (command_exists("fd")) {
    std::vector<std::string> fd_args = {"fd", "--glob"};
    if (pattern.contains('/')) fd_args.emplace_back("--full-path");
    fd_args.insert(fd_args.end(), {"--hidden", "--no-require-git", "--exclude", ".git", "--max-results",
                                   std::to_string(limit), pattern, search_path});
    if (auto out = run_argv_capture(fd_args)) {
      const std::string_view out_sv(*out);
      std::size_t pos = 0;
      while (pos < out_sv.size()) {
        std::size_t nl = out_sv.find('\n', pos);
        if (nl == std::string_view::npos) nl = out_sv.size();
        std::string p = trim_str(out_sv.substr(pos, nl - pos));
        pos = nl + 1;
        if (p.empty()) continue;
        std::string rel = std::filesystem::relative(p, search_path, ec).generic_string();
        if (rel.empty()) rel = p;
        if (std::filesystem::is_directory(p, ec) && !rel.ends_with('/')) rel += '/';
        results.push_back(rel);
        if (static_cast<int>(results.size()) >= limit) {
          hit_limit = true;
          break;
        }
      }
      if (results.empty()) return make_tool_text("No files found matching pattern");
      std::ranges::sort(results);
      std::string joined;
      for (std::size_t i = 0; i < results.size(); ++i) {
        if (i > 0) joined.push_back('\n');
        joined.append(results[i]);
      }
      const auto trunc = truncate_head(joined, {.max_lines = SIZE_MAX, .max_bytes = DEFAULT_MAX_BYTES});
      std::string msg = trunc.content;
      if (hit_limit || trunc.truncated)
        msg += "\n\n[" + std::to_string(results.size()) + " results shown (limit reached)]";
      return make_tool_text(msg);
    }
  }

  const auto gi = load_gitignore_patterns(search_path);
  for (auto it = std::filesystem::recursive_directory_iterator(
           search_path, std::filesystem::directory_options::skip_permission_denied, ec);
       it != std::filesystem::recursive_directory_iterator(); ++it) {
    const std::string fname = it->path().filename().string();
    std::string rel = std::filesystem::relative(it->path(), search_path, ec).generic_string();
    if (fname == ".git" || fname == "node_modules" || matches_gitignore(gi, rel, fname)) {
      it.disable_recursion_pending();
      continue;
    }
    const std::string target = (pattern.find('/') != std::string::npos) ? rel : fname;
    if (glob_match(pattern, target)) {
      if (it->is_directory(ec)) rel += '/';
      results.push_back(rel);
      if (static_cast<int>(results.size()) >= limit) {
        hit_limit = true;
        break;
      }
    }
  }
  if (results.empty()) return make_tool_text("No files found matching pattern");
  std::sort(results.begin(), results.end());

  std::string joined;
  for (std::size_t i = 0; i < results.size(); ++i) {
    if (i > 0) joined.push_back('\n');
    joined.append(results[i]);
  }
  const auto trunc = truncate_head(joined, {.max_lines = SIZE_MAX, .max_bytes = DEFAULT_MAX_BYTES});
  std::string out = trunc.content;
  if (hit_limit || trunc.truncated) {
    out += "\n\n[";
    if (hit_limit)
      out += std::to_string(limit) + " results limit reached. Use limit=" + std::to_string(limit * 2) + " for more";
    if (hit_limit && trunc.truncated) out += ". ";
    if (trunc.truncated) out += "50.0KB limit reached";
    out += ']';
  }
  return make_tool_text(out);
}

ToolResult tool_ls(const nlohmann::json& args, ToolContext& ctx) {
  const std::string dir_path = resolve_tool_path(args.value("path", "."), ctx.cwd);
  const int limit = std::max(1, args.value("limit", 500));
  std::error_code ec;
  if (!std::filesystem::exists(dir_path, ec)) return make_tool_error("Path not found: " + dir_path);
  if (!std::filesystem::is_directory(dir_path, ec)) return make_tool_error("Not a directory: " + dir_path);

  std::vector<std::string> entries;
  for (const auto& entry : std::filesystem::directory_iterator(dir_path, ec)) {
    std::string name = entry.path().filename().string();
    if (entry.is_directory(ec)) name += '/';
    entries.push_back(std::move(name));
  }
  if (entries.empty()) return make_tool_text("(empty directory)");
  std::sort(entries.begin(), entries.end(),
            [](const std::string& a, const std::string& b) { return to_lower_str(a) < to_lower_str(b); });

  bool hit_limit = false;
  if (static_cast<int>(entries.size()) > limit) {
    entries.resize(static_cast<std::size_t>(limit));
    hit_limit = true;
  }
  std::string joined;
  for (std::size_t i = 0; i < entries.size(); ++i) {
    if (i > 0) joined.push_back('\n');
    joined.append(entries[i]);
  }
  const auto trunc = truncate_head(joined, {.max_lines = SIZE_MAX, .max_bytes = DEFAULT_MAX_BYTES});
  std::string out = trunc.content;
  if (hit_limit || trunc.truncated) {
    out += "\n\n[";
    if (hit_limit) out += std::to_string(limit) + " entries limit reached";
    if (hit_limit && trunc.truncated) out += ". ";
    if (trunc.truncated) out += "50.0KB limit reached";
    out += ']';
  }
  return make_tool_text(out);
}

ToolResult tool_ask_question(const nlohmann::json& args, ToolContext& ctx) {
  nlohmann::json normalized = nlohmann::json::array();

  auto push_q = [&](const nlohmann::json& qobj) {
    if (!qobj.is_object()) return;
    const std::string qtxt = trim_str(qobj.value("question", ""));
    if (qtxt.empty()) return;
    nlohmann::json item;
    item["question"] = qtxt;
    nlohmann::json opts = nlohmann::json::array();
    if (qobj.contains("options") && qobj["options"].is_array()) {
      for (const auto& o : qobj["options"]) {
        if (o.is_string()) {
          const std::string s = trim_str(o.get<std::string>());
          if (!s.empty()) opts.push_back(s);
        } else if (o.is_object()) {
          const std::string lbl = trim_str(o.value("label", o.value("value", "")));
          const std::string desc = trim_str(o.value("description", ""));
          if (!lbl.empty()) {
            if (desc.empty()) opts.push_back(lbl);
            else opts.push_back({{"label", lbl}, {"description", desc}});
          }
        }
      }
    }
    item["options"] = std::move(opts);
    item["multiSelect"] = qobj.value("multi_select", qobj.value("is_multi_select", false));
    item["allowOther"] = qobj.value("allow_other", true);
    normalized.push_back(std::move(item));
  };

  if (args.contains("questions") && args["questions"].is_array()) {
    for (const auto& q : args["questions"]) push_q(q);
  } else if (args.contains("question")) {
    push_q(args);
  }

  if (normalized.empty()) {
    return make_tool_error("ask_question requires a non-empty 'question' or 'questions' array.");
  }
  if (!ctx.on_ask_question) {
    return make_tool_error("ask_question is only available in interactive TUI mode.");
  }

  const nlohmann::json resp = ctx.on_ask_question({{"questions", normalized}});
  if (resp.is_object() && resp.value("cancelled", false)) {
    return make_tool_error("User cancelled the question.");
  }
  if (!resp.is_object() || !resp.contains("answers") || !resp["answers"].is_array()) {
    return make_tool_error("No answers received from user.");
  }

  std::ostringstream oss;
  for (std::size_t i = 0; i < resp["answers"].size(); ++i) {
    const auto& a = resp["answers"][i];
    if (i > 0) oss << "\n";
    oss << "Q: " << a.value("question", "") << "\nA: ";
    if (a.contains("answers") && a["answers"].is_array()) {
      for (std::size_t j = 0; j < a["answers"].size(); ++j) {
        if (j > 0) oss << ", ";
        oss << a["answers"][j].get<std::string>();
      }
    } else {
      oss << a.value("answer", "");
    }
  }
  return make_tool_text(oss.str(), {{"answers", resp["answers"]}});
}

std::vector<RegisteredTool> create_builtin_tools(const std::vector<std::string>& enabled_names) {
  const std::vector<RegisteredTool> all = {
      {{"read",
        "Read the contents of a file. Supports text files and images (jpg, png, gif, webp, bmp). Output is truncated to 2000 lines or 50KB.",
        {{"type", "object"},
         {"properties",
          {{"path", {{"type", "string"}}}, {"offset", {{"type", "number"}}}, {"limit", {{"type", "number"}}}}},
         {"required", {"path"}}}},
       tool_read},
      {{"write",
        "Write content to a file. Creates parent directories if needed and overwrites existing files.",
        {{"type", "object"},
         {"properties", {{"path", {{"type", "string"}}}, {"content", {{"type", "string"}}}}},
         {"required", {"path", "content"}}}},
       tool_write},
      {{"edit",
        "Edit a file by replacing exact text blocks. Each edits[].oldText must match uniquely in the original file.",
        {{"type", "object"},
         {"properties",
          {{"path", {{"type", "string"}}},
           {"edits",
            {{"type", "array"},
             {"items",
              {{"type", "object"},
               {"properties", {{"oldText", {{"type", "string"}}}, {"newText", {{"type", "string"}}}}},
               {"required", {"oldText", "newText"}}}}}}}},
         {"required", {"path", "edits"}}}},
       tool_edit},
      {{"bash",
        "Execute a bash command in the current working directory. Output is truncated to last 2000 lines or 50KB.",
        {{"type", "object"},
         {"properties", {{"command", {{"type", "string"}}}, {"timeout", {{"type", "number"}}}}},
         {"required", {"command"}}}},
       tool_bash},
      {{"powershell",
        "Execute a PowerShell command in the current working directory.",
        {{"type", "object"},
         {"properties", {{"command", {{"type", "string"}}}, {"timeout", {{"type", "number"}}}}},
         {"required", {"command"}}}},
       tool_powershell},
      {{"grep",
        "Search file contents for a pattern. Respects .gitignore.",
        {{"type", "object"},
         {"properties",
          {{"pattern", {{"type", "string"}}},
           {"path", {{"type", "string"}}},
           {"glob", {{"type", "string"}}},
           {"ignoreCase", {{"type", "boolean"}}},
           {"literal", {{"type", "boolean"}}},
           {"context", {{"type", "number"}}},
           {"limit", {{"type", "number"}}}}},
         {"required", {"pattern"}}}},
       tool_grep},
      {{"find",
        "Search for files by glob pattern. Respects .gitignore.",
        {{"type", "object"},
         {"properties",
          {{"pattern", {{"type", "string"}}}, {"path", {{"type", "string"}}}, {"limit", {{"type", "number"}}}}},
         {"required", {"pattern"}}}},
       tool_find},
      {{"ls",
        "List directory contents including dotfiles.",
        {{"type", "object"}, {"properties", {{"path", {{"type", "string"}}}, {"limit", {{"type", "number"}}}}}}},
       tool_ls},
      {{"ask_question",
        "Ask the user one or more interactive questions and wait for their answer.",
        {{"type", "object"},
         {"properties",
          {{"question", {{"type", "string"}}},
           {"options", {{"type", "array"}, {"items", {{"type", "string"}}}}},
           {"multi_select", {{"type", "boolean"}}},
           {"allow_other", {{"type", "boolean"}}},
           {"questions",
            {{"type", "array"},
             {"items",
              {{"type", "object"},
               {"properties",
                {{"question", {{"type", "string"}}},
                 {"options", {{"type", "array"}, {"items", {{"type", "string"}}}}},
                 {"is_multi_select", {{"type", "boolean"}}},
                 {"allow_other", {{"type", "boolean"}}}}},
               {"required", {"question"}}}}}}}}}},
       tool_ask_question}};
  std::vector<RegisteredTool> selected;
  std::copy_if(all.begin(), all.end(), std::back_inserter(selected), [&](const RegisteredTool& t) {
    return std::find(enabled_names.begin(), enabled_names.end(), t.definition.name) != enabled_names.end();
  });
  return selected;
}
