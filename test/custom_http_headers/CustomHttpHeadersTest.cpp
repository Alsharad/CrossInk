#include <gtest/gtest.h>

#include <string>
#include <utility>
#include <vector>

#include "CustomHttpHeaders.h"

namespace {
std::vector<std::pair<std::string, std::string>> collect(const std::string& text) {
  std::vector<std::pair<std::string, std::string>> headers;
  CustomHttpHeaders::forEach(text,
                             [&headers](const char* name, const char* value) { headers.emplace_back(name, value); });
  return headers;
}
}  // namespace

TEST(CustomHttpHeaders, ParsesCloudflareAccessServiceToken) {
  const auto headers = collect("CF-Access-Client-Id: abc.access\nCF-Access-Client-Secret: s3cr3t");

  ASSERT_EQ(headers.size(), 2u);
  EXPECT_EQ(headers[0], std::make_pair(std::string("CF-Access-Client-Id"), std::string("abc.access")));
  EXPECT_EQ(headers[1], std::make_pair(std::string("CF-Access-Client-Secret"), std::string("s3cr3t")));
}

TEST(CustomHttpHeaders, SkipsBlankAndCommentLinesAndTrimsWhitespace) {
  const auto headers = collect("\n# service token\n   X-Token :   value  \n\n");

  ASSERT_EQ(headers.size(), 1u);
  EXPECT_EQ(headers[0], std::make_pair(std::string("X-Token"), std::string("value")));
}

TEST(CustomHttpHeaders, SplitsOnFirstColonOnly) {
  const auto headers = collect("X-Origin: https://example.test:8443/path");

  ASSERT_EQ(headers.size(), 1u);
  EXPECT_EQ(headers[0].second, "https://example.test:8443/path");
}

TEST(CustomHttpHeaders, AcceptsWindowsLineEndings) {
  std::string error;
  EXPECT_TRUE(CustomHttpHeaders::validate("A: 1\r\nB: 2\r\n", error)) << error;
  EXPECT_EQ(CustomHttpHeaders::count("A: 1\r\nB: 2\r\n"), 2u);
}

TEST(CustomHttpHeaders, EmptyTextHasNoHeaders) {
  std::string error;
  EXPECT_TRUE(CustomHttpHeaders::validate("", error));
  EXPECT_EQ(CustomHttpHeaders::count(""), 0u);
  EXPECT_EQ(CustomHttpHeaders::count("# only a comment"), 0u);
}

TEST(CustomHttpHeaders, RejectsLineWithoutColonNamingTheLine) {
  std::string error;
  EXPECT_FALSE(CustomHttpHeaders::validate("A: 1\nnot a header", error));
  EXPECT_EQ(error, "Line 2 is not 'Name: Value': not a header");
}

TEST(CustomHttpHeaders, RejectsNameWithWhitespace) {
  std::string error;
  EXPECT_FALSE(CustomHttpHeaders::validate("Bad Name: value", error));
  EXPECT_EQ(error, "Line 1 is not 'Name: Value': Bad Name: value");
}

TEST(CustomHttpHeaders, RejectsEmptyValueAsTruncatedPaste) {
  std::string error;
  EXPECT_FALSE(CustomHttpHeaders::validate("CF-Access-Client-Secret:   ", error));
  EXPECT_EQ(error, "Line 1 has an empty value: CF-Access-Client-Secret");
}

TEST(CustomHttpHeaders, RejectsControlCharactersThatCouldSplitTheRequest) {
  std::string error;
  EXPECT_FALSE(CustomHttpHeaders::validate("X-Token: a\rInjected: b", error));
  EXPECT_TRUE(collect("X-Token: a\rInjected: b").empty());
}

TEST(CustomHttpHeaders, LimitsHeaderCountAndTextLength) {
  std::string nine;
  for (int i = 0; i < 9; ++i) nine += "H" + std::to_string(i) + ": v\n";
  std::string error;
  EXPECT_FALSE(CustomHttpHeaders::validate(nine, error));
  EXPECT_EQ(collect(nine).size(), CustomHttpHeaders::MAX_HEADERS);

  EXPECT_FALSE(CustomHttpHeaders::validate("X: " + std::string(CustomHttpHeaders::MAX_TEXT_LENGTH, 'a'), error));
}
