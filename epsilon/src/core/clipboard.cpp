#include "core/clipboard.hpp"
#include "core/json_util.hpp"
#include "core/process.hpp"

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <sys/wait.h>
#include <unistd.h>
#endif
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>

namespace {

std::string env_str(const char* name) {
  if (const char* v = std::getenv(name); v && *v) return std::string(v);
  return "";
}

#if !defined(_WIN32)
bool cmd_exists(const std::string& bin) {
  const char* path_env = std::getenv("PATH");
  if (!path_env) return false;
  const std::string_view pv(path_env);
  std::size_t pos = 0;
  while (pos <= pv.size()) {
    std::size_t sep = pv.find(':', pos);
    if (sep == std::string_view::npos) sep = pv.size();
    const std::string_view dir = pv.substr(pos, sep - pos);
    if (!dir.empty() && ::access((std::filesystem::path(dir) / bin).c_str(), X_OK) == 0) return true;
    if (sep == pv.size()) break;
    pos = sep + 1;
  }
  return false;
}
#endif

#if !defined(_WIN32)
std::string replace_path_placeholder(std::string tmpl, const std::filesystem::path& p) {
  const std::string needle = "{PATH}";
  const std::size_t pos = tmpl.find(needle);
  if (pos != std::string::npos) tmpl.replace(pos, needle.size(), p.string());
  return tmpl;
}
#endif

} // namespace

ClipboardCommands clipboard_commands_for_env(bool is_macos, const std::string& wayland_display,
                                             const std::string& x11_display, const std::string& wsl_distro) {
  if (is_macos) {
    return {
        .copy_text_cmd = "pbcopy 2>/dev/null",
        .read_text_cmd = "pbpaste 2>/dev/null",
        .read_image_png_cmd_template =
            "osascript -e 'try' -e 'set d to the clipboard as «class PNGf»' "
            "-e 'set f to open for access POSIX file \"{PATH}\" with write permission' "
            "-e 'write d to f' -e 'close access f' -e 'end try' 2>/dev/null",
    };
  }
  if (!wsl_distro.empty()) {
    return {
        .copy_text_cmd = "clip.exe 2>/dev/null",
        .read_text_cmd = "powershell.exe -NoProfile -Command Get-Clipboard 2>/dev/null",
        .read_image_png_cmd_template =
            "powershell.exe -NoProfile -Command \"Add-Type -AssemblyName System.Windows.Forms; "
            "$img = [System.Windows.Forms.Clipboard]::GetImage(); "
            "if ($img) { $img.Save('{PATH}', [System.Drawing.Imaging.ImageFormat]::Png) }\" 2>/dev/null",
    };
  }
  if (!wayland_display.empty()) {
    return {
        .copy_text_cmd = "wl-copy 2>/dev/null",
        .read_text_cmd = "wl-paste --no-newline 2>/dev/null",
        .read_image_png_cmd_template = "wl-paste --type image/png > \"{PATH}\" 2>/dev/null",
    };
  }
  if (!x11_display.empty()) {
    return {
        .copy_text_cmd = "xclip -selection clipboard 2>/dev/null",
        .read_text_cmd = "xclip -selection clipboard -o 2>/dev/null",
        .read_image_png_cmd_template = "xclip -selection clipboard -t image/png -o > \"{PATH}\" 2>/dev/null",
    };
  }
  return {};
}

#if !defined(_WIN32)
static ClipboardCommands active_clipboard_commands() {
#ifdef EPSILON_MACOS
  constexpr bool IS_MAC = true;
#else
  constexpr bool IS_MAC = false;
#endif
  auto cmds =
      clipboard_commands_for_env(IS_MAC, env_str("WAYLAND_DISPLAY"), env_str("DISPLAY"), env_str("WSL_DISTRO_NAME"));
  if (!IS_MAC && env_str("WAYLAND_DISPLAY").empty() && !env_str("DISPLAY").empty() && !cmd_exists("xclip") &&
      cmd_exists("xsel")) {
    cmds.copy_text_cmd = "xsel --clipboard --input 2>/dev/null";
    cmds.read_text_cmd = "xsel --clipboard --output 2>/dev/null";
  }
  return cmds;
}
#endif

