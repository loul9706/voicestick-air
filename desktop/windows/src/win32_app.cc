#include "win32_app.h"
#include "agent_bridge.h"
#include "ui_theme.h"
#include "device_history.h"

#include "asr_client_win.h"
#include "ble_central_win.h"
#include "http_server.h"
#include "log.h"
#include "resource.h"
#include "version.h"
#include "release_update.h"
#include "wifi_dialog.h"

#include <CommDlg.h>
#include <Shellapi.h>
#include <bcrypt.h>
#include <winsparkle.h>
#include <winrt/base.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <thread>

namespace voicestick {

namespace {

constexpr UINT kTrayCallbackMessage = WM_APP + 1;
constexpr UINT kUiDispatchMessage = WM_APP + 2;
constexpr UINT kTrayIconId = 1;
constexpr UINT_PTR kFirmwareReminderTimer = 1;
constexpr UINT_PTR kFirmwareCheckTimer = 2;
constexpr UINT_PTR kButtonGestureTimer = 3;
constexpr UINT kMenuRestore = 1001;
constexpr UINT kMenuSettings = 1002;
constexpr UINT kMenuQuit = 1005;
constexpr UINT kMenuPairScan = 1006;
constexpr UINT kMenuCheckAppUpdates = 1008;
constexpr UINT kMenuAutoEnter = 1011;
/* Confirmation durations occupy 1014..1021 (kMenuConfirmationBase + 8 options);
 * anything in that span is swallowed by the confirmation branch, so keep these
 * well clear of it. */
constexpr UINT kMenuAddSwitchApp = 1030;
constexpr UINT kMenuClearSwitchApps = 1031;
constexpr UINT kMenuRemoveSwitchAppBase = 1032;
constexpr UINT kMenuRemoveSwitchAppEnd = 1131;
constexpr UINT kMenuOutputFocusedApp = 1012;
constexpr UINT kMenuOutputSubtitle = 1013;
constexpr UINT kMenuConfirmationBase = 1014;
constexpr UINT kMenuForgetBase = 2100;
constexpr UINT kMenuForgetEnd = 2199;
constexpr UINT kMenuUpdateFirmwareBase = 2200;
constexpr UINT kMenuUpdateFirmwareEnd = 2299;
constexpr UINT kMenuThemeColorBase = 2300;
constexpr UINT kMenuThemeColorEnd = 2899;
constexpr UINT kMenuOverlayPositionBase = 2900;
constexpr UINT kMenuOverlayPositionEnd = 3399;
constexpr UINT kMenuTranslationBase = 3400;
constexpr UINT kMenuTranslationEnd = 5799;
constexpr UINT kMenuCheckFirmwareBase = 5800;
constexpr UINT kMenuCheckFirmwareEnd = 5899;
constexpr UINT kMenuLocalFirmwareUpdateBase = 5900;
constexpr UINT kMenuLocalFirmwareUpdateEnd = 5999;
constexpr UINT kMenuWifiSetupBase = 6000;
constexpr UINT kMenuWifiSetupEnd = 6099;
constexpr UINT kMenuWifiFirmwareUpdateBase = 6100;
constexpr UINT kMenuWifiFirmwareUpdateEnd = 6199;
constexpr UINT kMenuOptionsPerDevice = 6;
constexpr UINT kMenuTranslationsPerDevice = 24;

#ifndef VOICESTICK_APPCAST_URL
#define VOICESTICK_APPCAST_URL "https://78.github.io/voicestick/appcast.xml"
#endif

constexpr wchar_t kWebFlasherUrl[] = L"https://78.github.io/voicestick/#flash";

/* Friendly label for a whitelist entry: the exe's file name (without .exe),
 * or the window title for entries captured through the title fallback. */
std::wstring SwitchAppDisplayName(const std::string& path) {
    std::wstring wide;
    if (!path.empty()) {
        const int need = MultiByteToWideChar(CP_UTF8, 0, path.c_str(),
                                             static_cast<int>(path.size()), nullptr, 0);
        if (need > 0) {
            wide.resize(static_cast<std::size_t>(need));
            MultiByteToWideChar(CP_UTF8, 0, path.c_str(), static_cast<int>(path.size()),
                                wide.data(), need);
        }
    }
    constexpr std::wstring_view kTitlePrefix = L"title:";
    if (wide.rfind(kTitlePrefix, 0) == 0) return wide.substr(kTitlePrefix.size());
    const auto slash = wide.find_last_of(L"\\/");
    auto name = (slash == std::wstring::npos) ? wide : wide.substr(slash + 1);
    if (name.size() > 4 && name.ends_with(L".exe")) name.resize(name.size() - 4);
    return name;
}

std::atomic<HWND> updater_window{nullptr};

void RequestShutdownForAppUpdate() {
    if (const HWND hwnd = updater_window.load()) {
        PostMessageW(hwnd, WM_CLOSE, 0, 0);
    }
}

void LogLine(std::string_view message) {
    voicestick::LogApp(message);
}

std::wstring BatteryStatusText(const DeviceBatteryStatus& status) {
    auto text = std::to_wstring(status.percent) + L"%";
    if (status.charging) {
        text += L"（充电中）";
    } else if (status.usb_powered) {
        text += L"（USB 供电）";
    }
    return text;
}

std::wstring Utf16FromUtf8(std::string_view text) {
    if (text.empty()) return {};
    const int length = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (length <= 0) return {};
    std::wstring wide(static_cast<std::size_t>(length), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), wide.data(), length);
    return wide;
}

std::string Utf8FromWide(std::wstring_view text) {
    if (text.empty()) return {};
    const int length = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                           nullptr, 0, nullptr, nullptr);
    if (length <= 0) return {};
    std::string utf8(static_cast<std::size_t>(length), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                        utf8.data(), length, nullptr, nullptr);
    return utf8;
}

std::wstring FileNameFromPath(std::wstring_view path) {
    const auto slash = path.find_last_of(L"\\/");
    return std::wstring(path.substr(slash == std::wstring_view::npos ? 0 : slash + 1));
}

// Streaming SHA-256 of a firmware image, returned as lowercase hex (empty on error).
std::string Sha256Hex(const std::vector<std::uint8_t>& data) {
    std::string result;
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    std::vector<std::uint8_t> object_buffer;
    std::vector<std::uint8_t> digest;
    DWORD object_length = 0;
    DWORD hash_length = 0;
    DWORD produced = 0;
    if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0) {
        return result;
    }
    bool ok = false;
    do {
        if (BCryptGetProperty(algorithm, BCRYPT_OBJECT_LENGTH,
                              reinterpret_cast<PUCHAR>(&object_length), sizeof(object_length),
                              &produced, 0) != 0) {
            break;
        }
        if (BCryptGetProperty(algorithm, BCRYPT_HASH_LENGTH,
                              reinterpret_cast<PUCHAR>(&hash_length), sizeof(hash_length),
                              &produced, 0) != 0) {
            break;
        }
        object_buffer.resize(object_length);
        digest.resize(hash_length);
        if (BCryptCreateHash(algorithm, &hash, object_buffer.data(),
                             static_cast<ULONG>(object_buffer.size()), nullptr, 0, 0) != 0) {
            break;
        }
        if (!data.empty() &&
            BCryptHashData(hash, const_cast<PUCHAR>(data.data()),
                           static_cast<ULONG>(data.size()), 0) != 0) {
            break;
        }
        if (BCryptFinishHash(hash, digest.data(), static_cast<ULONG>(digest.size()), 0) != 0) {
            break;
        }
        ok = true;
    } while (false);
    if (hash) BCryptDestroyHash(hash);
    if (algorithm) BCryptCloseAlgorithmProvider(algorithm, 0);
    if (ok) {
        static const char kHex[] = "0123456789abcdef";
        result.reserve(digest.size() * 2);
        for (const auto byte : digest) {
            result.push_back(kHex[(byte >> 4) & 0xF]);
            result.push_back(kHex[byte & 0xF]);
        }
    }
    return result;
}

// Writes the firmware bytes to a unique temp file and returns its path.
bool WriteTempFirmware(const std::vector<std::uint8_t>& data, std::wstring* path_out) {
    wchar_t temp_dir[MAX_PATH] = {0};
    if (GetTempPathW(MAX_PATH, temp_dir) == 0) return false;
    wchar_t temp_file[MAX_PATH] = {0};
    if (GetTempFileNameW(temp_dir, L"vsf", 0, temp_file) == 0) return false;
    HANDLE handle = CreateFileW(temp_file, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    const BOOL ok = WriteFile(handle, data.data(), static_cast<DWORD>(data.size()), &written, nullptr);
    CloseHandle(handle);
    if (!ok || written != data.size()) {
        DeleteFileW(temp_file);
        return false;
    }
    *path_out = temp_file;
    return true;
}

struct LocalFirmwareImage {
    ByteVector bytes;
    std::string project;
    std::string version;
    std::uint16_t chip_id = 0;
};

std::uint16_t ReadLe16(const ByteVector& bytes, std::size_t offset) {
    return static_cast<std::uint16_t>(bytes[offset]) |
           (static_cast<std::uint16_t>(bytes[offset + 1]) << 8);
}

std::uint32_t ReadLe32(const ByteVector& bytes, std::size_t offset) {
    return static_cast<std::uint32_t>(bytes[offset]) |
           (static_cast<std::uint32_t>(bytes[offset + 1]) << 8) |
           (static_cast<std::uint32_t>(bytes[offset + 2]) << 16) |
           (static_cast<std::uint32_t>(bytes[offset + 3]) << 24);
}

std::string ReadDescriptorText(const ByteVector& bytes, std::size_t offset, std::size_t length) {
    std::string text;
    text.reserve(length);
    for (std::size_t i = 0; i < length && offset + i < bytes.size(); ++i) {
        const char ch = static_cast<char>(bytes[offset + i]);
        if (ch == '\0') break;
        text.push_back(ch);
    }
    return text;
}

bool ReadLocalFirmwareImage(const std::wstring& path, LocalFirmwareImage& image, std::string& error) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        error = "无法打开所选固件文件。";
        return false;
    }
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file, &size) || size.QuadPart <= 0 ||
        size.QuadPart > static_cast<LONGLONG>(3 * 1024 * 1024)) {
        CloseHandle(file);
        error = "固件文件大小无效（需不超过 3 MiB）。";
        return false;
    }
    image.bytes.resize(static_cast<std::size_t>(size.QuadPart));
    DWORD read = 0;
    const BOOL read_ok = ReadFile(file, image.bytes.data(), static_cast<DWORD>(image.bytes.size()), &read, nullptr);
    CloseHandle(file);
    if (!read_ok || read != image.bytes.size()) {
        error = "读取固件文件失败。";
        return false;
    }
    if (image.bytes.size() < 0x100 || image.bytes[0] != 0xE9) {
        error = "所选文件不是 ESP32 应用固件（.bin）。";
        return false;
    }
    if (ReadLe32(image.bytes, 0x20) != 0xABCD5432) {
        error = "所选文件缺少 ESP32 应用描述，可能不是可用的固件镜像。";
        return false;
    }
    image.project = ReadDescriptorText(image.bytes, 0x50, 32);
    image.version = ReadDescriptorText(image.bytes, 0x30, 32);
    image.chip_id = ReadLe16(image.bytes, 0x0C);
    if (image.project.rfind("voice_stick", 0) != 0) {
        error = "所选固件不是 VoiceStick 固件（项目名: " + image.project + "）。";
        return false;
    }
    return true;
}

std::optional<std::wstring> ChooseLocalFirmwareFile(HWND owner) {
    std::vector<wchar_t> path(32768, L'\0');
    OPENFILENAMEW dialog{};
    dialog.lStructSize = sizeof(dialog);
    dialog.hwndOwner = owner;
    dialog.lpstrFilter = L"VoiceStick 固件 (*.bin)\0*.bin\0所有文件 (*.*)\0*.*\0";
    dialog.lpstrFile = path.data();
    dialog.nMaxFile = static_cast<DWORD>(path.size());
    dialog.lpstrTitle = L"选择 VoiceStick 固件文件";
    dialog.lpstrDefExt = L"bin";
    dialog.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_HIDEREADONLY;
    if (!GetOpenFileNameW(&dialog)) return std::nullopt;
    return std::wstring(path.data());
}

std::uint16_t ExpectedChipIdForHardware(const std::string& hardware) {
    if (hardware == "voicestick_c3") return 5;  // ESP32-C3
    if (hardware == "stick_s3" || hardware == "m5stack_stick_s3" ||
        hardware == "magiclick_2p5" || hardware == "voicestick_sf32") {
        return 9;  // ESP32-S3
    }
    return 0;
}

std::wstring ChipName(std::uint16_t chip_id) {
    switch (chip_id) {
    case 5: return L"ESP32-C3";
    case 9: return L"ESP32-S3";
    default: return L"芯片编号 " + std::to_wstring(chip_id);
    }
}

std::wstring FirmwareIdentityText(const std::string& hardware, const std::string& version) {
    if (!hardware.empty() && !version.empty()) {
        return Utf16FromUtf8(hardware + " " + version);
    }
    if (!hardware.empty()) {
        return Utf16FromUtf8(hardware);
    }
    if (!version.empty()) {
        return L"固件 " + Utf16FromUtf8(version);
    }
    return L"固件未知";
}

constexpr OverlayThemeColor kOverlayThemeColors[] = {
    OverlayThemeColor::kWhite,
    OverlayThemeColor::kPink,
    OverlayThemeColor::kGreen,
    OverlayThemeColor::kYellow,
    OverlayThemeColor::kBlue,
    OverlayThemeColor::kPurple,
};

constexpr OverlayPosition kOverlayPositions[] = {
    OverlayPosition::kCenter,
    OverlayPosition::kTopLeft,
    OverlayPosition::kTopRight,
    OverlayPosition::kBottomLeft,
    OverlayPosition::kBottomRight,
};

struct TranslationTarget {
    const char* code;
    const wchar_t* name;
};

