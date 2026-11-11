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

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/synchronization/mutex.h"
#include "absl/time/time.h"

#include "android/emulation/control/absl_status_translate.h"
#include "android/status/status_macros.h"
#include "emulator/telnet/netsim_connection_provider.h"
#include "netsim/common.pb.h"

namespace goldfish::netsim {

namespace {

using ::android::emulation::control::GrpcStatusToAbslStatus;
using ::goldfish::modem_simulator::IModemSimulatorClient;
using Call = IModemSimulatorClient::Call;
using CellInfo = IModemSimulatorClient::CellInfo;
using CellStandard = IModemSimulatorClient::CellStandard;
using CellStatus = IModemSimulatorClient::CellStatus;
using MeterStatus = IModemSimulatorClient::MeterStatus;
using SignalStrength = IModemSimulatorClient::SignalStrength;
using SimStatus = IModemSimulatorClient::SimStatus;

constexpr absl::Duration kDefaultRpcTimeout = absl::Seconds(2);

class GrpcNetsimTransport final : public NetsimModemClient::Transport {
  public:
    absl::StatusOr<std::unique_ptr<::netsim::cell::CellService::StubInterface>> CellStub()
            override {
        ASSIGN_OR_RETURN(auto client, ::goldfish::telnet::NetsimConnectionProvider::GetClient());
        ASSIGN_OR_RETURN(auto stub, client->Stub<::netsim::cell::CellService>());
        return std::unique_ptr<::netsim::cell::CellService::StubInterface>(std::move(stub));
    }

    absl::StatusOr<std::unique_ptr<::netsim::frontend::FrontendService::StubInterface>>
    FrontendStub() override {
        ASSIGN_OR_RETURN(auto client, ::goldfish::telnet::NetsimConnectionProvider::GetClient());
        ASSIGN_OR_RETURN(auto stub, client->Stub<::netsim::frontend::FrontendService>());
        return std::unique_ptr<::netsim::frontend::FrontendService::StubInterface>(std::move(stub));
    }

