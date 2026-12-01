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

#include <atomic>
#include <chrono>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "cc/core/async_executor/mock/mock_async_executor.h"
#include "cc/core/http2_client/src/error_codes.h"
#include "cc/core/http2_client/src/http_connection_pool_v2.h"
#include "cc/core/http2_client/src/http_connection_v2.h"
#include "cc/core/interface/async_executor_interface.h"
#include "core/test/utils/conditional_wait.h"
#include "public/core/test/interface/execution_result_matchers.h"

using google::scp::core::async_executor::mock::MockAsyncExecutor;

namespace google::scp::core {
namespace {

class StubHttpConnectionV2 : public HttpConnectionV2 {
 public:
  StubHttpConnectionV2(
      const std::shared_ptr<AsyncExecutorInterface>& async_executor,
      const std::string& host, const std::string& service, bool is_https)
      : HttpConnectionV2(async_executor, host, service, is_https) {}

  ExecutionResult Init() noexcept override { return SuccessExecutionResult(); }

  ExecutionResult Run() noexcept override { return SuccessExecutionResult(); }

  ExecutionResult Stop() noexcept override { return SuccessExecutionResult(); }

  void SetIsDropped() {
    state_.store(State::kDropped, std::memory_order_release);
  }

  void SetIsNotDropped() {
    State expected = State::kDropped;
    state_.compare_exchange_strong(expected, State::kStopped,
                                   std::memory_order_acq_rel);
  }

  void SetIsNotReady() {
    State expected = State::kReady;
    state_.compare_exchange_strong(expected, State::kConnecting,
                                   std::memory_order_acq_rel);
  }

  void SetIsReady() { state_.store(State::kReady, std::memory_order_release); }
};

class BlockingStopHttpConnectionV2 : public StubHttpConnectionV2 {
 public:
  BlockingStopHttpConnectionV2(
      const std::shared_ptr<AsyncExecutorInterface>& async_executor,
      const std::string& host, const std::string& service, bool is_https,
      std::promise<void>* stop_entered, std::shared_future<void> release_stop)
      : StubHttpConnectionV2(async_executor, host, service, is_https),
        stop_entered_(stop_entered),
        release_stop_(std::move(release_stop)) {}

  ExecutionResult Stop() noexcept override {
    if (!stop_blocked_.exchange(true)) {
      stop_entered_->set_value();
      release_stop_.wait();
    }
    return StubHttpConnectionV2::Stop();
  }

 private:
  std::atomic<bool> stop_blocked_{false};
  std::promise<void>* stop_entered_;
  std::shared_future<void> release_stop_;
};

class FailingInitHttpConnectionV2 : public StubHttpConnectionV2 {
 public:
  FailingInitHttpConnectionV2(
      const std::shared_ptr<AsyncExecutorInterface>& async_executor,
      const std::string& host, const std::string& service, bool is_https)
      : StubHttpConnectionV2(async_executor, host, service, is_https) {}

  ExecutionResult Init() noexcept override {
    int attempt = init_calls_.fetch_add(1);
    if (attempt == 1) {
      // Fail on the first recycle attempt (attempt 0 is initial creation).
      return FailureExecutionResult(
          errors::SC_HTTP2_CLIENT_CONNECTION_INITIALIZATION_FAILED);
    }
    return StubHttpConnectionV2::Init();
  }

  int InitCalls() const { return init_calls_.load(); }

 private:
  std::atomic<int> init_calls_{0};
};

class FailingRunHttpConnectionV2 : public StubHttpConnectionV2 {
 public:
  FailingRunHttpConnectionV2(
      const std::shared_ptr<AsyncExecutorInterface>& async_executor,
      const std::string& host, const std::string& service, bool is_https)
      : StubHttpConnectionV2(async_executor, host, service, is_https) {}

  ExecutionResult Run() noexcept override {
    int attempt = run_calls_.fetch_add(1);
    if (attempt == 1) {
      // Fail on the first recycle attempt (attempt 0 is initial creation).
      return FailureExecutionResult(
          errors::SC_HTTP2_CLIENT_CONNECTION_INITIALIZATION_FAILED);
    }
    return StubHttpConnectionV2::Run();
  }

  ExecutionResult Stop() noexcept override {
    stop_calls_.fetch_add(1);
    return StubHttpConnectionV2::Stop();
  }

  int RunCalls() const { return run_calls_.load(); }

  int StopCalls() const { return stop_calls_.load(); }