constexpr TranslationTarget kTranslationTargets[] = {
    {"en", L"英语"},
    {"zh-Hans", L"简体中文"},
    {"zh-Hant", L"繁体中文"},
    {"ja", L"日语"},
    {"ko", L"韩语"},
    {"ru", L"俄语"},
    {"fr", L"法语"},
    {"de", L"德语"},
    {"es", L"西班牙语"},
    {"it", L"意大利语"},
    {"pt", L"葡萄牙语"},
    {"nl", L"荷兰语"},
    {"sv", L"瑞典语"},
    {"pl", L"波兰语"},
    {"tr", L"土耳其语"},
    {"ar", L"阿拉伯语"},
    {"hi", L"印地语"},
    {"id", L"印度尼西亚语"},
    {"vi", L"越南语"},
    {"th", L"泰语"},
};

std::string OverlayOutputMode(const OutputProfile& profile) {
    if (profile.transform == TextTransform::kRefine) return TextTransformDisplayName(profile.transform);
    if (profile.transform != TextTransform::kTranslate) return {};
    const auto* target = std::ranges::find_if(kTranslationTargets, [&profile](const auto& entry) {
        return std::ranges::equal(profile.translation_target, std::string_view(entry.code),
            [](unsigned char a, unsigned char b) { return std::tolower(a) == std::tolower(b); });
    });
    const auto name = target == std::end(kTranslationTargets)
        ? profile.translation_target : winrt::to_string(target->name);
    return "\xE2\x86\x92 " + name;
}

} // namespace

Win32App::Win32App(HINSTANCE instance) : instance_(instance), config_(AppConfig::Load()) {
    SetUiFont(Utf16(config_.ui_font_family), config_.ui_font_scale_percent);
    paired_device_ids_ = config_.paired_device_ids;
    for (const auto& entry : config_.paired_devices) {
        if (entry.device_id.empty()) continue;
        if (!entry.hardware.empty() || !entry.firmware_version.empty()) {
            device_info_map_[entry.device_id] = DeviceInfo{
                entry.device_id,
                entry.hardware,
                entry.firmware_version,
                std::nullopt,
            };
        }
    }
}

