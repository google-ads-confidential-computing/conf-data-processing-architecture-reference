# Copyright 2025 Google LLC
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#      http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

load("@rules_cc//cc:cc_library.bzl", "cc_library")
load("@rules_cc//cc:cc_test.bzl", "cc_test")

package(default_visibility = ["//visibility:public"])

cc_library(
    name = "utf8_utils",
    srcs = ["utf8_utils.cc"],
    hdrs = ["utf8_utils.h"],
    deps = [
        "//cc:cc_base_include_dir",
        "@com_google_absl//absl/algorithm:container",
        "@com_google_absl//absl/strings",
        "@icu//icu4c/source/common:headers",
        "@icu//icu4c/source/common:platform",
    ],
)

cc_test(
    name = "utf8_utils_test",
    srcs = ["utf8_utils_test.cc"],
    deps = [
        ":utf8_utils",
        "@com_google_googletest//:gtest_main",
    ],
)

cc_library(
    name = "plaintext_pii",
    srcs = [
        "pii_normalizer.cc",
    ],
    hdrs = [
        "canonical_countries.h",
        "error_codes.h",
        "phone_country_codes.h",
        "pii_normalizer.h",
    ],
    deps = [
        ":utf8_utils",
        "//cc:cc_base_include_dir",
        "//cc/core/utils/src:core_utils",
        "@com_google_absl//absl/base:no_destructor",
        "@com_google_absl//absl/container:flat_hash_map",
        "@com_google_absl//absl/container:flat_hash_set",
        "@com_google_absl//absl/strings",
    ],
)

cc_test(
    name = "pii_normalizer_test",
    srcs = ["pii_normalizer_test.cc"],
    deps = [
        ":plaintext_pii",
        "//cc/core/test/utils:utils_lib",
        "//cc/public/core/test/interface:execution_result_matchers",
        "@com_google_absl//absl/strings",
        "@com_google_googletest//:gtest_main",
    ],
)
