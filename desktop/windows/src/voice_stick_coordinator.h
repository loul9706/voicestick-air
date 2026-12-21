#pragma once

#include "app_config.h"
#include "asr_protocol.h"
#include "ble_protocol.h"
#include "debug_audio_recorder.h"
#include "firmware_manifest.h"
#include "llm_translation_client.h"
#include "mouse_udp.h"
#include "ogg_opus_muxer.h"
#include "../../shared/shake_detector.h"
#include "../../shared/tilt_detector.h"

#include <atomic>
#include <set>
#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace voicestick {

struct ConnectedDevice {
    std::string id;
    std::string name;
    bool supports_firmware_update = false;
};

struct DeviceInfo {
    std::string device_id;
    std::string hardware;
    std::string firmware_version;
    std::optional<std::vector<std::string>> buttons;
};

struct FirmwareUpdateProgress {
    int written_bytes = 0;
    int total_bytes = 0;
    bool is_device_confirmed = false;
};

struct WifiNetwork {
    std::string ssid;
    int rssi = 0;
    bool secure = false;
    int channel = 0;
};

struct WifiStatusInfo {
    bool wifi_ready = false;
    bool connected = false;
    std::string ssid;
    std::string ip;
    int rssi = 0;
};

struct WifiEvent {
    std::string state;
    std::string ssid;
    std::string ip;
    std::string error_code;
};

class BleCentral {
public:
    virtual ~BleCentral() = default;
    virtual void Start() = 0;
    virtual void UpdatePairedDeviceIds(const std::vector<std::string>& ids) = 0;
    virtual void ConnectPairedDevice(const std::string& device_id,
                                     std::uint64_t bluetooth_address,
                                     BluetoothAddressKind address_kind,
                                     const std::string& name) = 0;
    // Connects while the device is in its pairing window and may replace
    // this computer's Bluetooth bond.
    virtual void PairDevice(const std::string& device_id,
                            std::uint64_t bluetooth_address,
                            BluetoothAddressKind address_kind,
                            const std::string& name) {
        ConnectPairedDevice(device_id, bluetooth_address, address_kind, name);
    }
    virtual void SetVoiceWindow(const std::string& device_id, bool active) {}
    virtual void SetDisplay(const std::string& scene,
                            const std::string& text,
                            const std::optional<std::string>& device_id) = 0;
    virtual void ConsumeConfirmationPress(const std::string& device_id) = 0;
    virtual void StartAudioIn(const std::string& device_id, InteractionMode mode) = 0;
    virtual void StopAudioIn(const std::string& device_id) = 0;
    virtual void StartImu(const std::string& device_id,
                          const std::string& axes,
                          int rate_hz,
                          int lease_ms) = 0;
    virtual void RenewImu(const std::string& device_id, int lease_ms) = 0;
    virtual void StopImu(const std::string& device_id) = 0;
    virtual void SetMouseNet(const std::string& device_id, const std::string& ip, int port) {}
    virtual void PlayAudioCue(const std::string& device_id, int kind) {}
    virtual void SetAudioVolume(const std::string& device_id, int volume) {}
    // ButtonRouter actions. Default no-ops keep simple test doubles working.
    virtual void SetMouseMode(const std::string& device_id, bool on) {}
    virtual void SetWheelMode(const std::string& device_id, bool on) {}
    /* Opt the device into tilt detection; only used while task switching. */
    virtual void SetTiltMode(const std::string& device_id, bool on) {}
    virtual void ToggleAudioCapture(const std::string& device_id) {}
    virtual std::vector<std::string> ConnectedReadyDeviceIds() const = 0;
    virtual void UpdateFirmware(ByteVector image,
                                const std::string& device_id,
                                std::function<void(FirmwareUpdateProgress)> progress,
                                std::function<void(bool, std::string)> completion) = 0;
    virtual void CancelFirmwareUpdate() = 0;
    virtual bool IsConnected(const std::string& device_id) const = 0;

