// Copyright (C) 2026 The Android Open Source Project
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

#include "goldfish/modem_simulator/modem_simulator_client.h"

#ifndef _WIN32
#include <netinet/in.h>
#endif

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <chrono>
#include <csignal>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "absl/synchronization/mutex.h"
#include "absl/time/time.h"

#include "common/libs/fs/shared_buf.h"
#include "common/libs/fs/shared_fd.h"
#include "common/libs/fs/shared_select.h"

namespace goldfish::modem_simulator {
namespace {

using ::testing::HasSubstr;
using Call = IModemSimulatorClient::Call;
using CallDirection = IModemSimulatorClient::CallDirection;
using CallState = IModemSimulatorClient::CallState;
using CellInfo = IModemSimulatorClient::CellInfo;
using CellStandard = IModemSimulatorClient::CellStandard;
using CellStatus = IModemSimulatorClient::CellStatus;
using MeterStatus = IModemSimulatorClient::MeterStatus;
using SignalStrength = IModemSimulatorClient::SignalStrength;
using SimStatus = IModemSimulatorClient::SimStatus;

int GetServerPort(const cuttlefish::SharedFD& server) {
    struct sockaddr_storage addr = {};
    socklen_t addr_len = 0;
    if (!server->Endpoint(&addr, &addr_len)) {
        return -1;
    }
    if (addr.ss_family == AF_INET) {
        return ntohs(reinterpret_cast<const struct sockaddr_in*>(&addr)->sin_port);
    }
    if (addr.ss_family == AF_INET6) {
        return ntohs(reinterpret_cast<const struct sockaddr_in6*>(&addr)->sin6_port);
    }
    return -1;
}

class FakeModemServer {
  public:
    FakeModemServer() {
#ifdef SIGPIPE
        std::signal(SIGPIPE, SIG_IGN);
#endif
        server_ = cuttlefish::SharedFD::SocketLocalServer();
        EXPECT_TRUE(static_cast<bool>(server_));
        port_ = GetServerPort(server_);
        EXPECT_GT(port_, 0);
        EXPECT_TRUE(cuttlefish::SharedFD::Pipe(&cancel_reader_, &cancel_writer_));

        accept_thread_ = std::thread([this]() { RunSelectLoop(); });
    }

    ~FakeModemServer() ABSL_LOCKS_EXCLUDED(mu_) {
        {
            const absl::MutexLock lock(mu_);
            shutting_down_ = true;
        }
        cancel_writer_->Write("q", 1);
        if (accept_thread_.joinable()) {
            accept_thread_.join();
        }
    }

    int port() const { return port_; }

    std::string WaitForClosedConnectionPayload(
            size_t index, absl::Duration timeout = absl::Seconds(5)) const ABSL_LOCKS_EXCLUDED(mu_) {
        struct WaitArgs {
            const FakeModemServer* self;
            size_t index;
        } args{this, index};
        const auto closed_ready = +[](WaitArgs* a) ABSL_EXCLUSIVE_LOCKS_REQUIRED(a->self->mu_) {
            return a->self->connections_.size() > a->index &&
                   a->self->connections_[a->index].eof;
        };
        const bool ok = mu_.LockWhenWithTimeout(absl::Condition(closed_ready, &args), timeout);
        std::string payload;
        if (ok) {
            payload = connections_[index].payload;
        }
        mu_.Unlock();
        EXPECT_TRUE(ok) << "Timed out waiting for connection " << index << " to close";
        return payload;
    }

    void SendToLatestConnection(std::string_view data,
                                absl::Duration timeout = absl::Seconds(5)) ABSL_LOCKS_EXCLUDED(mu_) {
        const auto has_ready_conn = +[](FakeModemServer* self)
                                            ABSL_EXCLUSIVE_LOCKS_REQUIRED(self->mu_) {
            return !self->connections_.empty() &&
                   self->connections_.back().payload.find('\r') != std::string::npos;
        };
        const bool ok = mu_.LockWhenWithTimeout(absl::Condition(has_ready_conn, this), timeout);
        cuttlefish::SharedFD conn;
        if (ok) {
            conn = connections_.back().fd;
        }
        mu_.Unlock();
        ASSERT_TRUE(ok) << "Timed out waiting for active call connection handshake";
        cuttlefish::WriteAll(conn, data);
    }

    void CloseLatestConnection() ABSL_LOCKS_EXCLUDED(mu_) {
        {
            const absl::MutexLock lock(mu_);
            ASSERT_FALSE(connections_.empty());
            connections_.back().pending_close = true;
        }
        cancel_writer_->Write("w", 1);
    }

