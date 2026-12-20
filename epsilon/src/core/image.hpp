#pragma once

#include <filesystem>
#include <string>

struct ImageDimensions {
  int width = 0;
  int height = 0;
};

struct ProcessedImage {
  std::string data;
  std::string mime_type;
  int width = 0;
  int height = 0;
  bool resized = false;
};

enum class TerminalImageProtocol { None, Kitty, ITerm2 };

ImageDimensions detect_image_dimensions(const std::string& raw_bytes, const std::string& mime_type);
ProcessedImage process_image_file(const std::filesystem::path& path, const std::string& mime_type, int max_dim = 2000,
                                  bool auto_resize = true);

TerminalImageProtocol detect_terminal_image_protocol(const std::string& term_program, const std::string& term,
                                                     const std::string& kitty_window_id);

std::string format_kitty_image_escape(const std::string& base64_data, int cols = 40, int rows = 12);
std::string format_iterm2_image_escape(const std::string& base64_data, int cols = 40, int rows = 12);
std::string format_inline_image_passthrough(const std::string& base64_data, TerminalImageProtocol proto, int cols = 40,
                                            int rows = 12);
bool emit_inline_image_to_tty(const std::string& base64_data, int cols = 40, int rows = 12);
