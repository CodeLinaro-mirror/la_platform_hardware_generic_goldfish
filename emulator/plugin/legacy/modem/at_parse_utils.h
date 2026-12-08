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

#include <string_view>

#include "absl/strings/ascii.h"

namespace goldfish::legacy {

/**
 * @brief Trims surrounding ASCII whitespace and one matching pair of double quotes.
 *
 * @param text Raw AT command argument token.
 * @return Unquoted view backed by @p text.
 */
inline std::string_view StripQuotes(std::string_view text) {
    text = absl::StripAsciiWhitespace(text);
    if (text.size() >= 2U && text.front() == '"' && text.back() == '"') {
        return text.substr(1U, text.size() - 2U);
    }
    return text;
}

}  // namespace goldfish::legacy
