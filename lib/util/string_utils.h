#pragma once

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <expected>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <vector>

namespace StringUtils {

  inline std::string_view trimLeftView(std::string_view s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front())) != 0) {
      s.remove_prefix(1);
    }
    return s;
  }

  inline std::string_view trimRightView(std::string_view s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())) != 0) {
      s.remove_suffix(1);
    }
    return s;
  }

  inline std::string_view trimView(std::string_view s) { return trimRightView(trimLeftView(s)); }

  inline std::string trim(std::string_view s) { return std::string(trimView(s)); }

  // Window titles may contain embedded newlines, collapse to a single display/match line.
  inline std::string windowTitleSingleLine(std::string_view text) {
    if (text.empty()) {
      return {};
    }

    std::string out;
    out.reserve(text.size());
    bool pendingSpace = false;
    for (char value : text) {
      const auto ch = static_cast<unsigned char>(value);
      if (ch == '\n' || ch == '\r' || ch == '\t' || ch == '\v' || ch == '\f' || ch == ' ' || std::isspace(ch) != 0) {
        pendingSpace = !out.empty();
        continue;
      }
      if (pendingSpace) {
        out.push_back(' ');
        pendingSpace = false;
      }
      out.push_back(static_cast<char>(ch));
    }
    return out;
  }

  template <typename T> inline std::optional<T> parseDotDecimal(std::string_view text) {
    static_assert(std::is_floating_point_v<T>);

    const std::string trimmed = trim(text);
    if (trimmed.empty()) {
      return std::nullopt;
    }

    T value{};
    const char* begin = trimmed.data();
    const char* end = begin + trimmed.size();
    const auto [ptr, ec] = std::from_chars(begin, end, value, std::chars_format::general);
    if (ec != std::errc{} || ptr != end || !std::isfinite(value)) {
      return std::nullopt;
    }
    return value;
  }

  inline std::string formatDotDecimal(double value) {
    std::array<char, 64> buffer{};
    const auto [ptr, ec] = std::to_chars(buffer.data(), buffer.data() + buffer.size(), value);
    if (ec != std::errc{}) {
      return {};
    }
    return std::string(buffer.data(), ptr);
  }

  inline std::string formatFixedDotDecimal(double value, int precision) {
    std::array<char, 64> buffer{};
    const auto [ptr, ec] =
        std::to_chars(buffer.data(), buffer.data() + buffer.size(), value, std::chars_format::fixed, precision);
    if (ec != std::errc{}) {
      return {};
    }
    return std::string(buffer.data(), ptr);
  }

  inline std::string toLower(std::string_view s) {
    std::string out(s);
    std::ranges::transform(out, out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
  }

  // Case- and accent-insensitive search key for translated text; toLower() only maps ASCII.
  // Unicode case folding, then combining accents (U+0300..U+036F) are dropped: "Épaisseur"
  // and "epaisseur" match. Turkish İ/ı become "i". Invalid UTF-8 falls back to toLower().
  std::string normalizeForSearch(std::string_view s);

  // Case-insensitive natural (alphanumeric) order: "image(2)" < "image(10)".
  // Returns <0, 0, or >0 like strcmp.
  inline int naturalCaseInsensitiveCompare(std::string_view a, std::string_view b) {
    std::size_t i = 0;
    std::size_t j = 0;
    while (i < a.size() && j < b.size()) {
      const auto ac = static_cast<unsigned char>(a[i]);
      const auto bc = static_cast<unsigned char>(b[j]);
      const bool aDigit = std::isdigit(ac) != 0;
      const bool bDigit = std::isdigit(bc) != 0;
      if (aDigit && bDigit) {
        std::size_t aZero = i;
        while (aZero < a.size() && a[aZero] == '0') {
          ++aZero;
        }
        std::size_t bZero = j;
        while (bZero < b.size() && b[bZero] == '0') {
          ++bZero;
        }
        std::size_t aEnd = aZero;
        while (aEnd < a.size() && std::isdigit(static_cast<unsigned char>(a[aEnd])) != 0) {
          ++aEnd;
        }
        std::size_t bEnd = bZero;
        while (bEnd < b.size() && std::isdigit(static_cast<unsigned char>(b[bEnd])) != 0) {
          ++bEnd;
        }
        const std::size_t aLen = aEnd - aZero;
        const std::size_t bLen = bEnd - bZero;
        if (aLen != bLen) {
          return aLen < bLen ? -1 : 1;
        }
        for (std::size_t k = 0; k < aLen; ++k) {
          if (a[aZero + k] != b[bZero + k]) {
            return static_cast<unsigned char>(a[aZero + k]) < static_cast<unsigned char>(b[bZero + k]) ? -1 : 1;
          }
        }
        const std::size_t aDigits = aEnd - i;
        const std::size_t bDigits = bEnd - j;
        if (aDigits != bDigits) {
          return aDigits < bDigits ? -1 : 1;
        }
        i = aEnd;
        j = bEnd;
        continue;
      }

      const auto alc = static_cast<unsigned char>(std::tolower(ac));
      const auto blc = static_cast<unsigned char>(std::tolower(bc));
      if (alc != blc) {
        return alc < blc ? -1 : 1;
      }
      ++i;
      ++j;
    }
    if (i == a.size() && j == b.size()) {
      return 0;
    }
    return i == a.size() ? -1 : 1;
  }

  inline bool naturalCaseInsensitiveLess(std::string_view a, std::string_view b) {
    return naturalCaseInsensitiveCompare(a, b) < 0;
  }

  inline std::string pathTail(std::string_view path) {
    const auto slash = path.find_last_of('/');
    if (slash == std::string_view::npos || slash + 1 >= path.size()) {
      return std::string(path);
    }
    return std::string(path.substr(slash + 1));
  }

  inline std::string urlEncode(std::string_view text) {
    constexpr char kHexDigits[] = "0123456789ABCDEF";

    std::string encoded;
    encoded.reserve(text.size() * 3);

    auto isUnreserved = [](unsigned char ch) {
      return std::isalnum(ch) != 0 || ch == '-' || ch == '_' || ch == '.' || ch == '~';
    };

    for (char rawCh : text) {
      const auto ch = static_cast<unsigned char>(rawCh);
      if (isUnreserved(ch)) {
        encoded.push_back(rawCh);
      } else {
        encoded.push_back('%');
        encoded.push_back(kHexDigits[static_cast<std::size_t>(ch >> 4U)]);
        encoded.push_back(kHexDigits[static_cast<std::size_t>(ch & 0x0FU)]);
      }
    }

    return encoded;
  }

  inline std::string urlDecode(std::string_view text) {
    auto hexValue = [](unsigned char ch) -> int {
      if (ch >= '0' && ch <= '9') {
        return ch - '0';
      }
      if (ch >= 'A' && ch <= 'F') {
        return ch - 'A' + 10;
      }
      if (ch >= 'a' && ch <= 'f') {
        return ch - 'a' + 10;
      }
      return -1;
    };

    std::string decoded;
    decoded.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
      const char ch = text[i];
      if (ch == '%' && i + 2 < text.size()) {
        const int hi = hexValue(static_cast<unsigned char>(text[i + 1]));
        const int lo = hexValue(static_cast<unsigned char>(text[i + 2]));
        if (hi >= 0 && lo >= 0) {
          decoded.push_back(static_cast<char>((hi << 4) | lo));
          i += 2;
          continue;
        }
      }
      if (ch == '+') {
        decoded.push_back(' ');
        continue;
      }
      decoded.push_back(ch);
    }
    return decoded;
  }

  inline void toLowerInPlace(std::string& s) {
    std::ranges::transform(s, s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  }

  inline bool equalsInsensitive(std::string_view lhs, std::string_view rhs) {
    return std::ranges::equal(lhs, rhs, [](unsigned char a, unsigned char b) {
      return std::tolower(a) == std::tolower(b);
    });
  }

  inline bool containsInsensitive(std::string_view haystack, std::string_view needle) {
    if (haystack.empty() || needle.empty()) {
      return false;
    }
    std::string lhs(haystack);
    std::string rhs(needle);
    toLowerInPlace(lhs);
    toLowerInPlace(rhs);
    return lhs.contains(rhs);
  }

  // Whitespace-bounded search, so "DP-1" does not match inside "eDP-1".
  inline bool containsWholeToken(std::string_view haystack, std::string_view needle) {
    if (haystack.empty() || needle.empty()) {
      return false;
    }
    for (std::size_t pos = haystack.find(needle); pos != std::string_view::npos; pos = haystack.find(needle, pos + 1)) {
      const bool startOk = pos == 0 || std::isspace(static_cast<unsigned char>(haystack[pos - 1])) != 0;
      const std::size_t end = pos + needle.size();
      const bool endOk = end == haystack.size() || std::isspace(static_cast<unsigned char>(haystack[end])) != 0;
      if (startOk && endOk) {
        return true;
      }
    }
    return false;
  }

  inline std::string trimLeadingBlankLines(std::string_view text) {
    if (text.empty()) {
      return {};
    }

    std::size_t start = 0;
    while (start < text.size()) {
      std::size_t lineEnd = text.find('\n', start);
      if (lineEnd == std::string_view::npos) {
        lineEnd = text.size();
      }
      const std::string_view line = text.substr(start, lineEnd - start);
      const bool blankLine =
          line.empty() || std::ranges::all_of(line, [](unsigned char ch) { return std::isspace(ch) != 0; });
      if (!blankLine) {
        break;
      }
      if (lineEnd >= text.size()) {
        start = text.size();
        break;
      }
      start = lineEnd + 1;
    }

    return std::string(text.substr(start));
  }

  inline std::string truncateByLines(std::string_view text, int maxLines, bool* didTruncate = nullptr) {
    if (didTruncate != nullptr) {
      *didTruncate = false;
    }
    if (maxLines <= 0 || text.empty()) {
      return std::string(text);
    }

    int seenLines = 1;
    std::size_t index = 0;
    while (index < text.size()) {
      if (text[index] == '\n') {
        ++seenLines;
        if (seenLines > maxLines) {
          if (didTruncate != nullptr) {
            *didTruncate = true;
          }
          return std::string(text.substr(0, index));
        }
      }
      ++index;
    }
    return std::string(text);
  }

  // UTF-8 encoding of one Unicode codepoint; empty above U+10FFFF.
  inline std::string utf32ToUtf8(std::uint32_t codepoint) {
    if (codepoint <= 0x7FU) {
      return std::string(1, static_cast<char>(codepoint));
    }
    if (codepoint <= 0x7FFU) {
      return {static_cast<char>(0xC0U | (codepoint >> 6U)), static_cast<char>(0x80U | (codepoint & 0x3FU))};
    }
    if (codepoint <= 0xFFFFU) {
      return {
          static_cast<char>(0xE0U | (codepoint >> 12U)), static_cast<char>(0x80U | ((codepoint >> 6U) & 0x3FU)),
          static_cast<char>(0x80U | (codepoint & 0x3FU))
      };
    }
    if (codepoint <= 0x10FFFFU) {
      return {
          static_cast<char>(0xF0U | (codepoint >> 18U)), static_cast<char>(0x80U | ((codepoint >> 12U) & 0x3FU)),
          static_cast<char>(0x80U | ((codepoint >> 6U) & 0x3FU)), static_cast<char>(0x80U | (codepoint & 0x3FU))
      };
    }
    return {};
  }

  // True when `text` is exactly one codepoint in a Unicode Private Use Area,
  // i.e. a Nerd Font / icon glyph rather than text. Such glyphs ignore cap/x
  // height, so callers center them by ink instead of the typographic cap band.
  inline bool isSinglePrivateUseGlyph(std::string_view text) {
    if (text.empty()) {
      return false;
    }
    const auto lead = static_cast<unsigned char>(text[0]);
    std::size_t len = 0;
    char32_t cp = 0;
    if (lead < 0x80) {
      len = 1;
      cp = lead;
    } else if ((lead & 0xE0) == 0xC0) {
      len = 2;
      cp = lead & 0x1FU;
    } else if ((lead & 0xF0) == 0xE0) {
      len = 3;
      cp = lead & 0x0FU;
    } else if ((lead & 0xF8) == 0xF0) {
      len = 4;
      cp = lead & 0x07U;
    } else {
      return false;
    }
    if (text.size() != len) {
      return false; // more than one codepoint, or a truncated sequence
    }
    for (std::size_t i = 1; i < len; ++i) {
      const auto byte = static_cast<unsigned char>(text[i]);
      if ((byte & 0xC0) != 0x80) {
        return false;
      }
      cp = (cp << 6) | (byte & 0x3FU);
    }
    return (cp >= 0xE000 && cp <= 0xF8FF) || (cp >= 0xF0000 && cp <= 0xFFFFD) || (cp >= 0x100000 && cp <= 0x10FFFD);
  }

  inline std::string truncateUtf8CodePoints(std::string_view text, std::size_t maxCodePoints) {
    std::size_t codePoints = 0;
    std::size_t bytePos = 0;
    while (bytePos < text.size() && codePoints < maxCodePoints) {
      auto lead = static_cast<unsigned char>(text[bytePos]);
      if (lead < 0x80) {
        bytePos += 1;
      } else if ((lead & 0xE0) == 0xC0) {
        bytePos += 2;
      } else if ((lead & 0xF0) == 0xE0) {
        bytePos += 3;
      } else {
        bytePos += 4;
      }
      ++codePoints;
    }
    if (bytePos >= text.size()) {
      return std::string(text);
    }
    return std::string(text.substr(0, bytePos));
  }

  inline std::string ltrimUtf8CodePoints(std::string_view text, std::size_t maxCodePoints) {
    std::size_t codePoints = 0;
    std::size_t bytePos = text.size();

    while (bytePos > 0 && codePoints < maxCodePoints) {
      --bytePos;
      // Skip continuation bytes (10xxxxxx) until we hit a lead byte.
      while (bytePos > 0 && (static_cast<unsigned char>(text[bytePos]) & 0xC0) == 0x80) {
        --bytePos;
      }
      ++codePoints;
    }

    return std::string(text.substr(bytePos));
  }

  inline std::string truncateUtf8(std::string_view text, std::size_t maxBytes) {
    if (text.size() <= maxBytes) {
      return std::string(text);
    }

    std::size_t end = maxBytes;
    while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xC0U) == 0x80U) {
      --end;
    }
    return std::string(text.substr(0, end));
  }

  // Strip only the Freedesktop notification markup tags that this renderer does
  // not support. Unknown or malformed angle-bracket text remains visible.
  inline std::string sanitizeMarkup(std::string_view s) {
    const auto tagEquals = [](std::string_view tag, std::string_view expected) {
      if (tag.size() != expected.size()) {
        return false;
      }
      for (std::size_t index = 0; index < tag.size(); ++index) {
        if (std::tolower(static_cast<unsigned char>(tag[index]))
            != std::tolower(static_cast<unsigned char>(expected[index]))) {
          return false;
        }
      }
      return true;
    };
    const auto tagStartsWith = [&tagEquals](std::string_view tag, std::string_view expected) {
      return tag.size() >= expected.size() && tagEquals(tag.substr(0, expected.size()), expected);
    };
    const auto isMarkupTag = [&tagEquals, &tagStartsWith](std::string_view tag) {
      tag = trimRightView(trimLeftView(tag));
      return tagEquals(tag, "b")
          || tagEquals(tag, "/b")
          || tagEquals(tag, "i")
          || tagEquals(tag, "/i")
          || tagEquals(tag, "u")
          || tagEquals(tag, "/u")
          || tagEquals(tag, "br")
          || tagEquals(tag, "br/")
          || tagEquals(tag, "br /")
          || tagEquals(tag, "/br")
          || tagStartsWith(tag, "a href=")
          || tagEquals(tag, "/a")
          || tagStartsWith(tag, "img src=");
    };

    std::string out;
    out.reserve(s.size());

    size_t i = 0;
    while (i < s.size()) {
      if (s[i] == '<') {
        const size_t close = s.find('>', i + 1);
        if (close != std::string_view::npos) {
          const std::string_view tag = s.substr(i + 1, close - i - 1);
          if (isMarkupTag(tag)) {
            const std::string_view trimmedTag = trimRightView(trimLeftView(tag));
            if (tagEquals(trimmedTag, "br") || tagEquals(trimmedTag, "br/") || tagEquals(trimmedTag, "br /")) {
              out += '\n';
            }
            i = close + 1;
            continue;
          }
        }
      }

      if (s[i] == '&') {
        const std::string_view rest = s.substr(i);
        if (rest.starts_with("&lt;")) {
          out += '<';
          i += 4;
        } else if (rest.starts_with("&gt;")) {
          out += '>';
          i += 4;
        } else if (rest.starts_with("&amp;")) {
          out += '&';
          i += 5;
        } else if (rest.starts_with("&quot;")) {
          out += '"';
          i += 6;
        } else if (rest.starts_with("&apos;")) {
          out += '\'';
          i += 6;
        } else {
          out += s[i];
          ++i;
        }
      } else {
        out += s[i];
        ++i;
      }
    }

    return out;
  }

  inline std::vector<std::string> splitWhitespace(std::string_view text) {
    std::vector<std::string> result;
    std::size_t i = 0;
    while (i < text.size()) {
      while (i < text.size() && std::isspace(static_cast<unsigned char>(text[i])) != 0) {
        ++i;
      }
      if (i >= text.size()) {
        break;
      }
      std::size_t start = i;
      while (i < text.size() && std::isspace(static_cast<unsigned char>(text[i])) == 0) {
        ++i;
      }
      result.emplace_back(text.substr(start, i - start));
    }
    return result;
  }

  inline std::vector<std::string_view> split(std::string_view text, char delimiter) {
    std::vector<std::string_view> result;
    std::size_t start = 0;
    while (start <= text.size()) {
      std::size_t pos = text.find(delimiter, start);
      if (pos == std::string_view::npos) {
        result.push_back(text.substr(start));
        break;
      }
      result.push_back(text.substr(start, pos - start));
      start = pos + 1;
    }
    return result;
  }

  inline std::string join(const std::vector<std::string>& parts, std::string_view separator) {
    std::string result;
    for (std::size_t i = 0; i < parts.size(); ++i) {
      if (i > 0) {
        result.append(separator);
      }
      result.append(parts[i]);
    }
    return result;
  }

  inline std::string replaceAll(std::string_view input, std::string_view from, std::string_view to) {
    if (from.empty()) {
      return std::string(input);
    }
    std::string result;
    result.reserve(input.size());
    std::size_t pos = 0;
    while (pos < input.size()) {
      std::size_t found = input.find(from, pos);
      if (found == std::string_view::npos) {
        result.append(input.substr(pos));
        break;
      }
      result.append(input.substr(pos, found - pos));
      result.append(to);
      pos = found + from.size();
    }
    return result;
  }

  inline bool isBlank(std::string_view text) {
    return text.empty() || std::ranges::all_of(text, [](unsigned char ch) { return std::isspace(ch) != 0; });
  }

  inline std::string shellQuote(std::string_view text) {
    std::string result = "'";
    for (char ch : text) {
      if (ch == '\'') {
        result += "'\\''";
      } else {
        result += ch;
      }
    }
    result += '\'';
    return result;
  }

  // Splits a POSIX-shell-like argument string: whitespace separates words; '...' is literal;
  // "..." honours \" \\ \$ \` escapes; a backslash outside quotes escapes the next character.
  // Adjacent quoted and unquoted parts join into one word, and '' yields an empty word.
  // Fails on an unterminated quote.
  inline std::expected<std::vector<std::string>, std::string> splitShellWords(std::string_view text) {
    std::vector<std::string> words;
    std::string current;
    bool inWord = false;
    std::size_t i = 0;
    while (i < text.size()) {
      const char ch = text[i];
      if (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r') {
        if (inWord) {
          words.push_back(std::move(current));
          current.clear();
          inWord = false;
        }
        ++i;
        continue;
      }
      inWord = true;
      if (ch == '\'') {
        const std::size_t close = text.find('\'', i + 1);
        if (close == std::string_view::npos) {
          return std::unexpected("unterminated quote");
        }
        current.append(text.substr(i + 1, close - i - 1));
        i = close + 1;
      } else if (ch == '"') {
        ++i;
        bool closed = false;
        while (i < text.size()) {
          const char inner = text[i];
          if (inner == '"') {
            closed = true;
            ++i;
            break;
          }
          if (inner == '\\' && i + 1 < text.size()) {
            const char next = text[i + 1];
            if (next == '"' || next == '\\' || next == '$' || next == '`') {
              current += next;
              i += 2;
              continue;
            }
          }
          current += inner;
          ++i;
        }
        if (!closed) {
          return std::unexpected("unterminated quote");
        }
      } else if (ch == '\\') {
        if (i + 1 < text.size()) {
          current += text[i + 1];
          i += 2;
        } else {
          current += '\\';
          ++i;
        }
      } else {
        current += ch;
        ++i;
      }
    }
    if (inWord) {
      words.push_back(std::move(current));
    }
    return words;
  }

  // Lenient argv split for desktop-entry Exec lines and terminal commands: spaces separate words,
  // '...' is literal, "..." honours \" \` \$ \\ escapes (Desktop Entry spec) unless
  // doubleQuoteEscapes is false, which keeps every backslash. Unlike splitShellWords it never
  // fails: an unterminated quote runs to the end, and empty words are dropped.
  inline std::vector<std::string> splitExecWords(std::string_view cmd, bool doubleQuoteEscapes = true) {
    std::vector<std::string> args;
    std::string current;
    bool inSingle = false;
    bool inDouble = false;

    for (std::size_t i = 0; i < cmd.size(); ++i) {
      const char c = cmd[i];
      if (doubleQuoteEscapes && c == '\\' && inDouble && i + 1 < cmd.size()) {
        const char next = cmd[i + 1];
        if (next == '"' || next == '`' || next == '$' || next == '\\') {
          current += next;
          ++i;
          continue;
        }
      }
      if (c == '\'' && !inDouble) {
        inSingle = !inSingle;
        continue;
      }
      if (c == '"' && !inSingle) {
        inDouble = !inDouble;
        continue;
      }
      if (c == ' ' && !inSingle && !inDouble) {
        if (!current.empty()) {
          args.push_back(std::move(current));
          current.clear();
        }
        continue;
      }
      current += c;
    }
    if (!current.empty()) {
      args.push_back(std::move(current));
    }
    return args;
  }

  inline std::string quoteDouble(std::string_view text) {
    std::string result = "\"";
    for (char ch : text) {
      if (ch == '\\' || ch == '"') {
        result += '\\';
      }
      result += ch;
    }
    result += '"';
    return result;
  }

  inline std::string unquote(std::string_view text) {
    if (text.size() < 2) {
      return std::string(text);
    }
    char front = text.front();
    char back = text.back();
    if ((front == '"' && back == '"') || (front == '\'' && back == '\'')) {
      text = text.substr(1, text.size() - 2);
      std::string result;
      result.reserve(text.size());
      for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\\' && i + 1 < text.size()) {
          ++i;
        }
        result += text[i];
      }
      return result;
    }
    return std::string(text);
  }

  inline std::string snakeToKebab(std::string_view s) {
    std::string result;
    result.reserve(s.size());
    for (char c : s) {
      result += (c == '_') ? '-' : c;
    }
    return result;
  }

  inline std::string generateUuid() {
    std::uint8_t bytes[16]{};
    FILE* urandom = std::fopen("/dev/urandom", "rb");
    if (urandom == nullptr) {
      return {};
    }
    const std::size_t read = std::fread(bytes, 1, sizeof(bytes), urandom);
    std::fclose(urandom);
    if (read != sizeof(bytes)) {
      return {};
    }
    bytes[6] = (bytes[6] & 0x0FU) | 0x40U;
    bytes[8] = (bytes[8] & 0x3FU) | 0x80U;
    return std::format(
        "{:02x}{:02x}{:02x}{:02x}-{:02x}{:02x}-{:02x}{:02x}-{:02x}{:02x}-"
        "{:02x}{:02x}{:02x}{:02x}{:02x}{:02x}",
        bytes[0], bytes[1], bytes[2], bytes[3], bytes[4], bytes[5], bytes[6], bytes[7], bytes[8], bytes[9], bytes[10],
        bytes[11], bytes[12], bytes[13], bytes[14], bytes[15]
    );
  }
} // namespace StringUtils
