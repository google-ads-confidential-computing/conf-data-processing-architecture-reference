/*
 * Copyright 2025 Google LLC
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

#include "public/cpio/utils/data_normalization/plaintext_pii/pii_normalizer.h"

#include <optional>
#include <string>

#include "absl/strings/ascii.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "core/test/utils/scp_test_base.h"
#include "public/core/test/interface/execution_result_matchers.h"
#include "public/cpio/utils/data_normalization/plaintext_pii/error_codes.h"

namespace google::scp::cpio::test {
namespace {

using google::scp::core::FailureExecutionResult;
using google::scp::core::SuccessExecutionResult;
using google::scp::core::errors::
    SC_CPIO_PLAINTEXT_PII_NORMALIZER_INVALID_PHONE_NUMBER_COUNTRY_CODE_FAILURE;
using google::scp::core::errors::
    SC_CPIO_PLAINTEXT_PII_NORMALIZER_INVALID_ZIP_CODE_FAILURE;
using google::scp::core::errors::
    SC_CPIO_PLAINTEXT_PII_NORMALIZER_MALFORMED_EMAIL_FAILURE;
using google::scp::core::test::ResultIs;
using google::scp::core::test::ScpTestBase;

class PiiNormalizerTest : public ScpTestBase {};

// Pointers reference compile-time string literals in test tables.
struct NormalizeStreetAddressTestCase {
  const char* input;
  const char* expected;
};

TEST_F(PiiNormalizerTest, NormalizeEmailSuccess) {
  auto result = NormalizeEmail("TEST@gmail.com");
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "test@gmail.com");
}

TEST_F(PiiNormalizerTest, NormalizeEmailWithGoogleMailDomain) {
  auto result = NormalizeEmail("TEST@googlemail.com");
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "test@gmail.com");
}

TEST_F(PiiNormalizerTest,
       NormalizeEmailWithGoogleMailDomainReplacementDisabled) {
  auto result = NormalizeEmail("TEST@googlemail.com",
                               {.should_replace_googlemail_with_gmail = false});
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "test@googlemail.com");

  result = NormalizeEmail("user.name+user@GOOGLEMAIL.com",
                          {.should_replace_googlemail_with_gmail = false});
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "username+user@googlemail.com");

  result = NormalizeEmail("user.name+user@GOOGLEMAIL.com",
                          {.should_strip_parts_after_plus_sign = true,
                           .should_replace_googlemail_with_gmail = false});
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "username@googlemail.com");
}

TEST_F(PiiNormalizerTest, NormalizeEmailMalformed) {
  auto result = NormalizeEmail("TESTgmail.com");
  EXPECT_THAT(result,
              ResultIs(FailureExecutionResult(
                  SC_CPIO_PLAINTEXT_PII_NORMALIZER_MALFORMED_EMAIL_FAILURE)));
}

TEST_F(PiiNormalizerTest, NormalizeEmailStripPeriods) {
  auto result = NormalizeEmail("test.user@GMAIL.com");
  EXPECT_THAT(
      result,
      ResultIs(SuccessExecutionResult()));  // test.user@GMAIL.com, false, false
  EXPECT_EQ(result.value(), "testuser@gmail.com");
}

TEST_F(PiiNormalizerTest, NormalizeEmailStripPlusSign) {
  auto result = NormalizeEmail("test+user@gmail.com",
                               {.should_strip_parts_after_plus_sign = true});
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "test@gmail.com");

  result = NormalizeEmail("user.name+user@gmail.com",
                          {.should_strip_parts_after_plus_sign = true});
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "username@gmail.com");
}

TEST_F(PiiNormalizerTest, NormalizeEmailStripPeriodsInFacebookmail) {
  auto result = NormalizeEmail("test.user@facebookmail.com",
                               {.should_strip_periods_in_facebookmail = true});
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "testuser@facebookmail.com");
}

TEST_F(PiiNormalizerTest, NormalizeEmailStripSurroundingWhitespaces) {
  auto result = NormalizeEmail(" \tTEST@gmail.com\r\n ");
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "test@gmail.com");

  result = NormalizeEmail("  user.name+user@GOOGLEMAIL.com\n",
                          {.should_strip_parts_after_plus_sign = true});
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "username@gmail.com");

  result = NormalizeEmail("   ");
  EXPECT_THAT(result,
              ResultIs(FailureExecutionResult(
                  SC_CPIO_PLAINTEXT_PII_NORMALIZER_MALFORMED_EMAIL_FAILURE)));
}

TEST_F(PiiNormalizerTest, NormalizePhoneNumberSuccessWithPlusSign) {
  auto result = NormalizePhoneNumber(" +16502530000 ", std::nullopt);
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "+16502530000");
}

TEST_F(PiiNormalizerTest, NormalizePhoneNumberSuccessWithCountryCode) {
  auto result = NormalizePhoneNumber("6502+530000", "us");
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "+16502530000");
}

TEST_F(PiiNormalizerTest,
       NormalizePhoneNumberSuccessWithoutCountryCodeAndPlusSign) {
  auto result = NormalizePhoneNumber("6502+530000", std::nullopt);
  EXPECT_EQ(result.value(), "+6502530000");
}

TEST_F(PiiNormalizerTest, NormalizePhoneNumberFailureInvalidCountryCode) {
  auto result = NormalizePhoneNumber("6502530000", "invalid");
  EXPECT_THAT(
      result.result(),
      ResultIs(FailureExecutionResult(
          SC_CPIO_PLAINTEXT_PII_NORMALIZER_INVALID_PHONE_NUMBER_COUNTRY_CODE_FAILURE)));  // NOLINT(whitespace/line_length)
}

TEST_F(PiiNormalizerTest, NormalizeNameSuccess) {
  auto result =
      NormalizeName("Mr. Test User", /*should_strip_common_prefixes=*/true);
  EXPECT_EQ(result.value(), "test user");

  result = NormalizeName("Dr. doctoR",
                         /*should_strip_common_prefixes=*/true);
  EXPECT_EQ(result.value(), "doctor");

  result = NormalizeName("Mrs. tEst",
                         /*should_strip_common_prefixes=*/true);
  EXPECT_EQ(result.value(), "test");
}