    // Wireless (WiFi) provisioning and WiFi-delivered firmware update. These
    // have default implementations so simpler BleCentral implementations (and
    // the test fake) keep compiling; real transports that support WiFi override
    // them.
    virtual void WifiScan(const std::string& device_id,
                          std::function<void(bool, std::vector<WifiNetwork>, std::string)> completion,
                          bool saved = false) {
        if (completion) completion(false, {}, "该设备不支持 WiFi 扫描。");
    }
    virtual void WifiConnect(const std::string& device_id,
                             const std::string& ssid,
                             const std::string& password,
                             std::function<void(bool, std::string)> completion,
                             WifiAction action = WifiAction::Connect) {
        if (completion) completion(false, "该设备不支持 WiFi 配网。");
    }
    virtual void WifiDisconnect(const std::string& device_id,
                                std::function<void(bool, std::string)> completion) {
        if (completion) completion(false, "该设备不支持 WiFi 操作。");
    }
    virtual void WifiStatus(const std::string& device_id,
                            std::function<void(bool, WifiStatusInfo, std::string)> completion) {
        if (completion) completion(false, WifiStatusInfo{}, "该设备不支持 WiFi 状态查询。");
    }
    virtual void SetWifiEventListener(
        std::function<void(const std::string&, const WifiEvent&)> listener) {}
    virtual void UpdateFirmwareOverWifi(const std::string& device_id,
                                        const std::string& url,
                                        const std::string& sha256,
                                        std::uint32_t size,
                                        std::function<void(FirmwareUpdateProgress)> progress,
                                        std::function<void(bool, std::string)> completion) {
        if (completion) completion(false, "该设备不支持 WiFi 固件更新。");
    }

    virtual void CancelPendingConnect(const std::string& device_id) {}
    virtual void Shutdown() {}

    std::function<void(std::vector<ConnectedDevice>)> on_connection_change;
    std::function<void(std::string, std::string)> on_connection_error;
    std::function<void(std::string)> on_scan_error;
    std::function<void(std::string, DeviceInfoResult)> on_device_info;
    std::function<void(std::string, DeviceInfoResult)> on_device_ready;
    std::function<void(std::string, LegacyDeviceInfo)> on_legacy_device_info;
    std::function<void(std::string, DeviceBatteryStatus)> on_battery_changed;
    std::function<void(std::string, std::string, bool, std::uint32_t)> on_button_event;
    // device_id, button name ("primary"/"secondary"), gesture ("single"/"double"/"triple"/"long_start"/"long_up")
    std::function<void(std::string, std::string, std::string)> on_button_gesture;
    // device_id, tilt direction ("left"/"right"/"forward"/"back")
    std::function<void(std::string, std::string)> on_tilt_gesture;
    // Mouse-like focus mode events.
    std::function<void(std::string)> on_mouse_next;
    std::function<void(std::string)> on_mouse_prev;
    std::function<void(std::string)> on_mouse_confirm;
    std::function<void(std::string)> on_mouse_down;
    std::function<void(std::string)> on_mouse_up;
    std::function<void(std::string, int, int)> on_mouse_move;
    std::function<void(std::string, int)> on_mouse_wheel;
    std::function<void(std::string)> on_mouse_double;
    std::function<void(std::string, int, double, int, std::string)> on_power_stats;
    std::function<void(std::string)> on_heartbeat;
    std::function<void(std::string, bool)> on_mouse_mode;
    std::function<void(std::string)> on_input_gap;
    std::function<void(std::string, AudioStreamFrame)> on_audio_frame;
    std::function<void(std::string, ImuStreamFrame)> on_imu_frame;
    std::function<void(std::string, std::uint16_t, std::string)> on_stream_closed;
};

class AsrClient {
public:
    virtual ~AsrClient() = default;
    virtual bool Start(AsrSessionOptions options = {}) = 0;
    virtual void SendOggOpusChunk(std::span<const std::uint8_t> data, bool is_last) = 0;
    virtual void Cancel() = 0;
    virtual std::string LastStartError() const { return {}; }

    std::function<void(std::string)> on_partial;
    std::function<void(AsrSegment)> on_segment;
    std::function<void(AsrFinalResult)> on_final;
    std::function<void(std::string message, std::string partial_text)> on_error;
    std::function<void(std::string, std::string)> on_upgrade_url;
};

