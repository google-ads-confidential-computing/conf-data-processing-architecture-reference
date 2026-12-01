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

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <thread>
#include <unordered_map>

#include <boost/asio.hpp>
#include <boost/system/error_code.hpp>
#include <nghttp2/asio_http2_client.h>

#include "cc/core/common/uuid/src/uuid.h"
#include "cc/core/interface/async_context.h"
#include "cc/core/interface/async_executor_interface.h"
#include "cc/core/interface/http_client_interface.h"
#include "core/common/concurrent_map/src/concurrent_map.h"
#include "public/core/interface/execution_result.h"

#include "error_codes.h"

namespace google::scp::core {
class HttpConnectionPoolV2;

/**
 * @brief HttpConnectionV2 uses nghttp2 to establish HTTP/2 connections with
 * remote hosts, adding per-request idle read timeouts, synchronized lifecycle
 * transitions, and safe resource teardown.
 */
class HttpConnectionV2 : public ServiceInterface {
 public:
  /// Number of consecutive per-stream timeouts (without intervening inbound
  /// response activity) before dropping and tearing down the entire session.
  static constexpr uint32_t kMaxConsecutiveStreamTimeouts = 3;

  /**
   * @brief Constructs a new HttpConnectionV2 object.
   *
   * @param async_executor An instance of the async executor.
   * @param host The remote host for creating the connection.
   * @param service The port of the connection.
   * @param is_https If the connection is https, must be set to true.
   * @param http2_read_timeout_in_sec nghttp2 connect/read and per-stream idle
   * read timeout in seconds (must be >= 1).
   */
  HttpConnectionV2(
      const std::shared_ptr<AsyncExecutorInterface>& async_executor,
      const std::string& host, const std::string& service, bool is_https,
      TimeDuration http2_read_timeout_in_sec =
          kDefaultHttp2ReadTimeoutInSeconds);

  ~HttpConnectionV2() override;

  ExecutionResult Init() noexcept override;
  ExecutionResult Run() noexcept override;
  ExecutionResult Stop() noexcept override;

  /**
   * @brief Executes the http request and processes the response.
   *
   * @param http_context The context of the http operation.
   * @return ExecutionResult The execution result of the operation.
   */
  ExecutionResult Execute(
      AsyncContext<HttpRequest, HttpResponse>& http_context) noexcept;

  /**
   * @brief Indicates whether the connection to the remote server is dropped.
   *
   * @return true Connection not available.
   * @return false Connection is available.
   */
  bool IsDropped() noexcept;

  /**
   * @brief Indicates whether the connection to the remote server is ready for
   * outgoing requests.
   *
   * @return true Connection is ready.
   * @return false Connection is not ready.
   */
  bool IsReady() noexcept;

  /**
   * @brief Resets the connection to State::kStopped (stops any prior running
   * incarnation first).
   */
  void Reset() noexcept;

  /**
   * @brief Transitions the connection to State::kDropped so the pool will
   * recycle it. Only updates lifecycle state; callers must still call Stop() to
   * shut down the session and cancel pending callbacks.
   */
  void MarkDropped() noexcept;

 protected:
  friend class HttpConnectionPoolV2;

  /// Explicit connection lifecycle state. All transitions occur while holding
  /// lifecycle_mutex_ exclusively; atomic storage allows lock-free reads in
  /// IsReady()/IsDropped() and worker-thread fast paths.
  ///
  /// Transitions:
  ///   any                 --Init()-->               kInitialized (stops prior
  ///                                                 incarnation if active)
  ///   kInitialized        --Run()-->                kConnecting
  ///   kConnecting         --OnConnectionCreated-->  kReady
  ///   any                 --OnConnectionError/MarkDropped--> kDropped
  ///   any (non-kDropped)  --Stop()-->               kStopped
  ///   kDropped            --Stop()-->               kDropped (preserved until
  ///                                                 Init() or Reset())
  ///   any                 --Reset()-->              kStopped (after Stop)
  enum class State : uint8_t {
    /// Initial state, cleanly stopped, or reset (no active worker/session).
    kStopped,
    /// Resources initialized by Init(); worker thread not yet started by Run().
    kInitialized,
    /// Worker thread running; waiting for TCP/TLS/HTTP2 handshake completion.
    kConnecting,
    /// Connected and accepting requests in Execute().
    kReady,
    /// Dropped due to connection error, timeout drop, or MarkDropped().
    /// Preserved across Stop() so pending callbacks get RetryExecutionResult
    /// and HttpConnectionPoolV2 recycles the slot; cleared by Init()/Reset().
    kDropped,
  };