TEST_F(PiiNormalizerTest, NormalizeNameLettersOnlySuccess) {
  auto result =
      NormalizeName("John 123 Doe!", /*should_strip_common_prefixes=*/false,
                    /*remove_numbers_and_special_chars=*/true);
  EXPECT_EQ(result.value(), "johndoe");

  result = NormalizeName("Mr. John 123 Doe!",
                         /*should_strip_common_prefixes=*/true,
                         /*remove_numbers_and_special_chars=*/true);
  EXPECT_EQ(result.value(), "johndoe");

  // Hyphen '-' is preserved for hyphenated names.
  result = NormalizeName("Mr. Jean-Pierre 123!",
                         /*should_strip_common_prefixes=*/true,
                         /*remove_numbers_and_special_chars=*/true);
  EXPECT_EQ(result.value(), "jean-pierre");
}

TEST_F(PiiNormalizerTest, NormalizeNameStripPrefixDisabled) {
  auto result =
      NormalizeName("Mr. Test User", /*should_strip_common_prefixes=*/false);
  EXPECT_EQ(result.value(), "mr. test user");
}

TEST_F(PiiNormalizerTest, NormalizeNameUnicodeEnabledByDefault) {
  // Default options and positional overload apply Unicode lowercasing.
  auto result =
      NormalizeName("Mr. MÜLLER", /*should_strip_common_prefixes=*/true);
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "müller");

  result = NormalizeName("Élodie");
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "élodie");

  result = NormalizeName("ΓΙΩΡΓΟΣ");
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "γιωργος");
}

TEST_F(PiiNormalizerTest, NormalizeNameUnicodeDisabled) {
  auto result =
      NormalizeName("Mr. MÜLLER", {.should_strip_common_prefixes = true,
                                   .enable_unicode_lower_casing = false});
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "mÜller");

  result = NormalizeName("Élodie", {.enable_unicode_lower_casing = false});
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "Élodie");

  result = NormalizeName("ΓΙΩΡΓΟΣ", {.enable_unicode_lower_casing = false});
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "ΓΙΩΡΓΟΣ");

  // Hyphen '-' is preserved on the legacy path too.
  result = NormalizeName("Mr. Jean-Pierre 123!",
                         {.should_strip_common_prefixes = true,
                          .remove_numbers_and_special_chars = true,
                          .enable_unicode_lower_casing = false});
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "jean-pierre");
}

TEST_F(PiiNormalizerTest, NormalizeNameUnicodeAsciiFastPath) {
  auto result =
      NormalizeName("  Mr. John DOE  ", {.should_strip_common_prefixes = true,
                                         .enable_unicode_lower_casing = true});
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "john doe");

  result = NormalizeName("  John DOE  ", {.enable_unicode_lower_casing = true});
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "john doe");

  result = NormalizeName("  Mr. John-DOE 123!  ",
                         {.should_strip_common_prefixes = true,
                          .remove_numbers_and_special_chars = true,
                          .enable_unicode_lower_casing = true});
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "john-doe");

  result = NormalizeName("  John DOE 123!  ",
                         {.remove_numbers_and_special_chars = true,
                          .enable_unicode_lower_casing = true});
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "johndoe");
}

