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
#include "http_connection_pool_v2.h"

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <boost/algorithm/string.hpp>
#include <boost/system/error_code.hpp>
#include <nghttp2/asio_http2.h>
#include <nghttp2/asio_http2_client.h>

#include "cc/core/common/global_logger/src/global_logger.h"
#include "cc/core/interface/async_context.h"
#include "cc/core/interface/http_client_interface.h"
#include "public/core/interface/execution_result.h"

#include "error_codes.h"
#include "http_connection_v2.h"

using boost::algorithm::to_lower;
using boost::system::error_code;
using google::scp::core::common::kZeroUuid;
using nghttp2::asio_http2::host_service_from_uri;
using std::make_shared;
using std::shared_ptr;
using std::string;
using std::vector;

static constexpr char kHttpsTag[] = "https";
static constexpr char kHttpTag[] = "http";
static constexpr char kHttpConnectionV2[] = "HttpConnectionV2";

namespace google::scp::core {
ExecutionResult HttpConnectionPoolV2::Init() noexcept {
  return SuccessExecutionResult();
}

ExecutionResult HttpConnectionPoolV2::Run() noexcept {
  is_running_ = true;
  return SuccessExecutionResult();
}

ExecutionResult HttpConnectionPoolV2::Stop() noexcept {
  is_running_ = false;
  vector<string> keys;
  auto execution_result = connections_.Keys(keys);
  if (!execution_result.Successful()) {
    return execution_result;
  }

  ExecutionResult first_failure = SuccessExecutionResult();
  for (const auto& key : keys) {
    shared_ptr<HttpConnectionPoolEntry> entry;
    execution_result = connections_.Find(key, entry);
    if (!execution_result.Successful()) {
      // A concurrent GetConnection() that failed initial setup may have erased
      // the key between Keys() and Find(); continue stopping remaining entries.
      continue;
    }

    std::lock_guard init_lock(entry->init_mutex);
    for (auto& connection : entry->http_connections) {
      auto lock = connection->LockRecycle();
      execution_result = connection->Stop();
      if (!execution_result.Successful() && first_failure.Successful()) {
        first_failure = execution_result;
      }
    }
  }

  return first_failure;
}

shared_ptr<HttpConnectionV2> HttpConnectionPoolV2::CreateHttpConnection(
    string host, string service, bool is_https,
    TimeDuration http2_read_timeout_in_sec) {
  return make_shared<HttpConnectionV2>(async_executor_, host, service, is_https,
                                       http2_read_timeout_in_sec);
}

ExecutionResult HttpConnectionPoolV2::GetConnection(
    const shared_ptr<Uri>& uri,
    shared_ptr<HttpConnectionV2>& connection) noexcept {
  if (!is_running_ || max_connections_per_host_ == 0) {
    return FailureExecutionResult(
        errors::SC_HTTP2_CLIENT_CONNECTION_POOL_IS_NOT_AVAILABLE);
  }

  error_code ec;
  string scheme;
  string host;
  string service;
  if (host_service_from_uri(ec, scheme, host, service, *uri)) {
    return FailureExecutionResult(errors::SC_HTTP2_CLIENT_INVALID_URI);
  }

  to_lower(scheme);
  // TODO: remove support of non-https
  bool is_https = false;
  if (scheme == kHttpsTag) {
    is_https = true;
  } else if (scheme == kHttpTag) {
    is_https = false;
  } else {
    return FailureExecutionResult(errors::SC_HTTP2_CLIENT_INVALID_URI);
  }

  auto http_connection_entry = make_shared<HttpConnectionPoolEntry>();
  auto pair = std::make_pair(host + ":" + service, http_connection_entry);
  if (connections_.Insert(pair, http_connection_entry).Successful()) {
    std::lock_guard init_lock(http_connection_entry->init_mutex);
    if (!is_running_) {
      connections_.Erase(pair.first);
      return FailureExecutionResult(
          errors::SC_HTTP2_CLIENT_CONNECTION_POOL_IS_NOT_AVAILABLE);
    }

    for (size_t i = 0; i < max_connections_per_host_; ++i) {
      auto http_connection = CreateHttpConnection(host, service, is_https,
                                                  http2_read_timeout_in_sec_);
      http_connection_entry->http_connections.push_back(http_connection);
      auto execution_result = http_connection->Init();

      if (!execution_result.Successful()) {
        // Stop the connections already created before.
        http_connection_entry->http_connections.pop_back();
        for (auto& existing_connection :
             http_connection_entry->http_connections) {
          existing_connection->Stop();
        }
        http_connection_entry->http_connections.clear();
        connections_.Erase(pair.first);
        return execution_result;
      }

      execution_result = http_connection->Run();
      if (!execution_result.Successful()) {
        // Stop the initialized connection and all previously started ones.
        for (auto& existing_connection :
             http_connection_entry->http_connections) {
          existing_connection->Stop();
        }
        http_connection_entry->http_connections.clear();
        connections_.Erase(pair.first);
        return execution_result;
      }
      SCP_INFO(kHttpConnectionV2, kZeroUuid,
               "Successfully initialized a connection %p for %s",
               http_connection.get(), pair.first.c_str());
    }
    http_connection_entry->is_initialized.store(true,
                                                std::memory_order_release);
  }

  if (!http_connection_entry->is_initialized.load(std::memory_order_acquire)) {
    return RetryExecutionResult(
        errors::SC_HTTP2_CLIENT_NO_CONNECTION_ESTABLISHED);
  }

  auto value = http_connection_entry->order_counter.fetch_add(1);
  auto connections_index = value % max_connections_per_host_;
  connection = http_connection_entry->http_connections.at(connections_index);

  const bool was_dropped = connection->IsDropped();
  if (was_dropped) {
    RecycleConnection(connection);
  }

  // If the selected connection is not ready (dropped, mid-recycle, or still
  // completing a TCP/TLS handshake), prefer another connection that is ready so
  // the caller's request execution attempt does not go to waste.
  if (!connection->IsReady()) {
    size_t cur_index = connections_index;
    for (size_t i = 0; i < http_connection_entry->http_connections.size();
         i++) {
      auto http_connection = http_connection_entry->http_connections[cur_index];
      if (http_connection->IsReady()) {
        connection = http_connection;
        break;
      }
      cur_index = (cur_index + 1) % max_connections_per_host_;
    }
    if (was_dropped && !connection->IsReady()) {
      return RetryExecutionResult(
          errors::SC_HTTP2_CLIENT_HTTP_CONNECTION_NOT_READY);
    }
  }

  return SuccessExecutionResult();
}

void HttpConnectionPoolV2::RecycleConnection(
    std::shared_ptr<HttpConnectionV2>& connection) noexcept {
  auto lock = connection->TryLockRecycle();
  if (!lock.owns_lock()) {
    return;
  }

  if (!is_running_ || !connection->IsDropped()) {
    return;
  }

  auto execution_result = connection->Stop();
  if (!execution_result.Successful()) {
    SCP_ERROR(kHttpConnectionV2, kZeroUuid, execution_result,
              "Failed to stop connection %p during recycle.", connection.get());
    connection->MarkDropped();
    return;
  }

  // Re-check before starting a fresh TLS context / resolver / worker thread
  // in case Stop() ran concurrently while Stop() above was draining.
  if (!is_running_) {
    return;
  }

  connection->Reset();

  execution_result = connection->Init();
  if (!execution_result.Successful()) {
    SCP_ERROR(kHttpConnectionV2, kZeroUuid, execution_result,
              "Failed to initialize connection %p during recycle.",
              connection.get());
    connection->Stop();
    connection->MarkDropped();
    return;
  }

  if (!is_running_) {
    connection->Stop();
    return;
  }

  execution_result = connection->Run();
  if (!execution_result.Successful()) {
    SCP_ERROR(kHttpConnectionV2, kZeroUuid, execution_result,
              "Failed to run connection %p during recycle.", connection.get());
    connection->Stop();
    connection->MarkDropped();
    return;
  }

  SCP_INFO(kHttpConnectionV2, common::kZeroUuid,
           "Successfully recycled connection %p", connection.get());
}
}  // namespace google::scp::core
