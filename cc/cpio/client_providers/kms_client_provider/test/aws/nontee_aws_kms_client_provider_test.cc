// Copyright 2022 Google LLC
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

#include "cpio/client_providers/kms_client_provider/src/aws/nontee_aws_kms_client_provider.h"

#include <gmock/gmock.h>

#include <map>
#include <memory>
#include <string>
#include <vector>

#include <aws/core/Aws.h>
#include <aws/core/utils/Outcome.h>
#include <aws/kms/KMSClient.h>
#include <aws/kms/KMSErrors.h>

#include "core/async_executor/mock/mock_async_executor.h"
#include "core/interface/async_context.h"
#include "core/test/utils/conditional_wait.h"
#include "core/test/utils/scp_test_base.h"
#include "core/utils/src/base64.h"
#include "cpio/client_providers/kms_client_provider/mock/aws/mock_nontee_aws_kms_client_provider_with_overrides.h"
#include "cpio/client_providers/kms_client_provider/src/aws/nontee_error_codes.h"
#include "cpio/client_providers/role_credentials_provider/mock/mock_role_credentials_provider.h"
#include "cpio/common/src/aws/error_codes.h"
#include "public/core/interface/execution_result.h"
#include "public/core/test/interface/execution_result_matchers.h"

using Aws::InitAPI;
using Aws::SDKOptions;
using Aws::ShutdownAPI;
using Aws::Client::AWSError;
using Aws::KMS::KMSClient;
using Aws::KMS::KMSErrors;
using Aws::KMS::Model::DecryptOutcome;
using google::scp::core::test::ScpTestBase;
using AwsDecryptRequest = Aws::KMS::Model::DecryptRequest;
using Aws::KMS::Model::DecryptResult;
using Aws::Utils::ByteBuffer;
using crypto::tink::Aead;
using google::cmrt::sdk::kms_service::v1::DecryptRequest;
using google::cmrt::sdk::kms_service::v1::DecryptResponse;
using google::scp::core::AsyncContext;
using google::scp::core::AsyncExecutorInterface;
using google::scp::core::AsyncOperation;
using google::scp::core::ExecutionStatus;
using google::scp::core::FailureExecutionResult;
using google::scp::core::Timestamp;
using google::scp::core::async_executor::mock::MockAsyncExecutor;
using google::scp::core::test::ResultIs;
using google::scp::core::utils::Base64Decode;

using google::scp::core::SuccessExecutionResult;
using google::scp::core::errors::SC_AWS_INTERNAL_SERVICE_ERROR;
using google::scp::core::errors::SC_AWS_INVALID_CREDENTIALS;
using google::scp::core::errors::SC_AWS_INVALID_REQUEST;
using google::scp::core::errors::
    SC_AWS_KMS_CLIENT_PROVIDER_ASSUME_ROLE_NOT_FOUND;
using google::scp::core::errors::SC_AWS_KMS_CLIENT_PROVIDER_AUDIENCE_NOT_FOUND;
using google::scp::core::errors::SC_AWS_KMS_CLIENT_PROVIDER_AWS_AUTH_FAILED;
using google::scp::core::errors::
    SC_AWS_KMS_CLIENT_PROVIDER_CIPHER_TEXT_NOT_FOUND;
using google::scp::core::errors::
    SC_AWS_KMS_CLIENT_PROVIDER_DEK_DECRYPTION_ERROR;
using google::scp::core::errors::SC_AWS_KMS_CLIENT_PROVIDER_INVALID_KEK;
using google::scp::core::errors::
    SC_AWS_KMS_CLIENT_PROVIDER_KEK_PERMISSION_DENIED;
using google::scp::core::errors::SC_AWS_KMS_CLIENT_PROVIDER_KEY_ARN_NOT_FOUND;
using google::scp::core::errors::SC_AWS_KMS_CLIENT_PROVIDER_MISSING_COMPONENT;
using google::scp::core::errors::SC_AWS_KMS_CLIENT_PROVIDER_REGION_NOT_FOUND;
using google::scp::core::errors::SC_AWS_REQUEST_LIMIT_REACHED;
using google::scp::core::errors::SC_AWS_SERVICE_UNAVAILABLE;
using google::scp::core::errors::SC_AWS_VALIDATION_FAILED;
using google::scp::core::test::WaitUntil;
using google::scp::cpio::client_providers::mock::MockKMSClient;
using google::scp::cpio::client_providers::mock::
    MockNonteeAwsKmsClientProviderWithOverrides;
