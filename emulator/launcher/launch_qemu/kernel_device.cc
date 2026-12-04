// Copyright 2024 The Android Open Source Project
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

#include "kernel_device.h"

#include <algorithm>
#include <cstdint>
#include <fstream>
#include <initializer_list>
#include <string>

#include "absl/container/btree_set.h"
#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "absl/strings/str_split.h"

#include "android/cmdline_definitions.h"
#include "android/goldfish/avd.h"
#include "android/goldfish/constants.h"
#include "android/goldfish/feature_flags.h"
#include "android/status/status_macros.h"
#include "cpu_device.h"
#include "goldfish/file/file.h"
#include "goldfish/storage/storage_capacity.h"
#include "initrd_device.h"

namespace android::goldfish {

namespace {

// b/582851647: Gate module_blacklist=test_meminit on unpatched API 34-37 images.
// API <= 33 loads test_meminit.ko synchronously in first-stage /init with strict=true where -EPERM
// hits LOG(FATAL) and panics PID 1, while API 38+ images already blocklist test_meminit.ko in
// vendor_dlkm modules.blocklist (ag/43603284).
constexpr int kTestMeminitBlacklistMinApiLevel = 34;
constexpr int kTestMeminitBlacklistMaxApiLevel = 37;

// API <= 30 virtiowifi guests do not run mac80211_create_radios, so the kernel must
// pre-create 1 radio (matching emu-main-dev main-kernel-parameters.cpp).
constexpr int kVirtioWifiUserspaceRadioMinApiLevel = 31;

// Highest API level whose x86 guests boot with `nopat` (see command_line()).
constexpr int kNopatMaxApiLevel = 30;

// Extra CMA reserved for legacy pipe DMA (GlDma) regions.
constexpr uint64_t kLegacyPipeDmaCmaMiB = 256;

absl::StatusOr<std::string> command_line(const EmulatorConfig& emulator,
                                         const CpuDevice& cpu_device) {
    const Avd& avd = emulator.avd();
    const AndroidOptions& opts = emulator.opts();
    const FeatureFlags& feature_flags = emulator.feature_flags();
    const int api_level = avd.ApiLevel();
    const bool has_bootconfig = (api_level <= 0 || api_level >= 31);

    using S = android_studio::EmulatorFeatureFlagState;
    const bool virtio_wifi = !opts.no_wifi && feature_flags.IsEnabled(S::VIRTIO_WIFI);
    const bool wifi = !opts.no_wifi && !virtio_wifi && feature_flags.IsEnabled(S::WIFI);
    const bool kernel_virtio_wifi_radio =
            virtio_wifi && api_level > 0 && api_level < kVirtioWifiUserspaceRadioMinApiLevel;
    const bool userspace_managed = !kernel_virtio_wifi_radio &&
                                   feature_flags.IsEnabled(S::MAC80211HWSIM_USERSPACE_MANAGED);

    // btree to provide deterministic (sorted) order.
    absl::btree_set<std::string> cl = {"no_timer_check", "8250.nr_uarts=1", "loop.max_part=7"};
    if (has_bootconfig) {
        cl.insert("bootconfig");
    }
    if (kernel_virtio_wifi_radio) {
        cl.insert("mac80211_hwsim.radios=1");
    } else if (userspace_managed) {
        cl.insert("mac80211_hwsim.radios=0");
    } else if (wifi) {
        cl.insert("mac80211_hwsim.radios=2");
    }
    if (wifi) {
        cl.insert("mac80211_hwsim.channels=2");
    }
    if (!userspace_managed && (virtio_wifi || wifi) && emulator.serial_number() > 0) {
        cl.insert(absl::StrCat("mac80211_hwsim.mac_prefix=", emulator.serial_number()));
    }
    if (UseLegacyPipeDma(api_level, feature_flags.IsEnabled(S::MINIGBM))) {
        // API <= 28 legacy goldfish GPU guests use pipe DMA (GlDma), whose
        // goldfish_pipe driver allocates each DMA region with
        // dma_alloc_coherent (several MiB for a full-screen buffer); the
        // API 24-26 kernel BUG()s when that fails. Reserve CMA like
        // emu-main-dev main-kernel-parameters.cpp: two double-buffered RGBA
        // framebuffers plus 256 MiB for DMA. (On API 24-25 Linux 3.10,
        // MemoryDevice clamps guest RAM to 3 GiB so CMA lands below 4 GiB.)
        using android::base::StorageCapacity;
        const uint64_t framebuffer_bytes =
                static_cast<uint64_t>(std::max(avd.Hw().hw_lcd_width, 0)) *
                static_cast<uint64_t>(std::max(avd.Hw().hw_lcd_height, 0)) * 4ULL;
        const uint64_t framebuffers_mib =
                StorageCapacity(2ULL * framebuffer_bytes)
                        .Align(StorageCapacity(1, StorageCapacity::Unit::kMiB))
                        .MiB();
        cl.insert(absl::StrCat("cma=", 2ULL * framebuffers_mib + kLegacyPipeDmaCmaMiB, "M@0-4G"));
    }

    // TODO add ramoops args?
    switch (auto a = avd.Arch(); a) {
    case Avd::CpuArchitecture::kArm:
        cl.merge(absl::btree_set<std::string>{"console=ttyAMA0,38400", "ndns=3"});
        break;
    case Avd::CpuArchitecture::kX86:
        cl.merge(absl::btree_set<std::string>{"console=ttyS0,38400", "clocksource=pit",
                                              "memmap=0x10000$0xff018000"});
        if (api_level > 0 && api_level < 26) {
            cl.insert("no-kvmclock");
        }
        if (cpu_device.accelerator() == "kvm") {
            cl.insert("tsc=reliable");
        }
        if (api_level > 0 && api_level <= kNopatMaxApiLevel) {
            // b/593468788: with `-cpu host` the guest sees PAT, and legacy media
            // codecs that map RAM write-combining make the kernel print an
            // "x86/PAT: ... map pfn RAM range req write-combining" line on every
            // mapping (thousands per playback). Each one is a synchronous UART
            // write that stalls the vCPU, so API 30 audio/video playback falls
            // behind. The classic emulator's CPU model does not expose PAT
            // ("x86/PAT: PAT not supported by CPU"); `nopat` matches it.
            // API 31+ keep PAT: their host Vulkan memory relies on
            // write-combining mappings (API 36 CtsGraphicsTestCases times out
            // with nopat).
            cl.insert("nopat");
        }
        break;
    case Avd::CpuArchitecture::kRiscV:
    default:
        return absl::UnimplementedError(absl::StrCat("Machine type not supported: ", a));
    }

    // Unless kernel output was requested, the console UART is attached to -serial null;
    // suppress earlyprintk and pass quiet to prevent synchronous per-character UART VM exits.
    const bool verbose_kernel = opts.shell || opts.shell_serial || opts.show_kernel;
    if (verbose_kernel) {
        cl.insert("printk.devkmsg=on");
        switch (avd.Arch()) {
        case Avd::CpuArchitecture::kArm:
            cl.merge(absl::btree_set<std::string>{"earlyprintk=ttyAMA0", "keep_bootcon"});
            break;
        case Avd::CpuArchitecture::kX86:
            cl.insert("earlyprintk=ttyS0");
            break;
        case Avd::CpuArchitecture::kRiscV:
        default:
            break;
        }
    } else {
        cl.insert("quiet");
    }

    // Note that this is currently duplicating: 8250.nr_uarts=1 (arm and x86) clocksource=pit (x86
    // only) but the set takes care of that. for 16k image, there is extra kernel_cmdline.txt
    if (const auto& cmdline_path = avd.GetSystemImagePaths().kernel_cmdline;
        !cmdline_path.empty()) {
        std::ifstream cmdline_file(cmdline_path);
        std::string first_line;
        if (cmdline_file.is_open()) {
            if (std::getline(cmdline_file, first_line)) {
                cl.merge(absl::btree_set<std::string>(
                        absl::StrSplit(first_line, ' ', absl::SkipEmpty())));
            }
        }
    }

    for (auto* a = opts.append; a != nullptr; a = a->next) {
        cl.insert(a->param);
    }

    // Linux module_blacklist (param_set_charp) replaces the entire parameter string rather than
    // merging comma-separated entries. Prepending the default first ensures any kernel_cmdline.txt
    // or user -append module_blacklist= entry overrides it via the kernel's last-wins rule.
    std::string result =
            (api_level >= kTestMeminitBlacklistMinApiLevel &&
             api_level <= kTestMeminitBlacklistMaxApiLevel)
                    ? absl::StrCat("module_blacklist=test_meminit ", absl::StrJoin(cl, " "))
                    : absl::StrJoin(cl, " ");
    if (!has_bootconfig) {
        for (const auto& [key, val] : getBootProperties(emulator, /*vk_icd=*/"")) {
            if (val.empty()) {
                absl::StrAppend(&result, " ", key);
            } else {
                absl::StrAppend(&result, " ", key, "=", val);
            }
        }
    }
    return result;
}
}  // namespace

absl::Status KernelDevice::initialize(const EmulatorConfig& emulator) {
    const Avd& avd = emulator.avd();
    mDiskImage = avd.GetSystemImagePaths().kernel_image.string();
    ASSIGN_OR_RETURN(auto cl, command_line(emulator, mCpuDevice));
    mCommandLine = std::move(cl);
    return absl::OkStatus();
}

// TODO(jansene) add kernel versioning magic to add/subtract parameters,
std::vector<std::string> KernelDevice::getQemuParameters(const EmulatorConfig& emulator) const {
    return {"-kernel", mDiskImage, "-append", mCommandLine};
}

}  // namespace android::goldfish