int Win32App::Run() {
    try {
        LogLine("VoiceStickApp starting");
        ui_thread_id_ = GetCurrentThreadId();
        LogLine("Creating main window");
        if (!CreateWindowInternal()) {
            LogLine("CreateWindowInternal failed");
            return 1;
        }
        input_injector_.SetClipboardOwner(hwnd_);
        LogLine("Main window created");

        RegisterTaskbarMessage();
        AddTrayIcon();
        UpdateAgentBridge();

        LogLine("Initializing WinSparkle");
        win_sparkle_set_appcast_url(VOICESTICK_APPCAST_URL);
        win_sparkle_set_automatic_check_for_updates(1);
        win_sparkle_set_update_check_interval(86400);
        updater_window.store(hwnd_);
        win_sparkle_set_shutdown_request_callback(RequestShutdownForAppUpdate);
        win_sparkle_init();
        LogLine("WinSparkle initialized");

        LogLine("Creating BLE coordinator");
        auto ble = std::make_shared<BleCentralWin>(config_.paired_device_ids, hwnd_);
        ble_central_ = ble.get();
        const auto post_to_ui = [this](std::function<void()> action) {
            PostToUi(std::move(action));
        };
        coordinator_ = std::make_unique<VoiceStickCoordinator>(
            config_,
            std::move(ble),
            std::make_unique<AsrClientWin>(config_, post_to_ui),
            this,
            &input_injector_,
            [post_to_ui](const AppConfig& config) {
                return std::make_unique<AsrClientWin>(config, post_to_ui);
            },
            post_to_ui);
        coordinator_->on_button_gesture_action = [this, post_to_ui](ButtonAction action,
                                                                    const std::string& device_id) {
            post_to_ui([this, action, device_id] {
                if (is_shutting_down_) return;
                LogLine("Button gesture action " + std::string(ButtonActionName(action)) + " on VS-" + device_id);
                switch (action) {
                case ButtonAction::kOpenSettings:
                    ShowSettings();
                    break;
                case ButtonAction::kToggleInteractionMode:
                    config_.interaction_mode = config_.interaction_mode == InteractionMode::kClickToTalk
                                                   ? InteractionMode::kHoldToTalk
                                                   : InteractionMode::kClickToTalk;
                    SaveInputOptions();
                    break;
                case ButtonAction::kNone:
                case ButtonAction::kCancelRestore:
                case ButtonAction::kRestoreLastInput:
                case ButtonAction::kFocusNextInput:
                case ButtonAction::kSwitchTask:
                case ButtonAction::kSwitchApp:
                case ButtonAction::kTaskNext:
                case ButtonAction::kTaskPrev:
                case ButtonAction::kRecordToggle:
                case ButtonAction::kConfirmPaste:
                case ButtonAction::kDismissConfirmation:
                case ButtonAction::kToggleMouseMode:
                case ButtonAction::kWheelMode:
                    break;
                }
            });
        };
        coordinator_->on_save_app = [this](const std::string& device_id) {
            ToggleSavedApp(device_id);
        };
        LogLine("Starting coordinator");
        coordinator_->Start();
        LogLine("Coordinator started");

        for (const auto& entry : config_.paired_devices) {
            if (entry.bluetooth_address != 0) {
                LogLine("Queueing paired device connect VS-" + entry.device_id);
                coordinator_->ConnectPairedDevice(entry.device_id, entry.bluetooth_address,
                                                 entry.address_kind, entry.name);
            }
        }

        LogLine("Checking onboarding");
        if (!ShowOnboardingIfNeeded()) {
            LogLine("Onboarding did not complete; exiting");
            ShutdownAndQuit();
            win_sparkle_cleanup();
            RemoveTrayIcon();
            return 0;
        }
        SetTimer(hwnd_, kFirmwareReminderTimer, 1000, nullptr);
        SetTimer(hwnd_, kFirmwareCheckTimer, 60 * 60 * 1000, nullptr);
        SetTimer(hwnd_, kButtonGestureTimer, 25, nullptr);
        LogLine("Startup complete; entering message loop");

        MSG message{};
        while (GetMessageW(&message, nullptr, 0, 0) > 0) {
            if (overlay_ && overlay_->HandleDialogMessage(&message)) continue;
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        win_sparkle_cleanup();
        RemoveTrayIcon();
        return static_cast<int>(message.wParam);
    } catch (const winrt::hresult_error& error) {
        LogLine("Fatal WinRT error: hr=" + std::to_string(static_cast<std::int32_t>(error.code())) +
                " message=" + winrt::to_string(error.message()));
    } catch (const std::exception& error) {
        LogLine(std::string("Fatal exception: ") + error.what());
    } catch (...) {
        LogLine("Fatal unknown exception");
    }
    RemoveTrayIcon();
    return 1;
}

void Win32App::SetStatus(const std::string& status) {
    DispatchToUi([this, status] {
        status_ = status;
        if (status.find("错误") != std::string::npos || status.find("失败") != std::string::npos ||
            status.find("超时") != std::string::npos || status.find("断开") != std::string::npos ||
            status.find("异常") != std::string::npos) {
            DeviceHistoryAppend("", "status", status);
        }
        RebuildTooltip();
        /* Show a visible hint on the PC overlay while the user waits for
         * recognition / polish, instead of leaving the listening bubble stale. */
        if (overlay_ && (status == "润色中" || status == "翻译中")) {
            /* Keep the recognized text exactly as-is; switch the indicator to a
             * spinner. Do not replace the text with a placeholder. */
            overlay_->ShowWorking();
        }
    });
}

void Win32App::SetConnectedDevices(const std::vector<ConnectedDevice>& devices) {
    DispatchToUi([this, devices] {
        const auto previous = connected_devices_;
        for (const auto& old : previous) {
            if (std::ranges::find(devices, old.id, &ConnectedDevice::id) == devices.end()) {
                DeviceHistoryAppend(old.id, "disconnect", "设备连接断开/丢失");
            }
        }
        for (const auto& added : devices) {
            if (std::ranges::find(previous, added.id, &ConnectedDevice::id) == previous.end()) {
                DeviceHistoryAppend(added.id, "connect", "设备已连接");
                if (ble_central_) ble_central_->SetAudioVolume(added.id, config_.audio_cue_volume_percent);
            }
        }
        connected_devices_ = devices;
        for (const auto& device : devices) reconnecting_devices_.erase(device.id);
        std::erase_if(shown_firmware_requirements_, [&devices](const std::string& device_id) {
            return std::ranges::find(devices, device_id, &ConnectedDevice::id) == devices.end();
        });
        std::erase_if(battery_status_by_device_id_, [&devices](const auto& entry) {
            return std::none_of(devices.begin(), devices.end(), [&entry](const ConnectedDevice& device) {
                return device.id == entry.first;
            });
        });
        if (pair_device_dialog_) pair_device_dialog_->SetConnectedDevices(devices);
        RebuildTooltip();
        UpdateAgentBridge();
    });
}

void Win32App::SetDeviceInfo(const DeviceInfo& info) {
    DispatchToUi([this, info] {
        LogLine("SetDeviceInfo VS-" + info.device_id +
                " hardware=" + (info.hardware.empty() ? "<empty>" : info.hardware) +
                " firmware=" + (info.firmware_version.empty() ? "<empty>" : info.firmware_version));
        const auto previous = device_info_map_.find(info.device_id);
        const bool changed = previous == device_info_map_.end() ||
                             previous->second.hardware != info.hardware ||
                             previous->second.firmware_version != info.firmware_version;
        device_info_map_[info.device_id] = info;
        if (changed && !info.hardware.empty() && !info.firmware_version.empty() &&
            (!pending_pairing_entry_ || pending_pairing_entry_->device_id != info.device_id) &&
            std::find(paired_device_ids_.begin(), paired_device_ids_.end(), info.device_id) != paired_device_ids_.end()) {
            try {
                config_.SavePairedDeviceInfo(info.device_id, info.hardware, info.firmware_version);
            } catch (const std::exception& error) {
                LogLine(std::string("Could not save device firmware information: ") + error.what());
            }
        }
        if (pair_device_dialog_) {
            pair_device_dialog_->SetDeviceInfo(info);
        }
    });
}

void Win32App::SetDeviceBatteryStatus(const std::string& device_id, const DeviceBatteryStatus& status) {
    DispatchToUi([this, device_id, status] {
        if (std::none_of(connected_devices_.begin(), connected_devices_.end(), [&device_id](const ConnectedDevice& device) {
                return device.id == device_id;
            })) return;
        if (const auto previous = battery_status_by_device_id_.find(device_id);
            previous != battery_status_by_device_id_.end() && previous->second == status) return;
        battery_status_by_device_id_[device_id] = status;
        RebuildTooltip();
    });
}

void Win32App::SetFirmwareInfo(const std::map<std::string, DeviceFirmwareInfo>& info_by_device_id,
                              std::uint64_t revision) {
    DispatchToUi([this, info_by_device_id, revision] {
        if (revision <= firmware_info_revision_) return;
        firmware_info_revision_ = revision;
        firmware_info_map_ = info_by_device_id;
    });
}

void Win32App::HandlePairingCompleted(const std::string& device_id, std::optional<DeviceInfo> info) {
    LogLine("Pairing completed VS-" + device_id +
            (info && !info->firmware_version.empty()
                 ? " firmware=" + info->firmware_version
                 : " firmware=<unknown>"));
    if (pending_pairing_entry_ && pending_pairing_entry_->device_id == device_id) {
        if (info) {
            pending_pairing_entry_->hardware = info->hardware;
            pending_pairing_entry_->firmware_version = info->firmware_version;
        }
        config_.SavePairedDevice(*pending_pairing_entry_);
        pending_pairing_entry_.reset();
        paired_device_ids_ = config_.paired_device_ids;
        if (coordinator_) coordinator_->ConfirmPairedDeviceIds(config_.paired_device_ids, device_id);
        LogLine("Confirmed paired device VS-" + device_id);
    }
    std::string detail = "VS-" + device_id + " 已配对";
    if (info && !info->hardware.empty()) detail += " (" + info->hardware + ")";
    if (info && !info->firmware_version.empty()) {
        detail += "，固件 " + info->firmware_version;
    }
    ShowNotification("VoiceStick 已配对", detail);
    RebuildTooltip();
}

void Win32App::SetPairingError(const std::string& device_id, const std::string& message) {
    DispatchToUi([this, device_id, message] {
        if (pending_pairing_entry_ && pending_pairing_entry_->device_id == device_id) {
            pending_pairing_entry_.reset();
        }
        if (message != "cancelled" &&
            std::ranges::find(paired_device_ids_, device_id) != paired_device_ids_.end()) {
            reconnecting_devices_.insert(device_id);
        }
        if (pair_device_dialog_) pair_device_dialog_->SetPairingError(device_id, message);
        LogLine("Pairing error VS-" + device_id + ": " + message);
    });
}

bool Win32App::RecordFirmwareReminder(const std::string& device_key, const std::string& version) {
    if (!seen_firmware_reminders_.emplace(device_key, version).second) return false;
    const auto path = L"Software\\TenClass\\VoiceStick\\FirmwareReminders\\" + Utf16(device_key);
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, path.c_str(), 0, nullptr, 0,
                        KEY_QUERY_VALUE | KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS) {
        return true;
    }
    const auto value_name = Utf16(version);
    const bool already_shown =
        RegQueryValueExW(key, value_name.c_str(), nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS;
    if (!already_shown) {
        const DWORD shown = 1;
        RegSetValueExW(key, value_name.c_str(), 0, REG_DWORD,
                       reinterpret_cast<const BYTE*>(&shown), sizeof(shown));
    }
    RegCloseKey(key);
    return !already_shown;
}

void Win32App::CheckFirmwareReminders() {
    if (is_shutting_down_ || is_tray_menu_open_ || is_showing_firmware_prompt_ ||
        manual_firmware_check_device_ || !IsWindowEnabled(hwnd_) ||
        !coordinator_ || !coordinator_->IsIdleForFirmwareReminder() ||
        (pair_device_dialog_ && pair_device_dialog_->hwnd()) ||
        (settings_dialog_ && IsWindowVisible(settings_dialog_->hwnd())) ||
        (firmware_update_dialog_ && IsWindowVisible(firmware_update_dialog_->hwnd()))) return;

    for (const auto& device : connected_devices_) {
        if (shown_firmware_requirements_.contains(device.id) ||
            std::ranges::find(paired_device_ids_, device.id) == paired_device_ids_.end()) continue;
        const auto entry = firmware_info_map_.find(device.id);
        if (entry == firmware_info_map_.end()) continue;
        const auto& info = entry->second;
        if (!info.reported_on_connection || !info.requires_input_firmware) continue;
        ShowFirmwareUpdatePrompt(device.id, info);
        return;
    }

    for (const auto& device : connected_devices_) {
        if (std::ranges::find(paired_device_ids_, device.id) == paired_device_ids_.end()) continue;
        const auto entry = firmware_info_map_.find(device.id);
        if (entry == firmware_info_map_.end()) continue;
        const auto& info = entry->second;
        if ((!device.supports_firmware_update && !info.requires_input_firmware) ||
            !info.reported_on_connection || info.is_checking || !info.error_message.empty() ||
            info.latest_version.empty() || !info.update_available) continue;
        const auto& device_key = info.device_uuid.empty() ? device.id : info.device_uuid;
        if (!RecordFirmwareReminder(device_key, info.latest_version)) continue;
        ShowFirmwareUpdatePrompt(device.id, info);
        return;
    }
}

const wchar_t* Win32App::FirmwareUpdateUnavailableReason(const std::string& device_id,
                                                          const DeviceFirmwareInfo& info) const {
    const auto connected = std::ranges::find(connected_devices_, device_id, &ConnectedDevice::id);
    if (connected == connected_devices_.end()) return L"请连接此设备以安装更新。";
    if (!info.reported_on_connection) return L"请等待设备上报固件版本。";
    if (!connected->supports_firmware_update) return L"当前蓝牙连接不支持固件更新。";
    return nullptr;
}

void Win32App::ShowFirmwareUpdatePrompt(std::string device_id, DeviceFirmwareInfo info) {
    if (is_shutting_down_ || is_showing_firmware_prompt_) return;
    if (firmware_update_dialog_ && IsWindowVisible(firmware_update_dialog_->hwnd())) {
        firmware_update_dialog_->Show();
        return;
    }
    const auto* unavailable = FirmwareUpdateUnavailableReason(device_id, info);
    const bool can_install = info.update_available && !unavailable;
    const bool offer_web_flasher = info.requires_input_firmware && info.update_available && unavailable;
    const bool offer_app_update = info.requires_input_firmware && !info.required_app_version.empty();
    auto message = L"VS-" + Utf16(device_id);
    message += info.current_version.empty() ? L" 需要更新固件。\n\n"
                                            : L" 当前运行固件 " + Utf16(info.current_version) + L"。\n\n";
    if (info.requires_input_firmware) {
        if (info.reported_on_connection &&
            std::ranges::find(connected_devices_, device_id, &ConnectedDevice::id) != connected_devices_.end()) {
            shown_firmware_requirements_.insert(device_id);
        }
        if (info.update_available && (info.reported_on_connection || !info.device_uuid.empty())) {
            RecordFirmwareReminder(info.device_uuid.empty() ? device_id : info.device_uuid, info.latest_version);
        }
        message += L"请更新设备固件，以便在此版本的 VoiceStick 中使用语音输入。\n\n";
        LogLine("Firmware update required for VS-" + device_id);
    }

    if (can_install) {
        message += L"更新到 " + Utf16(info.latest_version) + L"？";
    } else if (offer_web_flasher) {
        message += L"固件 " + Utf16(info.latest_version) + L" 可用。" + unavailable +
                   L"\n\n要打开 VoiceStick 网页烧录器并通过 USB 更新吗？";
    } else if (offer_app_update) {
        message += L"请先将 VoiceStick 更新到 " + Utf16(info.required_app_version) +
                   L" 或更高版本，再更新设备固件。\n\n现在检查应用更新吗？";
    } else if (info.is_checking) {
        message += L"正在检查兼容固件。可在设备菜单中点击“检查固件更新…”查看结果。";
    } else if (!info.error_message.empty()) {
        message += L"无法检查兼容固件。" + Utf16(info.error_message) +
                   L"\n\n要重试，请在设备菜单中点击“检查固件更新…”。";
    } else if (info.requires_input_firmware) {
        message += L"更新服务器暂时没有兼容固件。"
                   L"请稍后在设备菜单中点击“检查固件更新…”重试。";
    } else if (unavailable) {
        message += L"固件 " + Utf16(info.latest_version) + L" 可用。" + unavailable;
    }

    const bool can_take_action = can_install || offer_web_flasher || offer_app_update;
    is_showing_firmware_prompt_ = true;
    const int result = MessageBoxW(
        hwnd_, message.c_str(),
        info.requires_input_firmware ? L"需要更新固件" : L"有可用的固件更新",
        MB_ICONINFORMATION | MB_SETFOREGROUND | (can_take_action ? (MB_YESNO | MB_DEFBUTTON2) : MB_OK));
    is_showing_firmware_prompt_ = false;
    if (result != IDYES || is_shutting_down_) return;
    if (can_install) {
        StartFirmwareUpdate(device_id, info.latest_version);
    } else if (offer_web_flasher) {
        if (reinterpret_cast<INT_PTR>(ShellExecuteW(hwnd_, L"open", kWebFlasherUrl, nullptr, nullptr, SW_SHOWNORMAL)) <= 32) {
            const auto error = std::wstring(L"无法打开 VoiceStick 网页烧录器。\n\n") + kWebFlasherUrl;
            MessageBoxW(hwnd_, error.c_str(), L"需要更新固件", MB_ICONWARNING | MB_OK | MB_SETFOREGROUND);
        }
    } else if (offer_app_update) {
        win_sparkle_check_update_with_ui();
    }
}

void Win32App::ShowAppUpdateRequiredForFirmware(const std::string& minimum_version) {
    if (is_shutting_down_ || is_showing_firmware_prompt_) return;
    const auto message = L"当前运行的 VoiceStick 版本为 " + Utf16(VOICESTICK_VERSION_STR) +
                         L"，请更新到 " + Utf16(minimum_version) +
                         L" 或更高版本后再更新固件。\n\n现在检查应用更新吗？";
    is_showing_firmware_prompt_ = true;
    const int result = MessageBoxW(hwnd_, message.c_str(), L"请先更新 VoiceStick",
                                   MB_ICONINFORMATION | MB_YESNO | MB_DEFBUTTON2 | MB_SETFOREGROUND);
    is_showing_firmware_prompt_ = false;
    if (result == IDYES && !is_shutting_down_) win_sparkle_check_update_with_ui();
}

void Win32App::CheckForUpdates() {
    if (is_shutting_down_ || update_check_in_progress_) return;
    update_check_in_progress_ = true;
    SetStatus("正在检查更新…");
    std::thread([this] {
        std::string release_error;
        auto release = FetchLatestReleaseInfo(release_error);
        std::string manifest_error;
        auto manifest = FirmwareManifestClient(
            FirmwareManifestClient::ManifestUrlForHardware("stick_s3")).FetchManifestSync(manifest_error);
        DispatchToUi([this, release = std::move(release), release_error = std::move(release_error),
                      manifest = std::move(manifest), manifest_error = std::move(manifest_error)]() mutable {
            update_check_in_progress_ = false;
            if (is_shutting_down_) return;
            if (!release) {
                SetStatus("检查更新失败");
                MessageBoxW(hwnd_, (L"检查客户端更新失败：" + Utf16(release_error)).c_str(),
                            L"检查更新", MB_OK | MB_ICONWARNING | MB_SETFOREGROUND);
                return;
            }
            const bool app_newer = FirmwareVersion::IsOlderThan(VOICESTICK_VERSION_STR, release->version);
            std::wstring message;
            message += L"当前客户端：" + Utf16(VOICESTICK_VERSION_STR) + L"\n";
            message += L"最新客户端：" + Utf16(release->version) +
                       (app_newer ? L"（可更新）" : L"（已是最新）") + L"\n\n";
            bool firmware_newer = false;
            std::string first_firmware_update_device;
            if (manifest) {
                message += L"最新固件：" + Utf16(manifest->version) + L"\n";
                if (connected_devices_.empty()) message += L"当前没有连接设备，无法比较设备固件。\n";
                for (const auto& device : connected_devices_) {
                    std::string current;
                    if (const auto it = device_info_map_.find(device.id); it != device_info_map_.end())
                        current = it->second.firmware_version;
                    if (current.empty()) {
                        if (const auto fi = firmware_info_map_.find(device.id); fi != firmware_info_map_.end())
                            current = fi->second.current_version;
                    }
                    message += L"设备 VS-" + Utf16(device.id) + L"：";
                    if (current.empty()) {
                        message += L"固件版本未知\n";
                    } else if (FirmwareVersion::IsOlderThan(current, manifest->version)) {
                        firmware_newer = true;
                        if (first_firmware_update_device.empty()) first_firmware_update_device = device.id;
                        message += L"固件 " + Utf16(current) + L" → " + Utf16(manifest->version) + L"（可更新）\n";
                    } else {
                        message += L"固件 " + Utf16(current) + L"（已是最新）\n";
                    }
                }
            } else {
                message += L"最新固件：检查失败（" + Utf16(manifest_error) + L"）\n";
            }
            const bool has_update = app_newer || firmware_newer;
            if (app_newer) message += L"\n点击“是”：自动下载并安装新版客户端。";
            else if (firmware_newer) message += L"\n点击“是”：通过 WiFi 下载并更新设备固件。";
            const int result = MessageBoxW(hwnd_, message.c_str(), L"检查更新",
                MB_ICONINFORMATION | MB_SETFOREGROUND | (has_update ? (MB_YESNO | MB_DEFBUTTON1) : MB_OK));
            if (has_update && result == IDYES) {
                if (app_newer) { StartClientUpdate(*release); return; }
                if (!first_firmware_update_device.empty() && manifest) { StartWifiFirmwareUpdateFromManifest(first_firmware_update_device, *manifest); return; }
            }
            if (coordinator_) coordinator_->CheckFirmwareUpdates();
        });
    }).detach();
}

void Win32App::StartClientUpdate(const LatestReleaseInfo& release) {
    if (is_shutting_down_ || client_update_in_progress_) return;
    if (release.client_zip_url.empty()) {
        MessageBoxW(hwnd_, L"最新版本信息里没有 Windows 客户端安装包。", L"客户端更新",
                    MB_OK | MB_ICONWARNING | MB_SETFOREGROUND);
        return;
    }
    client_update_in_progress_ = true;
    SetStatus("正在下载客户端更新…");
    std::thread([this, release] {
        std::string error;
        wchar_t local[MAX_PATH] = {};
        GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH);
        const auto root = std::filesystem::path(local) / L"VoiceStick" / L"updates" / Utf16(release.version);
        std::error_code ec;
        std::filesystem::create_directories(root, ec);
        const auto zip = root / (L"VoiceStick-" + Utf16(release.version) + L"-windows-x64.zip");
        bool ok = DownloadUrlToFile(release.client_zip_url, zip.wstring(), error);
        if (ok && !release.client_zip_sha256.empty()) ok = VerifyFileSha256(zip.wstring(), release.client_zip_sha256, error);
        if (ok && release.client_zip_size != 0) {
            std::error_code size_ec;
            const auto actual = std::filesystem::file_size(zip, size_ec);
            if (size_ec || actual != release.client_zip_size) { error = "更新文件大小不符。"; ok = false; }
        }
        const auto extract = root / L"extracted";
        if (ok) {
            std::filesystem::create_directories(extract, ec);
            const std::wstring ps = L"powershell.exe -NoProfile -ExecutionPolicy Bypass -Command \"Expand-Archive -LiteralPath '" + zip.wstring() + L"' -DestinationPath '" + extract.wstring() + L"' -Force\"";
            if (_wsystem(ps.c_str()) != 0) { error = "解压客户端更新包失败。"; ok = false; }
        }
        const auto source = extract / (L"VoiceStick-" + Utf16(release.version));
        if (ok && !std::filesystem::exists(source, ec)) { error = "更新包目录结构不正确。"; ok = false; }
        if (!ok) {
            DispatchToUi([this, error] {
                client_update_in_progress_ = false;
                SetStatus("客户端更新失败");
                MessageBoxW(hwnd_, (L"客户端更新失败：" + Utf16(error)).c_str(), L"客户端更新",
                            MB_OK | MB_ICONWARNING | MB_SETFOREGROUND);
            });
            return;
        }
        const auto script = root / L"apply_update.ps1";
        {
            std::ofstream out(script, std::ios::binary | std::ios::trunc);
            out << "param([int]$TargetPid, [string]$SourceDir, [string]$TargetDir)\n"
                   "while ((Get-Process -Id $TargetPid -ErrorAction SilentlyContinue) -and ((Get-Date) -lt (Get-Date).AddSeconds(30))) { Start-Sleep -Milliseconds 500 }\n"
                   "Start-Sleep -Milliseconds 500\n"
                   "& robocopy.exe $SourceDir $TargetDir /E /IS /IT /R:3 /W:1 | Out-Null\n"
                   "if ($LASTEXITCODE -ge 8) { exit 1 }\n"
                   "Start-Process -FilePath (Join-Path $TargetDir 'VoiceStick.exe')\n";
        }
        wchar_t exe_path[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, exe_path, MAX_PATH);
        const auto target = std::filesystem::path(exe_path).parent_path();
        std::wstring cmd = L"powershell.exe -NoProfile -ExecutionPolicy Bypass -File \"" + script.wstring() +
                           L"\" -TargetPid " + std::to_wstring(GetCurrentProcessId()) +
                           L" -SourceDir \"" + source.wstring() + L"\" -TargetDir \"" + target.wstring() + L"\"";
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                            nullptr, nullptr, &si, &pi)) {
            DispatchToUi([this] {
                client_update_in_progress_ = false;
                SetStatus("客户端更新失败");
                MessageBoxW(hwnd_, L"无法启动客户端更新程序。", L"客户端更新", MB_OK | MB_ICONWARNING | MB_SETFOREGROUND);
            });
            return;
        }
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        DispatchToUi([this] {
            MessageBoxW(hwnd_, L"最新客户端已下载。点击“确定”后程序将退出，自动完成更新并重新启动。",
                        L"客户端更新", MB_OK | MB_ICONINFORMATION | MB_SETFOREGROUND);
            ShutdownAndQuit();
        });
    }).detach();
}

