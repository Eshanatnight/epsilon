#pragma once

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <iomanip>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <string_view>

inline std::int64_t now_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

inline std::string now_iso8601() {
  auto now = std::chrono::system_clock::now();
  auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()) % 1000;
  std::time_t t = std::chrono::system_clock::to_time_t(now);
  std::tm tm_utc{};
#if defined(_WIN32)
  gmtime_s(&tm_utc, &t);
#else
  gmtime_r(&t, &tm_utc);
#endif
  std::ostringstream oss;
  oss << std::put_time(&tm_utc, "%Y-%m-%dT%H:%M:%S")
      << '.' << std::setw(3) << std::setfill('0') << ms.count() << 'Z';
  return oss.str();
}

inline std::string generate_uuid_v4() {
  std::random_device rd;
  std::mt19937_64 gen(rd());
  std::uniform_int_distribution<std::uint64_t> dis;
  std::uint64_t a = dis(gen);
  std::uint64_t b = dis(gen);
  a = (a & 0xFFFFFFFFFFFF0FFFULL) | 0x0000000000004000ULL;
  b = (b & 0x3FFFFFFFFFFFFFFFULL) | 0x8000000000000000ULL;

  std::ostringstream oss;
  oss << std::hex << std::setfill('0')
      << std::setw(8) << ((a >> 32) & 0xFFFFFFFF) << '-'
      << std::setw(4) << ((a >> 16) & 0xFFFF) << '-'
      << std::setw(4) << (a & 0xFFFF) << '-'
      << std::setw(4) << ((b >> 48) & 0xFFFF) << '-'
      << std::setw(12) << (b & 0xFFFFFFFFFFFFULL);
  return oss.str();
}

inline std::string generate_short_id(const std::set<std::string>& existing = {}) {
  for (int attempt = 0; attempt < 100; ++attempt) {
    std::string id = generate_uuid_v4().substr(0, 8);
    if (!existing.contains(id)) return id;
  }
  return generate_uuid_v4();
}

inline std::string base64_encode(std::string_view input) {
  static constexpr char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve(((input.size() + 2) / 3) * 4);
  int val = 0;
  int valb = -6;
  for (unsigned char c : input) {
    val = (val << 8) + c;
    valb += 8;
    while (valb >= 0) {
      out.push_back(tbl[(val >> valb) & 0x3F]);
      valb -= 6;
    }
  }
  if (valb > -6) out.push_back(tbl[((val << 8) >> (valb + 8)) & 0x3F]);
  while (out.size() % 4) out.push_back('=');
  return out;
}

inline std::filesystem::path home_dir() {
  if (const char* h = std::getenv("HOME"); h && *h) return std::filesystem::path(h);
  return std::filesystem::current_path();
}

inline std::filesystem::path default_agent_dir() {
  if (const char* d = std::getenv("PI_CODING_AGENT_DIR"); d && *d) {
    return std::filesystem::path(d);
  }
  return home_dir() / ".epsilon" / "agent";
}

inline std::string expand_tilde(const std::string& p) {
  if (p == "~") return home_dir().string();
  if (p.size() >= 2 && p[0] == '~' && p[1] == '/') {
    return (home_dir() / p.substr(2)).string();
  }
  return p;
}

inline std::string trim_str(std::string_view sv) {
  size_t b = 0;
  while (b < sv.size() && (sv[b] == ' ' || sv[b] == '\t' || sv[b] == '\r' || sv[b] == '\n')) ++b;
  size_t e = sv.size();
  while (e > b && (sv[e - 1] == ' ' || sv[e - 1] == '\t' || sv[e - 1] == '\r' || sv[e - 1] == '\n')) --e;
  return std::string(sv.substr(b, e - b));
}

inline std::string to_lower_str(std::string_view sv) {
  std::string out(sv);
  for (char& c : out) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return out;
}

inline std::string utf8_tail_slice(std::string_view sv, size_t max_bytes) {
  if (sv.size() <= max_bytes) return std::string(sv);
  size_t start = sv.size() - max_bytes;
  while (start < sv.size() && (static_cast<unsigned char>(sv[start]) & 0xC0) == 0x80) ++start;
  return std::string(sv.substr(start));
}

inline std::string utf8_head_slice_chars(std::string_view sv, size_t max_chars) {
  size_t i = 0;
  size_t chars = 0;
  while (i < sv.size() && chars < max_chars) {
    unsigned char c = static_cast<unsigned char>(sv[i]);
    size_t len = 1;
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

inline size_t utf8_char_count(std::string_view sv) {
  size_t chars = 0;
  for (size_t i = 0; i < sv.size();) {
    unsigned char c = static_cast<unsigned char>(sv[i]);
    size_t len = 1;
    if ((c & 0x80) == 0) len = 1;
    else if ((c & 0xE0) == 0xC0) len = 2;
    else if ((c & 0xF0) == 0xE0) len = 3;
    else if ((c & 0xF8) == 0xF0) len = 4;
    i += (i + len <= sv.size()) ? len : 1;
    ++chars;
  }
  return chars;
}
