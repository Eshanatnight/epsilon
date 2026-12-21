#include "core/image.hpp"
#include "core/json_util.hpp"

#include <sys/wait.h>
#include <unistd.h>
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <vector>

namespace {

std::uint16_t u16_be(const std::string& b, std::size_t off) {
  return (static_cast<std::uint16_t>(static_cast<unsigned char>(b[off])) << 8) |
         static_cast<std::uint16_t>(static_cast<unsigned char>(b[off + 1]));
}

std::uint16_t u16_le(const std::string& b, std::size_t off) {
  return static_cast<std::uint16_t>(static_cast<unsigned char>(b[off])) |
         (static_cast<std::uint16_t>(static_cast<unsigned char>(b[off + 1])) << 8);
}

std::uint32_t u32_be(const std::string& b, std::size_t off) {
  return (static_cast<std::uint32_t>(static_cast<unsigned char>(b[off])) << 24) |
         (static_cast<std::uint32_t>(static_cast<unsigned char>(b[off + 1])) << 16) |
         (static_cast<std::uint32_t>(static_cast<unsigned char>(b[off + 2])) << 8) |
         static_cast<std::uint32_t>(static_cast<unsigned char>(b[off + 3]));
}

std::uint32_t u32_le(const std::string& b, std::size_t off) {
  return static_cast<std::uint32_t>(static_cast<unsigned char>(b[off])) |
         (static_cast<std::uint32_t>(static_cast<unsigned char>(b[off + 1])) << 8) |
         (static_cast<std::uint32_t>(static_cast<unsigned char>(b[off + 2])) << 16) |
         (static_cast<std::uint32_t>(static_cast<unsigned char>(b[off + 3])) << 24);
}

std::string read_file_bytes(const std::filesystem::path& p) {
  std::ifstream ifs(p, std::ios::binary | std::ios::ate);
  if (!ifs) return "";
  const auto sz = ifs.tellg();
  if (sz <= 0) return "";
  std::string buf(static_cast<std::size_t>(sz), '\0');
  ifs.seekg(0);
  ifs.read(buf.data(), sz);
  return buf;
}

} // namespace

ImageDimensions detect_image_dimensions(const std::string& raw, const std::string& mime_type) {
  if (mime_type == "image/png" && raw.size() >= 24 && static_cast<unsigned char>(raw[0]) == 0x89 &&
      raw.substr(1, 3) == "PNG") {
    return {static_cast<int>(u32_be(raw, 16)), static_cast<int>(u32_be(raw, 20))};
  }
  if (mime_type == "image/gif" && raw.size() >= 10 && raw.starts_with("GIF")) {
    return {static_cast<int>(u16_le(raw, 6)), static_cast<int>(u16_le(raw, 8))};
  }
  if (mime_type == "image/bmp" && raw.size() >= 26 && raw.starts_with("BM")) {
    return {static_cast<int>(u32_le(raw, 18)), static_cast<int>(u32_le(raw, 22))};
  }
  if (mime_type == "image/jpeg" && raw.size() >= 4 && static_cast<unsigned char>(raw[0]) == 0xFF &&
      static_cast<unsigned char>(raw[1]) == 0xD8) {
    std::size_t i = 2;
    while (i + 9 < raw.size()) {
      if (static_cast<unsigned char>(raw[i]) != 0xFF) {
        ++i;
        continue;
      }
      const unsigned char marker = static_cast<unsigned char>(raw[i + 1]);
      if (marker == 0xD9 || marker == 0xDA) break;
      if (marker == 0x00 || (marker >= 0xD0 && marker <= 0xD7)) {
        i += 2;
        continue;
      }
      if (i + 3 >= raw.size()) break;
      const std::uint16_t seg_len = u16_be(raw, i + 2);
      if (seg_len < 2 || static_cast<std::size_t>(seg_len) > raw.size() - i - 2) break;
      if ((marker >= 0xC0 && marker <= 0xC3) || (marker >= 0xC5 && marker <= 0xC7) ||
          (marker >= 0xC9 && marker <= 0xCB) || (marker >= 0xCD && marker <= 0xCF)) {
        if (i + 8 < raw.size()) {
          return {static_cast<int>(u16_be(raw, i + 7)), static_cast<int>(u16_be(raw, i + 5))};
        }
      }
      i += 2 + seg_len;
    }
  }
  return {};
}