void Win32App::SetPairedDeviceIds(const std::vector<std::string>& ids) {
    DispatchToUi([this, ids] {
        paired_device_ids_ = ids;
    });
}

void Win32App::SetHasRecoverableInput(bool has_recoverable_input) {
    DispatchToUi([this, has_recoverable_input] {
        has_recoverable_input_ = has_recoverable_input;
    });
}

void Win32App::ShowListening(const OutputProfile& profile, const std::optional<std::string>& device_id) {
    DispatchToUi([this, profile, device_id] {
        if (profile.target == OutputTarget::kFocusedApp) {
            input_injector_.CaptureForegroundTarget();
        }
        ApplyOverlayStyle(device_id);
        if (overlay_) overlay_->ShowListening(OverlayOutputMode(profile));
    });
}

void Win32App::ShowPartial(const std::string& text, const std::optional<std::string>& device_id) {
    DispatchToUi([this, text, device_id] {
        ApplyOverlayStyle(device_id);
        if (overlay_) overlay_->ShowPartial(text, OverlayOutputMode(config_.OutputProfileForDevice(device_id)));
    });
}

void Win32App::ShowFinalCountdown(const std::string& text,
                                  const std::optional<std::string>& device_id,
                                  int duration_ms, std::function<void()> on_complete) {
    DispatchToUi([this, text, device_id, duration_ms, on_complete = std::move(on_complete)]() mutable {
        ApplyOverlayStyle(device_id);
        if (overlay_) overlay_->ShowFinalCountdown(text, duration_ms, std::move(on_complete));
    });
}

void Win32App::ShowPausedFinal(const std::string& text, const std::optional<std::string>& device_id) {
    DispatchToUi([this, text, device_id] {
        ApplyOverlayStyle(device_id);
        const auto info = device_id ? device_info_map_.find(*device_id) : device_info_map_.end();
        const std::string hardware = info != device_info_map_.end() ? info->second.hardware : "";
        const bool stick_s3 = hardware == "stick_s3" || hardware == "sticks3" || hardware == "m5stack_stick_s3";
        const bool supports_shake = hardware == "magiclick_2p5" ||
            (stick_s3 && !info->second.firmware_version.empty() &&
             !FirmwareVersion::IsOlderThan(info->second.firmware_version, "0.4.4"));
        const auto* buttons = info != device_info_map_.end() && info->second.buttons ? &*info->second.buttons : nullptr;
        const bool has_primary = buttons ? std::ranges::find(*buttons, "primary") != buttons->end()
                                         : !hardware.empty();
        const bool has_secondary = buttons ? std::ranges::find(*buttons, "secondary") != buttons->end()
                                           : stick_s3 || hardware == "voicestick_c3";
        if (overlay_) overlay_->ShowPausedFinal(text, supports_shake, has_secondary, has_primary);
    });
}

std::optional<std::string> Win32App::EditedConfirmationText() const {
    return overlay_ ? overlay_->ConfirmationDraftForSending() : std::nullopt;
}

void Win32App::ConcealConfirmation() {
    DispatchToUi([this] {
        if (overlay_) overlay_->ConcealConfirmation();
    });
}

void Win32App::ShowPasteHere() {
    DispatchToUi([this] {
        if (overlay_) overlay_->ShowPasteHere();
    });
}

void Win32App::ShowError(const std::string& text,
                         const std::optional<std::string>& device_id,
                         std::function<void()> on_complete) {
    DeviceHistoryAppend(device_id.value_or(""), "error", text);
    DispatchToUi([this, text, device_id, on_complete = std::move(on_complete)]() mutable {
        if (ble_central_) {
            std::string target = device_id.value_or("");
            if (target.empty() && !connected_devices_.empty()) target = connected_devices_.front().id;
            if (!target.empty()) ble_central_->PlayAudioCue(target, 6);
        }
        ApplyOverlayStyle(device_id);
        if (overlay_) overlay_->ShowError(text, std::move(on_complete));
    });
}

