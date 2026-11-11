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
#include "goldfish/netsim/netsim_modem_client.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "absl/status/status.h"

#include "netsim/cell_mock.grpc.pb.h"
#include "netsim/common.pb.h"
#include "netsim/frontend_mock.grpc.pb.h"

namespace goldfish::netsim {
namespace {

using ::testing::_;
using ::testing::NiceMock;

using CellInfo = ::goldfish::modem_simulator::IModemSimulatorClient::CellInfo;
using CellStandard = ::goldfish::modem_simulator::IModemSimulatorClient::CellStandard;
using CellStatus = ::goldfish::modem_simulator::IModemSimulatorClient::CellStatus;
using MeterStatus = ::goldfish::modem_simulator::IModemSimulatorClient::MeterStatus;
using SignalStrength = ::goldfish::modem_simulator::IModemSimulatorClient::SignalStrength;
using SimStatus = ::goldfish::modem_simulator::IModemSimulatorClient::SimStatus;

class FakeNetsimTransport final : public NetsimModemClient::Transport {
  public:
    using CellStubFactory = std::function<
            absl::StatusOr<std::unique_ptr<::netsim::cell::CellService::StubInterface>>()>;
    using FrontendStubFactory = std::function<
            absl::StatusOr<std::unique_ptr<::netsim::frontend::FrontendService::StubInterface>>()>;

    FakeNetsimTransport(CellStubFactory cell_factory, FrontendStubFactory frontend_factory)
            : cell_factory_(std::move(cell_factory))
            , frontend_factory_(std::move(frontend_factory)) {}

    absl::StatusOr<std::unique_ptr<::netsim::cell::CellService::StubInterface>> CellStub()
            override {
        return cell_factory_();
    }

    absl::StatusOr<std::unique_ptr<::netsim::frontend::FrontendService::StubInterface>>
    FrontendStub() override {
        return frontend_factory_();
    }

    absl::StatusOr<std::unique_ptr<::grpc::ClientContext>> NewContext(
            absl::Duration /*timeout*/) override {
        return std::make_unique<::grpc::ClientContext>();
    }

  private:
    CellStubFactory cell_factory_;
    FrontendStubFactory frontend_factory_;
};

struct FakeNetsimState {
    bool frontend_enabled = true;
    bool fail_next_execute = false;
    std::string avd_name = "Pixel_9_API_37";
    std::optional<uint32_t> registered_chip_id = 7;

    ::netsim::cell::Cell cell = [] {
        ::netsim::cell::Cell c;
        c.set_id(7);
        c.set_state("idle");
        c.set_rssi(20);
        c.set_ber(99);
        c.set_voice_registration(::netsim::cell::RegistrationStatus::REGISTERED_HOME);
        c.set_data_registration(::netsim::cell::RegistrationStatus::REGISTERED_HOME);
        return c;
    }();

