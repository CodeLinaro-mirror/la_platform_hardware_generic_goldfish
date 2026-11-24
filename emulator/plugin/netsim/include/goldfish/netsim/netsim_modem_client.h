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
#pragma once

#include <grpcpp/grpcpp.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "absl/base/thread_annotations.h"
#include "absl/functional/function_ref.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/synchronization/mutex.h"
#include "absl/time/time.h"

#include "goldfish/modem_simulator/i_modem_simulator_client.h"
#include "netsim/cell.grpc.pb.h"
#include "netsim/frontend.grpc.pb.h"

namespace goldfish::netsim {

class NetsimModemClient final : public ::goldfish::modem_simulator::IModemSimulatorClient {
  public:
    struct Transport {
        virtual ~Transport() = default;
        virtual absl::StatusOr<std::unique_ptr<::netsim::cell::CellService::StubInterface>>
        CellStub() = 0;
        virtual absl::StatusOr<std::unique_ptr<::netsim::frontend::FrontendService::StubInterface>>
        FrontendStub() = 0;
        virtual absl::StatusOr<std::unique_ptr<::grpc::ClientContext>> NewContext(
                absl::Duration timeout) = 0;
    };

    explicit NetsimModemClient(std::string avd_name);
    NetsimModemClient(std::string avd_name, std::unique_ptr<Transport> transport);

    absl::StatusOr<CellInfo> SetCellInfo(const CellInfo& cell_info) override
            ABSL_LOCKS_EXCLUDED(mutex_);
    absl::StatusOr<CellInfo> GetCellInfo() override ABSL_LOCKS_EXCLUDED(mutex_);
    absl::StatusOr<Call> CreateCall(const Call& call) override
            ABSL_LOCKS_EXCLUDED(call_mutex_, mutex_);
    absl::StatusOr<Call> UpdateCall(const Call& call) override
            ABSL_LOCKS_EXCLUDED(call_mutex_, mutex_);
    absl::Status DeleteCall(const Call& call) override ABSL_LOCKS_EXCLUDED(call_mutex_, mutex_);
    absl::StatusOr<std::vector<Call>> ListCalls() override ABSL_LOCKS_EXCLUDED(mutex_);
    absl::Status ReceiveSmsUtf8(std::string_view sender, std::string_view message) override
            ABSL_LOCKS_EXCLUDED(mutex_);
    absl::Status ReceiveSmsEncoded(std::vector<uint8_t> binary) override
            ABSL_LOCKS_EXCLUDED(mutex_);
    absl::Status UpdateClock() override;

  private:
    struct ResolvedChip {
        uint32_t chip_id = 0;
        bool from_cache = false;
    };

    absl::StatusOr<ResolvedChip> ResolveCellularChipId() ABSL_LOCKS_EXCLUDED(mutex_);
    absl::Status ApplyCellInfoActions(uint32_t chip_id, const CellInfo& cell_info);
    absl::Status ExecuteAction(uint32_t chip_id, ::netsim::cell::ExecuteCellRequest request);
    absl::StatusOr<::netsim::cell::Cell> FetchCell(uint32_t chip_id);
    absl::Status WithCellularChip(absl::FunctionRef<absl::Status(uint32_t)> action_fn)
            ABSL_LOCKS_EXCLUDED(mutex_);

    std::string avd_name_;
    std::unique_ptr<Transport> transport_;

    mutable absl::Mutex mutex_;
    mutable absl::Mutex call_mutex_ ABSL_ACQUIRED_BEFORE(mutex_);
    std::optional<uint32_t> cached_chip_id_ ABSL_GUARDED_BY(mutex_);
    CellInfo cell_info_ ABSL_GUARDED_BY(mutex_);
    bool pending_cell_info_sync_ ABSL_GUARDED_BY(mutex_) = false;
    bool cell_info_sync_in_progress_ ABSL_GUARDED_BY(mutex_) = false;
    uint64_t cell_info_generation_ ABSL_GUARDED_BY(mutex_) = 0;
};

}  // namespace goldfish::netsim
