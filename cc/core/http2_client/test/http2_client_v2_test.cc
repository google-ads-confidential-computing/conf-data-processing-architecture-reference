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

#include "cc/core/http2_client/src/http2_client_v2.h"

#include <gmock/gmock.h>

#include <stdint.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <functional>
#include <future>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <boost/algorithm/string.hpp>
#include <boost/system/error_code.hpp>
#include <nghttp2/asio_http2_server.h>
#include <openssl/rand.h>
#include <openssl/sha.h>

#include "core/async_executor/mock/mock_async_executor.h"
#include "core/async_executor/src/async_executor.h"
#include "core/interface/async_context.h"
#include "core/test/utils/conditional_wait.h"
#include "core/test/utils/scp_test_base.h"
#include "public/core/interface/execution_result.h"
#include "public/core/test/interface/execution_result_matchers.h"

using namespace nghttp2::asio_http2;          // NOLINT
using namespace nghttp2::asio_http2::server;  // NOLINT
using namespace std::chrono_literals;         // NOLINT
using namespace std::placeholders;            // NOLINT

using google::scp::core::AsyncExecutor;
using google::scp::core::TimeDuration;
using google::scp::core::async_executor::mock::MockAsyncExecutor;
using google::scp::core::common::RetryStrategyOptions;
using google::scp::core::common::RetryStrategyType;
using google::scp::core::test::IsSuccessful;
using google::scp::core::test::ResultIs;
using google::scp::core::test::ScpTestBase;
using google::scp::core::test::WaitUntil;
using std::atomic;
using std::bind;
using std::make_shared;
using std::promise;
using std::shared_ptr;
using std::string;
using std::to_string;
using std::vector;

static constexpr TimeDuration kHttp2ReadTimeoutInSeconds = 10;

namespace google::scp::core {
namespace {

class RandomGenHandlerV2 : std::enable_shared_from_this<RandomGenHandlerV2> {
 public:
  explicit RandomGenHandlerV2(size_t length) : remaining_len_(length) {
    SHA256_Init(&sha256_ctx_);
  }

  ssize_t handle(uint8_t* data, size_t len, uint32_t* data_flags) {
    if (remaining_len_ == 0) {
      uint8_t hash[SHA256_DIGEST_LENGTH];
      SHA256_Final(hash, &sha256_ctx_);
      memcpy(data, hash, sizeof(hash));
      *data_flags |= NGHTTP2_DATA_FLAG_EOF;
      return sizeof(hash);
    }
    size_t to_generate = len < remaining_len_ ? len : remaining_len_;
    RAND_bytes(data, to_generate);
    SHA256_Update(&sha256_ctx_, data, to_generate);
    remaining_len_ -= to_generate;
    return to_generate;
  }

 private:
  SHA256_CTX sha256_ctx_;
  size_t remaining_len_;
};

class HttpServerV2 {
 public:
  HttpServerV2(string address, string port, size_t num_threads)
      : address_(std::move(address)),
        port_(std::move(port)),
        num_threads_(num_threads) {}

  ~HttpServerV2() { server.join(); }

  void Run() {
    boost::system::error_code ec;

    server.num_threads(num_threads_);

    server.handle("/stop",
                  [this](const request& req, const response& res) { Stop(); });

    server.handle("/test", [](const request& req, const response& res) {
      res.write_head(200, {{"foo", {"bar"}}});
      res.end("hello, world\n");
    });

    server.handle(
        "/pingpong_query_param", [](const request& req, const response& res) {
          res.write_head(200, {{"query_param", {req.uri().raw_query.c_str()}}});
          res.end("hello, world\n");
        });

    server.handle("/random", [](const request& req, const response& res) {
      const auto& query = req.uri().raw_query;
      if (query.empty()) {
        res.write_head(400u);
        res.end();
        return;
      }
      vector<string> params;
      static auto predicate = [](string::value_type c) { return c == '='; };
      boost::split(params, query, predicate);
      if (params.size() != 2 || params[0] != "length") {
        res.write_head(400u);
        res.end();
        return;
      }
      size_t length = std::stoul(params[1]);
      if (length == 0) {
        res.write_head(400u);
        res.end();
        return;
      }

      res.write_head(200u,
                     {{string("content-length"),
                       {to_string(length + SHA256_DIGEST_LENGTH), false}}});
      auto handler = make_shared<RandomGenHandlerV2>(length);
      res.end(bind(&RandomGenHandlerV2::handle, handler, _1, _2, _3));
    });

    server.listen_and_serve(ec, address_, port_, true);

    is_running_ = true;
  }