void Win32App::ShowCloudUpgrade(const std::string& message,
                                const std::string& url,
                                const std::optional<std::string>& device_id) {
    DispatchToUi([this, message, url, device_id] {
        ApplyOverlayStyle(device_id);
        auto show_dialog = [this, message, url] {
            const auto text = Utf16(message + "\n\n要打开 VoiceStick Cloud 页面吗？");
            const int result = MessageBoxW(hwnd_, text.c_str(),
                                           L"VoiceStick Cloud 需要处理",
                                           MB_ICONINFORMATION | MB_YESNO | MB_DEFBUTTON1);
            if (result == IDYES) {
                const auto wide_url = Utf16(url);
                ShellExecuteW(hwnd_, L"open", wide_url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            }
        };
        if (overlay_) {
            overlay_->Hide(std::move(show_dialog));
        } else {
            show_dialog();
        }
    });
}

void Win32App::HideOverlay(std::function<void()> on_hidden) {
    DispatchToUi([this, on_hidden = std::move(on_hidden)]() mutable {
        if (overlay_) overlay_->Hide(std::move(on_hidden));
    });
}

void Win32App::ShowSubtitle(const std::string& text,
                            const std::string& device_id,
                            OverlayThemeColor color) {
    DispatchToUi([this, text, device_id, color] {
        if (subtitles_) subtitles_->ShowSubtitle(text, device_id, color);
    });
}

void Win32App::HideSubtitles() {
    DispatchToUi([this] {
        if (subtitles_) subtitles_->HideAll();
    });
}

LRESULT CALLBACK Win32App::WindowProc(HWND hwnd, UINT message, WPARAM w_param, LPARAM l_param) {
    auto* app = reinterpret_cast<Win32App*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (message == WM_NCCREATE) {
        auto* create = reinterpret_cast<CREATESTRUCTW*>(l_param);
        app = reinterpret_cast<Win32App*>(create->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
        return TRUE;
    }
    return app ? app->HandleMessage(message, w_param, l_param) : DefWindowProcW(hwnd, message, w_param, l_param);
}


LRESULT Win32App::HandleMessage(UINT message, WPARAM w_param, LPARAM l_param) {
    if (message == kUiDispatchMessage) {
        std::unique_ptr<std::function<void()>> action(
            reinterpret_cast<std::function<void()>*>(w_param));
        if (action && *action) (*action)();
        return 0;
    }
    if (message == BleCentralWin::WM_BLE_DISPATCH) {
        if (ble_central_) ble_central_->ProcessDispatchedCallbacks();
        return 0;
    }
    if (message == taskbar_created_message_) {
        AddTrayIcon();
        return 0;
    }
    if (message == kTrayCallbackMessage) {
        const auto event = static_cast<UINT>(LOWORD(l_param));
        if (event == WM_RBUTTONUP || event == WM_LBUTTONUP ||
            event == WM_CONTEXTMENU || event == NIN_SELECT || event == NIN_KEYSELECT) {
            ShowTrayMenu();
            return 0;
        }
    }
    switch (message) {
    case WM_TIMER:
        if (w_param == kFirmwareReminderTimer) {
            CheckFirmwareReminders();
            return 0;
        }
        if (w_param == kFirmwareCheckTimer) {
            if (coordinator_) coordinator_->CheckFirmwareUpdates();
            return 0;
        }
        if (w_param == kButtonGestureTimer) {
            if (coordinator_) {
                coordinator_->PollButtonGestures();
                coordinator_->PollForeground();
            }
            return 0;
        }
        break;
    case WM_COMMAND:
        switch (LOWORD(w_param)) {
        case kMenuRestore:
            if (coordinator_) coordinator_->RestoreLastInputConfirmation();
            return 0;
        case kMenuPairScan:
            ShowPairDeviceDialog();
            return 0;
        case kMenuCheckAppUpdates:
            CheckForUpdates();
            return 0;
        case kMenuAutoEnter:
            config_.auto_enter = !config_.auto_enter;
            SaveInputOptions();
            return 0;
        case kMenuOutputFocusedApp:
            config_.default_output_profile.target = OutputTarget::kFocusedApp;
            SaveInputOptions();
            return 0;
        case kMenuOutputSubtitle:
            config_.default_output_profile.target = OutputTarget::kSubtitle;
            SaveInputOptions();
            return 0;
        case kMenuAddSwitchApp: {
            /* Capture whatever app is in front right now (VoiceStick itself is a
             * tray app and never foreground, so this is the user's real app). */
            auto captured = input_injector_.CaptureApp();
            if (!captured) {
                MessageBoxW(hwnd_, L"没有检测到前台应用窗口。请先切换到要添加的应用，再点此菜单。",
                            L"加入切换列表", MB_OK | MB_ICONINFORMATION | MB_SETFOREGROUND);
                return 0;
            }
            const auto duplicate = std::ranges::find_if(config_.saved_apps,
                [&](const AppConfig::SavedApp& app) { return app.path == captured->path; });
            if (duplicate != config_.saved_apps.end()) {
                duplicate->field_id = captured->field_id;
            } else {
                config_.saved_apps.push_back(*captured);
            }
            try {
                config_.Save();
                /* The coordinator keeps its own AppConfig copy; without this the
                 * button action would keep cycling the old list. */
                if (coordinator_) coordinator_->UpdateConfig(config_);
                LogLine("switch app list add " + captured->path);
                SetStatus("已加入切换列表");
            } catch (const std::exception& error) {
                LogLine(std::string("switch app list save failed: ") + error.what());
                SetStatus("切换列表保存失败");
            }
            return 0;
        }
        case kMenuClearSwitchApps:
            config_.saved_apps.clear();
            try {
                config_.Save();
                if (coordinator_) coordinator_->UpdateConfig(config_);
                SetStatus("已清空切换列表");
            } catch (const std::exception& error) {
                LogLine(std::string("switch app list save failed: ") + error.what());
                SetStatus("切换列表保存失败");
            }
            return 0;
        case kMenuSettings:
            ShowSettings();
            return 0;
        case kMenuQuit:
            ShutdownAndQuit();
            return 0;
        default: {
            UINT cmd = LOWORD(w_param);
            if (cmd >= kMenuConfirmationBase &&
                cmd - kMenuConfirmationBase < std::size(AppConfig::send_confirmation_options_ms)) {
                const int duration = AppConfig::send_confirmation_options_ms[cmd - kMenuConfirmationBase];
                try {
                    auto updated = config_;
                    updated.send_confirmation_ms = duration;
                    updated.Save();
                    config_ = std::move(updated);
                    if (coordinator_) coordinator_->SetSendConfirmationDuration(duration);
                } catch (const std::exception& error) {
                    LogLine(std::string("Confirmation setting save failed: ") + error.what());
                    SetStatus("输入设置保存失败");
                }
            } else if (cmd >= kMenuRemoveSwitchAppBase && cmd <= kMenuRemoveSwitchAppEnd) {
            const std::size_t index = cmd - kMenuRemoveSwitchAppBase;
            if (index < config_.saved_apps.size()) {
                const auto removed = config_.saved_apps[index].path;
                config_.saved_apps.erase(config_.saved_apps.begin() + static_cast<std::ptrdiff_t>(index));
                try {
                    config_.Save();
                    if (coordinator_) coordinator_->UpdateConfig(config_);
                    LogLine("switch app list remove " + removed);
                    SetStatus("已从切换列表移除");
                } catch (const std::exception& error) {
                    LogLine(std::string("switch app list save failed: ") + error.what());
                    SetStatus("切换列表保存失败");
                }
            }
            return 0;
        } else if (cmd >= kMenuForgetBase && cmd <= kMenuForgetEnd) {
                std::size_t index = cmd - kMenuForgetBase;
                if (index < paired_device_ids_.size() && coordinator_) {
                    auto device_id = paired_device_ids_[index];
                    try {
                        auto updated = config_;
                        updated.RemovePairedDevice(device_id);
                        config_ = std::move(updated);
                        coordinator_->RemovePairedDevice(device_id);
                        device_info_map_.erase(device_id);
                        reconnecting_devices_.erase(device_id);
                        battery_status_by_device_id_.erase(device_id);
                        RebuildTooltip();
                        LogLine("Forgot device VS-" + device_id);
                    } catch (const std::exception& error) {
                        LogLine(std::string("Device removal failed: ") + error.what());
                        SetStatus("移除设备失败");
                    }
                }
            } else if (cmd >= kMenuUpdateFirmwareBase && cmd <= kMenuUpdateFirmwareEnd) {
                const std::size_t index = cmd - kMenuUpdateFirmwareBase;
                if (index < paired_device_ids_.size()) {
                    const auto& device_id = paired_device_ids_[index];
                    const auto firmware = firmware_info_map_.find(device_id);
                    if (firmware != firmware_info_map_.end() && firmware->second.update_available) {
                        ShowFirmwareUpdatePrompt(device_id, firmware->second);
                    }
                }
            } else if (cmd >= kMenuCheckFirmwareBase && cmd <= kMenuCheckFirmwareEnd) {
                const std::size_t index = cmd - kMenuCheckFirmwareBase;
                if (index < paired_device_ids_.size()) {
                    CheckDeviceFirmwareUpdates(paired_device_ids_[index]);
                }
            } else if (cmd >= kMenuLocalFirmwareUpdateBase && cmd <= kMenuLocalFirmwareUpdateEnd) {
                const std::size_t index = cmd - kMenuLocalFirmwareUpdateBase;
                if (index < paired_device_ids_.size()) {
                    StartFirmwareUpdateFromFile(paired_device_ids_[index]);
                }
            } else if (cmd >= kMenuWifiSetupBase && cmd <= kMenuWifiSetupEnd) {
                const std::size_t index = cmd - kMenuWifiSetupBase;
                if (index < paired_device_ids_.size()) {
                    ShowWifiDialog(paired_device_ids_[index]);
                }
            } else if (cmd >= kMenuWifiFirmwareUpdateBase && cmd <= kMenuWifiFirmwareUpdateEnd) {
                const std::size_t index = cmd - kMenuWifiFirmwareUpdateBase;
                if (index < paired_device_ids_.size()) {
                    StartWifiFirmwareUpdate(paired_device_ids_[index]);
                }
            } else if (cmd >= kMenuThemeColorBase && cmd <= kMenuThemeColorEnd) {
                const std::size_t offset = cmd - kMenuThemeColorBase;
                const std::size_t index = offset / kMenuOptionsPerDevice;
                const std::size_t color_index = offset % kMenuOptionsPerDevice;
                if (index < paired_device_ids_.size() &&
                    color_index < (sizeof(kOverlayThemeColors) / sizeof(kOverlayThemeColors[0]))) {
                    SaveDeviceThemeColor(paired_device_ids_[index], kOverlayThemeColors[color_index]);
                }
            } else if (cmd >= kMenuOverlayPositionBase && cmd <= kMenuOverlayPositionEnd) {
                const std::size_t offset = cmd - kMenuOverlayPositionBase;
                const std::size_t index = offset / kMenuOptionsPerDevice;
                const std::size_t position_index = offset % kMenuOptionsPerDevice;
                if (index < paired_device_ids_.size() &&
                    position_index < (sizeof(kOverlayPositions) / sizeof(kOverlayPositions[0]))) {
                    SaveDeviceOverlayPosition(paired_device_ids_[index], kOverlayPositions[position_index]);
                }
            } else if (cmd >= kMenuTranslationBase && cmd <= kMenuTranslationEnd) {
                const std::size_t offset = cmd - kMenuTranslationBase;
                const std::size_t index = offset / kMenuTranslationsPerDevice;
                const std::size_t translation_index = offset % kMenuTranslationsPerDevice;
                if (index < paired_device_ids_.size()) {
                    auto profile = config_.OutputProfileForDevice(paired_device_ids_[index]);
                    if (translation_index == 0) {
                        profile.transform = TextTransform::kOriginal;
                    } else if (translation_index == kMenuTranslationsPerDevice - 1) {
                        profile.transform = TextTransform::kRefine;
                    } else {
                        const std::size_t target_index = translation_index - 1;
                        if (target_index < std::size(kTranslationTargets)) {
                            profile.transform = TextTransform::kTranslate;
                            profile.translation_target = kTranslationTargets[target_index].code;
                        }
                    }
                    SaveDeviceOutputProfile(paired_device_ids_[index], profile);
                }
            }
            return 0;
        }
        }
    case WM_CLOSE:
        ShutdownAndQuit();
        return 0;
    case WM_DESTROY:
        KillTimer(hwnd_, kFirmwareReminderTimer);
        KillTimer(hwnd_, kFirmwareCheckTimer);
        KillTimer(hwnd_, kButtonGestureTimer);
        updater_window.store(nullptr);
        pair_device_dialog_.reset();
        if (wifi_dialog_) wifi_dialog_.reset();
        if (http_server_) {
            http_server_->Stop();
            http_server_.reset();
        }
        ble_central_ = nullptr;
        coordinator_.reset();
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(hwnd_, message, w_param, l_param);
    }
    return DefWindowProcW(hwnd_, message, w_param, l_param);
}

void Win32App::ShutdownAndQuit() {
    if (is_shutting_down_) return;
    is_shutting_down_ = true;
    if (agent_bridge_) {
        agent_bridge_->Stop();
        agent_bridge_.reset();
    }
    if (pair_device_dialog_) pair_device_dialog_->Close();
    pair_device_dialog_.reset();
    if (coordinator_) coordinator_->Shutdown();
    DestroyWindow(hwnd_);
}

void Win32App::DispatchToUi(std::function<void()> action) {
    if (!action) return;
    if (ui_thread_id_ == 0 || GetCurrentThreadId() == ui_thread_id_) {
        action();
        return;
    }
    PostToUi(std::move(action));
}

void Win32App::PostToUi(std::function<void()> action) {
    auto* heap_action = new std::function<void()>(std::move(action));
    if (!PostMessageW(hwnd_, kUiDispatchMessage, reinterpret_cast<WPARAM>(heap_action), 0)) {
        std::unique_ptr<std::function<void()>> cleanup(heap_action);
    }
}


bool Win32App::CreateWindowInternal() {
    LogLine("Registering window class");
    WNDCLASSW wc{};
    wc.lpfnWndProc = Win32App::WindowProc;
    wc.hInstance = instance_;
    wc.lpszClassName = L"VoiceStickWindow";
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(instance_, MAKEINTRESOURCEW(IDI_VOICESTICK_APP));
    RegisterClassW(&wc);
    LogLine("Creating hidden app window");
    hwnd_ = CreateWindowExW(0, wc.lpszClassName, L"VoiceStick", 0, 0, 0, 0, 0,
                            nullptr, nullptr, instance_, this);
    if (!hwnd_) return false;

    LogLine("Creating overlay window object");
    overlay_ = std::make_unique<OverlayWindow>(instance_, hwnd_);
    overlay_->on_send_confirmation = [this] {
        if (coordinator_) coordinator_->ConfirmPendingPaste();
    };
    overlay_->on_cancel_confirmation = [this] {
        if (coordinator_) coordinator_->DismissPendingConfirmation();
    };
    overlay_->on_draft_edited = [this](std::string text) {
        if (coordinator_) coordinator_->OnConfirmationDraftEdited(std::move(text));
    };
    LogLine("Creating subtitle window object");
    subtitles_ = std::make_unique<SubtitleWindow>(instance_, hwnd_);
    return true;
}

void Win32App::AddTrayIcon() {
    NOTIFYICONDATAW data{};
    data.cbSize = sizeof(data);
    data.hWnd = hwnd_;
    data.uID = kTrayIconId;
    data.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP;
    data.uCallbackMessage = kTrayCallbackMessage;
    data.hIcon = static_cast<HICON>(LoadImageW(
        instance_, MAKEINTRESOURCEW(IDI_VOICESTICK_TRAY), IMAGE_ICON,
        GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON),
        LR_DEFAULTCOLOR | LR_SHARED));
    if (!data.hIcon) data.hIcon = LoadIconW(instance_, MAKEINTRESOURCEW(IDI_VOICESTICK_APP));
    if (!data.hIcon) data.hIcon = LoadIcon(nullptr, IDI_APPLICATION);
    wcscpy_s(data.szTip, L"VoiceStick - 未连接");
    if (!Shell_NotifyIconW(NIM_ADD, &data)) {
        LogLine("Shell_NotifyIcon NIM_ADD failed: " + std::to_string(GetLastError()));
        return;
    }

    data.uVersion = NOTIFYICON_VERSION_4;
    if (!Shell_NotifyIconW(NIM_SETVERSION, &data)) {
        LogLine("Shell_NotifyIcon NIM_SETVERSION failed: " + std::to_string(GetLastError()));
        return;
    }
    LogLine("Shell_NotifyIcon registered");
}

void Win32App::RemoveTrayIcon() {
    NOTIFYICONDATAW data{};
    data.cbSize = sizeof(data);
    data.hWnd = hwnd_;
    data.uID = kTrayIconId;
    Shell_NotifyIconW(NIM_DELETE, &data);
}

void Win32App::ToggleSavedApp(const std::string& device_id) {
    /* Mirrors the upstream design: capture the foreground app while a gesture
     * runs (no menu is open, so nothing steals focus), then toggle membership. */
    auto app = input_injector_.CaptureApp();
    if (!app) {
        /* Report the concrete window so a failure is diagnosable instead of a
         * generic "no app" message. */
        HWND foreground = GetForegroundWindow();
        wchar_t title[256]{};
        if (foreground) GetWindowTextW(foreground, title, static_cast<int>(std::size(title)));
        DWORD pid = 0;
        if (foreground) GetWindowThreadProcessId(foreground, &pid);
        LogLine("save_app: capture failed hwnd=" + std::to_string(reinterpret_cast<uintptr_t>(foreground)) +
                " pid=" + std::to_string(pid) +
                " own=" + std::to_string(pid == GetCurrentProcessId() ? 1 : 0) +
                " title=" + Utf8FromWide(title));
        SetStatus("没有检测到前台应用");
        const std::string title_text = Utf8FromWide(title);
        ShowNotification("切换应用列表",
                         title_text.empty() ? std::string("没有检测到前台应用窗口。")
                                            : "无法读取该窗口所属程序：" + title_text);
        return;
    }
    auto updated = config_;
    const bool removed = std::erase_if(updated.saved_apps,
        [&](const AppConfig::SavedApp& item) { return item.path == app->path; }) > 0;
    if (!removed) updated.saved_apps.push_back(*app);
    try {
        updated.Save();
        config_ = std::move(updated);
        if (coordinator_) coordinator_->UpdateConfig(config_);
    } catch (const std::exception& error) {
        LogLine(std::string("save_app failed: ") + error.what());
        SetStatus("切换列表保存失败");
        return;
    }
    const auto name = SwitchAppDisplayName(app->path);
    const std::wstring message = (removed ? L"已移出：" : L"已加入：") + name;
    SetStatus(std::string(removed ? "已移出切换列表" : "已加入切换列表"));
    LogLine("save_app " + std::string(removed ? "remove " : "add ") + app->path);
    ShowNotification("切换应用列表", Utf8FromWide(message));
    if (device_id.empty()) return;
}

void Win32App::ShowTrayMenu() {
    /* Remember the app the user was in before the menu steals the foreground,
     * so "add current app to switch list" can still capture it. */
    input_injector_.NoteForeground();
    HMENU menu = CreatePopupMenu();
    if (has_recoverable_input_) AppendMenuW(menu, MF_STRING, kMenuRestore, L"恢复上次输入");
    AppendMenuW(menu, MF_STRING, kMenuPairScan, L"配对设备…");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

    if (paired_device_ids_.empty() && connected_devices_.empty()) {
        AppendMenuW(menu, MF_STRING | MF_DISABLED, 0, L"没有已配对的 VoiceStick 设备");
    }

    auto find_connected = [&](const std::string& id) -> const ConnectedDevice* {
        for (const auto& device : connected_devices_) {
            if (device.id == id) return &device;
        }
        return nullptr;
    };

    for (std::size_t i = 0; i < paired_device_ids_.size() && i < 100; ++i) {
        const auto& id = paired_device_ids_[i];
        const auto* connected = find_connected(id);
        const std::string title = connected
            ? (connected->name.empty() ? "VS-" + id : connected->name)
            : "VS-" + id;

        HMENU submenu = CreatePopupMenu();

        // Status
        const wchar_t* status_text = connected ? L"已连接" :
            (reconnecting_devices_.contains(id) ? L"正在重新连接…" : L"正在扫描…");
        AppendMenuW(submenu, MF_STRING | MF_DISABLED, 0, status_text);
        if (const auto battery = battery_status_by_device_id_.find(id);
            connected && battery != battery_status_by_device_id_.end()) {
            const auto text = L"电量 " + BatteryStatusText(battery->second);
            AppendMenuW(submenu, MF_STRING | MF_DISABLED, 0, text.c_str());
        }

        // Hardware + firmware version
        auto info_it = device_info_map_.find(id);
        auto firmware_it = firmware_info_map_.find(id);
        const std::string hardware =
            info_it != device_info_map_.end() && !info_it->second.hardware.empty()
                ? info_it->second.hardware
                : (firmware_it != firmware_info_map_.end() ? firmware_it->second.hardware : std::string{});
        const std::string firmware_version =
            info_it != device_info_map_.end() && !info_it->second.firmware_version.empty()
                ? info_it->second.firmware_version
                : (firmware_it != firmware_info_map_.end() ? firmware_it->second.current_version : std::string{});
        HMENU theme_menu = CreatePopupMenu();
        const auto theme_it = config_.device_theme_colors.find(id);
        const auto current_theme = theme_it != config_.device_theme_colors.end()
            ? theme_it->second
            : OverlayThemeColor::kWhite;
        for (std::size_t color_index = 0;
             color_index < sizeof(kOverlayThemeColors) / sizeof(kOverlayThemeColors[0]);
             ++color_index) {
            const auto color = kOverlayThemeColors[color_index];
            AppendMenuW(
                theme_menu,
                MF_STRING | (current_theme == color ? MF_CHECKED : 0),
                kMenuThemeColorBase + static_cast<UINT>(i * kMenuOptionsPerDevice + color_index),
                Utf16(OverlayThemeColorDisplayName(color)).c_str());
        }
        AppendMenuW(submenu, MF_POPUP, reinterpret_cast<UINT_PTR>(theme_menu), L"主题颜色");

        HMENU position_menu = CreatePopupMenu();
        const auto position_it = config_.device_overlay_positions.find(id);
        const auto current_position = position_it != config_.device_overlay_positions.end()
            ? position_it->second
            : OverlayPosition::kCenter;
        for (std::size_t position_index = 0;
             position_index < sizeof(kOverlayPositions) / sizeof(kOverlayPositions[0]);
             ++position_index) {
            const auto position = kOverlayPositions[position_index];
            AppendMenuW(
                position_menu,
                MF_STRING | (current_position == position ? MF_CHECKED : 0),
                kMenuOverlayPositionBase + static_cast<UINT>(i * kMenuOptionsPerDevice + position_index),
                Utf16(OverlayPositionDisplayName(position)).c_str());
        }
        AppendMenuW(submenu, MF_POPUP, reinterpret_cast<UINT_PTR>(position_menu), L"浮窗位置");

        HMENU translation_menu = CreatePopupMenu();
        const auto current_profile = config_.OutputProfileForDevice(id);
        AppendMenuW(
            translation_menu,
            MF_STRING | (current_profile.transform == TextTransform::kOriginal ? MF_CHECKED : 0),
            kMenuTranslationBase + static_cast<UINT>(i * kMenuTranslationsPerDevice),
            L"原文");
        AppendMenuW(translation_menu,
                    MF_STRING | (current_profile.transform == TextTransform::kRefine ? MF_CHECKED : 0),
                    kMenuTranslationBase + static_cast<UINT>((i + 1) * kMenuTranslationsPerDevice - 1),
                    L"润色");
        AppendMenuW(translation_menu, MF_SEPARATOR, 0, nullptr);
        for (std::size_t target_index = 0; target_index < std::size(kTranslationTargets); ++target_index) {
            const auto& target = kTranslationTargets[target_index];
            const auto checked = current_profile.transform == TextTransform::kTranslate &&
                                 current_profile.translation_target == target.code;
            auto title = std::wstring(L"翻译为 ") + target.name;
            AppendMenuW(
                translation_menu,
                MF_STRING | (checked ? MF_CHECKED : 0),
                kMenuTranslationBase + static_cast<UINT>(i * kMenuTranslationsPerDevice + target_index + 1),
                title.c_str());
        }
        AppendMenuW(submenu, MF_POPUP, reinterpret_cast<UINT_PTR>(translation_menu), L"文字输出");

        AppendMenuW(submenu, MF_SEPARATOR, 0, nullptr);
        const auto identity_text = FirmwareIdentityText(hardware, firmware_version);
        AppendMenuW(submenu, MF_STRING | MF_DISABLED, 0, identity_text.c_str());
        const auto* firmware = firmware_it == firmware_info_map_.end() ? nullptr : &firmware_it->second;
        if (firmware && firmware->requires_input_firmware) {
            AppendMenuW(submenu, MF_STRING | MF_DISABLED, 0, L"语音输入需要更新固件");
        }
        if (manual_firmware_check_device_ == id || (firmware && firmware->is_checking)) {
            AppendMenuW(submenu, MF_STRING | MF_DISABLED, 0, L"正在检查固件更新…");
        } else if (firmware && firmware->update_available) {
            const auto update_action = L"更新到 " + Utf16(firmware->latest_version) + L"…";
            AppendMenuW(submenu, MF_STRING, kMenuUpdateFirmwareBase + static_cast<UINT>(i), update_action.c_str());
        } else {
            AppendMenuW(submenu, manual_firmware_check_device_ ? (MF_STRING | MF_DISABLED) : MF_STRING,
                        kMenuCheckFirmwareBase + static_cast<UINT>(i), L"检查固件更新…");
            if (firmware && !firmware->required_app_version.empty()) {
                AppendMenuW(submenu, MF_STRING | MF_DISABLED, 0, L"请先更新 VoiceStick");
            } else if (firmware && !firmware->error_message.empty()) {
                AppendMenuW(submenu, MF_STRING | MF_DISABLED, 0, L"固件检查失败");
            }
        }
        const bool local_update_available = connected && connected->supports_firmware_update;
        AppendMenuW(submenu,
                    MF_STRING | (local_update_available ? 0 : MF_DISABLED),
                    kMenuLocalFirmwareUpdateBase + static_cast<UINT>(i),
                    L"从本地固件文件更新…");
        AppendMenuW(submenu, connected ? MF_STRING : (MF_STRING | MF_DISABLED),
                    kMenuWifiSetupBase + static_cast<UINT>(i), L"WiFi 配网…");
        if (local_update_available) {
            AppendMenuW(submenu, MF_STRING,
                        kMenuWifiFirmwareUpdateBase + static_cast<UINT>(i),
                        L"通过 WiFi 更新固件…");
        }

        AppendMenuW(submenu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(submenu, MF_STRING, kMenuForgetBase + static_cast<UINT>(i),
                    L"忘记此设备");

        AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(submenu), Utf16(title).c_str());
    }

    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

    HMENU output_menu = CreatePopupMenu();
    AppendMenuW(output_menu,
                MF_STRING | (config_.default_output_profile.target == OutputTarget::kFocusedApp ? MF_CHECKED : 0),
                kMenuOutputFocusedApp,
                L"当前应用");
    AppendMenuW(output_menu,
                MF_STRING | (config_.default_output_profile.target == OutputTarget::kSubtitle ? MF_CHECKED : 0),
                kMenuOutputSubtitle,
                L"字幕");
    AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(output_menu), L"输出方式");

    HMENU confirmation_menu = CreatePopupMenu();
    for (UINT index = 0; index < std::size(AppConfig::send_confirmation_options_ms); ++index) {
        const int duration = AppConfig::send_confirmation_options_ms[index];
        std::wstring label;
        if (duration == 0) {
            label = L"立即";
        } else if (duration < 0) {
            label = L"手动";
        } else {
            label = std::to_wstring(duration / 1000) + L" 秒";
        }
        AppendMenuW(confirmation_menu, MF_STRING | (duration == config_.send_confirmation_ms ? MF_CHECKED : 0),
                    kMenuConfirmationBase + index, label.c_str());
    }
    AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(confirmation_menu), L"发送确认");

    AppendMenuW(menu,
                MF_STRING | (config_.auto_enter ? MF_CHECKED : 0),
                kMenuAutoEnter,
                L"粘贴后按回车");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    {
        /* Submenu so the whitelist is visible: every entry is listed with its
         * file name and can be removed individually, plus add/clear actions. */
        HMENU switch_menu = CreatePopupMenu();
        AppendMenuW(switch_menu, MF_STRING, kMenuAddSwitchApp, L"把当前应用加入列表");
        AppendMenuW(switch_menu, MF_SEPARATOR, 0, nullptr);
        if (config_.saved_apps.empty()) {
            AppendMenuW(switch_menu, MF_STRING | MF_DISABLED, 0, L"（列表为空）");
        } else {
            const std::size_t limit = std::min<std::size_t>(
                config_.saved_apps.size(), kMenuRemoveSwitchAppEnd - kMenuRemoveSwitchAppBase + 1);
            for (std::size_t i = 0; i < limit; ++i) {
                const auto name = SwitchAppDisplayName(config_.saved_apps[i].path);
                const auto label = L"删除：" + name;
                AppendMenuW(switch_menu, MF_STRING,
                            kMenuRemoveSwitchAppBase + static_cast<UINT>(i), label.c_str());
            }
            AppendMenuW(switch_menu, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(switch_menu, MF_STRING, kMenuClearSwitchApps, L"清空列表");
        }
        std::wstring title = L"切换应用列表";
        if (!config_.saved_apps.empty()) {
            title += L"（" + std::to_wstring(config_.saved_apps.size()) + L" 个）";
        }
        AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(switch_menu), title.c_str());
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    }
    AppendMenuW(menu, MF_STRING, kMenuSettings, L"设置…");
    AppendMenuW(menu, MF_STRING, kMenuCheckAppUpdates, L"检查更新…");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kMenuQuit, L"退出");
    POINT point{};
    GetCursorPos(&point);
    SetForegroundWindow(hwnd_);
    is_tray_menu_open_ = true;
    TrackPopupMenu(menu, TPM_RIGHTBUTTON, point.x, point.y, 0, hwnd_, nullptr);
    is_tray_menu_open_ = false;
    DestroyMenu(menu);
}

