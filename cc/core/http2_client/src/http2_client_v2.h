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

#include <memory>

#include "cc/core/interface/async_context.h"
#include "cc/core/interface/http_client_interface.h"
#include "core/common/operation_dispatcher/src/operation_dispatcher.h"
#include "core/interface/async_executor_interface.h"
#include "public/core/interface/execution_result.h"

#include "http2_client.h"
#include "http_connection_pool_v2.h"

namespace google::scp::core {
/**
 * @brief V2 HttpClientInterface implementation backed by HttpConnectionPoolV2
 * and HttpConnectionV2.
 */
class HttpClientV2 : public HttpClientInterface {
 public:
  explicit HttpClientV2(std::shared_ptr<AsyncExecutorInterface>& async_executor,
                        HttpClientOptions options = HttpClientOptions());

  ExecutionResult Init() noexcept override;
  ExecutionResult Run() noexcept override;
  ExecutionResult Stop() noexcept override;

  ExecutionResult PerformRequest(
      AsyncContext<HttpRequest, HttpResponse>& http_context) noexcept override;

 private:
  /// An instance of the V2 connection pool used by the http client.
  std::unique_ptr<HttpConnectionPoolV2> http_connection_pool_;

  /// Operation dispatcher
  common::OperationDispatcher operation_dispatcher_;
};
}  // namespace google::scp::core