class VoiceStickUi {
public:
    virtual ~VoiceStickUi() = default;
    virtual void SetStatus(const std::string& status) = 0;
    virtual void SetPowerStats(int est_ma, double session_mah, int battery_percent,
                               const std::string& state) {}
    virtual void SetConnectedDevices(const std::vector<ConnectedDevice>& devices) = 0;
    virtual void SetDeviceInfo(const DeviceInfo& info) = 0;
    virtual void SetDeviceBatteryStatus(const std::string& device_id, const DeviceBatteryStatus& status) = 0;
    virtual void SetFirmwareInfo(const std::map<std::string, DeviceFirmwareInfo>& info_by_device_id,
                                 std::uint64_t revision) = 0;
    virtual void SetPairingError(const std::string& device_id, const std::string& message) = 0;
    virtual void SetPairedDeviceIds(const std::vector<std::string>& ids) = 0;
    virtual void SetHasRecoverableInput(bool has_recoverable_input) = 0;
    virtual void ShowListening(const OutputProfile& profile, const std::optional<std::string>& device_id) = 0;
    virtual void ShowPartial(const std::string& text, const std::optional<std::string>& device_id) = 0;
    virtual void ShowFinalCountdown(const std::string& text,
                                    const std::optional<std::string>& device_id,
                                    int duration_ms, std::function<void()> on_complete) = 0;
    virtual void ShowPausedFinal(const std::string& text, const std::optional<std::string>& device_id) = 0;
    virtual std::optional<std::string> EditedConfirmationText() const = 0;
    virtual void ConcealConfirmation() = 0;
    virtual void ShowPasteHere() = 0;
    virtual void ShowError(const std::string& text,
                           const std::optional<std::string>& device_id,
                           std::function<void()> on_complete) = 0;
    virtual void ShowCloudUpgrade(const std::string& message,
                                  const std::string& url,
                                  const std::optional<std::string>& device_id) = 0;
    virtual void HideOverlay(std::function<void()> on_hidden = {}) = 0;
    virtual void ShowSubtitle(const std::string& text,
                              const std::string& device_id,
                              OverlayThemeColor color) = 0;
    virtual void HideSubtitles() = 0;
};

class InputInjector {
public:
    virtual ~InputInjector() = default;
    virtual bool Paste(const std::string& text, bool press_enter) = 0;
    virtual bool PasteConfirmation(const std::string& text, bool press_enter, bool use_current_field,
                                   const std::function<void()>& conceal) = 0;
    virtual void CaptureConfirmationTarget() {}
    /* Whitelist app cycling for ButtonAction::kSwitchApp. The default returns
     * nullopt so platforms without the feature simply do nothing. */
    virtual std::optional<AppConfig::SavedApp> CaptureApp() { return std::nullopt; }
    virtual void ForgetApp(const std::string&) {}
    virtual std::optional<std::string> SwitchApp(const std::vector<AppConfig::SavedApp>&) {
        return std::nullopt;
    }
    // Records the current external foreground window (for "paste to selected field").
    virtual void NoteForeground() {}
    // Focus the next editable input field in the foreground window (cycles).
    virtual bool FocusNextInputField() { return false; }
    // Quick Alt+Tab (single switch).
    virtual void SwitchTask() {}
    // Hold-Alt task switcher: Begin holds Alt (switcher stays open), End releases
    // it to commit the selection.
    virtual void TaskSwitchBegin() {}
    virtual void TaskSwitchEnd() {}
    // Move selection in the task switcher (bare Tab / Shift+Tab, Alt held).
    virtual void TaskSwitchStep(bool forward) {}
    // Switch directly to next/previous window (Alt+Tab / Alt+Shift+Tab).
    virtual void TaskSwitchQuick(bool forward) {}
    // Mouse-like mode: press Enter (confirm the focused element).
    virtual void PressEnter() {}
    // Air-mouse: relative pointer move + mouse buttons + wheel.
    virtual void MouseMove(int dx, int dy) {}
    virtual void MouseButton(bool right) {}
    virtual void MouseWheel(int tips) {}
    virtual void MouseWheelAtCursor(int tips) { MouseWheel(tips); }
    virtual void MouseLeftDown() {}
    virtual void MouseLeftUp() {}
};

class VoiceStickCoordinator {
public:
    VoiceStickCoordinator(AppConfig config,
                          std::shared_ptr<BleCentral> ble,
                          std::unique_ptr<AsrClient> asr,
                          VoiceStickUi* ui,
                          InputInjector* input_injector,
                          std::function<std::unique_ptr<AsrClient>(const AppConfig&)> asr_factory = {},
                          std::function<void(std::function<void()>)> post_to_ui = {});
    ~VoiceStickCoordinator();