TEST_F(PiiNormalizerTest, NormalizeNameUnicodeLowercasingGreekFinalSigma) {
  // ICU CaseMap::utf8ToLower applies Unicode Final_Sigma context rules.
  EXPECT_EQ(
      NormalizeName("ΓΙΩΡΓΟΣ", {.enable_unicode_lower_casing = true}).value(),
      "γιωργος");
  EXPECT_EQ(
      NormalizeName("ΜΆΡΙΟΣ", {.enable_unicode_lower_casing = true}).value(),
      "μάριος");
  EXPECT_EQ(
      NormalizeName("Γιώργος", {.enable_unicode_lower_casing = true}).value(),
      "γιώργος");
  EXPECT_EQ(
      NormalizeName("ΣΠΥΡΟΣ", {.enable_unicode_lower_casing = true}).value(),
      "σπυρος");
  EXPECT_EQ(NormalizeName("ΠΑΠΑΔΟΠΟΥΛΟΣ", {.enable_unicode_lower_casing = true})
                .value(),
            "παπαδοπουλος");
  EXPECT_EQ(NormalizeName("ΜΥΛΩΝΑΣ-ΠΑΠΑΔΟΠΟΥΛΟΣ",
                          {.enable_unicode_lower_casing = true})
                .value(),
            "μυλωνας-παπαδοπουλος");
  EXPECT_EQ(NormalizeName("ΓΙΩΡΓΟΣ ΠΑΠΑΔΟΠΟΥΛΟΣ",
                          {.enable_unicode_lower_casing = true})
                .value(),
            "γιωργος παπαδοπουλος");
  EXPECT_EQ(NormalizeName("Σ", {.enable_unicode_lower_casing = true}).value(),
            "σ");
  EXPECT_EQ(NormalizeName("ΑΣΣ", {.enable_unicode_lower_casing = true}).value(),
            "ασς");
  EXPECT_EQ(NormalizeName("Ο'Σ", {.enable_unicode_lower_casing = true}).value(),
            "ο'ς");
  // Final sigma is evaluated before '.' and digits are stripped when
  // remove_numbers_and_special_chars is enabled.
  EXPECT_EQ(
      NormalizeName("ΓΙΩΡΓΟΣ.", {.enable_unicode_lower_casing = true}).value(),
      "γιωργος.");
  EXPECT_EQ(NormalizeName("ΓΙΩΡΓΟΣ.", {.remove_numbers_and_special_chars = true,
                                       .enable_unicode_lower_casing = true})
                .value(),
            "γιωργος");
  EXPECT_EQ(
      NormalizeName("123Σ", {.enable_unicode_lower_casing = true}).value(),
      "123σ");
  EXPECT_EQ(NormalizeName("123Σ", {.remove_numbers_and_special_chars = true,
                                   .enable_unicode_lower_casing = true})
                .value(),
            "σ");
}

TEST_F(PiiNormalizerTest, NormalizeNameUnicodeLowercasingInternationalScripts) {
  // Cyrillic.
  EXPECT_EQ(
      NormalizeName("ИВАНОВ", {.enable_unicode_lower_casing = true}).value(),
      "иванов");
  EXPECT_EQ(
      NormalizeName("Ольга", {.enable_unicode_lower_casing = true}).value(),
      "ольга");

  // Latin diacritics, Vietnamese, and German sharp S (preserved as ß, not
  // case-folded to ss in Phase 1).
  EXPECT_EQ(
      NormalizeName("Émilie", {.enable_unicode_lower_casing = true}).value(),
      "émilie");
  EXPECT_EQ(
      NormalizeName("Élodie", {.enable_unicode_lower_casing = true}).value(),
      "élodie");
  EXPECT_EQ(
      NormalizeName("MÜLLER", {.enable_unicode_lower_casing = true}).value(),
      "müller");
  EXPECT_EQ(
      NormalizeName("ÉRIC", {.enable_unicode_lower_casing = true}).value(),
      "éric");
  EXPECT_EQ(
      NormalizeName("ŁUKASZ", {.enable_unicode_lower_casing = true}).value(),
      "łukasz");
  EXPECT_EQ(
      NormalizeName("JOSÉ", {.enable_unicode_lower_casing = true}).value(),
      "josé");
  EXPECT_EQ(NormalizeName("Đạt", {.enable_unicode_lower_casing = true}).value(),
            "đạt");
  EXPECT_EQ(
      NormalizeName("GROẞ", {.enable_unicode_lower_casing = true}).value(),
      "groß");
  EXPECT_EQ(
      NormalizeName("Groß", {.enable_unicode_lower_casing = true}).value(),
      "groß");

  // Turkish dotted capital I (U+0130) follows ICU default root-locale
  // lowercasing (i + U+0307) in Phase 1.
  EXPECT_EQ(
      NormalizeName("İBRAHİM", {.enable_unicode_lower_casing = true}).value(),
      "i\u0307brahi\u0307m");
  EXPECT_EQ(
      NormalizeName("Rİchard", {.enable_unicode_lower_casing = true}).value(),
      "ri\u0307chard");

  // CJK unchanged, internal space preserved.
  EXPECT_EQ(
      NormalizeName("柳井", {.enable_unicode_lower_casing = true}).value(),
      "柳井");
  EXPECT_EQ(
      NormalizeName("　田中 太郎　", {.enable_unicode_lower_casing = true})
          .value(),
      "田中 太郎");

  // Decomposed combining marks are lowercased without NFKC composition in
  // Phase 1.
  EXPECT_EQ(NormalizeName("E\u0301lodie", {.enable_unicode_lower_casing = true})
                .value(),
            "e\u0301lodie");
}

