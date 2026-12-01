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

#include "http2_client_v2.h"

#include <memory>

using google::scp::core::common::RetryStrategy;
using std::make_unique;
using std::shared_ptr;

static constexpr char kHttpClientV2[] = "Http2ClientV2";

namespace google::scp::core {
HttpClientV2::HttpClientV2(shared_ptr<AsyncExecutorInterface>& async_executor,
                           HttpClientOptions options)
    : http_connection_pool_(make_unique<HttpConnectionPoolV2>(
          async_executor, options.max_connections_per_host,
          options.http2_read_timeout_in_sec)),
      operation_dispatcher_(async_executor,
                            RetryStrategy(options.retry_strategy_options)) {}

ExecutionResult HttpClientV2::Init() noexcept {
  return http_connection_pool_->Init();
}

ExecutionResult HttpClientV2::Run() noexcept {
  return http_connection_pool_->Run();
}

ExecutionResult HttpClientV2::Stop() noexcept {
  return http_connection_pool_->Stop();
}

ExecutionResult HttpClientV2::PerformRequest(
    AsyncContext<HttpRequest, HttpResponse>& http_context) noexcept {
  operation_dispatcher_.Dispatch<AsyncContext<HttpRequest, HttpResponse>>(
      http_context,
      [this](AsyncContext<HttpRequest, HttpResponse>& http_context) mutable {
        shared_ptr<HttpConnectionV2> http_connection;
        auto execution_result = http_connection_pool_->GetConnection(
            http_context.request->path, http_connection);
        if (!execution_result.Successful()) {
          return execution_result;
        }

        SCP_DEBUG_CONTEXT(
            kHttpClientV2, http_context,
            "Executing request on connection %p. Retry count: %lld",
            http_connection.get(), http_context.retry_count);

        return http_connection->Execute(http_context);
      });

  return SuccessExecutionResult();
}
}  // namespace google::scp::core
