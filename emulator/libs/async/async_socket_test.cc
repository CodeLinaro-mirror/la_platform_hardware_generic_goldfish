#include "goldfish/async/async_socket.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <future>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "absl/log/log.h"
#include "absl/status/status_matchers.h"
#include "absl/strings/str_format.h"
#include "absl/synchronization/notification.h"
#include "absl/time/time.h"

#include "android/base/system.h"
#include "goldfish/async/async_socket_factory.h"
#include "goldfish/async/async_socket_server.h"
#include "goldfish/async/event_loop.h"
#include "goldfish/async/libuv_event_loop.h"
#include "goldfish/async/libuv_socket_factory.h"
#include "goldfish/file/scoped_temp_dir.h"
#include "goldfish/network/dns_resolver.h"
#include "goldfish/network/endpoint.h"

namespace goldfish::async {
using namespace std::chrono_literals;
using absl_testing::IsOk;
using network::Endpoint;
using network::GetPortFromEndpoint;
using network::ToEndpoint;
using network::ToIpAddress;
using network::UnEndpoint;

// =================================================================
//                      TEST FIXTURE
// =================================================================

class AsyncSocketTest : public ::testing::Test {
  protected:
    void SetUp() override {
        event_loop_ = LibuvEventLoop::Create();
        raw_event_loop_ = event_loop_.get();
        factory_ = std::make_unique<LibuvAsyncSocketFactory>();
        loop_thread_ = std::thread([this] { raw_event_loop_->Run().IgnoreError(); });
        // Wait for the loop to actually start.
        while (raw_event_loop_->GetState() != LooperStatusEvent::State::kRunning) {
            std::this_thread::sleep_for(10ms);
        }
    }

    void TearDown() override {
        auto s = raw_event_loop_->ShutdownAndWait(absl::Milliseconds(100));
        ASSERT_THAT(s, absl_testing::IsOk());
        if (loop_thread_.joinable()) {
            loop_thread_.join();
        }
    }

    template <typename T>
    void RunUntil(std::future<T>& future, std::chrono::milliseconds timeout = 2s) {
        ASSERT_EQ(future.wait_for(timeout), std::future_status::ready);
    }

    void RunUntil(std::future<void>& future) {
        ASSERT_EQ(future.wait_for(2s), std::future_status::ready);
    }

    template <typename F>
    auto PostAndWait(F&& func) -> decltype(func()) {
        auto res = raw_event_loop_->PostAndWait(std::forward<F>(func));
        EXPECT_THAT(res, absl_testing::IsOk());
        if constexpr (std::is_void_v<decltype(func())>) {
            return;
        } else {
            return *res;
        }
    }