TEST_F(PiiNormalizerTest, NormalizeNameUnicodeOuterWhitespaceAndBomTrimming) {
  // Leading and trailing Unicode White_Space characters (ideographic space,
  // NBSP, Ogham space, line/paragraph separators) and BOM (U+FEFF) are trimmed.
  EXPECT_EQ(
      NormalizeName("\uFEFF\u3000\u00A0\u1680Élodie\u2028\u2029\u3000\uFEFF",
                    {.enable_unicode_lower_casing = true})
          .value(),
      "élodie");
  EXPECT_EQ(NormalizeName("\u3000Mr. MÜLLER\u00A0",
                          {.should_strip_common_prefixes = true,
                           .enable_unicode_lower_casing = true})
                .value(),
            "müller");
  EXPECT_EQ(
      NormalizeName("Mr. \u1680Élodie", {.should_strip_common_prefixes = true,
                                         .enable_unicode_lower_casing = true})
          .value(),
      "élodie");
  // Internal NBSP is preserved verbatim when remove_numbers_and_special_chars
  // is false (NFKC is not applied in Phase 1).
  EXPECT_EQ(
      NormalizeName("Jean\u00A0Luc", {.enable_unicode_lower_casing = true})
          .value(),
      "jean\u00A0luc");
}

TEST_F(PiiNormalizerTest,
       NormalizeNameUnicodePreservesDigitsAndPunctuationWhenDisabled) {
  // Without remove_numbers_and_special_chars, digits, punctuation, hyphens,
  // and apostrophes (straight and curly) are preserved.
  EXPECT_EQ(
      NormalizeName("O\u2019Connor", {.enable_unicode_lower_casing = true})
          .value(),
      "o\u2019connor");
  EXPECT_EQ(
      NormalizeName("John 2", {.enable_unicode_lower_casing = true}).value(),
      "john 2");
  EXPECT_EQ(NormalizeName("  Mr. Jean-Pierre! ",
                          {.should_strip_common_prefixes = true,
                           .enable_unicode_lower_casing = true})
                .value(),
            "jean-pierre!");
  EXPECT_EQ(
      NormalizeName("Dr. Jean-Pierre", {.should_strip_common_prefixes = false,
                                        .enable_unicode_lower_casing = true})
          .value(),
      "dr. jean-pierre");
}

TEST_F(PiiNormalizerTest, NormalizeNameUnicodeWithPrefixAndCharRemoval) {
  auto result =
      NormalizeName("Mr. MÜLLER", {.should_strip_common_prefixes = true,
                                   .enable_unicode_lower_casing = true});
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "müller");

  result = NormalizeName("DR. ΓΙΩΡΓΟΣ", {.should_strip_common_prefixes = true,
                                         .enable_unicode_lower_casing = true});
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "γιωργος");

  result = NormalizeName("Éric 123!", {.remove_numbers_and_special_chars = true,
                                       .enable_unicode_lower_casing = true});
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "éric");

  result = NormalizeName("Mr. ΓΙΩΡΓΟΣ 42!",
                         {.should_strip_common_prefixes = true,
                          .remove_numbers_and_special_chars = true,
                          .enable_unicode_lower_casing = true});
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "γιωργος");

  // With remove_numbers_and_special_chars=true, spaces, digits, and special
  // characters are removed while '-' and apostrophes are preserved.
  result = NormalizeName("  Dr. Jean-Pierre (Jr.) 3 ",
                         {.should_strip_common_prefixes = true,
                          .remove_numbers_and_special_chars = true,
                          .enable_unicode_lower_casing = true});
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "jean-pierrejr");

  result = NormalizeName("Jean-Pierre O'Connor 123!",
                         {.remove_numbers_and_special_chars = true,
                          .enable_unicode_lower_casing = true});
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "jean-pierreo'connor");
}