    std::vector<::netsim::cell::ExecuteCellRequest> executed_requests;
};

std::unique_ptr<NetsimModemClient> MakeClientWithFakeState(
        const std::shared_ptr<FakeNetsimState>& state, std::string avd_name = "Pixel_9_API_37") {
    auto cell_factory = [state]()
            -> absl::StatusOr<std::unique_ptr<::netsim::cell::CellService::StubInterface>> {
        auto stub = std::make_unique<NiceMock<::netsim::cell::MockCellServiceStub>>();
        ON_CALL(*stub, Get(_, _, _))
                .WillByDefault([state](::grpc::ClientContext*,
                                       const ::netsim::cell::GetCellRequest& req,
                                       ::netsim::cell::Cell* resp) {
                    if (!state->registered_chip_id.has_value() ||
                        req.id() != *state->registered_chip_id) {
                        return ::grpc::Status(::grpc::StatusCode::NOT_FOUND, "Cell not found");
                    }
                    *resp = state->cell;
                    resp->set_id(*state->registered_chip_id);
                    return ::grpc::Status::OK;
                });
        ON_CALL(*stub, List(_, _, _))
                .WillByDefault([state](::grpc::ClientContext*,
                                       const ::netsim::cell::ListCellsRequest&,
                                       ::netsim::cell::ListCellsResponse* resp) {
                    if (state->registered_chip_id.has_value()) {
                        auto* added = resp->add_cells();
                        *added = state->cell;
                        added->set_id(*state->registered_chip_id);
                    }
                    return ::grpc::Status::OK;
                });
        ON_CALL(*stub, Execute(_, _, _))
                .WillByDefault([state](::grpc::ClientContext*,
                                       const ::netsim::cell::ExecuteCellRequest& req,
                                       ::google::protobuf::Empty*) {
                    if (!state->registered_chip_id.has_value() ||
                        req.id() != *state->registered_chip_id) {
                        return ::grpc::Status(::grpc::StatusCode::INTERNAL,
                                              "Failed to execute action: Chip not found");
                    }
                    if (state->fail_next_execute) {
                        state->fail_next_execute = false;
                        return ::grpc::Status(::grpc::StatusCode::UNAVAILABLE,
                                              "Transient netsimd failure");
                    }
                    state->executed_requests.push_back(req);
                    if (req.has_set_signal_strength()) {
                        state->cell.set_rssi(req.set_signal_strength().rssi());
                    } else if (req.has_set_voice_registration()) {
                        state->cell.set_voice_registration(req.set_voice_registration().status());
                    } else if (req.has_set_data_registration()) {
                        state->cell.set_data_registration(req.set_data_registration().status());
                    }
                    return ::grpc::Status::OK;
                });
        return stub;
    };

    auto frontend_factory = [state]()
            -> absl::StatusOr<std::unique_ptr<::netsim::frontend::FrontendService::StubInterface>> {
        auto stub = std::make_unique<NiceMock<::netsim::frontend::MockFrontendServiceStub>>();
        ON_CALL(*stub, ListDevice(_, _, _))
                .WillByDefault([state](::grpc::ClientContext*, const ::google::protobuf::Empty&,
                                       ::netsim::frontend::ListDeviceResponse* resp) {
                    if (!state->frontend_enabled) {
                        return ::grpc::Status(::grpc::StatusCode::UNIMPLEMENTED,
                                              "Frontend disabled");
                    }
                    if (state->registered_chip_id.has_value()) {
                        auto* dev = resp->add_devices();
                        dev->set_id(1);
                        dev->set_name(state->avd_name);
                        auto* bt_chip = dev->add_chips();
                        bt_chip->set_id(2);
                        bt_chip->set_kind(::netsim::common::ChipKind::BLUETOOTH);
                        auto* cell_chip = dev->add_chips();
                        cell_chip->set_id(*state->registered_chip_id);
                        cell_chip->set_kind(::netsim::common::ChipKind::CELLULAR);
                    }
                    return ::grpc::Status::OK;
                });
        return stub;
    };

    return std::make_unique<NetsimModemClient>(
            std::move(avd_name), std::make_unique<FakeNetsimTransport>(
                                         std::move(cell_factory), std::move(frontend_factory)));
}

TEST(NetsimModemClientTest, GetAndSetCellInfoRoundTripsAllSignalLevelsAndStatuses) {
    auto state = std::make_shared<FakeNetsimState>();
    auto client = MakeClientWithFakeState(state);

    auto initial = client->GetCellInfo();
    ASSERT_TRUE(initial.ok()) << initial.status();
    EXPECT_EQ(initial->voiceStatus, CellStatus::HOME);
    EXPECT_EQ(initial->dataStatus, CellStatus::HOME);
    EXPECT_EQ(initial->signalStrength, SignalStrength::GREAT);
    EXPECT_EQ(initial->standard, CellStandard::LTE);
    EXPECT_EQ(initial->meterStatus, MeterStatus::METERED);
    EXPECT_EQ(initial->simStatus, SimStatus::PRESENT);

    for (const SignalStrength level :
         {SignalStrength::NONE_OR_UNKNOWN, SignalStrength::POOR, SignalStrength::MODERATE,
          SignalStrength::GOOD, SignalStrength::GREAT}) {
        CellInfo req;
        req.standard = CellStandard::NR_5G;
        req.voiceStatus = CellStatus::ROAMING;
        req.dataStatus = CellStatus::SEARCHING;
        req.signalStrength = level;
        req.meterStatus = MeterStatus::TEMPORARILY_NOT_METERED;
        req.simStatus = SimStatus::PRESENT;
        req.identity.operatorLong = "测试_🚀_é";

        auto res = client->SetCellInfo(req);
        ASSERT_TRUE(res.ok()) << res.status();
        EXPECT_EQ(res->signalStrength, level);
        EXPECT_EQ(res->standard, CellStandard::NR_5G);
        EXPECT_EQ(res->voiceStatus, CellStatus::ROAMING);
        EXPECT_EQ(res->dataStatus, CellStatus::SEARCHING);
        EXPECT_EQ(res->meterStatus, MeterStatus::TEMPORARILY_NOT_METERED);
        EXPECT_EQ(res->identity.operatorLong, "测试_🚀_é");
    }

    // Verify we never triggered the SetOperator trap in netsimd.
    for (const auto& exec_req : state->executed_requests) {
        EXPECT_FALSE(exec_req.has_set_operator());
    }
}

TEST(NetsimModemClientTest, EarlyBootCachesCellInfoAndSyncsWhenChipRegisters) {
    auto state = std::make_shared<FakeNetsimState>();
    state->registered_chip_id = std::nullopt;  // Guest radio HAL has not opened vport yet.
    auto client = MakeClientWithFakeState(state);

    CellInfo early_update;
    early_update.voiceStatus = CellStatus::ROAMING;
    early_update.rssi = 15;
    auto updated = client->SetCellInfo(early_update);
    ASSERT_TRUE(updated.ok()) << updated.status();
    EXPECT_EQ(updated->voiceStatus, CellStatus::ROAMING);
    EXPECT_EQ(updated->signalStrength, SignalStrength::GOOD);
    EXPECT_EQ(updated->rssi, 15);

    // Now guest radio HAL attaches and registers chip ID 12, but initial sync fails transiently.
    state->registered_chip_id = 12;
    state->fail_next_execute = true;
    EXPECT_EQ(client->GetCellInfo().status().code(), absl::StatusCode::kUnavailable);

    // Next call must retry pending_cell_info_sync_ instead of stranding it behind cached_chip_id_.
    auto after_attach = client->GetCellInfo();
    ASSERT_TRUE(after_attach.ok()) << after_attach.status();
    EXPECT_EQ(after_attach->voiceStatus, CellStatus::ROAMING);
    EXPECT_EQ(after_attach->signalStrength, SignalStrength::GOOD);
    EXPECT_EQ(state->cell.rssi(), 15U);
    EXPECT_FALSE(state->executed_requests.empty());

    // Transient SetCellInfo failure while chip is already cached must also schedule resync.
    state->fail_next_execute = true;
    CellInfo cached_update;
    cached_update.standard = CellStandard::NR_5G;
    cached_update.voiceStatus = CellStatus::HOME;
    cached_update.simStatus = SimStatus::NOT_PRESENT;
    EXPECT_EQ(client->SetCellInfo(cached_update).status().code(), absl::StatusCode::kUnavailable);

    auto resynced = client->GetCellInfo();
    ASSERT_TRUE(resynced.ok()) << resynced.status();
    EXPECT_EQ(resynced->standard, CellStandard::NR_5G);
    EXPECT_EQ(resynced->voiceStatus, CellStatus::HOME);
    EXPECT_EQ(resynced->simStatus, SimStatus::NOT_PRESENT);
}

TEST(NetsimModemClientTest, ReResolvesChipIdOnSnapshotRestoreOrGuestReconnect) {
    auto state = std::make_shared<FakeNetsimState>();
    state->registered_chip_id = 7;
    auto client = MakeClientWithFakeState(state);

    CellInfo initial_update;
    initial_update.voiceStatus = CellStatus::ROAMING;
    ASSERT_TRUE(client->SetCellInfo(initial_update).ok());

    // Simulate snapshot restore / guest radio reconnect assigning chip ID 42 with reset defaults.
    state->registered_chip_id = 42;
    state->cell.set_voice_registration(::netsim::cell::RegistrationStatus::REGISTERED_HOME);
    CellInfo update;
    update.signalStrength = SignalStrength::MODERATE;
    auto res = client->SetCellInfo(update);
    ASSERT_TRUE(res.ok()) << res.status();
    EXPECT_EQ(res->voiceStatus, CellStatus::ROAMING);
    EXPECT_EQ(res->signalStrength, SignalStrength::MODERATE);
    EXPECT_EQ(state->cell.voice_registration(), ::netsim::cell::RegistrationStatus::ROAMING);
    EXPECT_EQ(state->cell.rssi(), 10U);
    ASSERT_FALSE(state->executed_requests.empty());
    EXPECT_EQ(state->executed_requests.back().id(), 42U);
}

TEST(NetsimModemClientTest, FallsBackToCellServiceListWhenFrontendDisabled) {
    auto state = std::make_shared<FakeNetsimState>();
    state->frontend_enabled = false;
    state->registered_chip_id = 9;
    auto client = MakeClientWithFakeState(state);

    auto info = client->GetCellInfo();
    ASSERT_TRUE(info.ok()) << info.status();
    EXPECT_EQ(info->voiceStatus, CellStatus::HOME);
}

}  // namespace
}  // namespace goldfish::netsim
