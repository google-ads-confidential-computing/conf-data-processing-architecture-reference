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
#include "http_connection_v2.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <exception>
#include <limits>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <utility>
#include <vector>

#include <boost/asio.hpp>
#include <boost/date_time/posix_time/posix_time_duration.hpp>
#include <boost/system/error_code.hpp>
#include <boost/system/system_error.hpp>
#include <nghttp2/asio_http2.h>
#include <nghttp2/asio_http2_client.h>
#include <nghttp2/nghttp2.h>

#include "cc/core/common/global_logger/src/global_logger.h"
#include "cc/core/common/uuid/src/uuid.h"
#include "cc/core/interface/async_context.h"
#include "cc/core/interface/http_client_interface.h"
#include "cc/core/utils/src/http.h"
#include "public/core/interface/execution_result.h"

#include "error_codes.h"

using boost::asio::executor_work_guard;
using boost::asio::io_context;
using boost::asio::io_service;
using boost::asio::make_work_guard;
using boost::asio::post;
using boost::asio::ip::tcp;
using boost::asio::ssl::context;
using boost::posix_time::seconds;
using boost::system::error_code;
using google::scp::core::common::kZeroUuid;
using google::scp::core::common::ToString;
using google::scp::core::common::Uuid;
using google::scp::core::utils::GetEscapedUriWithQuery;
using nghttp2::asio_http2::header_map;
using nghttp2::asio_http2::client::configure_tls_context;
using nghttp2::asio_http2::client::response;
using nghttp2::asio_http2::client::session;
using std::make_pair;
using std::make_shared;
using std::make_unique;
using std::shared_ptr;
using std::string;
using std::to_string;
using std::vector;

static constexpr char kContentLengthHeader[] = "content-length";
static constexpr char kHttp2ClientV2[] = "Http2ClientV2";
static constexpr char kHttpMethodGetTag[] = "GET";
static constexpr char kHttpMethodPostTag[] = "POST";
// Fits safely in both boost::posix_time::seconds (int64 micro/nanosecond
// ticks) and std::chrono::seconds without overflow, and catches negative
// signed durations implicitly converted to unsigned TimeDuration.
static constexpr google::scp::core::TimeDuration kMaxHttp2TimeoutInSeconds =
    std::numeric_limits<int32_t>::max();