void Win32App::SaveInputOptions() {
    try {
        config_.Save();
        if (coordinator_) coordinator_->UpdateConfig(config_);
        LogLine("Input options saved");
    } catch (const std::exception& error) {
        LogLine(std::string("Input options save failed: ") + error.what());
        SetStatus("输入设置保存失败");
    }
}

void Win32App::SaveDeviceThemeColor(const std::string& device_id, OverlayThemeColor color) {
    try {
        if (color == OverlayThemeColor::kWhite) {
            config_.device_theme_colors.erase(device_id);
        } else {
            config_.device_theme_colors[device_id] = color;
        }
        config_.Save();
        ApplyOverlayStyle(device_id);
        LogLine("Theme color saved VS-" + device_id + "=" + OverlayThemeColorName(color));
    } catch (const std::exception& error) {
        LogLine(std::string("Theme color save failed: ") + error.what());
        SetStatus("主题颜色保存失败");
    }
}

void Win32App::SaveDeviceOverlayPosition(const std::string& device_id, OverlayPosition position) {
    try {
        if (position == OverlayPosition::kCenter) {
            config_.device_overlay_positions.erase(device_id);
        } else {
            config_.device_overlay_positions[device_id] = position;
        }
        config_.Save();
        ApplyOverlayStyle(device_id);
        LogLine("Overlay position saved VS-" + device_id + "=" + OverlayPositionName(position));
    } catch (const std::exception& error) {
        LogLine(std::string("Overlay position save failed: ") + error.what());
        SetStatus("浮窗位置保存失败");
    }
}

void Win32App::SaveDeviceOutputProfile(const std::string& device_id, OutputProfile profile) {
    try {
        profile.target = config_.default_output_profile.target;
        OutputProfile default_profile = config_.default_output_profile;
        default_profile.target = profile.target;
        if (profile.transform == default_profile.transform &&
            profile.translation_target == default_profile.translation_target) {
            config_.device_output_profiles.erase(device_id);
        } else {
            config_.device_output_profiles[device_id] = profile;
        }
        config_.Save();
        if (coordinator_) coordinator_->UpdateConfig(config_);
        LogLine("Output profile saved VS-" + device_id + "=" +
                TextTransformName(profile.transform) + ":" + profile.translation_target);
    } catch (const std::exception& error) {
        LogLine(std::string("Output profile save failed: ") + error.what());
        SetStatus("输出设置保存失败");
    }
}

void Win32App::ApplyOverlayStyle(const std::optional<std::string>& device_id) {
    if (!overlay_) return;
    OverlayThemeColor color = OverlayThemeColor::kWhite;
    OverlayPosition position = OverlayPosition::kCenter;
    if (device_id.has_value()) {
        if (auto color_it = config_.device_theme_colors.find(*device_id);
            color_it != config_.device_theme_colors.end()) {
            color = color_it->second;
        }
        if (auto position_it = config_.device_overlay_positions.find(*device_id);
            position_it != config_.device_overlay_positions.end()) {
            position = position_it->second;
        }
    }
    overlay_->SetThemeColor(color);
    overlay_->SetPosition(position);
    overlay_->SetSize(config_.overlay_size);
}

void Win32App::SetPowerStats(int est_ma, double session_mah, int battery_percent,
                              const std::string& state) {
    DispatchToUi([this, est_ma, session_mah, battery_percent, state] {
        power_est_ma_ = est_ma;
        power_session_mah_ = session_mah;
        power_battery_percent_ = battery_percent;
        power_state_ = state;
        RebuildTooltip();
    });
}

void Win32App::RebuildTooltip() {
    NOTIFYICONDATAW data{};
    data.cbSize = sizeof(data);
    data.hWnd = hwnd_;
    data.uID = kTrayIconId;
    data.uFlags = NIF_TIP | NIF_SHOWTIP;
    auto tip = Utf16(std::string("VoiceStick - ") +
                     (connected_devices_.empty() ? "未连接" : "已连接"));
    if (connected_devices_.size() == 1) {
        const auto battery = battery_status_by_device_id_.find(connected_devices_.front().id);
        if (battery != battery_status_by_device_id_.end()) tip += L" - " + BatteryStatusText(battery->second);
    }
    if (power_est_ma_ >= 0) {
        tip += Utf16(" - 功耗≈" + std::to_string(power_est_ma_) + "mA/本次" +
                     std::to_string(static_cast<int>(power_session_mah_ * 10) / 10.0) + "mAh");
    }
    wcsncpy_s(data.szTip, tip.c_str(), _TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY, &data);
}

void Win32App::RegisterTaskbarMessage() {
    taskbar_created_message_ = RegisterWindowMessageW(L"TaskbarCreated");
}

bool Win32App::ShowOnboardingIfNeeded() {
    if (!NeedsOnboarding(config_)) return true;
    if (!ShowOnboarding()) {
        LogLine("Initial onboarding cancelled; exiting");
        return false;
    }
    return true;
}

bool Win32App::ShowOnboarding() {
    OnboardingDialog dialog(instance_, hwnd_, config_);
    dialog.on_pair_device_requested = [this] {
        ShowPairDeviceDialog();
    };
    dialog.on_config_completed = [this](AppConfig new_config) {
        config_ = std::move(new_config);
        paired_device_ids_ = config_.paired_device_ids;
        if (coordinator_) coordinator_->UpdateConfig(config_);
        RebuildTooltip();
        LogLine("Onboarding completed");
    };
    return dialog.Show();
}

void Win32App::ShowPairDeviceDialog() {
    if (is_shutting_down_ || pair_device_dialog_) return;
    auto dialog = std::make_shared<PairDeviceDialog>(
        instance_, hwnd_, config_.paired_device_ids,
        [this](std::string device_id, std::uint64_t bluetooth_address,
               BluetoothAddressKind address_kind, std::string name) {
            PairDevice(device_id, bluetooth_address, address_kind, name);
        },
        [this](std::string device_id, std::optional<DeviceInfo> info) {
            HandlePairingCompleted(device_id, std::move(info));
        });
    dialog->on_pair_timeout = [this](std::string device_id) {
        pending_pairing_entry_.reset();
        if (coordinator_) coordinator_->CancelPendingConnect(device_id);
        LogLine("Pairing timed out VS-" + device_id);
    };
    pair_device_dialog_ = dialog;
    if (ble_central_) ble_central_->SetPairingDialogOpen(true);
    dialog->Show();
    pair_device_dialog_.reset();
    if (ble_central_) ble_central_->SetPairingDialogOpen(false);
}