    void Start();
    void Shutdown();
    void HeartbeatWatchdogLoop();
    void UpdateConfig(AppConfig config);
    void SetSendConfirmationDuration(int duration_ms) { config_.send_confirmation_ms = duration_ms; }
    void ReconnectPairedDevices();
    void ConnectPairedDevice(const std::string& device_id,
                             std::uint64_t bluetooth_address,
                             BluetoothAddressKind address_kind,
                             const std::string& name);
    void PairDevice(const std::string& device_id,
                    std::uint64_t bluetooth_address,
                    BluetoothAddressKind address_kind,
                    const std::string& name);
    void ConfirmPairedDeviceIds(const std::vector<std::string>& device_ids, const std::string& device_id);
    void RemovePairedDevice(const std::string& device_id);
    void CancelPendingConnect(const std::string& device_id);
    bool RestoreLastInputConfirmation();
    // Polls the per-device button gesture detectors. Call about every 25 ms
    // from the UI thread so pending clicks and long presses are emitted.
    void PollButtonGestures(std::uint64_t now_ms = 0);
    // Records the last external foreground window so a manual paste can target
    // the field the user just selected even while our overlay is focused.
    void PollForeground();
    void ConfirmPendingPaste();
    // Mirror edits made in the desktop confirmation back to the device screen.
    void OnConfirmationDraftEdited(const std::string& text);
    void DismissPendingConfirmation();
    void CheckFirmwareUpdates();
    void CheckDeviceFirmwareUpdates(const std::string& device_id, std::function<void(DeviceFirmwareInfo)> completion);
    bool IsIdleForFirmwareReminder() const;
    void UpdateFirmwareFromLatest(const std::string& device_id,
                                  std::function<void(FirmwareUpdateProgress)> progress,
                                  std::function<void(bool, std::string)> completion,
                                  bool allow_same_or_older = false);
    void UpdateFirmwareFromFile(const std::string& device_id,
                                ByteVector image,
                                std::function<void(FirmwareUpdateProgress)> progress,
                                std::function<void(bool, std::string)> completion);
    void CancelFirmwareUpdate();
    void UpdateFirmwareOverWifi(const std::string& device_id,
                                const std::string& url,
                                const std::string& sha256,
                                std::uint32_t size,
                                std::function<void(FirmwareUpdateProgress)> progress,
                                std::function<void(bool, std::string)> completion);

    // Raised for actions the host application owns (open settings, toggle
    // interaction mode). Cancel/restore actions stay inside the coordinator.
    std::function<void(ButtonAction action, const std::string& device_id)> on_button_gesture_action;
    /* Toggle the foreground app in/out of the switch whitelist (ButtonAction::kSaveApp). */
    std::function<void(const std::string& device_id)> on_save_app;

private:
    enum class PendingPasteKind {
        kIdle,
        kWaitingToPaste,
        kPaused,
    };

    enum class SessionState {
        kReady,
        kRecording,
        kFinalizing,
        kPendingConfirmation,
        kPausedConfirmation,
        kError,
    };

    struct PendingPasteState {
        PendingPasteKind kind = PendingPasteKind::kIdle;
        std::string text;
        std::string confirmation_id;
        bool use_current_field = false;

        bool IsIdle() const { return kind == PendingPasteKind::kIdle; }
    };

    struct CaptureClock {
        explicit CaptureClock(std::uint32_t start_timestamp_ms = 0) : start_timestamp_ms_(start_timestamp_ms) {}

        void Observe(std::uint32_t timestamp_ms);
        void Stop(std::optional<std::uint32_t> timestamp_ms);
        double Duration() const { return duration_; }
        double DurationWithoutEnd() const;

    private:
        double ElapsedAt(std::uint32_t timestamp_ms) const;

        std::uint32_t start_timestamp_ms_;
        std::chrono::steady_clock::time_point host_start_ = std::chrono::steady_clock::now();
        double duration_ = 0;
        std::optional<double> duration_at_stop_;
    };

    struct SubtitleCycle {
        std::string device_id;
        std::uint32_t session_id = 0;
        CaptureClock capture_clock;
        std::unique_ptr<AsrClient> asr;
        OggOpusMuxer ogg_muxer{16000, 1};
        DebugAudioRecorder debug_audio_recorder{false, {}};
        int received_audio_frames = 0;
        std::optional<std::uint32_t> last_audio_seq;
        std::vector<ByteVector> buffered_ogg_chunks;
        bool asr_started = false;
        bool sent_final_audio_chunk = false;
        bool finished_final_text = false;
        bool waiting_for_audio_end = false;
        std::uint64_t audio_end_wait_generation = 0;
    };

