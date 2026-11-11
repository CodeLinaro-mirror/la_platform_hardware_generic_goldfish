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
constexpr uint32_t kUnknownBer = 99U;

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

// Maps abstract signal levels (0..4) to TS 27.007 RSSI indices (0..31) aligned with Android's
// default signal bar thresholds:
// 0 -> 0 (-113 dBm, 0 bars), 1 -> 5 (-103 dBm, 1 bar), 2 -> 10 (-93 dBm, 2 bars),
// 3 -> 15 (-83 dBm, 3 bars), 4 -> 31 (-51 dBm, 4 bars).
uint32_t SignalLevelToRssi(const SignalStrength level) {
    switch (level) {
    case SignalStrength::NONE_OR_UNKNOWN:
        return 0U;
    case SignalStrength::POOR:
        return 5U;
    case SignalStrength::MODERATE:
        return 10U;
    case SignalStrength::GOOD:
        return 15U;
    case SignalStrength::GREAT:
        return 31U;
    default:
        return 0U;
    }
}

::netsim::cell::RegistrationStatus ToNetsimRegistration(const CellStatus status) {
    switch (status) {
    case CellStatus::HOME:
        return ::netsim::cell::RegistrationStatus::REGISTERED_HOME;
    case CellStatus::ROAMING:
        return ::netsim::cell::RegistrationStatus::ROAMING;
    case CellStatus::SEARCHING:
        return ::netsim::cell::RegistrationStatus::SEARCHING;
    case CellStatus::DENIED:
        return ::netsim::cell::RegistrationStatus::DENIED;
    case CellStatus::UNREGISTERED:
        return ::netsim::cell::RegistrationStatus::NOT_REGISTERED;
    case CellStatus::UNKNOWN:
    default:
        return ::netsim::cell::RegistrationStatus::UNKNOWN;
    }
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

::netsim::cell::SetNetworkTechnology::RadioTechnology ToNetsimRadioTech(
        const CellStandard standard) {
    switch (standard) {
    case CellStandard::GSM:
    case CellStandard::HSCSD:
    case CellStandard::GPRS:
    case CellStandard::EDGE:
    case CellStandard::UMTS:
    case CellStandard::HSDPA:
        return ::netsim::cell::SetNetworkTechnology::GSM;
    case CellStandard::LTE:
        return ::netsim::cell::SetNetworkTechnology::LTE;
    case CellStandard::FULL:
    case CellStandard::NR_5G:
        return ::netsim::cell::SetNetworkTechnology::NR;
    case CellStandard::UNKNOWN:
    default:
        return ::netsim::cell::SetNetworkTechnology::UNKNOWN;
    }
}

}  // namespace

NetsimModemClient::NetsimModemClient(std::string avd_name)
        : NetsimModemClient(std::move(avd_name), std::make_unique<GrpcNetsimTransport>()) {}

NetsimModemClient::NetsimModemClient(std::string avd_name, std::unique_ptr<Transport> transport)
        : avd_name_(std::move(avd_name))
        , transport_(std::move(transport))
        , cell_info_(DefaultCellInfo()) {}

absl::Status NetsimModemClient::ExecuteAction(const uint32_t chip_id,
                                              ::netsim::cell::ExecuteCellRequest request) {
    request.set_id(chip_id);
    ASSIGN_OR_RETURN(auto stub, transport_->CellStub());
    ASSIGN_OR_RETURN(auto context, transport_->NewContext(kDefaultRpcTimeout));
    ::google::protobuf::Empty response;
    return GrpcStatusToAbslStatus(stub->Execute(context.get(), request, &response));
}

absl::StatusOr<::netsim::cell::Cell> NetsimModemClient::FetchCell(const uint32_t chip_id) {
    ASSIGN_OR_RETURN(auto stub, transport_->CellStub());
    ASSIGN_OR_RETURN(auto context, transport_->NewContext(kDefaultRpcTimeout));
    ::netsim::cell::GetCellRequest request;
    request.set_id(chip_id);
    ::netsim::cell::Cell response;
    RETURN_IF_ERROR(GrpcStatusToAbslStatus(stub->Get(context.get(), request, &response)));
    return response;
}

