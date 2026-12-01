// Copyright 2026 Google LLC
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

#include <gtest/gtest.h>

#include <stdint.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <future>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <boost/asio.hpp>
#include <boost/system/error_code.hpp>
#include <nghttp2/asio_http2_server.h>
#include <nghttp2/nghttp2.h>

#include "cc/core/http2_client/src/http_connection_v2.h"
#include "cc/core/interface/async_context.h"
#include "core/async_executor/src/async_executor.h"
#include "core/test/utils/conditional_wait.h"
#include "public/core/interface/execution_result.h"
#include "public/core/test/interface/execution_result_matchers.h"

using namespace nghttp2::asio_http2;          // NOLINT
using namespace nghttp2::asio_http2::server;  // NOLINT
using namespace std::chrono_literals;         // NOLINT

using google::scp::core::AsyncExecutor;
using google::scp::core::common::Uuid;
using google::scp::core::test::ResultIs;
using google::scp::core::test::WaitUntil;
using std::atomic;
using std::make_shared;
using std::string;
using std::thread;
using std::to_string;
using std::vector;

namespace google::scp::core {
namespace {

class TestHttpConnectionV2 : public HttpConnectionV2 {
 public:
  TestHttpConnectionV2(
      const std::shared_ptr<AsyncExecutorInterface>& async_executor,
      const std::string& host, const std::string& service, bool is_https,
      TimeDuration http2_read_timeout_in_sec =
          kDefaultHttp2ReadTimeoutInSeconds)
      : HttpConnectionV2(async_executor, host, service, is_https,
                         http2_read_timeout_in_sec) {}

  void CancelPendingCallbacks() noexcept {
    HttpConnectionV2::CancelPendingCallbacks();
  }

  auto& GetPendingNetworkCallbacks() { return pending_network_calls_; }

  using HttpConnectionV2::State;

  State GetState() const noexcept {
    return state_.load(std::memory_order_acquire);
  }