TEST_F(PiiNormalizerTest, NormalizeNameUnicodeEmptyResultFallsBackToOriginal) {
  EXPECT_EQ(NormalizeName("", {.enable_unicode_lower_casing = true}).value(),
            "");
  EXPECT_EQ(NormalizeName("\uFEFF\u00A0\u3000\u1680\u2028",
                          {.enable_unicode_lower_casing = true})
                .value(),
            "\uFEFF\u00A0\u3000\u1680\u2028");
  EXPECT_EQ(NormalizeName("123!", {.remove_numbers_and_special_chars = true,
                                   .enable_unicode_lower_casing = true})
                .value(),
            "123!");
  EXPECT_EQ(NormalizeName("Mr. 123!", {.should_strip_common_prefixes = true,
                                       .remove_numbers_and_special_chars = true,
                                       .enable_unicode_lower_casing = true})
                .value(),
            "Mr. 123!");
}

TEST_F(PiiNormalizerTest, NormalizeNameUnicodeInvalidUtf8FallsBackToLegacy) {
  // Invalid UTF-8 bytes do not fail normalization; falls back to legacy ASCII
  // lowercasing and ASCII whitespace trimming.
  auto result = NormalizeName("  \xFF\xFE John \x80 MÜLLER  ",
                              {.enable_unicode_lower_casing = true});
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "\xFF\xFE john \x80 mÜller");

  // Truncated multi-byte UTF-8 sequence falls back gracefully.
  result =
      NormalizeName("  \xC3 John  ", {.enable_unicode_lower_casing = true});
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "\xC3 john");
}

TEST_F(PiiNormalizerTest, NormalizeCountryCodeSuccess) {
  EXPECT_EQ(NormalizeCountryCode("United States"), "us");
  EXPECT_EQ(NormalizeCountryCode("UK"), "gb");
  EXPECT_EQ(NormalizeCountryCode("Us"), "us");
}

TEST_F(PiiNormalizerTest, NormalizeCountryCodeTrimsSurroundingWhitespaces) {
  EXPECT_EQ(NormalizeCountryCode("  Us  "), "us");
  EXPECT_EQ(NormalizeCountryCode("\tUnited States\n"), "us");
  // Unknown values are returned trimmed and lowercased.
  EXPECT_EQ(NormalizeCountryCode(" XYZ "), "xyz");
}

TEST_F(PiiNormalizerTest, NormalizeAlphanumericSuccess) {
  EXPECT_EQ(NormalizeAlphaNumeric("hello world 123!"), "helloworld123");
}

TEST_F(PiiNormalizerTest, NormalizeZipCodeAlphanumericSuccess) {
  auto result = NormalizeZipCode(
      " 12345-6789 ", {.should_only_trim_surrounding_whitespaces = false});
  EXPECT_EQ(result.value(), "123456789");

  result = NormalizeZipCode(
      "SW1A 1AA", {.should_only_trim_surrounding_whitespaces = false});
  EXPECT_EQ(result.value(), "SW1A1AA");
}

TEST_F(PiiNormalizerTest,
       NormalizeZipCodeOnlyTrimSurroundingWhitespacesSuccess) {
  auto result = NormalizeZipCode(
      " \t12345-6789\r\n", {.should_only_trim_surrounding_whitespaces = true});
  EXPECT_EQ(result.value(), "12345-6789");

  // Whitespaces in the middle are preserved.
  result = NormalizeZipCode(" SW1A 1AA ",
                            {.should_only_trim_surrounding_whitespaces = true});
  EXPECT_EQ(result.value(), "SW1A 1AA");

  result = NormalizeZipCode("12345+6789",
                            {.should_only_trim_surrounding_whitespaces = true});
  EXPECT_EQ(result.value(), "12345+6789");

  result = NormalizeZipCode("   ",
                            {.should_only_trim_surrounding_whitespaces = true});
  EXPECT_EQ(result.value(), "");

  // Trim-only takes precedence over other options.
  result = NormalizeZipCode(" 12345-6789 ",
                            {.should_only_trim_surrounding_whitespaces = true,
                             .to_lowercase = true,
                             .country_code = "US",
                             .truncate_us_zip_code = true});
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "12345-6789");

  result =
      NormalizeZipCode("   ", {.should_only_trim_surrounding_whitespaces = true,
                               .fail_on_empty = true});
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "");
}

