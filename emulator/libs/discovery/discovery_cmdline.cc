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

#include "goldfish/discovery/discovery_cmdline.h"

#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/escaping.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "absl/strings/str_replace.h"
#include "absl/strings/str_split.h"
#include "absl/types/span.h"

namespace goldfish::discovery {

std::string EncodeCmdlineTags(absl::Span<const std::string_view> tags) {
    std::string out;
    for (const std::string_view tag : tags) {
        absl::StrAppend(&out, "|", absl::WebSafeBase64Escape(tag));
    }
    return out;
}

absl::StatusOr<std::vector<std::string>> DecodeCmdlineTags(std::string_view encoded) {
    std::vector<std::string> tags;
    if (encoded.empty()) {
        return tags;
    }
    if (encoded.front() != '|') {
        return absl::InvalidArgumentError(
                "Malformed cmdline_tags property: expected leading '|' delimiter before each "
                "encoded tag.");
    }
    for (const std::string_view part : absl::StrSplit(encoded.substr(1), '|')) {
        std::string decoded;
        if (!absl::WebSafeBase64Unescape(part, &decoded)) {
            return absl::InvalidArgumentError(
                    "Malformed cmdline_tags property: invalid web-safe base64 tag payload.");
        }
        tags.push_back(std::move(decoded));
    }
    return tags;
}

std::string QuoteDiscoveryCmdlineArg(std::string_view arg) {
    return absl::StrCat(
            "\"",
            absl::StrReplaceAll(arg,
                                {{"\\", "\\\\"}, {"\"", "\\\""}, {"\r", "\\\\r"}, {"\n", "\\\\n"}}),
            "\"");
}

std::string BuildDiscoveryCmdline(const DiscoveryCmdlineOptions& options) {
    std::vector<std::string> args = {
        "\"qemu-system-x86_64\"",
        "\"@dummy\"",
    };
    if (options.enable_embedded) {
        args.emplace_back("\"-qt-hide-window\"");
    }
    if (options.use_token) {
        args.emplace_back("\"-grpc-use-token\"");
    }
    for (const std::string& tag : options.cmdline_tags) {
        args.emplace_back("\"-tag\"");
        args.push_back(QuoteDiscoveryCmdlineArg(tag));
    }
    return absl::StrJoin(args, " ");
}

}  // namespace goldfish::discovery
