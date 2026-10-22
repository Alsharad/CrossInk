#pragma once

#include <cstddef>
#include <string>
#include <string_view>

// Per-server custom request headers, kept as the text the user typed: one
// "Name: Value" per line. Blank lines and lines starting with '#' are skipped,
// and only the first colon separates name from value, so values may contain
// colons. The motivating case is Cloudflare Access service tokens
// (CF-Access-Client-Id / CF-Access-Client-Secret) in front of an OPDS server.
// Parsing walks the borrowed text in place; only the header being sent is
// copied, so a request costs two short-lived strings per header.
namespace CustomHttpHeaders {
constexpr size_t MAX_HEADERS = 8;
constexpr size_t MAX_TEXT_LENGTH = 1024;

inline std::string_view trim(std::string_view text) {
  while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\r')) text.remove_prefix(1);
  while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r')) text.remove_suffix(1);
  return text;
}

enum class LineKind { SKIP, HEADER, MISSING_NAME, EMPTY_VALUE };

// Splits one line. A name must be non-empty and free of whitespace, as in the
// KOReader OPDS Plus fork, so a pasted sentence is rejected instead of sent.
inline LineKind parseLine(const std::string_view rawLine, std::string_view& name, std::string_view& value) {
  const std::string_view line = trim(rawLine);
  if (line.empty() || line.front() == '#') return LineKind::SKIP;
  const size_t colon = line.find(':');
  if (colon == std::string_view::npos) return LineKind::MISSING_NAME;
  name = trim(line.substr(0, colon));
  value = trim(line.substr(colon + 1));
  if (name.empty() || name.find_first_of(" \t") != std::string_view::npos) return LineKind::MISSING_NAME;
  if (value.empty()) return LineKind::EMPTY_VALUE;
  // The SDK's wolfSSL client writes headers into the request verbatim, so a
  // stray control character (a lone '\r' mid-line) could split the request.
  for (const char c : line) {
    if (static_cast<unsigned char>(c) < 0x20 && c != '\t') return LineKind::MISSING_NAME;
  }
  return LineKind::HEADER;
}

// Calls fn(name, value) with null-terminated strings for each valid header.
// Invalid lines are skipped here; validate() rejects them before they are saved.
template <typename Fn>
void forEach(std::string_view text, Fn&& fn) {
  size_t sent = 0;
  while (!text.empty() && sent < MAX_HEADERS) {
    const size_t end = text.find('\n');
    const std::string_view line = text.substr(0, end);
    text = end == std::string_view::npos ? std::string_view() : text.substr(end + 1);
    std::string_view name;
    std::string_view value;
    if (parseLine(line, name, value) != LineKind::HEADER) continue;
    fn(std::string(name).c_str(), std::string(value).c_str());
    ++sent;
  }
}

inline size_t count(const std::string_view text) {
  size_t headers = 0;
  forEach(text, [&headers](const char*, const char*) { ++headers; });
  return headers;
}

// Checks text before it is stored. On failure, error holds a message for the
// user naming the first bad line, worded like the KOReader fork's.
inline bool validate(std::string_view text, std::string& error) {
  if (text.size() > MAX_TEXT_LENGTH) {
    error = "Custom headers are longer than " + std::to_string(MAX_TEXT_LENGTH) + " characters";
    return false;
  }
  size_t lineNo = 0;
  size_t headers = 0;
  while (!text.empty()) {
    const size_t end = text.find('\n');
    const std::string_view line = text.substr(0, end);
    text = end == std::string_view::npos ? std::string_view() : text.substr(end + 1);
    ++lineNo;
    std::string_view name;
    std::string_view value;
    switch (parseLine(line, name, value)) {
      case LineKind::SKIP:
        break;
      case LineKind::MISSING_NAME:
        error = "Line " + std::to_string(lineNo) + " is not 'Name: Value': " + std::string(trim(line));
        return false;
      case LineKind::EMPTY_VALUE:
        error = "Line " + std::to_string(lineNo) + " has an empty value: " + std::string(name);
        return false;
      case LineKind::HEADER:
        if (++headers > MAX_HEADERS) {
          error = "At most " + std::to_string(MAX_HEADERS) + " custom headers are allowed";
          return false;
        }
        break;
    }
  }
  return true;
}
}  // namespace CustomHttpHeaders