 private:
  std::atomic<int> run_calls_{0};
  std::atomic<int> stop_calls_{0};
};

class FailingStopHttpConnectionV2 : public StubHttpConnectionV2 {
 public:
  FailingStopHttpConnectionV2(
      const std::shared_ptr<AsyncExecutorInterface>& async_executor,
      const std::string& host, const std::string& service, bool is_https,
      bool fail_stop)
      : StubHttpConnectionV2(async_executor, host, service, is_https),
        fail_stop_(fail_stop) {}

  ExecutionResult Stop() noexcept override {
    stop_calls_.fetch_add(1);
    if (fail_stop_) {
      return FailureExecutionResult(
          errors::SC_HTTP2_CLIENT_CONNECTION_STOP_FAILED);
    }
    return StubHttpConnectionV2::Stop();
  }

  int StopCalls() const { return stop_calls_.load(); }

 private:
  bool fail_stop_;
  std::atomic<int> stop_calls_{0};
};

class TestHttpConnectionPoolV2 : public HttpConnectionPoolV2 {
 public:
  TestHttpConnectionPoolV2(
      const std::shared_ptr<AsyncExecutorInterface>& async_executor,
      size_t max_connection_per_host)
      : HttpConnectionPoolV2(async_executor, max_connection_per_host) {}

  std::shared_ptr<HttpConnectionV2> CreateHttpConnection(
      std::string host, std::string service, bool is_https,
      TimeDuration http2_read_timeout_in_sec) override {
    if (create_connection_override_) {
      return create_connection_override_(host, service, is_https);
    }
    return HttpConnectionPoolV2::CreateHttpConnection(
        host, service, is_https, http2_read_timeout_in_sec);
  }

  std::map<std::string, std::vector<std::shared_ptr<HttpConnectionV2>>>
  GetConnectionsMap() {
    std::vector<std::string> keys;
    EXPECT_SUCCESS(connections_.Keys(keys));

    std::map<std::string, std::vector<std::shared_ptr<HttpConnectionV2>>>
        connections;
    for (auto& key : keys) {
      std::shared_ptr<HttpConnectionPoolV2::HttpConnectionPoolEntry> value;
      EXPECT_SUCCESS(connections_.Find(key, value));
      for (auto& http_connection : value->http_connections) {
        connections[key].push_back(http_connection);
      }
    }
    return connections;
  }

  void RecycleConnection(
      std::shared_ptr<HttpConnectionV2>& connection) noexcept override {
    if (recycle_connection_override_) {
      return recycle_connection_override_(connection);
    }
    return HttpConnectionPoolV2::RecycleConnection(connection);
  }

  std::function<std::shared_ptr<HttpConnectionV2>(std::string, std::string,
                                                  bool)>
      create_connection_override_;
  std::function<void(std::shared_ptr<HttpConnectionV2>&)>
      recycle_connection_override_;
};

}  // namespace

class HttpConnectionPoolV2Test : public testing::Test {
 protected:
  void SetUp() override {
    async_executor_ = std::make_shared<MockAsyncExecutor>();
    connection_pool_ = std::make_unique<TestHttpConnectionPoolV2>(
        async_executor_, num_connections_per_host_);

    EXPECT_SUCCESS(async_executor_->Init());
    EXPECT_SUCCESS(connection_pool_->Init());

    EXPECT_SUCCESS(async_executor_->Run());
    EXPECT_SUCCESS(connection_pool_->Run());
  }

  void TearDown() override {
    EXPECT_SUCCESS(connection_pool_->Stop());
    EXPECT_SUCCESS(async_executor_->Stop());
  }