  private:
    struct ConnectionState {
        cuttlefish::SharedFD fd;
        std::string payload;
        bool eof = false;
        bool pending_close = false;
    };

    void RunSelectLoop() ABSL_LOCKS_EXCLUDED(mu_) {
        while (true) {
            cuttlefish::SharedFDSet read_set;
            read_set.Set(server_);
            read_set.Set(cancel_reader_);

            std::vector<std::pair<size_t, cuttlefish::SharedFD>> active_fds;
            {
                const absl::MutexLock lock(mu_);
                if (shutting_down_) {
                    break;
                }
                for (size_t i = 0; i < connections_.size(); ++i) {
                    auto& conn = connections_[i];
                    if (conn.pending_close && !conn.eof) {
                        conn.fd->Close();
                        conn.eof = true;
                    }
                    if (!conn.eof) {
                        read_set.Set(conn.fd);
                        active_fds.emplace_back(i, conn.fd);
                    }
                }
            }

            const int nfds = cuttlefish::Select(&read_set, nullptr, nullptr, nullptr);
            if (nfds < 0) {
                break;
            }
            if (nfds == 0) {
                continue;
            }
            if (read_set.IsSet(cancel_reader_)) {
                char cmd = '\0';
                (void)cancel_reader_->Read(&cmd, 1);
                if (cmd == 'q') {
                    break;
                }
            }
            if (read_set.IsSet(server_)) {
                cuttlefish::SharedFD conn = cuttlefish::SharedFD::Accept(*server_);
                if (conn) {
                    const absl::MutexLock lock(mu_);
                    connections_.push_back(ConnectionState{.fd = std::move(conn)});
                }
            }
            for (const auto& [idx, fd] : active_fds) {
                if (!read_set.IsSet(fd)) {
                    continue;
                }
                char buf[256];
                const ssize_t n = fd->Read(buf, sizeof(buf));
                const absl::MutexLock lock(mu_);
                if (n > 0) {
                    connections_[idx].payload.append(buf, static_cast<size_t>(n));
                } else {
                    connections_[idx].eof = true;
                }
            }
        }
    }

