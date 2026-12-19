#include "core/truncate.hpp"
#include "core/json_util.hpp"

#include <algorithm>
#include <cstdio>
#include <vector>

static std::vector<std::string_view> split_lines_sv(std::string_view s) {
  std::vector<std::string_view> lines;
  if (s.empty()) {
    lines.push_back("");
    return lines;
  }
  size_t start = 0;
  while (start <= s.size()) {
    size_t pos = s.find('\n', start);
    if (pos == std::string_view::npos) {
      lines.push_back(s.substr(start));
      break;
    }
    lines.push_back(s.substr(start, pos - start));
    start = pos + 1;
    if (start == s.size()) {
      lines.push_back("");
      break;
    }
  }
  return lines;
}

std::string format_size(size_t bytes) {
  char buf[64];
  if (bytes < 1024) std::snprintf(buf, sizeof(buf), "%zuB", bytes);
  else if (bytes < 1024 * 1024) std::snprintf(buf, sizeof(buf), "%.1fKB", static_cast<double>(bytes) / 1024.0);
  else std::snprintf(buf, sizeof(buf), "%.1fMB", static_cast<double>(bytes) / (1024.0 * 1024.0));
  return buf;
}

TruncationResult truncate_head(std::string_view content, TruncateOptions opts) {
  TruncationResult res;
  res.max_lines = opts.max_lines;
  res.max_bytes = opts.max_bytes;
  res.total_bytes = content.size();

  const auto lines = split_lines_sv(content);
  res.total_lines = lines.size();

  if (res.total_lines <= opts.max_lines && res.total_bytes <= opts.max_bytes) {
    res.content = std::string(content);
    res.output_lines = res.total_lines;
    res.output_bytes = res.total_bytes;
    return res;
  }

  if (!lines.empty() && lines[0].size() > opts.max_bytes) {
    res.truncated = true;
    res.truncated_by = "bytes";
    res.first_line_exceeds_limit = true;
    return res;
  }

  std::string out;
  size_t out_lines = 0;
  for (size_t i = 0; i < lines.size(); ++i) {
    if (out_lines >= opts.max_lines) {
      res.truncated = true;
      res.truncated_by = "lines";
      break;
    }
    size_t add_bytes = lines[i].size() + (i > 0 ? 1 : 0);
    if (out.size() + add_bytes > opts.max_bytes) {
      res.truncated = true;
      res.truncated_by = "bytes";
      break;
    }
    if (i > 0) out.push_back('\n');
    out.append(lines[i]);
    ++out_lines;
  }

  res.content = std::move(out);
  res.output_lines = out_lines;
  res.output_bytes = res.content.size();
  return res;
}

TruncationResult truncate_tail(std::string_view content, TruncateOptions opts) {
  TruncationResult res;
  res.max_lines = opts.max_lines;
  res.max_bytes = opts.max_bytes;
  res.total_bytes = content.size();

  const auto lines = split_lines_sv(content);
  res.total_lines = lines.size();

  if (res.total_lines <= opts.max_lines && res.total_bytes <= opts.max_bytes) {
    res.content = std::string(content);
    res.output_lines = res.total_lines;
    res.output_bytes = res.total_bytes;
    return res;
  }

  std::vector<std::string> kept;
  size_t bytes = 0;
  bool hit_bytes = false;
  bool hit_lines = false;

  for (size_t idx = lines.size(); idx > 0; --idx) {
    size_t i = idx - 1;
    if (kept.size() >= opts.max_lines) {
      hit_lines = true;
      break;
    }
    size_t add_bytes = lines[i].size() + (kept.empty() ? 0 : 1);
    if (bytes + add_bytes > opts.max_bytes) {
      if (kept.empty()) {
        res.content = utf8_tail_slice(lines[i], opts.max_bytes);
        res.truncated = true;
        res.truncated_by = "bytes";
        res.output_lines = 1;
        res.output_bytes = res.content.size();
        res.last_line_partial = true;
        return res;
      }
      hit_bytes = true;
      break;
    }
    kept.emplace_back(lines[i]);
    bytes += add_bytes;
  }

  std::reverse(kept.begin(), kept.end());
  std::string out;
  for (size_t i = 0; i < kept.size(); ++i) {
    if (i > 0) out.push_back('\n');
    out.append(kept[i]);
  }

  res.content = std::move(out);
  res.truncated = true;
  res.truncated_by = hit_bytes ? "bytes" : (hit_lines ? "lines" : "bytes");
  res.output_lines = kept.size();
  res.output_bytes = res.content.size();
  return res;
}

std::pair<std::string, bool> truncate_line(std::string_view line, size_t max_chars) {
  if (utf8_char_count(line) <= max_chars) {
    return {std::string(line), false};
  }
  return {utf8_head_slice_chars(line, max_chars) + "... [truncated]", true};
}