  void Stop() {
    if (is_running_) {
      is_running_ = false;
      server.stop();
    }
  }

  int PortInUse() { return server.ports()[0]; }

  http2 server;

 private:
  atomic<bool> is_running_{false};
  string address_;
  string port_;
  size_t num_threads_;
};

}  // namespace

TEST(HttpClientV2Test, FailedToConnect) {
  auto request = make_shared<HttpRequest>();
  request->method = HttpMethod::GET;
  request->path = make_shared<string>("http://localhost.failed:8000");
  shared_ptr<AsyncExecutorInterface> async_executor =
      make_shared<MockAsyncExecutor>();
  HttpClientV2 http_client(async_executor);
  async_executor->Init();
  async_executor->Run();
  http_client.Init();
  http_client.Run();

  atomic<bool> finished(false);
  AsyncContext<HttpRequest, HttpResponse> context(
      std::move(request),
      [&](AsyncContext<HttpRequest, HttpResponse>& context) {
        EXPECT_THAT(
            context.result,
            ResultIs(FailureExecutionResult(
                errors::SC_DISPATCHER_NOT_ENOUGH_TIME_REMAINED_FOR_OPERATION)));
        finished.store(true);
      });

  EXPECT_SUCCESS(http_client.PerformRequest(context));
  WaitUntil([&]() { return finished.load(); });
  http_client.Stop();
  async_executor->Stop();
}

TEST(HttpClientV2Test, RetriesAndRecoversAfterStalledStreamTimeout) {
  http2 server;
  boost::system::error_code ec;
  server.num_threads(1);
  atomic<int> attempts(0);
  server.handle("/flaky_hang", [&](const request& req, const response& res) {
    if (attempts.fetch_add(1) == 0) {
      // Stall the first attempt indefinitely; per-stream idle read timeout must
      // fire even while /fast traffic keeps the connection active, and
      // OperationDispatcher must retry to recover.
      return;
    }
    res.write_head(200);
    res.end("recovered");
  });
  server.handle("/fast", [](const request& req, const response& res) {
    res.write_head(200);
    res.end("ok");
  });
  server.listen_and_serve(ec, "localhost", "0", true);
  ASSERT_FALSE(ec.failed()) << ec.message();

  shared_ptr<AsyncExecutorInterface> async_executor =
      make_shared<AsyncExecutor>(2, 1000);
  ASSERT_SUCCESS(async_executor->Init());
  ASSERT_SUCCESS(async_executor->Run());

  // Use generous retry headroom so concurrent connections expiring or still
  // connecting under CI load do not falsely hit
  // SC_DISPATCHER_EXHAUSTED_RETRIES.
  auto options = HttpClientOptions(
      RetryStrategyOptions(RetryStrategyType::Exponential, 100, 10),
      /*max_connections_per_host=*/2, /*http2_read_timeout_in_sec=*/2);
  HttpClientV2 http_client(async_executor, options);
  ASSERT_SUCCESS(http_client.Init());
  ASSERT_SUCCESS(http_client.Run());

  const string base_url =
      "http://localhost:" + std::to_string(server.ports()[0]);
  auto request = make_shared<HttpRequest>();
  request->method = HttpMethod::GET;
  request->path = make_shared<string>(base_url + "/flaky_hang");

  promise<void> done;
  auto done_future = done.get_future();
  AsyncContext<HttpRequest, HttpResponse> context(
      std::move(request),
      [&](AsyncContext<HttpRequest, HttpResponse>& context) {
        EXPECT_SUCCESS(context.result);
        if (context.result.Successful() && context.response &&
            context.response->body.bytes) {
          const auto& bytes = *context.response->body.bytes;
          EXPECT_EQ(string(bytes.begin(), bytes.end()), "recovered");
        }
        done.set_value();
      });

  ASSERT_SUCCESS(http_client.PerformRequest(context));

  // Keep connections active with periodic /fast requests so nghttp2's own
  // session-level idle timer is continually reset while /flaky_hang stalls.
  atomic<int> fast_completed(0);
  const auto deadline = std::chrono::steady_clock::now() + 10s;
  std::future_status status = std::future_status::timeout;
  while (status != std::future_status::ready &&
         std::chrono::steady_clock::now() < deadline) {
    auto fast_req = make_shared<HttpRequest>();
    fast_req->method = HttpMethod::GET;
    fast_req->path = make_shared<string>(base_url + "/fast");
    AsyncContext<HttpRequest, HttpResponse> fast_ctx(
        std::move(fast_req), [&](AsyncContext<HttpRequest, HttpResponse>& ctx) {
          if (ctx.result.Successful()) {
            fast_completed.fetch_add(1);
          }
        });
    (void)http_client.PerformRequest(fast_ctx);
    status = done_future.wait_for(300ms);
  }

  EXPECT_SUCCESS(http_client.Stop());
  EXPECT_SUCCESS(async_executor->Stop());
  server.stop();
  server.join();

  EXPECT_EQ(status, std::future_status::ready)
      << "HttpClientV2 hung instead of timing out and retrying stalled stream!";
  EXPECT_GE(attempts.load(), 2);
  EXPECT_GE(fast_completed.load(), 2);
}

class HttpClientV2FixtureTest : public ScpTestBase {
 protected:
  void SetUp() override {
    server = make_shared<HttpServerV2>("localhost", "0", 1);
    server->Run();
    async_executor = make_shared<AsyncExecutor>(2, 1000);
    async_executor->Init();
    async_executor->Run();

    auto options = HttpClientOptions(
        RetryStrategyOptions(RetryStrategyType::Exponential,
                             kDefaultRetryStrategyDelayInMs,
                             kDefaultRetryStrategyMaxRetries),
        kDefaultMaxConnectionsPerHost, kHttp2ReadTimeoutInSeconds);

    http_client = make_shared<HttpClientV2>(async_executor, options);
    EXPECT_SUCCESS(http_client->Init());
    EXPECT_SUCCESS(http_client->Run());
  }

