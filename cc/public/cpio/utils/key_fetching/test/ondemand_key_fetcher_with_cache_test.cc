// Copyright 2024 Google LLC
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "public/cpio/utils/key_fetching/src/ondemand_key_fetcher_with_cache.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <utility>

#include "absl/synchronization/notification.h"
#include "cc/core/async_executor/src/async_executor.h"
#include "cc/core/test/utils/proto_test_utils.h"
#include "cc/core/test/utils/scp_test_base.h"
#include "cc/public/cpio/utils/key_fetching/proto/encryption_key_prefetch_config.pb.h"
#include "cc/public/cpio/utils/key_fetching/proto/key_coordinator_configuration.pb.h"
#include "google/protobuf/descriptor.h"
#include "google/protobuf/util/message_differencer.h"
#include "google/protobuf/util/time_util.h"
#include "public/core/test/interface/execution_result_matchers.h"
#include "public/cpio/interface/error_codes.h"
#include "public/cpio/mock/private_key_client/mock_private_key_client.h"
#include "public/cpio/utils/dual_writing_metric_client/mock/dual_writing_metric_client_mock.h"
#include "public/cpio/utils/key_fetching/src/key_fetching_metric_utils.h"
#include "public/cpio/utils/key_fetching/test/key_fetching_metric_matcher.h"

using google::cmrt::sdk::private_key_service::v1::GetKeysetMetadataResponse;
using google::cmrt::sdk::private_key_service::v1::
    ListActiveEncryptionKeysRequest;
using google::cmrt::sdk::private_key_service::v1::
    ListActiveEncryptionKeysResponse;
using google::cmrt::sdk::private_key_service::v1::ListPrivateKeysRequest;
using google::cmrt::sdk::private_key_service::v1::ListPrivateKeysResponse;
using google::cmrt::sdk::private_key_service::v1::PrivateKey;
using google::cmrt::sdk::v1::EncryptionKeyPrefetchConfig;
using google::cmrt::sdk::v1::KeyCoordinatorConfiguration;
using google::protobuf::util::TimeUtil;
using google::scp::core::AsyncExecutor;
using google::scp::core::AsyncExecutorInterface;
using google::scp::core::FailureExecutionResult;
using google::scp::core::Timestamp;
using google::scp::core::errors::SC_CPIO_ENTITY_NOT_FOUND;
using google::scp::core::errors::SC_CPIO_KEY_COUNT_MISMATCH;
using google::scp::core::errors::SC_CPIO_KEY_FETCHER_FETCHING_TIMEOUT;
using google::scp::core::errors::SC_CPIO_KEY_NOT_FOUND;
using google::scp::core::test::EqualsProto;
using google::scp::core::test::ResultIs;
using google::scp::core::test::ScpTestBase;
using google::scp::cpio::DualWritingMetricClientMock;
using google::scp::cpio::ExpectOtelKeyAgeInDaysMetricPush;
using google::scp::cpio::ExpectOtelKeyCacheStatusMetricPush;
using google::scp::cpio::ExpectOtelKeyFetchingErrorMetricPush;
using google::scp::cpio::ExpectOtelKeyFetchingLatencyMetricPush;
using google::scp::cpio::ExpectOtelKeyFetchingRequestMetricPush;
using google::scp::cpio::KeyCacheStatus;
using google::scp::cpio::KeyFetchingType;
using google::scp::cpio::KeyType;
using google::scp::cpio::MockPrivateKeyClient;
using std::make_shared;
using std::make_unique;
using std::shared_ptr;
using std::string;
using std::unique_ptr;
using std::chrono::duration_cast;
using std::chrono::hours;
using std::chrono::nanoseconds;
using std::chrono::seconds;
using std::chrono::system_clock;
using ::std::placeholders::_1;
using std::this_thread::sleep_for;
using testing::_;
using testing::AtLeast;
using ::testing::Eq;
using testing::FieldsAre;
using testing::NiceMock;
using testing::Pointee;
using testing::Return;
using testing::UnorderedElementsAre;

namespace google::scp::cpio {
namespace {
constexpr char kEndpoint1[] = "endpoint1";
constexpr char kCloudFunctionUrl1[] = "cloud_function_url1";
constexpr char kWipp1[] = "gcp_wip_provider1";
constexpr char kEndpoint2[] = "endpoint2";
constexpr char kCloudFunctionUrl2[] = "cloud_function_url2";
constexpr char kWipp2[] = "gcp_wip_provider2";
constexpr char kInputKeyId1[] = "output_key_1";
constexpr char kInputKeyId2[] = "output_key_2";
constexpr char kPrivateKey[] = "private_data";
constexpr char kPublicKey[] = "public_data";
constexpr char kKeyNamespace1[] = "keyset1";
constexpr char kKeyNamespace2[] = "keyset2";
constexpr char kAllKeyNamespaces[] = "keyset1_keyset2";
constexpr char kInvalidInputKeyId[] = "invalid_input_key";

KeyCoordinatorConfiguration CreateKeyServiceOptions() {
  KeyCoordinatorConfiguration options;
  options.add_key_namespace(kKeyNamespace1);
  options.add_key_namespace(kKeyNamespace2);
  auto* coordinator_1 = options.add_private_key_endpoints();
  coordinator_1->set_endpoint(kEndpoint1);
  coordinator_1->set_gcp_wip_provider(kWipp1);
  coordinator_1->set_gcp_cloud_function_url(kCloudFunctionUrl1);

  auto* coordinator_2 = options.add_private_key_endpoints();
  coordinator_2->set_endpoint(kEndpoint2);
  coordinator_2->set_gcp_wip_provider(kWipp2);
  coordinator_2->set_gcp_cloud_function_url(kCloudFunctionUrl2);

  return options;
}

PrivateKey CreatePrivateKey1(nanoseconds key_create_ts) {
  PrivateKey output_key_1;
  *output_key_1.mutable_key_id() = kInputKeyId1;
  *output_key_1.mutable_private_key() = kPrivateKey;
  *output_key_1.mutable_key_set_name() = kKeyNamespace1;
  *output_key_1.mutable_public_key() = kPublicKey;
  auto create_time = TimeUtil::NanosecondsToTimestamp(key_create_ts.count());
  *output_key_1.mutable_creation_time() = create_time;
  *output_key_1.mutable_activation_time() = create_time;
  return output_key_1;
}

PrivateKey CreatePrivateKey2(nanoseconds key_create_ts) {
  PrivateKey output_key_2;
  *output_key_2.mutable_key_id() = kInputKeyId2;
  *output_key_2.mutable_private_key() = kPrivateKey;
  *output_key_2.mutable_key_set_name() = kKeyNamespace2;
  *output_key_2.mutable_public_key() = kPublicKey;
  auto create_time = TimeUtil::NanosecondsToTimestamp(key_create_ts.count());
  *output_key_2.mutable_creation_time() = create_time;
  *output_key_2.mutable_activation_time() = create_time;
  return output_key_2;
}
}  // namespace

MATCHER_P(EqualsProtoIgnoringTimeRange, expected_proto, "") {
  const auto& actual_proto = arg;

  google::protobuf::util::MessageDifferencer differ;
  differ.set_message_field_comparison(
      google::protobuf::util::MessageDifferencer::EQUIVALENT);

  const google::protobuf::FieldDescriptor* time_range_field =
      actual_proto.GetDescriptor()->FindFieldByName("query_time_range");

  if (time_range_field) {
    differ.IgnoreField(time_range_field);
  }

  return differ.Compare(actual_proto, expected_proto);
}

class OndemandKeyFetcherWithCacheTest : public ScpTestBase {
 public:
  OndemandKeyFetcherWithCacheTest()
      : async_executor_(make_shared<AsyncExecutor>(2, 10)) {
    KeyFetcherOptions default_options = {};
    key_fetcher_with_cache_ = make_unique<OndemandKeyFetcherWithCache>(
        async_executor_, mock_key_client_, mock_metric_client_,
        CreateKeyServiceOptions(), default_options);
    EXPECT_SUCCESS(async_executor_->Init());
    EXPECT_SUCCESS(async_executor_->Run());
    EXPECT_SUCCESS(key_fetcher_with_cache_->Init());
    EXPECT_SUCCESS(key_fetcher_with_cache_->Run());
  }

 protected:
  void SetUp() override {
    auto* endpoint1 = request_.add_key_endpoints();
    endpoint1->set_endpoint(kEndpoint1);
    endpoint1->set_gcp_cloud_function_url(kCloudFunctionUrl1);
    endpoint1->set_gcp_wip_provider(kWipp1);
    auto* endpoint2 = request_.add_key_endpoints();
    endpoint2->set_endpoint(kEndpoint2);
    endpoint2->set_gcp_cloud_function_url(kCloudFunctionUrl2);
    endpoint2->set_gcp_wip_provider(kWipp2);
  }

  void TearDown() override {
    EXPECT_SUCCESS(key_fetcher_with_cache_->Stop());
    EXPECT_SUCCESS(async_executor_->Stop());
  }

  void ExpectOtelEncryptionKeyFetchingErrorMetricPush(
      int call_count,
      absl::string_view key_fetching_type = KeyFetchingType::kOnDemand,
      absl::string_view keyset_name = kKeyNamespace1,
      absl::string_view error_code = KeyFetchingErrorType::kGenericError) {
    ExpectOtelKeyFetchingErrorMetricPush(
        mock_metric_client_, call_count, KeyType::kEncryptionKey,
        key_fetching_type, keyset_name, error_code);
  }

  void ExpectOtelEncryptionKeyFetchingRequestMetricPush(
      int call_count,
      absl::string_view key_fetching_type = KeyFetchingType::kOnDemand,
      absl::string_view keyset_name = kKeyNamespace1) {
    ExpectOtelKeyFetchingRequestMetricPush(mock_metric_client_, call_count,
                                           KeyType::kEncryptionKey,
                                           key_fetching_type, keyset_name);
  }

  void ExpectOtelEncryptionKeyFetchingLatencyMetricPush(
      int call_count,
      absl::string_view key_fetching_type = KeyFetchingType::kOnDemand,
      absl::string_view keyset_name = kKeyNamespace1) {
    ExpectOtelKeyFetchingLatencyMetricPush(mock_metric_client_, call_count,
                                           KeyType::kEncryptionKey,
                                           key_fetching_type, keyset_name);
  }

  void ExpectOtelEncryptionKeyCacheStatusMetricPush(
      int call_count, absl::string_view keyset_name = kKeyNamespace1,
      absl::string_view key_cache_status = KeyCacheStatus::kValidKeyCacheHit) {
    ExpectOtelKeyCacheStatusMetricPush(mock_metric_client_, call_count,
                                       KeyType::kEncryptionKey, keyset_name,
                                       key_cache_status);
  }

  void ExpectOtelEncryptionKeyAgeInDaysMetricPush(
      int call_count, absl::string_view keyset_name = kKeyNamespace1,
      int16_t key_age_in_days = 0,
      absl::string_view key_fetching_type = KeyFetchingType::kOnDemand) {
    ExpectOtelKeyAgeInDaysMetricPush(mock_metric_client_, call_count,
                                     KeyType::kEncryptionKey, key_fetching_type,
                                     keyset_name, key_age_in_days);
  }

  void ExpectOtelKeysetMetadataFetchingRequestMetricPush(
      int call_count, absl::string_view key_fetching_type,
      absl::string_view keyset_name = kKeyNamespace1) {
    ExpectOtelKeyFetchingRequestMetricPush(mock_metric_client_, call_count,
                                           KeyType::kKeysetMetadata,
                                           key_fetching_type, keyset_name);
  }

  void ExpectOtelKeysetMetadataFetchingErrorMetricPush(
      int call_count,
      absl::string_view key_fetching_type = KeyFetchingType::kAutoRefresh,
      absl::string_view keyset_name = kKeyNamespace1,
      absl::string_view error_code = KeyFetchingErrorType::kGenericError) {
    ExpectOtelKeyFetchingErrorMetricPush(
        mock_metric_client_, call_count, KeyType::kKeysetMetadata,
        key_fetching_type, keyset_name, error_code);
  }

  ListActiveEncryptionKeysRequest CreateBaseActiveKeysRequest(
      const std::string& keyset_name) {
    ListActiveEncryptionKeysRequest request;
    request.set_key_set_name(keyset_name);
    auto* endpoint1 = request.add_key_endpoints();
    endpoint1->set_endpoint(kEndpoint1);
    endpoint1->set_gcp_cloud_function_url(kCloudFunctionUrl1);
    endpoint1->set_gcp_wip_provider(kWipp1);
    auto* endpoint2 = request.add_key_endpoints();
    endpoint2->set_endpoint(kEndpoint2);
    endpoint2->set_gcp_cloud_function_url(kCloudFunctionUrl2);
    endpoint2->set_gcp_wip_provider(kWipp2);
    return request;
  }

