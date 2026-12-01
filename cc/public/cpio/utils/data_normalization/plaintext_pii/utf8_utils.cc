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

#include <climits>
#include <cstddef>
#include <cstdint>
#include <string>

#include "absl/algorithm/container.h"
#include "absl/strings/ascii.h"
#include "absl/strings/string_view.h"
#include "unicode/bytestream.h"
#include "unicode/casemap.h"
#include "unicode/stringpiece.h"
#include "unicode/uchar.h"
#include "unicode/utf8.h"
#include "unicode/utypes.h"

namespace google::scp::cpio {
namespace {

bool IsUnicodeWhitespaceOrBom(UChar32 cp) {
  return cp == 0xFEFF || u_isUWhiteSpace(cp);
}

}  // namespace

bool IsAllAscii(absl::string_view input) {
  return absl::c_all_of(input, absl::ascii_isascii);
}

bool IsValidUtf8(absl::string_view input) {
  if (input.size() > static_cast<size_t>(INT32_MAX)) {
    return false;
  }
  const auto* data = reinterpret_cast<const uint8_t*>(input.data());
  const int32_t length = static_cast<int32_t>(input.size());
  int32_t i = 0;
  while (i < length) {
    UChar32 cp = U_SENTINEL;
    U8_NEXT(data, i, length, cp);
    if (cp < 0) {
      return false;
    }
  }
  return true;
}

absl::string_view TrimUnicodeWhitespace(absl::string_view input) {
  if (input.empty() || input.size() > static_cast<size_t>(INT32_MAX)) {
    return absl::StripAsciiWhitespace(input);
  }
  const auto* data = reinterpret_cast<const uint8_t*>(input.data());
  const int32_t length = static_cast<int32_t>(input.size());
  int32_t start = 0;
  while (start < length) {
    int32_t next = start;
    UChar32 cp = U_SENTINEL;
    U8_NEXT(data, next, length, cp);
    if (cp < 0 || !IsUnicodeWhitespaceOrBom(cp)) {
      break;
    }
    start = next;
  }
  int32_t end = length;
  while (end > start) {
    int32_t prev = end;
    UChar32 cp = U_SENTINEL;
    U8_PREV(data, start, prev, cp);
    if (cp < 0 || !IsUnicodeWhitespaceOrBom(cp)) {
      break;
    }
    end = prev;
  }
  return input.substr(static_cast<size_t>(start),
                      static_cast<size_t>(end - start));
}

std::string Utf8ToLower(absl::string_view input) {
  if (IsAllAscii(input) || input.size() > static_cast<size_t>(INT32_MAX)) {
    return absl::AsciiStrToLower(input);
  }
  std::string output;
  output.reserve(input.size());
  icu::StringByteSink<std::string> lower_sink(&output);
  UErrorCode status = U_ZERO_ERROR;
  icu::CaseMap::utf8ToLower(
      /*locale=*/"", /*options=*/0,
      icu::StringPiece(input.data(), static_cast<int32_t>(input.size())),
      lower_sink, /*edits=*/nullptr, status);
  if (U_FAILURE(status)) {
    return absl::AsciiStrToLower(input);
  }
  return output;
}

}  // namespace google::scp::cpio
