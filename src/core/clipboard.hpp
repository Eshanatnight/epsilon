#pragma once

#include <filesystem>
#include <optional>
#include <string>

struct ClipboardCommands {
  std::string copy_text_cmd;
  std::string read_text_cmd;
  std::string read_image_png_cmd_template; // uses {PATH} placeholder
};

ClipboardCommands clipboard_commands_for_env(bool is_macos, const std::string& wayland_display,
                                             const std::string& x11_display, const std::string& wsl_distro);

bool clipboard_copy_text(const std::string& text);
std::optional<std::string> clipboard_read_text();
bool clipboard_read_image_png(const std::filesystem::path& out_png_path);