TEST_F(PiiNormalizerTest, NormalizeZipCodeDefaultBehaviorSuccess) {
  auto result = NormalizeZipCode("hello world 123!");
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "helloworld123");

  // When default options are used, uppercase is preserved and US zip+4
  // is not split or truncated.
  result = NormalizeZipCode("SW1A 1AA");
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "SW1A1AA");

  result = NormalizeZipCode("12345-6789");
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "123456789");

  // US options do nothing without country_code.
  result = NormalizeZipCode("12345-6789", {.zero_pad_us_zip_code = true,
                                           .truncate_us_zip_code = true});
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "123456789");

  result = NormalizeZipCode("_&|$%^");
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "");
}

TEST_F(PiiNormalizerTest, NormalizeZipCodeToLowercaseOnly) {
  // to_lowercase = true, fail_on_empty = false, country_code = std::nullopt:
  // lowercases alphanumeric characters, does not split or truncate US zip+4,
  // and returns empty string when no alphanumeric characters remain.
  auto result = NormalizeZipCode("SW1A 1AA", {.to_lowercase = true});
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "sw1a1aa");

  result = NormalizeZipCode("12345-6789", {.to_lowercase = true});
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "123456789");

  result = NormalizeZipCode("_&|$%^", {.to_lowercase = true});
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "");
}

TEST_F(PiiNormalizerTest, NormalizeZipCodeFailOnEmpty) {
  // When fail_on_empty = true and no alphanumeric characters remain, return
  // FailureExecutionResult.
  auto result = NormalizeZipCode("_&|$%^", {.fail_on_empty = true});
  EXPECT_THAT(result,
              ResultIs(FailureExecutionResult(
                  SC_CPIO_PLAINTEXT_PII_NORMALIZER_INVALID_ZIP_CODE_FAILURE)));

  result = NormalizeZipCode(
      "_&|$%^",
      {.to_lowercase = true, .fail_on_empty = true, .country_code = "uk"});
  EXPECT_THAT(result,
              ResultIs(FailureExecutionResult(
                  SC_CPIO_PLAINTEXT_PII_NORMALIZER_INVALID_ZIP_CODE_FAILURE)));
}

TEST_F(PiiNormalizerTest, NormalizeZipCodeNonUsCountry) {
  // Non-US or no country code: alphanumeric only (with optional lowercasing).
  auto result = NormalizeZipCode(
      "SW1A 1AA",
      {.to_lowercase = true, .fail_on_empty = true, .country_code = "gb"});
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "sw1a1aa");

  result = NormalizeZipCode(
      "12345UK",
      {.to_lowercase = true, .fail_on_empty = true, .country_code = "uk"});
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "12345uk");

  result = NormalizeZipCode("UK$%^&-123",
                            {.to_lowercase = true, .fail_on_empty = true});
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "uk123");

  // to_lowercase = false preserves case.
  result = NormalizeZipCode(
      "SW1A 1AA",
      {.to_lowercase = false, .fail_on_empty = true, .country_code = "gb"});
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "SW1A1AA");
}

TEST_F(PiiNormalizerTest, NormalizeZipCodeUS) {
  // US 5-digit unchanged
  auto result = NormalizeZipCode(
      "12345",
      {.to_lowercase = true, .fail_on_empty = true, .country_code = "US"});
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "12345");

  // US 5-digit with hyphen
  result = NormalizeZipCode(
      "123-45",
      {.to_lowercase = true, .fail_on_empty = true, .country_code = "US"});
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "12345");

  // US zip codes with length != 5 and != 9 are returned as stripped
  // alphanumeric without zero-padding.
  result = NormalizeZipCode(
      "2345",
      {.to_lowercase = true, .fail_on_empty = true, .country_code = "us"});
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "2345");

  result = NormalizeZipCode(
      "ABC",
      {.to_lowercase = true, .fail_on_empty = true, .country_code = "  Us  "});
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "abc");

  result = NormalizeZipCode(
      "ABC",
      {.to_lowercase = false, .fail_on_empty = true, .country_code = "US"});
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "ABC");

  result = NormalizeZipCode(
      "1234569",
      {.to_lowercase = true, .fail_on_empty = true, .country_code = "US"});
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "1234569");

  result = NormalizeZipCode(
      "1234567890",
      {.to_lowercase = true, .fail_on_empty = true, .country_code = "US"});
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "1234567890");

  // US 9-digit with truncate_us_zip_code = false emits all 9 characters
  // without a separator.
  result = NormalizeZipCode(
      "12345-6789",
      {.to_lowercase = true, .fail_on_empty = true, .country_code = "US"});
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "123456789");

  result = NormalizeZipCode("123456789", {.to_lowercase = true,
                                          .fail_on_empty = true,
                                          .country_code = "United States"});
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "123456789");

  // US 9-digit with truncate_us_zip_code = true truncates to first 5
  // characters.
  result = NormalizeZipCode("12345-6789", {.to_lowercase = true,
                                           .fail_on_empty = true,
                                           .country_code = "US",
                                           .truncate_us_zip_code = true});
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "12345");

  result = NormalizeZipCode("123456789", {.to_lowercase = true,
                                          .fail_on_empty = true,
                                          .country_code = "United States",
                                          .truncate_us_zip_code = true});
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "12345");
}