  /// Tracks the per-stream idle read timeout timer and the underlying active
  /// nghttp2 request pointer. Must only be accessed on the worker thread or
  /// after the worker thread has been joined.
  struct PendingRequestTimer {
    std::shared_ptr<boost::asio::steady_timer> timer;
    std::chrono::steady_clock::time_point last_activity;
    const nghttp2::asio_http2::client::request* http_request = nullptr;
  };

  /**
   * @brief Attempts to acquire the per-connection recycle lock without
   * blocking.
   */
  std::unique_lock<std::mutex> TryLockRecycle();

  /**
   * @brief Acquires the per-connection recycle lock (blocking).
   */
  std::unique_lock<std::mutex> LockRecycle();

  /**
   * @brief Executes the http request and sends it over the wire.
   *
   * @param request_id The id of the request.
   * @param http_context The http context of the operation.
   * @param generation The connection lifecycle generation when queued.
   * @param weak_io_service Weak reference to the io_service for this
   * generation.
   * @param weak_session Weak reference to the nghttp2 session for this
   * generation.
   */
  void SendHttpRequest(common::Uuid& request_id,
                       AsyncContext<HttpRequest, HttpResponse>& http_context,
                       uint64_t generation,
                       std::weak_ptr<boost::asio::io_service> weak_io_service,
                       std::weak_ptr<nghttp2::asio_http2::client::session>
                           weak_session) noexcept;

  /**
   * @brief Is called when the request/response stream is closed either
   * peacefully or with error.
   *
   * @param request_id The pending call request id to be used to remove the
   * element from the map.
   * @param http_context The http context of the operation.
   * @param error_code The error code of the stream closure operation.
   */
  void OnRequestResponseClosed(
      common::Uuid& request_id,
      AsyncContext<HttpRequest, HttpResponse>& http_context,
      uint32_t error_code) noexcept;

  /**
   * @brief Arms or re-arms the async_wait callback for a per-request idle read
   * timeout timer. Must only be called on the worker thread.
   */
  void ScheduleRequestTimerWait(
      const std::shared_ptr<boost::asio::steady_timer>& timer,
      const common::Uuid& request_id,
      AsyncContext<HttpRequest, HttpResponse> http_context, uint64_t generation,
      std::weak_ptr<nghttp2::asio_http2::client::session>
          weak_session) noexcept;

  /**
   * @brief Is called when a per-request steady_timer fires. Re-arms the timer
   * if inbound headers/body chunks arrived since the last check; otherwise
   * times out the request, cancelling only the stalled stream via RST_STREAM
   * when the connection has recent inbound activity (up to
   * kMaxConsecutiveStreamTimeouts consecutive timeouts) or dropping the whole
   * session otherwise.
   *
   * @param request_id The pending call request id.
   * @param http_context The http context of the operation.
   * @param generation The connection lifecycle generation when submitted.
   * @param weak_session Weak reference to the nghttp2 session for this
   * generation.
   */
  void OnRequestTimeout(const common::Uuid& request_id,
                        AsyncContext<HttpRequest, HttpResponse>& http_context,
                        uint64_t generation,
                        std::weak_ptr<nghttp2::asio_http2::client::session>
                            weak_session) noexcept;

  /**
   * @brief Records inbound response progress for a request stream and resets
   * the consecutive stream timeout counter. Must only be called on the worker
   * thread.
   */
  void TouchRequestActivity(const common::Uuid& request_id) noexcept;

  /**
   * @brief Is called when the response is available to the request issuer.
   *
   * @param request_id The pending call request id.
   * @param http_context The http context of the operation.
   * @param http_response The http response object.
   */
  void OnResponseCallback(
      const common::Uuid& request_id,
      AsyncContext<HttpRequest, HttpResponse>& http_context,
      const nghttp2::asio_http2::client::response& http_response) noexcept;

  /**
   * @brief Is called when the body of the stream is available to be read.
   *
   * @param request_id The pending call request id.
   * @param http_context The http context of the operation.
   * @param data A chunk of response body data.
   * @param chunk_length The current chunk length.
   */
  void OnResponseBodyCallback(
      const common::Uuid& request_id,
      AsyncContext<HttpRequest, HttpResponse>& http_context,
      const uint8_t* data, size_t chunk_length) noexcept;