using google::scp::cpio::client_providers::mock::MockRoleCredentialsProvider;
using std::atomic;
using std::make_shared;
using std::make_unique;
using std::map;
using std::shared_ptr;
using std::string;
using std::unique_ptr;
using std::vector;

static constexpr char kAssumeRoleArn[] = "assumeRoleArn";
static constexpr char kKeyArn[] = "keyArn";
static constexpr char kWrongKeyArn[] = "wrongkeyArn";
static constexpr char kCiphertext[] = "ciphertext12";
static constexpr char kPlaintext[] = "plaintext";
static constexpr char kRegion[] = "us-east-1";

namespace google::scp::cpio::client_providers::test {
class TeeAwsKmsClientProviderTest : public ScpTestBase {
 protected:
  static void SetUpTestSuite() {
    SDKOptions options;
    InitAPI(options);
  }

  static void TearDownTestSuite() {
    SDKOptions options;
    ShutdownAPI(options);
  }

  void SetUp() override {
    mock_kms_client_ = make_shared<MockKMSClient>();

    // Mocks DecryptRequest.
    AwsDecryptRequest decrypt_request;
    decrypt_request.SetKeyId(kKeyArn);
    string ciphertext = string(kCiphertext);
    string decoded_ciphertext = *Base64Decode(ciphertext);
    ByteBuffer ciphertext_buffer(
        reinterpret_cast<const unsigned char*>(decoded_ciphertext.data()),
        decoded_ciphertext.length());
    decrypt_request.SetCiphertextBlob(ciphertext_buffer);
    mock_kms_client_->decrypt_request_mock = decrypt_request;

    // Mocks success DecryptRequestOutcome.
    DecryptResult decrypt_result;
    decrypt_result.SetKeyId(kKeyArn);
    string plaintext = string(kPlaintext);
    ByteBuffer plaintext_buffer(
        reinterpret_cast<const unsigned char*>(plaintext.data()),
        plaintext.length());
    decrypt_result.SetPlaintext(plaintext_buffer);
    DecryptOutcome decrypt_outcome(decrypt_result);
    mock_kms_client_->decrypt_outcome_mock = decrypt_outcome;

    mock_credentials_provider_ = make_shared<MockRoleCredentialsProvider>();
    mock_cpu_async_executor_->schedule_for_mock =
        [](const AsyncOperation&, Timestamp,
           std::function<bool()>& cancellation_callback) {
          cancellation_callback = []() { return true; };
          return SuccessExecutionResult();
        };
    client_ = make_unique<MockNonteeAwsKmsClientProviderWithOverrides>(
        mock_credentials_provider_, mock_kms_client_, mock_io_async_executor_,
        mock_cpu_async_executor_);
  }

  void TearDown() override { EXPECT_SUCCESS(client_->Stop()); }

  void ExpectCallGetRoleCredentials(const string& expected_audience = "",
                                    const vector<string>& expected_key_ids = {},
                                    int times = 1) {
    EXPECT_CALL(*mock_credentials_provider_, GetRoleCredentials)
        .Times(times)
        .WillRepeatedly([=](auto& context) {
          EXPECT_EQ(context.request->target_audience_for_web_identity,
                    expected_audience);
          if (expected_key_ids.empty()) {
            EXPECT_EQ(context.request->key_ids, nullptr);
          } else {
            ASSERT_NE(context.request->key_ids, nullptr);
            EXPECT_EQ(*context.request->key_ids, expected_key_ids);
          }
          context.response = make_shared<GetRoleCredentialsResponse>();
          context.response->access_key_id =
              make_shared<string>("access_key_id");
          context.response->access_key_secret =
              make_shared<string>("access_key_secret");
          context.response->security_token =
              make_shared<string>("security_token");
          context.result = SuccessExecutionResult();
          context.Finish();
        });
  }