#if defined(_WIN32)
namespace {

bool win_clipboard_set_text(const std::wstring& wtext) {
  if (!::OpenClipboard(nullptr)) return false;
  bool ok = false;
  if (::EmptyClipboard()) {
    const std::size_t bytes = (wtext.size() + 1) * sizeof(wchar_t);
    const HGLOBAL hmem = ::GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (hmem) {
      if (void* dst = ::GlobalLock(hmem)) {
        std::memcpy(dst, wtext.c_str(), bytes);
        ::GlobalUnlock(hmem);
        ok = ::SetClipboardData(CF_UNICODETEXT, hmem) != nullptr;
      }
      if (!ok) ::GlobalFree(hmem);
    }
  }
  ::CloseClipboard();
  return ok;
}

std::optional<std::wstring> win_clipboard_get_text() {
  if (!::OpenClipboard(nullptr)) return std::nullopt;
  std::optional<std::wstring> out;
  if (const HANDLE h = ::GetClipboardData(CF_UNICODETEXT)) {
    if (const wchar_t* data = static_cast<const wchar_t*>(::GlobalLock(h))) {
      out = std::wstring(data);
      ::GlobalUnlock(h);
    }
  }
  ::CloseClipboard();
  return out;
}

} // namespace
#endif

bool clipboard_copy_text(const std::string& text) {
#if defined(_WIN32)
  return win_clipboard_set_text(utf8_to_wide(text));
#else
  const auto cmds = active_clipboard_commands();
  if (cmds.copy_text_cmd.empty()) return false;
  UniquePipe pipe(::popen(cmds.copy_text_cmd.c_str(), "w"));
  if (!pipe) return false;
  std::size_t off = 0;
  while (off < text.size()) {
    const std::size_t n = std::fwrite(text.data() + off, 1, text.size() - off, pipe.get());
    if (n == 0) break;
    off += n;
  }
  return ::pclose(pipe.release()) == 0 && off == text.size();
#endif
}

std::optional<std::string> clipboard_read_text() {
#if defined(_WIN32)
  if (const auto wtext = win_clipboard_get_text()) return wide_to_utf8(*wtext);
  return std::nullopt;
#else
  const auto cmds = active_clipboard_commands();
  if (cmds.read_text_cmd.empty()) return std::nullopt;
  UniquePipe pipe(::popen(cmds.read_text_cmd.c_str(), "r"));
  if (!pipe) return std::nullopt;
  std::string out;
  char buf[512];
  while (std::fgets(buf, sizeof(buf), pipe.get()) != nullptr) out.append(buf);
  const int rc = ::pclose(pipe.release());
  if (rc != 0 && out.empty()) return std::nullopt;
  return out;
#endif
}

bool clipboard_read_image_png(const std::filesystem::path& out_png_path) {
#if defined(_WIN32)
  (void)out_png_path;
  return false;
#else
  const auto cmds = active_clipboard_commands();
  if (cmds.read_image_png_cmd_template.empty()) return false;
  const std::string cmd = replace_path_placeholder(cmds.read_image_png_cmd_template, out_png_path);
  const pid_t pid = ::fork();
  if (pid == 0) {
    const char* argv[] = {"/bin/sh", "-c", cmd.c_str(), nullptr};
    ::execv("/bin/sh", const_cast<char* const*>(argv));
    ::_exit(127);
  }
  if (pid > 0) {
    int status = 0;
    ::waitpid(pid, &status, 0);
  }
  std::error_code ec;
  return std::filesystem::exists(out_png_path, ec) && std::filesystem::file_size(out_png_path, ec) > 0;
#endif
}