  /**
   * @brief Is called when the connection to the remote host is established.
   */
  void OnConnectionCreated(uint64_t generation,
                           boost::asio::ip::tcp::resolver::iterator) noexcept;

  /**
   * @brief Is called when the connection to the remote host is dropped.
   */
  void OnConnectionError(uint64_t generation,
                         const boost::system::error_code& ec) noexcept;

  /**
   * @brief Dispatches context completion via async_executor_ if present, or
   * synchronously on the caller thread otherwise.
   */
  void FinishHttpContext(
      const ExecutionResult& result,
      AsyncContext<HttpRequest, HttpResponse>& http_context) noexcept;

  /**
   * @brief Cancels all pending callbacks. Used during connection drop or stop.
   */
  void CancelPendingCallbacks() noexcept;

  /**
   * @brief Cancels a single pending per-request timeout timer. Must only be
   * called on the worker thread or after the worker thread has joined.
   */
  void CancelPendingTimer(const common::Uuid& request_id) noexcept;

  /**
   * @brief Cancels all pending per-request timeout timers. Must only be called
   * on the worker thread or after the worker thread has joined.
   */
  void CancelPendingTimers() noexcept;

  /**
   * @brief Stops the connection. Caller must hold state_transition_mutex_.
   */
  ExecutionResult StopLocked() noexcept;

  /**
   * @brief Converts an http status code to execution result.
   *
   * @param http_status_code The http status code.
   * @return ExecutionResult The execution result.
   */
  ExecutionResult ConvertHttpStatusCodeToExecutionResult(
      const errors::HttpStatusCode http_status_code) noexcept;

  /// An instance of the async executor.
  const std::shared_ptr<AsyncExecutorInterface> async_executor_;
  /// The remote host to establish a connection.
  std::string host_;
  /// Indicates the port for connection.
  std::string service_;
  /// True if the scheme is https.
  bool is_https_;

  /// http2 connect/read and per-stream idle read timeout in seconds.
  TimeDuration http2_read_timeout_in_sec_;
  /// The asio io_service to provide http functionality.
  std::shared_ptr<boost::asio::io_service> io_service_;
  /// The worker guard to run the io_service_.
  std::unique_ptr<
      boost::asio::executor_work_guard<boost::asio::io_context::executor_type>>
      work_guard_;
  /// The worker thread to run the io_service_.
  std::shared_ptr<std::thread> worker_;
  /// An instance of the session.
  std::shared_ptr<nghttp2::asio_http2::client::session> session_;
  /// The tls configuration for the current connection incarnation.
  std::unique_ptr<boost::asio::ssl::context> tls_context_;
  /// Explicit lifecycle state replacing separate ready/dropped flags.
  std::atomic<State> state_{State::kStopped};
  /// Monotonically increasing generation counter incremented on Init/Stop/Reset
  /// to ignore stale callbacks from prior connection incarnations.
  std::atomic<uint64_t> generation_{0};
  /// Synchronizes concurrent Execute() calls (shared) with lifecycle state
  /// changes in Init/Run/Stop/Reset/OnConnectionCreated/OnConnectionError
  /// (unique). Never held across worker_->join().
  std::shared_mutex lifecycle_mutex_;
  /// Serializes Init/Run/Stop/Reset lifecycle transitions on this connection.
  std::mutex state_transition_mutex_;
  /// Per-connection recycle lock used by HttpConnectionPoolV2 to avoid global
  /// lock convoys across connections and hosts.
  std::mutex recycle_mutex_;
  common::ConcurrentMap<common::Uuid, AsyncContext<HttpRequest, HttpResponse>,
                        common::UuidCompare>
      pending_network_calls_;
  /// Per-stream idle read timeout state. Only accessed on the single worker
  /// thread or after the worker thread has been joined.
  std::unordered_map<common::Uuid, PendingRequestTimer, common::UuidHash>
      pending_request_timers_;
  /// Whether any inbound response header/data chunk has been received on the
  /// current connection incarnation (worker-thread-only while running).
  bool has_inbound_activity_ = false;
  /// Timestamp of the last inbound response header/data chunk on the current
  /// connection incarnation (worker-thread-only while running).
  std::chrono::steady_clock::time_point last_inbound_activity_;
  /// Consecutive per-stream timeouts without intervening inbound response
  /// activity (worker-thread-only while running).
  uint32_t consecutive_stream_timeouts_ = 0;
};
}  // namespace google::scp::core
