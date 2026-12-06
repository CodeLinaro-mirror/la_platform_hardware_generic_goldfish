// Copyright 2026 The Android Open Source Project
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
// http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "host_to_guest_connection.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <memory>
#include <string>
#include <string_view>
#include <thread>

#include "absl/status/status.h"
#include "absl/time/time.h"

#include "goldfish/async/testing/fake_async_socket.h"
#include "goldfish/async/testing/test_event_loop.h"
#include "goldfish/devices/test/hal_plug_testing_friend.h"

namespace goldfish::vsock {
namespace {

using ::testing::NiceMock;

constexpr absl::Duration kTimeout = absl::Seconds(5);

// Stands in for the vsock stream (MarshallingHalSocket) of the connection.
class RecordingHalSocket : public devices::HalSocket {
  public:
    void Send(std::string_view data) override { sent.append(data); }
    void Close() override { ++closes; }

    std::string sent;
    int closes = 0;
};

class HostToGuestConnectionTest : public ::testing::Test {
  protected:
    void SetUp() override {
        host_socket_ = std::make_shared<NiceMock<async::testing::FakeAsyncSocket>>();
        host_socket_->setEventLoop(loop_.get());
        ON_CALL(*host_socket_, Close()).WillByDefault([this] {
            ++host_closes_;
            // Like a real socket, closing it reports the close.
            host_socket_->SimulateClose();
        });
        guest_socket_ = std::make_shared<RecordingHalSocket>();
        // The connection must be created on the host socket's loop.
        ASSERT_TRUE(loop_->Post([this] {
                             connection_ = HostToGuestConnection::create(host_socket_, kTimeout);
                             devices::HalPlugTesting::EstablishConnection(connection_.get(),
                                                                          guest_socket_);
                             connection_->OnConnectionEstablished();
                         }).ok());
        loop_->RunAll();
        ASSERT_NE(connection_, nullptr);
    }

    void TearDown() override {
        // The connection keeps itself alive until the host socket closes.
        if (!connection_->IsHostClosed()) {
            host_socket_->Close();
        }
        loop_->RunAll();
    }