ProcessedImage process_image_file(const std::filesystem::path& path, const std::string& mime_type, int max_dim,
                                  bool auto_resize) {
  ProcessedImage out;
  out.mime_type = mime_type;
  out.data = read_file_bytes(path);
  if (out.data.empty()) return out;

  const auto dims = detect_image_dimensions(out.data, mime_type);
  out.width = dims.width;
  out.height = dims.height;

  if (!auto_resize || max_dim <= 0 || (dims.width <= max_dim && dims.height <= max_dim)) {
    return out;
  }

  const std::filesystem::path tmp_out =
      std::filesystem::temp_directory_path() / ("epsilon-resize-" + generate_short_id() + ".png");
  const std::string dim_str = std::to_string(max_dim);
#ifdef EPSILON_MACOS
  const char* argv[] = {"sips",       "-Z",    dim_str.c_str(), "-s",   "format", "png",
                        path.c_str(), "--out", tmp_out.c_str(), nullptr};
#else
  const std::string resize_arg = dim_str + "x" + dim_str + ">";
  const char* argv[] = {"magick", path.c_str(), "-resize", resize_arg.c_str(), tmp_out.c_str(), nullptr};
#endif
  bool resize_ok = false;
  const pid_t pid = ::fork();
  if (pid == 0) {
    ::execvp(argv[0], const_cast<char* const*>(argv));
    ::_exit(127);
  }
  if (pid > 0) {
    int status = 0;
    if (::waitpid(pid, &status, 0) > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0) {
      resize_ok = true;
    }
  }
  if (resize_ok) {
    std::string resized_bytes = read_file_bytes(tmp_out);
    if (!resized_bytes.empty()) {
      const auto rdims = detect_image_dimensions(resized_bytes, "image/png");
      out.data = std::move(resized_bytes);
      out.mime_type = "image/png";
      out.width = rdims.width;
      out.height = rdims.height;
      out.resized = true;
    }
  }
  std::error_code ec;
  std::filesystem::remove(tmp_out, ec);
  return out;
}

TerminalImageProtocol detect_terminal_image_protocol(const std::string& term_program, const std::string& term,
                                                     const std::string& kitty_window_id) {
  const std::string tp = to_lower_str(term_program);
  const std::string tm = to_lower_str(term);
  if (!kitty_window_id.empty() || tm.find("kitty") != std::string::npos || tp == "ghostty") {
    return TerminalImageProtocol::Kitty;
  }
  if (tp == "iterm.app" || tp == "wezterm" || tp == "mintty") {
    return TerminalImageProtocol::ITerm2;
  }
  return TerminalImageProtocol::None;
}

std::string format_kitty_image_escape(const std::string& base64_data, int cols, int rows) {
  constexpr std::size_t CHUNK = 4096;
  std::string out;
  for (std::size_t off = 0; off < base64_data.size(); off += CHUNK) {
    const std::size_t len = std::min(CHUNK, base64_data.size() - off);
    const bool more = (off + len) < base64_data.size();
    if (off == 0) {
      out +=
          "\x1b_Ga=T,f=100,c=" + std::to_string(cols) + ",r=" + std::to_string(rows) + ",m=" + (more ? "1" : "0") + ";";
    } else {
      out += "\x1b_Gm=" + std::string(more ? "1" : "0") + ";";
    }
    out.append(base64_data, off, len);
    out += "\x1b\\";
  }
  return out;
}

std::string format_iterm2_image_escape(const std::string& base64_data, int cols, int rows) {
  return "\x1b]1337;File=inline=1;width=" + std::to_string(cols) + ";height=" + std::to_string(rows) +
         ";preserveAspectRatio=1:" + base64_data + "\x07";
}

std::string format_inline_image_passthrough(const std::string& base64_data, TerminalImageProtocol proto, int cols,
                                            int rows) {
  if (base64_data.empty()) return "";
  if (proto == TerminalImageProtocol::Kitty) return format_kitty_image_escape(base64_data, cols, rows);
  if (proto == TerminalImageProtocol::ITerm2) return format_iterm2_image_escape(base64_data, cols, rows);
  return "";
}

bool emit_inline_image_to_tty(const std::string& base64_data, int cols, int rows) {
  if (::isatty(STDOUT_FILENO) == 0) return false;
  auto env_s = [](const char* k) -> std::string {
    const char* v = std::getenv(k);
    return (v && *v) ? std::string(v) : "";
  };
  const auto proto = detect_terminal_image_protocol(env_s("TERM_PROGRAM"), env_s("TERM"), env_s("KITTY_WINDOW_ID"));
  const std::string seq = format_inline_image_passthrough(base64_data, proto, cols, rows);
  if (seq.empty()) return false;
  std::ofstream tty("/dev/tty", std::ios::binary | std::ios::app);
  if (!tty) return false;
  tty << seq << "\n" << std::flush;
  return true;
}
