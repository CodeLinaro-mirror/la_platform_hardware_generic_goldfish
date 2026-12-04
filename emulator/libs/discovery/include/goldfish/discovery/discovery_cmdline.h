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

#include <string>
#include <string_view>
#include <vector>

#include "absl/status/statusor.h"
#include "absl/types/span.h"

namespace goldfish::discovery {

/**
 * @brief Inputs controlling the synthesized `cmdline` property in `pid_<pid>.ini`.
 */
struct DiscoveryCmdlineOptions {
    bool enable_embedded = false;  ///< Emit `"-qt-hide-window"` for embedded Studio mode.
    bool use_token = false;        ///< Emit `"-grpc-use-token"` for static token auth.
    /// Metadata tags emitted in order as `"-tag" "<value>"` pairs (empty emits nothing).
    std::vector<std::string> cmdline_tags;
};

/**
 * @brief Encodes an ordered list of CLI metadata tags into a single QOM string property value.
 *
 * Encodes an empty list as `""`. Otherwise prefixes each tag with `'|'` and encodes it with
 * unpadded web-safe base64 (`absl::WebSafeBase64Escape`, RFC 4648 section 5, alphabet
 * `[A-Za-z0-9_-]`), producing an ASCII bijection free of QEMU `-device` option delimiters (`,`),
 * whitespace, quotes, and log-sanitizer separators.
 *
 * @param tags Ordered tag values from repeated `-tag <value>` CLI options.
 * @return Losslessly encoded string suitable for the `grpc` device `cmdline_tags` property.
 */
std::string EncodeCmdlineTags(absl::Span<const std::string_view> tags);

/**
 * @brief Decodes a `cmdline_tags` property value produced by EncodeCmdlineTags().
 *
 * Decodes `""` to an empty vector. Any non-empty input must begin with `'|'` and contain
 * `'|'`-delimited web-safe base64 segments accepted by `absl::WebSafeBase64Unescape()`.
 *
 * @param encoded Encoded tag list from the `grpc` device `cmdline_tags` property.
 * @return Decoded tag values in original order, or `InvalidArgumentError` if @p encoded is
 *         malformed.
 */
absl::StatusOr<std::vector<std::string>> DecodeCmdlineTags(std::string_view encoded);

/**
 * @brief Quotes and escapes a single argument for the discovery file `cmdline` property.
 *
 * Wraps @p arg in double quotes and escapes backslashes and double quotes with a backslash,
 * so Android Studio's `decodeCommandLine()` reconstructs them exactly. A carriage return (CR)
 * or line feed (LF) would split the single-line `cmdline=...` INI entry, so each is replaced
 * by text that decodes to a backslash followed by `r` or `n`. That replacement is lossy: the
 * decoded argument no longer contains the CR or LF itself.
 *
 * @param arg Unquoted command-line argument string.
 * @return Double-quoted, single-line argument token safe for `pid_<pid>.ini`.
 */
std::string QuoteDiscoveryCmdlineArg(std::string_view arg);

/**
 * @brief Builds the `cmdline` property value written to the running emulator discovery file.
 *
 * Always starts with `"qemu-system-x86_64" "@dummy"` so host discovery clients (including
 * Android Device Hub's `isQemuNow()`) continue to identify `qemu-next` instances. Appends
 * `"-qt-hide-window"`, `"-grpc-use-token"`, and one `"-tag" "<value>"` pair per entry in
 * `options.cmdline_tags` (preserving order) when set in @p options.
 *
 * @param options Discovery command-line flags and optional metadata tags.
 * @return Space-delimited quoted command-line string for the `cmdline` discovery property.
 */
std::string BuildDiscoveryCmdline(const DiscoveryCmdlineOptions& options);

}  // namespace goldfish::discovery