  void CallSendHttpRequestWithStaleGeneration(
      common::Uuid& request_id,
      AsyncContext<HttpRequest, HttpResponse>& http_context) noexcept {
    auto pair = std::make_pair(request_id, http_context);
    pending_network_calls_.Insert(pair, http_context);
    const uint64_t stale_generation = generation_.load() + 1;
    SendHttpRequest(request_id, http_context, stale_generation, io_service_,
                    session_);
  }
};

}  // namespace

TEST(HttpConnectionV2Test, SimpleRequest) {
  http2 server;
  boost::system::error_code ec;
  atomic<bool> release_response = false;
  atomic<bool> response_released = false;
  server.num_threads(1);
  server.handle("/test", [&](const request& req, const response& res) {
    while (!release_response.load()) {
      usleep(10000);
    }

    res.write_head(200);
    res.end();

    response_released = true;
  });
  server.listen_and_serve(ec, "localhost", "0", true);
  ASSERT_FALSE(ec.failed()) << ec.message();

  auto async_executor = make_shared<AsyncExecutor>(2, 20);
  TestHttpConnectionV2 connection(async_executor, "localhost",
                                  to_string(server.ports()[0]), false);

  EXPECT_SUCCESS(connection.Init());
  EXPECT_SUCCESS(connection.Run());

  vector<Uuid> keys;
  connection.GetPendingNetworkCallbacks().Keys(keys);
  EXPECT_EQ(keys.size(), 0);

  AsyncContext<HttpRequest, HttpResponse> http_context;
  http_context.request = make_shared<HttpRequest>();
  http_context.request->path = make_shared<string>("http://localhost/test");
  http_context.request->method = HttpMethod::GET;
  atomic<bool> is_called(false);
  http_context.callback =
      [&](AsyncContext<HttpRequest, HttpResponse>& context) {
        is_called.store(true);
      };

  ExecutionResult execution_result = RetryExecutionResult(123);
  while (execution_result.status == ExecutionStatus::Retry) {
    execution_result = connection.Execute(http_context);
    usleep(1000);
  }

  EXPECT_SUCCESS(execution_result);

  while (keys.size() == 0) {
    connection.GetPendingNetworkCallbacks().Keys(keys);
    usleep(1000);
  }

  release_response = true;
  while (!response_released.load()) {
    usleep(1000);
  }

  WaitUntil([&]() { return is_called.load(); });
  EXPECT_SUCCESS(connection.Stop());
  connection.GetPendingNetworkCallbacks().Keys(keys);
  EXPECT_EQ(keys.size(), 0);

  server.stop();
  server.join();
}

TEST(HttpConnectionV2Test, CancelCallbacks) {
  http2 server;
  boost::system::error_code ec;
  atomic<bool> release_response = false;
  server.num_threads(1);
  server.handle("/test", [&](const request& req, const response& res) {
    while (!release_response.load()) {
      usleep(10000);
    }

    res.write_head(200);
    res.end();
  });
  server.listen_and_serve(ec, "localhost", "0", true);
  ASSERT_FALSE(ec.failed()) << ec.message();

  auto async_executor = make_shared<AsyncExecutor>(2, 20);
  TestHttpConnectionV2 connection(async_executor, "localhost",
                                  to_string(server.ports()[0]), false);

  EXPECT_SUCCESS(connection.Init());
  EXPECT_SUCCESS(connection.Run());

  vector<Uuid> keys;
  connection.GetPendingNetworkCallbacks().Keys(keys);
  EXPECT_EQ(keys.size(), 0);

  AsyncContext<HttpRequest, HttpResponse> http_context;
  http_context.request = make_shared<HttpRequest>();
  http_context.request->path = make_shared<string>("http://localhost/test");
  http_context.request->method = HttpMethod::GET;
  bool is_called = false;
  http_context.callback =
      [&](AsyncContext<HttpRequest, HttpResponse>& context) {
        if (!is_called) {
          EXPECT_THAT(context.result,
                      ResultIs(FailureExecutionResult(
                          errors::SC_HTTP2_CLIENT_CONNECTION_DROPPED)));
          is_called = true;
        }
      };

  ExecutionResult execution_result = RetryExecutionResult(123);
  while (execution_result.status == ExecutionStatus::Retry) {
    execution_result = connection.Execute(http_context);
    usleep(1000);
  }

  EXPECT_SUCCESS(execution_result);

  while (keys.size() == 0) {
    connection.GetPendingNetworkCallbacks().Keys(keys);
    usleep(1000);
  }

  connection.CancelPendingCallbacks();
  EXPECT_TRUE(is_called);

  connection.GetPendingNetworkCallbacks().Keys(keys);
  EXPECT_EQ(keys.size(), 0);

  release_response = true;
  EXPECT_SUCCESS(connection.Stop());
  server.stop();
  server.join();
}

TEST(HttpConnectionV2Test, StopRemovesCallbackAndIsIdempotent) {
  http2 server;
  boost::system::error_code ec;
  atomic<bool> release_response = false;
  server.num_threads(1);
  server.handle("/test", [&](const request& req, const response& res) {
    while (!release_response.load()) {
      usleep(10000);
    }

    res.write_head(200);
    res.end();
  });
  server.listen_and_serve(ec, "localhost", "0", true);
  ASSERT_FALSE(ec.failed()) << ec.message();

  auto async_executor = make_shared<AsyncExecutor>(2, 20);
  TestHttpConnectionV2 connection(async_executor, "localhost",
                                  to_string(server.ports()[0]), false);

  EXPECT_SUCCESS(connection.Init());
  EXPECT_SUCCESS(connection.Run());

  vector<Uuid> keys;
  connection.GetPendingNetworkCallbacks().Keys(keys);
  EXPECT_EQ(keys.size(), 0);

  AsyncContext<HttpRequest, HttpResponse> http_context;
  http_context.request = make_shared<HttpRequest>();
  http_context.request->path = make_shared<string>("http://localhost/test");
  http_context.request->method = HttpMethod::GET;
  bool is_called = false;
  http_context.callback =
      [&](AsyncContext<HttpRequest, HttpResponse>& context) {
        if (!is_called) {
          EXPECT_THAT(context.result,
                      ResultIs(FailureExecutionResult(
                          errors::SC_HTTP2_CLIENT_CONNECTION_DROPPED)));
          is_called = true;
        }
      };

  ExecutionResult execution_result = RetryExecutionResult(123);
  while (execution_result.status == ExecutionStatus::Retry) {
    execution_result = connection.Execute(http_context);
    usleep(1000);
  }

  EXPECT_SUCCESS(execution_result);

  while (keys.size() == 0) {
    connection.GetPendingNetworkCallbacks().Keys(keys);
    usleep(1000);
  }

  EXPECT_SUCCESS(connection.Stop());
  connection.GetPendingNetworkCallbacks().Keys(keys);
  EXPECT_EQ(keys.size(), 0);
  EXPECT_TRUE(is_called);

  release_response = true;
  EXPECT_SUCCESS(connection.Stop());
  server.stop();
  server.join();
}

TEST(HttpConnectionV2Test, StalledStreamTimesOutWhileConnectionStaysActive) {
  http2 server;
  boost::system::error_code ec;
  server.num_threads(1);
  atomic<bool> slow_received = false;
  server.handle("/slow", [&](const request& req, const response& res) {
    // Intentionally leave the stream open without responding.
    slow_received.store(true);
  });
  server.handle("/fast", [](const request& req, const response& res) {
    res.write_head(200);
    res.end("ok");
  });
  server.listen_and_serve(ec, "localhost", "0", true);
  ASSERT_FALSE(ec.failed()) << ec.message();

  auto async_executor = make_shared<AsyncExecutor>(2, 100);
  ASSERT_SUCCESS(async_executor->Init());
  ASSERT_SUCCESS(async_executor->Run());

  constexpr TimeDuration kShortReadTimeoutSec = 2;
  HttpConnectionV2 connection(async_executor, "localhost",
                              to_string(server.ports()[0]), false,
                              kShortReadTimeoutSec);
  ASSERT_SUCCESS(connection.Init());
  ASSERT_SUCCESS(connection.Run());

  WaitUntil([&]() { return connection.IsReady(); });

  AsyncContext<HttpRequest, HttpResponse> slow_context;
  slow_context.request = make_shared<HttpRequest>();
  slow_context.request->path = make_shared<string>("http://localhost/slow");
  slow_context.request->method = HttpMethod::GET;
  atomic<bool> slow_called(false);
  ExecutionResult slow_result = FailureExecutionResult(SC_UNKNOWN);
  slow_context.callback =
      [&](AsyncContext<HttpRequest, HttpResponse>& context) {
        slow_result = context.result;
        slow_called.store(true);
      };
  ASSERT_SUCCESS(connection.Execute(slow_context));
  WaitUntil([&]() { return slow_received.load(); });

  // Keep the HTTP/2 connection active with periodic fast requests so the
  // connection-level nghttp2 idle read timeout keeps getting reset.
  atomic<int> fast_completed(0);
  const auto deadline = std::chrono::steady_clock::now() + 8s;
  while (!slow_called.load() && std::chrono::steady_clock::now() < deadline) {
    AsyncContext<HttpRequest, HttpResponse> fast_context;
    fast_context.request = make_shared<HttpRequest>();
    fast_context.request->path = make_shared<string>("http://localhost/fast");
    fast_context.request->method = HttpMethod::GET;
    fast_context.callback =
        [&](AsyncContext<HttpRequest, HttpResponse>& context) {
          if (context.result.Successful()) {
            fast_completed.fetch_add(1);
          }
        };
    (void)connection.Execute(fast_context);
    std::this_thread::sleep_for(300ms);
  }

  const bool slow_was_called = slow_called.load();
  EXPECT_TRUE(slow_was_called);
  if (slow_was_called) {
    EXPECT_THAT(slow_result,
                ResultIs(RetryExecutionResult(
                    errors::SC_HTTP2_CLIENT_HTTP_STATUS_REQUEST_TIMEOUT)));
  }
  EXPECT_GE(fast_completed.load(), 3)
      << "Expected periodic /fast requests to complete while /slow stalled";
  // Connection has recent inbound activity, so the single stalled stream must
  // be cancelled via RST_STREAM without dropping the healthy connection.
  EXPECT_FALSE(connection.IsDropped());
  EXPECT_TRUE(connection.IsReady());

  // Verify the connection continues serving requests after cancelling /slow.
  std::promise<ExecutionResult> after_done;
  auto after_future = after_done.get_future();
  AsyncContext<HttpRequest, HttpResponse> after_context;
  after_context.request = make_shared<HttpRequest>();
  after_context.request->path = make_shared<string>("http://localhost/fast");
  after_context.request->method = HttpMethod::GET;
  after_context.callback =
      [&](AsyncContext<HttpRequest, HttpResponse>& context) {
        after_done.set_value(context.result);
      };
  EXPECT_SUCCESS(connection.Execute(after_context));
  const auto after_status = after_future.wait_for(5s);
  EXPECT_EQ(after_status, std::future_status::ready);
  if (after_status == std::future_status::ready) {
    EXPECT_SUCCESS(after_future.get());
  }

  EXPECT_SUCCESS(connection.Stop());
  EXPECT_SUCCESS(async_executor->Stop());
  server.stop();
  server.join();
}

TEST(HttpConnectionV2Test, StalledStreamOnIdleConnectionDropsConnection) {
  http2 server;
  boost::system::error_code ec;
  server.num_threads(1);
  atomic<bool> slow_received = false;
  server.handle("/slow", [&](const request& req, const response& res) {
    // Intentionally leave the stream open without responding.
    slow_received.store(true);
  });
  server.listen_and_serve(ec, "localhost", "0", true);
  ASSERT_FALSE(ec.failed()) << ec.message();

  auto async_executor = make_shared<AsyncExecutor>(2, 100);
  ASSERT_SUCCESS(async_executor->Init());
  ASSERT_SUCCESS(async_executor->Run());

  constexpr TimeDuration kShortReadTimeoutSec = 1;
  HttpConnectionV2 connection(async_executor, "localhost",
                              to_string(server.ports()[0]), false,
                              kShortReadTimeoutSec);
  ASSERT_SUCCESS(connection.Init());
  ASSERT_SUCCESS(connection.Run());
  WaitUntil([&]() { return connection.IsReady(); });

  std::promise<ExecutionResult> slow_done;
  auto slow_future = slow_done.get_future();
  AsyncContext<HttpRequest, HttpResponse> slow_context;
  slow_context.request = make_shared<HttpRequest>();
  slow_context.request->path = make_shared<string>("http://localhost/slow");
  slow_context.request->method = HttpMethod::GET;
  slow_context.callback =
      [&](AsyncContext<HttpRequest, HttpResponse>& context) {
        slow_done.set_value(context.result);
      };
  ASSERT_SUCCESS(connection.Execute(slow_context));
  WaitUntil([&]() { return slow_received.load(); });

  const auto wait_status = slow_future.wait_for(5s);
  EXPECT_EQ(wait_status, std::future_status::ready);
  if (wait_status == std::future_status::ready) {
    // Either the per-stream idle timer (REQUEST_TIMEOUT) or nghttp2's own
    // session read_timeout (CONNECTION_DROPPED) may fire first at ~1s when
    // there is no other traffic; both produce a retryable result and drop the
    // connection.
    const auto result = slow_future.get();
    EXPECT_TRUE(result.Retryable()) << "Unexpected result status";
  }
  EXPECT_TRUE(connection.IsDropped());
  EXPECT_FALSE(connection.IsReady());

  EXPECT_SUCCESS(connection.Stop());
  EXPECT_SUCCESS(async_executor->Stop());
  server.stop();
  server.join();
}

TEST(HttpConnectionV2Test, ConsecutiveStreamTimeoutsDropActiveConnection) {
  http2 server;
  boost::system::error_code ec;
  server.num_threads(1);
  server.handle("/fast", [](const request& req, const response& res) {
    res.write_head(200);
    res.end("ok");
  });
  atomic<uint32_t> slow_received(0);
  server.handle("/slow", [&](const request& req, const response& res) {
    // Stall indefinitely.
    slow_received.fetch_add(1);
  });
  server.listen_and_serve(ec, "localhost", "0", true);
  ASSERT_FALSE(ec.failed()) << ec.message();

  auto async_executor = make_shared<AsyncExecutor>(2, 100);
  ASSERT_SUCCESS(async_executor->Init());
  ASSERT_SUCCESS(async_executor->Run());

  constexpr TimeDuration kShortReadTimeoutSec = 2;
  HttpConnectionV2 connection(async_executor, "localhost",
                              to_string(server.ports()[0]), false,
                              kShortReadTimeoutSec);
  ASSERT_SUCCESS(connection.Init());
  ASSERT_SUCCESS(connection.Run());
  WaitUntil([&]() { return connection.IsReady(); });

  // Send kMaxConsecutiveStreamTimeouts /slow requests and wait for the server
  // barrier so all stream timers are armed before sending /fast.
  constexpr uint32_t kCount = HttpConnectionV2::kMaxConsecutiveStreamTimeouts;
  atomic<uint32_t> completed(0);
  for (uint32_t i = 0; i < kCount; ++i) {
    AsyncContext<HttpRequest, HttpResponse> slow_context;
    slow_context.request = make_shared<HttpRequest>();
    slow_context.request->path = make_shared<string>("http://localhost/slow");
    slow_context.request->method = HttpMethod::GET;
    slow_context.callback =
        [&](AsyncContext<HttpRequest, HttpResponse>& context) {
          EXPECT_THAT(
              context.result,
              ResultIs(RetryExecutionResult(
                  errors::SC_HTTP2_CLIENT_HTTP_STATUS_REQUEST_TIMEOUT)));
          completed.fetch_add(1);
        };
    EXPECT_SUCCESS(connection.Execute(slow_context));
  }
  EXPECT_SUCCESS(test::WaitUntilOrReturn(
      [&]() { return slow_received.load() == kCount; }, 5000ms));

  // Offset /fast slightly past the /slow start time so last_inbound_activity_
  // remains strictly inside the 2s idle window despite timer wakeup jitter when
  // the first timeouts fire.
  std::this_thread::sleep_for(300ms);
  std::promise<ExecutionResult> fast_done;
  auto fast_future = fast_done.get_future();
  AsyncContext<HttpRequest, HttpResponse> fast_context;
  fast_context.request = make_shared<HttpRequest>();
  fast_context.request->path = make_shared<string>("http://localhost/fast");
  fast_context.request->method = HttpMethod::GET;
  fast_context.callback =
      [&](AsyncContext<HttpRequest, HttpResponse>& context) {
        fast_done.set_value(context.result);
      };
  EXPECT_SUCCESS(connection.Execute(fast_context));
  const auto fast_status = fast_future.wait_for(5s);
  EXPECT_EQ(fast_status, std::future_status::ready);
  if (fast_status == std::future_status::ready) {
    EXPECT_SUCCESS(fast_future.get());
  }

  const auto wait_res = test::WaitUntilOrReturn(
      [&]() { return completed.load() == kCount; }, 6000ms);
  EXPECT_SUCCESS(wait_res);
  EXPECT_TRUE(connection.IsDropped());
  EXPECT_FALSE(connection.IsReady());

  EXPECT_SUCCESS(connection.Stop());
  EXPECT_SUCCESS(async_executor->Stop());
  server.stop();
  server.join();
}

TEST(HttpConnectionV2Test,
     ActiveStreamingResponseExceedingIdleTimeoutSucceeds) {
  http2 server;
  boost::system::error_code ec;
  server.num_threads(1);
  server.handle("/stream", [](const request& req, const response& res) {
    struct StreamState {
      int next_chunk = 0;
      bool ready = true;
      bool closed = false;
      std::shared_ptr<boost::asio::steady_timer> timer;
    };
    auto state = make_shared<StreamState>();
    state->timer = make_shared<boost::asio::steady_timer>(res.io_service());
    res.on_close([state](uint32_t) {
      state->closed = true;
      boost::system::error_code ignored_ec;
      state->timer->cancel(ignored_ec);
    });
    res.write_head(200);
    // Emit 5 chunks spaced 450ms apart (~1.8s total > 1s idle read timeout).
    res.end([state, &res](uint8_t* data, size_t len,
                          uint32_t* data_flags) -> ssize_t {
      constexpr int kNumChunks = 5;
      if (!state->ready) {
        return NGHTTP2_ERR_DEFERRED;
      }
      const std::string chunk = "c" + std::to_string(state->next_chunk);
      if (len < chunk.size()) {
        return NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE;
      }
      std::memcpy(data, chunk.data(), chunk.size());
      state->next_chunk++;
      if (state->next_chunk >= kNumChunks) {
        *data_flags |= NGHTTP2_DATA_FLAG_EOF;
        return static_cast<ssize_t>(chunk.size());
      }
      state->ready = false;
      state->timer->expires_after(450ms);
      state->timer->async_wait(
          [state, &res](const boost::system::error_code& timer_ec) {
            if (timer_ec || state->closed) {
              return;
            }
            state->ready = true;
            res.resume();
          });
      return static_cast<ssize_t>(chunk.size());
    });
  });
  server.listen_and_serve(ec, "localhost", "0", true);
  ASSERT_FALSE(ec.failed()) << ec.message();

  auto async_executor = make_shared<AsyncExecutor>(2, 100);
  ASSERT_SUCCESS(async_executor->Init());
  ASSERT_SUCCESS(async_executor->Run());

  constexpr TimeDuration kShortReadTimeoutSec = 1;
  HttpConnectionV2 connection(async_executor, "localhost",
                              to_string(server.ports()[0]), false,
                              kShortReadTimeoutSec);
  ASSERT_SUCCESS(connection.Init());
  ASSERT_SUCCESS(connection.Run());
  WaitUntil([&]() { return connection.IsReady(); });

  std::promise<ExecutionResult> stream_done;
  auto stream_future = stream_done.get_future();
  std::string body_str;
  AsyncContext<HttpRequest, HttpResponse> stream_context;
  stream_context.request = make_shared<HttpRequest>();
  stream_context.request->path = make_shared<string>("http://localhost/stream");
  stream_context.request->method = HttpMethod::GET;
  stream_context.callback =
      [&](AsyncContext<HttpRequest, HttpResponse>& context) {
        if (context.response && context.response->body.bytes) {
          const auto& bytes = *context.response->body.bytes;
          body_str.assign(bytes.begin(), bytes.end());
        }
        stream_done.set_value(context.result);
      };
  ASSERT_SUCCESS(connection.Execute(stream_context));

  const auto wait_status = stream_future.wait_for(8s);
  EXPECT_EQ(wait_status, std::future_status::ready);
  if (wait_status == std::future_status::ready) {
    EXPECT_SUCCESS(stream_future.get());
    EXPECT_EQ(body_str, "c0c1c2c3c4");
  }
  EXPECT_FALSE(connection.IsDropped());

  EXPECT_SUCCESS(connection.Stop());
  EXPECT_SUCCESS(async_executor->Stop());
  server.stop();
  server.join();
}

TEST(HttpConnectionV2Test, InvalidTimeoutFailsInit) {
  auto async_executor = make_shared<AsyncExecutor>(1, 10);
  HttpConnectionV2 zero_timeout_conn(async_executor, "localhost", "80", false,
                                     /*http2_read_timeout_in_sec=*/0);
  EXPECT_THAT(zero_timeout_conn.Init(),
              ResultIs(FailureExecutionResult(
                  errors::SC_HTTP2_CLIENT_CONNECTION_INITIALIZATION_FAILED)));

  HttpConnectionV2 negative_wrapped_conn(
      async_executor, "localhost", "80", false,
      /*http2_read_timeout_in_sec=*/static_cast<TimeDuration>(-1));
  EXPECT_THAT(negative_wrapped_conn.Init(),
              ResultIs(FailureExecutionResult(
                  errors::SC_HTTP2_CLIENT_CONNECTION_INITIALIZATION_FAILED)));
}

TEST(HttpConnectionV2Test, DirectReInitAfterDropRecoversConnection) {
  http2 server;
  boost::system::error_code ec;
  server.num_threads(1);
  server.handle("/ok", [](const request& req, const response& res) {
    res.write_head(200);
    res.end("ok");
  });
  server.listen_and_serve(ec, "localhost", "0", true);
  ASSERT_FALSE(ec.failed()) << ec.message();

  auto async_executor = make_shared<AsyncExecutor>(2, 100);
  ASSERT_SUCCESS(async_executor->Init());
  ASSERT_SUCCESS(async_executor->Run());

  HttpConnectionV2 connection(async_executor, "localhost",
                              to_string(server.ports()[0]), false, 5);
  ASSERT_SUCCESS(connection.Init());
  ASSERT_SUCCESS(connection.Run());
  WaitUntil([&]() { return connection.IsReady(); });

  // Drop and directly re-initialize via Init() without calling Reset().
  connection.MarkDropped();
  EXPECT_TRUE(connection.IsDropped());
  EXPECT_FALSE(connection.IsReady());

  ASSERT_SUCCESS(connection.Init());
  EXPECT_FALSE(connection.IsDropped());
  ASSERT_SUCCESS(connection.Run());
  WaitUntil([&]() { return connection.IsReady(); });
  EXPECT_TRUE(connection.IsReady());
  EXPECT_FALSE(connection.IsDropped());

  EXPECT_SUCCESS(connection.Stop());
  EXPECT_SUCCESS(async_executor->Stop());
  server.stop();
  server.join();
}

TEST(HttpConnectionV2Test, ExplicitLifecycleStateTransitions) {
  http2 server;
  boost::system::error_code ec;
  server.num_threads(1);
  server.handle("/ok", [](const request& req, const response& res) {
    res.write_head(200);
    res.end("ok");
  });
  server.listen_and_serve(ec, "localhost", "0", true);
  ASSERT_FALSE(ec.failed()) << ec.message();

  auto async_executor = make_shared<AsyncExecutor>(2, 100);
  ASSERT_SUCCESS(async_executor->Init());
  ASSERT_SUCCESS(async_executor->Run());

  TestHttpConnectionV2 connection(async_executor, "localhost",
                                  to_string(server.ports()[0]), false, 5);
  EXPECT_EQ(connection.GetState(), TestHttpConnectionV2::State::kStopped);
  // Run() before Init() fails and preserves kStopped.
  EXPECT_THAT(connection.Run(),
              ResultIs(FailureExecutionResult(
                  errors::SC_HTTP2_CLIENT_CONNECTION_INITIALIZATION_FAILED)));
  EXPECT_EQ(connection.GetState(), TestHttpConnectionV2::State::kStopped);

  ASSERT_SUCCESS(connection.Init());
  EXPECT_EQ(connection.GetState(), TestHttpConnectionV2::State::kInitialized);
  ASSERT_SUCCESS(connection.Run());
  WaitUntil([&]() { return connection.IsReady(); });
  EXPECT_EQ(connection.GetState(), TestHttpConnectionV2::State::kReady);
  // Repeated Run() on an active connection is idempotent.
  EXPECT_SUCCESS(connection.Run());
  EXPECT_EQ(connection.GetState(), TestHttpConnectionV2::State::kReady);

  // Clean Stop() transitions kReady -> kStopped.
  EXPECT_SUCCESS(connection.Stop());
  EXPECT_EQ(connection.GetState(), TestHttpConnectionV2::State::kStopped);
  EXPECT_FALSE(connection.IsReady());
  EXPECT_FALSE(connection.IsDropped());

  // Reset() stops a running connection and returns to kStopped.
  ASSERT_SUCCESS(connection.Init());
  ASSERT_SUCCESS(connection.Run());
  WaitUntil([&]() { return connection.IsReady(); });
  connection.Reset();
  EXPECT_EQ(connection.GetState(), TestHttpConnectionV2::State::kStopped);
  EXPECT_FALSE(connection.IsReady());
  EXPECT_FALSE(connection.IsDropped());

  // Stop() preserves kDropped until Reset() or Init(); Run() rejects kDropped.
  ASSERT_SUCCESS(connection.Init());
  ASSERT_SUCCESS(connection.Run());
  WaitUntil([&]() { return connection.IsReady(); });
  connection.MarkDropped();
  EXPECT_EQ(connection.GetState(), TestHttpConnectionV2::State::kDropped);
  EXPECT_THAT(connection.Run(),
              ResultIs(FailureExecutionResult(
                  errors::SC_HTTP2_CLIENT_CONNECTION_INITIALIZATION_FAILED)));
  EXPECT_SUCCESS(connection.Stop());
  EXPECT_EQ(connection.GetState(), TestHttpConnectionV2::State::kDropped);
  connection.Reset();
  EXPECT_EQ(connection.GetState(), TestHttpConnectionV2::State::kStopped);

  EXPECT_SUCCESS(async_executor->Stop());
  server.stop();
  server.join();
}

TEST(HttpConnectionV2Test, StaleSendHttpRequestMatchesDropState) {
  auto async_executor = make_shared<AsyncExecutor>(1, 10);
  TestHttpConnectionV2 connection(async_executor, "localhost", "1", false, 5);

  // Clean Stop (not dropped): must return FailureExecutionResult so
  // OperationDispatcher does not schedule a retry during shutdown.
  {
    auto request_id = Uuid::GenerateUuid();
    ExecutionResult got_result = SuccessExecutionResult();
    bool called = false;
    AsyncContext<HttpRequest, HttpResponse> ctx;
    ctx.request = make_shared<HttpRequest>();
    ctx.request->path = make_shared<string>("http://localhost/test");
    ctx.callback = [&](AsyncContext<HttpRequest, HttpResponse>& context) {
      got_result = context.result;
      called = true;
    };
    connection.CallSendHttpRequestWithStaleGeneration(request_id, ctx);
    EXPECT_TRUE(called);
    EXPECT_THAT(got_result, ResultIs(FailureExecutionResult(
                                errors::SC_HTTP2_CLIENT_CONNECTION_DROPPED)));
  }

  // Dropped connection: must return RetryExecutionResult.
  connection.MarkDropped();
  {
    auto request_id = Uuid::GenerateUuid();
    ExecutionResult got_result = SuccessExecutionResult();
    bool called = false;
    AsyncContext<HttpRequest, HttpResponse> ctx;
    ctx.request = make_shared<HttpRequest>();
    ctx.request->path = make_shared<string>("http://localhost/test");
    ctx.callback = [&](AsyncContext<HttpRequest, HttpResponse>& context) {
      got_result = context.result;
      called = true;
    };
    connection.CallSendHttpRequestWithStaleGeneration(request_id, ctx);
    EXPECT_TRUE(called);
    EXPECT_THAT(got_result, ResultIs(RetryExecutionResult(
                                errors::SC_HTTP2_CLIENT_CONNECTION_DROPPED)));
  }
}

TEST(HttpConnectionV2Test, ConcurrentExecuteAndRecycleCompletesAllAccepted) {
  http2 server;
  boost::system::error_code ec;
  server.num_threads(1);
  server.handle("/test", [](const request& req, const response& res) {
    res.write_head(200);
    res.end("ok");
  });
  server.listen_and_serve(ec, "localhost", "0", true);
  ASSERT_FALSE(ec.failed()) << ec.message();

  auto async_executor = make_shared<AsyncExecutor>(4, 10000);
  ASSERT_SUCCESS(async_executor->Init());
  ASSERT_SUCCESS(async_executor->Run());

  HttpConnectionV2 connection(async_executor, "localhost",
                              to_string(server.ports()[0]), false, 5);
  ASSERT_SUCCESS(connection.Init());
  ASSERT_SUCCESS(connection.Run());

  atomic<bool> stop_callers(false);
  atomic<int> accepted_count(0);
  atomic<int> callback_count(0);
  atomic<int> duplicate_callback_count(0);

  constexpr int kNumCallerThreads = 4;
  vector<thread> callers;
  callers.reserve(kNumCallerThreads);
  for (int i = 0; i < kNumCallerThreads; ++i) {
    callers.emplace_back([&]() {
      while (!stop_callers.load()) {
        auto invoked = make_shared<atomic<int>>(0);
        AsyncContext<HttpRequest, HttpResponse> http_context;
        http_context.request = make_shared<HttpRequest>();
        http_context.request->path =
            make_shared<string>("http://localhost/test");
        http_context.request->method = HttpMethod::GET;
        http_context.callback = [invoked, &callback_count,
                                 &duplicate_callback_count](
                                    AsyncContext<HttpRequest, HttpResponse>&) {
          if (invoked->fetch_add(1) == 0) {
            callback_count.fetch_add(1);
          } else {
            duplicate_callback_count.fetch_add(1);
          }
        };

        auto res = connection.Execute(http_context);
        if (res.Successful()) {
          accepted_count.fetch_add(1);
        }
        std::this_thread::yield();
      }
    });
  }

  // Repeatedly recycle the connection while callers hammer Execute().
  for (int cycle = 0; cycle < 15; ++cycle) {
    const auto wait_deadline = std::chrono::steady_clock::now() + 500ms;
    while (!connection.IsReady() &&
           std::chrono::steady_clock::now() < wait_deadline) {
      std::this_thread::sleep_for(2ms);
    }
    std::this_thread::sleep_for(5ms);
    EXPECT_SUCCESS(connection.Stop());
    connection.Reset();
    EXPECT_SUCCESS(connection.Init());
    EXPECT_SUCCESS(connection.Run());
  }

  stop_callers.store(true);
  for (auto& caller : callers) {
    caller.join();
  }

  EXPECT_SUCCESS(connection.Stop());

  // Every request accepted by Execute() must invoke its callback exactly once.
  const auto finish_result = test::WaitUntilOrReturn(
      [&]() { return callback_count.load() == accepted_count.load(); }, 5000ms);
  EXPECT_SUCCESS(finish_result) << "accepted_count=" << accepted_count.load()
                                << ", callback_count=" << callback_count.load();
  EXPECT_GT(accepted_count.load(), 0);
  EXPECT_EQ(callback_count.load(), accepted_count.load());
  EXPECT_EQ(duplicate_callback_count.load(), 0);

  EXPECT_SUCCESS(async_executor->Stop());
  server.stop();
  server.join();
}

}  // namespace google::scp::core