void Win32App::UpdateAgentBridge() {
    if (agent_bridge_) {
        agent_bridge_->Stop();
        agent_bridge_.reset();
    }
    if (!config_.agent_alerts_enabled) return;
    auto bridge = std::make_unique<AgentBridge>();
    std::string error;
    std::vector<std::string> target_device_ids = config_.paired_device_ids;
    for (const auto& device : connected_devices_) {
        if (std::find(target_device_ids.begin(), target_device_ids.end(), device.id) ==
            target_device_ids.end()) {
            target_device_ids.push_back(device.id);
        }
    }
    if (bridge->Start(static_cast<uint16_t>(config_.agent_alerts_port), &error,
                      config_.agent_notify_agents, target_device_ids)) {
        agent_bridge_ = std::move(bridge);
        LogLine("Agent bridge listening on 0.0.0.0:" +
                std::to_string(config_.agent_alerts_port));
    } else {
        LogLine("Agent bridge start failed: " + error);
    }
}

void Win32App::ApplyConfigChange(AppConfig new_config) {
    config_ = std::move(new_config);
    SetUiFont(Utf16(config_.ui_font_family), config_.ui_font_scale_percent);
    if (coordinator_) coordinator_->UpdateConfig(config_);
    if (ble_central_) {
        for (const auto& device : connected_devices_) {
            ble_central_->SetAudioVolume(device.id, config_.audio_cue_volume_percent);
        }
    }
    if (overlay_) { overlay_->SetSize(config_.overlay_size); overlay_->ReloadThemeFont(); }
    UpdateAgentBridge();
    LogLine("Settings saved");
}

void Win32App::ShowSettings() {
    if (winui_settings_running_) return;
    wchar_t exe_path[MAX_PATH] = {};
    if (GetModuleFileNameW(nullptr, exe_path, MAX_PATH) > 0) {
        std::error_code ec;
        const std::filesystem::path settings_exe =
            std::filesystem::path(exe_path).parent_path() / L"winui-settings" / L"VoiceStick.Settings.exe";
        if (std::filesystem::exists(settings_exe, ec)) {
            std::wstring command = L"\"" + settings_exe.wstring() + L"\"";
            STARTUPINFOW startup{};
            startup.cb = sizeof(startup);
            PROCESS_INFORMATION process{};
            if (CreateProcessW(settings_exe.c_str(), command.data(), nullptr, nullptr, FALSE, 0,
                               nullptr, settings_exe.parent_path().c_str(), &startup, &process)) {
                CloseHandle(process.hThread);
                winui_settings_running_ = true;
                HANDLE process_handle = process.hProcess;
                std::thread([this, process_handle]() {
                    WaitForSingleObject(process_handle, INFINITE);
                    CloseHandle(process_handle);
                    PostToUi([this]() {
                        winui_settings_running_ = false;
                        ApplyConfigChange(AppConfig::Load());
                    });
                }).detach();
                return;
            }
            LogLine("WinUI settings launch failed, falling back to legacy dialog: " +
                    std::to_string(GetLastError()));
        }
    }
    if (!settings_dialog_) {
        settings_dialog_ = std::make_unique<SettingsDialog>(instance_, hwnd_, config_);
        settings_dialog_->on_config_changed = [this](AppConfig new_config) {
            ApplyConfigChange(std::move(new_config));
        };
    }
    settings_dialog_->Show();
}

void Win32App::CheckDeviceFirmwareUpdates(std::string device_id) {
    if (!coordinator_ || manual_firmware_check_device_) return;
    manual_firmware_check_device_ = device_id;
    coordinator_->CheckDeviceFirmwareUpdates(device_id, [this, device_id](DeviceFirmwareInfo result) {
        PostToUi([this, device_id, result = std::move(result)] {
            if (is_shutting_down_ ||
                std::find(paired_device_ids_.begin(), paired_device_ids_.end(), device_id) == paired_device_ids_.end()) {
                manual_firmware_check_device_.reset();
                return;
            }
            if (result.requires_input_firmware) {
                ShowFirmwareUpdatePrompt(device_id, std::move(result));
            } else if (!result.required_app_version.empty()) {
                ShowAppUpdateRequiredForFirmware(result.required_app_version);
            } else if (result.update_available) {
                if (result.reported_on_connection || !result.device_uuid.empty()) {
                    const auto& device_key = result.device_uuid.empty() ? device_id : result.device_uuid;
                    RecordFirmwareReminder(device_key, result.latest_version);
                }
                ShowFirmwareUpdatePrompt(device_id, std::move(result));
            } else {
                const wchar_t* title;
                std::wstring message;
                UINT icon = MB_ICONINFORMATION;
                if (!result.error_message.empty()) {
                    title = L"固件更新检查失败";
                    message = Utf16(result.error_message);
                    icon = MB_ICONWARNING;
                } else {
                    message = L"VS-" + Utf16(device_id) + L" 当前运行固件 " + Utf16(result.current_version) +
                              L"，最新固件为 " + Utf16(result.latest_version) + L"。";
                    title = L"没有更新的固件";
                }
                MessageBoxW(hwnd_, message.c_str(), title, MB_OK | icon | MB_SETFOREGROUND);
            }
            manual_firmware_check_device_.reset();
        });
    });
}

void Win32App::StartFirmwareUpdate(const std::string& device_id, std::string_view expected_version) {
    if (!coordinator_) return;
    if (firmware_update_dialog_ && IsWindowVisible(firmware_update_dialog_->hwnd())) {
        firmware_update_dialog_->Show();
        return;
    }
    const auto firmware_it = firmware_info_map_.find(device_id);
    if (firmware_it == firmware_info_map_.end()) return;
    const auto& firmware = firmware_it->second;
    if (expected_version != firmware.latest_version) return;
    if (!firmware.required_app_version.empty()) {
        ShowAppUpdateRequiredForFirmware(firmware.required_app_version);
        return;
    }
    if (firmware.is_checking || !firmware.error_message.empty()) return;
    bool allow_same_or_older = false;
    if (!firmware.update_available) {
        /* No newer version on the server. Offer a forced re-flash (same version or
         * downgrade) — useful during development / recovery. */
        const std::wstring q =
            L"设备当前固件 " + Utf16(firmware.current_version) + L"，服务器版本 " +
            Utf16(firmware.latest_version) + L"，没有可用的更新。\n\n"
            L"是否强制从服务器重新刷写同版本/降级固件？\n（仅建议开发或自救时使用）";
        if (MessageBoxW(hwnd_, q.c_str(), L"强制更新固件",
                        MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2 | MB_SETFOREGROUND) != IDYES) {
            return;
        }
        allow_same_or_older = true;
    }
    if (const auto* unavailable = FirmwareUpdateUnavailableReason(device_id, firmware)) {
        MessageBoxW(hwnd_, unavailable, L"无法进行固件更新", MB_OK | MB_ICONINFORMATION);
        return;
    }
    firmware_update_dialog_ = std::make_unique<FirmwareUpdateDialog>(
        instance_, hwnd_, "正在下载 OTA 固件 " + firmware.latest_version + "…");
    firmware_update_dialog_->on_cancel = [this] {
        if (coordinator_) coordinator_->CancelFirmwareUpdate();
    };
    firmware_update_dialog_->on_open_web_flasher = [this] {
        if (reinterpret_cast<INT_PTR>(ShellExecuteW(hwnd_, L"open", kWebFlasherUrl, nullptr, nullptr, SW_SHOWNORMAL)) <= 32) {
            const auto error = std::wstring(L"无法打开 VoiceStick 网页烧录器。\n\n") + kWebFlasherUrl;
            MessageBoxW(hwnd_, error.c_str(), L"固件更新失败", MB_ICONWARNING | MB_OK | MB_SETFOREGROUND);
        }
    };
    firmware_update_dialog_->Show();
    coordinator_->UpdateFirmwareFromLatest(
        device_id,
        [this](FirmwareUpdateProgress progress) {
            DispatchToUi([this, progress] {
                if (firmware_update_dialog_) firmware_update_dialog_->UpdateProgress(progress);
            });
        },
        [this](bool success, std::string message) {
            DispatchToUi([this, success, message] {
                if (firmware_update_dialog_) firmware_update_dialog_->Finish(success, message);
                if (success) {
                    ShowNotification("VoiceStick 固件已更新",
                                     "设备正在重启并进入新固件。");
                }
            });
        },
        allow_same_or_older);
}

void Win32App::StartFirmwareUpdateFromFile(const std::string& device_id) {
    if (!coordinator_ || is_shutting_down_) return;
    if (firmware_update_dialog_ && IsWindowVisible(firmware_update_dialog_->hwnd())) {
        firmware_update_dialog_->Show();
        return;
    }
    const auto connected = std::ranges::find(connected_devices_, device_id, &ConnectedDevice::id);
    if (connected == connected_devices_.end()) {
        MessageBoxW(hwnd_, L"请先连接此设备，再从本地固件文件更新。", L"无法更新固件",
                    MB_OK | MB_ICONINFORMATION | MB_SETFOREGROUND);
        return;
    }
    if (!connected->supports_firmware_update) {
        MessageBoxW(hwnd_, L"当前蓝牙连接不支持固件更新。", L"无法更新固件",
                    MB_OK | MB_ICONINFORMATION | MB_SETFOREGROUND);
        return;
    }
    const auto path = ChooseLocalFirmwareFile(hwnd_);
    if (!path) return;
    LocalFirmwareImage image;
    std::string error;
    if (!ReadLocalFirmwareImage(*path, image, error)) {
        const auto detail = Utf16(error);
        MessageBoxW(hwnd_, detail.c_str(), L"无法读取固件文件",
                    MB_OK | MB_ICONWARNING | MB_SETFOREGROUND);
        return;
    }
    const auto info_it = device_info_map_.find(device_id);
    const std::string hardware =
        info_it != device_info_map_.end() ? info_it->second.hardware : std::string{};
    const std::uint16_t expected_chip = ExpectedChipIdForHardware(hardware);
    if (expected_chip != 0 && image.chip_id != expected_chip) {
        const auto message = L"所选固件是 " + ChipName(image.chip_id) +
                             L" 镜像，当前设备是 " + ChipName(expected_chip) +
                             L"。\n\n请选择与设备型号匹配的固件，不能跨芯片型号烧录。";
        MessageBoxW(hwnd_, message.c_str(), L"固件型号不匹配",
                    MB_OK | MB_ICONWARNING | MB_SETFOREGROUND);
        return;
    }
    const auto file_name = Utf8FromWide(FileNameFromPath(*path));
    std::wstring message = L"将从本地文件向 VS-" + Utf16(device_id) + L" 写入固件";
    if (!image.version.empty()) message += L" " + Utf16(image.version);
    message += L"（" + std::to_wstring(image.bytes.size() / 1024) + L" KiB）。\n\n"
               L"请确认该固件与当前设备型号匹配，StickS3 与 Magiclick 2P5 的固件不能混用。\n\n"
               L"更新期间请保持设备连接和供电，不要关闭 VoiceStick 或本应用。\n\n继续吗？";
    if (MessageBoxW(hwnd_, message.c_str(), L"从本地固件更新",
                    MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2 | MB_SETFOREGROUND) != IDYES) {
        return;
    }

    firmware_update_dialog_ = std::make_unique<FirmwareUpdateDialog>(
        instance_, hwnd_, "正在读取本地固件 " + file_name + "…");
    firmware_update_dialog_->on_cancel = [this] {
        if (coordinator_) coordinator_->CancelFirmwareUpdate();
    };
    firmware_update_dialog_->on_open_web_flasher = [this] {
        if (reinterpret_cast<INT_PTR>(ShellExecuteW(hwnd_, L"open", kWebFlasherUrl, nullptr, nullptr, SW_SHOWNORMAL)) <= 32) {
            const auto error = std::wstring(L"无法打开 VoiceStick 网页烧录器。\n\n") + kWebFlasherUrl;
            MessageBoxW(hwnd_, error.c_str(), L"固件更新失败", MB_ICONWARNING | MB_OK | MB_SETFOREGROUND);
        }
    };
    firmware_update_dialog_->Show();
    coordinator_->UpdateFirmwareFromFile(
        device_id,
        std::move(image.bytes),
        [this](FirmwareUpdateProgress progress) {
            DispatchToUi([this, progress] {
                if (firmware_update_dialog_) firmware_update_dialog_->UpdateProgress(progress);
            });
        },
        [this](bool success, std::string message) {
            DispatchToUi([this, success, message] {
                if (firmware_update_dialog_) firmware_update_dialog_->Finish(success, message);
                if (success) {
                    ShowNotification("VoiceStick 固件已更新",
                                     "设备正在重启并进入新固件。");
                }
            });
        });
}

void Win32App::ShowWifiDialog(const std::string& device_id) {
    if (!ble_central_) return;
    if (wifi_dialog_) {
        if (wifi_dialog_->hwnd()) {
            wifi_dialog_->Show();
            return;
        }
        wifi_dialog_.reset();
    }
    auto dialog = std::make_shared<WifiDialog>(instance_, hwnd_, ble_central_, device_id);
    std::weak_ptr<WifiDialog> weak = dialog;
    wifi_dialog_ = dialog;
    dialog->on_close = [this, weak] {
        PostToUi([this, weak] {
            auto current = weak.lock();
            if (current && wifi_dialog_.get() == current.get()) {
                wifi_dialog_.reset();
            }
        });
    };
    dialog->Show();
}