TEST_F(PiiNormalizerTest, NormalizeZipCodeUSZeroPadding) {
  // Shorter than 5 characters: padded to 5.
  auto result = NormalizeZipCode(
      "2345", {.country_code = "US", .zero_pad_us_zip_code = true});
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "02345");

  result = NormalizeZipCode(
      "1", {.country_code = "us", .zero_pad_us_zip_code = true});
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "00001");

  result = NormalizeZipCode("ABC", {.to_lowercase = true,
                                    .country_code = "United States",
                                    .zero_pad_us_zip_code = true});
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "00abc");

  // Exactly 5 characters: unchanged.
  result = NormalizeZipCode(
      "12345", {.country_code = "US", .zero_pad_us_zip_code = true});
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "12345");

  // Between 5 and 9 characters: left-padded to 9 (matches MRP and Match
  // Service).
  result = NormalizeZipCode(
      "1234569", {.country_code = "US", .zero_pad_us_zip_code = true});
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "001234569");

  result = NormalizeZipCode(
      "12345-678", {.country_code = "US", .zero_pad_us_zip_code = true});
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "012345678");

  result = NormalizeZipCode(
      "123456", {.country_code = "US", .zero_pad_us_zip_code = true});
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "000123456");

  // Between 5 and 9 characters: left-padded to 9, then truncated to 5
  // (matches MRP and Match Service).
  result = NormalizeZipCode("1234569", {.country_code = "US",
                                        .zero_pad_us_zip_code = true,
                                        .truncate_us_zip_code = true});
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "00123");

  // Exactly 9 characters: not padded, truncated.
  result = NormalizeZipCode("12345-6789", {.country_code = "US",
                                           .zero_pad_us_zip_code = true,
                                           .truncate_us_zip_code = true});
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "12345");

  // Longer than 9 characters: unchanged.
  result = NormalizeZipCode("1234567890", {.country_code = "US",
                                           .zero_pad_us_zip_code = true,
                                           .truncate_us_zip_code = true});
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "1234567890");

  // Empty result is not padded.
  result = NormalizeZipCode(
      "-_-", {.country_code = "US", .zero_pad_us_zip_code = true});
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "");

  result = NormalizeZipCode("-_-", {.fail_on_empty = true,
                                    .country_code = "US",
                                    .zero_pad_us_zip_code = true});
  EXPECT_THAT(result,
              ResultIs(FailureExecutionResult(
                  SC_CPIO_PLAINTEXT_PII_NORMALIZER_INVALID_ZIP_CODE_FAILURE)));

  // Non-US country codes are not padded.
  result = NormalizeZipCode(
      "2345", {.country_code = "gb", .zero_pad_us_zip_code = true});
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "2345");

  // No country code: not padded.
  result = NormalizeZipCode("2345", {.zero_pad_us_zip_code = true});
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "2345");

  // Trim-only takes precedence over zero-padding.
  result = NormalizeZipCode(" 2345 ",
                            {.should_only_trim_surrounding_whitespaces = true,
                             .country_code = "US",
                             .zero_pad_us_zip_code = true});
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "2345");

  // Without the flag, US zip codes are not padded.
  result = NormalizeZipCode("2345", {.country_code = "US"});
  EXPECT_THAT(result, ResultIs(SuccessExecutionResult()));
  EXPECT_EQ(result.value(), "2345");
}

TEST_F(PiiNormalizerTest, NormalizeStreetAddressStandardAndSpacing) {
  static constexpr NormalizeStreetAddressTestCase kCases[] = {
      {"123 Main St.", "main st"},
      {"12-A Elm St", "a elm st"},
      {"Apt #4, Main", "apt  main"},
      {"  1600 Amphitheatre Pkwy  ", "amphitheatre pkwy"},
      {"\t42 Wallaby Way\r\n", "wallaby way"},
  };
  for (const NormalizeStreetAddressTestCase& test_case : kCases) {
    EXPECT_EQ(NormalizeStreetAddress(test_case.input), test_case.expected)
        << "input: \"" << test_case.input << "\"";
  }
}

TEST_F(PiiNormalizerTest, NormalizeStreetAddressPreservedClientWebChars) {
  EXPECT_EQ(NormalizeStreetAddress("123 O'Connor \"A\" {B} Way"),
            "o'connor \"a\" {b} way");
}

