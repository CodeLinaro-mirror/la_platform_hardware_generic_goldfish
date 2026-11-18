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

#include "goldfish/gvk/system_meta_loader.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "absl/base/log_severity.h"
#include "absl/log/scoped_mock_log.h"

#include "android/base/bazel_info.h"
#include "android/base/system.h"
#include "goldfish/file/file.h"
#include "goldfish/file/file_atomic.h"
#include "goldfish/gvk/instance_dispatch.h"
#include "goldfish/os/dynamic_library.h"

namespace goldfish::gvk {
namespace {

using ::testing::_;
using ::testing::AllOf;
using ::testing::HasSubstr;
using GetCountFn = uint32_t (*)();
using ResetStateFn = void (*)(int32_t);

std::filesystem::path GetFakeIcdPath() {
    const std::string rlocation =
            android::base::System::GetEnvironmentVariable("GVK_FAKE_ICD_RLOCATION");
    if (rlocation.empty()) {
        return {};
    }
    return std::filesystem::path(android::base::Bazel::RunfilesPath(rlocation));
}

TEST(SystemMetaLoaderTest, LoadsFakeIcdDirectlyAndCreatesInstance) {
    const std::filesystem::path icd_path = GetFakeIcdPath();
    ASSERT_TRUE(android::base::file::exists(icd_path)) << icd_path;

    os::DynamicLibrary probe_lib(icd_path);
    ASSERT_TRUE(probe_lib.ok());
    const auto reset_fn = reinterpret_cast<ResetStateFn>(probe_lib["FakeIcdResetTestState"]);
    const auto negotiated_fn =
            reinterpret_cast<GetCountFn>(probe_lib["FakeIcdGetLastNegotiatedVersion"]);
    const auto destroyed_fn =
            reinterpret_cast<GetCountFn>(probe_lib["FakeIcdGetDestroyedInstanceCount"]);
    ASSERT_NE(reset_fn, nullptr);
    ASSERT_NE(negotiated_fn, nullptr);
    ASSERT_NE(destroyed_fn, nullptr);
    reset_fn(VK_SUCCESS);

    // Fake ICD must not export standard loader entry points directly.
    EXPECT_EQ(probe_lib["vkCreateInstance"], nullptr);
    EXPECT_EQ(probe_lib["vkGetInstanceProcAddr"], nullptr);

    const IMetaLoader::Ptr loader = SystemMetaLoader::getFromIcd(icd_path);
    ASSERT_NE(loader, nullptr);
    EXPECT_EQ(negotiated_fn(), 5U);
    EXPECT_EQ(loader->enumerateInstanceVersion(), VK_API_VERSION_1_2);
    EXPECT_TRUE(loader->enumerateInstanceLayerProperties().empty());

    const std::vector<VkExtensionProperties> exts =
            loader->enumerateInstanceExtensionProperties(nullptr);
    ASSERT_EQ(exts.size(), 1U);
    EXPECT_STREQ(exts[0].extensionName, "VK_KHR_get_physical_device_properties2");

    InstanceDispatch::Ptr instance =
            InstanceDispatch::create(loader, VK_API_VERSION_1_1, "gvk_icd_test");
    ASSERT_NE(instance, nullptr);

    uint32_t device_count = 0U;
    ASSERT_EQ(instance->enumeratePhysicalDevices(&device_count, nullptr), VK_SUCCESS);
    ASSERT_EQ(device_count, 1U);
    std::vector<VkPhysicalDevice> devices(device_count);
    ASSERT_EQ(instance->enumeratePhysicalDevices(&device_count, devices.data()), VK_SUCCESS);

    const VkPhysicalDeviceProperties props = instance->getPhysicalDeviceProperties(devices[0]);
    EXPECT_STREQ(props.deviceName, "FakeDirectIcdGpu");
    EXPECT_EQ(props.driverVersion, 42U);

    EXPECT_EQ(destroyed_fn(), 0U);
    instance.reset();
    EXPECT_EQ(destroyed_fn(), 1U);
}

TEST(SystemMetaLoaderTest, LoadsFromJsonManifestInNonAsciiDirectory) {
#ifdef _WIN32
    // os::DynamicLibrary loads via LoadLibraryA(path.string().c_str()), which
    // requires an active UTF-8 code page; some Windows Server 2019 CI bots
    // ignore the <activeCodePage>UTF-8</activeCodePage> manifest.
    if (!android::base::System::IsUtf8CodePage()) {
        GTEST_SKIP() << "Requires active UTF-8 code page for LoadLibraryA non-ASCII paths";
    }
#endif
    const std::filesystem::path icd_path = GetFakeIcdPath();
    ASSERT_TRUE(android::base::file::exists(icd_path)) << icd_path;

    const std::filesystem::path unicode_dir =
            std::filesystem::path(testing::TempDir()) / "gvk_icd_测试_🚀_é";
    (void)android::base::file::rm_recursive(unicode_dir);
    ASSERT_TRUE(android::base::file::mkdir_recursive(unicode_dir, 0755U).ok());

    const std::string unicode_lib_name = "icd_测试_🚀_é" + icd_path.extension().string();
    const std::filesystem::path copied_lib = unicode_dir / unicode_lib_name;
    ASSERT_TRUE(android::base::file::cp_file(icd_path, copied_lib, /*overwrite=*/true).ok());

    os::DynamicLibrary probe_lib(copied_lib);
    ASSERT_TRUE(probe_lib.ok());
    const auto reset_fn = reinterpret_cast<ResetStateFn>(probe_lib["FakeIcdResetTestState"]);
    ASSERT_NE(reset_fn, nullptr);
    reset_fn(VK_SUCCESS);

    const std::filesystem::path manifest_path = unicode_dir / "fake_icd.json";
    const std::string manifest_json =
            "{\n"
            "  \"file_format_version\": \"1.0.1\",\n"
            "  \"ICD\": {\n"
            "    \"library_path\": \"./" +
            unicode_lib_name +
            "\",\n"
            "    \"api_version\": \"1.2.0\"\n"
            "  }\n"
            "}\n";
    ASSERT_TRUE(android::base::file::CreatePrivateFileExclusive(manifest_path, manifest_json).ok());

    IMetaLoader::Ptr loader = SystemMetaLoader::getFromIcd(manifest_path);
    ASSERT_NE(loader, nullptr);

    InstanceDispatch::Ptr instance =
            InstanceDispatch::create(loader, VK_API_VERSION_1_1, "gvk_manifest_test");
    ASSERT_NE(instance, nullptr);

    uint32_t device_count = 0U;
    ASSERT_EQ(instance->enumeratePhysicalDevices(&device_count, nullptr), VK_SUCCESS);
    EXPECT_EQ(device_count, 1U);

    instance.reset();
    loader.reset();
    probe_lib = os::DynamicLibrary();
    (void)android::base::file::rm_recursive(unicode_dir);
}

TEST(SystemMetaLoaderTest, ReturnsNullOnInvalidIcdOrFailedNegotiation) {
    const std::filesystem::path temp_dir =
            std::filesystem::path(testing::TempDir()) / "gvk_icd_invalid";
    (void)android::base::file::rm_recursive(temp_dir);
    ASSERT_TRUE(android::base::file::mkdir_recursive(temp_dir, 0755).ok());

    {
        absl::ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
        EXPECT_CALL(log, Log(absl::LogSeverity::kWarning, _,
                             AllOf(HasSubstr("path is empty"),
                                   HasSubstr("Vulkan ICD shared library or .json manifest"))))
                .Times(1);
        log.StartCapturingLogs();
        EXPECT_EQ(SystemMetaLoader::getFromIcd({}), nullptr);
    }

    const std::filesystem::path missing_dll = temp_dir / "missing.dll";
    {
        absl::ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
        EXPECT_CALL(log, Log(absl::LogSeverity::kWarning, _,
                             AllOf(HasSubstr(missing_dll.string()),
                                   HasSubstr("Failed to load Vulkan ICD library"),
                                   HasSubstr("target architecture"))))
                .Times(1);
        log.StartCapturingLogs();
        EXPECT_EQ(SystemMetaLoader::getFromIcd(missing_dll), nullptr);
    }

    const std::filesystem::path missing_json = temp_dir / "missing_icd.json";
    {
        absl::ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
        EXPECT_CALL(log,
                    Log(absl::LogSeverity::kWarning, _,
                        AllOf(HasSubstr(missing_json.string()), HasSubstr("file does not exist"),
                              HasSubstr("read permissions"))))
                .Times(1);
        log.StartCapturingLogs();
        EXPECT_EQ(SystemMetaLoader::getFromIcd(missing_json), nullptr);
    }

    const std::filesystem::path bad_json = temp_dir / "bad_icd.json";
    ASSERT_TRUE(android::base::file::CreatePrivateFileExclusive(bad_json, "{ not valid json").ok());
    {
        absl::ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
        EXPECT_CALL(log, Log(absl::LogSeverity::kWarning, _,
                             AllOf(HasSubstr(bad_json.string()), HasSubstr("Malformed JSON"),
                                   HasSubstr(R"({"ICD": {"library_path":)"))))
                .Times(1);
        log.StartCapturingLogs();
        EXPECT_EQ(SystemMetaLoader::getFromIcd(bad_json), nullptr);
    }

    const std::filesystem::path wrong_type_json = temp_dir / "wrong_type_icd.json";
    ASSERT_TRUE(android::base::file::CreatePrivateFileExclusive(wrong_type_json,
                                                                R"({"ICD": {"library_path": 123}})")
                        .ok());
    {
        absl::ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
        EXPECT_CALL(log, Log(absl::LogSeverity::kWarning, _,
                             AllOf(HasSubstr(wrong_type_json.string()),
                                   HasSubstr("expected a JSON string, got number"),
                                   HasSubstr(R"({"ICD": {"library_path":)"))))
                .Times(1);
        log.StartCapturingLogs();
        EXPECT_EQ(SystemMetaLoader::getFromIcd(wrong_type_json), nullptr);
    }

    const std::filesystem::path icd_path = GetFakeIcdPath();
    ASSERT_TRUE(android::base::file::exists(icd_path));
    {
        os::DynamicLibrary probe_lib(icd_path);
        ASSERT_TRUE(probe_lib.ok());
        const auto reset_fn = reinterpret_cast<ResetStateFn>(probe_lib["FakeIcdResetTestState"]);
        ASSERT_NE(reset_fn, nullptr);
        reset_fn(VK_ERROR_INCOMPATIBLE_DRIVER);

        absl::ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
        EXPECT_CALL(log, Log(absl::LogSeverity::kError, _, _)).Times(0);
        EXPECT_CALL(log,
                    Log(absl::LogSeverity::kWarning, _,
                        AllOf(HasSubstr(icd_path.string()), HasSubstr("requested=5, returned=5"),
                              HasSubstr("VK_ERROR_INCOMPATIBLE_DRIVER"),
                              HasSubstr("Khronos loader-ICD interface"))))
                .Times(1);
        log.StartCapturingLogs();
        EXPECT_EQ(SystemMetaLoader::getFromIcd(icd_path), nullptr);
        reset_fn(VK_SUCCESS);
    }

    (void)android::base::file::rm_recursive(temp_dir);
}

}  // namespace
}  // namespace goldfish::gvk