    absl::StatusOr<std::unique_ptr<::grpc::ClientContext>> NewContext(
            absl::Duration timeout) override {
        ASSIGN_OR_RETURN(auto client, ::goldfish::telnet::NetsimConnectionProvider::GetClient());
        ASSIGN_OR_RETURN(auto context, client->NewContext());
        context->set_deadline(std::chrono::system_clock::now() +
                              absl::ToChronoMilliseconds(timeout));
        return context;
    }
};

CellInfo DefaultCellInfo() {
    return CellInfo{
        .identity =
                {
                    .operatorLong = "Android Virtual Operator",
                    .operatorShort = "Android",
                },
        .standard = CellStandard::LTE,
        .voiceStatus = CellStatus::HOME,
        .dataStatus = CellStatus::HOME,
        .signalStrength = SignalStrength::GREAT,
        .rssi = std::nullopt,
        .meterStatus = MeterStatus::METERED,
        .simStatus = SimStatus::PRESENT,
    };
}

CellStatus FromNetsimRegistration(const ::netsim::cell::RegistrationStatus status,
                                  const CellStatus fallback) {
    switch (status) {
    case ::netsim::cell::RegistrationStatus::REGISTERED_HOME:
    case ::netsim::cell::RegistrationStatus::SMS_ONLY_HOME:
        return CellStatus::HOME;
    case ::netsim::cell::RegistrationStatus::ROAMING:
    case ::netsim::cell::RegistrationStatus::SMS_ONLY_ROAMING:
        return CellStatus::ROAMING;
    case ::netsim::cell::RegistrationStatus::SEARCHING:
        return CellStatus::SEARCHING;
    case ::netsim::cell::RegistrationStatus::DENIED:
    case ::netsim::cell::RegistrationStatus::EMERGENCY:
        return CellStatus::DENIED;
    case ::netsim::cell::RegistrationStatus::NOT_REGISTERED:
        return CellStatus::UNREGISTERED;
    case ::netsim::cell::RegistrationStatus::UNKNOWN:
    default:
        return fallback;
    }
}

}  // namespace

NetsimModemClient::NetsimModemClient(std::string avd_name)
        : NetsimModemClient(std::move(avd_name), std::make_unique<GrpcNetsimTransport>()) {}

NetsimModemClient::NetsimModemClient(std::string avd_name, std::unique_ptr<Transport> transport)
        : avd_name_(std::move(avd_name))
        , transport_(std::move(transport))
        , cell_info_(DefaultCellInfo()) {}

absl::StatusOr<::netsim::cell::Cell> NetsimModemClient::FetchCell(const uint32_t chip_id) {
    ASSIGN_OR_RETURN(auto stub, transport_->CellStub());
    ASSIGN_OR_RETURN(auto context, transport_->NewContext(kDefaultRpcTimeout));
    ::netsim::cell::GetCellRequest request;
    request.set_id(chip_id);
    ::netsim::cell::Cell response;
    RETURN_IF_ERROR(GrpcStatusToAbslStatus(stub->Get(context.get(), request, &response)));
    return response;
}

absl::StatusOr<NetsimModemClient::ResolvedChip> NetsimModemClient::ResolveCellularChipId() {
    {
        const absl::MutexLock lock(mutex_);
        if (cached_chip_id_.has_value()) {
            return ResolvedChip{.chip_id = *cached_chip_id_, .from_cache = true};
        }
    }

    std::optional<uint32_t> discovered_id;
    bool try_cell_list_fallback = avd_name_.empty();

    if (!avd_name_.empty()) {
        ASSIGN_OR_RETURN(auto frontend_stub, transport_->FrontendStub());
        ASSIGN_OR_RETURN(auto context, transport_->NewContext(kDefaultRpcTimeout));
        const ::google::protobuf::Empty req;
        ::netsim::frontend::ListDeviceResponse resp;
        const absl::Status status =
                GrpcStatusToAbslStatus(frontend_stub->ListDevice(context.get(), req, &resp));
        if (absl::IsUnimplemented(status)) {
            try_cell_list_fallback = true;
        } else if (!status.ok()) {
            return status;
        } else {
            for (const auto& device : resp.devices()) {
                if (device.name() != avd_name_) {
                    continue;
                }
                for (const auto& chip : device.chips()) {
                    if (chip.kind() == ::netsim::common::ChipKind::CELLULAR) {
                        discovered_id = chip.id();
                        break;
                    }
                }
                if (discovered_id.has_value()) {
                    break;
                }
            }
        }
    }

    if (!discovered_id.has_value() && try_cell_list_fallback) {
        ASSIGN_OR_RETURN(auto cell_stub, transport_->CellStub());
        ASSIGN_OR_RETURN(auto context, transport_->NewContext(kDefaultRpcTimeout));
        const ::netsim::cell::ListCellsRequest req;
        ::netsim::cell::ListCellsResponse resp;
        RETURN_IF_ERROR(GrpcStatusToAbslStatus(cell_stub->List(context.get(), req, &resp)));
        if (resp.cells_size() == 1 || (avd_name_.empty() && resp.cells_size() > 0)) {
            discovered_id = resp.cells(0).id();
        }
    }

    if (!discovered_id.has_value()) {
        return absl::NotFoundError(
                absl::StrCat("No cellular chip registered in netsimd for AVD '", avd_name_, "'."));
    }

    {
        const absl::MutexLock lock(mutex_);
        cached_chip_id_ = *discovered_id;
    }

    return ResolvedChip{.chip_id = *discovered_id, .from_cache = false};
}

absl::Status NetsimModemClient::WithCellularChip(
        absl::FunctionRef<absl::Status(uint32_t)> action_fn) {
    ASSIGN_OR_RETURN(const ResolvedChip resolved, ResolveCellularChipId());
    const absl::Status first_status = action_fn(resolved.chip_id);
    if (first_status.ok() || !resolved.from_cache) {
        return first_status;
    }

    bool stale_chip = absl::IsNotFound(first_status);
    if (!stale_chip && absl::IsInternal(first_status)) {
        // CellService::execute maps ChipError::ChipNotFound to grpc::StatusCode::INTERNAL,
        // whereas CellService::get returns NOT_FOUND. Probe FetchCell so stale cached chip IDs
        // after snapshot restore or guest reconnect are invalidated without masking genuine
        // INTERNAL errors on an active chip.
        stale_chip = absl::IsNotFound(FetchCell(resolved.chip_id).status());
    }
    if (!stale_chip) {
        return first_status;
    }

    {
        const absl::MutexLock lock(mutex_);
        if (cached_chip_id_ == resolved.chip_id) {
            cached_chip_id_ = std::nullopt;
        }
    }
    ASSIGN_OR_RETURN(const ResolvedChip re_resolved, ResolveCellularChipId());
    return action_fn(re_resolved.chip_id);
}

absl::StatusOr<CellInfo> NetsimModemClient::SetCellInfo(const CellInfo& /*cell_info*/) {
    return absl::UnimplementedError(
            "Failed to execute setCellInfo in NetsimModemClient: SetCellInfo is not implemented "
            "yet.");
}

absl::StatusOr<CellInfo> NetsimModemClient::GetCellInfo() {
    ::netsim::cell::Cell live_cell;
    const absl::Status status = WithCellularChip([this, &live_cell](const uint32_t chip_id) {
        ASSIGN_OR_RETURN(live_cell, FetchCell(chip_id));
        return absl::OkStatus();
    });

    const absl::MutexLock lock(mutex_);
    if (absl::IsNotFound(status)) {
        return cell_info_;
    }
    RETURN_IF_ERROR(status);

    CellInfo result = cell_info_;
    result.voiceStatus =
            FromNetsimRegistration(live_cell.voice_registration(), cell_info_.voiceStatus);
    result.dataStatus =
            FromNetsimRegistration(live_cell.data_registration(), cell_info_.dataStatus);
    result.signalStrength =
            IModemSimulatorClient::RssiToSignalStrength(static_cast<int32_t>(live_cell.rssi()));
    result.rssi = std::nullopt;
    cell_info_ = result;
    return result;
}

absl::StatusOr<Call> NetsimModemClient::CreateCall(const Call& /*call*/) {
    return absl::UnimplementedError(
            "Failed to execute createCall in NetsimModemClient: voice call RPCs are not "
            "implemented yet.");
}

absl::StatusOr<Call> NetsimModemClient::UpdateCall(const Call& /*call*/) {
    return absl::UnimplementedError(
            "Failed to execute updateCall in NetsimModemClient: voice call RPCs are not "
            "implemented yet.");
}

absl::Status NetsimModemClient::DeleteCall(const Call& /*call*/) {
    return absl::UnimplementedError(
            "Failed to execute deleteCall in NetsimModemClient: voice call RPCs are not "
            "implemented yet.");
}

absl::StatusOr<std::vector<Call>> NetsimModemClient::ListCalls() {
    return absl::UnimplementedError(
            "Failed to execute listCalls in NetsimModemClient: voice call RPCs are not "
            "implemented yet.");
}

absl::Status NetsimModemClient::ReceiveSmsUtf8(const std::string_view /*sender*/,
                                               const std::string_view /*message*/) {
    return absl::UnimplementedError(
            "Failed to execute receiveSms in NetsimModemClient: SMS RPCs are not implemented yet.");
}

absl::Status NetsimModemClient::ReceiveSmsEncoded(std::vector<uint8_t> /*binary*/) {
    return absl::UnimplementedError(
            "Failed to execute receiveSms in NetsimModemClient: SMS RPCs are not implemented yet.");
}

absl::Status NetsimModemClient::UpdateClock() {
    // Netsim's cellular modem manages guest NITZ time synchronization automatically;
    // SetNetworkTimezone is unimplemented on netsimd's CellService.
    return absl::OkStatus();
}

}  // namespace goldfish::netsim
