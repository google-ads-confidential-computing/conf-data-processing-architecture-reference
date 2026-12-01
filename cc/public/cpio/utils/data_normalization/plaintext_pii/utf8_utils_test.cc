/*
 * Copyright 2026 Google LLC
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "public/cpio/utils/data_normalization/plaintext_pii/utf8_utils.h"

#include <gtest/gtest.h>

namespace google::scp::cpio::test {
namespace {

TEST(Utf8UtilsTest, IsAllAscii) {
  EXPECT_TRUE(IsAllAscii(""));
  EXPECT_TRUE(IsAllAscii("Hello World 123!"));
  EXPECT_FALSE(IsAllAscii("Élodie"));
  EXPECT_FALSE(IsAllAscii("\x80"));
}

TEST(Utf8UtilsTest, IsValidUtf8) {
  EXPECT_TRUE(IsValidUtf8(""));
  EXPECT_TRUE(IsValidUtf8("John Doe"));
  EXPECT_TRUE(IsValidUtf8("ΓΙΩΡΓΟΣ 田中"));
  EXPECT_FALSE(IsValidUtf8("\xFF\xFE"));
  EXPECT_FALSE(IsValidUtf8("\xC3"));
  EXPECT_FALSE(IsValidUtf8("John \x80 Doe"));
  // Overlong encoding (U+002F encoded as 2 bytes).
  EXPECT_FALSE(IsValidUtf8("\xC0\xAF"));
  // UTF-16 surrogate code point (U+D800).
  EXPECT_FALSE(IsValidUtf8("\xED\xA0\x80"));
  // Out-of-range code point (> U+10FFFF).
  EXPECT_FALSE(IsValidUtf8("\xF4\x90\x80\x80"));
}

TEST(Utf8UtilsTest, TrimUnicodeWhitespace) {
  EXPECT_EQ(TrimUnicodeWhitespace(""), "");
  EXPECT_EQ(TrimUnicodeWhitespace("  \t\r\nJohn\n "), "John");
  EXPECT_EQ(
      TrimUnicodeWhitespace("\uFEFF\u3000\u00A0\u1680Élodie\u2028\u2029\uFEFF"),
      "Élodie");
  EXPECT_EQ(TrimUnicodeWhitespace("\uFEFF\u00A0\u3000\u1680\u2028"), "");
  EXPECT_EQ(TrimUnicodeWhitespace("Jean\u00A0Luc"), "Jean\u00A0Luc");
}

TEST(Utf8UtilsTest, Utf8ToLower) {
  EXPECT_EQ(Utf8ToLower(""), "");
  EXPECT_EQ(Utf8ToLower("John DOE"), "john doe");
  EXPECT_EQ(Utf8ToLower("ΓΙΩΡΓΟΣ"), "γιωργος");
  EXPECT_EQ(Utf8ToLower("ΣΠΥΡΟΣ"), "σπυρος");
  EXPECT_EQ(Utf8ToLower("ИВАНОВ"), "иванов");
  EXPECT_EQ(Utf8ToLower("MÜLLER"), "müller");
  EXPECT_EQ(Utf8ToLower("GROẞ"), "groß");
  EXPECT_EQ(Utf8ToLower("İBRAHİM"), "i\u0307brahi\u0307m");
  EXPECT_EQ(Utf8ToLower("柳井"), "柳井");
}

}  // namespace
}  // namespace google::scp::cpio::test
