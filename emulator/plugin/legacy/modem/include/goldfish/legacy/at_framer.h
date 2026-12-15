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

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

#include "absl/functional/function_ref.h"

namespace goldfish::legacy {

/**
 * @brief Stateful byte-stream framer for AT command lines and SMS PDUs.
 *
 * Splits an arbitrary stream of guest bytes into CR/LF-delimited AT command
 * lines, switches into SMS PDU mode when a command handler returns the `"> "`
 * prompt, and terminates SMS PDU mode on Ctrl-Z (`0x1A`) or ESC (`0x1B`).
 * Lines or PDUs exceeding `kMaxLineBytes` are discarded up to their closing
 * delimiter and answered with `"ERROR"` followed by CR.
 *
 * Not thread-safe; callers must serialize access on a single thread or loop.
 */
class AtFramer final {
  public:
    /// Maximum length in bytes of a single AT command line or SMS PDU payload.
    static constexpr size_t kMaxLineBytes = 4096U;
    /// Exact response returned by a command handler to enter SMS PDU mode.
    static constexpr std::string_view kSmsPrompt = "> ";

    /// Callback handling one completed AT command line (without CR/LF).
    using CommandHandler = absl::FunctionRef<std::optional<std::string>(std::string_view)>;
    /// Callback handling one completed SMS PDU payload (without trailing Ctrl-Z).
    using SmsPduHandler = absl::FunctionRef<std::optional<std::string>(std::string_view)>;

    /**
     * @brief Constructs an empty framer in normal AT command mode.
     */
    AtFramer() = default;

    /**
     * @brief Feeds guest bytes into the framer and returns wire responses.
     *
     * Every engaged response returned by @p on_command or @p on_sms_pdu has a
     * trailing CR (`0x0D`) appended. When @p on_command returns `kSmsPrompt`,
     * the framer enters SMS PDU mode and emits `"> "` followed by CR.
     *
     * @param data Incoming raw bytes from the guest AT transport.
     * @param on_command Handler invoked for each complete AT command line.
     * @param on_sms_pdu Handler invoked for each Ctrl-Z-terminated SMS PDU.
     * @return Concatenated response bytes ready to write back to the guest.
     */
    std::string Feed(std::string_view data, CommandHandler on_command, SmsPduHandler on_sms_pdu);

    /**
     * @brief Clears buffered partial input and resets framing state.
     */
    void Reset();

    /**
     * @brief Returns whether the framer is currently awaiting an SMS PDU.
     *
     * @return True when waiting for Ctrl-Z or ESC after a `"> "` prompt.
     */
    bool IsInSmsMode() const { return in_sms_mode_; }

  private:
    void FeedSmsByte(char ch, SmsPduHandler on_sms_pdu, std::string& output);
    void FeedCommandByte(char ch, CommandHandler on_command, std::string& output);

    std::string buffer_;         ///< Partial AT line or SMS PDU accumulator.
    bool in_sms_mode_ = false;   ///< True while reading an SMS PDU until Ctrl-Z/ESC.
    bool skip_next_lf_ = false;  ///< True right after CR entered SMS mode to skip CRLF's LF.
    bool discarding_ = false;    ///< True while draining bytes after a line overflow.
};

}  // namespace goldfish::legacy
