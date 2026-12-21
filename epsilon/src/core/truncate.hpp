#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

inline constexpr std::size_t DEFAULT_MAX_LINES = 2000;
inline constexpr std::size_t DEFAULT_MAX_BYTES = 51200; // 50KB
inline constexpr std::size_t GREP_MAX_LINE_LENGTH = 500;

struct TruncationResult {
  std::string content;
  bool truncated = false;
  std::optional<std::string> truncated_by;
  std::size_t total_lines = 0;
  std::size_t total_bytes = 0;
  std::size_t output_lines = 0;
  std::size_t output_bytes = 0;
  bool last_line_partial = false;
  bool first_line_exceeds_limit = false;
  std::size_t max_lines = DEFAULT_MAX_LINES;
  std::size_t max_bytes = DEFAULT_MAX_BYTES;
};

struct TruncateOptions {
  std::size_t max_lines = DEFAULT_MAX_LINES;
  std::size_t max_bytes = DEFAULT_MAX_BYTES;
};

[[nodiscard]] TruncationResult truncate_head(std::string_view content, TruncateOptions opts = {});
[[nodiscard]] TruncationResult truncate_tail(std::string_view content, TruncateOptions opts = {});
[[nodiscard]] std::pair<std::string, bool> truncate_line(std::string_view line,
                                                         std::size_t max_chars = GREP_MAX_LINE_LENGTH);
[[nodiscard]] std::string format_size(std::size_t bytes);