TEST_F(PiiNormalizerTest, NormalizeStreetAddressUnicodeAndFinalSigmaOrder) {
  static constexpr NormalizeStreetAddressTestCase kCases[] = {
      {"\u3000 10 Haupt-Straße \u00A0", "hauptstraße"},
      {"12 ΟΔΟΣ ΠΑΤΗΣΙΩΝ", "οδος πατησιων"},
      // Stripping '-' BEFORE lowercasing keeps the sigma medial ('σ') rather
      // than final ('ς'), matching client-side Web Tagging step order.
      {"ΟΔΟΣ-Α", "οδοσα"},
      {"\uFEFF\u3000\u00A0\u1680 99 Rue d'Été \u2028\u2029\uFEFF", "rue d'été"},
      {"100 GROẞE STR.", "große str"},
      {"12 ИВАНОВСКАЯ УЛ.", "ивановская ул"},
      {"1-2-3 東京都 渋谷区", "東京都 渋谷区"},
      {"O\u2019Connor\u00A0Way", "o\u2019connor\u00A0way"},
  };
  for (const NormalizeStreetAddressTestCase& test_case : kCases) {
    EXPECT_EQ(NormalizeStreetAddress(test_case.input), test_case.expected)
        << "input: \"" << test_case.input << "\"";
  }
}

TEST_F(PiiNormalizerTest, NormalizeStreetAddressInvalidUtf8Fallback) {
  // Invalid UTF-8 still strips REGEX_NUMBER_OR_SYMBOL, ASCII-lowercases, and
  // trims outer ASCII whitespace while preserving invalid bytes verbatim.
  EXPECT_EQ(NormalizeStreetAddress("  123 \xFF\xFE Main-St. \x80  "),
            "\xFF\xFE mainst \x80");
  EXPECT_EQ(NormalizeStreetAddress(" 42 \xC3 Main St. "), "\xC3 main st");
  // Non-ASCII UTF-8 letters are not Unicode-lowercased on the invalid-UTF-8
  // fallback path, while internal spaces remain preserved.
  EXPECT_EQ(NormalizeStreetAddress("  \xFF 10 MÜLLER-Str.  "),
            "\xFF  mÜllerstr");
  // Outer Unicode whitespace is preserved verbatim on the invalid-UTF-8
  // ASCII-only fallback path.
  EXPECT_EQ(NormalizeStreetAddress("\u00A0 \xFF Main \u3000"),
            "\u00A0 \xFF main \u3000");
}

TEST_F(PiiNormalizerTest, NormalizeStreetAddressEmptyAndDigitsOrSymbolsOnly) {
  static constexpr const char* kEmptyInputs[] = {
      "",
      "12345",
      "---",
      "  42  ",
      "\uFEFF\u3000 123-45 \u00A0",
      "0123456789`~!@#$%^&*()_-+=:;<>,.?|/\\[]",
  };
  for (const char* input : kEmptyInputs) {
    EXPECT_EQ(NormalizeStreetAddress(input), "")
        << "input: \"" << input << "\"";
  }
}

TEST_F(PiiNormalizerTest, NormalizeStreetAddressExactCharacterSet) {
  // Exact 38 ASCII characters in REGEX_NUMBER_OR_SYMBOL (10 digits + 28
  // symbols) must be stripped; all other printable ASCII characters are
  // preserved (with letters lowercased).
  constexpr absl::string_view kStrippedChars =
      "0123456789`~!@#$%^&*()_-+=:;<>,.?|/\\[]";
  ASSERT_EQ(kStrippedChars.size(), 38);
  for (int code = 0x20; code <= 0x7E; ++code) {
    char c = static_cast<char>(code);
    std::string input = absl::StrCat("a", absl::string_view(&c, 1), "b");
    if (kStrippedChars.find(c) != absl::string_view::npos) {
      EXPECT_EQ(NormalizeStreetAddress(input), "ab")
          << "expected char '" << c << "' (byte " << code << ") to be stripped";
    } else {
      char expected_mid = absl::ascii_tolower(static_cast<unsigned char>(c));
      std::string expected =
          absl::StrCat("a", absl::string_view(&expected_mid, 1), "b");
      EXPECT_EQ(NormalizeStreetAddress(input), expected)
          << "expected char '" << c << "' (byte " << code
          << ") to be preserved";
    }
  }

  // Explicitly verify internal space and client-side Web preserved symbols.
  constexpr absl::string_view kPreservedChars = " '\"{}";
  for (char c : kPreservedChars) {
    std::string input = absl::StrCat("a", absl::string_view(&c, 1), "b");
    EXPECT_EQ(NormalizeStreetAddress(input), input)
        << "expected char '" << c << "' to be preserved";
  }
}

}  // namespace
}  // namespace google::scp::cpio::test