    void ConfigureAsrCallbacks();
    void ConfigureSubtitleAsrCallbacks(SubtitleCycle* cycle);
    void HandleDeviceInfo(const DeviceInfoResult& info, const std::string& device_id);
    void HandleLegacyDeviceInfo(const LegacyDeviceInfo& info, const std::string& device_id);
    void HandleDeviceReady(const DeviceInfoResult& info, const std::string& device_id);
    void RestoreVoiceMode(const std::string& device_id);
    bool CanUseDeviceInput(const std::string& device_id);
    void HandleButtonEvent(const std::string& device_id, const std::string& button,
                           bool is_down, std::uint32_t timestamp_ms);
    void HandleButtonGesture(const std::string& device_id, const std::string& button,
                             const std::string& gesture);
    void FeedButtonGesture(const std::string& device_id, ButtonId button, bool is_down);
    void DispatchButtonGesture(const std::string& device_id, const ButtonGestureEvent& event);
    void ExecuteButtonAction(const std::string& device_id, ButtonAction action, ButtonGesture gesture);
    void ExecuteTiltAction(const std::string& device_id, TiltDirection direction);
    void HandleTiltGesture(const std::string& device_id, const std::string& direction);
    void HandleSecondaryButtonClick(const std::string& device_id);
    void HandlePrimaryButtonDown(std::uint32_t session_id, const std::string& device_id,
                                 std::uint32_t start_timestamp_ms);
    void HandleCaptureStop(std::uint32_t session_id, const std::string& device_id,
                           std::string_view reason, std::optional<std::uint32_t> timestamp_ms = {});
    void HandleAudioFrame(const AudioStreamFrame& frame, const std::string& device_id);
    void HandleImuFrame(const ImuStreamFrame& frame, const std::string& device_id);
    void HandleStreamClosed(const std::string& device_id, std::uint16_t stream_id, const std::string& reason);
    void StartShakeConfirmation(const std::string& device_id, const char* axes = "accel",
                                int rate_hz = 50);
    void StopShakeConfirmation();
    std::string UpdateLivePartial(const std::string& text);
    std::string FinalLiveText(const std::string& text) const;
    void ResetLivePartial();
    void HandleSubtitlePrimaryButtonDown(std::uint32_t session_id, const std::string& device_id,
                                         std::uint32_t start_timestamp_ms);
    void HandleSubtitleAudioFrame(const AudioStreamFrame& frame, std::uint32_t utterance_id, const std::string& device_id);
    void BeginWaitingForSubtitleAudioEnd(SubtitleCycle* cycle, std::string_view reason);
    void ScheduleSubtitleAudioEndTimeout(const std::string& device_id, std::uint32_t session_id);
    void CancelSubtitleAudioEndTimeout(SubtitleCycle* cycle);
    void FinishSubtitleAudioInput(SubtitleCycle* cycle);
    void SendSubtitleFinalOggChunkIfNeeded(const std::string& device_id, std::uint32_t session_id, double duration);
    void SendOrBufferSubtitleOggChunk(SubtitleCycle* cycle, const ByteVector& chunk,
                                      bool is_last, bool can_start_asr);
    bool StartSubtitleAsrAndFlushBufferedChunks(SubtitleCycle* cycle, bool last_chunk_is_final);
    void HandleDefiniteSegment(const AsrSegment& segment);
    void HandleSubtitleDefiniteSegment(const AsrSegment& segment, const std::string& device_id);
    void FinishSubtitleCycleWithFinalText(const std::string& device_id, std::uint32_t session_id,
                                          const AsrFinalResult& result);
    void FinishSubtitleCycleWithError(const std::string& device_id, std::uint32_t session_id,
                                      const std::string& message);
    void CancelSubtitleCycle(const std::string& device_id, std::uint32_t session_id, std::string_view reason);
    void FinishSubtitleCycle(const std::string& device_id, std::uint32_t session_id, bool hide_overlay);
    bool ShouldHideOverlayForFinishedSubtitleCycle(const std::string& device_id, std::uint32_t session_id) const;
    bool CanUpdateOverlayForSubtitleCycle(const std::string& device_id, std::uint32_t session_id) const;
    bool ShouldSendPartialToDevice() const;
    bool ShouldSendSubtitlePartialToDevice(const SubtitleCycle* cycle) const;
    SubtitleCycle* FindSubtitleCycle(const std::string& device_id, std::uint32_t session_id);
    SubtitleCycle* FindActiveSubtitleCycle(const std::string& device_id);
    bool IsActiveSubtitleCycle(const std::string& device_id, std::uint32_t session_id) const;
    bool HasActiveSubtitleSession(const std::string& device_id) const;
    void ClearActiveSubtitleSession(const std::string& device_id, std::uint32_t session_id);
    void CancelSubtitleCyclesForDevice(const std::string& device_id, std::string_view reason);
    void ShowSubtitleText(const std::string& text, const OutputProfile& profile, const std::string& device_id,
                          std::function<void(bool)> completion = {},
                          std::optional<std::uint32_t> session_id = std::nullopt);
    void TransformText(const std::string& text, const OutputProfile& profile,
                       std::function<void(bool, std::string)> completion);
    void BeginWaitingForAudioEnd(std::string_view reason);
    void ScheduleAudioEndTimeout(std::optional<std::uint32_t> session_id,
                                 std::optional<std::string> device_id);
    void CancelAudioEndTimeout();
    void SendFinalOggChunkIfNeeded(double recording_duration_seconds);
    void SendOrBufferOggChunk(const ByteVector& chunk, bool is_last, bool can_start_asr);
    bool StartAsrAndFlushBufferedChunks(bool last_chunk_is_final);
    void CancelShortRecording();
    void FinishWithFinalText(const AsrFinalResult& result);
    void FinishWithAsrError(const std::string& message, const std::string& partial_text = {});
    void RecoverFromAsrError(bool hide_overlay = true);
    void CompletePendingPaste(const std::string& text);
    void FinishPendingPaste(const std::string& text);
    void UseCurrentFieldForConfirmation();
    void RememberInput(const std::string& text);
    bool RestoreLastInputConfirmation(std::optional<std::string> device_id);
    bool HandleFrontButtonDuringPendingPaste(const std::string& device_id);
    void CancelPendingPaste(const std::string& device_id);
    void CancelRecognitionInProgress();
    void HandleDisconnectedCaptures();
    void FinishRecognitionCycle();
    using FirmwareFeedCompletion = std::function<void(const FirmwareManifest*, std::string_view)>;
    void CheckFirmwareFeed(std::string_view hardware, bool force, FirmwareFeedCompletion completion = {});
    void RefreshFirmwareAvailability();
    bool IsWaitingForFinalText() const;
    void SetSessionState(SessionState state, std::string_view reason);
    void EnterReady(std::string_view reason, bool hide_overlay = true);
    void EnterFinalizing(std::string_view reason);
    void EnterPendingConfirmation(const std::string& text, std::string_view reason);
    void EnterPausedConfirmation(const std::string& text, std::string_view reason);
    void EnterError(const std::string& message, std::string_view reason);
    void RefreshDeviceUiState(const std::string& device_id);
    void SendDisplayState(const std::string& state, const std::string& text,
                          const std::optional<std::string>& device_id);
    void SendUiStateForActiveDevice(const std::string& state, const std::string& text = "");
    OutputProfile OutputProfileForDevice(const std::optional<std::string>& device_id) const;
    OverlayThemeColor ThemeColorForDevice(const std::string& device_id) const;
    bool ShouldUseDefiniteSegments(const OutputProfile& profile) const;
    AsrSessionOptions SessionOptions(const OutputProfile& profile) const;