    std::unique_ptr<LibuvEventLoop> event_loop_;
    LibuvEventLoop* raw_event_loop_;
    std::shared_ptr<AsyncSocketFactory> factory_;
    std::thread loop_thread_;
};

// =================================================================
//                      UPDATED TESTS
// =================================================================

TEST_F(AsyncSocketTest, ConnectAndClose) {
    std::promise<void> connected_promise;
    auto connected_future = connected_promise.get_future();
    std::promise<void> client_closed_promise;
    auto client_closed_future = client_closed_promise.get_future();

    auto on_connect = [&](std::shared_ptr<AsyncSocket> socket) -> bool {
        socket->SetOnReadCallbackNoFlowControl([](std::string_view data, absl::Status err) {});

        connected_promise.set_value();
        LOG(INFO) << "Server received connection, closing incoming.";
        // Let's be alive a bit so we don't get crazy concurrency.
        std::this_thread::sleep_for(10ms);
        socket->Close();
        return true;
    };

    ScopedAsyncServer server(PostAndWait([&] {
        auto endpoint = ToEndpoint(ToIpAddress("127.0.0.1").value(), 0);
        return factory_->CreateServer(raw_event_loop_, endpoint, on_connect);
    }));
    ASSERT_NE(server, nullptr);
    Endpoint endpoint = PostAndWait([&] { return server->GetEndpoint(); });

    ScopedAsyncSocket client(PostAndWait(
            [&, endpoint] { return factory_->CreateSocket(raw_event_loop_, endpoint); }));
    ASSERT_NE(client, nullptr);

    raw_event_loop_
            ->Post([&]() {
                client->SetOnConnectedCallback([](AsyncSocket& socket, absl::Status err) {
                    LOG(INFO) << err;
                    socket.SetOnReadCallbackNoFlowControl(
                            [](std::string_view data, absl::Status err) {});
                });
                client->SetOnCloseCallback([&] {
                    LOG(INFO) << "Client is closed";
                    client_closed_promise.set_value();
                });
                ASSERT_THAT(client->Connect(), IsOk());
            })
            .IgnoreError();

    RunUntil(connected_future);
    RunUntil(client_closed_future);
}

TEST_F(AsyncSocketTest, ClientCanSendData) {
    const std::string sent_message = "Hello, from the client!";
    std::promise<std::string> received_promise;
    auto received_future = received_promise.get_future();
    std::promise<void> closed_promise;
    auto closed_future = closed_promise.get_future();

    // We need to store the server-side socket, a Scoped wrapper in a vector is
    // perfect.
    std::vector<ScopedAsyncSocket> server_sockets;
    std::mutex server_sockets_mutex;

    auto on_connect = [&](std::shared_ptr<AsyncSocket> socket) -> bool {
        socket->SetOnReadCallbackNoFlowControl([&](std::string_view data, absl::Status err) {
            if (err.ok()) received_promise.set_value(std::string(data));
        });

        std::lock_guard<std::mutex> lock(server_sockets_mutex);
        server_sockets.emplace_back(std::move(socket));
        return true;
    };

    ScopedAsyncServer server(PostAndWait([&] {
        auto endpoint = ToEndpoint(ToIpAddress("127.0.0.1").value(), 0);
        return factory_->CreateServer(raw_event_loop_, endpoint, on_connect);
    }));
    ASSERT_NE(server, nullptr);
    Endpoint endpoint = PostAndWait([&] { return server->GetEndpoint(); });

    ScopedAsyncSocket client(PostAndWait(
            [&, endpoint] { return factory_->CreateSocket(raw_event_loop_, endpoint); }));
    ASSERT_NE(client, nullptr);

    raw_event_loop_
            ->Post([&]() {
                client->SetOnCloseCallback([&] { closed_promise.set_value(); });
                client->SetOnConnectedCallback([&](AsyncSocket& socket, absl::Status err) {
                    ASSERT_EQ(&socket, client.get());

                    client->SetOnReadCallbackNoFlowControl(
                            [](std::string_view data, absl::Status err) {});

                    ASSERT_THAT(client->Send(sent_message.data(), sent_message.size(),
                                             [&](auto) { client->Close(); }),
                                IsOk());
                });
                ASSERT_THAT(client->Connect(), IsOk());
            })
            .IgnoreError();

    RunUntil(received_future);
    EXPECT_EQ(received_future.get(), sent_message);

    RunUntil(closed_future);
}

TEST_F(AsyncSocketTest, EchoTest) {
    const std::string original_message = "Ping";
    std::promise<std::string> echo_promise;
    auto echo_future = echo_promise.get_future();
    std::vector<ScopedAsyncSocket> server_sockets;
    std::mutex server_sockets_mutex;

    auto on_connect = [&](std::shared_ptr<AsyncSocket> socket) -> bool {
        socket->SetOnReadCallbackNoFlowControl(
                [sock = socket.get()](std::string_view data, absl::Status err) {
                    ASSERT_THAT(sock->Send(data.data(), data.size()), IsOk());
                });
        // Keep the socket alive by moving it into the scoped vector
        std::lock_guard<std::mutex> lock(server_sockets_mutex);
        server_sockets.emplace_back(std::move(socket));
        return true;
    };

    ScopedAsyncServer server(PostAndWait([&] {
        auto endpoint = ToEndpoint(ToIpAddress("127.0.0.1").value(), 0);
        return factory_->CreateServer(raw_event_loop_, endpoint, on_connect);
    }));
    ASSERT_NE(server, nullptr);
    Endpoint endpoint = PostAndWait([&] { return server->GetEndpoint(); });

    ScopedAsyncSocket client(PostAndWait(
            [&, endpoint] { return factory_->CreateSocket(raw_event_loop_, endpoint); }));
    ASSERT_NE(client, nullptr);

    raw_event_loop_
            ->Post([&]() {
                client->SetOnReadCallbackNoFlowControl(
                        [&](std::string_view data, absl::Status err) {
                            echo_promise.set_value(std::string(data));
                        });
                client->SetOnConnectedCallback([&original_message, &echo_promise](
                                                       AsyncSocket& socket, absl::Status err) {
                    socket.SetOnReadCallbackNoFlowControl(
                            [&echo_promise](std::string_view data, absl::Status err) {
                                echo_promise.set_value(std::string(data));
                            });

                    ASSERT_THAT(socket.Send(original_message.data(), original_message.size()),
                                IsOk());
                });
                ASSERT_THAT(client->Connect(), IsOk());
            })
            .IgnoreError();

    RunUntil(echo_future);
    EXPECT_EQ(echo_future.get(), original_message);
}

TEST_F(AsyncSocketTest, EchoTest_un) {
#ifdef _WIN32
    const std::string un_path(absl::StrFormat("\\\\.\\pipe\\EchoTest_un_%d",
                                              android::base::System::GetCurrentProcessPid()));
#else
    // Bind under /tmp rather than $TEST_TMPDIR so the path fits within
    // sockaddr_un::sun_path (104 bytes on macOS, 108 bytes on Linux).
    auto tmpdir = android::base::file::ScopedTempDir::Create("/tmp", "un");
    ASSERT_THAT(tmpdir, IsOk());
    const std::filesystem::path un_path = tmpdir->Path() / "sock";
    ASSERT_LT(un_path.string().size(), UnEndpoint::kMaxSize)
            << "AF_UNIX has a limit (" << UnEndpoint::kMaxSize
            << ") on the path size, the test path (" << un_path << ") is "
            << un_path.string().size();
#endif

    const absl::StatusOr<UnEndpoint> un_ep = UnEndpoint::Create(un_path);
    ASSERT_THAT(un_ep, IsOk());
    const auto endpoint = Endpoint(*un_ep);

    const std::string original_message = "Ping";
    std::promise<std::string> echo_promise;
    auto echo_future = echo_promise.get_future();
    std::vector<ScopedAsyncSocket> server_sockets;
    std::mutex server_sockets_mutex;

    auto on_connect = [&](std::shared_ptr<AsyncSocket> socket) -> bool {
        socket->SetOnReadCallbackNoFlowControl(
                [sock = socket.get()](std::string_view data, absl::Status err) {
                    ASSERT_THAT(sock->Send(data.data(), data.size()), IsOk());
                });
        // Keep the socket alive by moving it into the scoped vector
        std::lock_guard<std::mutex> lock(server_sockets_mutex);
        server_sockets.emplace_back(std::move(socket));
        return true;
    };

    ScopedAsyncServer server(PostAndWait([&, endpoint] {
        return factory_->CreateServer(raw_event_loop_, endpoint, on_connect);
    }));
    ASSERT_NE(server, nullptr) << "Failed to bind an AF_UNIX server to '" << un_path << "'";

    const Endpoint returned_endpoint = PostAndWait([&] { return server->GetEndpoint(); });
    EXPECT_EQ(endpoint, returned_endpoint);

    ScopedAsyncSocket client(PostAndWait(
            [&, endpoint] { return factory_->CreateSocket(raw_event_loop_, endpoint); }));
    ASSERT_NE(client, nullptr);

    raw_event_loop_
            ->Post([&]() {
                client->SetOnReadCallbackNoFlowControl(
                        [&](std::string_view data, absl::Status err) {
                            echo_promise.set_value(std::string(data));
                        });
                client->SetOnConnectedCallback([&original_message, &echo_promise](
                                                       AsyncSocket& socket, absl::Status err) {
                    socket.SetOnReadCallbackNoFlowControl(
                            [&echo_promise](std::string_view data, absl::Status err) {
                                echo_promise.set_value(std::string(data));
                            });

                    ASSERT_THAT(socket.Send(original_message.data(), original_message.size()),
                                IsOk());
                });
                ASSERT_THAT(client->Connect(), IsOk());
            })
            .IgnoreError();

    RunUntil(echo_future);
    EXPECT_EQ(echo_future.get(), original_message);
}

TEST_F(AsyncSocketTest, LargeDataTransfer) {
    std::string large_message;
    large_message.reserve(5 * 1024 * 1024);
    for (int i = 0; i < (5 * 1024 * 1024) / 10; ++i) large_message.append("0123456789");

    ScopedAsyncSocket server_socket;  // Will hold the server-side socket
    std::promise<size_t> received_size_promise;
    auto received_size_future = received_size_promise.get_future();
    std::stringstream received_data;
    std::mutex received_mutex;

    auto on_connect = [&](std::shared_ptr<AsyncSocket> socket) -> bool {
        socket->SetOnReadCallbackNoFlowControl([&](std::string_view data, absl::Status err) {
            std::lock_guard<std::mutex> lock(received_mutex);
            received_data << data;
        });
        socket->SetOnCloseCallback(
                [&] { received_size_promise.set_value(received_data.str().size()); });

        // Assign to the Scoped wrapper in the outer scope to manage lifetime
        server_socket = ScopedAsyncSocket(std::move(socket));
        return true;
    };

    ScopedAsyncServer server(PostAndWait([&] {
        auto endpoint = ToEndpoint(ToIpAddress("127.0.0.1").value(), 0);
        return factory_->CreateServer(raw_event_loop_, endpoint, on_connect);
    }));
    ASSERT_NE(server, nullptr);
    Endpoint endpoint = PostAndWait([&] { return server->GetEndpoint(); });

    ScopedAsyncSocket client(PostAndWait(
            [&, endpoint] { return factory_->CreateSocket(raw_event_loop_, endpoint); }));
    ASSERT_NE(client, nullptr);

    raw_event_loop_
            ->Post([&]() {
                client->SetOnConnectedCallback([&](AsyncSocket& socket, absl::Status err) {
                    ASSERT_EQ(&socket, client.get());

                    client->SetOnReadCallbackNoFlowControl(
                            [](std::string_view data, absl::Status err) {});

                    ASSERT_THAT(client->Send(large_message.data(), large_message.size(),
                                             [&](auto) { client->Close(); }),
                                IsOk());
                });
                ASSERT_THAT(client->Connect(), IsOk());
            })
            .IgnoreError();

    // Our build servers are under pretty heavy load running all the tests
    // and The qemu message pump is very slow, so we give it extra time.
    RunUntil(received_size_future, 30s);
    EXPECT_EQ(received_size_future.get(), large_message.size());
}

TEST_F(AsyncSocketTest, ChunkedLargeDataTransferPreservesOrderAcrossBackpressure) {
    constexpr size_t kChunkSize = 64 * 1024;
    constexpr size_t kNumChunks = 128;  // 8 MiB total to exceed OS socket send buffer
    constexpr size_t kTotalSize = kChunkSize * kNumChunks;

    std::string expected_data;
    expected_data.reserve(kTotalSize);
    for (size_t i = 0; i < kNumChunks; ++i) {
        expected_data.append(kChunkSize, static_cast<char>('A' + (i % 26)));
    }

    ScopedAsyncSocket server_socket;
    std::promise<std::string> received_promise;
    auto received_future = received_promise.get_future();
    std::string received_data;
    received_data.reserve(kTotalSize);

    auto on_connect = [&](std::shared_ptr<AsyncSocket> socket) -> bool {
        socket->SetOnReadCallbackNoFlowControl([&](std::string_view data, absl::Status err) {
            if (err.ok()) {
                received_data.append(data);
            }
        });
        socket->SetOnCloseCallback([&] { received_promise.set_value(std::move(received_data)); });
        server_socket = ScopedAsyncSocket(std::move(socket));
        return true;
    };

    ScopedAsyncServer server(PostAndWait([&] {
        auto endpoint = ToEndpoint(ToIpAddress("127.0.0.1").value(), 0);
        return factory_->CreateServer(raw_event_loop_, endpoint, on_connect);
    }));
    ASSERT_NE(server, nullptr);
    Endpoint endpoint = PostAndWait([&] { return server->GetEndpoint(); });

    ScopedAsyncSocket client(PostAndWait(
            [&, endpoint] { return factory_->CreateSocket(raw_event_loop_, endpoint); }));
    ASSERT_NE(client, nullptr);

    raw_event_loop_
            ->Post([&]() {
                client->SetOnConnectedCallback([&](AsyncSocket& socket, absl::Status) {
                    ASSERT_EQ(&socket, client.get());
                    client->SetOnReadCallbackNoFlowControl([](std::string_view, absl::Status) {});

                    for (size_t i = 0; i + 1 < kNumChunks; ++i) {
                        ASSERT_THAT(
                                client->Send(expected_data.data() + (i * kChunkSize), kChunkSize),
                                IsOk());
                    }
                    ASSERT_THAT(client->Send(expected_data.data() + ((kNumChunks - 1) * kChunkSize),
                                             kChunkSize, [&](auto) { client->Close(); }),
                                IsOk());
                });
                ASSERT_THAT(client->Connect(), IsOk());
            })
            .IgnoreError();

    RunUntil(received_future, 30s);
    EXPECT_EQ(received_future.get(), expected_data);
}

TEST_F(AsyncSocketTest, MultiThreadedSendIsSafe) {
    const std::string message_per_thread = "This is a message from one of many threads. ";
    const int num_threads = 10;
    std::promise<size_t> received_size_promise;
    auto received_size_future = received_size_promise.get_future();
    std::stringstream received_data;
    std::mutex received_mutex;
    ScopedAsyncSocket server_socket;  // To hold the server-side socket

    auto on_connect = [&](std::shared_ptr<AsyncSocket> socket) -> bool {
        socket->SetOnReadCallbackNoFlowControl([&](std::string_view data, absl::Status err) {
            std::lock_guard<std::mutex> lock(received_mutex);
            received_data << data;
        });
        socket->SetOnCloseCallback(
                [&] { received_size_promise.set_value(received_data.str().size()); });
        server_socket = ScopedAsyncSocket(std::move(socket));
        return true;
    };

    ScopedAsyncServer server(PostAndWait([&] {
        auto endpoint = ToEndpoint(ToIpAddress("127.0.0.1").value(), 0);
        return factory_->CreateServer(raw_event_loop_, endpoint, on_connect);
    }));
    ASSERT_NE(server, nullptr);
    Endpoint endpoint = PostAndWait([&] { return server->GetEndpoint(); });

    ScopedAsyncSocket client(PostAndWait(
            [&, endpoint] { return factory_->CreateSocket(raw_event_loop_, endpoint); }));
    ASSERT_NE(client, nullptr);

    std::vector<std::thread> threads;
    absl::Notification connected;
    raw_event_loop_
            ->Post([&]() {
                client->SetOnConnectedCallback([&connected](AsyncSocket& socket, absl::Status err) {
                    socket.SetOnReadCallbackNoFlowControl(
                            [](std::string_view data, absl::Status err) {});
                    connected.Notify();
                });
                ASSERT_THAT(client->Connect(), IsOk());
            })
            .IgnoreError();

    connected.WaitForNotification();

    // Note: i is read in VLOG(1) below so it is read in thread
    // and written on main.
    std::atomic<int> i = 0;
    for (; i < num_threads; ++i) {
        threads.emplace_back([&]() {
            absl::Notification bytes_away;
            raw_event_loop_
                    ->Post([&]() {
                        VLOG(1) << "Sending data from thread: " << i;
                        ASSERT_THAT(
                                client->Send(message_per_thread.data(), message_per_thread.size(),
                                             [&](auto) { bytes_away.Notify(); }),
                                IsOk());
                    })
                    .IgnoreError();
            bytes_away.WaitForNotificationWithTimeout(absl::Milliseconds(100));
        });
    }

    for (auto& t : threads) {
        t.join();
    }

    // We still need to close the client to trigger the server's OnCloseCallback
    // which fulfills the promise for this test. The Scoped wrapper will also
    // post a close, but that's harmless (close is idempotent).
    raw_event_loop_->Post([&] { client->Close(); }).IgnoreError();

    RunUntil(received_size_future);
    EXPECT_EQ(received_size_future.get(), num_threads * message_per_thread.size());
}

TEST_F(AsyncSocketTest, ConnectAndCloseWithHostname) {
    std::promise<void> connected_promise;
    auto connected_future = connected_promise.get_future();
    std::promise<void> client_closed_promise;
    auto client_closed_future = client_closed_promise.get_future();

    auto on_connect = [&](std::shared_ptr<AsyncSocket> socket) -> bool {
        socket->SetOnReadCallbackNoFlowControl([](std::string_view data, absl::Status err) {});
        connected_promise.set_value();
        LOG(INFO) << "Server received connection, closing incoming.";
        // Let's be alive a bit so we don't get crazy concurrency.
        std::this_thread::sleep_for(10ms);
        socket->Close();
        return true;
    };

    ScopedAsyncServer server(PostAndWait([&] {
        return CreateServerFromHostname(*factory_, raw_event_loop_, "localhost:0", on_connect);
    }));
    ASSERT_NE(server, nullptr);
    Endpoint endpoint = PostAndWait([&] { return server->GetEndpoint(); });
    const int port = GetPortFromEndpoint(endpoint);
    ASSERT_GT(port, 0);

    ScopedAsyncSocket client(PostAndWait([&, port] {
        return CreateSocketFromHostname(*factory_, raw_event_loop_,
                                        "localhost:" + std::to_string(port));
    }));
    ASSERT_NE(client, nullptr);

    raw_event_loop_
            ->Post([&]() {
                client->SetOnConnectedCallback([](AsyncSocket& socket, absl::Status err) {
                    socket.SetOnReadCallbackNoFlowControl(
                            [](std::string_view data, absl::Status err) {});
                    LOG(INFO) << err;
                });
                client->SetOnCloseCallback([&] {
                    LOG(INFO) << "Client is closed";
                    client_closed_promise.set_value();
                });
                ASSERT_THAT(client->Connect(), IsOk());
            })
            .IgnoreError();

    RunUntil(connected_future);
    RunUntil(client_closed_future);
}

TEST_F(AsyncSocketTest, ConnectAndCloseWithABadHostname) {
    std::promise<void> connected_promise;
    auto connected_future = connected_promise.get_future();
    std::promise<void> client_closed_promise;
    auto client_closed_future = client_closed_promise.get_future();

    auto on_connect = [&](std::shared_ptr<AsyncSocket> socket) -> bool {
        connected_promise.set_value();
        LOG(INFO) << "Server received connection, closing incoming.";
        // Let's be alive a bit so we don't get crazy concurrency.
        std::this_thread::sleep_for(10ms);
        socket->Close();
        return true;
    };

    ScopedAsyncServer server(PostAndWait([&] {
        return CreateServerFromHostname(*factory_, raw_event_loop_, "wanou_localhost:0",
                                        on_connect);
    }));
    ASSERT_EQ(server, nullptr);
}

TEST_F(AsyncSocketTest, EchoTestWithHostname) {
    const std::string original_message = "Ping";
    std::promise<std::string> echo_promise;
    auto echo_future = echo_promise.get_future();
    std::vector<ScopedAsyncSocket> server_sockets;
    std::mutex server_sockets_mutex;

    auto on_connect = [&](std::shared_ptr<AsyncSocket> socket) -> bool {
        socket->SetOnReadCallbackNoFlowControl(
                [sock = socket.get()](std::string_view data, absl::Status err) {
                    ASSERT_THAT(sock->Send(data.data(), data.size()), IsOk());
                });
        // Keep the socket alive by moving it into the scoped vector
        std::lock_guard<std::mutex> lock(server_sockets_mutex);
        server_sockets.emplace_back(std::move(socket));
        return true;
    };

    ScopedAsyncServer server(PostAndWait([&] {
        return CreateServerFromHostname(*factory_, raw_event_loop_, "localhost:0", on_connect);
    }));
    ASSERT_NE(server, nullptr);
    Endpoint endpoint = PostAndWait([&] { return server->GetEndpoint(); });
    const int port = GetPortFromEndpoint(endpoint);
    ASSERT_GT(port, 0);

    ScopedAsyncSocket client(PostAndWait([&, port] {
        return CreateSocketFromHostname(*factory_, raw_event_loop_,
                                        "localhost:" + std::to_string(port));
    }));
    ASSERT_NE(client, nullptr);

    raw_event_loop_
            ->Post([&]() {
                client->SetOnConnectedCallback([&](AsyncSocket& socket, absl::Status err) {
                    ASSERT_EQ(&socket, client.get());

                    client->SetOnReadCallbackNoFlowControl(
                            [&echo_promise](std::string_view data, absl::Status err) {
                                echo_promise.set_value(std::string(data));
                            });

                    ASSERT_THAT(client->Send(original_message.data(), original_message.size()),
                                IsOk());
                });
                ASSERT_THAT(client->Connect(), IsOk());
            })
            .IgnoreError();

    RunUntil(echo_future);
    EXPECT_EQ(echo_future.get(), original_message);
}

TEST_F(AsyncSocketTest, SendOnClosedSocketFailsImmediately) {
    std::vector<ScopedAsyncSocket> server_sockets;
    std::mutex server_sockets_mutex;

    auto on_connect = [&](std::shared_ptr<AsyncSocket> socket) -> bool {
        socket->SetOnReadCallbackNoFlowControl([](std::string_view, absl::Status) {});
        std::lock_guard<std::mutex> lock(server_sockets_mutex);
        server_sockets.emplace_back(std::move(socket));
        return true;
    };

    ScopedAsyncServer server(PostAndWait([&] {
        auto endpoint = ToEndpoint(ToIpAddress("127.0.0.1").value(), 0);
        return factory_->CreateServer(raw_event_loop_, endpoint, on_connect);
    }));
    ASSERT_NE(server, nullptr);
    Endpoint endpoint = PostAndWait([&] { return server->GetEndpoint(); });

    ScopedAsyncSocket client(PostAndWait(
            [&, endpoint] { return factory_->CreateSocket(raw_event_loop_, endpoint); }));
    ASSERT_NE(client, nullptr);

    std::promise<void> done_promise;
    auto done_future = done_promise.get_future();
    absl::Status immediate_send_status = absl::OkStatus();
    absl::Status callback_send_status = absl::OkStatus();
    bool send_callback_invoked = false;

    auto on_client_connected = [&](AsyncSocket& socket, absl::Status err) {
        ASSERT_THAT(err, IsOk());
        socket.SetOnReadCallbackNoFlowControl([](std::string_view, absl::Status) {});
        socket.Close();

        immediate_send_status = socket.Send("Ping", 4, [&](absl::Status status) {
            send_callback_invoked = true;
            callback_send_status = status;
        });
        done_promise.set_value();
    };

    raw_event_loop_
            ->Post([&]() {
                client->SetOnConnectedCallback(on_client_connected);
                ASSERT_THAT(client->Connect(), IsOk());
            })
            .IgnoreError();

    RunUntil(done_future);
    EXPECT_THAT(immediate_send_status, absl_testing::StatusIs(absl::StatusCode::kFailedPrecondition,
                                                              ::testing::HasSubstr("ENOTCONN")));
    EXPECT_TRUE(send_callback_invoked);
    EXPECT_THAT(callback_send_status, absl_testing::StatusIs(absl::StatusCode::kFailedPrecondition,
                                                             ::testing::HasSubstr("ENOTCONN")));
}
}  // namespace goldfish::async
