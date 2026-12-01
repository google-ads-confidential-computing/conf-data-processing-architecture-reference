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

#pragma once

#include <string>

#include "absl/strings/string_view.h"

namespace google::scp::cpio {

// Returns true if all bytes in `input` are 7-bit ASCII characters.
bool IsAllAscii(absl::string_view input);

// Returns true if `input` is valid UTF-8 and fits within ICU's int32_t length
// limit.
bool IsValidUtf8(absl::string_view input);

// Trims leading and trailing Unicode White_Space characters and BOM (U+FEFF)
// from `input`.
absl::string_view TrimUnicodeWhitespace(absl::string_view input);

// Converts `input` to lowercase using root-locale ICU Unicode default
// lowercasing (including Final_Sigma), with an ASCII fast path. Falls back to
// ASCII lowercasing if ICU case mapping fails.
std::string Utf8ToLower(absl::string_view input);

}  // namespace google::scp::cpio
