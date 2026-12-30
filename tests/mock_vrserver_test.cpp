// SteamVR 控制器冻结驱动 Mock Host 端到端集成测试。
// 在进程内模拟 vrserver.exe 的核心 OpenVR 驱动接口，加载 driver_controllerfreeze.dll
// 并通过真实命名管道 IPC 验证冻结、倒计时、Dashboard 放行/恢复、游玩空间变换保留、单手解冻
// 以及 IVRDriverInput 摇杆锁定防漂移（冻结联动与独立持续锁定）。

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "ipc_protocol.h"
#include "openvr_driver.h"

#if defined(__GNUC__) || defined(__clang__)
#define SCF_TEST_NOINLINE __attribute__((noinline))
#elif defined(_MSC_VER)
#define SCF_TEST_NOINLINE __declspec(noinline)
#else
#define SCF_TEST_NOINLINE
#endif

namespace {

using Clock = std::chrono::steady_clock;
using HmdDriverFactoryFn = void*(VR_CALLTYPE*)(const char* pInterfaceName, int* pReturnCode);

// 预设的模拟设备表
struct MockDeviceInfo {
    vr::TrackedDeviceIndex_t id;
    vr::ETrackedDeviceClass deviceClass;
    vr::ETrackedControllerRole role;
    const char* serial;
};

constexpr MockDeviceInfo kMockDevices[] = {
    {0, vr::TrackedDeviceClass_HMD, vr::TrackedControllerRole_Invalid, "VD-HMD-0"},
    {1, vr::TrackedDeviceClass_Controller, vr::TrackedControllerRole_LeftHand, "VD-CTRL-L"},
    {2, vr::TrackedDeviceClass_Controller, vr::TrackedControllerRole_RightHand, "VD-CTRL-R"},
    {3, vr::TrackedDeviceClass_GenericTracker, vr::TrackedControllerRole_Invalid, "DANGO-WAIST"},
};

constexpr vr::PropertyContainerHandle_t kPropertyContainerOffset = 100;

constexpr uint32_t kDeviceHmd = 0;
constexpr uint32_t kDeviceLeft = 1;
constexpr uint32_t kDeviceRight = 2;
constexpr uint32_t kDeviceTracker = 3;

constexpr double kPosEps = 1e-4;
constexpr double kStrictZero = 0.0;
constexpr float kInputEps = 1e-4f;

// ---------------------------------------------------------------------------
// 断言与日志工具
// ---------------------------------------------------------------------------

int g_failures = 0;

void LogInfo(const std::string& msg) {
    std::cout << "[INFO] " << msg << std::endl;
}

void LogPass(const std::string& msg) {
    std::cout << "[PASS] " << msg << std::endl;
}

void Fail(const char* expr, int line, const std::string& detail) {
    ++g_failures;
    std::cerr << "[FAIL] (line " << line << ") " << expr;
    if (!detail.empty()) {
        std::cerr << " | " << detail;
    }
    std::cerr << std::endl;
}

#define CHECK(expr, detail)                                   \
    do {                                                      \
        if (!(expr)) {                                        \
            Fail(#expr, __LINE__, (detail));                  \
            return false;                                     \
        }                                                     \
    } while (0)

#define CHECK_CONTINUE(expr, detail)                          \
    do {                                                      \
        if (!(expr)) {                                        \
            Fail(#expr, __LINE__, (detail));                  \
        }                                                     \
    } while (0)

bool Near(double a, double b, double eps = kPosEps) {
    return std::fabs(a - b) <= eps;
}

bool FloatNear(float a, float b, float eps = kInputEps) {
    return std::fabs(a - b) <= eps;
}

bool VecNear(const double a[3], const double b[3], double eps = kPosEps) {
    return Near(a[0], b[0], eps) && Near(a[1], b[1], eps) && Near(a[2], b[2], eps);
}

bool VecStrictZero(const double v[3]) {
    return v[0] == kStrictZero && v[1] == kStrictZero && v[2] == kStrictZero;
}

std::string FormatVec3(const double v[3]) {
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(4) << "{" << v[0] << ", " << v[1] << ", " << v[2] << "}";
    return oss.str();
}

const char* FreezeModeName(scf::ipc::FreezeMode mode) {
    switch (mode) {
        case scf::ipc::FreezeMode::Running:
            return "Running";
        case scf::ipc::FreezeMode::Countdown:
            return "Countdown";
        case scf::ipc::FreezeMode::Frozen:
            return "Frozen";
        case scf::ipc::FreezeMode::DashboardBypass:
            return "DashboardBypass";
        default:
            return "Unknown";
    }
}

const char* RoleName(scf::ipc::ControllerRole role) {
    switch (role) {
        case scf::ipc::ControllerRole::Unknown:
            return "Unknown";
        case scf::ipc::ControllerRole::Left:
            return "Left";
        case scf::ipc::ControllerRole::Right:
            return "Right";
        default:
            return "Invalid";
    }
}

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) {
        return {};
    }
    int size = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (size <= 0) {
        return {};
    }
    std::string out(static_cast<std::size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), out.data(), size, nullptr, nullptr);
    return out;
}

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) {
        return {};
    }
    int size = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    if (size <= 0) {
        return {};
    }
    std::wstring out(static_cast<std::size_t>(size), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), out.data(), size);
    return out;
}

std::wstring GetExeDirectory() {
    wchar_t buf[MAX_PATH * 4]{};
    DWORD len = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf)));
    if (len == 0 || len >= std::size(buf)) {
        return L".";
    }
    std::wstring path(buf, len);
    std::size_t pos = path.find_last_of(L"\\/");
    return (pos == std::wstring::npos) ? L"." : path.substr(0, pos);
}