  void TearDown() override {
    EXPECT_SUCCESS(http_client->Stop());
    async_executor->Stop();
    server->Stop();
  }

  shared_ptr<HttpServerV2> server;
  shared_ptr<AsyncExecutorInterface> async_executor;
  shared_ptr<HttpClientV2> http_client;
};

TEST_F(HttpClientV2FixtureTest, Success) {
  auto request = make_shared<HttpRequest>();
  request->method = HttpMethod::GET;
  request->path = make_shared<string>(
      "http://localhost:" + std::to_string(server->PortInUse()) + "/test");
  promise<void> done;
  AsyncContext<HttpRequest, HttpResponse> context(
      std::move(request),
      [&](AsyncContext<HttpRequest, HttpResponse>& context) {
        EXPECT_SUCCESS(context.result);
        const auto& bytes = *context.response->body.bytes;
        EXPECT_EQ(string(bytes.begin(), bytes.end()), "hello, world\n");
        done.set_value();
      });

  EXPECT_SUCCESS(http_client->PerformRequest(context));
  done.get_future().get();
}

TEST_F(HttpClientV2FixtureTest, MultiQueryIsEscaped) {
  auto request = make_shared<HttpRequest>();
  request->method = HttpMethod::GET;
  request->path = make_shared<Uri>(
      "http://localhost:" + std::to_string(server->PortInUse()) +
      "/pingpong_query_param");
  request->query = make_shared<string>("foo=!@#$&bar=%^()");

  atomic<bool> finished(false);
  AsyncContext<HttpRequest, HttpResponse> context(
      std::move(request),
      [&](AsyncContext<HttpRequest, HttpResponse>& context) {
        EXPECT_SUCCESS(context.result);
        auto query_param_it = context.response->headers->find("query_param");
        EXPECT_NE(query_param_it, context.response->headers->end());
        EXPECT_EQ(query_param_it->second, "foo=%21%40%23%24&bar=%25%5E%28%29");
        finished.store(true);
      });

  EXPECT_SUCCESS(http_client->PerformRequest(context));
  WaitUntil([&]() { return finished.load(); });
}

TEST_F(HttpClientV2FixtureTest, FailedToGetResponse) {
  auto request = make_shared<HttpRequest>();
  request->path = make_shared<string>(
      "http://localhost:" + std::to_string(server->PortInUse()) + "/wrong");
  promise<void> done;
  AsyncContext<HttpRequest, HttpResponse> context(
      std::move(request),
      [&](AsyncContext<HttpRequest, HttpResponse>& context) {
        EXPECT_THAT(context.result,
                    ResultIs(FailureExecutionResult(
                        errors::SC_HTTP2_CLIENT_HTTP_STATUS_NOT_FOUND)));
        done.set_value();
      });

  EXPECT_SUCCESS(http_client->PerformRequest(context));
  done.get_future().get();
}

TEST_F(HttpClientV2FixtureTest, ConcurrentReuse) {
  auto request = make_shared<HttpRequest>();
  request->method = HttpMethod::GET;
  request->path = make_shared<string>(
      "http://localhost:" + std::to_string(server->PortInUse()) + "/test");

  vector<promise<void>> done;
  done.reserve(10);
  for (int i = 0; i < 10; ++i) {
    done.emplace_back();
    AsyncContext<HttpRequest, HttpResponse> context(
        request, [&, i](AsyncContext<HttpRequest, HttpResponse>& context) {
          EXPECT_SUCCESS(context.result);
          const auto& bytes = *context.response->body.bytes;
          EXPECT_EQ(string(bytes.begin(), bytes.end()), "hello, world\n");
          done[i].set_value();
        });
    EXPECT_SUCCESS(http_client->PerformRequest(context));
  }
  for (auto& p : done) {
    p.get_future().get();
  }
}

TEST_F(HttpClientV2FixtureTest, LargeData) {
  auto request = make_shared<HttpRequest>();
  size_t to_generate = 1048576UL;
  request->path = make_shared<string>(
      "http://localhost:" + std::to_string(server->PortInUse()) + "/random");
  request->query = make_shared<string>("length=" + std::to_string(to_generate));
  atomic<bool> finished(false);
  AsyncContext<HttpRequest, HttpResponse> context(
      std::move(request),
      [&](AsyncContext<HttpRequest, HttpResponse>& context) {
        EXPECT_SUCCESS(context.result);
        EXPECT_EQ(context.response->body.length,
                  1048576 + SHA256_DIGEST_LENGTH);
        uint8_t hash[SHA256_DIGEST_LENGTH];
        const auto* data = reinterpret_cast<const uint8_t*>(
            context.response->body.bytes->data());
        SHA256(data, to_generate, hash);
        auto ret = memcmp(hash, data + to_generate, SHA256_DIGEST_LENGTH);
        EXPECT_EQ(ret, 0);
        finished.store(true);
      });

  EXPECT_SUCCESS(http_client->PerformRequest(context));
  WaitUntil([&]() { return finished.load(); });
}

TEST_F(HttpClientV2FixtureTest, ClientFinishesContextWhenServerIsStopped) {
  auto request = make_shared<HttpRequest>();
  request->method = HttpMethod::GET;

  {
    request->path = make_shared<string>(
        "http://localhost:" + std::to_string(server->PortInUse()) + "/test");
    promise<void> done;
    AsyncContext<HttpRequest, HttpResponse> context(
        request, [&](AsyncContext<HttpRequest, HttpResponse>& context) {
          EXPECT_THAT(context.result, IsSuccessful());
          const auto& bytes = *context.response->body.bytes;
          EXPECT_EQ(string(bytes.begin(), bytes.end()), "hello, world\n");
          done.set_value();
        });

    EXPECT_THAT(http_client->PerformRequest(context), IsSuccessful());
    done.get_future().get();
  }

  {
    request->path = make_shared<string>(
        "http://localhost:" + std::to_string(server->PortInUse()) + "/stop");

    promise<void> done;
    AsyncContext<HttpRequest, HttpResponse> context(
        request, [&](AsyncContext<HttpRequest, HttpResponse>& context) {
          EXPECT_THAT(
              context.result,
              ResultIs(FailureExecutionResult(
                  errors::
                      SC_DISPATCHER_NOT_ENOUGH_TIME_REMAINED_FOR_OPERATION)));
          done.set_value();
        });
    EXPECT_THAT(http_client->PerformRequest(context), IsSuccessful());
    done.get_future().get();
  }
}

}  // namespace google::scp::core
