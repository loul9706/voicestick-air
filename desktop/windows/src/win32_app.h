#pragma once

#include "app_config.h"
#include "agent_bridge.h"
#include "firmware_update_dialog.h"
#include "input_injector_win.h"
#include "onboarding_dialog.h"
#include "overlay_window.h"
#include "pair_device_dialog.h"
#include "settings_dialog.h"
#include "http_server.h"
#include "subtitle_window.h"
#include "release_update.h"
#include "voice_stick_coordinator.h"
#include "wifi_dialog.h"

#include <Windows.h>

#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace voicestick {

class Win32App : public VoiceStickUi {
public:
    explicit Win32App(HINSTANCE instance);
    int Run();

    void SetStatus(const std::string& status) override;
    void SetConnectedDevices(const std::vector<ConnectedDevice>& devices) override;
    void SetDeviceInfo(const DeviceInfo& info) override;
    void SetDeviceBatteryStatus(const std::string& device_id, const DeviceBatteryStatus& status) override;
    void SetPowerStats(int est_ma, double session_mah, int battery_percent,
                       const std::string& state) override;
    void SetFirmwareInfo(const std::map<std::string, DeviceFirmwareInfo>& info_by_device_id,
                         std::uint64_t revision) override;
    void SetPairingError(const std::string& device_id, const std::string& message) override;
    void SetPairedDeviceIds(const std::vector<std::string>& ids) override;
    void SetHasRecoverableInput(bool has_recoverable_input) override;
    void ShowListening(const OutputProfile& profile, const std::optional<std::string>& device_id) override;
    void ShowPartial(const std::string& text, const std::optional<std::string>& device_id) override;
    void ShowFinalCountdown(const std::string& text,
                            const std::optional<std::string>& device_id,
                            int duration_ms, std::function<void()> on_complete) override;
    void ShowPausedFinal(const std::string& text, const std::optional<std::string>& device_id) override;
    std::optional<std::string> EditedConfirmationText() const override;
    void ConcealConfirmation() override;
    void ShowPasteHere() override;
    void ShowError(const std::string& text,
                   const std::optional<std::string>& device_id,
                   std::function<void()> on_complete) override;
    void ShowCloudUpgrade(const std::string& message,
                          const std::string& url,
                          const std::optional<std::string>& device_id) override;
    void HideOverlay(std::function<void()> on_hidden = {}) override;
    void ShowSubtitle(const std::string& text,
                      const std::string& device_id,
                      OverlayThemeColor color) override;
    void HideSubtitles() override;

private:
    static LRESULT CALLBACK WindowProc(HWND hwnd, UINT message, WPARAM w_param, LPARAM l_param);
    LRESULT HandleMessage(UINT message, WPARAM w_param, LPARAM l_param);
    bool CreateWindowInternal();
    void AddTrayIcon();
    void RemoveTrayIcon();
    void ShowTrayMenu();
    void RebuildTooltip();
    void RegisterTaskbarMessage();
    bool ShowOnboardingIfNeeded();
    bool ShowOnboarding();
    void ShowPairDeviceDialog();
    void ShowSettings();
    void ApplyConfigChange(AppConfig new_config);
    void UpdateAgentBridge();
    void SaveInputOptions();
    void SaveDeviceThemeColor(const std::string& device_id, OverlayThemeColor color);
    void SaveDeviceOverlayPosition(const std::string& device_id, OverlayPosition position);
    void SaveDeviceOutputProfile(const std::string& device_id, OutputProfile profile);
    void ApplyOverlayStyle(const std::optional<std::string>& device_id);
    void StartFirmwareUpdate(const std::string& device_id, std::string_view expected_version);
    void StartFirmwareUpdateFromFile(const std::string& device_id);
    void ShowWifiDialog(const std::string& device_id);
    void StartWifiFirmwareUpdate(const std::string& device_id);
    void ServeLocalWifiFirmware(const std::string& device_id, const std::wstring& path,
                                const std::string& device_ip);
    void StartWifiFirmwareUpdateFromManifest(const std::string& device_id, const FirmwareManifest& manifest);
    void CheckDeviceFirmwareUpdates(std::string device_id);
    void CheckFirmwareReminders();
    bool RecordFirmwareReminder(const std::string& device_key, const std::string& version);
    const wchar_t* FirmwareUpdateUnavailableReason(const std::string& device_id,
                                                    const DeviceFirmwareInfo& info) const;
    void ShowFirmwareUpdatePrompt(std::string device_id, DeviceFirmwareInfo info);
    void ShowAppUpdateRequiredForFirmware(const std::string& minimum_version);
    void CheckForUpdates();
    /* Toggle the foreground app in/out of the switch whitelist. */
    void ToggleSavedApp(const std::string& device_id);
    void StartClientUpdate(const LatestReleaseInfo& release);
    void PairDevice(const std::string& device_id, std::uint64_t bluetooth_address,
                    BluetoothAddressKind address_kind, const std::string& name);
    void HandlePairingCompleted(const std::string& device_id, std::optional<DeviceInfo> info);
    void ShowNotification(const std::string& title, const std::string& body);
    std::wstring Utf16(const std::string& text) const;
    void DispatchToUi(std::function<void()> action);
    void PostToUi(std::function<void()> action);
    void ShutdownAndQuit();

    HINSTANCE instance_;
    HWND hwnd_ = nullptr;
    DWORD ui_thread_id_ = 0;
    UINT taskbar_created_message_ = 0;
    AppConfig config_;
    InputInjectorWin input_injector_;
    std::unique_ptr<VoiceStickCoordinator> coordinator_;
    std::shared_ptr<PairDeviceDialog> pair_device_dialog_;
    std::unique_ptr<SettingsDialog> settings_dialog_;
    bool winui_settings_running_ = false;
    std::unique_ptr<FirmwareUpdateDialog> firmware_update_dialog_;
    std::shared_ptr<WifiDialog> wifi_dialog_;
    std::unique_ptr<LocalHttpServer> http_server_;
    std::unique_ptr<OverlayWindow> overlay_;
    std::unique_ptr<SubtitleWindow> subtitles_;
    class BleCentralWin* ble_central_ = nullptr;
    std::string status_ = "Ready";
    int power_est_ma_ = -1;
    double power_session_mah_ = 0.0;
    int power_battery_percent_ = -1;
    std::string power_state_;
    std::vector<ConnectedDevice> connected_devices_;
    std::vector<std::string> paired_device_ids_;
    std::set<std::string> reconnecting_devices_;
    std::map<std::string, DeviceInfo> device_info_map_;
    std::unique_ptr<AgentBridge> agent_bridge_;
    std::map<std::string, DeviceBatteryStatus> battery_status_by_device_id_;
    std::map<std::string, DeviceFirmwareInfo> firmware_info_map_;
    std::uint64_t firmware_info_revision_ = 0;
    std::optional<std::string> manual_firmware_check_device_;
    std::set<std::pair<std::string, std::string>> seen_firmware_reminders_;
    std::set<std::string> shown_firmware_requirements_;
    std::optional<PairedDeviceEntry> pending_pairing_entry_;
    bool has_recoverable_input_ = false;
    bool is_shutting_down_ = false;
    bool is_tray_menu_open_ = false;
    bool is_showing_firmware_prompt_ = false;
    bool update_check_in_progress_ = false;
    bool client_update_in_progress_ = false;
};

} // namespace voicestick