bool FileExistsW(const std::wstring& path) {
    DWORD attr = GetFileAttributesW(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

std::wstring ResolveDriverDllPath(int argc, char* argv[]) {
    if (argc >= 2 && argv[1] != nullptr && argv[1][0] != '\0') {
        return Utf8ToWide(argv[1]);
    }
    std::wstring exeDir = GetExeDirectory();
    std::vector<std::wstring> candidates = {
        exeDir + L"\\driver_controllerfreeze.dll",
        exeDir + L"\\..\\driver\\driver_controllerfreeze.dll",
        L"..\\driver\\driver_controllerfreeze.dll",
        L"driver_controllerfreeze.dll",
    };
    for (const auto& c : candidates) {
        if (FileExistsW(c)) {
            return c;
        }
    }
    return candidates[1];
}

// ---------------------------------------------------------------------------
// Mock OpenVR 宿主接口（严格按 openvr_driver.h 纯虚函数声明顺序实现）
// ---------------------------------------------------------------------------

class MockDriverLog final : public vr::IVRDriverLog {
public:
    void Log(const char* pchLogMessage) override {
        if (pchLogMessage == nullptr) {
            return;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        // 去掉末尾换行避免空行刷屏
        std::string line(pchLogMessage);
        while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) {
            line.pop_back();
        }
        std::cout << "[DRIVER] " << line << std::endl;
    }

private:
    std::mutex mutex_;
};

class MockProperties final : public vr::IVRProperties {
public:
    vr::ETrackedPropertyError ReadPropertyBatch(
        vr::PropertyContainerHandle_t ulContainerHandle,
        vr::PropertyRead_t* pBatch,
        uint32_t unBatchEntryCount) override {
        if (pBatch == nullptr || unBatchEntryCount == 0) {
            return vr::TrackedProp_Success;
        }

        const MockDeviceInfo* device = FindDeviceByContainer(ulContainerHandle);
        if (device == nullptr) {
            for (uint32_t i = 0; i < unBatchEntryCount; ++i) {
                pBatch[i].unTag = 0;
                pBatch[i].unRequiredBufferSize = 0;
                pBatch[i].eError = vr::TrackedProp_InvalidDevice;
            }
            return vr::TrackedProp_InvalidDevice;
        }

        vr::ETrackedPropertyError firstError = vr::TrackedProp_Success;
        for (uint32_t i = 0; i < unBatchEntryCount; ++i) {
            auto& entry = pBatch[i];
            entry.unTag = 0;
            entry.unRequiredBufferSize = 0;
            entry.eError = vr::TrackedProp_UnknownProperty;

            switch (entry.prop) {
                case vr::Prop_DeviceClass_Int32: {
                    int32_t value = static_cast<int32_t>(device->deviceClass);
                    entry.unTag = vr::k_unInt32PropertyTag;
                    entry.unRequiredBufferSize = sizeof(int32_t);
                    if (entry.pvBuffer != nullptr && entry.unBufferSize >= sizeof(int32_t)) {
                        std::memcpy(entry.pvBuffer, &value, sizeof(value));
                        entry.eError = vr::TrackedProp_Success;
                    } else {
                        entry.eError = vr::TrackedProp_BufferTooSmall;
                    }
                    break;
                }
                case vr::Prop_ControllerRoleHint_Int32: {
                    if (device->deviceClass != vr::TrackedDeviceClass_Controller) {
                        entry.eError = vr::TrackedProp_UnknownProperty;
                        break;
                    }
                    int32_t value = static_cast<int32_t>(device->role);
                    entry.unTag = vr::k_unInt32PropertyTag;
                    entry.unRequiredBufferSize = sizeof(int32_t);
                    if (entry.pvBuffer != nullptr && entry.unBufferSize >= sizeof(int32_t)) {
                        std::memcpy(entry.pvBuffer, &value, sizeof(value));
                        entry.eError = vr::TrackedProp_Success;
                    } else {
                        entry.eError = vr::TrackedProp_BufferTooSmall;
                    }
                    break;
                }
                case vr::Prop_SerialNumber_String: {
                    std::size_t len = std::strlen(device->serial) + 1;
                    entry.unTag = vr::k_unStringPropertyTag;
                    entry.unRequiredBufferSize = static_cast<uint32_t>(len);
                    if (entry.pvBuffer != nullptr && entry.unBufferSize >= len) {
                        std::memcpy(entry.pvBuffer, device->serial, len);
                        entry.eError = vr::TrackedProp_Success;
                    } else {
                        entry.eError = vr::TrackedProp_BufferTooSmall;
                    }
                    break;
                }
                default:
                    entry.eError = vr::TrackedProp_UnknownProperty;
                    break;
            }

            if (firstError == vr::TrackedProp_Success && entry.eError != vr::TrackedProp_Success) {
                firstError = entry.eError;
            }
        }
        return firstError;
    }

    vr::ETrackedPropertyError WritePropertyBatch(
        vr::PropertyContainerHandle_t /*ulContainerHandle*/,
        vr::PropertyWrite_t* pBatch,
        uint32_t unBatchEntryCount) override {
        if (pBatch != nullptr) {
            for (uint32_t i = 0; i < unBatchEntryCount; ++i) {
                pBatch[i].eError = vr::TrackedProp_Success;
            }
        }
        return vr::TrackedProp_Success;
    }

    const char* GetPropErrorNameFromEnum(vr::ETrackedPropertyError error) override {
        switch (error) {
            case vr::TrackedProp_Success:
                return "TrackedProp_Success";
            case vr::TrackedProp_WrongDataType:
                return "TrackedProp_WrongDataType";
            case vr::TrackedProp_BufferTooSmall:
                return "TrackedProp_BufferTooSmall";
            case vr::TrackedProp_UnknownProperty:
                return "TrackedProp_UnknownProperty";
            case vr::TrackedProp_InvalidDevice:
                return "TrackedProp_InvalidDevice";
            default:
                return "TrackedProp_OtherError";
        }
    }

    vr::PropertyContainerHandle_t TrackedDeviceToPropertyContainer(vr::TrackedDeviceIndex_t nDevice) override {
        return static_cast<vr::PropertyContainerHandle_t>(nDevice) + kPropertyContainerOffset;
    }

private:
    static const MockDeviceInfo* FindDeviceByContainer(vr::PropertyContainerHandle_t handle) {
        if (handle < kPropertyContainerOffset) {
            return nullptr;
        }
        uint64_t id = handle - kPropertyContainerOffset;
        for (const auto& d : kMockDevices) {
            if (static_cast<uint64_t>(d.id) == id) {
                return &d;
            }
        }
        return nullptr;
    }
};

struct RecordedPose {
    vr::DriverPose_t pose{};
    uint64_t count = 0;
    uint32_t lastStructSize = 0;
};

class MockServerDriverHost final : public vr::IVRServerDriverHost {
public:
    // 1. TrackedDeviceAdded
    SCF_TEST_NOINLINE bool TrackedDeviceAdded(
        const char* pchDeviceSerialNumber,
        vr::ETrackedDeviceClass eDeviceClass,
        vr::ITrackedDeviceServerDriver* pDriver) override {
        std::lock_guard<std::mutex> lock(mutex_);
        ++addedCount_;
        addedSerials_.emplace_back(pchDeviceSerialNumber != nullptr ? pchDeviceSerialNumber : "");
        LogAddedLocked(pchDeviceSerialNumber, eDeviceClass, pDriver);
        return true;
    }

    // 2. TrackedDevicePoseUpdated
    SCF_TEST_NOINLINE void TrackedDevicePoseUpdated(
        uint32_t unWhichDevice,
        const vr::DriverPose_t& newPose,
        uint32_t unPoseStructSize) override {
        std::lock_guard<std::mutex> lock(mutex_);
        auto& rec = poses_[unWhichDevice];
        std::size_t copySize = std::min<std::size_t>(sizeof(vr::DriverPose_t), unPoseStructSize);
        rec.pose = {};
        std::memcpy(&rec.pose, &newPose, copySize);
        rec.lastStructSize = unPoseStructSize;
        ++rec.count;
    }

    // 3. VsyncEvent
    SCF_TEST_NOINLINE void VsyncEvent(double vsyncTimeOffsetSeconds) override {
        lastVsyncOffset_.store(vsyncTimeOffsetSeconds);
    }

    // 4. VendorSpecificEvent
    SCF_TEST_NOINLINE void VendorSpecificEvent(
        uint32_t unWhichDevice,
        vr::EVREventType eventType,
        const vr::VREvent_Data_t& /*eventData*/,
        double /*eventTimeOffset*/) override {
        std::lock_guard<std::mutex> lock(mutex_);
        lastVendorDevice_ = unWhichDevice;
        lastVendorEvent_ = eventType;
    }

    // 5. IsExiting
    SCF_TEST_NOINLINE bool IsExiting() override {
        return exiting_.load();
    }

    // 6. PollNextEvent
    SCF_TEST_NOINLINE bool PollNextEvent(vr::VREvent_t* pEvent, uint32_t uncbVREvent) override {
        if (pEvent != nullptr && uncbVREvent > 0) {
            std::memset(pEvent, 0, uncbVREvent);
        }
        return false;
    }

    // 7. GetRawTrackedDevicePoses
    SCF_TEST_NOINLINE void GetRawTrackedDevicePoses(
        float /*fPredictedSecondsFromNow*/,
        vr::TrackedDevicePose_t* pTrackedDevicePoseArray,
        uint32_t unTrackedDevicePoseArrayCount) override {
        if (pTrackedDevicePoseArray != nullptr && unTrackedDevicePoseArrayCount > 0) {
            std::memset(pTrackedDevicePoseArray, 0, sizeof(vr::TrackedDevicePose_t) * unTrackedDevicePoseArrayCount);
        }
    }

    // 8. RequestRestart
    SCF_TEST_NOINLINE void RequestRestart(
        const char* /*pchLocalizedReason*/,
        const char* /*pchExecutableToStart*/,
        const char* /*pchArguments*/,
        const char* /*pchWorkingDirectory*/) override {
        restartRequested_.store(true);
    }

    // 9. GetFrameTimings
    SCF_TEST_NOINLINE uint32_t GetFrameTimings(vr::Compositor_FrameTiming* /*pTiming*/, uint32_t /*nFrames*/) override {
        return 0;
    }

    // 10. SetDisplayEyeToHead
    SCF_TEST_NOINLINE void SetDisplayEyeToHead(
        uint32_t unWhichDevice,
        const vr::HmdMatrix34_t& /*eyeToHeadLeft*/,
        const vr::HmdMatrix34_t& /*eyeToHeadRight*/) override {
        lastDisplayDevice_.store(unWhichDevice);
    }

    // 11. SetDisplayProjectionRaw
    SCF_TEST_NOINLINE void SetDisplayProjectionRaw(
        uint32_t unWhichDevice,
        const vr::HmdRect2_t& /*eyeLeft*/,
        const vr::HmdRect2_t& /*eyeRight*/) override {
        lastDisplayDevice_.store(unWhichDevice);
    }

    // 12. SetRecommendedRenderTargetSize
    SCF_TEST_NOINLINE void SetRecommendedRenderTargetSize(
        uint32_t unWhichDevice,
        uint32_t nWidth,
        uint32_t nHeight) override {
        lastDisplayDevice_.store(unWhichDevice);
        lastRtWidth_.store(nWidth);
        lastRtHeight_.store(nHeight);
    }

    uint64_t GetAddedCount() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return addedCount_;
    }

    std::vector<std::string> GetAddedSerials() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return addedSerials_;
    }

    bool GetRecordedPose(uint32_t deviceId, RecordedPose& out) const {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = poses_.find(deviceId);
        if (it == poses_.end()) {
            return false;
        }
        out = it->second;
        return true;
    }

private:
    void LogAddedLocked(
        const char* serial,
        vr::ETrackedDeviceClass deviceClass,
        vr::ITrackedDeviceServerDriver* driver) {
        lastAddedClass_ = deviceClass;
        lastAddedDriver_ = driver;
        (void)serial;
    }

    mutable std::mutex mutex_;
    uint64_t addedCount_ = 0;
    std::vector<std::string> addedSerials_;
    vr::ETrackedDeviceClass lastAddedClass_ = vr::TrackedDeviceClass_Invalid;
    vr::ITrackedDeviceServerDriver* lastAddedDriver_ = nullptr;
    std::unordered_map<uint32_t, RecordedPose> poses_;
    uint32_t lastVendorDevice_ = 0;
    vr::EVREventType lastVendorEvent_ = vr::VREvent_None;
    std::atomic<double> lastVsyncOffset_{0.0};
    std::atomic<bool> exiting_{false};
    std::atomic<bool> restartRequested_{false};
    std::atomic<uint32_t> lastDisplayDevice_{0};
    std::atomic<uint32_t> lastRtWidth_{0};
    std::atomic<uint32_t> lastRtHeight_{0};
};

class MockSettings final : public vr::IVRSettings {
public:
    const char* GetSettingsErrorNameFromEnum(vr::EVRSettingsError) override { return "None"; }
    void SetBool(const char*, const char*, bool, vr::EVRSettingsError* peError = nullptr) override {
        if (peError) *peError = vr::VRSettingsError_None;
    }
    void SetInt32(const char*, const char*, int32_t, vr::EVRSettingsError* peError = nullptr) override {
        if (peError) *peError = vr::VRSettingsError_None;
    }
    void SetFloat(const char*, const char*, float, vr::EVRSettingsError* peError = nullptr) override {
        if (peError) *peError = vr::VRSettingsError_None;
    }
    void SetString(const char*, const char*, const char*, vr::EVRSettingsError* peError = nullptr) override {
        if (peError) *peError = vr::VRSettingsError_None;
    }
    bool GetBool(const char*, const char*, vr::EVRSettingsError* peError = nullptr) override {
        if (peError) *peError = vr::VRSettingsError_None;
        return false;
    }
    int32_t GetInt32(const char*, const char*, vr::EVRSettingsError* peError = nullptr) override {
        if (peError) *peError = vr::VRSettingsError_None;
        return 0;
    }
    float GetFloat(const char*, const char*, vr::EVRSettingsError* peError = nullptr) override {
        if (peError) *peError = vr::VRSettingsError_None;
        return 0.0f;
    }
    void GetString(const char*, const char*, char* pchValue, uint32_t unValueLen,
                   vr::EVRSettingsError* peError = nullptr) override {
        if (pchValue && unValueLen > 0) pchValue[0] = '\0';
        if (peError) *peError = vr::VRSettingsError_None;
    }
    void RemoveSection(const char*, vr::EVRSettingsError* peError = nullptr) override {
        if (peError) *peError = vr::VRSettingsError_None;
    }
    void RemoveKeyInSection(const char*, const char*, vr::EVRSettingsError* peError = nullptr) override {
        if (peError) *peError = vr::VRSettingsError_None;
    }
};

class MockDriverManager final : public vr::IVRDriverManager {
public:
    uint32_t GetDriverCount() const override { return 1; }
    uint32_t GetDriverName(vr::DriverId_t, char* pchValue, uint32_t unBufferSize) override {
        static constexpr char kName[] = "controllerfreeze";
        if (pchValue && unBufferSize >= sizeof(kName)) {
            std::memcpy(pchValue, kName, sizeof(kName));
        }
        return static_cast<uint32_t>(sizeof(kName));
    }
    vr::DriverHandle_t GetDriverHandle(const char*) override { return 1; }
    bool IsEnabled(vr::DriverId_t) const override { return true; }
};