  std::shared_ptr<AsyncExecutorInterface> async_executor_;
  std::unique_ptr<TestHttpConnectionPoolV2> connection_pool_;
  size_t num_connections_per_host_ = 10;
};

TEST_F(HttpConnectionPoolV2Test,
       GetConnectionCreatesAndReusesRoundRobinConnections) {
  connection_pool_->create_connection_override_ =
      [async_executor = async_executor_](std::string host, std::string service,
                                         bool is_https) {
        auto conn = std::make_shared<StubHttpConnectionV2>(async_executor, host,
                                                           service, is_https);
        conn->SetIsNotDropped();
        conn->SetIsReady();
        return conn;
      };

  auto uri1 = std::make_shared<Uri>("https://www.google.com:80");
  auto uri2 = std::make_shared<Uri>("https://www.microsoft.com:80");

  std::vector<std::shared_ptr<HttpConnectionV2>> pass1;
  std::vector<std::shared_ptr<HttpConnectionV2>> pass2;
  for (size_t i = 0; i < num_connections_per_host_; ++i) {
    std::shared_ptr<HttpConnectionV2> conn;
    EXPECT_SUCCESS(connection_pool_->GetConnection(uri1, conn));
    pass1.push_back(conn);
  }
  for (size_t i = 0; i < num_connections_per_host_; ++i) {
    std::shared_ptr<HttpConnectionV2> conn;
    EXPECT_SUCCESS(connection_pool_->GetConnection(uri1, conn));
    pass2.push_back(conn);
  }
  EXPECT_EQ(pass1, pass2);

  std::shared_ptr<HttpConnectionV2> conn_host2;
  EXPECT_SUCCESS(connection_pool_->GetConnection(uri2, conn_host2));
  auto map = connection_pool_->GetConnectionsMap();
  EXPECT_EQ(map.size(), 2);
  EXPECT_EQ(map["www.google.com:80"].size(), num_connections_per_host_);
  EXPECT_EQ(map["www.microsoft.com:80"].size(), num_connections_per_host_);
  EXPECT_NE(pass1[0], conn_host2);
}

TEST_F(HttpConnectionPoolV2Test,
       GetConnectionOnADroppedConnectionRecyclesAndFallsBackToReady) {
  std::atomic<size_t> create_connection_counter(0);
  std::atomic<bool> recycle_invoked_on_connection(false);
  connection_pool_->create_connection_override_ =
      [&, async_executor = async_executor_](
          std::string host, std::string service, bool is_https) {
        auto connection = std::make_shared<StubHttpConnectionV2>(
            async_executor, host, service, is_https);
        if (create_connection_counter % 2 != 0) {
          connection->SetIsDropped();
          connection->SetIsNotReady();
          if (!connection_pool_->recycle_connection_override_) {
            connection_pool_->recycle_connection_override_ =
                [connection, &recycle_invoked_on_connection](
                    std::shared_ptr<HttpConnectionV2>& connection_to_recycle) {
                  if (connection == connection_to_recycle) {
                    recycle_invoked_on_connection = true;
                  }
                };
          }
        } else {
          connection->SetIsNotDropped();
          connection->SetIsReady();
        }
        create_connection_counter++;
        return connection;
      };

  auto uri = std::make_shared<Uri>("https://www.google.com:80");
  std::shared_ptr<HttpConnectionV2> connection1;
  EXPECT_SUCCESS(connection_pool_->GetConnection(uri, connection1));

  auto connections = connection_pool_->GetConnectionsMap()["www.google.com:80"];
  EXPECT_EQ(connection1, connections[0]);

  std::shared_ptr<HttpConnectionV2> connection2;
  EXPECT_SUCCESS(connection_pool_->GetConnection(uri, connection2));
  EXPECT_EQ(connection2, connections[2]);

  test::WaitUntil([&]() { return recycle_invoked_on_connection.load(); });
}

TEST_F(HttpConnectionPoolV2Test,
       GetConnectionOnNotReadyConnectionsListReturnsRetryError) {
  std::atomic<size_t> create_connection_counter(0);
  connection_pool_->create_connection_override_ =
      [&, async_executor = async_executor_](
          std::string host, std::string service, bool is_https) {
        auto connection = std::make_shared<StubHttpConnectionV2>(
            async_executor, host, service, is_https);
        if (create_connection_counter % 2 != 0) {
          connection->SetIsDropped();
          connection->SetIsNotReady();
        } else {
          connection->SetIsNotDropped();
          connection->SetIsNotReady();
        }
        create_connection_counter++;
        return connection;
      };

  auto uri = std::make_shared<Uri>("https://www.google.com:80");
  std::shared_ptr<HttpConnectionV2> connection1;
  EXPECT_SUCCESS(connection_pool_->GetConnection(uri, connection1));

  auto connections = connection_pool_->GetConnectionsMap()["www.google.com:80"];
  EXPECT_EQ(connection1, connections[0]);

  std::shared_ptr<HttpConnectionV2> connection2;
  EXPECT_THAT(connection_pool_->GetConnection(uri, connection2),
              test::ResultIs(RetryExecutionResult(
                  errors::SC_HTTP2_CLIENT_HTTP_CONNECTION_NOT_READY)));
  EXPECT_EQ(connection2, connections[1]);
}

TEST_F(HttpConnectionPoolV2Test,
       GetConnectionDoesNotBlockOnConcurrentRecycleOfAnotherConnection) {
  std::promise<void> stop_entered;
  auto stop_entered_future = stop_entered.get_future();
  std::promise<void> release_stop;
  auto release_stop_future = release_stop.get_future().share();

  std::atomic<size_t> create_counter_host1(0);
  connection_pool_->create_connection_override_ =
      [&, async_executor = async_executor_](
          std::string host, std::string service,
          bool is_https) -> std::shared_ptr<HttpConnectionV2> {
    if (host == "host1.example.com") {
      size_t idx = create_counter_host1.fetch_add(1);
      if (idx == 0) {
        auto conn = std::make_shared<BlockingStopHttpConnectionV2>(
            async_executor, host, service, is_https, &stop_entered,
            release_stop_future);
        conn->SetIsDropped();
        conn->SetIsNotReady();
        return conn;
      }
      auto conn = std::make_shared<StubHttpConnectionV2>(async_executor, host,
                                                         service, is_https);
      conn->SetIsNotDropped();
      conn->SetIsReady();
      return conn;
    }
    auto conn = std::make_shared<StubHttpConnectionV2>(async_executor, host,
                                                       service, is_https);
    conn->SetIsNotDropped();
    conn->SetIsReady();
    return conn;
  };

  auto uri1 = std::make_shared<Uri>("https://host1.example.com:443");
  auto uri2 = std::make_shared<Uri>("https://host2.example.com:443");

  std::shared_ptr<HttpConnectionV2> host2_initial_conn;
  ASSERT_SUCCESS(connection_pool_->GetConnection(uri2, host2_initial_conn));
  auto host2_conns =
      connection_pool_->GetConnectionsMap()["host2.example.com:443"];
  ASSERT_GE(host2_conns.size(), 2);
  std::static_pointer_cast<StubHttpConnectionV2>(host2_conns[1])
      ->SetIsDropped();
  std::static_pointer_cast<StubHttpConnectionV2>(host2_conns[1])
      ->SetIsNotReady();

  // Thread 1 hits host1's dropped connection 0 and blocks inside Stop().
  std::shared_ptr<HttpConnectionV2> thread1_conn;
  ExecutionResult thread1_result = FailureExecutionResult(SC_UNKNOWN);
  std::thread recycler_thread([&]() {
    thread1_result = connection_pool_->GetConnection(uri1, thread1_conn);
  });

  const auto stop_wait_status =
      stop_entered_future.wait_for(std::chrono::seconds(5));
  if (stop_wait_status != std::future_status::ready) {
    release_stop.set_value();
    recycler_thread.join();
    FAIL() << "Timed out waiting for recycler thread to enter Stop()";
  }

  // While Thread 1 is blocked recycling host1[0], another caller hitting
  // host2's dropped connection must NOT block on host1's recycle.
  std::promise<ExecutionResult> host2_done;
  auto host2_done_future = host2_done.get_future();
  std::shared_ptr<HttpConnectionV2> host2_conn;
  std::thread host2_thread([&]() {
    host2_done.set_value(connection_pool_->GetConnection(uri2, host2_conn));
  });

  // Also verify a second caller landing on the exact same dropped connection
  // (host1[0]) does not block on Thread 1's in-progress recycle and falls back
  // to a ready connection on every iteration.
  auto host1_conns =
      connection_pool_->GetConnectionsMap()["host1.example.com:443"];
  std::shared_ptr<HttpConnectionV2> blocked_host1_conn =
      host1_conns.empty() ? nullptr : host1_conns[0];
  std::promise<ExecutionResult> host1_second_done;
  auto host1_second_future = host1_second_done.get_future();
  std::atomic<bool> all_host1_ready(true);
  std::atomic<bool> saw_blocked_conn(false);
  std::thread host1_second_thread([&]() {
    ExecutionResult last_res = SuccessExecutionResult();
    for (size_t i = 0; i < num_connections_per_host_; ++i) {
      std::shared_ptr<HttpConnectionV2> conn;
      last_res = connection_pool_->GetConnection(uri1, conn);
      if (!last_res.Successful()) {
        break;
      }
      if (!conn || !conn->IsReady()) {
        all_host1_ready.store(false);
      }
      if (conn == blocked_host1_conn) {
        saw_blocked_conn.store(true);
      }
    }
    host1_second_done.set_value(last_res);
  });

  auto wait_status_host2 = host2_done_future.wait_for(std::chrono::seconds(1));
  auto wait_status_host1 =
      host1_second_future.wait_for(std::chrono::seconds(1));

  // Always unblock Thread 1 before asserting so teardown never deadlocks.
  release_stop.set_value();
  recycler_thread.join();
  host2_thread.join();
  host1_second_thread.join();

  EXPECT_EQ(wait_status_host2, std::future_status::ready)
      << "GetConnection on host2 blocked on host1's in-progress recycle!";
  if (wait_status_host2 == std::future_status::ready) {
    EXPECT_SUCCESS(host2_done_future.get());
    EXPECT_NE(host2_conn, nullptr);
    EXPECT_TRUE(host2_conn->IsReady());
  }
  EXPECT_EQ(wait_status_host1, std::future_status::ready)
      << "GetConnection on same dropped host1[0] blocked on in-progress "
         "recycle!";
  if (wait_status_host1 == std::future_status::ready) {
    EXPECT_SUCCESS(host1_second_future.get());
    EXPECT_TRUE(all_host1_ready.load());
    EXPECT_FALSE(saw_blocked_conn.load());
  }
  EXPECT_SUCCESS(thread1_result);
}

TEST_F(HttpConnectionPoolV2Test,
       RecycleConnectionFailureKeepsConnectionDroppedForRetry) {
  std::shared_ptr<FailingInitHttpConnectionV2> failing_conn;
  std::atomic<size_t> create_counter(0);
  connection_pool_->create_connection_override_ =
      [&, async_executor = async_executor_](
          std::string host, std::string service,
          bool is_https) -> std::shared_ptr<HttpConnectionV2> {
    size_t idx = create_counter.fetch_add(1);
    if (idx == 0) {
      failing_conn = std::make_shared<FailingInitHttpConnectionV2>(
          async_executor, host, service, is_https);
      failing_conn->SetIsDropped();
      failing_conn->SetIsNotReady();
      return failing_conn;
    }
    auto conn = std::make_shared<StubHttpConnectionV2>(async_executor, host,
                                                       service, is_https);
    conn->SetIsNotDropped();
    conn->SetIsReady();
    return conn;
  };

  auto uri = std::make_shared<Uri>("https://retry-recycle.example.com:443");

  // First GetConnection lands on index 0 (dropped), calls RecycleConnection ->
  // Init() fails, falls back to ready connection index 1.
  std::shared_ptr<HttpConnectionV2> conn1;
  EXPECT_SUCCESS(connection_pool_->GetConnection(uri, conn1));
  ASSERT_NE(failing_conn, nullptr);
  EXPECT_NE(conn1, failing_conn);
  EXPECT_EQ(failing_conn->InitCalls(), 2);
  // Because recycle failed, failing_conn MUST remain dropped so a future
  // GetConnection retries recycling it instead of stranding it permanently.
  EXPECT_TRUE(failing_conn->IsDropped());

  // Advance round-robin around the remaining slots so the next call lands on
  // index 0 again.
  for (size_t i = 1; i < num_connections_per_host_; ++i) {
    std::shared_ptr<HttpConnectionV2> other_conn;
    EXPECT_SUCCESS(connection_pool_->GetConnection(uri, other_conn));
  }

  // Now index 0 is selected again; RecycleConnection should retry Init() and
  // succeed on attempt 2 (init_calls == 3).
  std::shared_ptr<HttpConnectionV2> conn_after_retry;
  EXPECT_SUCCESS(connection_pool_->GetConnection(uri, conn_after_retry));
  EXPECT_EQ(failing_conn->InitCalls(), 3);
  EXPECT_FALSE(failing_conn->IsDropped());
}

TEST_F(HttpConnectionPoolV2Test,
       RecycleConnectionRunFailureStopsAndKeepsDroppedForRetry) {
  std::shared_ptr<FailingRunHttpConnectionV2> failing_conn;
  std::atomic<size_t> create_counter(0);
  connection_pool_->create_connection_override_ =
      [&, async_executor = async_executor_](
          std::string host, std::string service,
          bool is_https) -> std::shared_ptr<HttpConnectionV2> {
    size_t idx = create_counter.fetch_add(1);
    if (idx == 0) {
      failing_conn = std::make_shared<FailingRunHttpConnectionV2>(
          async_executor, host, service, is_https);
      failing_conn->SetIsDropped();
      failing_conn->SetIsNotReady();
      return failing_conn;
    }
    auto conn = std::make_shared<StubHttpConnectionV2>(async_executor, host,
                                                       service, is_https);
    conn->SetIsNotDropped();
    conn->SetIsReady();
    return conn;
  };

  auto uri = std::make_shared<Uri>("https://retry-run.example.com:443");

  std::shared_ptr<HttpConnectionV2> conn1;
  EXPECT_SUCCESS(connection_pool_->GetConnection(uri, conn1));
  ASSERT_NE(failing_conn, nullptr);
  EXPECT_NE(conn1, failing_conn);
  EXPECT_EQ(failing_conn->RunCalls(), 2);
  // Recycle stops the connection before Reset/Init/Run and stops it again on
  // Run() failure so newly initialized resources are not leaked.
  EXPECT_EQ(failing_conn->StopCalls(), 2);
  EXPECT_TRUE(failing_conn->IsDropped());

  for (size_t i = 1; i < num_connections_per_host_; ++i) {
    std::shared_ptr<HttpConnectionV2> other_conn;
    EXPECT_SUCCESS(connection_pool_->GetConnection(uri, other_conn));
  }

  std::shared_ptr<HttpConnectionV2> conn_after_retry;
  EXPECT_SUCCESS(connection_pool_->GetConnection(uri, conn_after_retry));
  EXPECT_EQ(failing_conn->RunCalls(), 3);
  EXPECT_FALSE(failing_conn->IsDropped());
}

TEST_F(HttpConnectionPoolV2Test,
       GetConnectionFallsBackFromNotReadyNonDroppedConnection) {
  std::atomic<size_t> create_counter(0);
  connection_pool_->create_connection_override_ =
      [&, async_executor = async_executor_](
          std::string host, std::string service,
          bool is_https) -> std::shared_ptr<HttpConnectionV2> {
    auto conn = std::make_shared<StubHttpConnectionV2>(async_executor, host,
                                                       service, is_https);
    conn->SetIsNotDropped();
    if (create_counter.fetch_add(1) == 0) {
      // Simulate a connection mid-recycle or still establishing TCP/TLS.
      conn->SetIsNotReady();
    } else {
      conn->SetIsReady();
    }
    return conn;
  };

  auto uri = std::make_shared<Uri>("https://connecting.example.com:443");
  std::shared_ptr<HttpConnectionV2> conn;
  EXPECT_SUCCESS(connection_pool_->GetConnection(uri, conn));
  auto conns =
      connection_pool_->GetConnectionsMap()["connecting.example.com:443"];
  ASSERT_GE(conns.size(), 2);
  EXPECT_EQ(conn, conns[1]);
  EXPECT_TRUE(conn->IsReady());
}

TEST(HttpConnectionPoolV2StandaloneTest,
     StopContinuesStoppingRemainingConnectionsAfterFailure) {
  auto async_executor = std::make_shared<MockAsyncExecutor>();
  ASSERT_SUCCESS(async_executor->Init());
  ASSERT_SUCCESS(async_executor->Run());

  constexpr size_t kNumConnections = 3;
  auto pool = std::make_unique<TestHttpConnectionPoolV2>(async_executor,
                                                         kNumConnections);
  ASSERT_SUCCESS(pool->Init());
  ASSERT_SUCCESS(pool->Run());

  std::vector<std::shared_ptr<FailingStopHttpConnectionV2>> created;
  std::atomic<size_t> idx(0);
  pool->create_connection_override_ = [&](std::string host, std::string service,
                                          bool is_https) {
    size_t i = idx.fetch_add(1);
    auto conn = std::make_shared<FailingStopHttpConnectionV2>(
        async_executor, host, service, is_https, /*fail_stop=*/(i == 0));
    conn->SetIsNotDropped();
    conn->SetIsReady();
    created.push_back(conn);
    return conn;
  };

  auto uri = std::make_shared<Uri>("https://stop-all.example.com:443");
  std::shared_ptr<HttpConnectionV2> conn;
  ASSERT_SUCCESS(pool->GetConnection(uri, conn));
  ASSERT_EQ(created.size(), kNumConnections);

  EXPECT_THAT(pool->Stop(),
              test::ResultIs(FailureExecutionResult(
                  errors::SC_HTTP2_CLIENT_CONNECTION_STOP_FAILED)));
  for (const auto& c : created) {
    EXPECT_EQ(c->StopCalls(), 1);
  }
  EXPECT_SUCCESS(async_executor->Stop());
}

}  // namespace google::scp::core
