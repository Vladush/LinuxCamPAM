#pragma once

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace config_parser {

// ASCII only, so the locale of the program that loads the PAM module does not
// matter.
inline std::string to_lower(std::string_view text) {
  std::string lower(text);
  std::transform(lower.begin(), lower.end(), lower.begin(), [](char c) {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
  });
  return lower;
}

// Section and key names are the same name in upper and lower case.
struct NameLess {
  bool operator()(std::string_view lhs, std::string_view rhs) const {
    return to_lower(lhs) < to_lower(rhs);
  }
};

using IniData =
    std::map<std::string, std::map<std::string, std::string, NameLess>, NameLess>;

inline std::string_view trim(std::string_view s) {
  auto start = s.find_first_not_of(" \t\r\n");
  if (start == std::string_view::npos) return {};
  auto end = s.find_last_not_of(" \t\r\n");
  return s.substr(start, end - start + 1);
}

// Removes the double quotes around a value. A value of several words, such as
// "/opt/my locker" --color "#000000", keeps its quotes: the first and the last
// one do not belong together there.
inline std::string_view unquote(std::string_view s) {
  if (s.size() < 2 || s.front() != '"' || s.back() != '"') return s;
  const size_t after = s.find('"', 1) + 1;
  if (after < s.size() && (s.at(after) == ' ' || s.at(after) == '\t')) return s;
  return s.substr(1, s.size() - 2);
}

inline std::vector<std::string> split_trimmed(std::string_view input, char delimiter = ',') {
  std::vector<std::string> result;
  while (!input.empty()) {
    auto end = input.find(delimiter);
    auto item = trim(input.substr(0, end));
    if (!item.empty()) result.emplace_back(item);
    if (end == std::string_view::npos) break;
    input.remove_prefix(end + 1);
  }
  return result;
}

// Cuts off the comment. A ';' or '#' inside quotes belongs to the value. A
// single quote opens only at the start of a word: the one in "it's" is an
// ordinary character.
inline std::string_view strip_comments_and_trim(std::string_view sv) {
  constexpr std::string_view kBeforeWord = " \t=";
  char open_quote = '\0';
  char previous = '\0';
  size_t end_idx = sv.size();
  for (size_t i = 0; i < sv.size(); ++i) {
    const char c = sv.at(i);
    if (open_quote != '\0') {
      if (c == open_quote) open_quote = '\0';
    } else if (c == '"' ||
               (c == '\'' &&
                kBeforeWord.find(previous) != std::string_view::npos)) {
      open_quote = c;
    } else if (c == ';' || c == '#') {
      end_idx = i;
      break;
    }
    previous = c;
  }
  if (open_quote != '\0') throw std::invalid_argument("Unterminated quoted value");
  return trim(sv.substr(0, end_idx));
}

inline void parse_ini_line(std::string_view line, std::string& current_section, IniData& data) {
  std::string_view sv = strip_comments_and_trim(line);
  if (sv.empty()) return;

  if (sv.front() == '[') {
    if (sv.back() != ']' || sv.find(']') != sv.size() - 1 ||
        sv.find('[', 1) != std::string_view::npos || trim(sv.substr(1, sv.size() - 2)).empty())
      throw std::invalid_argument("Malformed section header");
    current_section = std::string(trim(sv.substr(1, sv.size() - 2)));
    return;
  }

  auto eq_pos = sv.find('=');
  if (eq_pos == std::string_view::npos) throw std::invalid_argument("Expected key=value");

  std::string_view key = trim(sv.substr(0, eq_pos));
  std::string_view val = unquote(trim(sv.substr(eq_pos + 1)));

  if (key.empty() || key.find_first_of("[] \t") != std::string_view::npos)
    throw std::invalid_argument("Invalid configuration key");

  auto &section = data[current_section];
  if (section.find(std::string(key)) != section.end()) {
    throw std::invalid_argument("Duplicate configuration key: " +
                                std::string(key));
  }
  section.emplace(std::string(key), std::string(val));
}

inline std::string_view normalized_value(std::string_view val) {
  return trim(unquote(trim(val)));
}

inline std::optional<bool> parse_bool_strict(std::string_view val) {
  const auto unq = normalized_value(val);
  if (unq == "true" || unq == "1" || unq == "on" || unq == "yes") return true;
  if (unq == "false" || unq == "0" || unq == "off" || unq == "no") return false;
  return std::nullopt;
}

inline std::optional<int> parse_int_strict(std::string_view val, int min_val = std::numeric_limits<int>::min(), int max_val = std::numeric_limits<int>::max()) {
  const auto unq = normalized_value(val);
  if (unq.empty()) return std::nullopt;
  int parsed = 0;
  auto [ptr, ec] = std::from_chars(unq.data(), unq.data() + unq.size(), parsed);
  if (ec == std::errc{} && ptr == unq.data() + unq.size()) {
    if (parsed >= min_val && parsed <= max_val) return parsed;
  }
  return std::nullopt;
}

inline std::optional<uint32_t> parse_uint32_strict(
    std::string_view val, uint32_t min_val = 0,
    uint32_t max_val = std::numeric_limits<uint32_t>::max() - 1) {
  const auto unq = normalized_value(val);
  if (unq.empty()) return std::nullopt;
  uint32_t parsed = 0;
  auto [ptr, ec] = std::from_chars(unq.data(), unq.data() + unq.size(), parsed);
  if (ec == std::errc{} && ptr == unq.data() + unq.size() &&
      parsed >= min_val && parsed <= max_val) {
    return parsed;
  }
  return std::nullopt;
}

inline std::optional<float> parse_float_strict(std::string_view val, float min_val = -std::numeric_limits<float>::infinity(), float max_val = std::numeric_limits<float>::infinity()) {
  const auto unq = normalized_value(val);
  if (unq.empty()) return std::nullopt;
#if defined(__cpp_lib_to_chars) && __cpp_lib_to_chars >= 201611L
  float parsed = 0.0f;
  auto [ptr, ec] = std::from_chars(unq.data(), unq.data() + unq.size(), parsed);
  if (ec == std::errc{} && ptr == unq.data() + unq.size() &&
      std::isfinite(parsed) && parsed >= min_val && parsed <= max_val) {
    return parsed;
  }
  return std::nullopt;
#else
  try {
    size_t pos = 0;
    const float parsed = std::stof(std::string(unq), &pos);
    if (pos == unq.size() && std::isfinite(parsed) && parsed >= min_val &&
        parsed <= max_val) {
      return parsed;
    }
  } catch (...) {}
  return std::nullopt;
#endif
}

} // namespace config_parser
