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
#include <utility>
#include <vector>

#include "absl/base/no_destructor.h"
#include "absl/container/flat_hash_set.h"
#include "absl/strings/ascii.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_replace.h"
#include "absl/strings/str_split.h"
#include "absl/strings/string_view.h"
#include "absl/strings/strip.h"
#include "public/core/interface/execution_result.h"
#include "public/cpio/utils/data_normalization/plaintext_pii/canonical_countries.h"
#include "public/cpio/utils/data_normalization/plaintext_pii/error_codes.h"
#include "public/cpio/utils/data_normalization/plaintext_pii/phone_country_codes.h"
#include "public/cpio/utils/data_normalization/plaintext_pii/utf8_utils.h"

namespace google::scp::cpio {
namespace {

using google::scp::core::ExecutionResultOr;
using google::scp::core::FailureExecutionResult;
using google::scp::core::errors::
    SC_CPIO_PLAINTEXT_PII_NORMALIZER_INVALID_PHONE_NUMBER_COUNTRY_CODE_FAILURE;
using google::scp::core::errors::
    SC_CPIO_PLAINTEXT_PII_NORMALIZER_INVALID_ZIP_CODE_FAILURE;
using google::scp::core::errors::
    SC_CPIO_PLAINTEXT_PII_NORMALIZER_MALFORMED_EMAIL_FAILURE;

constexpr char kGmailDomain[] = "gmail.com";
constexpr char kGoogleMailDomain[] = "googlemail.com";
constexpr char kFacebookmailDomain[] = "facebookmail.com";
constexpr char kUsCountryCode[] = "us";
constexpr const char* kNameTitlesToStrip[] = {"mr.", "mrs.", "ms.", "dr."};

const auto& phone_country_code_map = GetPhoneCountryCodesMap();
const auto& canonical_country_code_map = GetCanonicalCountriesMap();

void StripCommonNamePrefix(std::string& normalized_name) {
  for (const auto& title : kNameTitlesToStrip) {
    std::string title_space = absl::StrCat(title, " ");
    if (absl::StartsWith(normalized_name, title_space)) {
      normalized_name = absl::StripPrefix(normalized_name, title_space);
      break;
    }
  }
}

void RemoveNumbersAndSymbolsFromName(std::string& normalized_name) {
  // Replicate Tagging's REGEX_NUMBER_OR_SYMBOL replacement (also whitespace),
  // excluding '-' which is a valid character in hyphenated names.
  // /[0-9`~!@#$%^&*()_+=:;<>,.?|/\\[\]]/g
  static const absl::NoDestructor<absl::flat_hash_set<char>> kCharsToRemoveSet(
      {' ', '0', '1', '2', '3', '4', '5', '6', '7', '8',  '9', '`', '~',
       '!', '@', '#', '$', '%', '^', '&', '*', '(', ')',  '_', '+', '=',
       ':', ';', '<', '>', ',', '.', '?', '|', '/', '\\', '[', ']'});
  std::string filtered_name;
  filtered_name.reserve(normalized_name.size());
  for (char c : normalized_name) {
    if (!kCharsToRemoveSet->contains(c)) {
      filtered_name += c;
    }
  }
  normalized_name = std::move(filtered_name);
}

std::string RemoveNumbersAndSymbolsFromStreetName(absl::string_view input) {
  // Exact 38 single-byte ASCII characters in Tagging's client-side Web
  // REGEX_NUMBER_OR_SYMBOL = /[0-9`~!@#$%^&*()_\-+=:;<>,.?|/\\[\]]/g
  // (10 digits + 28 ASCII symbols).
  static const absl::NoDestructor<absl::flat_hash_set<char>> kCharsToRemoveSet(
      {'0', '1', '2', '3', '4', '5', '6', '7', '8', '9',  '`', '~', '!',
       '@', '#', '$', '%', '^', '&', '*', '(', ')', '_',  '-', '+', '=',
       ':', ';', '<', '>', ',', '.', '?', '|', '/', '\\', '[', ']'});
  std::string filtered;
  filtered.reserve(input.size());
  for (char c : input) {
    if (!kCharsToRemoveSet->contains(c)) {
      filtered += c;
    }
  }
  return filtered;
}

std::string NormalizeNameLegacy(absl::string_view name,
                                const NormalizeNameOptions& options) {
  std::string normalized_name = absl::AsciiStrToLower(name);
  if (options.should_strip_common_prefixes) {
    StripCommonNamePrefix(normalized_name);
  }
  if (options.remove_numbers_and_special_chars) {
    RemoveNumbersAndSymbolsFromName(normalized_name);
  }
  return std::string(absl::StripAsciiWhitespace(normalized_name));
}

// Performs Unicode name lowercasing via ICU4C:
// 1. UTF-8 validation (falling back to legacy ASCII normalization on invalid
//    UTF-8).
// 2. Outer Unicode White_Space + BOM (U+FEFF) trimming.
// 3. Root-locale Unicode default lowercasing via ICU CaseMap::utf8ToLower.
// 4. Optional leading honorific prefix stripping.
// 5. Optional digit/special-character stripping (preserving '-').
// 6. Outer Unicode whitespace re-trimming, falling back to the original input
//    if normalization produces an empty string.
std::string NormalizeNameUnicode(absl::string_view name,
                                 const NormalizeNameOptions& options) {
  if (!IsValidUtf8(name)) {
    return NormalizeNameLegacy(name, options);
  }

  absl::string_view trimmed = TrimUnicodeWhitespace(name);
  std::string normalized_name = Utf8ToLower(trimmed);

  if (options.should_strip_common_prefixes) {
    StripCommonNamePrefix(normalized_name);
  }

  if (options.remove_numbers_and_special_chars) {
    RemoveNumbersAndSymbolsFromName(normalized_name);
  }

  absl::string_view final_name = TrimUnicodeWhitespace(normalized_name);
  if (final_name.empty()) {
    return std::string(name);
  }
  return std::string(final_name);
}

}  // namespace

ExecutionResultOr<std::string> NormalizeEmail(
    const std::string& email, const NormalizeEmailOptions& options) {
  std::string lowercase_email =
      absl::AsciiStrToLower(absl::StripAsciiWhitespace(email));

  // Replace googlemail.com with canoncialized gmail.com
  if (options.should_replace_googlemail_with_gmail) {
    lowercase_email = absl::StrReplaceAll(lowercase_email,
                                          {{kGoogleMailDomain, kGmailDomain}});
  }

  // Split username and domain parts of email
  std::vector<std::string> parts = absl::StrSplit(lowercase_email, '@');
  if (parts.size() != 2) {
    return FailureExecutionResult(
        SC_CPIO_PLAINTEXT_PII_NORMALIZER_MALFORMED_EMAIL_FAILURE);
  }
  std::string local_part = parts.front();
  std::string domain_part = parts.back();

  // For gmail and googlemail domains, we always strip periods. Parts after plus
  // sign can also be stripped if configured.
  if (domain_part == kGmailDomain || domain_part == kGoogleMailDomain) {
    local_part = absl::StrReplaceAll(local_part, {{".", ""}});

    if (options.should_strip_parts_after_plus_sign) {
      auto plus_pos = local_part.find('+');
      if (plus_pos != std::string::npos) {
        local_part = local_part.substr(0, plus_pos);
      }
    }
  } else if (domain_part == kFacebookmailDomain &&
             options.should_strip_periods_in_facebookmail) {
    // For facebookmail.com emails, we strip periods if configured.
    local_part = absl::StrReplaceAll(local_part, {{".", ""}});
  }

  return local_part + "@" + domain_part;
}

ExecutionResultOr<std::string> NormalizePhoneNumber(
    const std::string& phone_number,
    const std::optional<std::string>& normalized_country_code) {
  std::string normalized_phone_number;

  // Remove non-digit and non-starting-plus sign from the string
  for (char c : phone_number) {
    if (absl::ascii_isdigit(c)) {
      normalized_phone_number += c;
    } else if (c == '+' && normalized_phone_number.empty()) {
      normalized_phone_number += c;
    }
  }

  // If already has the leading plus sign, consider it as E.164 formatted and
  // return the value.
  if (absl::StartsWith(normalized_phone_number, "+")) {
    return normalized_phone_number;
  }

  // Prepend the leading plus sign and return the value if country code is not
  // provided.
  if (!normalized_country_code.has_value()) {
    return absl::StrCat("+", normalized_phone_number);
  }

  auto it = phone_country_code_map.find(*normalized_country_code);
  if (it == phone_country_code_map.end()) {
    return FailureExecutionResult(
        SC_CPIO_PLAINTEXT_PII_NORMALIZER_INVALID_PHONE_NUMBER_COUNTRY_CODE_FAILURE);  // NOLINT(whitespace/line_length)
  }
  return absl::StrCat(*it->second.begin(), normalized_phone_number);
}

ExecutionResultOr<std::string> NormalizeName(
    const std::string& name, const NormalizeNameOptions& options) {
  if (options.enable_unicode_lower_casing) {
    return NormalizeNameUnicode(name, options);
  }
  return NormalizeNameLegacy(name, options);
}

ExecutionResultOr<std::string> NormalizeName(
    const std::string& name, bool should_strip_common_prefixes,
    bool remove_numbers_and_special_chars) {
  return NormalizeName(
      name,
      NormalizeNameOptions{
          .should_strip_common_prefixes = should_strip_common_prefixes,
          .remove_numbers_and_special_chars = remove_numbers_and_special_chars,
      });
}

std::string NormalizeCountryCode(const std::string& country) {
  std::string normalized_country =
      absl::AsciiStrToLower(absl::StripAsciiWhitespace(country));
  auto it = canonical_country_code_map.find(normalized_country);
  if (it != canonical_country_code_map.end()) {
    return it->second;
  }
  return normalized_country;
}

std::string NormalizeAlphaNumeric(const std::string& input) {
  std::string result;
  for (char c : input) {
    if (absl::ascii_isalnum(c)) {
      result += c;
    }
  }
  return result;
}

ExecutionResultOr<std::string> NormalizeZipCode(
    const std::string& zip_code, const NormalizeZipCodeOptions& options) {
  if (options.should_only_trim_surrounding_whitespaces) {
    return std::string(absl::StripAsciiWhitespace(zip_code));
  }
  std::string result = NormalizeAlphaNumeric(zip_code);
  if (options.to_lowercase) {
    result = absl::AsciiStrToLower(result);
  }
  if (options.fail_on_empty && result.empty()) {
    return FailureExecutionResult(
        SC_CPIO_PLAINTEXT_PII_NORMALIZER_INVALID_ZIP_CODE_FAILURE);
  }

  if (options.country_code.has_value() &&
      NormalizeCountryCode(*options.country_code) == kUsCountryCode) {
    if (options.zero_pad_us_zip_code && !result.empty()) {
      if (result.length() < 5) {
        result.insert(0, 5 - result.length(), '0');
      } else if (result.length() > 5 && result.length() < 9) {
        result.insert(0, 9 - result.length(), '0');
      }
    }
    if (options.truncate_us_zip_code && result.length() == 9) {
      return result.substr(0, 5);
    }
  }

  return result;
}

std::string NormalizeStreetAddress(const std::string& street_address) {
  // Step 1: Strip digits and ASCII symbols before lowercasing. Although
  // lowercasing before stripping is more linguistically correct (as
  // NormalizeNameUnicode does), this ordering intentionally matches
  // client-side Web Tagging logic (e.g., Greek Final_Sigma on "ΟΔΟΣ-Α" ->
  // "ΟΔΟΣΑ" -> "οδοσα") so that the normalized street address matches the
  // tagging side to minimize the SID diff for address PII.
  std::string filtered = RemoveNumbersAndSymbolsFromStreetName(street_address);
  if (!IsValidUtf8(filtered)) {
    return absl::AsciiStrToLower(absl::StripAsciiWhitespace(filtered));
  }
  // Step 2 & 3: Trim outer Unicode whitespace/BOM, then Unicode-lowercase
  // (matching NormalizeNameUnicode order).
  absl::string_view trimmed = TrimUnicodeWhitespace(filtered);
  return Utf8ToLower(trimmed);
}

}  // namespace google::scp::cpio
