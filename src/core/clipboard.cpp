#include "core/clipboard.hpp"
#include "core/json_util.hpp"
#include "core/process.hpp"

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>
#endif
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <vector>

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
struct ClipboardArgv {
  std::vector<std::string> copy_text;
  std::vector<std::string> read_text;
  std::vector<std::string> read_image_png;
  bool image_via_stdout = false;
  bool image_path_as_arg = false;
  bool image_path_in_env = false;
};

ClipboardArgv active_clipboard_argv() {
#ifdef EPSILON_MACOS
  constexpr bool IS_MAC = true;
#else
  constexpr bool IS_MAC = false;
#endif
  if (IS_MAC) {
    return {
        .copy_text = {"pbcopy"},
        .read_text = {"pbpaste"},
        .read_image_png = {"osascript", "-e", "on run argv", "-e", "try", "-e",
                           "set d to the clipboard as «class PNGf»", "-e",
                           "set f to open for access POSIX file (item 1 of argv) with write permission", "-e",
                           "write d to f", "-e", "close access f", "-e", "end try", "-e", "end run", "--"},
        .image_path_as_arg = true,
    };
  }
  if (!env_str("WSL_DISTRO_NAME").empty()) {
    return {
        .copy_text = {"clip.exe"},
        .read_text = {"powershell.exe", "-NoProfile", "-Command", "Get-Clipboard"},
        .read_image_png = {"powershell.exe", "-NoProfile", "-Command",
                           "Add-Type -AssemblyName System.Windows.Forms; "
                           "$img = [System.Windows.Forms.Clipboard]::GetImage(); "
                           "if ($img) { $img.Save($env:EPSILON_CLIP_OUT, "
                           "[System.Drawing.Imaging.ImageFormat]::Png) }"},
        .image_path_in_env = true,
    };
  }
  if (!env_str("WAYLAND_DISPLAY").empty()) {
    return {
        .copy_text = {"wl-copy"},
        .read_text = {"wl-paste", "--no-newline"},
        .read_image_png = {"wl-paste", "--type", "image/png"},
        .image_via_stdout = true,
    };
  }
  if (!env_str("DISPLAY").empty()) {
    if (!cmd_exists("xclip") && cmd_exists("xsel")) {
      return {
          .copy_text = {"xsel", "--clipboard", "--input"},
          .read_text = {"xsel", "--clipboard", "--output"},
      };
    }
    return {
        .copy_text = {"xclip", "-selection", "clipboard"},
        .read_text = {"xclip", "-selection", "clipboard", "-o"},
        .read_image_png = {"xclip", "-selection", "clipboard", "-t", "image/png", "-o"},
        .image_via_stdout = true,
    };
  }
  return {};
}

bool run_argv_write_stdin(const std::vector<std::string>& args, std::string_view input) {
  if (args.empty()) return false;
  int pipefd[2];
  if (::pipe(pipefd) != 0) return false;
  UniqueFd read_fd(pipefd[0]);
  UniqueFd write_fd(pipefd[1]);

  std::vector<char*> argv;
  argv.reserve(args.size() + 1);
  for (const auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
  argv.push_back(nullptr);

  const pid_t pid = ::fork();
  if (pid < 0) return false;
  if (pid == 0) {
    ::close(write_fd.get());
    ::dup2(read_fd.get(), STDIN_FILENO);
    const int devnull = ::open("/dev/null", O_WRONLY);
    if (devnull >= 0) {
      ::dup2(devnull, STDOUT_FILENO);
      ::dup2(devnull, STDERR_FILENO);
      ::close(devnull);
    }
    ::close(read_fd.get());
    ::execvp(argv[0], argv.data());
    ::_exit(127);
  }

  read_fd.reset();
  std::size_t off = 0;
  while (off < input.size()) {
    const ssize_t n = ::write(write_fd.get(), input.data() + off, input.size() - off);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) break;
    off += static_cast<std::size_t>(n);
  }
  write_fd.reset();

  int status = 0;
  if (::waitpid(pid, &status, 0) < 0) return false;
  return WIFEXITED(status) && WEXITSTATUS(status) == 0 && off == input.size();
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
  const auto cmds = active_clipboard_argv();
  return run_argv_write_stdin(cmds.copy_text, text);
#endif
}

std::optional<std::string> clipboard_read_text() {
#if defined(_WIN32)
  if (const auto wtext = win_clipboard_get_text()) return wide_to_utf8(*wtext);
  return std::nullopt;
#else
  const auto cmds = active_clipboard_argv();
  if (cmds.read_text.empty()) return std::nullopt;
  auto res = run_argv_capture(cmds.read_text);
  if (!res) return std::nullopt;
  return std::move(*res);
#endif
}

bool clipboard_read_image_png(const std::filesystem::path& out_png_path) {
#if defined(_WIN32)
  (void)out_png_path;
  return false;
#else
  auto cmds = active_clipboard_argv();
  if (cmds.read_image_png.empty()) return false;
  if (cmds.image_path_as_arg) cmds.read_image_png.push_back(out_png_path.string());

  std::vector<char*> argv;
  argv.reserve(cmds.read_image_png.size() + 1);
  for (const auto& a : cmds.read_image_png) argv.push_back(const_cast<char*>(a.c_str()));
  argv.push_back(nullptr);

  const std::string out_path_str = out_png_path.string();
  const pid_t pid = ::fork();
  if (pid == 0) {
    if (cmds.image_path_in_env) ::setenv("EPSILON_CLIP_OUT", out_path_str.c_str(), 1);
    const int devnull = ::open("/dev/null", O_WRONLY);
    if (devnull >= 0) {
      ::dup2(devnull, STDERR_FILENO);
      if (!cmds.image_via_stdout) ::dup2(devnull, STDOUT_FILENO);
      ::close(devnull);
    }
    if (cmds.image_via_stdout) {
      const int out_fd = ::open(out_path_str.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
      if (out_fd < 0) ::_exit(127);
      ::dup2(out_fd, STDOUT_FILENO);
      ::close(out_fd);
    }
    ::execvp(argv[0], argv.data());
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
