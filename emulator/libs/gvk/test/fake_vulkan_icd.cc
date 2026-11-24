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

#define VK_NO_PROTOTYPES
#include <vulkan/vk_icd.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <string_view>

#if defined(_WIN32)
#define FAKE_ICD_EXPORT __declspec(dllexport)
#else
#define FAKE_ICD_EXPORT __attribute__((visibility("default")))
#endif

namespace {

constexpr char kFakeDeviceName[] = "FakeDirectIcdGpu";
constexpr char kFakeExtensionName[] = "VK_KHR_get_physical_device_properties2";

struct FakeInstance {
    VK_LOADER_DATA loader_data;
};

struct FakePhysicalDevice {
    VK_LOADER_DATA loader_data;
};

FakePhysicalDevice g_physical_device = {};
std::atomic<uint32_t> g_last_negotiated_version{0U};
std::atomic<int32_t> g_negotiate_result{VK_SUCCESS};
std::atomic<uint32_t> g_destroyed_instance_count{0U};

VKAPI_ATTR VkResult VKAPI_CALL FakeEnumerateInstanceVersion(uint32_t* api_version) {
    if (api_version == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    *api_version = VK_API_VERSION_1_2;
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL FakeEnumerateInstanceLayerProperties(uint32_t* property_count,
                                                                    VkLayerProperties* properties) {
    (void)properties;
    *property_count = 0U;
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL FakeEnumerateInstanceExtensionProperties(
        const char* layer_name, uint32_t* property_count, VkExtensionProperties* properties) {
    (void)layer_name;
    if (properties == nullptr) {
        *property_count = 1U;
        return VK_SUCCESS;
    }
    if (*property_count == 0U) {
        return VK_INCOMPLETE;
    }
    *property_count = 1U;
    std::memset(&properties[0], 0, sizeof(VkExtensionProperties));
    std::strncpy(properties[0].extensionName, kFakeExtensionName, VK_MAX_EXTENSION_NAME_SIZE - 1U);
    properties[0].specVersion = 2U;
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL FakeCreateInstance(const VkInstanceCreateInfo* create_info,
                                                  const VkAllocationCallbacks* allocator,
                                                  VkInstance* instance) {
    (void)allocator;
    if (create_info == nullptr || instance == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (create_info->pApplicationInfo != nullptr &&
        create_info->pApplicationInfo->apiVersion > VK_API_VERSION_1_0 &&
        g_last_negotiated_version.load() < 5U) {
        return VK_ERROR_INCOMPATIBLE_DRIVER;
    }
    auto* fake_instance = new FakeInstance{};
    set_loader_magic_value(fake_instance);
    *instance = reinterpret_cast<VkInstance>(fake_instance);
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL FakeDestroyInstance(VkInstance instance,
                                               const VkAllocationCallbacks* allocator) {
    (void)allocator;
    if (instance != VK_NULL_HANDLE) {
        g_destroyed_instance_count.fetch_add(1U);
        delete reinterpret_cast<FakeInstance*>(instance);
    }
}

VKAPI_ATTR VkResult VKAPI_CALL FakeEnumeratePhysicalDevices(VkInstance instance,
                                                            uint32_t* physical_device_count,
                                                            VkPhysicalDevice* physical_devices) {
    if (instance == VK_NULL_HANDLE || physical_device_count == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    set_loader_magic_value(&g_physical_device);
    if (physical_devices == nullptr) {
        *physical_device_count = 1U;
        return VK_SUCCESS;
    }
    if (*physical_device_count == 0U) {
        return VK_INCOMPLETE;
    }
    *physical_device_count = 1U;
    physical_devices[0] = reinterpret_cast<VkPhysicalDevice>(&g_physical_device);
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL FakeGetPhysicalDeviceProperties(VkPhysicalDevice physical_device,
                                                           VkPhysicalDeviceProperties* properties) {
    (void)physical_device;
    std::memset(properties, 0, sizeof(VkPhysicalDeviceProperties));
    properties->apiVersion = VK_API_VERSION_1_2;
    properties->driverVersion = 42U;
    properties->deviceType = VK_PHYSICAL_DEVICE_TYPE_CPU;
    std::strncpy(properties->deviceName, kFakeDeviceName, VK_MAX_PHYSICAL_DEVICE_NAME_SIZE - 1U);
}

VKAPI_ATTR void VKAPI_CALL FakeGetPhysicalDeviceQueueFamilyProperties(
        VkPhysicalDevice physical_device, uint32_t* queue_family_property_count,
        VkQueueFamilyProperties* queue_family_properties) {
    (void)physical_device;
    if (queue_family_properties == nullptr) {
        *queue_family_property_count = 1U;
        return;
    }
    if (*queue_family_property_count > 0U) {
        *queue_family_property_count = 1U;
        std::memset(&queue_family_properties[0], 0, sizeof(VkQueueFamilyProperties));
        queue_family_properties[0].queueFlags = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;
        queue_family_properties[0].queueCount = 1U;
        queue_family_properties[0].minImageTransferGranularity = {1U, 1U, 1U};
    }
}

VKAPI_ATTR void VKAPI_CALL FakeGetPhysicalDeviceMemoryProperties(
        VkPhysicalDevice physical_device, VkPhysicalDeviceMemoryProperties* memory_properties) {
    (void)physical_device;
    std::memset(memory_properties, 0, sizeof(VkPhysicalDeviceMemoryProperties));
}

VKAPI_ATTR VkResult VKAPI_CALL FakeEnumerateDeviceExtensionProperties(
        VkPhysicalDevice physical_device, const char* layer_name, uint32_t* property_count,
        VkExtensionProperties* properties) {
    (void)physical_device;
    (void)layer_name;
    (void)properties;
    *property_count = 0U;
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL FakeCreateDevice(VkPhysicalDevice physical_device,
                                                const VkDeviceCreateInfo* create_info,
                                                const VkAllocationCallbacks* allocator,
                                                VkDevice* device) {
    (void)physical_device;
    (void)create_info;
    (void)allocator;
    *device = VK_NULL_HANDLE;
    return VK_ERROR_INITIALIZATION_FAILED;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL FakeGetDeviceProcAddr(VkDevice device, const char* name) {
    (void)device;
    (void)name;
    return nullptr;
}

VKAPI_ATTR VkResult VKAPI_CALL FakeCreateRenderPass(VkDevice device,
                                                    const VkRenderPassCreateInfo* create_info,
                                                    const VkAllocationCallbacks* allocator,
                                                    VkRenderPass* render_pass) {
    (void)device;
    (void)create_info;
    (void)allocator;
    *render_pass = VK_NULL_HANDLE;
    return VK_ERROR_INITIALIZATION_FAILED;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL FakeGetInstanceProcAddr(VkInstance instance,
                                                                 const char* name);

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL FakeGetInstanceProcAddr(VkInstance instance,
                                                                 const char* name) {
    if (name == nullptr) {
        return nullptr;
    }
    const std::string_view fn_name(name);
    if (fn_name == "vkEnumerateInstanceVersion") {
        return reinterpret_cast<PFN_vkVoidFunction>(&FakeEnumerateInstanceVersion);
    }
    if (fn_name == "vkEnumerateInstanceLayerProperties") {
        return reinterpret_cast<PFN_vkVoidFunction>(&FakeEnumerateInstanceLayerProperties);
    }
    if (fn_name == "vkEnumerateInstanceExtensionProperties") {
        return reinterpret_cast<PFN_vkVoidFunction>(&FakeEnumerateInstanceExtensionProperties);
    }
    if (fn_name == "vkCreateInstance") {
        return reinterpret_cast<PFN_vkVoidFunction>(&FakeCreateInstance);
    }
    if (fn_name == "vkGetInstanceProcAddr") {
        return reinterpret_cast<PFN_vkVoidFunction>(&FakeGetInstanceProcAddr);
    }
    if (instance == VK_NULL_HANDLE) {
        return nullptr;
    }
    if (fn_name == "vkDestroyInstance") {
        return reinterpret_cast<PFN_vkVoidFunction>(&FakeDestroyInstance);
    }
    if (fn_name == "vkEnumeratePhysicalDevices") {
        return reinterpret_cast<PFN_vkVoidFunction>(&FakeEnumeratePhysicalDevices);
    }
    if (fn_name == "vkGetPhysicalDeviceProperties") {
        return reinterpret_cast<PFN_vkVoidFunction>(&FakeGetPhysicalDeviceProperties);
    }
    if (fn_name == "vkGetPhysicalDeviceQueueFamilyProperties") {
        return reinterpret_cast<PFN_vkVoidFunction>(&FakeGetPhysicalDeviceQueueFamilyProperties);
    }
    if (fn_name == "vkGetPhysicalDeviceMemoryProperties") {
        return reinterpret_cast<PFN_vkVoidFunction>(&FakeGetPhysicalDeviceMemoryProperties);
    }
    if (fn_name == "vkEnumerateDeviceExtensionProperties") {
        return reinterpret_cast<PFN_vkVoidFunction>(&FakeEnumerateDeviceExtensionProperties);
    }
    if (fn_name == "vkCreateDevice") {
        return reinterpret_cast<PFN_vkVoidFunction>(&FakeCreateDevice);
    }
    if (fn_name == "vkGetDeviceProcAddr") {
        return reinterpret_cast<PFN_vkVoidFunction>(&FakeGetDeviceProcAddr);
    }
    if (fn_name == "vkCreateRenderPass") {
        return reinterpret_cast<PFN_vkVoidFunction>(&FakeCreateRenderPass);
    }
    return nullptr;
}

}  // namespace

extern "C" {

// NOLINTBEGIN(readability-identifier-naming)
FAKE_ICD_EXPORT VKAPI_ATTR VkResult VKAPI_CALL
vk_icdNegotiateLoaderICDInterfaceVersion(uint32_t* p_version) {
    if (p_version == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    const auto forced_result = static_cast<VkResult>(g_negotiate_result.load());
    if (forced_result != VK_SUCCESS) {
        return forced_result;
    }
    if (*p_version > 5U) {
        *p_version = 5U;
    }
    g_last_negotiated_version.store(*p_version);
    return VK_SUCCESS;
}

FAKE_ICD_EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
vk_icdGetInstanceProcAddr(VkInstance instance, const char* p_name) {
    return FakeGetInstanceProcAddr(instance, p_name);
}
// NOLINTEND(readability-identifier-naming)

FAKE_ICD_EXPORT uint32_t FakeIcdGetLastNegotiatedVersion() {
    return g_last_negotiated_version.load();
}

FAKE_ICD_EXPORT uint32_t FakeIcdGetDestroyedInstanceCount() {
    return g_destroyed_instance_count.load();
}

FAKE_ICD_EXPORT void FakeIcdResetTestState(int32_t negotiate_result) {
    g_last_negotiated_version.store(0U);
    g_destroyed_instance_count.store(0U);
    g_negotiate_result.store(negotiate_result);
}

}  // extern "C"
