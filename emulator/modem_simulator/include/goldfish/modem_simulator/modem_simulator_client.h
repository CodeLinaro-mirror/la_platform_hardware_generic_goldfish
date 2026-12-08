/* Copyright 2026 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */
#pragma once

#include <memory>
#include <string>
#include <thread>

#include "absl/base/thread_annotations.h"
#include "absl/container/flat_hash_map.h"
#include "absl/synchronization/mutex.h"

#include "common/libs/fs/shared_fd.h"
#include "goldfish/modem_simulator/i_modem_simulator_client.h"

namespace goldfish::modem_simulator {

struct ModemSimulatorClient : public IModemSimulatorClient {
    explicit ModemSimulatorClient(int serverPort);

    absl::StatusOr<CellInfo> SetCellInfo(const CellInfo&) override ABSL_LOCKS_EXCLUDED(mtx_);
    absl::StatusOr<CellInfo> GetCellInfo() override ABSL_LOCKS_EXCLUDED(mtx_);
    absl::StatusOr<Call> CreateCall(const Call&) override ABSL_LOCKS_EXCLUDED(mtx_);
    absl::StatusOr<Call> UpdateCall(const Call&) override ABSL_LOCKS_EXCLUDED(mtx_);
    absl::Status DeleteCall(const Call&) override ABSL_LOCKS_EXCLUDED(mtx_);
    absl::StatusOr<std::vector<Call>> ListCalls() override ABSL_LOCKS_EXCLUDED(mtx_);
    absl::Status ReceiveSmsUtf8(std::string_view sender, std::string_view message) override;
    absl::Status ReceiveSmsEncoded(std::vector<uint8_t> binary) override;
    absl::Status UpdateClock() override;
    absl::Status OnSnapshotLoaded() override;

    enum class ModemCallState : uint8_t {
        ACTIVE = 0,
        HELD = 1,
        DIALING = 2,
        ALERTING = 3,
        INCOMING = 4,
        WAITING = 5,
        HANGUP = 6,
    };

  private:
    struct ModemCall {
        explicit ModemCall(cuttlefish::SharedFD);
        ~ModemCall();

        void UpdateState(ModemCallState) ABSL_LOCKS_EXCLUDED(mtx_);
        ModemCallState GetState() const ABSL_LOCKS_EXCLUDED(mtx_);

      private:
        static constexpr size_t kMaxRequestSize = 256;

        bool ProcessCallData(const cuttlefish::SharedFD& socket, std::string& requestBuf)
                ABSL_LOCKS_EXCLUDED(mtx_);
        bool ProcessRequest(std::string request) ABSL_LOCKS_EXCLUDED(mtx_);

        ModemCallState state_ ABSL_GUARDED_BY(mtx_) = ModemCallState::ACTIVE;
        cuttlefish::SharedFD cancelator_;
        std::thread socketThread_;
        mutable absl::Mutex mtx_;
    };

    void PruneHungUpCallsLocked() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mtx_);

    CellInfo cell_info_ ABSL_GUARDED_BY(mtx_);
    absl::flat_hash_map<std::string, std::unique_ptr<ModemCall>> calls_ ABSL_GUARDED_BY(mtx_);
    mutable absl::Mutex mtx_;
    const int serverPort_;
};

}  // namespace goldfish::modem_simulator