  shared_ptr<AsyncExecutorInterface> async_executor_;
  MockPrivateKeyClient mock_key_client_;
  unique_ptr<OndemandKeyFetcherWithCache> key_fetcher_with_cache_;
  ListPrivateKeysRequest request_;
  NiceMock<DualWritingMetricClientMock> mock_metric_client_;
};

TEST_F(OndemandKeyFetcherWithCacheTest, GettingKeysSuccessfulById) {
  ExpectOtelEncryptionKeyFetchingRequestMetricPush(
      1, KeyFetchingType::kOnDemand, kAllKeyNamespaces);
  ExpectOtelEncryptionKeyFetchingLatencyMetricPush(
      1, KeyFetchingType::kOnDemand, kAllKeyNamespaces);
  ExpectOtelEncryptionKeyCacheStatusMetricPush(
      1, kAllKeyNamespaces, KeyCacheStatus::kValidKeyCacheMiss);
  ExpectOtelEncryptionKeyCacheStatusMetricPush(
      1, kAllKeyNamespaces, KeyCacheStatus::kValidKeyCacheHit);
  ExpectOtelEncryptionKeyAgeInDaysMetricPush(1, kKeyNamespace1, 0);
  ExpectOtelEncryptionKeyFetchingErrorMetricPush(0);

  auto key_create_ts =
      duration_cast<nanoseconds>((system_clock::now()).time_since_epoch());
  ListPrivateKeysResponse response;
  response.mutable_private_keys()->Add(CreatePrivateKey1(key_create_ts));
  request_.add_key_ids(kInputKeyId1);
  EXPECT_CALL(mock_key_client_, ListPrivateKeysSync(EqualsProto(request_)))
      .WillOnce(Return(response));

  auto key = key_fetcher_with_cache_->GetKey(kInputKeyId1);

  EXPECT_THAT(key->creation_timestamp, key_create_ts.count());
  EXPECT_THAT(key->private_key, kPrivateKey);
  EXPECT_THAT(key->public_key, kPublicKey);

  // Gets the key for the second time and the key_client only being called once.
  auto key2 = key_fetcher_with_cache_->GetKey(kInputKeyId1);

  EXPECT_THAT(key2->creation_timestamp, key_create_ts.count());
  EXPECT_THAT(key2->private_key, kPrivateKey);
  EXPECT_THAT(key2->public_key, kPublicKey);
}

TEST_F(OndemandKeyFetcherWithCacheTest,
       GettingKeysSuccessfulByIdWithMultiThreads) {
  ExpectOtelEncryptionKeyFetchingRequestMetricPush(
      -1, KeyFetchingType::kOnDemand, kAllKeyNamespaces);
  ExpectOtelEncryptionKeyFetchingLatencyMetricPush(
      -1, KeyFetchingType::kOnDemand, kAllKeyNamespaces);
  ExpectOtelEncryptionKeyCacheStatusMetricPush(
      -1, kAllKeyNamespaces, KeyCacheStatus::kValidKeyCacheMiss);
  ExpectOtelEncryptionKeyCacheStatusMetricPush(
      -1, kAllKeyNamespaces, KeyCacheStatus::kValidKeyCacheHit);
  ExpectOtelEncryptionKeyAgeInDaysMetricPush(-1, kKeyNamespace1, 0);
  ExpectOtelEncryptionKeyFetchingErrorMetricPush(0);

  auto key_create_ts =
      duration_cast<nanoseconds>((system_clock::now()).time_since_epoch());
  ListPrivateKeysResponse response;
  response.mutable_private_keys()->Add(CreatePrivateKey1(key_create_ts));
  request_.add_key_ids(kInputKeyId1);
  EXPECT_CALL(mock_key_client_, ListPrivateKeysSync(EqualsProto(request_)))
      .WillOnce(Return(response));

  // The key being fetched and cached. The cache should be kept, so
  // mock_mock_key_client_.ListPrivateKeysSync should only be called once.
  auto key = key_fetcher_with_cache_->GetKey(kInputKeyId1);

  EXPECT_THAT(key->creation_timestamp, key_create_ts.count());
  EXPECT_THAT(key->private_key, kPrivateKey);
  EXPECT_THAT(key->public_key, kPublicKey);

  constexpr auto kNumThreads = 100;
  std::vector<std::thread> work_threads;
  work_threads.reserve(kNumThreads);
  for (int i = 0; i < kNumThreads; i++) {
    work_threads.emplace_back([&] {
      auto key2 = key_fetcher_with_cache_->GetKey(kInputKeyId1);

      EXPECT_THAT(key2->creation_timestamp, key_create_ts.count());
      EXPECT_THAT(key2->private_key, kPrivateKey);
      EXPECT_THAT(key2->public_key, kPublicKey);
    });
  }

  for (auto& t : work_threads) {
    if (t.joinable()) {
      t.join();
    }
  }
}

TEST_F(OndemandKeyFetcherWithCacheTest,
       GettingKeysSuccessfulByIdWithAllowedKeysetName) {
  ExpectOtelEncryptionKeyFetchingRequestMetricPush(
      2, KeyFetchingType::kOnDemand, kAllKeyNamespaces);
  ExpectOtelEncryptionKeyFetchingLatencyMetricPush(
      2, KeyFetchingType::kOnDemand, kAllKeyNamespaces);
  ExpectOtelEncryptionKeyCacheStatusMetricPush(
      2, kAllKeyNamespaces, KeyCacheStatus::kValidKeyCacheMiss);
  ExpectOtelEncryptionKeyAgeInDaysMetricPush(-1, kKeyNamespace1, 0);
  ExpectOtelEncryptionKeyAgeInDaysMetricPush(-1, kKeyNamespace2, 0);
  ExpectOtelEncryptionKeyFetchingErrorMetricPush(0);

  auto key_create_ts =
      duration_cast<nanoseconds>((system_clock::now()).time_since_epoch());
  ListPrivateKeysResponse response_1;
  response_1.mutable_private_keys()->Add(CreatePrivateKey1(key_create_ts));
  ListPrivateKeysRequest request_1;
  request_1.CopyFrom(request_);
  request_1.add_key_ids(kInputKeyId1);
  EXPECT_CALL(mock_key_client_, ListPrivateKeysSync(EqualsProto(request_1)))
      .WillOnce(Return(response_1));

  auto key_1 = key_fetcher_with_cache_->GetKey(kInputKeyId1);

  EXPECT_THAT(key_1->creation_timestamp, key_create_ts.count());
  EXPECT_THAT(key_1->private_key, kPrivateKey);
  EXPECT_THAT(key_1->public_key, kPublicKey);

  PrivateKey output_key_2;
  *output_key_2.mutable_key_id() = kInputKeyId2;
  *output_key_2.mutable_key_set_name() = kKeyNamespace2;
  *output_key_2.mutable_private_key() = kPrivateKey;
  *output_key_2.mutable_public_key() = kPublicKey;
  auto create_time = TimeUtil::NanosecondsToTimestamp(key_create_ts.count());
  *output_key_2.mutable_creation_time() = create_time;
  *output_key_2.mutable_activation_time() = create_time;
  ListPrivateKeysResponse response_2;
  response_2.mutable_private_keys()->Add(std::move(output_key_2));
  ListPrivateKeysRequest request_2;
  request_2.CopyFrom(request_);
  request_2.add_key_ids(kInputKeyId2);
  EXPECT_CALL(mock_key_client_, ListPrivateKeysSync(EqualsProto(request_2)))
      .WillOnce(Return(response_2));

  auto key_2 = key_fetcher_with_cache_->GetKey(kInputKeyId2);

  EXPECT_THAT(key_2->creation_timestamp, key_create_ts.count());
  EXPECT_THAT(key_2->private_key, kPrivateKey);
  EXPECT_THAT(key_2->public_key, kPublicKey);
}

TEST_F(OndemandKeyFetcherWithCacheTest,
       GettingKeysByIdFailedWithUnallowedKeysetName) {
  ExpectOtelEncryptionKeyFetchingRequestMetricPush(
      1, KeyFetchingType::kOnDemand, kAllKeyNamespaces);
  ExpectOtelEncryptionKeyFetchingLatencyMetricPush(
      1, KeyFetchingType::kOnDemand, kAllKeyNamespaces);
  ExpectOtelEncryptionKeyCacheStatusMetricPush(
      1, kAllKeyNamespaces, KeyCacheStatus::kValidKeyCacheMiss);
  ExpectOtelEncryptionKeyCacheStatusMetricPush(
      1, kAllKeyNamespaces, KeyCacheStatus::kInvalidKeyCacheHit);
  ExpectOtelEncryptionKeyAgeInDaysMetricPush(0);
  ExpectOtelEncryptionKeyFetchingErrorMetricPush(
      1, KeyFetchingType::kOnDemand, kAllKeyNamespaces,
      KeyFetchingErrorType::kInvalidKeyId);

  auto key_create_ts =
      duration_cast<nanoseconds>((system_clock::now()).time_since_epoch());
  PrivateKey output_key_1;
  *output_key_1.mutable_key_set_name() = "wrong_keyset";
  *output_key_1.mutable_key_id() = kInputKeyId1;
  *output_key_1.mutable_private_key() = kPrivateKey;
  *output_key_1.mutable_public_key() = kPublicKey;
  *output_key_1.mutable_creation_time() =
      TimeUtil::NanosecondsToTimestamp(key_create_ts.count());
  ListPrivateKeysResponse response;
  response.mutable_private_keys()->Add(std::move(output_key_1));
  request_.add_key_ids(kInputKeyId1);
  EXPECT_CALL(mock_key_client_, ListPrivateKeysSync(EqualsProto(request_)))
      .WillOnce(Return(response));

  EXPECT_THAT(key_fetcher_with_cache_->GetKey(kInputKeyId1),
              ResultIs(FailureExecutionResult(SC_CPIO_KEY_NOT_FOUND)));

  // The key from unauthorized key set cached as `SC_CPIO_KEY_NOT_FOUND` in
  // invalid_key_cache.
  EXPECT_THAT(key_fetcher_with_cache_->GetKey(kInputKeyId1),
              ResultIs(FailureExecutionResult(SC_CPIO_KEY_NOT_FOUND)));
}

TEST_F(OndemandKeyFetcherWithCacheTest,
       GettingKeysByIdFailedWithUntryableKeyFetchingError) {
  ExpectOtelEncryptionKeyFetchingRequestMetricPush(
      1, KeyFetchingType::kOnDemand, kAllKeyNamespaces);
  ExpectOtelEncryptionKeyFetchingLatencyMetricPush(
      1, KeyFetchingType::kOnDemand, kAllKeyNamespaces);
  ExpectOtelEncryptionKeyCacheStatusMetricPush(
      1, kAllKeyNamespaces, KeyCacheStatus::kValidKeyCacheMiss);
  ExpectOtelEncryptionKeyCacheStatusMetricPush(
      1, kAllKeyNamespaces, KeyCacheStatus::kInvalidKeyCacheHit);
  ExpectOtelEncryptionKeyAgeInDaysMetricPush(0);
  ExpectOtelEncryptionKeyFetchingErrorMetricPush(
      1, KeyFetchingType::kOnDemand, kAllKeyNamespaces,
      KeyFetchingErrorType::kInvalidKeyId);

  request_.add_key_ids(kInputKeyId1);
  EXPECT_CALL(mock_key_client_, ListPrivateKeysSync(EqualsProto(request_)))
      .WillOnce(Return(FailureExecutionResult(SC_CPIO_ENTITY_NOT_FOUND)));

  EXPECT_THAT(key_fetcher_with_cache_->GetKey(kInputKeyId1),
              ResultIs(FailureExecutionResult(SC_CPIO_ENTITY_NOT_FOUND)));

  // The key from unauthorized key set cached as `SC_CPIO_ENTITY_NOT_FOUND` in
  // invalid_key_cache.
  EXPECT_THAT(key_fetcher_with_cache_->GetKey(kInputKeyId1),
              ResultIs(FailureExecutionResult(SC_CPIO_ENTITY_NOT_FOUND)));
}

TEST_F(OndemandKeyFetcherWithCacheTest, InvalidKeyWithEmptyResponseCachedById) {
  ExpectOtelEncryptionKeyFetchingRequestMetricPush(
      1, KeyFetchingType::kOnDemand, kAllKeyNamespaces);
  ExpectOtelEncryptionKeyFetchingLatencyMetricPush(
      1, KeyFetchingType::kOnDemand, kAllKeyNamespaces);
  ExpectOtelEncryptionKeyCacheStatusMetricPush(
      1, kAllKeyNamespaces, KeyCacheStatus::kValidKeyCacheMiss);
  ExpectOtelEncryptionKeyCacheStatusMetricPush(
      1, kAllKeyNamespaces, KeyCacheStatus::kInvalidKeyCacheHit);
  ExpectOtelEncryptionKeyAgeInDaysMetricPush(0);
  ExpectOtelEncryptionKeyFetchingErrorMetricPush(
      1, KeyFetchingType::kOnDemand, kAllKeyNamespaces,
      KeyFetchingErrorType::kInvalidKeyId);

  request_.add_key_ids(kInvalidInputKeyId);
  ListPrivateKeysResponse empty_response;
  EXPECT_CALL(mock_key_client_, ListPrivateKeysSync(EqualsProto(request_)))
      .WillOnce(Return(empty_response));

  EXPECT_THAT(key_fetcher_with_cache_->GetKey(kInvalidInputKeyId),
              ResultIs(FailureExecutionResult(SC_CPIO_KEY_NOT_FOUND)));

  // The key is fetched a second time but key_client will only be called once.
  EXPECT_THAT(key_fetcher_with_cache_->GetKey(kInvalidInputKeyId),
              ResultIs(FailureExecutionResult(SC_CPIO_KEY_NOT_FOUND)));
}

TEST_F(OndemandKeyFetcherWithCacheTest,
       InvalidKeyWithMismatchedKeyCountCachedById) {
  ExpectOtelEncryptionKeyFetchingRequestMetricPush(
      1, KeyFetchingType::kOnDemand, kAllKeyNamespaces);
  ExpectOtelEncryptionKeyFetchingLatencyMetricPush(
      1, KeyFetchingType::kOnDemand, kAllKeyNamespaces);
  ExpectOtelEncryptionKeyCacheStatusMetricPush(
      1, kAllKeyNamespaces, KeyCacheStatus::kValidKeyCacheMiss);
  ExpectOtelEncryptionKeyCacheStatusMetricPush(
      1, kAllKeyNamespaces, KeyCacheStatus::kInvalidKeyCacheHit);
  ExpectOtelEncryptionKeyAgeInDaysMetricPush(0);
  ExpectOtelEncryptionKeyFetchingErrorMetricPush(
      1, KeyFetchingType::kOnDemand, kAllKeyNamespaces,
      KeyFetchingErrorType::kGenericError);

  request_.add_key_ids(kInvalidInputKeyId);
  ListPrivateKeysResponse response;
  response.add_private_keys();
  response.add_private_keys();
  EXPECT_CALL(mock_key_client_, ListPrivateKeysSync(EqualsProto(request_)))
      .WillOnce(Return(response));

  EXPECT_THAT(key_fetcher_with_cache_->GetKey(kInvalidInputKeyId),
              ResultIs(FailureExecutionResult(SC_CPIO_KEY_COUNT_MISMATCH)));

  // The key is fetched a second time but key_client will only be called once.
  EXPECT_THAT(key_fetcher_with_cache_->GetKey(kInvalidInputKeyId),
              ResultIs(FailureExecutionResult(SC_CPIO_KEY_COUNT_MISMATCH)));
}

TEST_F(OndemandKeyFetcherWithCacheTest,
       PrefetchingKeysWorksAndFurtherCallsUseCachedResult) {
  ExpectOtelKeysetMetadataFetchingRequestMetricPush(
      1, KeyFetchingType::kPrefetch, kKeyNamespace1);
  ExpectOtelKeysetMetadataFetchingRequestMetricPush(
      1, KeyFetchingType::kPrefetch, kKeyNamespace2);
  ExpectOtelEncryptionKeyFetchingRequestMetricPush(
      1, KeyFetchingType::kPrefetch, kKeyNamespace1);
  ExpectOtelEncryptionKeyFetchingLatencyMetricPush(
      1, KeyFetchingType::kPrefetch, kKeyNamespace1);
  ExpectOtelEncryptionKeyFetchingRequestMetricPush(
      1, KeyFetchingType::kPrefetch, kKeyNamespace2);
  ExpectOtelEncryptionKeyFetchingLatencyMetricPush(
      1, KeyFetchingType::kPrefetch, kKeyNamespace2);
  ExpectOtelEncryptionKeyCacheStatusMetricPush(
      2, kAllKeyNamespaces, KeyCacheStatus::kValidKeyCacheHit);
  ExpectOtelEncryptionKeyAgeInDaysMetricPush(0);
  ExpectOtelEncryptionKeyFetchingErrorMetricPush(0);

  seconds max_age_seconds(5);
  // Make a new KeyFetcher with the proper settings
  OndemandKeyFetcherWithCache prefetching_key_fetcher_with_cache(
      async_executor_, mock_key_client_, mock_metric_client_,
      CreateKeyServiceOptions(),
      KeyFetcherOptions{.prefetch_keys = true,
                        .prefetch_keys_max_age = max_age_seconds});

  GetKeysetMetadataResponse keyset_metadata_response;
  keyset_metadata_response.set_active_key_count(1);
  EXPECT_CALL(mock_key_client_, GetKeysetMetadataSync)
      .Times(2)
      .WillRepeatedly(Return(keyset_metadata_response));

  auto key_create_ts =
      duration_cast<nanoseconds>((system_clock::now()).time_since_epoch());
  ListActiveEncryptionKeysResponse response;
  response.mutable_private_keys()->Add(CreatePrivateKey1(key_create_ts));
  ListActiveEncryptionKeysResponse response2;
  response2.mutable_private_keys()->Add(CreatePrivateKey2(key_create_ts));
  EXPECT_CALL(mock_key_client_,
              ListActiveEncryptionKeysSync(EqualsProtoIgnoringTimeRange(
                  CreateBaseActiveKeysRequest(kKeyNamespace1))))
      .WillOnce(Return(response));
  EXPECT_CALL(mock_key_client_,
              ListActiveEncryptionKeysSync(EqualsProtoIgnoringTimeRange(
                  CreateBaseActiveKeysRequest(kKeyNamespace2))))
      .WillOnce(Return(response2));

  EXPECT_SUCCESS(prefetching_key_fetcher_with_cache.Init());
  EXPECT_SUCCESS(prefetching_key_fetcher_with_cache.Run());

  auto key = prefetching_key_fetcher_with_cache.GetKey(kInputKeyId1);

  EXPECT_THAT(key->creation_timestamp, key_create_ts.count());
  EXPECT_THAT(key->private_key, kPrivateKey);
  EXPECT_THAT(key->public_key, kPublicKey);

  // Gets the key for the second time and the key_client only being called once.
  auto key2 = prefetching_key_fetcher_with_cache.GetKey(kInputKeyId1);

  EXPECT_THAT(key2->creation_timestamp, key_create_ts.count());
  EXPECT_THAT(key2->private_key, kPrivateKey);
  EXPECT_THAT(key2->public_key, kPublicKey);

  EXPECT_SUCCESS(prefetching_key_fetcher_with_cache.Stop());
}

TEST_F(OndemandKeyFetcherWithCacheTest, OndemandFetchingOnceWithMultiThreads) {
  ExpectOtelEncryptionKeyFetchingRequestMetricPush(
      1, KeyFetchingType::kOnDemand, kAllKeyNamespaces);
  ExpectOtelEncryptionKeyFetchingLatencyMetricPush(
      1, KeyFetchingType::kOnDemand, kAllKeyNamespaces);
  ExpectOtelEncryptionKeyCacheStatusMetricPush(
      -1, kAllKeyNamespaces, KeyCacheStatus::kValidKeyCacheHit);
  ExpectOtelEncryptionKeyCacheStatusMetricPush(
      -1, kAllKeyNamespaces, KeyCacheStatus::kValidKeyCacheMiss);
  ExpectOtelEncryptionKeyAgeInDaysMetricPush(1, kKeyNamespace1, 0);
  ExpectOtelEncryptionKeyFetchingErrorMetricPush(0);

  OndemandKeyFetcherWithCache key_fetcher_with_cache(
      async_executor_, mock_key_client_, mock_metric_client_,
      CreateKeyServiceOptions(), KeyFetcherOptions{});
  EXPECT_SUCCESS(key_fetcher_with_cache.Init());
  EXPECT_SUCCESS(key_fetcher_with_cache.Run());

  auto key_create_ts =
      duration_cast<nanoseconds>((system_clock::now()).time_since_epoch());
  ListPrivateKeysResponse response;
  response.mutable_private_keys()->Add(CreatePrivateKey1(key_create_ts));
  request_.add_key_ids(kInputKeyId1);
  EXPECT_CALL(mock_key_client_, ListPrivateKeysSync(EqualsProto(request_)))
      .WillOnce(Return(response));

  constexpr auto kNumThreads = 1000;
  std::vector<std::thread> work_threads;
  work_threads.reserve(kNumThreads);
  for (int i = 0; i < kNumThreads; i++) {
    work_threads.emplace_back([&] {
      auto key = key_fetcher_with_cache.GetKey(kInputKeyId1);

      EXPECT_THAT(key->creation_timestamp, key_create_ts.count());
      EXPECT_THAT(key->private_key, kPrivateKey);
      EXPECT_THAT(key->public_key, kPublicKey);
    });
  }

  for (auto& t : work_threads) {
    if (t.joinable()) {
      t.join();
    }
  }
  EXPECT_SUCCESS(key_fetcher_with_cache.Stop());
}

TEST_F(OndemandKeyFetcherWithCacheTest,
       GetKeyForValidationOnlySuccessfullyUpdatesMetrics) {
  ExpectOtelEncryptionKeyFetchingRequestMetricPush(
      1, KeyFetchingType::kOnDemand, kAllKeyNamespaces);
  ExpectOtelEncryptionKeyFetchingLatencyMetricPush(
      1, KeyFetchingType::kOnDemand, kAllKeyNamespaces);
  ExpectOtelEncryptionKeyCacheStatusMetricPush(
      1, kAllKeyNamespaces, KeyCacheStatus::kValidKeyCacheMiss);
  ExpectOtelEncryptionKeyCacheStatusMetricPush(
      3, kAllKeyNamespaces, KeyCacheStatus::kValidKeyCacheHit);
  ExpectOtelEncryptionKeyAgeInDaysMetricPush(1, kKeyNamespace1, 0);
  ExpectOtelEncryptionKeyFetchingErrorMetricPush(0);

  auto key_create_ts =
      duration_cast<nanoseconds>((system_clock::now()).time_since_epoch());
  ListPrivateKeysResponse response;
  response.mutable_private_keys()->Add(CreatePrivateKey1(key_create_ts));
  request_.add_key_ids(kInputKeyId1);
  EXPECT_CALL(mock_key_client_, ListPrivateKeysSync(EqualsProto(request_)))
      .WillOnce(Return(response));

  auto key = key_fetcher_with_cache_->GetKey(kInputKeyId1);

  EXPECT_THAT(key->creation_timestamp, key_create_ts.count());
  EXPECT_THAT(key->private_key, kPrivateKey);
  EXPECT_THAT(key->public_key, kPublicKey);

  auto valid1 = key_fetcher_with_cache_->ValidateKey(kInputKeyId1);
  EXPECT_THAT(valid1, core::test::IsSuccessfulAndHolds(true));
  auto valid2 = key_fetcher_with_cache_->ValidateKey(kInputKeyId1);
  EXPECT_THAT(valid2, core::test::IsSuccessfulAndHolds(true));
  auto valid3 = key_fetcher_with_cache_->ValidateKey(kInputKeyId1);
  EXPECT_THAT(valid3, core::test::IsSuccessfulAndHolds(true));
}

TEST_F(OndemandKeyFetcherWithCacheTest, OndemandFetchingTimeout) {
  ExpectOtelEncryptionKeyFetchingRequestMetricPush(
      1, KeyFetchingType::kOnDemand, kAllKeyNamespaces);
  ExpectOtelEncryptionKeyFetchingLatencyMetricPush(
      1, KeyFetchingType::kOnDemand, kAllKeyNamespaces);
  ExpectOtelEncryptionKeyCacheStatusMetricPush(
      -1, kAllKeyNamespaces, KeyCacheStatus::kValidKeyCacheMiss);
  ExpectOtelEncryptionKeyAgeInDaysMetricPush(1, kKeyNamespace1, 0);
  ExpectOtelEncryptionKeyFetchingErrorMetricPush(
      -1, KeyFetchingType::kOnDemand, kAllKeyNamespaces,
      KeyFetchingErrorType::kGenericError);

  OndemandKeyFetcherWithCache key_fetcher_with_cache(
      async_executor_, mock_key_client_, mock_metric_client_,
      CreateKeyServiceOptions(),
      KeyFetcherOptions{.on_demand_fetching_waiting_timeout =
                            std::chrono::milliseconds(20)});
  EXPECT_SUCCESS(key_fetcher_with_cache.Init());
  EXPECT_SUCCESS(key_fetcher_with_cache.Run());

  auto key_create_ts =
      duration_cast<nanoseconds>((system_clock::now()).time_since_epoch());
  ListPrivateKeysResponse response;
  response.mutable_private_keys()->Add(CreatePrivateKey1(key_create_ts));
  request_.add_key_ids(kInputKeyId1);
  EXPECT_CALL(mock_key_client_, ListPrivateKeysSync(EqualsProto(request_)))
      .WillOnce([&response](ListPrivateKeysRequest request) {
        sleep_for(std::chrono::milliseconds(1000));
        return response;
      });

  constexpr auto kNumThreads = 10;
  int8_t success_count = 0;
  std::vector<std::thread> work_threads;
  work_threads.reserve(kNumThreads);
  for (int i = 0; i < kNumThreads; i++) {
    work_threads.emplace_back([&] {
      auto key = key_fetcher_with_cache.GetKey(kInputKeyId1);
      if (!key.result().Successful()) {
        EXPECT_THAT(key.result(), ResultIs(FailureExecutionResult(
                                      SC_CPIO_KEY_FETCHER_FETCHING_TIMEOUT)));
      }
      if (key->creation_timestamp == key_create_ts.count() &&
          key->private_key == kPrivateKey && key->public_key == kPublicKey) {
        ++success_count;
      }
    });
  }

  for (auto& t : work_threads) {
    if (t.joinable()) {
      t.join();
    }
  }
  EXPECT_THAT(success_count, 1);
  EXPECT_SUCCESS(key_fetcher_with_cache.Stop());
}

TEST_F(OndemandKeyFetcherWithCacheTest,
       OndemandFetchingOnceWithKeyFoundInInvalidCache) {
  ExpectOtelEncryptionKeyFetchingRequestMetricPush(
      1, KeyFetchingType::kOnDemand, kAllKeyNamespaces);
  ExpectOtelEncryptionKeyFetchingLatencyMetricPush(
      1, KeyFetchingType::kOnDemand, kAllKeyNamespaces);
  ExpectOtelEncryptionKeyCacheStatusMetricPush(
      -1, kAllKeyNamespaces, KeyCacheStatus::kValidKeyCacheMiss);
  ExpectOtelEncryptionKeyCacheStatusMetricPush(
      -1, kAllKeyNamespaces, KeyCacheStatus::kInvalidKeyCacheHit);
  ExpectOtelEncryptionKeyFetchingErrorMetricPush(
      1, KeyFetchingType::kOnDemand, kAllKeyNamespaces,
      KeyFetchingErrorType::kInvalidKeyId);

  OndemandKeyFetcherWithCache key_fetcher_with_cache(
      async_executor_, mock_key_client_, mock_metric_client_,
      CreateKeyServiceOptions(), KeyFetcherOptions{});
  EXPECT_SUCCESS(key_fetcher_with_cache.Init());
  EXPECT_SUCCESS(key_fetcher_with_cache.Run());

  request_.add_key_ids(kInputKeyId1);
  EXPECT_CALL(mock_key_client_, ListPrivateKeysSync(EqualsProto(request_)))
      .WillOnce(Return(FailureExecutionResult(SC_CPIO_KEY_NOT_FOUND)));

  constexpr auto kNumThreads = 1000;
  std::vector<std::thread> work_threads;
  work_threads.reserve(kNumThreads);
  for (int i = 0; i < kNumThreads; i++) {
    work_threads.emplace_back([&] {
      EXPECT_THAT(key_fetcher_with_cache.GetKey(kInputKeyId1).result(),
                  ResultIs(FailureExecutionResult(SC_CPIO_KEY_NOT_FOUND)));
    });
  }

  for (auto& t : work_threads) {
    if (t.joinable()) {
      t.join();
    }
  }
  EXPECT_SUCCESS(key_fetcher_with_cache.Stop());
}

class OndemandKeyFetcherWithCacheActiveTest
    : public OndemandKeyFetcherWithCacheTest {
 public:
  OndemandKeyFetcherWithCacheActiveTest() {
    if (key_fetcher_with_cache_) {
      EXPECT_SUCCESS(key_fetcher_with_cache_->Stop());
    }
    if (async_executor_) {
      EXPECT_SUCCESS(async_executor_->Stop());
    }

    async_executor_ = make_shared<AsyncExecutor>(2, 10);
    EXPECT_SUCCESS(async_executor_->Init());
    EXPECT_SUCCESS(async_executor_->Run());

    seconds max_age_seconds(5);
    KeyFetcherOptions default_options = {
        .prefetch_keys = true,
        .max_prefetch_wait_time_millis = 1,
    };

    EncryptionKeyPrefetchConfig::KeysetPrefetchConfig config1;
    config1.mutable_prefetch_duration()->set_seconds(max_age_seconds.count());
    default_options.encryption_key_prefetch_config_map[kKeyNamespace1] =
        config1;

    EncryptionKeyPrefetchConfig::KeysetPrefetchConfig config2;
    config2.mutable_prefetch_duration()->set_seconds(max_age_seconds.count());
    default_options.encryption_key_prefetch_config_map[kKeyNamespace2] =
        config2;

    key_fetcher_with_cache_ = make_unique<OndemandKeyFetcherWithCache>(
        async_executor_, mock_key_client_, mock_metric_client_,
        CreateKeyServiceOptions(), default_options);
    EXPECT_SUCCESS(key_fetcher_with_cache_->Init());
  }
};

TEST_F(OndemandKeyFetcherWithCacheActiveTest,
       PrefetchingActiveKeysSuccessfully) {
  ExpectOtelKeysetMetadataFetchingRequestMetricPush(
      1, KeyFetchingType::kPrefetch, kKeyNamespace1);
  ExpectOtelKeysetMetadataFetchingRequestMetricPush(
      1, KeyFetchingType::kPrefetch, kKeyNamespace2);
  ExpectOtelEncryptionKeyFetchingRequestMetricPush(
      1, KeyFetchingType::kPrefetch, kKeyNamespace1);
  ExpectOtelEncryptionKeyFetchingLatencyMetricPush(
      1, KeyFetchingType::kPrefetch, kKeyNamespace1);
  ExpectOtelEncryptionKeyFetchingRequestMetricPush(
      1, KeyFetchingType::kPrefetch, kKeyNamespace2);
  ExpectOtelEncryptionKeyFetchingLatencyMetricPush(
      1, KeyFetchingType::kPrefetch, kKeyNamespace2);
  ExpectOtelEncryptionKeyFetchingErrorMetricPush(0);

  ExpectOtelEncryptionKeyCacheStatusMetricPush(
      1, kAllKeyNamespaces, KeyCacheStatus::kValidKeyCacheHit);

  GetKeysetMetadataResponse keyset_metadata_response;
  keyset_metadata_response.set_active_key_count(1);
  EXPECT_CALL(mock_key_client_, GetKeysetMetadataSync)
      .Times(2)
      .WillRepeatedly(Return(keyset_metadata_response));

  auto key_create_ts =
      duration_cast<nanoseconds>((system_clock::now()).time_since_epoch());
  ListActiveEncryptionKeysResponse response1;
  response1.mutable_private_keys()->Add(CreatePrivateKey1(key_create_ts));

  EXPECT_CALL(mock_key_client_,
              ListActiveEncryptionKeysSync(EqualsProtoIgnoringTimeRange(
                  CreateBaseActiveKeysRequest(kKeyNamespace1))))
      .WillOnce(Return(response1));

  ListActiveEncryptionKeysResponse response2;
  response2.mutable_private_keys()->Add(CreatePrivateKey2(key_create_ts));
  EXPECT_CALL(mock_key_client_,
              ListActiveEncryptionKeysSync(EqualsProtoIgnoringTimeRange(
                  CreateBaseActiveKeysRequest(kKeyNamespace2))))
      .WillOnce(Return(response2));

  EXPECT_SUCCESS(key_fetcher_with_cache_->Run());

  auto key = key_fetcher_with_cache_->GetKey(kInputKeyId1);
  ASSERT_TRUE(key.Successful());
  EXPECT_THAT(key->creation_timestamp, key_create_ts.count());
}

TEST_F(OndemandKeyFetcherWithCacheActiveTest, PrefetchingActiveKeysFails) {
  ExpectOtelKeysetMetadataFetchingRequestMetricPush(
      1, KeyFetchingType::kPrefetch, kKeyNamespace1);
  ExpectOtelKeysetMetadataFetchingRequestMetricPush(
      1, KeyFetchingType::kPrefetch, kKeyNamespace2);
  ExpectOtelEncryptionKeyFetchingRequestMetricPush(
      1, KeyFetchingType::kPrefetch, kKeyNamespace1);
  ExpectOtelEncryptionKeyFetchingLatencyMetricPush(
      1, KeyFetchingType::kPrefetch, kKeyNamespace1);
  ExpectOtelEncryptionKeyFetchingErrorMetricPush(
      1, KeyFetchingType::kPrefetch, kKeyNamespace1,
      KeyFetchingErrorType::kGenericError);

  ExpectOtelEncryptionKeyFetchingRequestMetricPush(
      1, KeyFetchingType::kPrefetch, kKeyNamespace2);
  ExpectOtelEncryptionKeyFetchingLatencyMetricPush(
      1, KeyFetchingType::kPrefetch, kKeyNamespace2);
  ExpectOtelEncryptionKeyFetchingErrorMetricPush(
      1, KeyFetchingType::kPrefetch, kKeyNamespace2,
      KeyFetchingErrorType::kGenericError);

  GetKeysetMetadataResponse keyset_metadata_response;
  keyset_metadata_response.set_active_key_count(1);
  EXPECT_CALL(mock_key_client_, GetKeysetMetadataSync)
      .Times(2)
      .WillRepeatedly(Return(keyset_metadata_response));

  EXPECT_CALL(mock_key_client_,
              ListActiveEncryptionKeysSync(EqualsProtoIgnoringTimeRange(
                  CreateBaseActiveKeysRequest(kKeyNamespace1))))
      .WillOnce(Return(FailureExecutionResult(SC_UNKNOWN)));

  EXPECT_CALL(mock_key_client_,
              ListActiveEncryptionKeysSync(EqualsProtoIgnoringTimeRange(
                  CreateBaseActiveKeysRequest(kKeyNamespace2))))
      .WillOnce(Return(FailureExecutionResult(SC_UNKNOWN)));

  EXPECT_SUCCESS(key_fetcher_with_cache_->Run());

  // NOTE: On-demand fetch currently uses the old ListPrivateKeys API when
  // fetching by key ids.
  ExpectOtelEncryptionKeyCacheStatusMetricPush(
      1, kAllKeyNamespaces, KeyCacheStatus::kValidKeyCacheMiss);
  ExpectOtelEncryptionKeyFetchingRequestMetricPush(
      1, KeyFetchingType::kOnDemand, kAllKeyNamespaces);
  ExpectOtelEncryptionKeyFetchingLatencyMetricPush(
      1, KeyFetchingType::kOnDemand, kAllKeyNamespaces);
  ExpectOtelEncryptionKeyFetchingErrorMetricPush(
      1, KeyFetchingType::kOnDemand, kAllKeyNamespaces,
      KeyFetchingErrorType::kInvalidKeyId);

  ListPrivateKeysRequest expected_ondemand_request;
  for (const auto& endpoint : request_.key_endpoints()) {
    *expected_ondemand_request.add_key_endpoints() = endpoint;
  }
  expected_ondemand_request.add_key_ids(kInputKeyId1);

  EXPECT_CALL(mock_key_client_,
              ListPrivateKeysSync(EqualsProto(expected_ondemand_request)))
      .WillOnce(Return(FailureExecutionResult(SC_CPIO_KEY_NOT_FOUND)));

  EXPECT_THAT(key_fetcher_with_cache_->GetKey(kInputKeyId1),
              ResultIs(FailureExecutionResult(SC_CPIO_KEY_NOT_FOUND)));

  ExpectOtelEncryptionKeyCacheStatusMetricPush(
      1, kAllKeyNamespaces, KeyCacheStatus::kInvalidKeyCacheHit);
  ExpectOtelEncryptionKeyFetchingRequestMetricPush(
      0, KeyFetchingType::kOnDemand, kAllKeyNamespaces);

  EXPECT_CALL(mock_key_client_, ListPrivateKeysSync(_)).Times(0);
  EXPECT_CALL(mock_key_client_, ListActiveEncryptionKeysSync(_)).Times(0);

  EXPECT_THAT(key_fetcher_with_cache_->GetKey(kInputKeyId1),
              ResultIs(FailureExecutionResult(SC_CPIO_KEY_NOT_FOUND)));
}

TEST_F(OndemandKeyFetcherWithCacheActiveTest,
       PrefetchingActiveKeysPartialSuccess) {
  ExpectOtelKeysetMetadataFetchingRequestMetricPush(
      1, KeyFetchingType::kPrefetch, kKeyNamespace1);
  ExpectOtelKeysetMetadataFetchingRequestMetricPush(
      1, KeyFetchingType::kPrefetch, kKeyNamespace2);
  // Namespace1 Success
  ExpectOtelEncryptionKeyFetchingRequestMetricPush(
      1, KeyFetchingType::kPrefetch, kKeyNamespace1);
  ExpectOtelEncryptionKeyFetchingLatencyMetricPush(
      1, KeyFetchingType::kPrefetch, kKeyNamespace1);

  // Namespace2 Failure
  ExpectOtelEncryptionKeyFetchingRequestMetricPush(
      1, KeyFetchingType::kPrefetch, kKeyNamespace2);
  ExpectOtelEncryptionKeyFetchingLatencyMetricPush(
      1, KeyFetchingType::kPrefetch, kKeyNamespace2);
  ExpectOtelEncryptionKeyFetchingErrorMetricPush(
      1, KeyFetchingType::kPrefetch, kKeyNamespace2,
      KeyFetchingErrorType::kGenericError);

  GetKeysetMetadataResponse keyset_metadata_response;
  keyset_metadata_response.set_active_key_count(1);
  EXPECT_CALL(mock_key_client_, GetKeysetMetadataSync)
      .Times(2)
      .WillRepeatedly(Return(keyset_metadata_response));

  auto key_create_ts =
      duration_cast<nanoseconds>((system_clock::now()).time_since_epoch());
  ListActiveEncryptionKeysResponse response1;
  response1.mutable_private_keys()->Add(CreatePrivateKey1(key_create_ts));

  EXPECT_CALL(mock_key_client_,
              ListActiveEncryptionKeysSync(EqualsProtoIgnoringTimeRange(
                  CreateBaseActiveKeysRequest(kKeyNamespace1))))
      .WillOnce(Return(response1));

  EXPECT_CALL(mock_key_client_,
              ListActiveEncryptionKeysSync(EqualsProtoIgnoringTimeRange(
                  CreateBaseActiveKeysRequest(kKeyNamespace2))))
      .WillOnce(Return(FailureExecutionResult(SC_UNKNOWN)));

  EXPECT_SUCCESS(key_fetcher_with_cache_->Run());

  // Namespace1 is a Cache Hit
  ExpectOtelEncryptionKeyCacheStatusMetricPush(
      1, kAllKeyNamespaces, KeyCacheStatus::kValidKeyCacheHit);
  auto key = key_fetcher_with_cache_->GetKey(kInputKeyId1);
  ASSERT_TRUE(key.Successful());
  EXPECT_THAT(key->creation_timestamp, key_create_ts.count());

  // Namespace2 is a Cache Miss
  ExpectOtelEncryptionKeyCacheStatusMetricPush(
      1, kAllKeyNamespaces, KeyCacheStatus::kValidKeyCacheMiss);
  ExpectOtelEncryptionKeyFetchingRequestMetricPush(
      1, KeyFetchingType::kOnDemand, kAllKeyNamespaces);
  ExpectOtelEncryptionKeyFetchingLatencyMetricPush(
      1, KeyFetchingType::kOnDemand, kAllKeyNamespaces);
  ExpectOtelEncryptionKeyFetchingErrorMetricPush(
      1, KeyFetchingType::kOnDemand, kAllKeyNamespaces,
      KeyFetchingErrorType::kInvalidKeyId);

  ListPrivateKeysRequest expected_ondemand_request;
  for (const auto& endpoint : request_.key_endpoints()) {
    *expected_ondemand_request.add_key_endpoints() = endpoint;
  }
  expected_ondemand_request.add_key_ids(
      kInputKeyId2);  // Assuming key 2 would be in NS2

  EXPECT_CALL(mock_key_client_,
              ListPrivateKeysSync(EqualsProto(expected_ondemand_request)))
      .WillOnce(Return(FailureExecutionResult(SC_CPIO_KEY_NOT_FOUND)));

  EXPECT_THAT(key_fetcher_with_cache_->GetKey(kInputKeyId2),
              ResultIs(FailureExecutionResult(SC_CPIO_KEY_NOT_FOUND)));
}

// API Succeeds with Empty Key List
TEST_F(OndemandKeyFetcherWithCacheActiveTest,
       PrefetchingActiveKeysEmptyResponse) {
  ExpectOtelKeysetMetadataFetchingRequestMetricPush(
      1, KeyFetchingType::kPrefetch, kKeyNamespace1);
  ExpectOtelKeysetMetadataFetchingRequestMetricPush(
      1, KeyFetchingType::kPrefetch, kKeyNamespace2);
  ExpectOtelEncryptionKeyFetchingRequestMetricPush(
      1, KeyFetchingType::kPrefetch, kKeyNamespace1);
  ExpectOtelEncryptionKeyFetchingLatencyMetricPush(
      1, KeyFetchingType::kPrefetch, kKeyNamespace1);
  ExpectOtelEncryptionKeyFetchingRequestMetricPush(
      1, KeyFetchingType::kPrefetch, kKeyNamespace2);
  ExpectOtelEncryptionKeyFetchingLatencyMetricPush(
      1, KeyFetchingType::kPrefetch, kKeyNamespace2);
  ExpectOtelEncryptionKeyFetchingErrorMetricPush(
      1, KeyFetchingType::kPrefetch, kKeyNamespace1,
      KeyFetchingErrorType::kGenericError);
  ExpectOtelEncryptionKeyFetchingErrorMetricPush(
      1, KeyFetchingType::kPrefetch, kKeyNamespace2,
      KeyFetchingErrorType::kGenericError);

  GetKeysetMetadataResponse keyset_metadata_response;
  keyset_metadata_response.set_active_key_count(1);
  EXPECT_CALL(mock_key_client_, GetKeysetMetadataSync)
      .Times(2)
      .WillRepeatedly(Return(keyset_metadata_response));

  EXPECT_CALL(mock_key_client_,
              ListActiveEncryptionKeysSync(EqualsProtoIgnoringTimeRange(
                  CreateBaseActiveKeysRequest(kKeyNamespace1))))
      .WillOnce(Return(ListActiveEncryptionKeysResponse()));

  EXPECT_CALL(mock_key_client_,
              ListActiveEncryptionKeysSync(EqualsProtoIgnoringTimeRange(
                  CreateBaseActiveKeysRequest(kKeyNamespace2))))
      .WillOnce(Return(ListActiveEncryptionKeysResponse()));

  EXPECT_SUCCESS(key_fetcher_with_cache_->Run());

  // Check key - Cache Miss, triggers on-demand
  ExpectOtelEncryptionKeyCacheStatusMetricPush(
      1, kAllKeyNamespaces, KeyCacheStatus::kValidKeyCacheMiss);
  ExpectOtelEncryptionKeyFetchingRequestMetricPush(
      1, KeyFetchingType::kOnDemand, kAllKeyNamespaces);
  ExpectOtelEncryptionKeyFetchingLatencyMetricPush(
      1, KeyFetchingType::kOnDemand, kAllKeyNamespaces);
  ExpectOtelEncryptionKeyFetchingErrorMetricPush(
      1, KeyFetchingType::kOnDemand, kAllKeyNamespaces,
      KeyFetchingErrorType::kInvalidKeyId);

  ListPrivateKeysRequest expected_ondemand_request;
  for (const auto& endpoint : request_.key_endpoints()) {
    *expected_ondemand_request.add_key_endpoints() = endpoint;
  }
  expected_ondemand_request.add_key_ids(kInputKeyId1);

  EXPECT_CALL(mock_key_client_,
              ListPrivateKeysSync(EqualsProto(expected_ondemand_request)))
      .WillOnce(Return(FailureExecutionResult(SC_CPIO_KEY_NOT_FOUND)));

  EXPECT_THAT(key_fetcher_with_cache_->GetKey(kInputKeyId1),
              ResultIs(FailureExecutionResult(SC_CPIO_KEY_NOT_FOUND)));
}

TEST_F(OndemandKeyFetcherWithCacheTest, PrefetchingFallbackOldListActiveKeys) {
  ExpectOtelKeysetMetadataFetchingRequestMetricPush(
      1, KeyFetchingType::kPrefetch, kKeyNamespace1);
  ExpectOtelEncryptionKeyFetchingRequestMetricPush(
      1, KeyFetchingType::kPrefetch, kKeyNamespace1);
  ExpectOtelEncryptionKeyFetchingLatencyMetricPush(
      1, KeyFetchingType::kPrefetch, kKeyNamespace1);
  ExpectOtelEncryptionKeyCacheStatusMetricPush(
      1, kKeyNamespace1, KeyCacheStatus::kValidKeyCacheHit);
  ExpectOtelEncryptionKeyFetchingErrorMetricPush(0);

  seconds max_age = std::chrono::seconds(60 * 60 * 24 * 7);  // 1 week

  KeyFetcherOptions key_fetcher_options{
      .prefetch_keys = true,
      .prefetch_retry = false,
      .max_prefetch_wait_time_millis = 1,
      .prefetch_keys_max_age = max_age,
  };

  auto key_service_options = CreateKeyServiceOptions();
  key_service_options.mutable_key_namespace()->Clear();
  key_service_options.add_key_namespace(kKeyNamespace1);
  OndemandKeyFetcherWithCache prefetching_key_fetcher_with_cache(
      async_executor_, mock_key_client_, mock_metric_client_,
      key_service_options, key_fetcher_options);

  GetKeysetMetadataResponse keyset_metadata_response;
  keyset_metadata_response.set_active_key_count(1);
  EXPECT_CALL(mock_key_client_, GetKeysetMetadataSync)
      .WillOnce(Return(keyset_metadata_response));

  ListActiveEncryptionKeysRequest expected_request =
      CreateBaseActiveKeysRequest(kKeyNamespace1);
  auto key_create_ts =
      duration_cast<nanoseconds>((system_clock::now()).time_since_epoch());
  ListActiveEncryptionKeysResponse response;
  response.mutable_private_keys()->Add(CreatePrivateKey1(key_create_ts));
  EXPECT_CALL(mock_key_client_,
              ListActiveEncryptionKeysSync(
                  EqualsProtoIgnoringTimeRange(expected_request)))
      .WillOnce(Return(response));

  EXPECT_SUCCESS(prefetching_key_fetcher_with_cache.Init());
  EXPECT_SUCCESS(prefetching_key_fetcher_with_cache.Run());

  auto key = prefetching_key_fetcher_with_cache.GetKey(kInputKeyId1);
  EXPECT_THAT(key->private_key, kPrivateKey);

  EXPECT_SUCCESS(prefetching_key_fetcher_with_cache.Stop());
}

TEST_F(OndemandKeyFetcherWithCacheTest, PrefetchingWithOldAndNewSystem) {
  ExpectOtelKeysetMetadataFetchingRequestMetricPush(
      1, KeyFetchingType::kPrefetch, kKeyNamespace1);
  ExpectOtelKeysetMetadataFetchingRequestMetricPush(
      1, KeyFetchingType::kPrefetch, kKeyNamespace2);
  ExpectOtelEncryptionKeyFetchingRequestMetricPush(
      1, KeyFetchingType::kPrefetch, kAllKeyNamespaces);
  ExpectOtelEncryptionKeyFetchingLatencyMetricPush(
      1, KeyFetchingType::kPrefetch, kAllKeyNamespaces);
  ExpectOtelEncryptionKeyFetchingRequestMetricPush(
      1, KeyFetchingType::kPrefetch, kKeyNamespace2);
  ExpectOtelEncryptionKeyFetchingLatencyMetricPush(
      1, KeyFetchingType::kPrefetch, kKeyNamespace2);
  ExpectOtelEncryptionKeyCacheStatusMetricPush(
      1, kAllKeyNamespaces, KeyCacheStatus::kValidKeyCacheHit);
  ExpectOtelEncryptionKeyAgeInDaysMetricPush(1, kKeyNamespace1, 0,
                                             KeyFetchingType::kPrefetch);
  ExpectOtelEncryptionKeyFetchingErrorMetricPush(0);

  KeyFetcherOptions key_fetcher_options{
      .prefetch_keys = true,
      .prefetch_retry = false,
      .max_prefetch_wait_time_millis = 1,
  };

  EncryptionKeyPrefetchConfig::KeysetPrefetchConfig config1;
  config1.add_key_ids(kInputKeyId1);
  key_fetcher_options.encryption_key_prefetch_config_map[kKeyNamespace1] =
      config1;

  auto key_service_options = CreateKeyServiceOptions();
  OndemandKeyFetcherWithCache prefetching_key_fetcher_with_cache(
      async_executor_, mock_key_client_, mock_metric_client_,
      key_service_options, key_fetcher_options);

  GetKeysetMetadataResponse keyset_metadata_response;
  keyset_metadata_response.set_active_key_count(1);
  EXPECT_CALL(mock_key_client_, GetKeysetMetadataSync)
      .Times(2)
      .WillRepeatedly(Return(keyset_metadata_response));

  // Prefetching by key ID does not restrict the request to the keyset.
  ListPrivateKeysRequest expected_request1 = request_;
  expected_request1.add_key_ids(kInputKeyId1);
  auto key_create_ts =
      duration_cast<nanoseconds>((system_clock::now()).time_since_epoch());
  ListPrivateKeysResponse response1;
  response1.mutable_private_keys()->Add(CreatePrivateKey1(key_create_ts));
  EXPECT_CALL(mock_key_client_,
              ListPrivateKeysSync(EqualsProto(expected_request1)))
      .WillOnce(Return(response1));

  ListActiveEncryptionKeysRequest expected_request2 =
      CreateBaseActiveKeysRequest(kKeyNamespace2);
  ListActiveEncryptionKeysResponse response2;
  response2.mutable_private_keys()->Add(CreatePrivateKey2(key_create_ts));
  EXPECT_CALL(mock_key_client_,
              ListActiveEncryptionKeysSync(
                  EqualsProtoIgnoringTimeRange(expected_request2)))
      .WillOnce(Return(response2));

  EXPECT_SUCCESS(prefetching_key_fetcher_with_cache.Init());
  EXPECT_SUCCESS(prefetching_key_fetcher_with_cache.Run());

  auto key = prefetching_key_fetcher_with_cache.GetKey(kInputKeyId1);
  EXPECT_THAT(key->private_key, kPrivateKey);

  EXPECT_SUCCESS(prefetching_key_fetcher_with_cache.Stop());
}

TEST_F(OndemandKeyFetcherWithCacheTest,
       PrefetchListingKeysFailsNoRetryNewConfig) {
  ExpectOtelKeysetMetadataFetchingRequestMetricPush(
      1, KeyFetchingType::kPrefetch, kKeyNamespace1);
  ExpectOtelEncryptionKeyFetchingRequestMetricPush(
      1, KeyFetchingType::kPrefetch, kKeyNamespace1);
  ExpectOtelEncryptionKeyFetchingLatencyMetricPush(
      1, KeyFetchingType::kPrefetch, kKeyNamespace1);
  ExpectOtelEncryptionKeyFetchingErrorMetricPush(
      1, KeyFetchingType::kPrefetch, kKeyNamespace1,
      KeyFetchingErrorType::kGenericError);

  seconds max_age_seconds(5);
  // Make a new KeyFetcher with the proper settings
  auto key_service_options = CreateKeyServiceOptions();
  key_service_options.mutable_key_namespace()->Clear();
  key_service_options.add_key_namespace(kKeyNamespace1);

  KeyFetcherOptions key_fetcher_options{
      .prefetch_keys = true,
      .prefetch_retry = false,
      .max_prefetch_wait_time_millis = 1,
      .prefetch_keys_max_age = max_age_seconds};

  EncryptionKeyPrefetchConfig::KeysetPrefetchConfig config1;
  config1.mutable_prefetch_duration()->set_seconds(max_age_seconds.count());

  key_fetcher_options.encryption_key_prefetch_config_map[kKeyNamespace1] =
      config1;

  OndemandKeyFetcherWithCache prefetching_key_fetcher_with_cache(
      async_executor_, mock_key_client_, mock_metric_client_,
      key_service_options, key_fetcher_options);

  GetKeysetMetadataResponse keyset_metadata_response;
  keyset_metadata_response.set_active_key_count(1);
  EXPECT_CALL(mock_key_client_, GetKeysetMetadataSync)
      .WillOnce(Return(keyset_metadata_response));

  ListActiveEncryptionKeysRequest expected_request =
      CreateBaseActiveKeysRequest(kKeyNamespace1);
  EXPECT_CALL(mock_key_client_,
              ListActiveEncryptionKeysSync(
                  EqualsProtoIgnoringTimeRange(expected_request)))
      .WillOnce(Return(FailureExecutionResult(SC_UNKNOWN)));

  EXPECT_SUCCESS(prefetching_key_fetcher_with_cache.Init());
  EXPECT_SUCCESS(prefetching_key_fetcher_with_cache.Run());
  prefetching_key_fetcher_with_cache.Stop();
}

TEST_F(OndemandKeyFetcherWithCacheTest,
       PrefetchListingKeysFailsWithRetryNewConfig) {
  ExpectOtelKeysetMetadataFetchingRequestMetricPush(
      1, KeyFetchingType::kPrefetch, kKeyNamespace1);
  ExpectOtelEncryptionKeyFetchingRequestMetricPush(
      1, KeyFetchingType::kPrefetch, kKeyNamespace1);
  ExpectOtelEncryptionKeyFetchingLatencyMetricPush(
      1, KeyFetchingType::kPrefetch, kKeyNamespace1);
  ExpectOtelEncryptionKeyFetchingErrorMetricPush(
      1, KeyFetchingType::kPrefetch, kKeyNamespace1,
      KeyFetchingErrorType::kGenericError);
  ExpectOtelEncryptionKeyFetchingRequestMetricPush(
      1, KeyFetchingType::kPrefetchRetry, kKeyNamespace1);
  ExpectOtelEncryptionKeyFetchingLatencyMetricPush(
      1, KeyFetchingType::kPrefetchRetry, kKeyNamespace1);
  ExpectOtelEncryptionKeyFetchingErrorMetricPush(
      1, KeyFetchingType::kPrefetchRetry, kKeyNamespace1,
      KeyFetchingErrorType::kGenericError);

  seconds max_age_seconds(5);
  // Make a new KeyFetcher with the proper settings
  auto key_service_options = CreateKeyServiceOptions();
  key_service_options.mutable_key_namespace()->Clear();
  key_service_options.add_key_namespace(kKeyNamespace1);

  KeyFetcherOptions key_fetcher_options{
      .prefetch_keys = true,
      .prefetch_retry = true,
      .max_prefetch_wait_time_millis = 1,
      .prefetch_keys_max_age = max_age_seconds};

  EncryptionKeyPrefetchConfig::KeysetPrefetchConfig config1;
  config1.mutable_prefetch_duration()->set_seconds(max_age_seconds.count());

  key_fetcher_options.encryption_key_prefetch_config_map[kKeyNamespace1] =
      config1;
  OndemandKeyFetcherWithCache prefetching_key_fetcher_with_cache(
      async_executor_, mock_key_client_, mock_metric_client_,
      key_service_options, key_fetcher_options);

  GetKeysetMetadataResponse keyset_metadata_response;
  keyset_metadata_response.set_active_key_count(1);
  EXPECT_CALL(mock_key_client_, GetKeysetMetadataSync)
      .WillOnce(Return(keyset_metadata_response));

  ListActiveEncryptionKeysRequest expected_request =
      CreateBaseActiveKeysRequest(kKeyNamespace1);
  EXPECT_CALL(mock_key_client_,
              ListActiveEncryptionKeysSync(
                  EqualsProtoIgnoringTimeRange(expected_request)))
      .WillOnce(Return(FailureExecutionResult(SC_UNKNOWN)))
      .WillOnce(Return(FailureExecutionResult(SC_UNKNOWN)));

  EXPECT_SUCCESS(prefetching_key_fetcher_with_cache.Init());
  EXPECT_SUCCESS(prefetching_key_fetcher_with_cache.Run());
  prefetching_key_fetcher_with_cache.Stop();
}

TEST_F(OndemandKeyFetcherWithCacheTest,
       AutoRefreshKeysSuccessfullyWhenFlagEnabled) {
  ExpectOtelKeysetMetadataFetchingRequestMetricPush(
      1, KeyFetchingType::kAutoRefresh, kKeyNamespace1);
  ExpectOtelEncryptionKeyFetchingRequestMetricPush(
      -1, KeyFetchingType::kAutoRefresh, kKeyNamespace1);
  ExpectOtelEncryptionKeyFetchingLatencyMetricPush(
      -1, KeyFetchingType::kAutoRefresh, kKeyNamespace1);
  ExpectOtelEncryptionKeyFetchingErrorMetricPush(0);
  ExpectOtelEncryptionKeyCacheStatusMetricPush(
      1, kKeyNamespace1, KeyCacheStatus::kValidKeyCacheHit);

  auto key_service_options = CreateKeyServiceOptions();
  key_service_options.mutable_key_namespace()->Clear();
  key_service_options.add_key_namespace(kKeyNamespace1);

  KeyFetcherOptions key_fetcher_options{
      .encryption_key_enable_auto_refresh = true,
      .encryption_key_auto_refresh_time_duration = std::chrono::seconds(1),
  };
  OndemandKeyFetcherWithCache key_fetcher_with_auto_refresh(
      async_executor_, mock_key_client_, mock_metric_client_,
      key_service_options, key_fetcher_options, /*metric_namespace=*/"");

  GetKeysetMetadataResponse keyset_metadata_response;
  keyset_metadata_response.set_active_key_count(1);
  EXPECT_CALL(mock_key_client_, GetKeysetMetadataSync)
      .WillOnce(Return(keyset_metadata_response));

  absl::Notification notification;
  auto key_create_ts =
      duration_cast<nanoseconds>((system_clock::now()).time_since_epoch()) -
      hours(24);
  ListActiveEncryptionKeysResponse response;
  response.mutable_private_keys()->Add(CreatePrivateKey1(key_create_ts));
  ListActiveEncryptionKeysRequest expected_request =
      CreateBaseActiveKeysRequest(kKeyNamespace1);
  EXPECT_CALL(mock_key_client_,
              ListActiveEncryptionKeysSync(
                  EqualsProtoIgnoringTimeRange(expected_request)))
      .WillRepeatedly([response, &notification](const auto&) {
        if (!notification.HasBeenNotified()) {
          notification.Notify();
        }
        return response;
      });

  EXPECT_SUCCESS(key_fetcher_with_auto_refresh.Init());
  EXPECT_SUCCESS(key_fetcher_with_auto_refresh.Run());

  EXPECT_TRUE(notification.WaitForNotificationWithTimeout(absl::Seconds(5)));
  // Allow the background thread to finish CacheValidKey() after RPC returns.
  sleep_for(std::chrono::milliseconds(500));

  auto key = key_fetcher_with_auto_refresh.GetKey(kInputKeyId1);
  ASSERT_TRUE(key.Successful());
  EXPECT_THAT(key->creation_timestamp, key_create_ts.count());
  EXPECT_THAT(key->private_key, kPrivateKey);
  EXPECT_THAT(key->public_key, kPublicKey);

  EXPECT_SUCCESS(key_fetcher_with_auto_refresh.Stop());
}

TEST_F(OndemandKeyFetcherWithCacheTest,
       AutoRefreshKeysHandlesFailureGracefully) {
  ExpectOtelKeysetMetadataFetchingRequestMetricPush(
      1, KeyFetchingType::kAutoRefresh, kKeyNamespace1);
  ExpectOtelEncryptionKeyFetchingRequestMetricPush(
      1, KeyFetchingType::kAutoRefresh, kKeyNamespace1);
  ExpectOtelEncryptionKeyFetchingLatencyMetricPush(
      1, KeyFetchingType::kAutoRefresh, kKeyNamespace1);
  ExpectOtelEncryptionKeyFetchingErrorMetricPush(
      1, KeyFetchingType::kAutoRefresh, kKeyNamespace1,
      KeyFetchingErrorType::kGenericError);

  auto key_service_options = CreateKeyServiceOptions();
  key_service_options.mutable_key_namespace()->Clear();
  key_service_options.add_key_namespace(kKeyNamespace1);

  KeyFetcherOptions key_fetcher_options{
      .encryption_key_enable_auto_refresh = true,
      .encryption_key_auto_refresh_time_duration = std::chrono::seconds(1),
  };
  OndemandKeyFetcherWithCache key_fetcher_with_auto_refresh(
      async_executor_, mock_key_client_, mock_metric_client_,
      key_service_options, key_fetcher_options, /*metric_namespace=*/"");

  GetKeysetMetadataResponse keyset_metadata_response;
  keyset_metadata_response.set_active_key_count(1);
  EXPECT_CALL(mock_key_client_, GetKeysetMetadataSync)
      .WillOnce(Return(keyset_metadata_response));

  absl::Notification notification;
  ListActiveEncryptionKeysRequest expected_request =
      CreateBaseActiveKeysRequest(kKeyNamespace1);
  EXPECT_CALL(mock_key_client_,
              ListActiveEncryptionKeysSync(
                  EqualsProtoIgnoringTimeRange(expected_request)))
      .WillOnce([&notification](const auto&) {
        if (!notification.HasBeenNotified()) {
          notification.Notify();
        }
        return FailureExecutionResult(SC_UNKNOWN);
      });

  EXPECT_SUCCESS(key_fetcher_with_auto_refresh.Init());
  EXPECT_SUCCESS(key_fetcher_with_auto_refresh.Run());

  EXPECT_TRUE(notification.WaitForNotificationWithTimeout(absl::Seconds(5)));

  EXPECT_SUCCESS(key_fetcher_with_auto_refresh.Stop());
}

TEST_F(OndemandKeyFetcherWithCacheTest,
       AutoRefreshKeysetMetadataFailurePushesErrorMetric) {
  ExpectOtelKeysetMetadataFetchingRequestMetricPush(
      1, KeyFetchingType::kAutoRefresh, kKeyNamespace1);
  ExpectOtelKeysetMetadataFetchingErrorMetricPush(
      1, KeyFetchingType::kAutoRefresh, kKeyNamespace1,
      KeyFetchingErrorType::kGenericError);
  ExpectOtelEncryptionKeyFetchingRequestMetricPush(
      1, KeyFetchingType::kAutoRefresh, kKeyNamespace1);
  ExpectOtelEncryptionKeyFetchingLatencyMetricPush(
      1, KeyFetchingType::kAutoRefresh, kKeyNamespace1);

  auto key_service_options = CreateKeyServiceOptions();
  key_service_options.mutable_key_namespace()->Clear();
  key_service_options.add_key_namespace(kKeyNamespace1);

  KeyFetcherOptions key_fetcher_options{
      .encryption_key_enable_auto_refresh = true,
      .encryption_key_auto_refresh_time_duration = std::chrono::seconds(1),
  };
  OndemandKeyFetcherWithCache key_fetcher_with_auto_refresh(
      async_executor_, mock_key_client_, mock_metric_client_,
      key_service_options, key_fetcher_options, /*metric_namespace=*/"");

  EXPECT_CALL(mock_key_client_, GetKeysetMetadataSync)
      .WillOnce(Return(FailureExecutionResult(SC_UNKNOWN)));

  absl::Notification notification;
  ListActiveEncryptionKeysRequest expected_request =
      CreateBaseActiveKeysRequest(kKeyNamespace1);
  auto key_create_ts =
      duration_cast<nanoseconds>((system_clock::now()).time_since_epoch());
  ListActiveEncryptionKeysResponse response;
  response.mutable_private_keys()->Add(CreatePrivateKey1(key_create_ts));
  EXPECT_CALL(mock_key_client_,
              ListActiveEncryptionKeysSync(
                  EqualsProtoIgnoringTimeRange(expected_request)))
      .WillOnce([response, &notification](const auto&) {
        if (!notification.HasBeenNotified()) {
          notification.Notify();
        }
        return response;
      });

  EXPECT_SUCCESS(key_fetcher_with_auto_refresh.Init());
  EXPECT_SUCCESS(key_fetcher_with_auto_refresh.Run());

  EXPECT_TRUE(notification.WaitForNotificationWithTimeout(absl::Seconds(5)));

  EXPECT_SUCCESS(key_fetcher_with_auto_refresh.Stop());
}

TEST_F(OndemandKeyFetcherWithCacheTest,
       AutoRefreshKeysPushesErrorMetricOnActiveKeyCountMismatch) {
  ExpectOtelKeysetMetadataFetchingRequestMetricPush(
      1, KeyFetchingType::kAutoRefresh, kKeyNamespace1);
  ExpectOtelEncryptionKeyFetchingRequestMetricPush(
      1, KeyFetchingType::kAutoRefresh, kKeyNamespace1);
  ExpectOtelEncryptionKeyFetchingLatencyMetricPush(
      1, KeyFetchingType::kAutoRefresh, kKeyNamespace1);
  ExpectOtelEncryptionKeyFetchingErrorMetricPush(
      1, KeyFetchingType::kAutoRefresh, kKeyNamespace1,
      KeyFetchingErrorType::kActiveKeyCountMismatch);

  auto key_service_options = CreateKeyServiceOptions();
  key_service_options.mutable_key_namespace()->Clear();
  key_service_options.add_key_namespace(kKeyNamespace1);

  KeyFetcherOptions key_fetcher_options{
      .encryption_key_enable_auto_refresh = true,
      .encryption_key_auto_refresh_time_duration = std::chrono::seconds(1),
  };
  OndemandKeyFetcherWithCache key_fetcher_with_auto_refresh(
      async_executor_, mock_key_client_, mock_metric_client_,
      key_service_options, key_fetcher_options, /*metric_namespace=*/"");

  GetKeysetMetadataResponse keyset_metadata_response;
  keyset_metadata_response.set_active_key_count(2);
  EXPECT_CALL(mock_key_client_, GetKeysetMetadataSync)
      .WillOnce(Return(keyset_metadata_response));

  absl::Notification notification;
  auto key_create_ts =
      duration_cast<nanoseconds>((system_clock::now()).time_since_epoch()) -
      hours(24);
  ListActiveEncryptionKeysResponse response;
  response.mutable_private_keys()->Add(CreatePrivateKey1(key_create_ts));
  ListActiveEncryptionKeysRequest expected_request =
      CreateBaseActiveKeysRequest(kKeyNamespace1);
  EXPECT_CALL(mock_key_client_,
              ListActiveEncryptionKeysSync(
                  EqualsProtoIgnoringTimeRange(expected_request)))
      .WillOnce([response, &notification](const auto&) {
        if (!notification.HasBeenNotified()) {
          notification.Notify();
        }
        return response;
      });

  EXPECT_SUCCESS(key_fetcher_with_auto_refresh.Init());
  EXPECT_SUCCESS(key_fetcher_with_auto_refresh.Run());

  EXPECT_TRUE(notification.WaitForNotificationWithTimeout(absl::Seconds(5)));

  EXPECT_SUCCESS(key_fetcher_with_auto_refresh.Stop());
}

TEST_F(OndemandKeyFetcherWithCacheTest,
       AutoRefreshKeysPushesErrorMetricWhenKeyNotActiveAtCheckTime) {
  ExpectOtelKeysetMetadataFetchingRequestMetricPush(
      1, KeyFetchingType::kAutoRefresh, kKeyNamespace1);
  ExpectOtelEncryptionKeyFetchingRequestMetricPush(
      1, KeyFetchingType::kAutoRefresh, kKeyNamespace1);
  ExpectOtelEncryptionKeyFetchingLatencyMetricPush(
      1, KeyFetchingType::kAutoRefresh, kKeyNamespace1);
  ExpectOtelEncryptionKeyFetchingErrorMetricPush(
      1, KeyFetchingType::kAutoRefresh, kKeyNamespace1,
      KeyFetchingErrorType::kActiveKeyCountMismatch);

  auto key_service_options = CreateKeyServiceOptions();
  key_service_options.mutable_key_namespace()->Clear();
  key_service_options.add_key_namespace(kKeyNamespace1);

  KeyFetcherOptions key_fetcher_options{
      .encryption_key_enable_auto_refresh = true,
      .encryption_key_auto_refresh_time_duration = std::chrono::seconds(1),
  };
  OndemandKeyFetcherWithCache key_fetcher_with_auto_refresh(
      async_executor_, mock_key_client_, mock_metric_client_,
      key_service_options, key_fetcher_options, /*metric_namespace=*/"");

  GetKeysetMetadataResponse keyset_metadata_response;
  keyset_metadata_response.set_active_key_count(1);
  EXPECT_CALL(mock_key_client_, GetKeysetMetadataSync)
      .WillOnce(Return(keyset_metadata_response));

  absl::Notification notification;
  // Key activated at `now + 48h` is after `active_key_check_time` (now + 24h),
  // so it is not active at `active_key_check_time`.
  auto key_create_ts =
      duration_cast<nanoseconds>((system_clock::now()).time_since_epoch()) +
      hours(48);
  ListActiveEncryptionKeysResponse response;
  response.mutable_private_keys()->Add(CreatePrivateKey1(key_create_ts));
  ListActiveEncryptionKeysRequest expected_request =
      CreateBaseActiveKeysRequest(kKeyNamespace1);
  EXPECT_CALL(mock_key_client_,
              ListActiveEncryptionKeysSync(
                  EqualsProtoIgnoringTimeRange(expected_request)))
      .WillOnce([response, &notification](const auto&) {
        if (!notification.HasBeenNotified()) {
          notification.Notify();
        }
        return response;
      });

  EXPECT_SUCCESS(key_fetcher_with_auto_refresh.Init());
  EXPECT_SUCCESS(key_fetcher_with_auto_refresh.Run());

  EXPECT_TRUE(notification.WaitForNotificationWithTimeout(absl::Seconds(5)));

  EXPECT_SUCCESS(key_fetcher_with_auto_refresh.Stop());
}

TEST_F(OndemandKeyFetcherWithCacheTest,
       IncrementalPrefetchKeysSuccessfullyWhenFlagEnabled) {
  ExpectOtelEncryptionKeyFetchingRequestMetricPush(
      -1, KeyFetchingType::kIncrementalPrefetch, kKeyNamespace1);
  ExpectOtelEncryptionKeyFetchingLatencyMetricPush(
      -1, KeyFetchingType::kIncrementalPrefetch, kKeyNamespace1);
  ExpectOtelEncryptionKeyFetchingErrorMetricPush(0);
  ExpectOtelEncryptionKeyCacheStatusMetricPush(
      1, kKeyNamespace1, KeyCacheStatus::kValidKeyCacheHit);

  auto key_service_options = CreateKeyServiceOptions();
  key_service_options.mutable_key_namespace()->Clear();
  key_service_options.add_key_namespace(kKeyNamespace1);

  EncryptionKeyPrefetchConfig::KeysetPrefetchConfig config;
  *config.mutable_incremental_prefetch_step_duration() =
      TimeUtil::SecondsToDuration(7 * 24 * 60 * 60);
  *config.mutable_incremental_prefetch_total_duration() =
      TimeUtil::SecondsToDuration(30 * 24 * 60 * 60);
  KeyFetcherOptions key_fetcher_options{
      .encryption_key_prefetch_config_map = {{kKeyNamespace1, config}},
      .encryption_key_enable_incremental_prefetch = true,
      .encryption_key_incremental_prefetch_time_duration =
          std::chrono::seconds(1),
  };
  OndemandKeyFetcherWithCache key_fetcher_with_incremental_prefetch(
      async_executor_, mock_key_client_, mock_metric_client_,
      key_service_options, key_fetcher_options, /*metric_namespace=*/"");

  absl::Notification notification;
  auto key_create_ts =
      duration_cast<nanoseconds>((system_clock::now()).time_since_epoch());
  ListActiveEncryptionKeysResponse response;
  response.mutable_private_keys()->Add(CreatePrivateKey1(key_create_ts));
  ListActiveEncryptionKeysRequest expected_request =
      CreateBaseActiveKeysRequest(kKeyNamespace1);
  EXPECT_CALL(mock_key_client_,
              ListActiveEncryptionKeysSync(
                  EqualsProtoIgnoringTimeRange(expected_request)))
      .WillRepeatedly([response, &notification](const auto&) {
        if (!notification.HasBeenNotified()) {
          notification.Notify();
        }
        return response;
      });

  EXPECT_SUCCESS(key_fetcher_with_incremental_prefetch.Init());
  EXPECT_SUCCESS(key_fetcher_with_incremental_prefetch.Run());

  EXPECT_TRUE(notification.WaitForNotificationWithTimeout(absl::Seconds(5)));
  // Allow the background thread to finish CacheValidKey() after RPC returns.
  sleep_for(std::chrono::milliseconds(1000));

  auto key = key_fetcher_with_incremental_prefetch.GetKey(kInputKeyId1);
  ASSERT_TRUE(key.Successful());
  EXPECT_THAT(key->creation_timestamp, key_create_ts.count());
  EXPECT_THAT(key->private_key, kPrivateKey);
  EXPECT_THAT(key->public_key, kPublicKey);

  EXPECT_SUCCESS(key_fetcher_with_incremental_prefetch.Stop());
}

TEST_F(OndemandKeyFetcherWithCacheTest,
       IncrementalPrefetchKeysSkipsUnconfiguredKeyset) {
  auto key_service_options = CreateKeyServiceOptions();
  key_service_options.mutable_key_namespace()->Clear();
  key_service_options.add_key_namespace(kKeyNamespace1);
  key_service_options.add_key_namespace(kKeyNamespace2);

  EncryptionKeyPrefetchConfig::KeysetPrefetchConfig config2;
  *config2.mutable_incremental_prefetch_step_duration() =
      TimeUtil::SecondsToDuration(7 * 24 * 60 * 60);
  *config2.mutable_incremental_prefetch_total_duration() =
      TimeUtil::SecondsToDuration(30 * 24 * 60 * 60);

  KeyFetcherOptions key_fetcher_options{
      .encryption_key_prefetch_config_map =
          {
              {kKeyNamespace2, config2},
          },
      .encryption_key_enable_incremental_prefetch = true,
      .encryption_key_incremental_prefetch_time_duration =
          std::chrono::seconds(1),
  };
  OndemandKeyFetcherWithCache key_fetcher_with_incremental_prefetch(
      async_executor_, mock_key_client_, mock_metric_client_,
      key_service_options, key_fetcher_options, /*metric_namespace=*/"");

  absl::Notification notification;
  ListActiveEncryptionKeysResponse response;
  EXPECT_CALL(mock_key_client_,
              ListActiveEncryptionKeysSync(EqualsProtoIgnoringTimeRange(
                  CreateBaseActiveKeysRequest(kKeyNamespace1))))
      .Times(0);
  EXPECT_CALL(mock_key_client_,
              ListActiveEncryptionKeysSync(EqualsProtoIgnoringTimeRange(
                  CreateBaseActiveKeysRequest(kKeyNamespace2))))
      .WillRepeatedly([response, &notification](const auto&) {
        if (!notification.HasBeenNotified()) {
          notification.Notify();
        }
        return response;
      });

  EXPECT_SUCCESS(key_fetcher_with_incremental_prefetch.Init());
  EXPECT_SUCCESS(key_fetcher_with_incremental_prefetch.Run());

  EXPECT_TRUE(notification.WaitForNotificationWithTimeout(absl::Seconds(5)));

  EXPECT_SUCCESS(key_fetcher_with_incremental_prefetch.Stop());
}

TEST_F(OndemandKeyFetcherWithCacheTest,
       IncrementalPrefetchKeysUsesKeysetIncrementalPrefetchConfig) {
  ExpectOtelEncryptionKeyFetchingRequestMetricPush(
      -1, KeyFetchingType::kIncrementalPrefetch, kKeyNamespace1);
  ExpectOtelEncryptionKeyFetchingLatencyMetricPush(
      -1, KeyFetchingType::kIncrementalPrefetch, kKeyNamespace1);
  ExpectOtelEncryptionKeyFetchingErrorMetricPush(0);

  auto key_service_options = CreateKeyServiceOptions();
  key_service_options.mutable_key_namespace()->Clear();
  key_service_options.add_key_namespace(kKeyNamespace1);

  std::chrono::seconds custom_lookback =
      std::chrono::seconds(7 * 24 * 60 * 60);  // 7 days
  std::chrono::seconds custom_max_lookback =
      std::chrono::seconds(30 * 24 * 60 * 60);  // 30 days

  EncryptionKeyPrefetchConfig::KeysetPrefetchConfig config;
  *config.mutable_incremental_prefetch_step_duration() =
      TimeUtil::SecondsToDuration(custom_lookback.count());
  *config.mutable_incremental_prefetch_total_duration() =
      TimeUtil::SecondsToDuration(custom_max_lookback.count());

  KeyFetcherOptions key_fetcher_options{
      .encryption_key_prefetch_config_map =
          {
              {kKeyNamespace1, config},
          },
      .encryption_key_enable_incremental_prefetch = true,
      .encryption_key_incremental_prefetch_time_duration =
          std::chrono::seconds(1),
  };
  OndemandKeyFetcherWithCache key_fetcher_with_incremental_prefetch(
      async_executor_, mock_key_client_, mock_metric_client_,
      key_service_options, key_fetcher_options, /*metric_namespace=*/"");

  absl::Notification notification;
  ListActiveEncryptionKeysResponse response;
  ListActiveEncryptionKeysRequest captured_request;
  EXPECT_CALL(mock_key_client_,
              ListActiveEncryptionKeysSync(EqualsProtoIgnoringTimeRange(
                  CreateBaseActiveKeysRequest(kKeyNamespace1))))
      .WillRepeatedly(
          [response, &notification, &captured_request](const auto& request) {
            if (!notification.HasBeenNotified()) {
              captured_request = request;
              notification.Notify();
            }
            return response;
          });

  EXPECT_SUCCESS(key_fetcher_with_incremental_prefetch.Init());
  EXPECT_SUCCESS(key_fetcher_with_incremental_prefetch.Run());

  EXPECT_TRUE(notification.WaitForNotificationWithTimeout(absl::Seconds(5)));

  EXPECT_SUCCESS(key_fetcher_with_incremental_prefetch.Stop());

  ASSERT_TRUE(captured_request.has_query_time_range());
  auto start_time_ns = TimeUtil::TimestampToNanoseconds(
      captured_request.query_time_range().start_time());
  auto end_time_ns = TimeUtil::TimestampToNanoseconds(
      captured_request.query_time_range().end_time());
  auto diff = end_time_ns - start_time_ns;
  EXPECT_EQ(diff, duration_cast<nanoseconds>(custom_lookback).count());
}

TEST_F(OndemandKeyFetcherWithCacheTest,
       IncrementalPrefetchKeysExcludesPrefetchDuration) {
  ExpectOtelEncryptionKeyFetchingRequestMetricPush(
      -1, KeyFetchingType::kIncrementalPrefetch, kKeyNamespace1);
  ExpectOtelEncryptionKeyFetchingLatencyMetricPush(
      -1, KeyFetchingType::kIncrementalPrefetch, kKeyNamespace1);
  ExpectOtelEncryptionKeyFetchingErrorMetricPush(0);

  auto key_service_options = CreateKeyServiceOptions();
  key_service_options.mutable_key_namespace()->Clear();
  key_service_options.add_key_namespace(kKeyNamespace1);

  std::chrono::seconds prefetch_duration =
      std::chrono::seconds(14 * 24 * 60 * 60);  // 14 days
  std::chrono::seconds custom_lookback =
      std::chrono::seconds(7 * 24 * 60 * 60);  // 7 days
  std::chrono::seconds custom_max_lookback =
      std::chrono::seconds(18 * 24 * 60 * 60);  // 18 days

  EncryptionKeyPrefetchConfig::KeysetPrefetchConfig config;
  *config.mutable_prefetch_duration() =
      TimeUtil::SecondsToDuration(prefetch_duration.count());
  *config.mutable_incremental_prefetch_step_duration() =
      TimeUtil::SecondsToDuration(custom_lookback.count());
  *config.mutable_incremental_prefetch_total_duration() =
      TimeUtil::SecondsToDuration(custom_max_lookback.count());

  KeyFetcherOptions key_fetcher_options{
      .encryption_key_prefetch_config_map =
          {
              {kKeyNamespace1, config},
          },
      .encryption_key_enable_incremental_prefetch = true,
      .encryption_key_incremental_prefetch_time_duration =
          std::chrono::seconds(1),
  };
  OndemandKeyFetcherWithCache key_fetcher_with_incremental_prefetch(
      async_executor_, mock_key_client_, mock_metric_client_,
      key_service_options, key_fetcher_options, /*metric_namespace=*/"");

  absl::Notification notification;
  ListActiveEncryptionKeysResponse response;
  ListActiveEncryptionKeysRequest captured_request;
  EXPECT_CALL(mock_key_client_,
              ListActiveEncryptionKeysSync(EqualsProtoIgnoringTimeRange(
                  CreateBaseActiveKeysRequest(kKeyNamespace1))))
      .WillRepeatedly(
          [response, &notification, &captured_request](const auto& request) {
            if (!notification.HasBeenNotified()) {
              captured_request = request;
              notification.Notify();
            }
            return response;
          });

  int64_t before_run_ns =
      core::common::TimeProvider::GetWallTimestampInNanosecondsAsClockTicks();
  EXPECT_SUCCESS(key_fetcher_with_incremental_prefetch.Init());
  EXPECT_SUCCESS(key_fetcher_with_incremental_prefetch.Run());

  EXPECT_TRUE(notification.WaitForNotificationWithTimeout(absl::Seconds(5)));
  int64_t after_run_ns =
      core::common::TimeProvider::GetWallTimestampInNanosecondsAsClockTicks();

  EXPECT_SUCCESS(key_fetcher_with_incremental_prefetch.Stop());

  ASSERT_TRUE(captured_request.has_query_time_range());
  auto start_time_ns = TimeUtil::TimestampToNanoseconds(
      captured_request.query_time_range().start_time());
  auto end_time_ns = TimeUtil::TimestampToNanoseconds(
      captured_request.query_time_range().end_time());
  auto prefetch_duration_ns =
      duration_cast<nanoseconds>(prefetch_duration).count();
  EXPECT_GE(end_time_ns, before_run_ns - prefetch_duration_ns);
  EXPECT_LE(end_time_ns, after_run_ns - prefetch_duration_ns);
  // Since end_time is (now - 14d) and cutoff is (now - 18d), the remaining
  // range [cutoff, end_time] is 4 days (clamped by cutoff).
  auto expected_diff =
      duration_cast<nanoseconds>(custom_max_lookback - prefetch_duration)
          .count();
  EXPECT_EQ(end_time_ns - start_time_ns, expected_diff);
}

TEST_F(OndemandKeyFetcherWithCacheTest,
       IncrementalPrefetchKeysUpdatesNextEndTimeFromEarliestActivationTime) {
  ExpectOtelEncryptionKeyFetchingRequestMetricPush(
      -1, KeyFetchingType::kIncrementalPrefetch, kKeyNamespace1);
  ExpectOtelEncryptionKeyFetchingLatencyMetricPush(
      -1, KeyFetchingType::kIncrementalPrefetch, kKeyNamespace1);
  ExpectOtelEncryptionKeyFetchingErrorMetricPush(0);

  auto key_service_options = CreateKeyServiceOptions();
  key_service_options.mutable_key_namespace()->Clear();
  key_service_options.add_key_namespace(kKeyNamespace1);

  std::chrono::seconds step_duration =
      std::chrono::seconds(7 * 24 * 60 * 60);  // 7 days
  std::chrono::seconds total_duration =
      std::chrono::seconds(30 * 24 * 60 * 60);  // 30 days

  EncryptionKeyPrefetchConfig::KeysetPrefetchConfig config;
  *config.mutable_incremental_prefetch_step_duration() =
      TimeUtil::SecondsToDuration(step_duration.count());
  *config.mutable_incremental_prefetch_total_duration() =
      TimeUtil::SecondsToDuration(total_duration.count());

  KeyFetcherOptions key_fetcher_options{
      .encryption_key_prefetch_config_map =
          {
              {kKeyNamespace1, config},
          },
      .encryption_key_enable_incremental_prefetch = true,
      .encryption_key_incremental_prefetch_time_duration =
          std::chrono::seconds(1),
  };
  OndemandKeyFetcherWithCache key_fetcher_with_incremental_prefetch(
      async_executor_, mock_key_client_, mock_metric_client_,
      key_service_options, key_fetcher_options, /*metric_namespace=*/"");

  // Key activated 10 days ago (earlier than the first step's start_time of
  // now - 7 days).
  auto key_activation_ts =
      duration_cast<nanoseconds>((system_clock::now()).time_since_epoch()) -
      duration_cast<nanoseconds>(hours(10 * 24));
  ListActiveEncryptionKeysResponse step1_response;
  step1_response.mutable_private_keys()->Add(
      CreatePrivateKey1(key_activation_ts));

  absl::Notification second_step_notification;
  std::vector<ListActiveEncryptionKeysRequest> captured_requests;
  EXPECT_CALL(mock_key_client_,
              ListActiveEncryptionKeysSync(EqualsProtoIgnoringTimeRange(
                  CreateBaseActiveKeysRequest(kKeyNamespace1))))
      .WillRepeatedly([step1_response, &second_step_notification,
                       &captured_requests](const auto& request) {
        captured_requests.push_back(request);
        if (captured_requests.size() == 1) {
          return step1_response;
        }
        if (!second_step_notification.HasBeenNotified()) {
          second_step_notification.Notify();
        }
        return ListActiveEncryptionKeysResponse();
      });

  EXPECT_SUCCESS(key_fetcher_with_incremental_prefetch.Init());
  EXPECT_SUCCESS(key_fetcher_with_incremental_prefetch.Run());

  EXPECT_TRUE(second_step_notification.WaitForNotificationWithTimeout(
      absl::Seconds(5)));

  EXPECT_SUCCESS(key_fetcher_with_incremental_prefetch.Stop());

  ASSERT_GE(captured_requests.size(), 2u);
  auto step2_start_ns = TimeUtil::TimestampToNanoseconds(
      captured_requests[1].query_time_range().start_time());
  auto step2_end_ns = TimeUtil::TimestampToNanoseconds(
      captured_requests[1].query_time_range().end_time());
  auto one_ms_ns =
      duration_cast<nanoseconds>(std::chrono::milliseconds(1)).count();
  EXPECT_EQ(step2_end_ns, key_activation_ts.count() - one_ms_ns);
  EXPECT_EQ(step2_end_ns - step2_start_ns,
            duration_cast<nanoseconds>(step_duration).count());
}

TEST_F(OndemandKeyFetcherWithCacheTest,
       IncrementalPrefetchKeysFallsBackToStartTimeWhenActivationWithinWindow) {
  ExpectOtelEncryptionKeyFetchingRequestMetricPush(
      -1, KeyFetchingType::kIncrementalPrefetch, kKeyNamespace1);
  ExpectOtelEncryptionKeyFetchingLatencyMetricPush(
      -1, KeyFetchingType::kIncrementalPrefetch, kKeyNamespace1);
  ExpectOtelEncryptionKeyFetchingErrorMetricPush(0);

  auto key_service_options = CreateKeyServiceOptions();
  key_service_options.mutable_key_namespace()->Clear();
  key_service_options.add_key_namespace(kKeyNamespace1);

  std::chrono::seconds step_duration =
      std::chrono::seconds(7 * 24 * 60 * 60);  // 7 days
  std::chrono::seconds total_duration =
      std::chrono::seconds(30 * 24 * 60 * 60);  // 30 days

  EncryptionKeyPrefetchConfig::KeysetPrefetchConfig config;
  *config.mutable_incremental_prefetch_step_duration() =
      TimeUtil::SecondsToDuration(step_duration.count());
  *config.mutable_incremental_prefetch_total_duration() =
      TimeUtil::SecondsToDuration(total_duration.count());

  KeyFetcherOptions key_fetcher_options{
      .encryption_key_prefetch_config_map =
          {
              {kKeyNamespace1, config},
          },
      .encryption_key_enable_incremental_prefetch = true,
      .encryption_key_incremental_prefetch_time_duration =
          std::chrono::seconds(1),
  };
  OndemandKeyFetcherWithCache key_fetcher_with_incremental_prefetch(
      async_executor_, mock_key_client_, mock_metric_client_,
      key_service_options, key_fetcher_options, /*metric_namespace=*/"");

  // Key activated 3 days ago (later than the first step's start_time of
  // now - 7 days).
  auto key_activation_ts =
      duration_cast<nanoseconds>((system_clock::now()).time_since_epoch()) -
      duration_cast<nanoseconds>(hours(3 * 24));
  ListActiveEncryptionKeysResponse step1_response;
  step1_response.mutable_private_keys()->Add(
      CreatePrivateKey1(key_activation_ts));

  absl::Notification second_step_notification;
  std::vector<ListActiveEncryptionKeysRequest> captured_requests;
  EXPECT_CALL(mock_key_client_,
              ListActiveEncryptionKeysSync(EqualsProtoIgnoringTimeRange(
                  CreateBaseActiveKeysRequest(kKeyNamespace1))))
      .WillRepeatedly([step1_response, &second_step_notification,
                       &captured_requests](const auto& request) {
        captured_requests.push_back(request);
        if (captured_requests.size() == 1) {
          return step1_response;
        }
        if (!second_step_notification.HasBeenNotified()) {
          second_step_notification.Notify();
        }
        return ListActiveEncryptionKeysResponse();
      });

  EXPECT_SUCCESS(key_fetcher_with_incremental_prefetch.Init());
  EXPECT_SUCCESS(key_fetcher_with_incremental_prefetch.Run());

  EXPECT_TRUE(second_step_notification.WaitForNotificationWithTimeout(
      absl::Seconds(5)));

  EXPECT_SUCCESS(key_fetcher_with_incremental_prefetch.Stop());

  ASSERT_GE(captured_requests.size(), 2u);
  auto step1_start_ns = TimeUtil::TimestampToNanoseconds(
      captured_requests[0].query_time_range().start_time());
  auto step2_start_ns = TimeUtil::TimestampToNanoseconds(
      captured_requests[1].query_time_range().start_time());
  auto step2_end_ns = TimeUtil::TimestampToNanoseconds(
      captured_requests[1].query_time_range().end_time());
  EXPECT_EQ(step2_end_ns, step1_start_ns);
  EXPECT_EQ(step2_end_ns - step2_start_ns,
            duration_cast<nanoseconds>(step_duration).count());
}
}  // namespace google::scp::cpio
