// Copyright 2026 The Android Open Source Project
//
// This software is licensed under the terms of the GNU General Public
// License version 2, as published by the Free Software Foundation, and
// may be copied, distributed, and modified under those terms.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
#pragma once

#include <stdint.h>
#include <stdlib.h>

#include <memory>
#include <string>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/statusor.h"

#include "../raw_image_source.h"

namespace android {
namespace ver {

struct ImageData {
    unsigned int width = 0;
    unsigned int height = 0;
    int num_components = 0;
    int line_size = 0;
    std::vector<unsigned char> data;
};

class RawImageFileSource : public RawImageSource {
  public:
    static std::unique_ptr<RawImageFileSource> Create(const std::string& filename);
    int Start(VerImageFormat pixel_format, int width, int height) override;
    absl::StatusOr<std::optional<RawImageToken>> UpdateImage(
            int64_t target_time_us, std::optional<RawImageToken> token,
            std::function<absl::Status(const RawImageBufferView*)> updater) override;
    int Stop() override;

  private:
    explicit RawImageFileSource(const std::string& file, ImageData&& image);
    std::string file_;
    ImageData image_;
};

}  // namespace ver
}  // namespace android
