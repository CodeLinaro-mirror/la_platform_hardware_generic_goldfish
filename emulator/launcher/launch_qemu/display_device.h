#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "absl/status/status.h"

#include "device.h"

namespace android::goldfish {

class DisplayDevice : public Device {
  public:
    /// Creates display input devices starting at the default PCI slot (`0x10`).
    /// @param gpu_name QEMU device ID of the GPU to route input events to (e.g. `"gpu0"`).
    explicit DisplayDevice(std::string_view gpu_name) : DisplayDevice(gpu_name, 0x10) {}

    /// Creates display input devices occupying consecutive PCI slots starting at `first_pci_slot`
    /// (`first_pci_slot` for the keyboard, followed by `first_pci_slot + 1 .. first_pci_slot + 11`
    /// for the 11 touch/input heads).
    /// @param gpu_name QEMU device ID of the GPU to route input events to (e.g. `"gpu0"`).
    /// @param first_pci_slot First PCI slot number (0x00..0x14) assigned to the keyboard device.
    DisplayDevice(std::string_view gpu_name, int first_pci_slot)
            : Device("display"), mGpuName(gpu_name), mFirstPciSlot(first_pci_slot) {}

    absl::Status initialize(const EmulatorConfig& emulator) override;
    std::vector<std::string> getQemuParameters(const EmulatorConfig& emulator) const override;

  private:
    std::string mGpuName;
    int mFirstPciSlot;
};

}  // namespace android::goldfish