absl::Status NetsimModemClient::ApplyCellInfoActions(const uint32_t chip_id,
                                                     const CellInfo& cell_info) {
    if (cell_info.standard != CellStandard::UNKNOWN) {
        ::netsim::cell::ExecuteCellRequest req;
        req.mutable_set_network_technology()->set_tech(ToNetsimRadioTech(cell_info.standard));
        RETURN_IF_ERROR(ExecuteAction(chip_id, std::move(req)));
    }
    if (cell_info.voiceStatus != CellStatus::UNKNOWN) {
        ::netsim::cell::ExecuteCellRequest req;
        req.mutable_set_voice_registration()->set_status(
                ToNetsimRegistration(cell_info.voiceStatus));
        RETURN_IF_ERROR(ExecuteAction(chip_id, std::move(req)));
    }
    if (cell_info.dataStatus != CellStatus::UNKNOWN) {
        ::netsim::cell::ExecuteCellRequest req;
        req.mutable_set_data_registration()->set_status(ToNetsimRegistration(cell_info.dataStatus));
        RETURN_IF_ERROR(ExecuteAction(chip_id, std::move(req)));
    }
    if (cell_info.rssi.has_value()) {
        ::netsim::cell::ExecuteCellRequest req;
        req.mutable_set_signal_strength()->set_rssi(static_cast<uint32_t>(*cell_info.rssi));
        req.mutable_set_signal_strength()->set_ber(kUnknownBer);
        RETURN_IF_ERROR(ExecuteAction(chip_id, std::move(req)));
    } else if (cell_info.signalStrength.has_value()) {
        ::netsim::cell::ExecuteCellRequest req;
        req.mutable_set_signal_strength()->set_rssi(SignalLevelToRssi(*cell_info.signalStrength));
        req.mutable_set_signal_strength()->set_ber(kUnknownBer);
        RETURN_IF_ERROR(ExecuteAction(chip_id, std::move(req)));
    }
    if (cell_info.simStatus != SimStatus::UNKNOWN) {
        ::netsim::cell::ExecuteCellRequest req;
        req.mutable_set_sim_status()->set_state((cell_info.simStatus == SimStatus::NOT_PRESENT)
                                                        ? ::netsim::cell::SetSimStatus::ABSENT
                                                        : ::netsim::cell::SetSimStatus::PRESENT);
        RETURN_IF_ERROR(ExecuteAction(chip_id, std::move(req)));
    }
    return absl::OkStatus();
}

absl::StatusOr<NetsimModemClient::ResolvedChip> NetsimModemClient::ResolveCellularChipId() {
    const auto sync_not_in_progress = +[](const bool* in_progress) { return !*in_progress; };

    std::optional<uint32_t> discovered_id;
    bool from_cache = false;
    {
        const absl::MutexLock lock(mutex_);
        mutex_.Await(absl::Condition(sync_not_in_progress, &cell_info_sync_in_progress_));
        if (cached_chip_id_.has_value() && !pending_cell_info_sync_) {
            return ResolvedChip{.chip_id = *cached_chip_id_, .from_cache = true};
        }
        if (cached_chip_id_.has_value()) {
            discovered_id = *cached_chip_id_;
            from_cache = true;
        }
    }

    bool try_cell_list_fallback = avd_name_.empty();

    if (!discovered_id.has_value() && !avd_name_.empty()) {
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

    bool sync_needed = false;
    CellInfo pending_info;
    uint64_t sync_generation = 0;
    {
        const absl::MutexLock lock(mutex_);
        mutex_.Await(absl::Condition(sync_not_in_progress, &cell_info_sync_in_progress_));
        if (pending_cell_info_sync_) {
            sync_needed = true;
            cell_info_sync_in_progress_ = true;
            pending_info = cell_info_;
            sync_generation = cell_info_generation_;
        } else {
            cached_chip_id_ = *discovered_id;
        }
    }

    if (sync_needed) {
        const absl::Status sync_status = ApplyCellInfoActions(*discovered_id, pending_info);
        const absl::MutexLock lock(mutex_);
        cell_info_sync_in_progress_ = false;
        if (!sync_status.ok()) {
            cached_chip_id_ = std::nullopt;
            pending_cell_info_sync_ = true;
            return sync_status;
        }
        if (cell_info_generation_ == sync_generation) {
            pending_cell_info_sync_ = false;
            cached_chip_id_ = *discovered_id;
        } else {
            pending_cell_info_sync_ = true;
        }
    }

    return ResolvedChip{.chip_id = *discovered_id, .from_cache = from_cache};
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
            pending_cell_info_sync_ = true;
            ++cell_info_generation_;
        }
    }
    ASSIGN_OR_RETURN(const ResolvedChip re_resolved, ResolveCellularChipId());
    return action_fn(re_resolved.chip_id);
}

absl::StatusOr<CellInfo> NetsimModemClient::SetCellInfo(const CellInfo& cell_info) {
    CellInfo merged;
    {
        const absl::MutexLock lock(mutex_);
        cell_info_.MergeFrom(cell_info);
        merged = cell_info_;
        ++cell_info_generation_;
    }

    const absl::Status status = WithCellularChip([this, &merged](const uint32_t chip_id) {
        return ApplyCellInfoActions(chip_id, merged);
    });
    if (!status.ok()) {
        const absl::MutexLock lock(mutex_);
        cached_chip_id_ = std::nullopt;
        pending_cell_info_sync_ = true;
        ++cell_info_generation_;
        if (absl::IsNotFound(status)) {
            return merged;
        }
        return status;
    }
    return GetCellInfo();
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