class MockResources final : public vr::IVRResources {
public:
    uint32_t LoadSharedResource(const char*, char*, uint32_t) override { return 0; }
    uint32_t GetResourceFullPath(const char*, const char*, char* pchPathBuffer, uint32_t unBufferLen) override {
        if (pchPathBuffer && unBufferLen > 0) pchPathBuffer[0] = '\0';
        return 0;
    }
};

struct ScalarComponentRecord {
    vr::VRInputComponentHandle_t handle = 0;
    vr::PropertyContainerHandle_t container = 0;
    std::string name;
    float lastValue = 0.0f;
    uint64_t updateCount = 0;
};

// 严格按 openvr_driver.h 中 IVRDriverInput 的 11 个纯虚函数顺序实现
class MockDriverInput final : public vr::IVRDriverInput {
public:
    // 1. CreateBooleanComponent
    vr::EVRInputError CreateBooleanComponent(
        vr::PropertyContainerHandle_t /*ulContainer*/,
        const char* /*pchName*/,
        vr::VRInputComponentHandle_t* pHandle) override {
        if (pHandle == nullptr) {
            return vr::VRInputError_InvalidParam;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        *pHandle = nextHandle_++;
        return vr::VRInputError_None;
    }

    // 2. UpdateBooleanComponent
    vr::EVRInputError UpdateBooleanComponent(
        vr::VRInputComponentHandle_t /*ulComponent*/,
        bool /*bNewValue*/,
        double /*fTimeOffset*/) override {
        return vr::VRInputError_None;
    }

    // 3. CreateScalarComponent
    SCF_TEST_NOINLINE vr::EVRInputError CreateScalarComponent(
        vr::PropertyContainerHandle_t ulContainer,
        const char* pchName,
        vr::VRInputComponentHandle_t* pHandle,
        vr::EVRScalarType /*eType*/,
        vr::EVRScalarUnits /*eUnits*/) override {
        if (pHandle == nullptr) {
            return vr::VRInputError_InvalidParam;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        vr::VRInputComponentHandle_t handle = nextHandle_++;
        *pHandle = handle;
        ScalarComponentRecord rec{};
        rec.handle = handle;
        rec.container = ulContainer;
        rec.name = (pchName != nullptr) ? pchName : "";
        rec.lastValue = 0.0f;
        rec.updateCount = 0;
        scalars_[handle] = std::move(rec);
        return vr::VRInputError_None;
    }

    // 4. UpdateScalarComponent
    SCF_TEST_NOINLINE vr::EVRInputError UpdateScalarComponent(
        vr::VRInputComponentHandle_t ulComponent,
        float fNewValue,
        double /*fTimeOffset*/) override {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = scalars_.find(ulComponent);
        if (it == scalars_.end()) {
            return vr::VRInputError_InvalidHandle;
        }
        it->second.lastValue = fNewValue;
        ++it->second.updateCount;
        return vr::VRInputError_None;
    }

    // 5. CreateHapticComponent
    vr::EVRInputError CreateHapticComponent(
        vr::PropertyContainerHandle_t /*ulContainer*/,
        const char* /*pchName*/,
        vr::VRInputComponentHandle_t* pHandle) override {
        if (pHandle == nullptr) {
            return vr::VRInputError_InvalidParam;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        *pHandle = nextHandle_++;
        return vr::VRInputError_None;
    }

    // 6. CreateSkeletonComponent
    vr::EVRInputError CreateSkeletonComponent(
        vr::PropertyContainerHandle_t /*ulContainer*/,
        const char* /*pchName*/,
        const char* /*pchSkeletonPath*/,
        const char* /*pchBasePosePath*/,
        vr::EVRSkeletalTrackingLevel /*eSkeletalTrackingLevel*/,
        const vr::VRBoneTransform_t* /*pGripLimitTransforms*/,
        uint32_t /*unGripLimitTransformCount*/,
        vr::VRInputComponentHandle_t* pHandle) override {
        if (pHandle == nullptr) {
            return vr::VRInputError_InvalidParam;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        *pHandle = nextHandle_++;
        return vr::VRInputError_None;
    }

    // 7. UpdateSkeletonComponent
    vr::EVRInputError UpdateSkeletonComponent(
        vr::VRInputComponentHandle_t /*ulComponent*/,
        vr::EVRSkeletalMotionRange /*eMotionRange*/,
        const vr::VRBoneTransform_t* /*pTransforms*/,
        uint32_t /*unTransformCount*/) override {
        return vr::VRInputError_None;
    }

    // 8. CreatePoseComponent
    vr::EVRInputError CreatePoseComponent(
        vr::PropertyContainerHandle_t /*ulContainer*/,
        const char* /*pchName*/,
        vr::VRInputComponentHandle_t* pHandle) override {
        if (pHandle == nullptr) {
            return vr::VRInputError_InvalidParam;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        *pHandle = nextHandle_++;
        return vr::VRInputError_None;
    }

    // 9. UpdatePoseComponent
    vr::EVRInputError UpdatePoseComponent(
        vr::VRInputComponentHandle_t /*ulComponent*/,
        const vr::HmdMatrix34_t* /*pMatPoseOffset*/,
        double /*fTimeOffset*/) override {
        return vr::VRInputError_None;
    }

    // 10. CreateEyeTrackingComponent
    vr::EVRInputError CreateEyeTrackingComponent(
        vr::PropertyContainerHandle_t /*ulContainer*/,
        const char* /*pchName*/,
        vr::VRInputComponentHandle_t* pHandle) override {
        if (pHandle == nullptr) {
            return vr::VRInputError_InvalidParam;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        *pHandle = nextHandle_++;
        return vr::VRInputError_None;
    }

    // 11. UpdateEyeTrackingComponent
    vr::EVRInputError UpdateEyeTrackingComponent(
        vr::VRInputComponentHandle_t /*ulComponent*/,
        const vr::VREyeTrackingData_t* /*pEyeTrackingData*/,
        double /*fTimeOffset*/) override {
        return vr::VRInputError_None;
    }

    bool GetScalarComponent(vr::VRInputComponentHandle_t handle, ScalarComponentRecord& out) const {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = scalars_.find(handle);
        if (it == scalars_.end()) {
            return false;
        }
        out = it->second;
        return true;
    }

private:
    mutable std::mutex mutex_;
    vr::VRInputComponentHandle_t nextHandle_ = 1001;
    std::unordered_map<vr::VRInputComponentHandle_t, ScalarComponentRecord> scalars_;
};

class MockDriverContext final : public vr::IVRDriverContext {
public:
    MockDriverContext(
        vr::IVRServerDriverHost* host,
        vr::IVRProperties* props,
        vr::IVRDriverLog* log,
        vr::IVRSettings* settings,
        vr::IVRDriverManager* driverManager,
        vr::IVRResources* resources,
        vr::IVRDriverInput* input)
        : host_(host),
          props_(props),
          log_(log),
          settings_(settings),
          driverManager_(driverManager),
          resources_(resources),
          input_(input) {}

    void* GetGenericInterface(const char* pchInterfaceVersion, vr::EVRInitError* peError = nullptr) override {
        if (pchInterfaceVersion == nullptr) {
            if (peError != nullptr) {
                *peError = vr::VRInitError_Init_InterfaceNotFound;
            }
            return nullptr;
        }

        void* result = nullptr;
        if (std::strcmp(pchInterfaceVersion, vr::IVRServerDriverHost_Version) == 0) {
            result = host_;
        } else if (std::strcmp(pchInterfaceVersion, vr::IVRProperties_Version) == 0) {
            result = props_;
        } else if (std::strcmp(pchInterfaceVersion, vr::IVRDriverLog_Version) == 0) {
            result = log_;
        } else if (std::strcmp(pchInterfaceVersion, vr::IVRSettings_Version) == 0) {
            result = settings_;
        } else if (std::strcmp(pchInterfaceVersion, vr::IVRDriverManager_Version) == 0) {
            result = driverManager_;
        } else if (std::strcmp(pchInterfaceVersion, vr::IVRResources_Version) == 0) {
            result = resources_;
        } else if (std::strcmp(pchInterfaceVersion, "IVRDriverInput_005") == 0 ||
                   std::strcmp(pchInterfaceVersion, vr::IVRDriverInput_Version) == 0) {
            result = input_;
        }

        if (peError != nullptr) {
            *peError = (result != nullptr) ? vr::VRInitError_None : vr::VRInitError_Init_InterfaceNotFound;
        }
        return result;
    }

    vr::DriverHandle_t GetDriverHandle() override {
        return 1;
    }

private:
    vr::IVRServerDriverHost* host_;
    vr::IVRProperties* props_;
    vr::IVRDriverLog* log_;
    vr::IVRSettings* settings_;
    vr::IVRDriverManager* driverManager_;
    vr::IVRResources* resources_;
    vr::IVRDriverInput* input_;
};

// ---------------------------------------------------------------------------
// 通过基类虚表调用宿主函数（防止编译器去虚化绕过 vtable Hook）
// ---------------------------------------------------------------------------

SCF_TEST_NOINLINE bool CallHostDeviceAdded(
    vr::IVRServerDriverHost* host,
    const char* serial,
    vr::ETrackedDeviceClass deviceClass) {
    return host->TrackedDeviceAdded(serial, deviceClass, nullptr);
}

SCF_TEST_NOINLINE void CallHostPoseUpdated(
    vr::IVRServerDriverHost* host,
    uint32_t deviceId,
    const vr::DriverPose_t& pose) {
    host->TrackedDevicePoseUpdated(deviceId, pose, sizeof(vr::DriverPose_t));
}

SCF_TEST_NOINLINE vr::EVRInputError CallInputCreateScalar(
    vr::IVRDriverInput* input,
    vr::PropertyContainerHandle_t container,
    const char* name,
    vr::VRInputComponentHandle_t* handle,
    vr::EVRScalarType type,
    vr::EVRScalarUnits units) {
    return input->CreateScalarComponent(container, name, handle, type, units);
}

SCF_TEST_NOINLINE vr::EVRInputError CallInputUpdateScalar(
    vr::IVRDriverInput* input,
    vr::VRInputComponentHandle_t handle,
    float value,
    double timeOffset = 0.0) {
    return input->UpdateScalarComponent(handle, value, timeOffset);
}

// ---------------------------------------------------------------------------
// 命名管道 IPC 客户端工具
// ---------------------------------------------------------------------------

bool WriteAll(HANDLE pipe, const void* data, std::size_t size) {
    const auto* ptr = static_cast<const uint8_t*>(data);
    std::size_t total = 0;
    while (total < size) {
        DWORD written = 0;
        if (!WriteFile(pipe, ptr + total, static_cast<DWORD>(size - total), &written, nullptr) || written == 0) {
            return false;
        }
        total += written;
    }
    return true;
}

bool ReadAll(HANDLE pipe, void* data, std::size_t size) {
    auto* ptr = static_cast<uint8_t*>(data);
    std::size_t total = 0;
    while (total < size) {
        DWORD read = 0;
        if (!ReadFile(pipe, ptr + total, static_cast<DWORD>(size - total), &read, nullptr) || read == 0) {
            return false;
        }
        total += read;
    }
    return true;
}

bool SendIpcRequest(
    const scf::ipc::IpcRequest& req,
    scf::ipc::IpcResponse& resp,
    std::string& errorOut,
    int maxWaitMs = 2000) {
    auto deadline = Clock::now() + std::chrono::milliseconds(maxWaitMs);
    HANDLE pipe = INVALID_HANDLE_VALUE;
    DWORD lastErr = 0;

    while (Clock::now() <= deadline) {
        pipe = CreateFileW(
            scf::ipc::kIpcPipeName,
            GENERIC_READ | GENERIC_WRITE,
            0,
            nullptr,
            OPEN_EXISTING,
            0,
            nullptr);
        if (pipe != INVALID_HANDLE_VALUE) {
            break;
        }
        lastErr = GetLastError();
        if (lastErr == ERROR_PIPE_BUSY) {
            WaitNamedPipeW(scf::ipc::kIpcPipeName, 100);
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    }

    if (pipe == INVALID_HANDLE_VALUE) {
        errorOut = "连接命名管道失败，GetLastError=" + std::to_string(lastErr);
        return false;
    }

    bool ok = false;
    resp = {};
    if (!WriteAll(pipe, &req, sizeof(req))) {
        errorOut = "写入 IPC 请求失败，GetLastError=" + std::to_string(GetLastError());
    } else if (!ReadAll(pipe, &resp, sizeof(resp))) {
        errorOut = "读取 IPC 响应失败，GetLastError=" + std::to_string(GetLastError());
    } else if (resp.magic != scf::ipc::kIpcResponseMagic) {
        errorOut = "IPC 响应 magic 不匹配";
    } else if (resp.version != scf::ipc::kIpcProtocolVersion) {
        errorOut = "IPC 响应 version 不匹配";
    } else {
        ok = true;
    }

    CloseHandle(pipe);
    return ok;
}

scf::ipc::IpcRequest MakeRequest(scf::ipc::CommandType cmd) {
    scf::ipc::IpcRequest req{};
    req.magic = scf::ipc::kIpcRequestMagic;
    req.version = scf::ipc::kIpcProtocolVersion;
    req.command = cmd;
    req.targetHand = scf::ipc::TargetHand::Both;
    req.config = scf::ipc::MakeDefaultConfig();
    return req;
}

bool IpcGetStatus(scf::ipc::IpcResponse& resp, std::string& err, int maxWaitMs = 2000) {
    auto req = MakeRequest(scf::ipc::CommandType::GetStatus);
    return SendIpcRequest(req, resp, err, maxWaitMs);
}

bool IpcStartCountdown(scf::ipc::TargetHand hand, uint32_t delayMs, scf::ipc::IpcResponse& resp, std::string& err) {
    auto req = MakeRequest(scf::ipc::CommandType::StartCountdown);
    req.targetHand = hand;
    req.delayMs = delayMs;
    return SendIpcRequest(req, resp, err);
}

bool IpcSetDashboardState(bool visible, scf::ipc::IpcResponse& resp, std::string& err) {
    auto req = MakeRequest(scf::ipc::CommandType::SetDashboardState);
    req.dashboardVisible = visible ? 1 : 0;
    return SendIpcRequest(req, resp, err);
}

bool IpcUnfreeze(scf::ipc::TargetHand hand, scf::ipc::IpcResponse& resp, std::string& err) {
    auto req = MakeRequest(scf::ipc::CommandType::Unfreeze);
    req.targetHand = hand;
    return SendIpcRequest(req, resp, err);
}

bool IpcSetConfig(const scf::ipc::DriverConfig& config, scf::ipc::IpcResponse& resp, std::string& err) {
    auto req = MakeRequest(scf::ipc::CommandType::SetConfig);
    req.config = config;
    return SendIpcRequest(req, resp, err);
}

const scf::ipc::ControllerStatusInfo* FindControllerByRole(
    const scf::ipc::IpcResponse& resp,
    scf::ipc::ControllerRole role) {
    uint32_t count = std::min(resp.controllerCount, scf::ipc::kMaxTrackedControllers);
    for (uint32_t i = 0; i < count; ++i) {
        if (resp.controllers[i].role == role) {
            return &resp.controllers[i];
        }
    }
    return nullptr;
}

// ---------------------------------------------------------------------------
// 位姿构造与校验辅助
// ---------------------------------------------------------------------------

vr::DriverPose_t MakePose(
    double x,
    double y,
    double z,
    const double vel[3],
    const double angVel[3],
    const double acc[3] = nullptr,
    const double angAcc[3] = nullptr,
    const double worldFromDriver[3] = nullptr) {
    vr::DriverPose_t p{};
    p.poseTimeOffset = 0.0;
    p.qWorldFromDriverRotation = {1.0, 0.0, 0.0, 0.0};
    p.qDriverFromHeadRotation = {1.0, 0.0, 0.0, 0.0};
    p.qRotation = {1.0, 0.0, 0.0, 0.0};
    if (worldFromDriver != nullptr) {
        p.vecWorldFromDriverTranslation[0] = worldFromDriver[0];
        p.vecWorldFromDriverTranslation[1] = worldFromDriver[1];
        p.vecWorldFromDriverTranslation[2] = worldFromDriver[2];
    }
    p.vecPosition[0] = x;
    p.vecPosition[1] = y;
    p.vecPosition[2] = z;
    if (vel != nullptr) {
        std::memcpy(p.vecVelocity, vel, sizeof(double) * 3);
    }
    if (angVel != nullptr) {
        std::memcpy(p.vecAngularVelocity, angVel, sizeof(double) * 3);
    }
    if (acc != nullptr) {
        std::memcpy(p.vecAcceleration, acc, sizeof(double) * 3);
    }
    if (angAcc != nullptr) {
        std::memcpy(p.vecAngularAcceleration, angAcc, sizeof(double) * 3);
    }
    p.result = vr::TrackingResult_Running_OK;
    p.poseIsValid = true;
    p.willDriftInYaw = false;
    p.shouldApplyHeadModel = false;
    p.deviceIsConnected = true;
    return p;
}

void PushAllPoses(vr::IVRServerDriverHost* host, const vr::DriverPose_t& pose) {
    for (const auto& dev : kMockDevices) {
        CallHostPoseUpdated(host, dev.id, pose);
    }
}

bool VerifyFrozenPose(
    const RecordedPose& rec,
    const double expectedPos[3],
    const char* label) {
    CHECK(VecNear(rec.pose.vecPosition, expectedPos, 0.05),
          std::string(label) + " 位置未锁定在冻结坐标: expected=" + FormatVec3(expectedPos) +
              ", actual=" + FormatVec3(rec.pose.vecPosition));
    CHECK(VecStrictZero(rec.pose.vecVelocity),
          std::string(label) + " vecVelocity 未严格归零: " + FormatVec3(rec.pose.vecVelocity));
    CHECK(VecStrictZero(rec.pose.vecAngularVelocity),
          std::string(label) + " vecAngularVelocity 未严格归零: " + FormatVec3(rec.pose.vecAngularVelocity));
    CHECK(VecStrictZero(rec.pose.vecAcceleration),
          std::string(label) + " vecAcceleration 未严格归零: " + FormatVec3(rec.pose.vecAcceleration));
    CHECK(VecStrictZero(rec.pose.vecAngularAcceleration),
          std::string(label) + " vecAngularAcceleration 未严格归零: " + FormatVec3(rec.pose.vecAngularAcceleration));
    CHECK(rec.pose.poseIsValid, std::string(label) + " poseIsValid 必须为 true");
    CHECK(rec.pose.deviceIsConnected, std::string(label) + " deviceIsConnected 必须为 true");
    CHECK(rec.pose.result == vr::TrackingResult_Running_OK,
          std::string(label) + " result 必须为 TrackingResult_Running_OK，实际=" +
              std::to_string(static_cast<int>(rec.pose.result)));
    return true;
}

bool VerifyPassthroughPose(
    const RecordedPose& rec,
    const vr::DriverPose_t& expected,
    const char* label) {
    CHECK(VecNear(rec.pose.vecPosition, expected.vecPosition),
          std::string(label) + " 位置未原样透传: expected=" + FormatVec3(expected.vecPosition) +
              ", actual=" + FormatVec3(rec.pose.vecPosition));
    CHECK(VecNear(rec.pose.vecVelocity, expected.vecVelocity),
          std::string(label) + " 速度未原样透传: expected=" + FormatVec3(expected.vecVelocity) +
              ", actual=" + FormatVec3(rec.pose.vecVelocity));
    CHECK(VecNear(rec.pose.vecAngularVelocity, expected.vecAngularVelocity),
          std::string(label) + " 角速度未原样透传: expected=" + FormatVec3(expected.vecAngularVelocity) +
              ", actual=" + FormatVec3(rec.pose.vecAngularVelocity));
    return true;
}

bool VerifyScalarValue(
    const MockDriverInput& mockInput,
    vr::VRInputComponentHandle_t handle,
    float expected,
    const char* label,
    bool strictZero = false) {
    ScalarComponentRecord rec{};
    CHECK(mockInput.GetScalarComponent(handle, rec),
          std::string(label) + " 未找到标量组件记录, handle=" + std::to_string(handle));
    if (strictZero) {
        CHECK(rec.lastValue == 0.0f,
              std::string(label) + " 未严格归零: actual=" + std::to_string(rec.lastValue));
    } else {
        CHECK(FloatNear(rec.lastValue, expected),
              std::string(label) + " 值不匹配: expected=" + std::to_string(expected) +
                  ", actual=" + std::to_string(rec.lastValue));
    }
    return true;
}

void DumpControllers(const scf::ipc::IpcResponse& resp) {
    uint32_t count = std::min(resp.controllerCount, scf::ipc::kMaxTrackedControllers);
    std::ostringstream oss;
    oss << "controllerCount=" << resp.controllerCount
        << ", poseHookActive=" << static_cast<int>(resp.poseHookActive)
        << ", addedHookActive=" << static_cast<int>(resp.addedHookActive)
        << ", hookedHostVersion=" << resp.hookedHostVersion
        << ", inputHookActive=" << static_cast<int>(resp.inputHookActive)
        << ", hookedInputVersion=" << static_cast<int>(resp.hookedInputVersion)
        << ", trackedJoystickAxisCount=" << resp.trackedJoystickAxisCount
        << ", dashboardVisible=" << static_cast<int>(resp.dashboardVisible);
    for (uint32_t i = 0; i < count; ++i) {
        const auto& c = resp.controllers[i];
        oss << " | [id=" << c.deviceId
            << ", role=" << RoleName(c.role)
            << ", mode=" << FreezeModeName(c.mode)
            << ", rem=" << c.countdownRemainingMs << "ms"
            << ", valid=" << static_cast<int>(c.hasValidPose)
            << ", joyLock=" << static_cast<int>(c.joystickLocked)
            << ", joyAxes=" << static_cast<int>(c.joystickAxisCount)
            << ", serial=" << c.serial << "]";
    }
    LogInfo(oss.str());
}

// ---------------------------------------------------------------------------
// 主测试流程
// ---------------------------------------------------------------------------

bool RunEndToEndTest(const std::wstring& dllPath) {
    LogInfo("加载驱动 DLL: " + WideToUtf8(dllPath));

    MockDriverLog mockLog;
    MockProperties mockProps;
    MockServerDriverHost mockHost;
    MockSettings mockSettings;
    MockDriverManager mockDriverManager;
    MockResources mockResources;
    MockDriverInput mockInput;
    MockDriverContext mockContext(
        &mockHost, &mockProps, &mockLog, &mockSettings, &mockDriverManager, &mockResources, &mockInput);

    // 步骤 1：加载 DLL，获取 HmdDriverFactory 与 IServerTrackedDeviceProvider_004，执行 Init
    HMODULE dll = LoadLibraryW(dllPath.c_str());
    CHECK(dll != nullptr, "LoadLibraryW 失败，GetLastError=" + std::to_string(GetLastError()));

    struct DllGuard {
        HMODULE mod = nullptr;
        vr::IServerTrackedDeviceProvider* provider = nullptr;
        bool cleaned = false;
        ~DllGuard() {
            if (provider != nullptr && !cleaned) {
                provider->Cleanup();
            }
            if (mod != nullptr) {
                FreeLibrary(mod);
            }
        }
    } guard{dll, nullptr, false};

    auto factory = reinterpret_cast<HmdDriverFactoryFn>(GetProcAddress(dll, "HmdDriverFactory"));
    CHECK(factory != nullptr, "找不到导出函数 HmdDriverFactory");

    int returnCode = 0;
    void* rawProvider = factory(vr::IServerTrackedDeviceProvider_Version, &returnCode);
    CHECK(rawProvider != nullptr && returnCode == vr::VRInitError_None,
          "HmdDriverFactory 获取 " + std::string(vr::IServerTrackedDeviceProvider_Version) +
              " 失败，returnCode=" + std::to_string(returnCode));

    auto* provider = static_cast<vr::IServerTrackedDeviceProvider*>(rawProvider);
    guard.provider = provider;

    vr::EVRInitError initErr = provider->Init(&mockContext);
    CHECK(initErr == vr::VRInitError_None,
          "provider->Init 失败，EVRInitError=" + std::to_string(static_cast<int>(initErr)));
    LogPass("步骤 1: 驱动加载与 Init 成功");

    // 获取接口指针（用于后续经虚表调用宿主方法）
    auto* hostIface = static_cast<vr::IVRServerDriverHost*>(
        mockContext.GetGenericInterface(vr::IVRServerDriverHost_Version));
    CHECK(hostIface != nullptr, "无法从 MockDriverContext 获取 IVRServerDriverHost_006");

    auto* inputIface = static_cast<vr::IVRDriverInput*>(
        mockContext.GetGenericInterface("IVRDriverInput_005"));
    CHECK(inputIface != nullptr, "无法从 MockDriverContext 获取 IVRDriverInput_005");
    auto* inputIfaceV4 = static_cast<vr::IVRDriverInput*>(
        mockContext.GetGenericInterface(vr::IVRDriverInput_Version));
    CHECK(inputIfaceV4 == inputIface, "IVRDriverInput_004 与 IVRDriverInput_005 应指向同一宿主实例");

    // 步骤 2：模拟注册 4 个设备，验证被 Hook 的 TrackedDeviceAdded 与原函数都被调用
    for (const auto& dev : kMockDevices) {
        bool added = CallHostDeviceAdded(hostIface, dev.serial, dev.deviceClass);
        CHECK(added, std::string("TrackedDeviceAdded 返回 false: ") + dev.serial);
    }
    CHECK(mockHost.GetAddedCount() == 4,
          "原 TrackedDeviceAdded 调用次数不符，实际=" + std::to_string(mockHost.GetAddedCount()));
    provider->RunFrame();

    // 为左右手创建摇杆 X/Y（共 4 轴）与扳机（共 2 组件，用于验证绝不误锁）
    const vr::PropertyContainerHandle_t leftContainer = kDeviceLeft + kPropertyContainerOffset;
    const vr::PropertyContainerHandle_t rightContainer = kDeviceRight + kPropertyContainerOffset;
    vr::VRInputComponentHandle_t leftJoyX = 0;
    vr::VRInputComponentHandle_t leftJoyY = 0;
    vr::VRInputComponentHandle_t leftTrigger = 0;
    vr::VRInputComponentHandle_t rightJoyX = 0;
    vr::VRInputComponentHandle_t rightJoyY = 0;
    vr::VRInputComponentHandle_t rightTrigger = 0;

    CHECK(CallInputCreateScalar(inputIface, leftContainer, "/input/joystick/x", &leftJoyX,
                                vr::VRScalarType_Absolute, vr::VRScalarUnits_NormalizedTwoSided) ==
              vr::VRInputError_None && leftJoyX != 0,
          "创建左手 /input/joystick/x 失败");
    CHECK(CallInputCreateScalar(inputIface, leftContainer, "/input/joystick/y", &leftJoyY,
                                vr::VRScalarType_Absolute, vr::VRScalarUnits_NormalizedTwoSided) ==
              vr::VRInputError_None && leftJoyY != 0,
          "创建左手 /input/joystick/y 失败");
    CHECK(CallInputCreateScalar(inputIface, leftContainer, "/input/trigger/value", &leftTrigger,
                                vr::VRScalarType_Absolute, vr::VRScalarUnits_NormalizedOneSided) ==
              vr::VRInputError_None && leftTrigger != 0,
          "创建左手 /input/trigger/value 失败");
    CHECK(CallInputCreateScalar(inputIface, rightContainer, "/input/joystick/x", &rightJoyX,
                                vr::VRScalarType_Absolute, vr::VRScalarUnits_NormalizedTwoSided) ==
              vr::VRInputError_None && rightJoyX != 0,
          "创建右手 /input/joystick/x 失败");
    CHECK(CallInputCreateScalar(inputIface, rightContainer, "/input/joystick/y", &rightJoyY,
                                vr::VRScalarType_Absolute, vr::VRScalarUnits_NormalizedTwoSided) ==
              vr::VRInputError_None && rightJoyY != 0,
          "创建右手 /input/joystick/y 失败");
    CHECK(CallInputCreateScalar(inputIface, rightContainer, "/input/trigger/value", &rightTrigger,
                                vr::VRScalarType_Absolute, vr::VRScalarUnits_NormalizedOneSided) ==
              vr::VRInputError_None && rightTrigger != 0,
          "创建右手 /input/trigger/value 失败");
    LogPass("步骤 2: 4 个模拟设备注册、RunFrame 及 6 个标量输入组件创建完成");

    // 步骤 3：通过命名管道查询 GetStatus（检查 Pose 与 Input Hook 生效）
    scf::ipc::IpcResponse statusResp{};
    std::string ipcErr;
    CHECK(IpcGetStatus(statusResp, ipcErr, 3000), "步骤 3 GetStatus 失败: " + ipcErr);
    DumpControllers(statusResp);
    CHECK(statusResp.ok == 1, std::string("GetStatus ok != 1，message=") + statusResp.message);
    CHECK(statusResp.poseHookActive == 1, "poseHookActive 必须为 1");
    CHECK(statusResp.hookedHostVersion == 6,
          "hookedHostVersion 必须为 6，实际=" + std::to_string(statusResp.hookedHostVersion));
    CHECK(statusResp.inputHookActive == 1, "inputHookActive 必须为 1");
    CHECK(statusResp.hookedInputVersion >= 4,
          "hookedInputVersion 必须 >= 4，实际=" + std::to_string(statusResp.hookedInputVersion));
    CHECK(statusResp.trackedJoystickAxisCount == 4,
          "trackedJoystickAxisCount 必须为 4，实际=" + std::to_string(statusResp.trackedJoystickAxisCount));
    const uint32_t resumeDelayMs = statusResp.config.dashboardResumeDelayMs;

    // 步骤 4：推送初始移动位姿与未冻结输入，验证全部原样透传
    const double initVel[3] = {1.5, -0.5, 0.2};
    const double initAngVel[3] = {0.8, 0.3, -0.4};
    vr::DriverPose_t poseInit = MakePose(0.25, 1.10, -0.30, initVel, initAngVel);
    PushAllPoses(hostIface, poseInit);

    for (const auto& dev : kMockDevices) {
        RecordedPose rec{};
        CHECK(mockHost.GetRecordedPose(dev.id, rec),
              std::string("未收到设备位姿: ") + dev.serial);
        CHECK(VerifyPassthroughPose(rec, poseInit, dev.serial), "");
    }

    CHECK(CallInputUpdateScalar(inputIface, leftJoyX, 0.35f) == vr::VRInputError_None, "上报左手 JoyX 失败");
    CHECK(CallInputUpdateScalar(inputIface, leftJoyY, -0.25f) == vr::VRInputError_None, "上报左手 JoyY 失败");
    CHECK(CallInputUpdateScalar(inputIface, rightJoyX, -0.40f) == vr::VRInputError_None, "上报右手 JoyX 失败");
    CHECK(CallInputUpdateScalar(inputIface, rightJoyY, 0.30f) == vr::VRInputError_None, "上报右手 JoyY 失败");
    CHECK(CallInputUpdateScalar(inputIface, leftTrigger, 0.80f) == vr::VRInputError_None, "上报左手 Trigger 失败");
    CHECK(CallInputUpdateScalar(inputIface, rightTrigger, 0.80f) == vr::VRInputError_None, "上报右手 Trigger 失败");

    CHECK(VerifyScalarValue(mockInput, leftJoyX, 0.35f, "LeftJoyX(Unfrozen)"), "");
    CHECK(VerifyScalarValue(mockInput, leftJoyY, -0.25f, "LeftJoyY(Unfrozen)"), "");
    CHECK(VerifyScalarValue(mockInput, rightJoyX, -0.40f, "RightJoyX(Unfrozen)"), "");
    CHECK(VerifyScalarValue(mockInput, rightJoyY, 0.30f, "RightJoyY(Unfrozen)"), "");
    CHECK(VerifyScalarValue(mockInput, leftTrigger, 0.80f, "LeftTrigger(Unfrozen)"), "");
    CHECK(VerifyScalarValue(mockInput, rightTrigger, 0.80f, "RightTrigger(Unfrozen)"), "");
    LogPass("步骤 4: 未冻结状态下 4 个设备位姿及摇杆/扳机输入均原样透传");

    // 确认左右两个控制器均已识别（兼容在 TrackedDeviceAdded 或首次 PoseUpdated 时识别的实现）
    CHECK(IpcGetStatus(statusResp, ipcErr), "确认控制器识别时 GetStatus 失败: " + ipcErr);
    DumpControllers(statusResp);
    CHECK(statusResp.ok == 1, "GetStatus ok != 1");
    const auto* leftInfo = FindControllerByRole(statusResp, scf::ipc::ControllerRole::Left);
    const auto* rightInfo = FindControllerByRole(statusResp, scf::ipc::ControllerRole::Right);
    CHECK(leftInfo != nullptr && rightInfo != nullptr,
          "未能识别出左右两个控制器，controllerCount=" + std::to_string(statusResp.controllerCount));
    CHECK(leftInfo->deviceId == kDeviceLeft && rightInfo->deviceId == kDeviceRight,
          "控制器 deviceId 与预期不符");
    CHECK(leftInfo->joystickAxisCount == 2 && rightInfo->joystickAxisCount == 2,
          "左右手 joystickAxisCount 必须均为 2");
    CHECK(leftInfo->joystickLocked == 0 && rightInfo->joystickLocked == 0,
          "未冻结阶段左右手 joystickLocked 必须均为 0");
    LogPass("步骤 3: IPC GetStatus 校验通过，Pose/Input Hook 生效，左右手各捕获 2 个摇杆轴");

    // 步骤 5：StartCountdown(Both, 250ms)
    CHECK(statusResp.config.lockJoystickWhenFrozen == 1, "默认配置 lockJoystickWhenFrozen 应为 1");
    CHECK(IpcStartCountdown(scf::ipc::TargetHand::Both, 250, statusResp, ipcErr),
          "StartCountdown 失败: " + ipcErr);
    CHECK(statusResp.ok == 1, std::string("StartCountdown ok != 1，message=") + statusResp.message);

    // 5a: 立即推送位置 A，此时仍在倒计时，必须正常透传
    const double velA[3] = {0.4, 0.1, -0.2};
    const double angVelA[3] = {0.2, -0.1, 0.3};
    vr::DriverPose_t poseA = MakePose(1.0, 1.2, -0.4, velA, angVelA);
    PushAllPoses(hostIface, poseA);
    for (const auto& dev : kMockDevices) {
        RecordedPose rec{};
        CHECK(mockHost.GetRecordedPose(dev.id, rec), "位置 A 未收到设备位姿");
        CHECK(VerifyPassthroughPose(rec, poseA, dev.serial), "");
    }
    CHECK(IpcGetStatus(statusResp, ipcErr), "倒计时期间 GetStatus 失败: " + ipcErr);
    leftInfo = FindControllerByRole(statusResp, scf::ipc::ControllerRole::Left);
    rightInfo = FindControllerByRole(statusResp, scf::ipc::ControllerRole::Right);
    CHECK(leftInfo != nullptr && rightInfo != nullptr, "倒计时期间丢失控制器状态");
    CHECK(leftInfo->mode == scf::ipc::FreezeMode::Countdown &&
              rightInfo->mode == scf::ipc::FreezeMode::Countdown,
          "StartCountdown 后双手应处于 Countdown 模式");

    // 5b: 等待 300ms+ 并持续 RunFrame + 推送冻结瞬间位置 B
    const double frozenPosB[3] = {2.0, 1.3, -0.5};
    const double velB[3] = {0.1, 0.05, -0.05};
    const double angVelB[3] = {0.05, -0.05, 0.02};
    vr::DriverPose_t poseB = MakePose(frozenPosB[0], frozenPosB[1], frozenPosB[2], velB, angVelB);

    auto waitEnd = Clock::now() + std::chrono::milliseconds(320);
    while (Clock::now() < waitEnd) {
        provider->RunFrame();
        PushAllPoses(hostIface, poseB);
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    provider->RunFrame();
    PushAllPoses(hostIface, poseB);

    CHECK(IpcGetStatus(statusResp, ipcErr), "冻结后 GetStatus 失败: " + ipcErr);
    DumpControllers(statusResp);
    leftInfo = FindControllerByRole(statusResp, scf::ipc::ControllerRole::Left);
    rightInfo = FindControllerByRole(statusResp, scf::ipc::ControllerRole::Right);
    CHECK(leftInfo != nullptr && rightInfo != nullptr, "冻结后丢失控制器状态");
    CHECK(leftInfo->mode == scf::ipc::FreezeMode::Frozen &&
              rightInfo->mode == scf::ipc::FreezeMode::Frozen,
          "倒计时结束后双手应进入 Frozen 模式");
    CHECK(leftInfo->joystickLocked == 1 && rightInfo->joystickLocked == 1,
          "冻结后默认 lockJoystickWhenFrozen=1，双手 joystickLocked 应均为 1");

    // 硬件尚未发送任何新输入事件前，验证驱动已主动推送归零刹停脉冲
    CHECK(VerifyScalarValue(mockInput, leftJoyX, 0.0f, "LeftJoyX(AutoZeroPulse)", true), "");
    CHECK(VerifyScalarValue(mockInput, leftJoyY, 0.0f, "LeftJoyY(AutoZeroPulse)", true), "");
    CHECK(VerifyScalarValue(mockInput, rightJoyX, 0.0f, "RightJoyX(AutoZeroPulse)", true), "");
    CHECK(VerifyScalarValue(mockInput, rightJoyY, 0.0f, "RightJoyY(AutoZeroPulse)", true), "");

    // 5c: 推送大幅移动的新位姿 C（含非零速度/角速度/加速度/角加速度）以及摇杆漂移 0.45f / 扳机 0.90f
    const double velC[3] = {2.0, -1.0, 0.5};
    const double angVelC[3] = {1.0, -0.5, 0.3};
    const double accC[3] = {0.5, 0.2, -0.1};
    const double angAccC[3] = {0.4, -0.2, 0.1};
    vr::DriverPose_t poseC = MakePose(9.0, 3.0, -4.0, velC, angVelC, accC, angAccC);
    PushAllPoses(hostIface, poseC);

    CHECK(CallInputUpdateScalar(inputIface, leftJoyX, 0.45f) == vr::VRInputError_None, "上报冻结期左手 JoyX 漂移失败");
    CHECK(CallInputUpdateScalar(inputIface, leftJoyY, 0.45f) == vr::VRInputError_None, "上报冻结期左手 JoyY 漂移失败");
    CHECK(CallInputUpdateScalar(inputIface, rightJoyX, 0.45f) == vr::VRInputError_None, "上报冻结期右手 JoyX 漂移失败");
    CHECK(CallInputUpdateScalar(inputIface, rightJoyY, 0.45f) == vr::VRInputError_None, "上报冻结期右手 JoyY 漂移失败");
    CHECK(CallInputUpdateScalar(inputIface, leftTrigger, 0.90f) == vr::VRInputError_None, "上报冻结期左手 Trigger 失败");
    CHECK(CallInputUpdateScalar(inputIface, rightTrigger, 0.90f) == vr::VRInputError_None, "上报冻结期右手 Trigger 失败");

    RecordedPose recHmd{}, recLeft{}, recRight{}, recTracker{};
    CHECK(mockHost.GetRecordedPose(kDeviceHmd, recHmd), "HMD 无位姿记录");
    CHECK(mockHost.GetRecordedPose(kDeviceLeft, recLeft), "Left 无位姿记录");
    CHECK(mockHost.GetRecordedPose(kDeviceRight, recRight), "Right 无位姿记录");
    CHECK(mockHost.GetRecordedPose(kDeviceTracker, recTracker), "Tracker 无位姿记录");

    CHECK(VerifyPassthroughPose(recHmd, poseC, "HMD(C)"), "");
    CHECK(VerifyPassthroughPose(recTracker, poseC, "Tracker(C)"), "");
    CHECK(VerifyFrozenPose(recLeft, frozenPosB, "Left(Frozen@B)"), "");
    CHECK(VerifyFrozenPose(recRight, frozenPosB, "Right(Frozen@B)"), "");

    CHECK(VerifyScalarValue(mockInput, leftJoyX, 0.0f, "LeftJoyX(FrozenDriftBlocked)", true), "");
    CHECK(VerifyScalarValue(mockInput, leftJoyY, 0.0f, "LeftJoyY(FrozenDriftBlocked)", true), "");
    CHECK(VerifyScalarValue(mockInput, rightJoyX, 0.0f, "RightJoyX(FrozenDriftBlocked)", true), "");
    CHECK(VerifyScalarValue(mockInput, rightJoyY, 0.0f, "RightJoyY(FrozenDriftBlocked)", true), "");
    CHECK(VerifyScalarValue(mockInput, leftTrigger, 0.90f, "LeftTrigger(FrozenPassthrough)"), "");
    CHECK(VerifyScalarValue(mockInput, rightTrigger, 0.90f, "RightTrigger(FrozenPassthrough)"), "");
    LogPass("步骤 5: 倒计时冻结成功，主动归零并屏蔽 0.45 摇杆漂移，扳机 0.90 正常透传");

    // 步骤 6：Dashboard 打开 -> 临时放行透传 D 及摇杆 0.60f
    CHECK(IpcSetDashboardState(true, statusResp, ipcErr), "SetDashboardState(true) 失败: " + ipcErr);
    CHECK(statusResp.ok == 1, "SetDashboardState(true) ok != 1");

    const double velD[3] = {0.9, -0.3, 0.2};
    const double angVelD[3] = {0.4, 0.2, -0.1};
    vr::DriverPose_t poseD = MakePose(5.0, 1.8, -1.2, velD, angVelD);
    PushAllPoses(hostIface, poseD);

    CHECK(CallInputUpdateScalar(inputIface, leftJoyX, 0.60f) == vr::VRInputError_None, "Dashboard 打开上报 LeftJoyX 失败");
    CHECK(CallInputUpdateScalar(inputIface, leftJoyY, 0.60f) == vr::VRInputError_None, "Dashboard 打开上报 LeftJoyY 失败");
    CHECK(CallInputUpdateScalar(inputIface, rightJoyX, 0.60f) == vr::VRInputError_None, "Dashboard 打开上报 RightJoyX 失败");
    CHECK(CallInputUpdateScalar(inputIface, rightJoyY, 0.60f) == vr::VRInputError_None, "Dashboard 打开上报 RightJoyY 失败");

    CHECK(mockHost.GetRecordedPose(kDeviceLeft, recLeft), "DashboardBypass Left 无位姿");
    CHECK(mockHost.GetRecordedPose(kDeviceRight, recRight), "DashboardBypass Right 无位姿");
    CHECK(VerifyPassthroughPose(recLeft, poseD, "Left(DashboardBypass@D)"), "");
    CHECK(VerifyPassthroughPose(recRight, poseD, "Right(DashboardBypass@D)"), "");
    CHECK(VerifyScalarValue(mockInput, leftJoyX, 0.60f, "LeftJoyX(DashboardBypass)"), "");
    CHECK(VerifyScalarValue(mockInput, leftJoyY, 0.60f, "LeftJoyY(DashboardBypass)"), "");
    CHECK(VerifyScalarValue(mockInput, rightJoyX, 0.60f, "RightJoyX(DashboardBypass)"), "");
    CHECK(VerifyScalarValue(mockInput, rightJoyY, 0.60f, "RightJoyY(DashboardBypass)"), "");

    CHECK(IpcGetStatus(statusResp, ipcErr), "Dashboard 打开期间 GetStatus 失败: " + ipcErr);
    DumpControllers(statusResp);
    leftInfo = FindControllerByRole(statusResp, scf::ipc::ControllerRole::Left);
    rightInfo = FindControllerByRole(statusResp, scf::ipc::ControllerRole::Right);
    CHECK(leftInfo != nullptr && rightInfo != nullptr, "Dashboard 打开期间丢失控制器状态");
    CHECK(leftInfo->mode == scf::ipc::FreezeMode::DashboardBypass &&
              rightInfo->mode == scf::ipc::FreezeMode::DashboardBypass,
          "Dashboard 打开期间双手应为 DashboardBypass 模式");
    LogPass("步骤 6: Dashboard 打开临时放行位姿与摇杆(0.60)验证通过");

    // 步骤 7：Dashboard 关闭 -> 等待超过 dashboardResumeDelayMs，应自动恢复冻结并再次锁零摇杆
    CHECK(IpcSetDashboardState(false, statusResp, ipcErr), "SetDashboardState(false) 失败: " + ipcErr);
    CHECK(statusResp.ok == 1, "SetDashboardState(false) ok != 1");

    uint32_t waitMs = std::max<uint32_t>(250u, resumeDelayMs + 100u);
    LogInfo("等待 Dashboard 关闭恢复延时: " + std::to_string(waitMs) +
            "ms (配置 dashboardResumeDelayMs=" + std::to_string(resumeDelayMs) + "ms)");
    auto resumeEnd = Clock::now() + std::chrono::milliseconds(waitMs);
    while (Clock::now() < resumeEnd) {
        provider->RunFrame();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    provider->RunFrame();

    // 未发送新输入前，确认驱动已再次自动推送归零脉冲
    CHECK(VerifyScalarValue(mockInput, leftJoyX, 0.0f, "LeftJoyX(ResumeAutoZero)", true), "");
    CHECK(VerifyScalarValue(mockInput, leftJoyY, 0.0f, "LeftJoyY(ResumeAutoZero)", true), "");
    CHECK(VerifyScalarValue(mockInput, rightJoyX, 0.0f, "RightJoyX(ResumeAutoZero)", true), "");
    CHECK(VerifyScalarValue(mockInput, rightJoyY, 0.0f, "RightJoyY(ResumeAutoZero)", true), "");

    const double velE[3] = {1.1, 0.4, -0.6};
    const double angVelE[3] = {-0.5, 0.6, 0.2};
    const double accE[3] = {0.3, -0.2, 0.1};
    const double angAccE[3] = {-0.1, 0.2, -0.3};
    vr::DriverPose_t poseE = MakePose(7.0, 2.2, -2.5, velE, angVelE, accE, angAccE);
    PushAllPoses(hostIface, poseE);

    // 后续漂移 0.50f 仍应被严格拦截为 0.0f
    CHECK(CallInputUpdateScalar(inputIface, leftJoyX, 0.50f) == vr::VRInputError_None, "恢复冻结后上报 LeftJoyX 漂移失败");
    CHECK(CallInputUpdateScalar(inputIface, leftJoyY, 0.50f) == vr::VRInputError_None, "恢复冻结后上报 LeftJoyY 漂移失败");
    CHECK(CallInputUpdateScalar(inputIface, rightJoyX, 0.50f) == vr::VRInputError_None, "恢复冻结后上报 RightJoyX 漂移失败");
    CHECK(CallInputUpdateScalar(inputIface, rightJoyY, 0.50f) == vr::VRInputError_None, "恢复冻结后上报 RightJoyY 漂移失败");

    CHECK(mockHost.GetRecordedPose(kDeviceLeft, recLeft), "恢复冻结后 Left 无位姿");
    CHECK(mockHost.GetRecordedPose(kDeviceRight, recRight), "恢复冻结后 Right 无位姿");
    CHECK(VerifyFrozenPose(recLeft, frozenPosB, "Left(ResumedFrozen@B)"), "");
    CHECK(VerifyFrozenPose(recRight, frozenPosB, "Right(ResumedFrozen@B)"), "");
    CHECK(VerifyScalarValue(mockInput, leftJoyX, 0.0f, "LeftJoyX(ResumeDriftBlocked)", true), "");
    CHECK(VerifyScalarValue(mockInput, leftJoyY, 0.0f, "LeftJoyY(ResumeDriftBlocked)", true), "");
    CHECK(VerifyScalarValue(mockInput, rightJoyX, 0.0f, "RightJoyX(ResumeDriftBlocked)", true), "");
    CHECK(VerifyScalarValue(mockInput, rightJoyY, 0.0f, "RightJoyY(ResumeDriftBlocked)", true), "");

    CHECK(IpcGetStatus(statusResp, ipcErr), "恢复冻结后 GetStatus 失败: " + ipcErr);
    leftInfo = FindControllerByRole(statusResp, scf::ipc::ControllerRole::Left);
    rightInfo = FindControllerByRole(statusResp, scf::ipc::ControllerRole::Right);
    CHECK(leftInfo != nullptr && rightInfo != nullptr, "恢复冻结后丢失控制器状态");
    CHECK(leftInfo->mode == scf::ipc::FreezeMode::Frozen &&
              rightInfo->mode == scf::ipc::FreezeMode::Frozen,
          "Dashboard 关闭延时后双手应恢复 Frozen 模式");
    CHECK(leftInfo->joystickLocked == 1 && rightInfo->joystickLocked == 1,
          "Dashboard 关闭延时后双手 joystickLocked 应恢复为 1");
    LogPass("步骤 7: Dashboard 关闭后自动恢复冻结回 B、摇杆再次锁零并屏蔽 0.50 漂移");

    // 步骤 8：测试 preservePlayspaceTransform（Space Drag 偏移透传）
    const double worldOffset[3] = {10.0, 20.0, 30.0};
    vr::DriverPose_t poseOffset = MakePose(12.0, 4.0, -3.0, velE, angVelE, accE, angAccE, worldOffset);
    PushAllPoses(hostIface, poseOffset);

    CHECK(mockHost.GetRecordedPose(kDeviceLeft, recLeft), "Playspace 偏移测试 Left 无位姿");
    CHECK(mockHost.GetRecordedPose(kDeviceRight, recRight), "Playspace 偏移测试 Right 无位姿");
    CHECK(VecNear(recLeft.pose.vecWorldFromDriverTranslation, worldOffset),
          "Left 未保留 vecWorldFromDriverTranslation: expected=" + FormatVec3(worldOffset) +
              ", actual=" + FormatVec3(recLeft.pose.vecWorldFromDriverTranslation));
    CHECK(VecNear(recRight.pose.vecWorldFromDriverTranslation, worldOffset),
          "Right 未保留 vecWorldFromDriverTranslation: expected=" + FormatVec3(worldOffset) +
              ", actual=" + FormatVec3(recRight.pose.vecWorldFromDriverTranslation));
    CHECK(VerifyFrozenPose(recLeft, frozenPosB, "Left(FrozenWithPlayspace)"), "");
    CHECK(VerifyFrozenPose(recRight, frozenPosB, "Right(FrozenWithPlayspace)"), "");
    LogPass("步骤 8: preservePlayspaceTransform 保留游玩空间偏移验证通过");

    // 步骤 9：单手解冻 Left -> Left 位姿与摇杆恢复实时，Right 仍冻结且摇杆锁 0.0f
    CHECK(IpcUnfreeze(scf::ipc::TargetHand::Left, statusResp, ipcErr), "Unfreeze(Left) 失败: " + ipcErr);
    CHECK(statusResp.ok == 1, "Unfreeze(Left) ok != 1");

    const double velF[3] = {0.7, -0.4, 0.3};
    const double angVelF[3] = {0.3, -0.2, 0.1};
    vr::DriverPose_t poseF = MakePose(11.0, 2.5, -1.8, velF, angVelF);
    PushAllPoses(hostIface, poseF);

    CHECK(CallInputUpdateScalar(inputIface, leftJoyX, 0.38f) == vr::VRInputError_None, "单手解冻上报 LeftJoyX 失败");
    CHECK(CallInputUpdateScalar(inputIface, leftJoyY, -0.22f) == vr::VRInputError_None, "单手解冻上报 LeftJoyY 失败");
    CHECK(CallInputUpdateScalar(inputIface, rightJoyX, 0.48f) == vr::VRInputError_None, "单手解冻上报 RightJoyX 失败");
    CHECK(CallInputUpdateScalar(inputIface, rightJoyY, -0.32f) == vr::VRInputError_None, "单手解冻上报 RightJoyY 失败");

    CHECK(mockHost.GetRecordedPose(kDeviceLeft, recLeft), "单手解冻后 Left 无位姿");
    CHECK(mockHost.GetRecordedPose(kDeviceRight, recRight), "单手解冻后 Right 无位姿");
    CHECK(VerifyPassthroughPose(recLeft, poseF, "Left(Unfrozen@F)"), "");
    CHECK(VerifyFrozenPose(recRight, frozenPosB, "Right(StillFrozen@B)"), "");
    CHECK(VerifyScalarValue(mockInput, leftJoyX, 0.38f, "LeftJoyX(Unfrozen)"), "");
    CHECK(VerifyScalarValue(mockInput, leftJoyY, -0.22f, "LeftJoyY(Unfrozen)"), "");
    CHECK(VerifyScalarValue(mockInput, rightJoyX, 0.0f, "RightJoyX(StillLocked)", true), "");
    CHECK(VerifyScalarValue(mockInput, rightJoyY, 0.0f, "RightJoyY(StillLocked)", true), "");

    CHECK(IpcGetStatus(statusResp, ipcErr), "单手解冻后 GetStatus 失败: " + ipcErr);
    leftInfo = FindControllerByRole(statusResp, scf::ipc::ControllerRole::Left);
    rightInfo = FindControllerByRole(statusResp, scf::ipc::ControllerRole::Right);
    CHECK(leftInfo != nullptr && rightInfo != nullptr, "单手解冻后丢失控制器状态");
    CHECK(leftInfo->joystickLocked == 0 && rightInfo->joystickLocked == 1,
          "单手解冻 Left 后应为 Left joystickLocked=0, Right joystickLocked=1");
    LogPass("步骤 9: 单手解冻 Left 验证通过，左手位姿/摇杆恢复，Right 仍冻结锁零");

    // 步骤 10：双手解冻 Both -> 双手位姿与摇杆全部恢复实时
    CHECK(IpcUnfreeze(scf::ipc::TargetHand::Both, statusResp, ipcErr), "Unfreeze(Both) 失败: " + ipcErr);
    CHECK(statusResp.ok == 1, "Unfreeze(Both) ok != 1");

    const double velG[3] = {-0.6, 0.8, 0.2};
    const double angVelG[3] = {0.1, 0.5, -0.3};
    vr::DriverPose_t poseG = MakePose(13.0, 1.9, -0.9, velG, angVelG);
    PushAllPoses(hostIface, poseG);

    CHECK(CallInputUpdateScalar(inputIface, leftJoyX, 0.25f) == vr::VRInputError_None, "双手解冻上报 LeftJoyX 失败");
    CHECK(CallInputUpdateScalar(inputIface, leftJoyY, -0.15f) == vr::VRInputError_None, "双手解冻上报 LeftJoyY 失败");
    CHECK(CallInputUpdateScalar(inputIface, rightJoyX, -0.35f) == vr::VRInputError_None, "双手解冻上报 RightJoyX 失败");
    CHECK(CallInputUpdateScalar(inputIface, rightJoyY, 0.20f) == vr::VRInputError_None, "双手解冻上报 RightJoyY 失败");

    CHECK(mockHost.GetRecordedPose(kDeviceLeft, recLeft), "双手解冻后 Left 无位姿");
    CHECK(mockHost.GetRecordedPose(kDeviceRight, recRight), "双手解冻后 Right 无位姿");
    CHECK(VerifyPassthroughPose(recLeft, poseG, "Left(BothUnfrozen@G)"), "");
    CHECK(VerifyPassthroughPose(recRight, poseG, "Right(BothUnfrozen@G)"), "");
    CHECK(VerifyScalarValue(mockInput, leftJoyX, 0.25f, "LeftJoyX(BothUnfrozen)"), "");
    CHECK(VerifyScalarValue(mockInput, leftJoyY, -0.15f, "LeftJoyY(BothUnfrozen)"), "");
    CHECK(VerifyScalarValue(mockInput, rightJoyX, -0.35f, "RightJoyX(BothUnfrozen)"), "");
    CHECK(VerifyScalarValue(mockInput, rightJoyY, 0.20f, "RightJoyY(BothUnfrozen)"), "");

    CHECK(IpcGetStatus(statusResp, ipcErr), "双手解冻后 GetStatus 失败: " + ipcErr);
    leftInfo = FindControllerByRole(statusResp, scf::ipc::ControllerRole::Left);
    rightInfo = FindControllerByRole(statusResp, scf::ipc::ControllerRole::Right);
    CHECK(leftInfo != nullptr && rightInfo != nullptr, "双手解冻后丢失控制器状态");
    CHECK(leftInfo->joystickLocked == 0 && rightInfo->joystickLocked == 0,
          "双手解冻后左右手 joystickLocked 应均为 0");
    LogPass("步骤 10: 双手全部解冻验证通过，位姿与摇杆均恢复实时透传");

    // 步骤 11：独立持续锁定摇杆测试（手柄不冻结也防漂移）
    CHECK(CallInputUpdateScalar(inputIface, leftJoyX, 0.55f) == vr::VRInputError_None, "独立锁定前预推 LeftJoyX 失败");
    CHECK(CallInputUpdateScalar(inputIface, leftJoyY, 0.55f) == vr::VRInputError_None, "独立锁定前预推 LeftJoyY 失败");
    CHECK(VerifyScalarValue(mockInput, leftJoyX, 0.55f, "LeftJoyX(PreAlwaysLock)"), "");
    CHECK(VerifyScalarValue(mockInput, leftJoyY, 0.55f, "LeftJoyY(PreAlwaysLock)"), "");

    scf::ipc::DriverConfig alwaysLockCfg = scf::ipc::MakeDefaultConfig();
    alwaysLockCfg.lockJoystickAlways = 1;
    alwaysLockCfg.joystickLockTarget = static_cast<uint8_t>(scf::ipc::TargetHand::Left);
    CHECK(IpcSetConfig(alwaysLockCfg, statusResp, ipcErr), "SetConfig(lockJoystickAlways=1, Left) 失败: " + ipcErr);
    CHECK(statusResp.ok == 1, std::string("SetConfig ok != 1，message=") + statusResp.message);

    // 确认开启瞬间左手摇杆已被主动归零，且仅锁定左手、右手未锁、双手位姿均未冻结
    CHECK(VerifyScalarValue(mockInput, leftJoyX, 0.0f, "LeftJoyX(AlwaysLockImmediateZero)", true), "");
    CHECK(VerifyScalarValue(mockInput, leftJoyY, 0.0f, "LeftJoyY(AlwaysLockImmediateZero)", true), "");

    CHECK(IpcGetStatus(statusResp, ipcErr), "独立锁摇杆后 GetStatus 失败: " + ipcErr);
    DumpControllers(statusResp);
    leftInfo = FindControllerByRole(statusResp, scf::ipc::ControllerRole::Left);
    rightInfo = FindControllerByRole(statusResp, scf::ipc::ControllerRole::Right);
    CHECK(leftInfo != nullptr && rightInfo != nullptr, "独立锁摇杆后丢失控制器状态");
    CHECK(leftInfo->mode == scf::ipc::FreezeMode::Running &&
              rightInfo->mode == scf::ipc::FreezeMode::Running,
          "独立锁摇杆模式下双手位姿应保持 Running（未冻结）");
    CHECK(leftInfo->joystickLocked == 1 && rightInfo->joystickLocked == 0,
          "独立锁摇杆目标为 Left 时应为 Left joystickLocked=1, Right joystickLocked=0");

    // 推送后续漂移 0.55f、左手扳机 0.75f 及新移动位姿 H
    CHECK(CallInputUpdateScalar(inputIface, leftJoyX, 0.55f) == vr::VRInputError_None, "独立锁摇杆上报 LeftJoyX 漂移失败");
    CHECK(CallInputUpdateScalar(inputIface, leftJoyY, 0.55f) == vr::VRInputError_None, "独立锁摇杆上报 LeftJoyY 漂移失败");
    CHECK(CallInputUpdateScalar(inputIface, rightJoyX, 0.55f) == vr::VRInputError_None, "独立锁摇杆上报 RightJoyX 失败");
    CHECK(CallInputUpdateScalar(inputIface, rightJoyY, 0.55f) == vr::VRInputError_None, "独立锁摇杆上报 RightJoyY 失败");
    CHECK(CallInputUpdateScalar(inputIface, leftTrigger, 0.75f) == vr::VRInputError_None, "独立锁摇杆上报 LeftTrigger 失败");

    const double velH[3] = {0.3, -0.2, 0.4};
    const double angVelH[3] = {-0.2, 0.1, 0.3};
    vr::DriverPose_t poseH = MakePose(15.0, 2.8, -1.5, velH, angVelH);
    PushAllPoses(hostIface, poseH);

    CHECK(VerifyScalarValue(mockInput, leftJoyX, 0.0f, "LeftJoyX(AlwaysLockDriftBlocked)", true), "");
    CHECK(VerifyScalarValue(mockInput, leftJoyY, 0.0f, "LeftJoyY(AlwaysLockDriftBlocked)", true), "");
    CHECK(VerifyScalarValue(mockInput, rightJoyX, 0.55f, "RightJoyX(AlwaysLockOtherHandPassthrough)"), "");
    CHECK(VerifyScalarValue(mockInput, rightJoyY, 0.55f, "RightJoyY(AlwaysLockOtherHandPassthrough)"), "");
    CHECK(VerifyScalarValue(mockInput, leftTrigger, 0.75f, "LeftTrigger(AlwaysLockPassthrough)"), "");
    CHECK(mockHost.GetRecordedPose(kDeviceLeft, recLeft), "独立锁摇杆测试 Left 无位姿");
    CHECK(VerifyPassthroughPose(recLeft, poseH, "Left(AlwaysLockPoseNotFrozen@H)"), "");

    // 恢复默认配置
    scf::ipc::DriverConfig defaultCfg = scf::ipc::MakeDefaultConfig();
    CHECK(IpcSetConfig(defaultCfg, statusResp, ipcErr), "恢复默认配置 SetConfig 失败: " + ipcErr);
    LogPass("步骤 11: 独立持续锁定左手摇杆防漂移验证通过（左手主动归零、右手/扳机/左手位姿不受影响）");

    // 步骤 12：Cleanup 与 FreeLibrary 干净退出
    provider->Cleanup();
    guard.cleaned = true;
    FreeLibrary(dll);
    guard.mod = nullptr;
    LogPass("步骤 12: Cleanup 与 FreeLibrary 干净退出");

    return true;
}

}  // namespace

int main(int argc, char* argv[]) {
    SetConsoleOutputCP(CP_UTF8);
    std::wstring dllPath = ResolveDriverDllPath(argc, argv);

    LogInfo("=== SteamVRControllerFreeze Mock VRServer 端到端集成测试 ===");
    bool passed = RunEndToEndTest(dllPath);
    if (!passed || g_failures > 0) {
        std::cerr << "=== 测试失败 (failures=" << g_failures << ") ===" << std::endl;
        return 1;
    }

    std::cout << "=== 全部 12 项端到端测试通过 ===" << std::endl;
    return 0;
}
