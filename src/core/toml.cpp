#include "core/toml.hpp"

#include <cctype>
#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <vector>

namespace {

void append_utf8(std::string& out, uint32_t cp) {
  if (cp <= 0x7F) {
    out.push_back(static_cast<char>(cp));
  } else if (cp <= 0x7FF) {
    out.push_back(static_cast<char>(0xC0 | ((cp >> 6) & 0x1F)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else if (cp <= 0xFFFF) {
    out.push_back(static_cast<char>(0xE0 | ((cp >> 12) & 0x0F)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else if (cp <= 0x10FFFF) {
    out.push_back(static_cast<char>(0xF0 | ((cp >> 18) & 0x07)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  }
}

bool is_bare_key_char(char c) {
  const auto uc = static_cast<unsigned char>(c);
  return std::isalnum(uc) != 0 || c == '_' || c == '-';
}

struct TomlParser {
  std::string_view src;
  std::size_t pos = 0;
  std::string err;

  bool eof() const { return pos >= src.size(); }
  char peek(std::size_t offset = 0) const { return (pos + offset < src.size()) ? src[pos + offset] : '\0'; }

  void skip_ws() {
    while (!eof() && (src[pos] == ' ' || src[pos] == '\t')) ++pos;
  }

  void skip_ws_and_comments() {
    while (!eof()) {
      const char c = src[pos];
      if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
        ++pos;
      } else if (c == '#') {
        while (!eof() && src[pos] != '\n') ++pos;
      } else {
        break;
      }
    }
  }

  bool skip_line_end_or_comment() {
    skip_ws();
    if (eof()) return true;
    if (src[pos] == '#') {
      while (!eof() && src[pos] != '\n') ++pos;
    }
    if (eof()) return true;
    if (src[pos] == '\r') ++pos;
    if (!eof() && src[pos] == '\n') {
      ++pos;
      return true;
    }
    err = "Unexpected trailing characters on line";
    return false;
  }

  bool parse_hex_escape(int digits, uint32_t& out) {
    if (pos + static_cast<std::size_t>(digits) > src.size()) {
      err = "Incomplete unicode escape";
      return false;
    }
    uint32_t val = 0;
    for (int i = 0; i < digits; ++i) {
      const char c = src[pos++];
      val <<= 4;
      if (c >= '0' && c <= '9') val |= static_cast<uint32_t>(c - '0');
      else if (c >= 'a' && c <= 'f') val |= static_cast<uint32_t>(c - 'a' + 10);
      else if (c >= 'A' && c <= 'F') val |= static_cast<uint32_t>(c - 'A' + 10);
      else {
        err = "Invalid hex digit in unicode escape";
        return false;
      }
    }
    out = val;
    return true;
  }

  bool parse_basic_string(std::string& out, bool multiline) {
    if (multiline) {
      if (src.substr(pos, 3) != R"(""")") return false;
      pos += 3;
      if (peek() == '\r' && peek(1) == '\n') pos += 2;
      else if (peek() == '\n') ++pos;
    } else {
      if (peek() != '"') return false;
      ++pos;
    }

    while (!eof()) {
      if (multiline) {
        if (src.substr(pos, 3) == R"(""")") {
          pos += 3;
          while (peek() == '"' && out.size() < 1000000) {
            // Allow up to 2 extra quotes before closing delimiter per TOML spec.
            if (peek(1) == '"' && peek(2) == '"') break;
            out.push_back('"');
            ++pos;
          }
          return true;
        }
      } else {
        if (src[pos] == '"') {
          ++pos;
          return true;
        }
        if (src[pos] == '\n' || src[pos] == '\r') {
          err = "Unterminated basic string";
          return false;
        }
      }

      const char c = src[pos++];
      if (c == '\\') {
        if (eof()) {
          err = "Unterminated escape sequence";
          return false;
        }
        const char esc = src[pos++];
        switch (esc) {
          case '"': out.push_back('"'); break;
          case '\\': out.push_back('\\'); break;
          case 'b': out.push_back('\b'); break;
          case 'f': out.push_back('\f'); break;
          case 'n': out.push_back('\n'); break;
          case 'r': out.push_back('\r'); break;
          case 't': out.push_back('\t'); break;
          case 'u': {
            uint32_t cp = 0;
            if (!parse_hex_escape(4, cp)) return false;
            append_utf8(out, cp);
            break;
          }
          case 'U': {
            uint32_t cp = 0;
            if (!parse_hex_escape(8, cp)) return false;
            append_utf8(out, cp);
            break;
          }
          case '\r':
          case '\n':
            if (!multiline) {
              err = "Invalid line-ending backslash in single-line string";
              return false;
            }
            if (esc == '\r' && peek() == '\n') ++pos;
            while (!eof() && (src[pos] == ' ' || src[pos] == '\t' || src[pos] == '\r' || src[pos] == '\n')) ++pos;
            break;
          case ' ':
          case '\t':
            if (!multiline) {
              err = "Invalid escape sequence";
              return false;
            }
            while (!eof() && (src[pos] == ' ' || src[pos] == '\t')) ++pos;
            if (peek() == '\r') ++pos;
            if (peek() != '\n') {
              err = "Invalid line-ending backslash";
              return false;
            }
            ++pos;
            while (!eof() && (src[pos] == ' ' || src[pos] == '\t' || src[pos] == '\r' || src[pos] == '\n')) ++pos;
            break;
          default: err = std::string("Unknown escape sequence: \\") + esc; return false;
        }
      } else {
        out.push_back(c);
      }
    }
    err = "Unterminated basic string";
    return false;
  }

  bool parse_literal_string(std::string& out, bool multiline) {
    if (multiline) {
      if (src.substr(pos, 3) != "'''") return false;
      pos += 3;
      if (peek() == '\r' && peek(1) == '\n') pos += 2;
      else if (peek() == '\n') ++pos;
    } else {
      if (peek() != '\'') return false;
      ++pos;
    }

    while (!eof()) {
      if (multiline) {
        if (src.substr(pos, 3) == "'''") {
          pos += 3;
          while (peek() == '\'') {
            if (peek(1) == '\'' && peek(2) == '\'') break;
            out.push_back('\'');
            ++pos;
          }
          return true;
        }
      } else {
        if (src[pos] == '\'') {
          ++pos;
          return true;
        }
        if (src[pos] == '\n' || src[pos] == '\r') {
          err = "Unterminated literal string";
          return false;
        }
      }
      out.push_back(src[pos++]);
    }
    err = "Unterminated literal string";
    return false;
  }

  bool parse_key_part(std::string& out) {
    skip_ws();
    if (eof()) {
      err = "Expected key";
      return false;
    }
    if (peek() == '"') return parse_basic_string(out, false);
    if (peek() == '\'') return parse_literal_string(out, false);
    const std::size_t start = pos;
    while (!eof() && is_bare_key_char(src[pos])) ++pos;
    if (pos == start) {
      err = "Invalid key";
      return false;
    }
    out.assign(src.substr(start, pos - start));
    return true;
  }

  bool parse_dotted_key(std::vector<std::string>& parts) {
    parts.clear();
    while (true) {
      std::string part;
      if (!parse_key_part(part)) return false;
      parts.push_back(std::move(part));
      skip_ws();
      if (peek() == '.') {
        ++pos;
        continue;
      }
      break;
    }
    return true;
  }

  bool parse_value(nlohmann::json& out) {
    skip_ws();
    if (eof()) {
      err = "Expected value";
      return false;
    }
    if (src.substr(pos, 3) == R"(""")") {
      std::string s;
      if (!parse_basic_string(s, true)) return false;
      out = std::move(s);
      return true;
    }
    if (peek() == '"') {
      std::string s;
      if (!parse_basic_string(s, false)) return false;
      out = std::move(s);
      return true;
    }
    if (src.substr(pos, 3) == "'''") {
      std::string s;
      if (!parse_literal_string(s, true)) return false;
      out = std::move(s);
      return true;
    }
    if (peek() == '\'') {
      std::string s;
      if (!parse_literal_string(s, false)) return false;
      out = std::move(s);
      return true;
    }
    if (peek() == '[') return parse_array(out);
    if (peek() == '{') return parse_inline_table(out);

    const std::size_t start = pos;
    while (!eof()) {
      const char c = src[pos];
      if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '#' || c == ',' || c == ']' || c == '}') break;
      ++pos;
    }
    const std::string_view tok = src.substr(start, pos - start);
    if (tok == "true") {
      out = true;
      return true;
    }
    if (tok == "false") {
      out = false;
      return true;
    }

    std::string cleaned;
    cleaned.reserve(tok.size());
    for (char c : tok) {
      if (c != '_') cleaned.push_back(c);
    }
    if (cleaned.empty()) {
      err = "Empty value";
      return false;
    }
    const bool is_float = (cleaned.find('.') != std::string::npos || cleaned.find('e') != std::string::npos ||
                           cleaned.find('E') != std::string::npos);
    if (is_float) {
      char* endp = nullptr;
      const double dv = std::strtod(cleaned.c_str(), &endp);
      if (endp == cleaned.c_str() + cleaned.size()) {
        out = dv;
        return true;
      }
    } else {
      std::int64_t iv = 0;
      const auto [ptr, ec] = std::from_chars(cleaned.data(), cleaned.data() + cleaned.size(), iv);
      if (ec == std::errc{} && ptr == cleaned.data() + cleaned.size()) {
        out = iv;
        return true;
      }
    }

    err = "Invalid TOML value: " + std::string(tok);
    return false;
  }

  bool parse_array(nlohmann::json& out) {
    ++pos; // '['
    out = nlohmann::json::array();
    while (true) {
      skip_ws_and_comments();
      if (eof()) {
        err = "Unterminated array";
        return false;
      }
      if (peek() == ']') {
        ++pos;
        return true;
      }
      nlohmann::json elem;
      if (!parse_value(elem)) return false;
      out.push_back(std::move(elem));
      skip_ws_and_comments();
      if (peek() == ',') {
        ++pos;
        continue;
      }
      if (peek() == ']') {
        ++pos;
        return true;
      }
      err = "Expected ',' or ']' in array";
      return false;
    }
  }

  bool set_dotted_key(nlohmann::json& table, const std::vector<std::string>& parts, nlohmann::json val) {
    nlohmann::json* cur = &table;
    for (std::size_t i = 0; i + 1 < parts.size(); ++i) {
      const std::string& k = parts[i];
      if (!cur->contains(k)) {
        (*cur)[k] = nlohmann::json::object();
      } else if (!(*cur)[k].is_object()) {
        err = "Key conflict at: " + k;
        return false;
      }
      cur = &((*cur)[k]);
    }
    (*cur)[parts.back()] = std::move(val);
    return true;
  }

  bool parse_inline_table(nlohmann::json& out) {
    ++pos; // '{'
    out = nlohmann::json::object();
    while (true) {
      skip_ws();
      if (eof()) {
        err = "Unterminated inline table";
        return false;
      }
      if (peek() == '}') {
        ++pos;
        return true;
      }
      std::vector<std::string> parts;
      if (!parse_dotted_key(parts)) return false;
      skip_ws();
      if (peek() != '=') {
        err = "Expected '=' in inline table";
        return false;
      }
      ++pos;
      nlohmann::json val;
      if (!parse_value(val)) return false;
      if (!set_dotted_key(out, parts, std::move(val))) return false;
      skip_ws();
      if (peek() == ',') {
        ++pos;
        continue;
      }
      if (peek() == '}') {
        ++pos;
        return true;
      }
      err = "Expected ',' or '}' in inline table";
      return false;
    }
  }

  nlohmann::json* ensure_table(nlohmann::json& root, const std::vector<std::string>& parts) {
    nlohmann::json* cur = &root;
    for (const std::string& k : parts) {
      if (!cur->contains(k)) {
        (*cur)[k] = nlohmann::json::object();
      } else if (!(*cur)[k].is_object()) {
        err = "Table conflicts with existing non-table key: " + k;
        return nullptr;
      }
      cur = &((*cur)[k]);
    }
    return cur;
  }

  std::optional<nlohmann::json> parse() {
    if (src.size() >= 3 && static_cast<unsigned char>(src[0]) == 0xEF && static_cast<unsigned char>(src[1]) == 0xBB &&
        static_cast<unsigned char>(src[2]) == 0xBF) {
      pos = 3;
    }
    nlohmann::json root = nlohmann::json::object();
    nlohmann::json* current_table = &root;

    while (true) {
      skip_ws_and_comments();
      if (eof()) break;

      if (peek() == '[') {
        ++pos;
        const bool is_array_table = (peek() == '[');
        if (is_array_table) ++pos;
        std::vector<std::string> parts;
        if (!parse_dotted_key(parts)) return std::nullopt;
        skip_ws();
        if (is_array_table) {
          if (peek() != ']' || peek(1) != ']') {
            err = "Expected ']]'";
            return std::nullopt;
          }
          pos += 2;
        } else {
          if (peek() != ']') {
            err = "Expected ']'";
            return std::nullopt;
          }
          ++pos;
        }
        if (!skip_line_end_or_comment()) return std::nullopt;
        if (is_array_table) {
          nlohmann::json* parent = &root;
          for (std::size_t i = 0; i + 1 < parts.size(); ++i) {
            if (!parent->contains(parts[i])) (*parent)[parts[i]] = nlohmann::json::object();
            else if (!(*parent)[parts[i]].is_object()) {
              err = "Key conflict";
              return std::nullopt;
            }
            parent = &((*parent)[parts[i]]);
          }
          const std::string& last = parts.back();
          if (!parent->contains(last)) (*parent)[last] = nlohmann::json::array();
          else if (!(*parent)[last].is_array()) {
            err = "Array-of-tables conflicts with non-array key";
            return std::nullopt;
          }
          (*parent)[last].push_back(nlohmann::json::object());
          current_table = &((*parent)[last].back());
        } else {
          current_table = ensure_table(root, parts);
          if (!current_table) return std::nullopt;
        }
        continue;
      }

      std::vector<std::string> parts;
      if (!parse_dotted_key(parts)) return std::nullopt;
      skip_ws();
      if (peek() != '=') {
        err = "Expected '=' after key";
        return std::nullopt;
      }
      ++pos;
      nlohmann::json val;
      if (!parse_value(val)) return std::nullopt;
      if (!skip_line_end_or_comment()) return std::nullopt;
      if (!set_dotted_key(*current_table, parts, std::move(val))) return std::nullopt;
    }

    return root;
  }
};

} // namespace

std::optional<nlohmann::json> toml_parse(std::string_view input, std::string* error) {
  TomlParser parser{input, 0, {}};
  auto res = parser.parse();
  if (!res && error) *error = parser.err;
  return res;
}