    cuttlefish::SharedFD server_;
    cuttlefish::SharedFD cancel_reader_;
    cuttlefish::SharedFD cancel_writer_;
    mutable absl::Mutex mu_;
    std::vector<ConnectionState> connections_ ABSL_GUARDED_BY(mu_);
    bool shutting_down_ ABSL_GUARDED_BY(mu_) = false;
    std::thread accept_thread_;
    int port_ = -1;
};

TEST(ModemSimulatorClientTest, GetCellInfoReturnsDefaultAndRoundTripsSetCellInfo) {
    FakeModemServer server;
    ModemSimulatorClient client(server.port());

    auto initial = client.GetCellInfo();
    ASSERT_TRUE(initial.ok()) << initial.status();
    EXPECT_EQ(initial->standard, CellStandard::LTE);
    EXPECT_EQ(initial->voiceStatus, CellStatus::HOME);
    EXPECT_EQ(initial->dataStatus, CellStatus::HOME);
    EXPECT_EQ(initial->signalStrength, SignalStrength::GOOD);
    EXPECT_EQ(initial->meterStatus, MeterStatus::METERED);
    EXPECT_EQ(initial->simStatus, SimStatus::PRESENT);
    EXPECT_EQ(initial->identity.operatorLong, "Android Virtual Operator");
    EXPECT_EQ(initial->identity.operatorShort, "Android");

    CellInfo update;
    update.standard = CellStandard::NR_5G;
    update.voiceStatus = CellStatus::UNREGISTERED;
    update.dataStatus = CellStatus::ROAMING;
    update.meterStatus = MeterStatus::TEMPORARILY_NOT_METERED;
    update.identity.operatorLong = "测试_🚀_é";

    auto updated = client.SetCellInfo(update);
    ASSERT_TRUE(updated.ok()) << updated.status();
    EXPECT_EQ(updated->standard, CellStandard::NR_5G);
    EXPECT_EQ(updated->voiceStatus, CellStatus::UNREGISTERED);
    EXPECT_EQ(updated->dataStatus, CellStatus::ROAMING);
    // Partial update without signalStrength must preserve previous signal level.
    EXPECT_EQ(updated->signalStrength, SignalStrength::GOOD);
    EXPECT_EQ(updated->meterStatus, MeterStatus::TEMPORARILY_NOT_METERED);
    EXPECT_EQ(updated->identity.operatorLong, "测试_🚀_é");

    auto fetched = client.GetCellInfo();
    ASSERT_TRUE(fetched.ok()) << fetched.status();
    EXPECT_EQ(*fetched, *updated);

    const std::string payload = server.WaitForClosedConnectionPayload(0);
    EXPECT_THAT(payload, HasSubstr("REM0"));
    // UNREGISTERED maps to 3GPP RegistrationState 0 (not enum value 5 = ROAMING).
    EXPECT_THAT(payload, HasSubstr("AT+REMOTEREG: 0\r"));
    // No AT+REMOTESIGNAL sent when signalStrength / rssi are omitted.
    EXPECT_THAT(payload, ::testing::Not(HasSubstr("AT+REMOTESIGNAL:")));

    // Verify ROAMING transmits AT+REMOTEREG: 5 and rssi=15 transmits AT+REMOTESIGNAL: 48 (1500/31).
    CellInfo roaming_rssi_update;
    roaming_rssi_update.voiceStatus = CellStatus::ROAMING;
    roaming_rssi_update.rssi = 15;
    auto roaming_updated = client.SetCellInfo(roaming_rssi_update);
    ASSERT_TRUE(roaming_updated.ok()) << roaming_updated.status();
    EXPECT_EQ(roaming_updated->voiceStatus, CellStatus::ROAMING);
    EXPECT_EQ(roaming_updated->signalStrength, SignalStrength::GOOD);
    EXPECT_EQ(roaming_updated->rssi, 15);

    const std::string second_payload = server.WaitForClosedConnectionPayload(1);
    EXPECT_THAT(second_payload, HasSubstr("AT+REMOTEREG: 5\r"));
    EXPECT_THAT(second_payload, HasSubstr("AT+REMOTESIGNAL: 48\r"));
}

TEST(ModemSimulatorClientTest, GuestCallStateUpdatesAndHangupPrunesActiveCalls) {
    FakeModemServer server;
    ModemSimulatorClient client(server.port());
    const Call call = {
        .number = "+15551234567",
        .direction = CallDirection::INBOUND,
    };

    auto created = client.CreateCall(call);
    ASSERT_TRUE(created.ok()) << created.status();
    EXPECT_EQ(created->state, CallState::ACTIVE);

    // Guest places call on hold (AT+REMOTECALL=1,...).
    server.SendToLatestConnection("AT+REMOTECALL=1,0,0,\"5554\",0\r\n");
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (std::chrono::steady_clock::now() < deadline) {
        auto calls = client.ListCalls();
        ASSERT_TRUE(calls.ok());
        if (!calls->empty() && (*calls)[0].state == CallState::HELD) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    auto held_calls = client.ListCalls();
    ASSERT_TRUE(held_calls.ok());
    ASSERT_EQ(held_calls->size(), 1U);
    EXPECT_EQ((*held_calls)[0].state, CallState::HELD);

    // Guest hangs up (AT+REMOTECALL=6,... + remote socket close).
    server.SendToLatestConnection("AT+REMOTECALL=6,0,0,\"5554\",0\r\n");
    server.CloseLatestConnection();

    deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (std::chrono::steady_clock::now() < deadline) {
        auto calls = client.ListCalls();
        ASSERT_TRUE(calls.ok());
        if (calls->empty()) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    auto after_hangup = client.ListCalls();
    ASSERT_TRUE(after_hangup.ok());
    EXPECT_TRUE(after_hangup->empty());

    // Re-calling the same number after guest hangup must succeed, and host DeleteCall succeeds.
    auto recreated = client.CreateCall(call);
    ASSERT_TRUE(recreated.ok()) << recreated.status();
    EXPECT_TRUE(client.DeleteCall(call).ok());
}

TEST(ModemSimulatorClientTest, UpdateCallUnspecifiedStateReturnsInvalidArgument) {
    ModemSimulatorClient client(/*serverPort=*/1);
    const Call call = {
        .number = "+15551234567",
        .direction = CallDirection::INBOUND,
        .state = CallState::UNSPECIFIED,
    };

    auto updated = client.UpdateCall(call);
    ASSERT_FALSE(updated.ok());
    EXPECT_EQ(updated.status().code(), absl::StatusCode::kInvalidArgument);
    EXPECT_THAT(std::string(updated.status().message()),
                HasSubstr("Failed to update call: call state is CallState::UNSPECIFIED (0)"));
    EXPECT_THAT(std::string(updated.status().message()), HasSubstr("Specify an active call state"));
}

TEST(ModemSimulatorClientTest, ConnectToClosedPortReturnsUnavailableWithPortAndGuidance) {
    cuttlefish::SharedFD closed_server = cuttlefish::SharedFD::SocketLocalServer();
    ASSERT_TRUE(static_cast<bool>(closed_server));
    const int closed_port = GetServerPort(closed_server);
    ASSERT_GT(closed_port, 0);
    closed_server->Close();

    ModemSimulatorClient client(closed_port);
    const absl::Status status = client.UpdateClock();
    ASSERT_FALSE(status.ok());
    EXPECT_EQ(status.code(), absl::StatusCode::kUnavailable);
    EXPECT_THAT(std::string(status.message()),
                HasSubstr("Failed to connect to modem simulator on port " +
                          std::to_string(closed_port)));
    EXPECT_THAT(std::string(status.message()),
                HasSubstr("Verify that the modem simulator service is running"));
}

TEST(ModemSimulatorClientTest, CreateDuplicateCallReturnsAlreadyExists) {
    FakeModemServer server;
    ModemSimulatorClient client(server.port());
    const Call call = {
        .number = "+15551234567",
        .direction = CallDirection::INBOUND,
    };

    auto created = client.CreateCall(call);
    ASSERT_TRUE(created.ok()) << created.status();
    EXPECT_EQ(created->state, CallState::ACTIVE);

    auto duplicate = client.CreateCall(call);
    ASSERT_FALSE(duplicate.ok());
    EXPECT_EQ(duplicate.status().code(), absl::StatusCode::kAlreadyExists);
    EXPECT_THAT(std::string(duplicate.status().message()),
                HasSubstr("Failed to create incoming call for '+15551234567'"));
    EXPECT_THAT(std::string(duplicate.status().message()), HasSubstr("already in progress"));
    EXPECT_THAT(std::string(duplicate.status().message()), HasSubstr("Use updateCall"));
}

TEST(ModemSimulatorClientTest, UpdateUnknownCallReturnsNotFound) {
    FakeModemServer server;
    ModemSimulatorClient client(server.port());
    const Call call = {
        .number = "+15559990000",
        .direction = CallDirection::INBOUND,
        .state = CallState::HELD,
    };

    auto updated = client.UpdateCall(call);
    ASSERT_FALSE(updated.ok());
    EXPECT_EQ(updated.status().code(), absl::StatusCode::kNotFound);
    EXPECT_THAT(std::string(updated.status().message()),
                HasSubstr("Failed to update call for '+15559990000'"));
    EXPECT_THAT(std::string(updated.status().message()), HasSubstr("no active call found"));
    EXPECT_THAT(std::string(updated.status().message()), HasSubstr("Use createCall"));
}

TEST(ModemSimulatorClientTest, DeleteUnknownCallReturnsNotFound) {
    FakeModemServer server;
    ModemSimulatorClient client(server.port());
    const Call call = {
        .number = "+15559990000",
        .direction = CallDirection::INBOUND,
    };

    const absl::Status status = client.DeleteCall(call);
    ASSERT_FALSE(status.ok());
    EXPECT_EQ(status.code(), absl::StatusCode::kNotFound);
    EXPECT_THAT(std::string(status.message()),
                HasSubstr("Failed to delete call for '+15559990000'"));
    EXPECT_THAT(std::string(status.message()), HasSubstr("no active call found"));
    EXPECT_THAT(std::string(status.message()), HasSubstr("Use listCalls"));
}

TEST(ModemSimulatorClientTest, OnSnapshotLoadedReenablesRegistrationUrcsAndRadioPower) {
    FakeModemServer server;
    ModemSimulatorClient client(server.port());

    const absl::Status status = client.OnSnapshotLoaded();
    ASSERT_TRUE(status.ok()) << status;

    const std::string payload = server.WaitForClosedConnectionPayload(0);
    EXPECT_THAT(payload, HasSubstr("REM0"));
    EXPECT_THAT(payload, HasSubstr("AT+CREG=2\r"));
    EXPECT_THAT(payload, HasSubstr("AT+CGREG=2\r"));
    EXPECT_THAT(payload, HasSubstr("AT+CEREG=2\r"));
    EXPECT_THAT(payload, HasSubstr("AT+REMOTECFUN=1\r"));
}

}  // namespace
}  // namespace goldfish::modem_simulator
