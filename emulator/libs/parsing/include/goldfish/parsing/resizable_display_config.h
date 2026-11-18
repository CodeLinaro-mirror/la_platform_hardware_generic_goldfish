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
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace goldfish::parsing {

struct ResizableDisplayConfig {
    std::string name;
    uint32_t id = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t dpi = 0;

    bool operator==(const ResizableDisplayConfig& rhs) const = default;
};

std::optional<std::vector<ResizableDisplayConfig>> ParseResizableDisplayConfig(std::string_view);

// `hw.resizable.configs` id of the DESKTOP mode (DisplayModeValue::DESKTOP).
inline constexpr uint32_t kResizableDesktopModeId = 3;

// Returns `configs` without the DESKTOP mode entry, for system images that
// only know the PHONE, FOLDABLE and TABLET modes.
std::vector<ResizableDisplayConfig> WithoutResizableDesktopMode(
        std::vector<ResizableDisplayConfig> configs);

}  // namespace goldfish::parsing