    std::unique_ptr<async::testing::TestEventLoop> loop_ = async::testing::TestEventLoop::Create();
    std::shared_ptr<NiceMock<async::testing::FakeAsyncSocket>> host_socket_;
    std::shared_ptr<RecordingHalSocket> guest_socket_;
    std::shared_ptr<HostToGuestConnection> connection_;
    int host_closes_ = 0;
};

TEST_F(HostToGuestConnectionTest, ClosesBothSidesWhenGuestNeverAccepts) {
    // The host peer (adb) connects and talks before the guest answers.
    host_socket_->SimulateRead("CNXN");
    loop_->RunAll();

    loop_->AdvanceClock(kTimeout - absl::Milliseconds(1));
    loop_->RunAll();
    EXPECT_EQ(host_closes_, 0);
    EXPECT_EQ(guest_socket_->closes, 0);

    loop_->AdvanceClock(absl::Milliseconds(1));
    loop_->RunAll();
    EXPECT_EQ(host_closes_, 1);
    EXPECT_GE(guest_socket_->closes, 1);
    EXPECT_TRUE(connection_->IsHostClosed());
    // Nothing buffered was forwarded to a guest that never connected.
    EXPECT_TRUE(guest_socket_->sent.empty());
}

TEST_F(HostToGuestConnectionTest, GuestAcceptDisarmsTimeout) {
    host_socket_->SimulateRead("CNXN");
    loop_->RunAll();
    connection_->OnConnect();
    EXPECT_EQ(guest_socket_->sent, "CNXN");

    loop_->AdvanceClock(kTimeout * 2);
    loop_->RunAll();
    EXPECT_EQ(host_closes_, 0);
    EXPECT_EQ(guest_socket_->closes, 0);
    EXPECT_FALSE(connection_->IsHostClosed());
}

TEST_F(HostToGuestConnectionTest, HostCloseBeforeTimeoutClosesOnlyOnce) {
    host_socket_->Close();
    loop_->RunAll();
    EXPECT_EQ(host_closes_, 1);
    const int guest_closes = guest_socket_->closes;

    loop_->AdvanceClock(kTimeout * 2);
    loop_->RunAll();
    EXPECT_EQ(host_closes_, 1);
    EXPECT_EQ(guest_socket_->closes, guest_closes);
}

TEST_F(HostToGuestConnectionTest, TimeoutDoesNotRaceWithQemuThreadEstablishConnection) {
    auto host_sock = std::make_shared<NiceMock<async::testing::FakeAsyncSocket>>();
    host_sock->setEventLoop(loop_.get());
    int host_closes = 0;
    ON_CALL(*host_sock, Close()).WillByDefault([&] {
        ++host_closes;
        host_sock->SimulateClose();
    });
    auto guest_sock = std::make_shared<RecordingHalSocket>();

    std::shared_ptr<HostToGuestConnection> conn;
    ASSERT_TRUE(
            loop_->Post([&] { conn = HostToGuestConnection::create(host_sock, kTimeout); }).ok());
    loop_->RunAll();
    ASSERT_NE(conn, nullptr);

    // Advance the clock while a QEMU thread concurrently establishes the vsock
    // socket; the timer must not arm or touch Socket() before
    // OnConnectionEstablished() runs on the client loop.
    loop_->AdvanceClock(kTimeout);
    std::thread qemu_thread(
            [&] { devices::HalPlugTesting::EstablishConnection(conn.get(), guest_sock); });
    loop_->RunAll();
    qemu_thread.join();

    EXPECT_EQ(host_closes, 0);
    EXPECT_EQ(guest_sock->closes, 0);
    EXPECT_FALSE(conn->IsHostClosed());

    // Once OnConnectionEstablished() runs on the client loop, the timeout is
    // armed and closes both sides after kTimeout.
    ASSERT_TRUE(loop_->Post([&] { conn->OnConnectionEstablished(); }).ok());
    loop_->RunAll();
    loop_->AdvanceClock(kTimeout);
    loop_->RunAll();
    EXPECT_EQ(host_closes, 1);
    EXPECT_GE(guest_sock->closes, 1);
    EXPECT_TRUE(conn->IsHostClosed());
}

TEST_F(HostToGuestConnectionTest, HostCloseBeforeEstablishDoesNotRaceAndClosesVsock) {
    auto host_sock = std::make_shared<NiceMock<async::testing::FakeAsyncSocket>>();
    host_sock->setEventLoop(loop_.get());
    ON_CALL(*host_sock, Close()).WillByDefault([&] { host_sock->SimulateClose(); });
    auto guest_sock = std::make_shared<RecordingHalSocket>();

    std::shared_ptr<HostToGuestConnection> conn;
    ASSERT_TRUE(
            loop_->Post([&] { conn = HostToGuestConnection::create(host_sock, kTimeout); }).ok());
    loop_->RunAll();
    ASSERT_NE(conn, nullptr);

    // Close the host socket concurrently with EstablishConnection() on the QEMU
    // thread; onSocketCloseCallback() must not read HalPlug::socket_ yet.
    std::thread qemu_thread(
            [&] { devices::HalPlugTesting::EstablishConnection(conn.get(), guest_sock); });
    ASSERT_TRUE(loop_->Post([&] { host_sock->Close(); }).ok());
    loop_->RunAll();
    qemu_thread.join();

    EXPECT_TRUE(conn->IsHostClosed());
    EXPECT_EQ(guest_sock->closes, 0);

    // Posting OnConnectionEstablished() back to the client loop observes
    // IsHostClosed() and closes the vsock stream without arming the timer.
    ASSERT_TRUE(loop_->Post([&] { conn->OnConnectionEstablished(); }).ok());
    loop_->RunAll();
    EXPECT_EQ(guest_sock->closes, 1);

    loop_->AdvanceClock(kTimeout * 2);
    loop_->RunAll();
    EXPECT_EQ(guest_sock->closes, 1);
}

TEST_F(HostToGuestConnectionTest, GuestCloseDisarmsTimeout) {
    connection_->OnClose();
    loop_->RunAll();
    EXPECT_EQ(host_closes_, 1);
    const int guest_closes = guest_socket_->closes;

    loop_->AdvanceClock(kTimeout * 2);
    loop_->RunAll();
    EXPECT_EQ(host_closes_, 1);
    EXPECT_EQ(guest_socket_->closes, guest_closes);
}

}  // namespace
}  // namespace goldfish::vsock