    AppConfig config_;
    std::shared_ptr<BleCentral> ble_;
    std::unique_ptr<AsrClient> asr_;
    std::function<std::unique_ptr<AsrClient>(const AppConfig&)> asr_factory_;
    LLMTranslationClient translator_;
    std::function<void(std::function<void()>)> post_to_ui_;
    VoiceStickUi* ui_;
    InputInjector* input_injector_;
    std::mutex audio_mutex_;
    OggOpusMuxer ogg_muxer_{16000, 1};
    DebugAudioRecorder debug_audio_recorder_;
    SessionState session_state_ = SessionState::kReady;
    std::optional<std::uint32_t> active_session_id_;
    std::optional<std::string> active_device_id_;
    CaptureClock capture_clock_;
    int received_audio_frames_ = 0;
    std::optional<std::uint32_t> last_audio_seq_;
    std::vector<ByteVector> buffered_ogg_chunks_;
    bool asr_started_ = false;
    bool sent_final_audio_chunk_ = false;
    bool pasted_final_text_ = false;
    bool requires_manual_confirmation_after_disconnect_ = false;
    std::atomic_bool waiting_for_audio_end_{false};
    std::atomic_uint64_t audio_end_wait_generation_{0};
    PendingPasteState pending_paste_state_;
    bool sending_confirmation_ = false;
    std::uint64_t confirmation_generation_ = 0;
    std::uint64_t text_transform_generation_ = 0;
    std::optional<std::string> last_recoverable_text_;
    std::optional<std::string> last_recoverable_device_id_;
    std::vector<std::string> paired_device_ids_;
    std::map<std::string, ButtonGestureDetector> button_gesture_detectors_;
    mutable std::mutex button_gesture_mutex_;
    std::map<std::string, std::uint32_t> active_capture_utterance_;
    std::uint32_t next_utterance_id_ = 1;
    std::map<std::string, DeviceImuCapabilities> device_imu_caps_;
    std::optional<std::string> shake_device_id_;
    bool mouse_mode_ = false;
    std::uint64_t mouse_move_log_ms_ = 0;
    std::unique_ptr<MouseUdpServer> mouse_udp_;
    std::uint64_t mouse_udp_log_ms_ = 0;
    double mouse_acc_x_ = 0.0;
    double mouse_acc_y_ = 0.0;
    ShakeDetector shake_detector_;
    TiltDetector tilt_detector_;
    std::chrono::steady_clock::time_point shake_ignore_until_{};
    std::atomic_uint64_t shake_renew_generation_{0};
    mutable std::mutex live_text_mutex_;
    std::string live_partial_raw_;
    std::string live_partial_display_;
    int live_trim_count_ = 0;
    std::vector<std::string> live_deleted_phrases_;  /* exact phrases removed by shake */
    // After a front-button paste/cancel confirmation, delay re-arming the mic
    // briefly so the same press's firmware "single click" (talk toggle) lands
    // while the audio stream is still closed and does not start a new recording.
    std::uint64_t suppress_reopen_until_ms_ = 0;
    bool task_switch_active_ = false;
    bool wheel_mode_active_ = false;
    std::uint64_t tilt_suppress_until_ms_ = 0;
    std::uint64_t tilt_last_log_ms_ = 0;
    std::map<std::string, DeviceFirmwareInfo> firmware_info_by_device_id_;
    struct FirmwareFeed {
        std::optional<FirmwareManifest> manifest;
        std::chrono::steady_clock::time_point next_check{};
        bool is_checking = false;
        std::string error_message;
        std::vector<FirmwareFeedCompletion> completions;
        std::thread worker;
    };
    std::map<std::string_view, FirmwareFeed> firmware_feeds_;
    std::uint64_t firmware_info_revision_ = 0;
    std::mutex firmware_mutex_;
    std::shared_ptr<std::atomic_bool> alive_{std::make_shared<std::atomic_bool>(true)};
    std::thread firmware_download_thread_;
    std::thread heartbeat_thread_;
    std::atomic_bool heartbeat_run_{false};
    std::mutex heartbeat_mutex_;
    std::map<std::string, std::uint64_t> heartbeat_last_ms_;
    std::set<std::string> heartbeat_missing_;
    std::mutex firmware_transfer_mutex_;
    bool firmware_download_in_flight_ = false;
    bool firmware_download_cancelled_ = false;
    bool is_showing_asr_error_ = false;
    bool is_shutdown_ = false;
    std::map<std::pair<std::string, std::uint32_t>, std::unique_ptr<SubtitleCycle>> subtitle_cycles_;
    std::map<std::string, std::uint32_t> active_subtitle_sessions_;
    static constexpr double kMinimumRecordingDurationSeconds = 0.5;
    static constexpr std::chrono::milliseconds kAudioEndTimeout{1000};
    static constexpr std::chrono::hours kFirmwareManifestCacheDuration{24};
    static constexpr std::chrono::minutes kFirmwareManifestRetryDelay{5};
};

} // namespace voicestick