  unique_ptr<MockNonteeAwsKmsClientProviderWithOverrides> client_;
  shared_ptr<MockKMSClient> mock_kms_client_;
  shared_ptr<MockAsyncExecutor> mock_io_async_executor_ =
      make_shared<MockAsyncExecutor>();
  shared_ptr<MockAsyncExecutor> mock_cpu_async_executor_ =
      make_shared<MockAsyncExecutor>();
  shared_ptr<MockRoleCredentialsProvider> mock_credentials_provider_;
};

TEST_F(TeeAwsKmsClientProviderTest, MissingCredentialsProvider) {
  client_ = make_unique<MockNonteeAwsKmsClientProviderWithOverrides>(
      nullptr, mock_kms_client_, mock_io_async_executor_,
      mock_cpu_async_executor_);

  EXPECT_THAT(client_->Init(),
              ResultIs(FailureExecutionResult(
                  SC_AWS_KMS_CLIENT_PROVIDER_MISSING_COMPONENT)));
}

TEST_F(TeeAwsKmsClientProviderTest, MissingIoAsyncExecutor) {
  client_ = make_unique<MockNonteeAwsKmsClientProviderWithOverrides>(
      mock_credentials_provider_, mock_kms_client_, nullptr,
      mock_cpu_async_executor_);

  EXPECT_THAT(client_->Init(),
              ResultIs(FailureExecutionResult(
                  SC_AWS_KMS_CLIENT_PROVIDER_MISSING_COMPONENT)));
}

TEST_F(TeeAwsKmsClientProviderTest, MissingCpuAsyncExecutor) {
  client_ = make_unique<MockNonteeAwsKmsClientProviderWithOverrides>(
      mock_credentials_provider_, mock_kms_client_, mock_io_async_executor_,
      nullptr);

  EXPECT_THAT(client_->Init(),
              ResultIs(FailureExecutionResult(
                  SC_AWS_KMS_CLIENT_PROVIDER_MISSING_COMPONENT)));
}

TEST_F(TeeAwsKmsClientProviderTest, MissingKmsClientOptions) {
  client_ = make_unique<MockNonteeAwsKmsClientProviderWithOverrides>(
      mock_credentials_provider_, mock_kms_client_, mock_io_async_executor_,
      mock_cpu_async_executor_, nullptr);

  EXPECT_THAT(client_->Init(),
              ResultIs(FailureExecutionResult(
                  SC_AWS_KMS_CLIENT_PROVIDER_MISSING_COMPONENT)));
}

TEST_F(TeeAwsKmsClientProviderTest, MissingAssumeRoleArn) {
  EXPECT_SUCCESS(client_->Init());
  EXPECT_SUCCESS(client_->Run());

  auto kms_decrpyt_request = make_shared<DecryptRequest>();
  kms_decrpyt_request->set_kms_region(kRegion);
  kms_decrpyt_request->set_key_resource_name(kKeyArn);
  kms_decrpyt_request->set_ciphertext(kCiphertext);

  atomic<bool> condition = false;
  AsyncContext<DecryptRequest, DecryptResponse> context(
      kms_decrpyt_request,
      [&](AsyncContext<DecryptRequest, DecryptResponse>& context) {
        EXPECT_THAT(context.result,
                    ResultIs(FailureExecutionResult(
                        SC_AWS_KMS_CLIENT_PROVIDER_ASSUME_ROLE_NOT_FOUND)));
        condition = true;
      });

  client_->Decrypt(context);
  WaitUntil([&]() { return condition.load(); });
}

TEST_F(TeeAwsKmsClientProviderTest, MissingRegion) {
  EXPECT_SUCCESS(client_->Init());
  EXPECT_SUCCESS(client_->Run());

  auto kms_decrpyt_request = make_shared<DecryptRequest>();
  kms_decrpyt_request->set_account_identity(kAssumeRoleArn);
  kms_decrpyt_request->set_key_resource_name(kKeyArn);
  kms_decrpyt_request->set_ciphertext(kCiphertext);

  atomic<bool> condition = false;
  AsyncContext<DecryptRequest, DecryptResponse> context(
      kms_decrpyt_request,
      [&](AsyncContext<DecryptRequest, DecryptResponse>& context) {
        EXPECT_THAT(context.result,
                    ResultIs(FailureExecutionResult(
                        SC_AWS_KMS_CLIENT_PROVIDER_REGION_NOT_FOUND)));
        condition = true;
      });

  client_->Decrypt(context);
  WaitUntil([&]() { return condition.load(); });
}

TEST_F(TeeAwsKmsClientProviderTest, SuccessToDecrypt) {
  ExpectCallGetRoleCredentials();
  EXPECT_SUCCESS(client_->Init());
  EXPECT_SUCCESS(client_->Run());

  auto kms_decrpyt_request = make_shared<DecryptRequest>();
  kms_decrpyt_request->set_kms_region(kRegion);
  kms_decrpyt_request->set_account_identity(kAssumeRoleArn);
  kms_decrpyt_request->set_key_resource_name(kKeyArn);
  kms_decrpyt_request->set_ciphertext(kCiphertext);
  atomic<bool> condition = false;

  AsyncContext<DecryptRequest, DecryptResponse> context(
      kms_decrpyt_request,
      [&](AsyncContext<DecryptRequest, DecryptResponse>& context) {
        EXPECT_SUCCESS(context.result);
        EXPECT_EQ(context.response->plaintext(), kPlaintext);
        condition = true;
      });

  client_->Decrypt(context);
  WaitUntil([&]() { return condition.load(); });
}

TEST_F(TeeAwsKmsClientProviderTest, SuccessToDecryptWithKeyIdsAndAudience) {
  ExpectCallGetRoleCredentials("testAudience", {"test1", "test2"});
  EXPECT_SUCCESS(client_->Init());
  EXPECT_SUCCESS(client_->Run());

  auto kms_decrpyt_request = make_shared<DecryptRequest>();
  kms_decrpyt_request->set_kms_region(kRegion);
  kms_decrpyt_request->set_account_identity(kAssumeRoleArn);
  kms_decrpyt_request->set_key_resource_name(kKeyArn);
  kms_decrpyt_request->set_ciphertext(kCiphertext);
  kms_decrpyt_request->mutable_key_ids()->Add("test1");
  kms_decrpyt_request->mutable_key_ids()->Add("test2");
  kms_decrpyt_request->set_target_audience_for_web_identity("testAudience");
  atomic<bool> condition = false;

  AsyncContext<DecryptRequest, DecryptResponse> context(
      kms_decrpyt_request,
      [&](AsyncContext<DecryptRequest, DecryptResponse>& context) {
        EXPECT_SUCCESS(context.result);
        EXPECT_EQ(context.response->plaintext(), kPlaintext);
        condition = true;
      });

  client_->Decrypt(context);
  WaitUntil([&]() { return condition.load(); });
}

TEST_F(TeeAwsKmsClientProviderTest, SuccessToDecryptWithAudienceOnly) {
  ExpectCallGetRoleCredentials("testAudience");
  EXPECT_SUCCESS(client_->Init());
  EXPECT_SUCCESS(client_->Run());

  auto kms_decrpyt_request = make_shared<DecryptRequest>();
  kms_decrpyt_request->set_kms_region(kRegion);
  kms_decrpyt_request->set_account_identity(kAssumeRoleArn);
  kms_decrpyt_request->set_key_resource_name(kKeyArn);
  kms_decrpyt_request->set_ciphertext(kCiphertext);
  kms_decrpyt_request->set_target_audience_for_web_identity("testAudience");
  atomic<bool> condition = false;

  AsyncContext<DecryptRequest, DecryptResponse> context(
      kms_decrpyt_request,
      [&](AsyncContext<DecryptRequest, DecryptResponse>& context) {
        EXPECT_SUCCESS(context.result);
        EXPECT_EQ(context.response->plaintext(), kPlaintext);
        condition = true;
      });

  client_->Decrypt(context);
  WaitUntil([&]() { return condition.load(); });
}

TEST_F(TeeAwsKmsClientProviderTest, MissingCipherText) {
  EXPECT_SUCCESS(client_->Init());
  EXPECT_SUCCESS(client_->Run());

  auto kms_decrpyt_request = make_shared<DecryptRequest>();
  kms_decrpyt_request->set_kms_region(kRegion);
  kms_decrpyt_request->set_account_identity(kAssumeRoleArn);
  kms_decrpyt_request->set_key_resource_name(kKeyArn);
  atomic<bool> condition = false;

  AsyncContext<DecryptRequest, DecryptResponse> context(
      kms_decrpyt_request,
      [&](AsyncContext<DecryptRequest, DecryptResponse>& context) {
        EXPECT_THAT(context.result,
                    ResultIs(FailureExecutionResult(
                        SC_AWS_KMS_CLIENT_PROVIDER_CIPHER_TEXT_NOT_FOUND)));
        condition = true;
      });
  client_->Decrypt(context);
  WaitUntil([&]() { return condition.load(); });
}

TEST_F(TeeAwsKmsClientProviderTest, MissingKeyArn) {
  EXPECT_SUCCESS(client_->Init());
  EXPECT_SUCCESS(client_->Run());

  auto kms_decrpyt_request = make_shared<DecryptRequest>();
  kms_decrpyt_request->set_kms_region(kRegion);
  kms_decrpyt_request->set_account_identity(kAssumeRoleArn);
  kms_decrpyt_request->set_ciphertext(kCiphertext);
  atomic<bool> condition = false;

  AsyncContext<DecryptRequest, DecryptResponse> context(
      kms_decrpyt_request,
      [&](AsyncContext<DecryptRequest, DecryptResponse>& context) {
        condition = true;
        EXPECT_THAT(context.result,
                    ResultIs(FailureExecutionResult(
                        SC_AWS_KMS_CLIENT_PROVIDER_KEY_ARN_NOT_FOUND)));
      });
  client_->Decrypt(context);
  WaitUntil([&]() { return condition.load(); });
}

TEST_F(TeeAwsKmsClientProviderTest, MissingAudienceWhileKeyIdsExists) {
  EXPECT_SUCCESS(client_->Init());
  EXPECT_SUCCESS(client_->Run());

  auto kms_decrpyt_request = make_shared<DecryptRequest>();
  kms_decrpyt_request->set_kms_region(kRegion);
  kms_decrpyt_request->set_account_identity(kAssumeRoleArn);
  kms_decrpyt_request->set_ciphertext(kCiphertext);
  kms_decrpyt_request->set_key_resource_name(kKeyArn);
  kms_decrpyt_request->mutable_key_ids()->Add("test1");
  kms_decrpyt_request->mutable_key_ids()->Add("test2");

  atomic<bool> condition = false;

  AsyncContext<DecryptRequest, DecryptResponse> context(
      kms_decrpyt_request,
      [&](AsyncContext<DecryptRequest, DecryptResponse>& context) {
        condition = true;
        EXPECT_THAT(context.result,
                    ResultIs(FailureExecutionResult(
                        SC_AWS_KMS_CLIENT_PROVIDER_AUDIENCE_NOT_FOUND)));
      });
  client_->Decrypt(context);
  WaitUntil([&]() { return condition.load(); });
}

TEST_F(TeeAwsKmsClientProviderTest, FailedDecryption) {
  ExpectCallGetRoleCredentials();
  EXPECT_SUCCESS(client_->Init());
  EXPECT_SUCCESS(client_->Run());

  auto kms_decrpyt_request = make_shared<DecryptRequest>();
  kms_decrpyt_request->set_kms_region(kRegion);
  kms_decrpyt_request->set_account_identity(kAssumeRoleArn);
  kms_decrpyt_request->set_key_resource_name(kWrongKeyArn);
  kms_decrpyt_request->set_ciphertext(kCiphertext);
  atomic<bool> condition = false;

  AsyncContext<DecryptRequest, DecryptResponse> context(
      kms_decrpyt_request,
      [&](AsyncContext<DecryptRequest, DecryptResponse>& context) {
        condition = true;
        EXPECT_THAT(context.result,
                    ResultIs(FailureExecutionResult(
                        core::errors::SC_AWS_INTERNAL_SERVICE_ERROR)));
      });
  client_->Decrypt(context);
  WaitUntil([&]() { return condition.load(); });
}

TEST_F(TeeAwsKmsClientProviderTest, SuccessToDecryptWithCache) {
  auto options = make_shared<KmsClientOptions>();
  options->enable_aws_kms_client_cache = true;
  client_ = make_unique<MockNonteeAwsKmsClientProviderWithOverrides>(
      mock_credentials_provider_, mock_kms_client_, mock_io_async_executor_,
      mock_cpu_async_executor_, options);

  ExpectCallGetRoleCredentials("", {}, 3);
  EXPECT_SUCCESS(client_->Init());
  EXPECT_SUCCESS(client_->Run());

  for (int i = 0; i < 3; ++i) {
    auto kms_decrpyt_request = make_shared<DecryptRequest>();
    kms_decrpyt_request->set_kms_region(kRegion);
    kms_decrpyt_request->set_account_identity(kAssumeRoleArn);
    kms_decrpyt_request->set_key_resource_name(kKeyArn);
    kms_decrpyt_request->set_ciphertext(kCiphertext);
    atomic<bool> condition = false;

    AsyncContext<DecryptRequest, DecryptResponse> context(
        kms_decrpyt_request,
        [&](AsyncContext<DecryptRequest, DecryptResponse>& context) {
          EXPECT_SUCCESS(context.result);
          EXPECT_EQ(context.response->plaintext(), kPlaintext);
          condition = true;
        });

    client_->Decrypt(context);
    WaitUntil([&]() { return condition.load(); });
  }

  // GetKmsClient should only be called once since region is cached.
  EXPECT_EQ(client_->get_kms_client_call_count_.load(), 1);
}

TEST_F(TeeAwsKmsClientProviderTest, SuccessToDecryptDifferentRegionsWithCache) {
  auto options = make_shared<KmsClientOptions>();
  options->enable_aws_kms_client_cache = true;
  client_ = make_unique<MockNonteeAwsKmsClientProviderWithOverrides>(
      mock_credentials_provider_, mock_kms_client_, mock_io_async_executor_,
      mock_cpu_async_executor_, options);

  ExpectCallGetRoleCredentials("", {}, 4);
  EXPECT_SUCCESS(client_->Init());
  EXPECT_SUCCESS(client_->Run());

  std::vector<string> regions = {"us-east-1", "us-west-2", "us-east-1",
                                 "us-west-2"};
  for (const auto& region : regions) {
    auto kms_decrpyt_request = make_shared<DecryptRequest>();
    kms_decrpyt_request->set_kms_region(region);
    kms_decrpyt_request->set_account_identity(kAssumeRoleArn);
    kms_decrpyt_request->set_key_resource_name(kKeyArn);
    kms_decrpyt_request->set_ciphertext(kCiphertext);
    atomic<bool> condition = false;

    AsyncContext<DecryptRequest, DecryptResponse> context(
        kms_decrpyt_request,
        [&](AsyncContext<DecryptRequest, DecryptResponse>& context) {
          EXPECT_SUCCESS(context.result);
          EXPECT_EQ(context.response->plaintext(), kPlaintext);
          condition = true;
        });

    client_->Decrypt(context);
    WaitUntil([&]() { return condition.load(); });
  }

  // GetKmsClient should be called twice (once for each distinct region).
  EXPECT_EQ(client_->get_kms_client_call_count_.load(), 2);
}

TEST_F(TeeAwsKmsClientProviderTest, SuccessToDecryptWithoutCache) {
  auto options = make_shared<KmsClientOptions>();
  options->enable_aws_kms_client_cache = false;
  client_ = make_unique<MockNonteeAwsKmsClientProviderWithOverrides>(
      mock_credentials_provider_, mock_kms_client_, mock_io_async_executor_,
      mock_cpu_async_executor_, options);

  ExpectCallGetRoleCredentials("", {}, 3);
  EXPECT_SUCCESS(client_->Init());
  EXPECT_SUCCESS(client_->Run());

  for (int i = 0; i < 3; ++i) {
    auto kms_decrpyt_request = make_shared<DecryptRequest>();
    kms_decrpyt_request->set_kms_region(kRegion);
    kms_decrpyt_request->set_account_identity(kAssumeRoleArn);
    kms_decrpyt_request->set_key_resource_name(kKeyArn);
    kms_decrpyt_request->set_ciphertext(kCiphertext);
    atomic<bool> condition = false;

    AsyncContext<DecryptRequest, DecryptResponse> context(
        kms_decrpyt_request,
        [&](AsyncContext<DecryptRequest, DecryptResponse>& context) {
          EXPECT_SUCCESS(context.result);
          EXPECT_EQ(context.response->plaintext(), kPlaintext);
          condition = true;
        });

    client_->Decrypt(context);
    WaitUntil([&]() { return condition.load(); });
  }

  // GetKmsClient should be called on every request since cache is disabled.
  EXPECT_EQ(client_->get_kms_client_call_count_.load(), 3);
}

TEST_F(TeeAwsKmsClientProviderTest,
       SuccessToDecryptDifferentCredentialsWithCache) {
  auto options = make_shared<KmsClientOptions>();
  options->enable_aws_kms_client_cache = true;
  client_ = make_unique<MockNonteeAwsKmsClientProviderWithOverrides>(
      mock_credentials_provider_, mock_kms_client_, mock_io_async_executor_,
      mock_cpu_async_executor_, options);

  int call_index = 0;
  EXPECT_CALL(*mock_credentials_provider_, GetRoleCredentials)
      .Times(3)
      .WillRepeatedly([&call_index](auto& context) {
        context.response = make_shared<GetRoleCredentialsResponse>();
        context.response->access_key_id = make_shared<string>(
            "access_key_id_" + std::to_string(call_index % 2));
        context.response->access_key_secret =
            make_shared<string>("access_key_secret");
        context.response->security_token =
            make_shared<string>("security_token");
        context.result = SuccessExecutionResult();
        context.Finish();
        call_index++;
      });

  EXPECT_SUCCESS(client_->Init());
  EXPECT_SUCCESS(client_->Run());

  for (int i = 0; i < 3; ++i) {
    auto kms_decrpyt_request = make_shared<DecryptRequest>();
    kms_decrpyt_request->set_kms_region(kRegion);
    kms_decrpyt_request->set_account_identity(kAssumeRoleArn);
    kms_decrpyt_request->set_key_resource_name(kKeyArn);
    kms_decrpyt_request->set_ciphertext(kCiphertext);
    atomic<bool> condition = false;

    AsyncContext<DecryptRequest, DecryptResponse> context(
        kms_decrpyt_request,
        [&](AsyncContext<DecryptRequest, DecryptResponse>& context) {
          EXPECT_SUCCESS(context.result);
          EXPECT_EQ(context.response->plaintext(), kPlaintext);
          condition = true;
        });

    client_->Decrypt(context);
    WaitUntil([&]() { return condition.load(); });
  }

  // GetKmsClient should be called twice (once for access_key_id_0, once for
  // access_key_id_1).
  EXPECT_EQ(client_->get_kms_client_call_count_.load(), 2);
}

class NonteeAwsKmsClientProviderGranularErrorTest
    : public TeeAwsKmsClientProviderTest {
 protected:
  void SetUp() override {
    TeeAwsKmsClientProviderTest::SetUp();
    UseGranularErrorCodes(true);
  }

  void UseGranularErrorCodes(bool enable) {
    if (client_started_) {
      EXPECT_SUCCESS(client_->Stop());
    }
    auto options = make_shared<KmsClientOptions>();
    options->enable_granular_wrapped_key_error_codes = enable;
    client_ = make_unique<MockNonteeAwsKmsClientProviderWithOverrides>(
        mock_credentials_provider_, mock_kms_client_, mock_io_async_executor_,
        mock_cpu_async_executor_, options);
    EXPECT_SUCCESS(client_->Init());
    EXPECT_SUCCESS(client_->Run());
    client_started_ = true;
  }

  bool client_started_ = false;

  shared_ptr<DecryptRequest> CreateDecryptRequest() {
    auto request = make_shared<DecryptRequest>();
    request->set_kms_region(kRegion);
    request->set_account_identity(kAssumeRoleArn);
    request->set_key_resource_name(kKeyArn);
    request->set_ciphertext(kCiphertext);
    return request;
  }

  void ExpectGetRoleCredentialsFailure(core::StatusCode status_code) {
    EXPECT_CALL(*mock_credentials_provider_, GetRoleCredentials)
        .WillOnce([=](auto& context) {
          context.result = FailureExecutionResult(status_code);
          context.Finish();
        });
  }

  void SetKmsDecryptError(KMSErrors kms_error) {
    AWSError<KMSErrors> error(kms_error, false);
    mock_kms_client_->decrypt_outcome_mock = DecryptOutcome(error);
  }

  void ExpectDecryptFailure(const shared_ptr<DecryptRequest>& request,
                            core::StatusCode expected_status_code) {
    atomic<bool> condition = false;
    AsyncContext<DecryptRequest, DecryptResponse> context(
        request, [&](AsyncContext<DecryptRequest, DecryptResponse>& context) {
          EXPECT_THAT(context.result,
                      ResultIs(FailureExecutionResult(expected_status_code)));
          condition = true;
        });
    client_->Decrypt(context);
    WaitUntil([&]() { return condition.load(); });
  }
};

TEST_F(NonteeAwsKmsClientProviderGranularErrorTest, MissingCipherText) {
  auto request = CreateDecryptRequest();
  request->clear_ciphertext();

  ExpectDecryptFailure(request,
                       SC_AWS_KMS_CLIENT_PROVIDER_DEK_DECRYPTION_ERROR);
}

TEST_F(NonteeAwsKmsClientProviderGranularErrorTest, MissingKeyArn) {
  auto request = CreateDecryptRequest();
  request->clear_key_resource_name();

  ExpectDecryptFailure(request, SC_AWS_KMS_CLIENT_PROVIDER_INVALID_KEK);
}

TEST_F(NonteeAwsKmsClientProviderGranularErrorTest, MissingAssumeRoleArn) {
  auto request = CreateDecryptRequest();
  request->clear_account_identity();

  ExpectDecryptFailure(request, SC_AWS_KMS_CLIENT_PROVIDER_AWS_AUTH_FAILED);
}

TEST_F(NonteeAwsKmsClientProviderGranularErrorTest, FailedToAssumeRole) {
  for (auto status_code : {SC_AWS_VALIDATION_FAILED, SC_AWS_INVALID_REQUEST,
                           SC_AWS_INVALID_CREDENTIALS}) {
    ExpectGetRoleCredentialsFailure(status_code);

    ExpectDecryptFailure(CreateDecryptRequest(),
                         SC_AWS_KMS_CLIENT_PROVIDER_AWS_AUTH_FAILED);
  }
}

TEST_F(NonteeAwsKmsClientProviderGranularErrorTest,
       OtherRoleCredentialsFailuresAreUnchanged) {
  for (auto status_code :
       {SC_AWS_REQUEST_LIMIT_REACHED, SC_AWS_SERVICE_UNAVAILABLE,
        SC_AWS_INTERNAL_SERVICE_ERROR}) {
    ExpectGetRoleCredentialsFailure(status_code);

    ExpectDecryptFailure(CreateDecryptRequest(), status_code);
  }
}

TEST_F(NonteeAwsKmsClientProviderGranularErrorTest, FailedToDecodeCiphertext) {
  ExpectCallGetRoleCredentials();
  auto request = CreateDecryptRequest();
  request->set_ciphertext("abc");

  ExpectDecryptFailure(request,
                       SC_AWS_KMS_CLIENT_PROVIDER_DEK_DECRYPTION_ERROR);
}

TEST_F(NonteeAwsKmsClientProviderGranularErrorTest, KmsAccessDenied) {
  ExpectCallGetRoleCredentials();
  SetKmsDecryptError(KMSErrors::ACCESS_DENIED);

  ExpectDecryptFailure(CreateDecryptRequest(),
                       SC_AWS_KMS_CLIENT_PROVIDER_KEK_PERMISSION_DENIED);
}

TEST_F(NonteeAwsKmsClientProviderGranularErrorTest, KmsKeyNotFound) {
  ExpectCallGetRoleCredentials();
  SetKmsDecryptError(KMSErrors::NOT_FOUND);

  ExpectDecryptFailure(CreateDecryptRequest(),
                       SC_AWS_KMS_CLIENT_PROVIDER_INVALID_KEK);
}

TEST_F(NonteeAwsKmsClientProviderGranularErrorTest, KmsInvalidCiphertext) {
  ExpectCallGetRoleCredentials();
  SetKmsDecryptError(KMSErrors::INVALID_CIPHERTEXT);

  ExpectDecryptFailure(CreateDecryptRequest(),
                       SC_AWS_KMS_CLIENT_PROVIDER_DEK_DECRYPTION_ERROR);
}

TEST_F(NonteeAwsKmsClientProviderGranularErrorTest, KmsThrottlingIsUnchanged) {
  ExpectCallGetRoleCredentials();
  SetKmsDecryptError(KMSErrors::THROTTLING);

  ExpectDecryptFailure(CreateDecryptRequest(), SC_AWS_REQUEST_LIMIT_REACHED);
}

TEST_F(NonteeAwsKmsClientProviderGranularErrorTest,
       ErrorsAreUnchangedWhenDisabled) {
  UseGranularErrorCodes(false);

  ExpectGetRoleCredentialsFailure(SC_AWS_INVALID_CREDENTIALS);
  ExpectDecryptFailure(CreateDecryptRequest(), SC_AWS_INVALID_CREDENTIALS);

  ExpectCallGetRoleCredentials();
  SetKmsDecryptError(KMSErrors::ACCESS_DENIED);
  ExpectDecryptFailure(CreateDecryptRequest(), SC_AWS_INVALID_CREDENTIALS);
}
}  // namespace google::scp::cpio::client_providers::test
