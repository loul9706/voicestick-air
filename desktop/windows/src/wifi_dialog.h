#pragma once

#include "voice_stick_coordinator.h"

#include <Windows.h>

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace voicestick {

// Modal-ish WiFi provisioning dialog (non-blocking, owns its own window). It
// scans nearby networks, fills the SSID field from a selected list entry, sends
// connect/disconnect RPCs through BleCentral and reflects WiFi state events.
class WifiDialog : public std::enable_shared_from_this<WifiDialog> {
public:
    WifiDialog(HINSTANCE instance, HWND owner, BleCentral* ble, std::string device_id);
    ~WifiDialog();

    void Show();
    HWND hwnd() const { return hwnd_; }

    std::function<void()> on_close;

private:
    static INT_PTR CALLBACK DialogProc(HWND hwnd, UINT message, WPARAM w_param, LPARAM l_param);
    INT_PTR HandleMessage(UINT message, WPARAM w_param, LPARAM l_param);
    LPCDLGTEMPLATE BuildDialogTemplate();
    void BuildUi();
    void DestroyControls();
    void CenterWindow();
    void SetText(HWND control, const std::wstring& text);
    int Dp(int px) const;

    void InitListener();
    void StartScan(bool saved = false);
    void ForgetSelected();
    void OnNetworks(bool ok, const std::vector<WifiNetwork>& networks, const std::string& error);
    void OnConnectResult(bool ok, const std::string& error);
    void OnDisconnectResult(bool ok, const std::string& error);
    void OnNetworkSelectionChanged();
    void ConnectSelected();
    void Disconnect();
    void ApplyWifiEvent(const WifiEvent& event);
    void UpdateConnectionUi(const std::wstring& state);
    void CloseDialog();

    HINSTANCE instance_;
    HWND owner_;
    HWND hwnd_ = nullptr;
    BleCentral* ble_ = nullptr;
    std::string device_id_;

    HWND status_label_ = nullptr;
    HWND saved_button_ = nullptr;
    HWND forget_button_ = nullptr;
    bool showing_saved_ = false;
    HWND scan_button_ = nullptr;
    HWND network_list_ = nullptr;
    HWND ssid_label_ = nullptr;
    HWND ssid_edit_ = nullptr;
    HWND password_label_ = nullptr;
    HWND password_edit_ = nullptr;
    HWND connect_button_ = nullptr;
    HWND disconnect_button_ = nullptr;
    HWND close_button_ = nullptr;

    HFONT ui_font_ = nullptr;
    UINT dpi_ = 96;
    bool scanning_ = false;
    std::vector<WifiNetwork> networks_;
    std::vector<BYTE> dialog_template_;
    std::vector<HWND> all_controls_;

    static constexpr int kClientWidth = 460;
    static constexpr int kClientHeight = 380;
    static constexpr UINT kSavedId = 206;
    static constexpr UINT kForgetId = 207;
    static constexpr UINT kScanId = 201;
    static constexpr UINT kConnectId = 202;
    static constexpr UINT kDisconnectId = 203;
    static constexpr UINT kCloseId = 204;
    static constexpr UINT kNetworkListId = 205;
    static constexpr UINT kWifiEventMessage = WM_APP + 0x40;
};

} // namespace voicestick
