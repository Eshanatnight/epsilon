#pragma once

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <format>
#include <random>
#include <ranges>
#include <set>
#include <string>
#include <string_view>

template <class... Ts>
struct Overloaded : Ts... {
  using Ts::operator()...;
};

[[nodiscard]] inline std::int64_t now_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
      .count();
}

[[nodiscard]] inline std::string now_iso8601() {
  const auto now = std::chrono::system_clock::now();
  const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()) % 1000;
  const std::time_t t = std::chrono::system_clock::to_time_t(now);
  std::tm tm_utc{};
#if defined(_WIN32)
  gmtime_s(&tm_utc, &t);
#else
  gmtime_r(&t, &tm_utc);
#endif
  return std::format("{:04d}-{:02d}-{:02d}T{:02d}:{:02d}:{:02d}.{:03d}Z", tm_utc.tm_year + 1900, tm_utc.tm_mon + 1,
                     tm_utc.tm_mday, tm_utc.tm_hour, tm_utc.tm_min, tm_utc.tm_sec, ms.count());
}

[[nodiscard]] inline std::string generate_uuid_v4() {
  thread_local std::mt19937_64 gen = []() {
    std::random_device rd;
    return std::mt19937_64(rd());
  }();
  std::uniform_int_distribution<std::uint64_t> dis;
  std::uint64_t a = dis(gen);
  std::uint64_t b = dis(gen);
  a = (a & 0xFFFFFFFFFFFF0FFFULL) | 0x0000000000004000ULL;
  b = (b & 0x3FFFFFFFFFFFFFFFULL) | 0x8000000000000000ULL;

  return std::format("{:08x}-{:04x}-{:04x}-{:04x}-{:012x}", (a >> 32) & 0xFFFFFFFFULL, (a >> 16) & 0xFFFFULL,
                     a & 0xFFFFULL, (b >> 48) & 0xFFFFULL, b & 0xFFFFFFFFFFFFULL);
}

[[nodiscard]] inline std::string generate_short_id(const std::set<std::string>& existing = {}) {
  for (int attempt = 0; attempt < 100; ++attempt) {
    std::string id = generate_uuid_v4().substr(0, 8);
    if (!existing.contains(id)) return id;
  }
  return generate_uuid_v4();
}

[[nodiscard]] inline std::string base64_encode(std::string_view input) {
  static constexpr char TBL[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve(((input.size() + 2) / 3) * 4);
  int val = 0;
  int valb = -6;
  for (unsigned char c : input) {
    val = (val << 8) + c;
    valb += 8;
    while (valb >= 0) {
      out.push_back(TBL[(val >> valb) & 0x3F]);
      valb -= 6;
    }
  }
  if (valb > -6) out.push_back(TBL[((val << 8) >> (valb + 8)) & 0x3F]);
  while (out.size() % 4) out.push_back('=');
  return out;
}

[[nodiscard]] inline std::filesystem::path home_dir() {
  if (const char* h = std::getenv("HOME"); h && *h) return std::filesystem::path(h);
#if defined(_WIN32)
  if (const char* u = std::getenv("USERPROFILE"); u && *u) return std::filesystem::path(u);
#endif
  return std::filesystem::current_path();
}

[[nodiscard]] inline std::filesystem::path default_agent_dir() {
  if (const char* d = std::getenv("PI_CODING_AGENT_DIR"); d && *d) {
    return std::filesystem::path(d);
  }
  return home_dir() / ".epsilon" / "agent";
}

[[nodiscard]] inline std::string expand_tilde(std::string_view p) {
  if (p == "~") return home_dir().string();
  if (p.size() >= 2 && p[0] == '~' && p[1] == '/') {
    return (home_dir() / p.substr(2)).string();
  }
  return std::string(p);
}

[[nodiscard]] inline std::string trim_str(std::string_view sv) {
  std::size_t b = 0;
  while (b < sv.size() && (sv[b] == ' ' || sv[b] == '\t' || sv[b] == '\r' || sv[b] == '\n')) ++b;
  std::size_t e = sv.size();
  while (e > b && (sv[e - 1] == ' ' || sv[e - 1] == '\t' || sv[e - 1] == '\r' || sv[e - 1] == '\n')) --e;
  return std::string(sv.substr(b, e - b));
}

[[nodiscard]] inline std::string to_lower_str(std::string_view sv) {
  return sv | std::views::transform([](unsigned char c) {
           return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : static_cast<char>(c);
         }) |
         std::ranges::to<std::string>();
}

[[nodiscard]] inline std::string utf8_tail_slice(std::string_view sv, std::size_t max_bytes) {
  if (sv.size() <= max_bytes) return std::string(sv);
  std::size_t start = sv.size() - max_bytes;
  while (start < sv.size() && (static_cast<unsigned char>(sv[start]) & 0xC0) == 0x80) ++start;
  return std::string(sv.substr(start));
}

inline std::string utf8_head_slice_chars(std::string_view sv, std::size_t max_chars) {
  std::size_t i = 0;
  std::size_t chars = 0;
  while (i < sv.size() && chars < max_chars) {
    unsigned char c = static_cast<unsigned char>(sv[i]);
    std::size_t len = 1;
    if ((c & 0x80) == 0) len = 1;
    else if ((c & 0xE0) == 0xC0) len = 2;
    else if ((c & 0xF0) == 0xE0) len = 3;
    else if ((c & 0xF8) == 0xF0) len = 4;
    if (i + len > sv.size()) break;
    i += len;
    ++chars;
  }
  return std::string(sv.substr(0, i));
}

inline std::size_t utf8_char_count(std::string_view sv) {
  std::size_t chars = 0;
  for (std::size_t i = 0; i < sv.size();) {
    unsigned char c = static_cast<unsigned char>(sv[i]);
    std::size_t len = 1;
    if ((c & 0x80) == 0) len = 1;
    else if ((c & 0xE0) == 0xC0) len = 2;
    else if ((c & 0xF0) == 0xE0) len = 3;
    else if ((c & 0xF8) == 0xF0) len = 4;
    i += (i + len <= sv.size()) ? len : 1;
    ++chars;
  }
  return chars;
}

[[nodiscard]] inline std::string format_tokens_compact(std::int64_t count) {
  const double kilos = static_cast<double>(count) / 1000.0;
  const double millions = static_cast<double>(count) / 1000000.0;
  if (count >= 0 && count < 1000) return std::format("{}", count);
  if (millions >= 10.0 || millions <= -10.0) return std::format("{}M", std::round(millions));
  if (kilos >= -10.0 && kilos < 10.0) return std::format("{:.1f}k", kilos);
  if (kilos < 1000.0) return std::format("{}k", std::round(kilos));
  if (millions >= -10.0 && millions < 10.0) return std::format("{:.1f}M", millions);
  return std::format("{}M", std::round(millions));
}