void Win32App::StartWifiFirmwareUpdateFromManifest(const std::string& device_id,
                                                       const FirmwareManifest& manifest) {
    if (!coordinator_ || is_shutting_down_) return;
    if (firmware_update_dialog_ && IsWindowVisible(firmware_update_dialog_->hwnd())) {
        firmware_update_dialog_->Show();
        return;
    }
    const auto connected = std::ranges::find(connected_devices_, device_id, &ConnectedDevice::id);
    if (connected == connected_devices_.end()) {
        MessageBoxW(hwnd_, L"请先连接此设备，再通过 WiFi 更新固件。", L"无法更新固件",
                    MB_OK | MB_ICONINFORMATION | MB_SETFOREGROUND);
        return;
    }
    if (!connected->supports_firmware_update) {
        MessageBoxW(hwnd_, L"当前连接不支持固件更新。", L"无法更新固件",
                    MB_OK | MB_ICONINFORMATION | MB_SETFOREGROUND);
        return;
    }
    if (!ble_central_) return;
    ble_central_->WifiStatus(device_id, [this, device_id, manifest](
        bool ok, WifiStatusInfo info, std::string status_error) {
        PostToUi([this, device_id, manifest, ok, info = std::move(info), status_error = std::move(status_error)]() mutable {
            if (is_shutting_down_) return;
            if (!ok) {
                MessageBoxW(hwnd_, (L"无法查询设备 WiFi 状态：" + Utf16(status_error)).c_str(),
                            L"通过 WiFi 更新固件", MB_OK | MB_ICONWARNING | MB_SETFOREGROUND);
                return;
            }
            if (!info.connected) {
                MessageBoxW(hwnd_, L"设备尚未连接 WiFi。\n\n请先右键设备 →「WiFi 配网…」连接 WiFi 后，再回来「检查更新…」。",
                            L"通过 WiFi 更新固件", MB_OK | MB_ICONINFORMATION | MB_SETFOREGROUND);
                return;
            }
            std::wstring message = L"将通过 WiFi 向 VS-" + Utf16(device_id) + L" 写入固件 " +
                                   Utf16(manifest.version) + L"（" +
                                   std::to_wstring(manifest.ota_size / 1024) + L" KiB）。\n\n"
                                   L"设备已连接 " + Utf16(info.ssid) + L"。\n\n"
                                   L"更新期间请保持设备供电，不要关闭 VoiceStick 或本应用。\n\n继续吗？";
            if (MessageBoxW(hwnd_, message.c_str(), L"通过 WiFi 更新固件",
                            MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2 | MB_SETFOREGROUND) != IDYES) {
                return;
            }
            firmware_update_dialog_ = std::make_unique<FirmwareUpdateDialog>(
                instance_, hwnd_, "正在通过 WiFi 准备更新…");
            firmware_update_dialog_->SetTransportLabel(L"WiFi");
            firmware_update_dialog_->on_cancel = [this] {
                if (coordinator_) coordinator_->CancelFirmwareUpdate();
            };
            firmware_update_dialog_->on_open_web_flasher = [this] {
                if (reinterpret_cast<INT_PTR>(ShellExecuteW(hwnd_, L"open", kWebFlasherUrl, nullptr, nullptr, SW_SHOWNORMAL)) <= 32) {
                    const auto open_error = std::wstring(L"无法打开 VoiceStick 网页烧录器。\n\n") + kWebFlasherUrl;
                    MessageBoxW(hwnd_, open_error.c_str(), L"固件更新失败", MB_ICONWARNING | MB_OK | MB_SETFOREGROUND);
                }
            };
            firmware_update_dialog_->Show();
            firmware_update_dialog_->SetCancelEnabled(false);
            std::thread([this, device_id, manifest, device_ip = info.ip] {
                std::string error;
                FirmwareManifestClient client(FirmwareManifestClient::ManifestUrlForHardware(manifest.hardware));
                auto image = client.DownloadOtaSync(manifest, error);
                if (!image) {
                    DispatchToUi([this, error] {
                        if (firmware_update_dialog_) firmware_update_dialog_->Finish(false, error.empty() ? "下载 OTA 固件失败。" : error);
                    });
                    return;
                }
                DispatchToUi([this, device_id, manifest, device_ip, image = std::move(*image)]() mutable {
                    if (is_shutting_down_) return;
                    std::wstring temp_path;
                    if (!WriteTempFirmware(image, &temp_path)) {
                        if (firmware_update_dialog_) firmware_update_dialog_->Finish(false, "无法写入临时固件文件。");
                        return;
                    }
                    if (http_server_) { http_server_->Stop(); http_server_.reset(); }
                    auto server = std::make_unique<LocalHttpServer>();
                    std::string url;
                    std::string start_error;
                    const bool started = server->Start(temp_path, device_ip, &url, &start_error);
                    DeleteFileW(temp_path.c_str());
                    if (!started) {
                        if (firmware_update_dialog_) firmware_update_dialog_->Finish(false, start_error.empty() ? "无法启动本地 HTTP 文件服务。" : start_error);
                        return;
                    }
                    http_server_ = std::move(server);
                    coordinator_->UpdateFirmwareOverWifi(
                        device_id, url, manifest.ota_sha256, manifest.ota_size,
                        [this](FirmwareUpdateProgress progress) {
                            DispatchToUi([this, progress] {
                                if (firmware_update_dialog_) firmware_update_dialog_->UpdateProgress(progress);
                            });
                        },
                        [this](bool success, std::string message) {
                            DispatchToUi([this, success, message] {
                                if (http_server_) { http_server_->Stop(); http_server_.reset(); }
                                if (firmware_update_dialog_) firmware_update_dialog_->Finish(success, message);
                                if (success) ShowNotification("VoiceStick 固件已更新", "设备正在重启并进入新固件。");
                            });
                        });
                });
            }).detach();
        });
    });
}

void Win32App::StartWifiFirmwareUpdate(const std::string& device_id) {
    if (!coordinator_ || is_shutting_down_) return;
    if (firmware_update_dialog_ && IsWindowVisible(firmware_update_dialog_->hwnd())) {
        firmware_update_dialog_->Show();
        return;
    }
    const auto connected = std::ranges::find(connected_devices_, device_id, &ConnectedDevice::id);
    if (connected == connected_devices_.end()) {
        MessageBoxW(hwnd_, L"请先连接此设备，再通过 WiFi 更新固件。", L"无法更新固件",
                    MB_OK | MB_ICONINFORMATION | MB_SETFOREGROUND);
        return;
    }
    if (!connected->supports_firmware_update) {
        MessageBoxW(hwnd_, L"当前连接不支持固件更新。", L"无法更新固件",
                    MB_OK | MB_ICONINFORMATION | MB_SETFOREGROUND);
        return;
    }
    const auto path = ChooseLocalFirmwareFile(hwnd_);
    if (!path) return;
    if (!ble_central_) return;
    ble_central_->WifiStatus(device_id, [this, device_id, path = *path](
        bool ok, WifiStatusInfo info, std::string error) {
        PostToUi([this, device_id, path, ok, info = std::move(info), error = std::move(error)] {
            if (is_shutting_down_ || !coordinator_) return;
            if (!ok || !info.connected || info.ip.empty()) {
                const auto detail = !ok ? L"无法查询设备 WiFi 状态：" + Utf16(error)
                                        : L"设备尚未获取 IP 地址，请先连接 WiFi。";
                MessageBoxW(hwnd_, detail.c_str(), L"无法通过 WiFi 更新固件",
                            MB_OK | MB_ICONWARNING | MB_SETFOREGROUND);
                return;
            }
            if (firmware_update_dialog_ && IsWindowVisible(firmware_update_dialog_->hwnd())) return;
            ServeLocalWifiFirmware(device_id, path, info.ip);
        });
    });
}

void Win32App::ServeLocalWifiFirmware(const std::string& device_id, const std::wstring& path,
                                      const std::string& device_ip) {
    LocalFirmwareImage image;
    std::string error;
    if (!ReadLocalFirmwareImage(path, image, error)) {
        const auto detail = Utf16(error);
        MessageBoxW(hwnd_, detail.c_str(), L"无法读取固件文件",
                    MB_OK | MB_ICONWARNING | MB_SETFOREGROUND);
        return;
    }
    const auto info_it = device_info_map_.find(device_id);
    const std::string hardware =
        info_it != device_info_map_.end() ? info_it->second.hardware : std::string{};
    const std::uint16_t expected_chip = ExpectedChipIdForHardware(hardware);
    if (expected_chip != 0 && image.chip_id != expected_chip) {
        const auto message = L"所选固件是 " + ChipName(image.chip_id) +
                             L" 镜像，当前设备是 " + ChipName(expected_chip) +
                             L"。\n\n请选择与设备型号匹配的固件，不能跨芯片型号烧录。";
        MessageBoxW(hwnd_, message.c_str(), L"固件型号不匹配",
                    MB_OK | MB_ICONWARNING | MB_SETFOREGROUND);
        return;
    }
    const std::string sha256 = Sha256Hex(image.bytes);
    if (sha256.empty()) {
        MessageBoxW(hwnd_, L"无法计算固件的 SHA-256 校验值。", L"无法通过 WiFi 更新固件",
                    MB_OK | MB_ICONWARNING | MB_SETFOREGROUND);
        return;
    }
    std::wstring temp_path;
    if (!WriteTempFirmware(image.bytes, &temp_path)) {
        MessageBoxW(hwnd_, L"无法写入临时固件文件。", L"无法通过 WiFi 更新固件",
                    MB_OK | MB_ICONWARNING | MB_SETFOREGROUND);
        return;
    }
    if (http_server_) {
        http_server_->Stop();
        http_server_.reset();
    }
    auto server = std::make_unique<LocalHttpServer>();
    std::string url;
    std::string start_error;
    const bool started = server->Start(temp_path, device_ip, &url, &start_error);
    // The server holds the image in memory; the temp file is no longer needed.
    DeleteFileW(temp_path.c_str());
    if (!started) {
        const auto detail = Utf16(start_error.empty() ? "无法启动本地 HTTP 文件服务。" : start_error);
        MessageBoxW(hwnd_, detail.c_str(), L"无法通过 WiFi 更新固件",
                    MB_OK | MB_ICONWARNING | MB_SETFOREGROUND);
        return;
    }
    http_server_ = std::move(server);

    std::wstring message = L"将通过 WiFi 向 VS-" + Utf16(device_id) + L" 写入固件";
    if (!image.version.empty()) message += L" " + Utf16(image.version);
    message += L"（" + std::to_wstring(image.bytes.size() / 1024) + L" KiB）。\n\n"
               L"设备需要与电脑连接同一个局域网。如果 Windows 防火墙弹出提示，请允许访问“专用网络”。\n\n"
               L"更新期间请保持设备供电，不要关闭 VoiceStick 或本应用。\n\n继续吗？";
    if (MessageBoxW(hwnd_, message.c_str(), L"通过 WiFi 更新固件",
                    MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2 | MB_SETFOREGROUND) != IDYES) {
        http_server_->Stop();
        http_server_.reset();
        return;
    }

    const std::uint32_t image_size = static_cast<std::uint32_t>(image.bytes.size());
    firmware_update_dialog_ = std::make_unique<FirmwareUpdateDialog>(
        instance_, hwnd_, "正在通过 WiFi 准备更新…");
    firmware_update_dialog_->SetTransportLabel(L"WiFi");
    firmware_update_dialog_->on_cancel = [this] {
        if (coordinator_) coordinator_->CancelFirmwareUpdate();
    };
    firmware_update_dialog_->on_open_web_flasher = [this] {
        if (reinterpret_cast<INT_PTR>(ShellExecuteW(hwnd_, L"open", kWebFlasherUrl, nullptr, nullptr, SW_SHOWNORMAL)) <= 32) {
            const auto open_error = std::wstring(L"无法打开 VoiceStick 网页烧录器。\n\n") + kWebFlasherUrl;
            MessageBoxW(hwnd_, open_error.c_str(), L"固件更新失败", MB_ICONWARNING | MB_OK | MB_SETFOREGROUND);
        }
    };
    firmware_update_dialog_->Show();
    /* A WiFi update runs on the device after the RPC starts and cannot be
       cancelled mid-transfer, so do not offer a cancel button that would lie. */
    firmware_update_dialog_->SetCancelEnabled(false);
    coordinator_->UpdateFirmwareOverWifi(
        device_id,
        url,
        sha256,
        image_size,
        [this](FirmwareUpdateProgress progress) {
            DispatchToUi([this, progress] {
                if (firmware_update_dialog_) firmware_update_dialog_->UpdateProgress(progress);
            });
        },
        [this](bool success, std::string message) {
            DispatchToUi([this, success, message] {
                if (http_server_) {
                    http_server_->Stop();
                    http_server_.reset();
                }
                if (firmware_update_dialog_) firmware_update_dialog_->Finish(success, message);
                if (success) {
                    ShowNotification("VoiceStick 固件已更新",
                                     "设备正在重启并进入新固件。");
                }
            });
        });
}

void Win32App::PairDevice(const std::string& device_id, std::uint64_t bluetooth_address,
                          BluetoothAddressKind address_kind, const std::string& name) {
    if (coordinator_) {
        pending_pairing_entry_ = PairedDeviceEntry{device_id, bluetooth_address, address_kind, name};
        coordinator_->PairDevice(device_id, bluetooth_address, address_kind, name);
        LogLine("Pairing device VS-" + device_id);
    }
}

void Win32App::ShowNotification(const std::string& title, const std::string& body) {
    NOTIFYICONDATAW data{};
    data.cbSize = sizeof(data);
    data.hWnd = hwnd_;
    data.uID = kTrayIconId;
    data.uFlags = NIF_INFO;
    const auto title_w = Utf16(title);
    const auto body_w = Utf16(body);
    wcsncpy_s(data.szInfoTitle, title_w.c_str(), _TRUNCATE);
    wcsncpy_s(data.szInfo, body_w.c_str(), _TRUNCATE);
    data.dwInfoFlags = NIIF_INFO;
    Shell_NotifyIconW(NIM_MODIFY, &data);
}

std::wstring Win32App::Utf16(const std::string& text) const {
    return Utf16FromUtf8(text);
}

} // namespace voicestick