namespace google::scp::core {
HttpConnectionV2::HttpConnectionV2(
    const shared_ptr<AsyncExecutorInterface>& async_executor,
    const string& host, const string& service, bool is_https,
    TimeDuration http2_read_timeout_in_sec)
    : async_executor_(async_executor),
      host_(host),
      service_(service),
      is_https_(is_https),
      http2_read_timeout_in_sec_(http2_read_timeout_in_sec),
      state_(State::kStopped) {}

HttpConnectionV2::~HttpConnectionV2() {
  HttpConnectionV2::Stop();
}

ExecutionResult HttpConnectionV2::Init() noexcept {
  std::lock_guard transition_lock(state_transition_mutex_);
  // Ensure any prior incarnation is torn down cleanly before re-initializing.
  if (worker_ || io_service_ || session_ || work_guard_ || tls_context_) {
    auto stop_result = StopLocked();
    if (!stop_result.Successful()) {
      return stop_result;
    }
  }

  if (http2_read_timeout_in_sec_ == 0 ||
      http2_read_timeout_in_sec_ > kMaxHttp2TimeoutInSeconds) {
    auto result = FailureExecutionResult(
        errors::SC_HTTP2_CLIENT_CONNECTION_INITIALIZATION_FAILED);
    SCP_ERROR(kHttp2ClientV2, kZeroUuid, result,
              "Invalid http2_read_timeout_in_sec=%llu (must be in [1, %llu]).",
              static_cast<unsigned long long>(http2_read_timeout_in_sec_),
              static_cast<unsigned long long>(kMaxHttp2TimeoutInSeconds));
    return result;
  }

  try {
    // Declare resources in dependency order so stack unwinding on exception
    // destroys them in reverse order (session -> work_guard -> io_service ->
    // tls_context).
    auto new_tls_context = make_unique<context>(context::sslv23);
    new_tls_context->set_default_verify_paths();
    error_code ec;
    configure_tls_context(ec, *new_tls_context);
    if (ec.failed()) {
      auto result =
          FailureExecutionResult(errors::SC_HTTP2_CLIENT_TLS_CTX_ERROR);
      SCP_ERROR(kHttp2ClientV2, kZeroUuid, result,
                "Failed to initialize with tls ctx error %d and message %s.",
                ec.value(), ec.message().c_str());
      return result;
    }

    auto new_io_service = make_shared<io_service>();
    auto new_work_guard =
        make_unique<executor_work_guard<io_context::executor_type>>(
            make_work_guard(new_io_service->get_executor()));

    const auto timeout =
        seconds(static_cast<int64_t>(http2_read_timeout_in_sec_));
    shared_ptr<session> new_session;
    if (is_https_) {
      new_session = make_shared<session>(*new_io_service, *new_tls_context,
                                         host_, service_, timeout);
    } else {
      new_session =
          make_shared<session>(*new_io_service, host_, service_, timeout);
    }

    new_session->read_timeout(timeout);

    {
      std::unique_lock lock(lifecycle_mutex_);
      const uint64_t new_generation = generation_.fetch_add(1) + 1;
      state_.store(State::kInitialized, std::memory_order_release);
      has_inbound_activity_ = false;
      last_inbound_activity_ = std::chrono::steady_clock::time_point{};
      consecutive_stream_timeouts_ = 0;
      tls_context_ = std::move(new_tls_context);
      io_service_ = std::move(new_io_service);
      work_guard_ = std::move(new_work_guard);
      session_ = std::move(new_session);
      session_->on_connect(
          [this, new_generation](tcp::resolver::iterator endpoint_it) {
            OnConnectionCreated(new_generation, endpoint_it);
          });
      session_->on_error([this, new_generation](const error_code& error) {
        OnConnectionError(new_generation, error);
      });
    }

    SCP_INFO(kHttp2ClientV2, kZeroUuid, "Initialized connection with ID: %p",
             this);
    return SuccessExecutionResult();
  } catch (const boost::system::system_error& e) {
    auto result = FailureExecutionResult(
        errors::SC_HTTP2_CLIENT_CONNECTION_INITIALIZATION_FAILED);
    SCP_ERROR(kHttp2ClientV2, kZeroUuid, result,
              "Failed to initialize (code=%d, message=%s).", e.code().value(),
              e.what());
    return result;
  } catch (const std::exception& e) {
    auto result = FailureExecutionResult(
        errors::SC_HTTP2_CLIENT_CONNECTION_INITIALIZATION_FAILED);
    SCP_ERROR(kHttp2ClientV2, kZeroUuid, result,
              "Failed to initialize with exception: %s.", e.what());
    return result;
  } catch (...) {
    auto result = FailureExecutionResult(
        errors::SC_HTTP2_CLIENT_CONNECTION_INITIALIZATION_FAILED);
    SCP_ERROR(kHttp2ClientV2, kZeroUuid, result, "Failed to initialize.");
    return result;
  }
}

ExecutionResult HttpConnectionV2::Run() noexcept {
  std::lock_guard transition_lock(state_transition_mutex_);
  shared_ptr<io_service> io_service_to_run;
  uint64_t generation = 0;
  {
    std::unique_lock lock(lifecycle_mutex_);
    const State current_state = state_.load(std::memory_order_acquire);
    if (worker_ && (current_state == State::kConnecting ||
                    current_state == State::kReady)) {
      return SuccessExecutionResult();
    }
    if (current_state != State::kInitialized || !io_service_ || !session_) {
      auto result = FailureExecutionResult(
          errors::SC_HTTP2_CLIENT_CONNECTION_INITIALIZATION_FAILED);
      SCP_ERROR(kHttp2ClientV2, kZeroUuid, result,
                "Cannot run connection %p in state %d.", this,
                static_cast<int>(current_state));
      return result;
    }
    io_service_to_run = io_service_;
    generation = generation_.load();
    // Transition before starting the worker thread so an immediate
    // OnConnectionCreated()/OnConnectionError() callback is never overwritten.
    state_.store(State::kConnecting, std::memory_order_release);
  }

  auto rollback_run_state = [&](bool worker_started) noexcept {
    std::unique_lock lock(lifecycle_mutex_);
    if (worker_started) {
      state_.store(State::kDropped, std::memory_order_release);
    } else {
      State expected = State::kConnecting;
      state_.compare_exchange_strong(expected, State::kInitialized,
                                     std::memory_order_acq_rel);
    }
  };

  shared_ptr<std::thread> worker;
  try {
    worker = make_shared<std::thread>([this, io_service_to_run, generation]() {
      try {
        io_service_to_run->run();
      } catch (const boost::system::system_error& e) {
        SCP_ERROR(
            kHttp2ClientV2, kZeroUuid,
            FailureExecutionResult(errors::SC_HTTP2_CLIENT_CONNECTION_DROPPED),
            "Worker thread for connection %p threw system_error "
            "(code=%d, message=%s).",
            this, e.code().value(), e.what());
        OnConnectionError(generation, e.code());
      } catch (const std::exception& e) {
        SCP_ERROR(
            kHttp2ClientV2, kZeroUuid,
            FailureExecutionResult(errors::SC_HTTP2_CLIENT_CONNECTION_DROPPED),
            "Worker thread for connection %p threw exception: %s.", this,
            e.what());
        OnConnectionError(generation,
                          boost::system::errc::make_error_code(
                              boost::system::errc::operation_canceled));
      } catch (...) {
        SCP_ERROR(
            kHttp2ClientV2, kZeroUuid,
            FailureExecutionResult(errors::SC_HTTP2_CLIENT_CONNECTION_DROPPED),
            "Worker thread for connection %p threw unknown exception.", this);
        OnConnectionError(generation,
                          boost::system::errc::make_error_code(
                              boost::system::errc::operation_canceled));
      }
    });
    std::unique_lock lock(lifecycle_mutex_);
    worker_ = std::move(worker);
    return SuccessExecutionResult();
  } catch (const std::exception& e) {
    bool worker_started = false;
    if (worker && worker->joinable()) {
      worker_started = true;
      io_service_to_run->stop();
      worker->join();
    }
    rollback_run_state(worker_started);
    auto result = FailureExecutionResult(
        errors::SC_HTTP2_CLIENT_CONNECTION_INITIALIZATION_FAILED);
    SCP_ERROR(kHttp2ClientV2, kZeroUuid, result,
              "Failed to start worker thread for connection %p: %s.", this,
              e.what());
    return result;
  } catch (...) {
    bool worker_started = false;
    if (worker && worker->joinable()) {
      worker_started = true;
      io_service_to_run->stop();
      worker->join();
    }
    rollback_run_state(worker_started);
    auto result = FailureExecutionResult(
        errors::SC_HTTP2_CLIENT_CONNECTION_INITIALIZATION_FAILED);
    SCP_ERROR(kHttp2ClientV2, kZeroUuid, result,
              "Failed to start worker thread for connection %p.", this);
    return result;
  }
}

ExecutionResult HttpConnectionV2::Stop() noexcept {
  std::lock_guard transition_lock(state_transition_mutex_);
  return StopLocked();
}

ExecutionResult HttpConnectionV2::StopLocked() noexcept {
  shared_ptr<io_service> io_service_to_stop;
  std::unique_ptr<executor_work_guard<io_context::executor_type>>
      work_guard_to_stop;
  shared_ptr<session> session_to_stop;
  shared_ptr<std::thread> worker_to_join;
  std::unique_ptr<context> tls_context_to_stop;

  {
    std::unique_lock lock(lifecycle_mutex_);
    auto mark_stopped_unless_dropped = [&]() noexcept {
      if (state_.load(std::memory_order_relaxed) != State::kDropped) {
        state_.store(State::kStopped, std::memory_order_release);
      }
    };
    if (worker_ && worker_->get_id() == std::this_thread::get_id()) {
      // Avoid joining the worker thread from itself (which would deadlock or
      // throw resource_deadlock_would_occur). Signal io_service to stop and
      // keep resources owned so the caller's thread can join in Stop() or
      // ~HttpConnectionV2().
      mark_stopped_unless_dropped();
      generation_.fetch_add(1);
      if (work_guard_) {
        work_guard_->reset();
      }
      if (io_service_) {
        io_service_->stop();
      }
      auto result = FailureExecutionResult(
          errors::SC_HTTP2_CLIENT_CONNECTION_STOP_FAILED);
      SCP_ERROR(kHttp2ClientV2, kZeroUuid, result,
                "Stop() called re-entrantly from worker thread on connection "
                "%p.",
                this);
      return result;
    }

    mark_stopped_unless_dropped();
    generation_.fetch_add(1);
    io_service_to_stop = std::move(io_service_);
    work_guard_to_stop = std::move(work_guard_);
    session_to_stop = std::move(session_);
    worker_to_join = std::move(worker_);
    tls_context_to_stop = std::move(tls_context_);
  }

  auto finish_teardown = [&]() noexcept {
    // Cancel pending timers and callbacks strictly after the worker thread has
    // stopped and before dropping session_to_stop / io_service_to_stop. Note
    // that nghttp2's pending Asio handlers inside io_service_to_stop hold
    // shared_ptr<session_impl>, so ~session_impl() (and stream on_close
    // callbacks) may run during io_service_to_stop.reset() rather than
    // session_to_stop.reset().
    CancelPendingTimers();
    CancelPendingCallbacks();
    has_inbound_activity_ = false;
    last_inbound_activity_ = std::chrono::steady_clock::time_point{};
    consecutive_stream_timeouts_ = 0;

    // Destroy in strict reverse dependency order:
    // session -> work_guard -> io_service -> tls_context.
    session_to_stop.reset();
    work_guard_to_stop.reset();
    io_service_to_stop.reset();
    tls_context_to_stop.reset();
  };

  auto handle_stop_failure = [&]() noexcept {
    if (work_guard_to_stop) {
      work_guard_to_stop->reset();
    }
    if (io_service_to_stop) {
      io_service_to_stop->stop();
    }
    bool worker_stopped = !worker_to_join || !worker_to_join->joinable();
    if (!worker_stopped &&
        worker_to_join->get_id() != std::this_thread::get_id()) {
      try {
        worker_to_join->join();
        worker_stopped = true;
      } catch (...) {
        worker_stopped = false;
      }
    }
    if (worker_stopped) {
      finish_teardown();
    } else {
      // Preserve live resources rather than destroying them under a running
      // thread or invoking std::terminate() on an unjoined std::thread.
      std::unique_lock lock(lifecycle_mutex_);
      io_service_ = std::move(io_service_to_stop);
      work_guard_ = std::move(work_guard_to_stop);
      session_ = std::move(session_to_stop);
      worker_ = std::move(worker_to_join);
      tls_context_ = std::move(tls_context_to_stop);
    }
  };

  try {
    if (io_service_to_stop) {
      if (worker_to_join && session_to_stop) {
        // Post session->shutdown in io_service to make sure only the worker
        // thread touches session. Capture by weak_ptr to prevent reference
        // cycles if io_service stops before the handler runs.
        std::weak_ptr<session> weak_session = session_to_stop;
        post(*io_service_to_stop, [weak_session]() {
          if (auto active_session = weak_session.lock()) {
            active_session->shutdown();
            SCP_INFO(kHttp2ClientV2, kZeroUuid, "Session is being shutdown.");
          }
        });
      }

      if (work_guard_to_stop) {
        work_guard_to_stop->reset();
      }

      if (worker_to_join) {
        // Post io_service->stop to make sure previous tasks complete before
        // stopping io_service. Capture by weak_ptr to avoid reference cycles.
        std::weak_ptr<io_service> weak_io_service = io_service_to_stop;
        post(*io_service_to_stop, [weak_io_service]() {
          if (auto active_io_service = weak_io_service.lock()) {
            active_io_service->stop();
            SCP_INFO(kHttp2ClientV2, kZeroUuid, "IO service is stopping.");
          }
        });
      }
    }

    if (worker_to_join && worker_to_join->joinable()) {
      worker_to_join->join();
    }

    finish_teardown();
    return SuccessExecutionResult();
  } catch (const std::exception& e) {
    auto result =
        FailureExecutionResult(errors::SC_HTTP2_CLIENT_CONNECTION_STOP_FAILED);
    SCP_ERROR(kHttp2ClientV2, kZeroUuid, result,
              "Failed to stop connection %p with exception: %s.", this,
              e.what());
    handle_stop_failure();
    return result;
  } catch (...) {
    auto result =
        FailureExecutionResult(errors::SC_HTTP2_CLIENT_CONNECTION_STOP_FAILED);
    SCP_ERROR(kHttp2ClientV2, kZeroUuid, result,
              "Failed to stop connection %p.", this);
    handle_stop_failure();
    return result;
  }
}

void HttpConnectionV2::OnConnectionCreated(uint64_t generation,
                                           tcp::resolver::iterator) noexcept {
  {
    std::unique_lock lock(lifecycle_mutex_);
    if (generation != generation_.load() ||
        state_.load(std::memory_order_acquire) != State::kConnecting) {
      return;
    }
    state_.store(State::kReady, std::memory_order_release);
  }
  SCP_INFO(kHttp2ClientV2, kZeroUuid,
           "Connection %p for host %s is established.", this, host_.c_str());
}

void HttpConnectionV2::OnConnectionError(uint64_t generation,
                                         const error_code& ec) noexcept {
  bool already_dropped = false;
  {
    std::unique_lock lock(lifecycle_mutex_);
    if (generation != generation_.load()) {
      return;
    }
    already_dropped =
        state_.exchange(State::kDropped, std::memory_order_acq_rel) ==
        State::kDropped;
  }

  if (!already_dropped) {
    auto failure =
        FailureExecutionResult(errors::SC_HTTP2_CLIENT_CONNECTION_DROPPED);
    SCP_ERROR(kHttp2ClientV2, kZeroUuid, failure,
              "Connection %p for host %s got an error (code=%d, message=%s).",
              this, host_.c_str(), ec.value(), ec.message().c_str());
  }

  CancelPendingTimers();
  CancelPendingCallbacks();
}

void HttpConnectionV2::FinishHttpContext(
    const ExecutionResult& result,
    AsyncContext<HttpRequest, HttpResponse>& http_context) noexcept {
  if (async_executor_) {
    FinishContext(result, http_context, async_executor_);
  } else {
    http_context.result = result;
    http_context.Finish();
  }
}

void HttpConnectionV2::TouchRequestActivity(const Uuid& request_id) noexcept {
  auto it = pending_request_timers_.find(request_id);
  if (it == pending_request_timers_.end()) {
    return;
  }
  const auto now = std::chrono::steady_clock::now();
  it->second.last_activity = now;
  has_inbound_activity_ = true;
  last_inbound_activity_ = now;
  consecutive_stream_timeouts_ = 0;
}

void HttpConnectionV2::CancelPendingTimer(const Uuid& request_id) noexcept {
  auto it = pending_request_timers_.find(request_id);
  if (it == pending_request_timers_.end()) {
    return;
  }
  auto timer = std::move(it->second.timer);
  pending_request_timers_.erase(it);
  if (timer) {
    error_code ignored_ec;
    timer->cancel(ignored_ec);
  }
}

void HttpConnectionV2::CancelPendingTimers() noexcept {
  auto timers = std::move(pending_request_timers_);
  pending_request_timers_.clear();
  for (auto& [request_id, entry] : timers) {
    if (entry.timer) {
      error_code ignored_ec;
      entry.timer->cancel(ignored_ec);
    }
  }
}

void HttpConnectionV2::CancelPendingCallbacks() noexcept {
  vector<Uuid> keys;
  auto execution_result = pending_network_calls_.Keys(keys);
  if (!execution_result.Successful()) {
    SCP_ERROR(kHttp2ClientV2, kZeroUuid, execution_result,
              "Cannot get the list of pending callbacks for the connection.");
    return;
  }

  for (auto key : keys) {
    AsyncContext<HttpRequest, HttpResponse> http_context;
    execution_result = pending_network_calls_.Find(key, http_context);

    if (!execution_result.Successful()) {
      SCP_ERROR(kHttp2ClientV2, kZeroUuid, execution_result,
                "Cannot get the callback for the pending call connection.");
      continue;
    }

    // If Erase() failed, which means the context has been Finished.
    if (!pending_network_calls_.Erase(key).Successful()) {
      continue;
    }

    // The http_context should retry if the connection is dropped causing the
    // connection to be recycled.
    if (state_.load(std::memory_order_acquire) == State::kDropped) {
      http_context.result =
          RetryExecutionResult(errors::SC_HTTP2_CLIENT_CONNECTION_DROPPED);
    } else {
      http_context.result =
          FailureExecutionResult(errors::SC_HTTP2_CLIENT_CONNECTION_DROPPED);
    }

    SCP_ERROR_CONTEXT(kHttp2ClientV2, http_context, http_context.result,
                      "Pending callback context is dropped.");
    FinishHttpContext(http_context.result, http_context);
  }
}

void HttpConnectionV2::Reset() noexcept {
  std::lock_guard transition_lock(state_transition_mutex_);
  if (worker_ || io_service_ || session_ || work_guard_ || tls_context_) {
    if (!StopLocked().Successful()) {
      return;
    }
  }
  std::unique_lock lock(lifecycle_mutex_);
  generation_.fetch_add(1);
  state_.store(State::kStopped, std::memory_order_release);
  has_inbound_activity_ = false;
  last_inbound_activity_ = std::chrono::steady_clock::time_point{};
  consecutive_stream_timeouts_ = 0;
}

void HttpConnectionV2::MarkDropped() noexcept {
  std::unique_lock lock(lifecycle_mutex_);
  state_.store(State::kDropped, std::memory_order_release);
}

std::unique_lock<std::mutex> HttpConnectionV2::TryLockRecycle() {
  return std::unique_lock<std::mutex>(recycle_mutex_, std::try_to_lock);
}

std::unique_lock<std::mutex> HttpConnectionV2::LockRecycle() {
  return std::unique_lock<std::mutex>(recycle_mutex_);
}

bool HttpConnectionV2::IsDropped() noexcept {
  return state_.load(std::memory_order_acquire) == State::kDropped;
}

bool HttpConnectionV2::IsReady() noexcept {
  return state_.load(std::memory_order_acquire) == State::kReady;
}

ExecutionResult HttpConnectionV2::Execute(
    AsyncContext<HttpRequest, HttpResponse>& http_context) noexcept {
  std::shared_lock lock(lifecycle_mutex_);
  if (state_.load(std::memory_order_acquire) != State::kReady || !io_service_ ||
      !session_) {
    auto failure =
        RetryExecutionResult(errors::SC_HTTP2_CLIENT_NO_CONNECTION_ESTABLISHED);
    SCP_ERROR_CONTEXT(kHttp2ClientV2, http_context, failure,
                      "The connection isn't ready.");
    return failure;
  }

  // This call needs to pass, otherwise there will be orphaned context when
  // connection drop happens.
  auto request_id = Uuid::GenerateUuid();
  auto pair = make_pair(request_id, http_context);
  auto execution_result = pending_network_calls_.Insert(pair, http_context);
  if (!execution_result.Successful()) {
    return execution_result;
  }

  const uint64_t generation = generation_.load();
  std::weak_ptr<io_service> weak_io_service = io_service_;
  std::weak_ptr<session> weak_session = session_;
  post(*io_service_, [this, http_context, request_id, generation,
                      weak_io_service, weak_session]() mutable {
    SendHttpRequest(request_id, http_context, generation,
                    std::move(weak_io_service), std::move(weak_session));
  });
  return SuccessExecutionResult();
}

void HttpConnectionV2::SendHttpRequest(
    Uuid& request_id, AsyncContext<HttpRequest, HttpResponse>& http_context,
    uint64_t generation, std::weak_ptr<io_service> weak_io_service,
    std::weak_ptr<session> weak_session) noexcept {
  auto active_io_service = weak_io_service.lock();
  auto active_session = weak_session.lock();
  if (generation != generation_.load() || !active_io_service ||
      !active_session ||
      state_.load(std::memory_order_acquire) != State::kReady) {
    if (pending_network_calls_.Erase(request_id).Successful()) {
      // Match CancelPendingCallbacks(): retry only when the connection was
      // dropped (e.g. recycle/error), and fail cleanly on explicit Stop().
      ExecutionResult result =
          FailureExecutionResult(errors::SC_HTTP2_CLIENT_CONNECTION_DROPPED);
      if (state_.load(std::memory_order_acquire) == State::kDropped) {
        result =
            RetryExecutionResult(errors::SC_HTTP2_CLIENT_CONNECTION_DROPPED);
      }
      SCP_ERROR_CONTEXT(kHttp2ClientV2, http_context, result,
                        "Connection %p is no longer ready before sending "
                        "request.",
                        this);
      FinishHttpContext(result, http_context);
    }
    return;
  }

  string method;
  if (http_context.request->method == HttpMethod::GET) {
    method = kHttpMethodGetTag;
  } else if (http_context.request->method == HttpMethod::POST) {
    method = kHttpMethodPostTag;
  } else {
    if (!pending_network_calls_.Erase(request_id).Successful()) {
      return;
    }

    http_context.result = FailureExecutionResult(
        errors::SC_HTTP2_CLIENT_HTTP_METHOD_NOT_SUPPORTED);
    SCP_ERROR_CONTEXT(kHttp2ClientV2, http_context, http_context.result,
                      "Failed as request method not supported.");
    FinishHttpContext(http_context.result, http_context);
    return;
  }

  // Copy headers
  header_map headers;
  if (http_context.request->headers) {
    for (const auto& [header, value] : *http_context.request->headers) {
      headers.insert({header, {value, false}});
    }
  }

  // TODO: handle large data, avoid copy
  string body;
  if (http_context.request->body.length > 0) {
    body = {http_context.request->body.bytes->begin(),
            http_context.request->body.bytes->end()};
  }

  // Erase the header if it is already present.
  headers.erase(kContentLengthHeader);
  headers.insert(
      {string(kContentLengthHeader), {std::to_string(body.length()), false}});

  // Erase the header if it is already present.
  headers.erase(kClientActivityIdHeader);
  headers.insert({string(kClientActivityIdHeader),
                  {ToString(http_context.activity_id), false}});

  auto uri = GetEscapedUriWithQuery(*http_context.request);
  if (!uri.Successful()) {
    if (!pending_network_calls_.Erase(request_id).Successful()) {
      return;
    }

    SCP_ERROR_CONTEXT(kHttp2ClientV2, http_context, uri.result(),
                      "Failed escaping URI.");
    FinishHttpContext(uri.result(), http_context);
    return;
  }

  error_code ec;
  auto http_request =
      active_session->submit(ec, method, uri.value(), body, headers);
  if (ec.failed() || !http_request) {
    if (!pending_network_calls_.Erase(request_id).Successful()) {
      return;
    }

    http_context.result = RetryExecutionResult(
        errors::SC_HTTP2_CLIENT_FAILED_TO_ISSUE_HTTP_REQUEST);
    SCP_ERROR_CONTEXT(kHttp2ClientV2, http_context, http_context.result,
                      "Http request for %s failed for the client with error "
                      "code %d and error message %s!",
                      uri.value().c_str(), ec.value(), ec.message().c_str());

    OnConnectionError(generation, ec);
    active_session->shutdown();
    FinishHttpContext(http_context.result, http_context);
    return;
  }

  SCP_DEBUG_CONTEXT(kHttp2ClientV2, http_context,
                    "Sending http request for %s.", uri.value().c_str());
  http_context.response = make_shared<HttpResponse>();
  http_request->on_response(
      [this, request_id, http_context](const response& http_response) mutable {
        OnResponseCallback(request_id, http_context, http_response);
      });
  http_request->on_close(
      [this, request_id, http_context](uint32_t error_code) mutable {
        OnRequestResponseClosed(request_id, http_context, error_code);
      });

  // Guard against the request already having been cancelled/finished inside
  // submit() (e.g. nghttp2 calling on_error during synchronous signal_write())
  // or a concurrent Stop()/MarkDropped(), without constructing a throwaway
  // AsyncContext (which invokes Uuid::GenerateUuid()) or taking an exclusive
  // ConcurrentMap bucket lock on every request.
  if (generation != generation_.load() ||
      state_.load(std::memory_order_acquire) != State::kReady) {
    return;
  }

  // Arm a per-stream idle read timeout timer so an individual stalled HTTP/2
  // stream cannot hang indefinitely even while other streams keep the
  // connection active. Incoming response headers/body chunks bump last_activity
  // so active streaming responses are not aborted by a hard wall-clock limit.
  const auto timeout =
      std::chrono::seconds(static_cast<int64_t>(http2_read_timeout_in_sec_));
  const auto now = std::chrono::steady_clock::now();
  auto timer =
      make_shared<boost::asio::steady_timer>(*active_io_service, now + timeout);
  PendingRequestTimer entry;
  entry.timer = timer;
  entry.last_activity = now;
  entry.http_request = http_request;
  pending_request_timers_.emplace(request_id, std::move(entry));
  ScheduleRequestTimerWait(timer, request_id, http_context, generation,
                           std::move(weak_session));
}

void HttpConnectionV2::ScheduleRequestTimerWait(
    const shared_ptr<boost::asio::steady_timer>& timer, const Uuid& request_id,
    AsyncContext<HttpRequest, HttpResponse> http_context, uint64_t generation,
    std::weak_ptr<session> weak_session) noexcept {
  timer->async_wait([this, request_id, http_context = std::move(http_context),
                     generation, weak_session = std::move(weak_session)](
                        const error_code& timer_ec) mutable {
    if (timer_ec == boost::asio::error::operation_aborted) {
      return;
    }
    OnRequestTimeout(request_id, http_context, generation,
                     std::move(weak_session));
  });
}

void HttpConnectionV2::OnRequestTimeout(
    const Uuid& request_id,
    AsyncContext<HttpRequest, HttpResponse>& http_context, uint64_t generation,
    std::weak_ptr<session> weak_session) noexcept {
  auto it = pending_request_timers_.find(request_id);
  if (it == pending_request_timers_.end()) {
    return;
  }
  if (generation != generation_.load()) {
    pending_request_timers_.erase(it);
    return;
  }

  const auto now = std::chrono::steady_clock::now();
  const auto timeout =
      std::chrono::seconds(static_cast<int64_t>(http2_read_timeout_in_sec_));
  const auto deadline = it->second.last_activity + timeout;
  if (now < deadline) {
    // This stream received response headers/data since the timer was last
    // armed; re-arm until the remaining idle window expires.
    auto timer = it->second.timer;
    if (timer) {
      timer->expires_at(deadline);
      ScheduleRequestTimerWait(timer, request_id, http_context, generation,
                               std::move(weak_session));
      return;
    }
  }

  const auto* timed_out_request = it->second.http_request;
  pending_request_timers_.erase(it);
  if (!pending_network_calls_.Erase(request_id).Successful()) {
    return;
  }

  http_context.response.reset();
  http_context.result =
      RetryExecutionResult(errors::SC_HTTP2_CLIENT_HTTP_STATUS_REQUEST_TIMEOUT);

  ++consecutive_stream_timeouts_;
  const bool has_recent_inbound_activity =
      has_inbound_activity_ && (now - last_inbound_activity_) < timeout;
  const bool drop_connection =
      !has_recent_inbound_activity ||
      consecutive_stream_timeouts_ >= kMaxConsecutiveStreamTimeouts;

  if (drop_connection) {
    SCP_ERROR_CONTEXT(
        kHttp2ClientV2, http_context, http_context.result,
        "Http request timed out after %llu seconds idle on connection %p for "
        "host %s (consecutive_timeouts=%u, recent_inbound_activity=%d); "
        "dropping connection.",
        static_cast<unsigned long long>(http2_read_timeout_in_sec_), this,
        host_.c_str(), consecutive_stream_timeouts_,
        has_recent_inbound_activity ? 1 : 0);
    OnConnectionError(generation, boost::asio::error::timed_out);
    if (auto active_session = weak_session.lock()) {
      active_session->shutdown();
    }
  } else {
    SCP_ERROR_CONTEXT(
        kHttp2ClientV2, http_context, http_context.result,
        "Http request stream timed out after %llu seconds idle on active "
        "connection %p for host %s (consecutive_timeouts=%u); cancelling only "
        "stalled stream.",
        static_cast<unsigned long long>(http2_read_timeout_in_sec_), this,
        host_.c_str(), consecutive_stream_timeouts_);
    if (auto active_session = weak_session.lock()) {
      if (timed_out_request != nullptr) {
        // active_session keeps session_impl alive and pending_network_calls_
        // Erase succeeded on this worker thread, so on_close has not freed the
        // stream yet. Do not access timed_out_request after cancel().
        timed_out_request->cancel(NGHTTP2_CANCEL);
      }
    }
  }
  FinishHttpContext(http_context.result, http_context);
}

void HttpConnectionV2::OnRequestResponseClosed(
    Uuid& request_id, AsyncContext<HttpRequest, HttpResponse>& http_context,
    uint32_t error_code) noexcept {
  CancelPendingTimer(request_id);
  if (!pending_network_calls_.Erase(request_id).Successful()) {
    return;
  }

  auto result =
      ConvertHttpStatusCodeToExecutionResult(http_context.response->code);

  // `!error_code` means no error during on_close.
  if (!error_code) {
    http_context.result = result;
    SCP_DEBUG_CONTEXT(kHttp2ClientV2, http_context,
                      "Response has status code: %d",
                      static_cast<int>(http_context.response->code));
  } else {
    // `!result.Successful() && result != FailureExecutionResult(SC_UNKNOWN)`
    // means http_context got failure response code.
    if (!result.Successful() && result != FailureExecutionResult(SC_UNKNOWN)) {
      http_context.result = result;
    } else {
      http_context.result = RetryExecutionResult(
          errors::SC_HTTP2_CLIENT_HTTP_REQUEST_CLOSE_ERROR);
    }
    SCP_DEBUG_CONTEXT(
        kHttp2ClientV2, http_context,
        "Http request failed request on_close with error code %s, "
        "and the context response has status code: %d",
        to_string(error_code).c_str(),
        static_cast<int>(http_context.response->code));
  }

  FinishHttpContext(http_context.result, http_context);
}

void HttpConnectionV2::OnResponseCallback(
    const Uuid& request_id,
    AsyncContext<HttpRequest, HttpResponse>& http_context,
    const response& http_response) noexcept {
  TouchRequestActivity(request_id);

  http_context.response->headers = make_shared<HttpHeaders>();
  http_context.response->code =
      static_cast<errors::HttpStatusCode>(http_response.status_code());

  if (http_response.status_code() !=
      static_cast<int>(errors::HttpStatusCode::OK)) {
    std::string headers_string;
    for (auto header : http_response.header()) {
      headers_string += header.first + " " + header.second.value + "|";
    }
    SCP_DEBUG_CONTEXT(kHttp2ClientV2, http_context,
                      "Http response is not OK. Endpoint: %s, status code: %d, "
                      "Headers: %s",
                      http_context.request->path->c_str(),
                      http_response.status_code(), headers_string.c_str());
  }

  for (const auto& [header, value] : http_response.header()) {
    http_context.response->headers->insert({header, value.value});
  }

  if (http_response.content_length() >= 0) {
    http_context.response->body.bytes = make_shared<vector<Byte>>();
    http_context.response->body.bytes->reserve(http_response.content_length());
    http_context.response->body.capacity = http_response.content_length();
  }

  http_response.on_data([this, request_id, http_context](
                            const uint8_t* data, size_t chunk_length) mutable {
    OnResponseBodyCallback(request_id, http_context, data, chunk_length);
  });
}

void HttpConnectionV2::OnResponseBodyCallback(
    const Uuid& request_id,
    AsyncContext<HttpRequest, HttpResponse>& http_context, const uint8_t* data,
    size_t chunk_length) noexcept {
  auto is_last_chunk = chunk_length == 0UL;
  if (!is_last_chunk) {
    TouchRequestActivity(request_id);
    auto& body = http_context.response->body;
    auto& body_buffer = *http_context.response->body.bytes;
    if (body_buffer.capacity() < body_buffer.size() + chunk_length) {
      body_buffer.reserve(body_buffer.size() + chunk_length);
      body.capacity = body_buffer.size() + chunk_length;
    }
    std::copy(data, data + chunk_length, std::back_inserter(body_buffer));
    http_context.response->body.length += chunk_length;
  }
}

ExecutionResult HttpConnectionV2::ConvertHttpStatusCodeToExecutionResult(
    const errors::HttpStatusCode status_code) noexcept {
  switch (status_code) {
    case errors::HttpStatusCode::OK:
    case errors::HttpStatusCode::CREATED:
    case errors::HttpStatusCode::ACCEPTED:
    case errors::HttpStatusCode::NO_CONTENT:
    case errors::HttpStatusCode::PARTIAL_CONTENT:
      return SuccessExecutionResult();
    case errors::HttpStatusCode::MULTIPLE_CHOICES:
      return FailureExecutionResult(
          errors::SC_HTTP2_CLIENT_HTTP_STATUS_MULTIPLE_CHOICES);
    case errors::HttpStatusCode::MOVED_PERMANENTLY:
      return FailureExecutionResult(
          errors::SC_HTTP2_CLIENT_HTTP_STATUS_MOVED_PERMANENTLY);
    case errors::HttpStatusCode::FOUND:
      return FailureExecutionResult(errors::SC_HTTP2_CLIENT_HTTP_STATUS_FOUND);
    case errors::HttpStatusCode::SEE_OTHER:
      return FailureExecutionResult(
          errors::SC_HTTP2_CLIENT_HTTP_STATUS_SEE_OTHER);
    case errors::HttpStatusCode::NOT_MODIFIED:
      return FailureExecutionResult(
          errors::SC_HTTP2_CLIENT_HTTP_STATUS_NOT_MODIFIED);
    case errors::HttpStatusCode::TEMPORARY_REDIRECT:
      return FailureExecutionResult(
          errors::SC_HTTP2_CLIENT_HTTP_STATUS_TEMPORARY_REDIRECT);
    case errors::HttpStatusCode::PERMANENT_REDIRECT:
      return FailureExecutionResult(
          errors::SC_HTTP2_CLIENT_HTTP_STATUS_PERMANENT_REDIRECT);
    case errors::HttpStatusCode::BAD_REQUEST:
      return FailureExecutionResult(
          errors::SC_HTTP2_CLIENT_HTTP_STATUS_BAD_REQUEST);
    case errors::HttpStatusCode::UNAUTHORIZED:
      return FailureExecutionResult(
          errors::SC_HTTP2_CLIENT_HTTP_STATUS_UNAUTHORIZED);
    case errors::HttpStatusCode::FORBIDDEN:
      return FailureExecutionResult(
          errors::SC_HTTP2_CLIENT_HTTP_STATUS_FORBIDDEN);
    case errors::HttpStatusCode::NOT_FOUND:
      return FailureExecutionResult(
          errors::SC_HTTP2_CLIENT_HTTP_STATUS_NOT_FOUND);
    case errors::HttpStatusCode::METHOD_NOT_ALLOWED:
      return FailureExecutionResult(
          errors::SC_HTTP2_CLIENT_HTTP_STATUS_METHOD_NOT_ALLOWED);
    case errors::HttpStatusCode::REQUEST_TIMEOUT:
      return FailureExecutionResult(
          errors::SC_HTTP2_CLIENT_HTTP_STATUS_REQUEST_TIMEOUT);
    case errors::HttpStatusCode::CONFLICT:
      return FailureExecutionResult(
          errors::SC_HTTP2_CLIENT_HTTP_STATUS_CONFLICT);
    case errors::HttpStatusCode::GONE:
      return FailureExecutionResult(errors::SC_HTTP2_CLIENT_HTTP_STATUS_GONE);
    case errors::HttpStatusCode::LENGTH_REQUIRED:
      return FailureExecutionResult(
          errors::SC_HTTP2_CLIENT_HTTP_STATUS_LENGTH_REQUIRED);
    case errors::HttpStatusCode::PRECONDITION_FAILED:
      return FailureExecutionResult(
          errors::SC_HTTP2_CLIENT_HTTP_STATUS_PRECONDITION_FAILED);
    case errors::HttpStatusCode::REQUEST_ENTITY_TOO_LARGE:
      return FailureExecutionResult(
          errors::SC_HTTP2_CLIENT_HTTP_STATUS_REQUEST_ENTITY_TOO_LARGE);
    case errors::HttpStatusCode::REQUEST_URI_TOO_LONG:
      return FailureExecutionResult(
          errors::SC_HTTP2_CLIENT_HTTP_STATUS_REQUEST_URI_TOO_LONG);
    case errors::HttpStatusCode::UNSUPPORTED_MEDIA_TYPE:
      return FailureExecutionResult(
          errors::SC_HTTP2_CLIENT_HTTP_STATUS_UNSUPPORTED_MEDIA_TYPE);
    case errors::HttpStatusCode::REQUEST_RANGE_NOT_SATISFIABLE:
      return FailureExecutionResult(
          errors::SC_HTTP2_CLIENT_HTTP_STATUS_REQUEST_RANGE_NOT_SATISFIABLE);
    case errors::HttpStatusCode::MISDIRECTED_REQUEST:
      return FailureExecutionResult(
          errors::SC_HTTP2_CLIENT_HTTP_STATUS_MISDIRECTED_REQUEST);
    case errors::HttpStatusCode::TOO_MANY_REQUESTS:
      return FailureExecutionResult(
          errors::SC_HTTP2_CLIENT_HTTP_STATUS_TOO_MANY_REQUESTS);
    case errors::HttpStatusCode::INTERNAL_SERVER_ERROR:
      return RetryExecutionResult(
          errors::SC_HTTP2_CLIENT_HTTP_STATUS_INTERNAL_SERVER_ERROR);
    case errors::HttpStatusCode::NOT_IMPLEMENTED:
      return RetryExecutionResult(
          errors::SC_HTTP2_CLIENT_HTTP_STATUS_NOT_IMPLEMENTED);
    case errors::HttpStatusCode::BAD_GATEWAY:
      return RetryExecutionResult(
          errors::SC_HTTP2_CLIENT_HTTP_STATUS_BAD_GATEWAY);
    case errors::HttpStatusCode::SERVICE_UNAVAILABLE:
      return RetryExecutionResult(
          errors::SC_HTTP2_CLIENT_HTTP_STATUS_SERVICE_UNAVAILABLE);
    case errors::HttpStatusCode::GATEWAY_TIMEOUT:
      return RetryExecutionResult(
          errors::SC_HTTP2_CLIENT_HTTP_STATUS_GATEWAY_TIMEOUT);
    case errors::HttpStatusCode::HTTP_VERSION_NOT_SUPPORTED:
      return RetryExecutionResult(
          errors::SC_HTTP2_CLIENT_HTTP_STATUS_HTTP_VERSION_NOT_SUPPORTED);
    case errors::HttpStatusCode::UNKNOWN:
      return FailureExecutionResult(SC_UNKNOWN);
    default:
      return FailureExecutionResult(
          errors::SC_HTTP2_CLIENT_HTTP_REQUEST_RESPONSE_STATUS_UNKNOWN);
  }
}
}  // namespace google::scp::core
