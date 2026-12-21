#include "wifi_dialog.h"

#include "dpi_util.h"

#include <CommCtrl.h>

#include <cstddef>
#include <utility>

namespace voicestick {

namespace {

std::wstring Utf16(std::string_view text) {
    if (text.empty()) return {};
    const int len = MultiByteToWideChar(CP_UTF8, 0, text.data(),
                                        static_cast<int>(text.size()), nullptr, 0);
    if (len <= 0) return {};
    std::wstring wide(static_cast<std::size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), wide.data(), len);
    return wide;
}

std::string Utf8(const std::wstring& text) {
    if (text.empty()) return {};
    const int len = WideCharToMultiByte(CP_UTF8, 0, text.data(),
                                        static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    if (len <= 0) return {};
    std::string utf8(static_cast<std::size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                        utf8.data(), len, nullptr, nullptr);
    return utf8;
}

std::wstring GetControlText(HWND control) {
    if (!control) return {};
    const int length = GetWindowTextLengthW(control);
    if (length <= 0) return {};
    std::wstring text(static_cast<std::size_t>(length) + 1, L'\0');
    const int copied = GetWindowTextW(control, text.data(), length + 1);
    text.resize(copied > 0 ? static_cast<std::size_t>(copied) : 0);
    return text;
}

void AlignDialogData(std::vector<BYTE>* buffer, std::size_t alignment) {
    while (buffer->size() % alignment != 0) buffer->push_back(0);
}

void AppendDialogData(std::vector<BYTE>* buffer, const void* data, std::size_t size) {
    const auto* bytes = static_cast<const BYTE*>(data);
    buffer->insert(buffer->end(), bytes, bytes + size);
}

void AppendDialogWord(std::vector<BYTE>* buffer, WORD value) {
    AppendDialogData(buffer, &value, sizeof(value));
}

void AppendDialogWideString(std::vector<BYTE>* buffer, const wchar_t* text) {
    while (text && *text) {
        AppendDialogWord(buffer, static_cast<WORD>(*text));
        ++text;
    }
    AppendDialogWord(buffer, 0);
}

} // namespace

WifiDialog::WifiDialog(HINSTANCE instance, HWND owner, BleCentral* ble, std::string device_id)
    : instance_(instance), owner_(owner), ble_(ble), device_id_(std::move(device_id)) {}

WifiDialog::~WifiDialog() {
    if (hwnd_) {
        SetWindowLongPtrW(hwnd_, DWLP_USER, 0);
        DestroyWindow(hwnd_);
    }
    if (ui_font_) DeleteObject(ui_font_);
}

void WifiDialog::Show() {
    if (hwnd_) {
        ShowWindow(hwnd_, SW_SHOW);
        SetForegroundWindow(hwnd_);
        return;
    }

    INITCOMMONCONTROLSEX controls{};
    controls.dwSize = sizeof(controls);
    controls.dwICC = ICC_STANDARD_CLASSES;
    InitCommonControlsEx(&controls);

    hwnd_ = CreateDialogIndirectParamW(instance_, BuildDialogTemplate(), owner_,
                                       WifiDialog::DialogProc,
                                       reinterpret_cast<LPARAM>(this));
    if (!hwnd_) return;
    ShowWindow(hwnd_, SW_SHOW);
    SetForegroundWindow(hwnd_);
}

void WifiDialog::InitListener() {
    if (!ble_) return;
    std::weak_ptr<WifiDialog> weak = weak_from_this();
    const std::string device_id = device_id_;
    ble_->SetWifiEventListener([weak, device_id](const std::string& incoming_device, const WifiEvent& event) {
        if (incoming_device != device_id) return;
        auto self = weak.lock();
        if (!self || !self->hwnd_) return;
        auto* copy = new WifiEvent(event);
        if (!PostMessageW(self->hwnd_, kWifiEventMessage, 0, reinterpret_cast<LPARAM>(copy))) {
            delete copy;
        }
    });
}

void WifiDialog::StartScan(bool saved) {
    if (scanning_) return;
    scanning_ = true;
    showing_saved_ = saved;
    EnableWindow(saved_button_, FALSE);
    EnableWindow(forget_button_, FALSE);
    SetText(password_edit_, L"");
    EnableWindow(scan_button_, FALSE);
    SetText(status_label_, saved ? L"正在读取设备保存的网络…" : L"正在扫描附近网络…");
    SendMessageW(network_list_, LB_RESETCONTENT, 0, 0);
    networks_.clear();
    if (!ble_) {
        scanning_ = false;
        EnableWindow(saved_button_, TRUE);
        EnableWindow(scan_button_, TRUE);
        SetText(status_label_, L"蓝牙未就绪，无法扫描。");
        return;
    }
    std::weak_ptr<WifiDialog> weak = weak_from_this();
    ble_->WifiScan(device_id_, [weak](bool ok, std::vector<WifiNetwork> nets, std::string error) {
        if (auto self = weak.lock()) self->OnNetworks(ok, nets, error);
    }, saved);
}

void WifiDialog::OnNetworks(bool ok, const std::vector<WifiNetwork>& networks, const std::string& error) {
    if (!hwnd_) return;
    scanning_ = false;
    EnableWindow(scan_button_, TRUE);
    SendMessageW(network_list_, LB_RESETCONTENT, 0, 0);
    EnableWindow(saved_button_, TRUE);
    networks_ = networks;
    for (const auto& network : networks_) {
        std::wstring line = Utf16(network.ssid);
        if (line.empty()) line = L"(未命名网络)";
        if (!showing_saved_) {
            line += L"    " + std::to_wstring(network.rssi) + L" dBm";
            if (network.secure) line += L"    加密";
        }
        SendMessageW(network_list_, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(line.c_str()));
    }
    if (!ok) {
        if (showing_saved_ && error == "unknown method")
            SetText(status_label_, L"当前固件不支持多网络管理，请先升级设备固件。");
        else
            SetText(status_label_, L"读取失败：" + Utf16(error));
    } else if (showing_saved_) {
        SetText(status_label_, networks_.empty() ? L"设备还没有保存网络。" :
            L"已保存网络（最多 8 个）。选择后可留空密码连接，或输入新密码更新。");
    } else if (networks_.empty()) {
        SetText(status_label_, L"未发现可用网络，请靠近路由器后重试。");
    } else {
        SetText(status_label_, L"扫描完成，共 " + std::to_wstring(networks_.size()) + L" 个网络。");
    }
}

void WifiDialog::OnNetworkSelectionChanged() {
    const int index = static_cast<int>(SendMessageW(network_list_, LB_GETCURSEL, 0, 0));
    if (index < 0 || static_cast<std::size_t>(index) >= networks_.size()) return;
    SetText(ssid_edit_, Utf16(networks_[static_cast<std::size_t>(index)].ssid));
    SetText(password_edit_, L"");
    EnableWindow(forget_button_, showing_saved_);
    SetFocus(password_edit_);
}

void WifiDialog::ForgetSelected() {
    const auto index = SendMessageW(network_list_, LB_GETCURSEL, 0, 0);
    if (!ble_ || !showing_saved_ || index < 0 || static_cast<size_t>(index) >= networks_.size()) return;
    const auto ssid = networks_[index].ssid;
    std::wstring message = L"从设备忘记“" + Utf16(ssid) + L"”？若正在使用该网络，设备会断开并尝试其他已保存网络。";
    if (MessageBoxW(hwnd_, message.c_str(), L"忘记网络", MB_YESNO | MB_DEFBUTTON2 | MB_ICONQUESTION) != IDYES) return;
    if (!ble_ || !hwnd_) return;
    EnableWindow(forget_button_, FALSE);
    std::weak_ptr<WifiDialog> weak = weak_from_this();
    ble_->WifiConnect(device_id_, ssid, {}, [weak](bool ok, std::string error) {
        if (auto self = weak.lock(); self && self->hwnd_ && !ok) {
            self->SetText(self->status_label_, L"忘记失败：" + Utf16(error));
            EnableWindow(self->forget_button_, TRUE);
        }
    }, WifiAction::Forget);
}

void WifiDialog::ConnectSelected() {
    if (!ble_) {
        SetText(status_label_, L"蓝牙未就绪，无法连接。");
        return;
    }
    const std::wstring ssid = GetControlText(ssid_edit_);
    if (ssid.empty()) {
        SetText(status_label_, L"请先选择或输入网络名称。");
        SetFocus(ssid_edit_);
        return;
    }
    const std::wstring password = GetControlText(password_edit_);
    EnableWindow(connect_button_, FALSE);
    SetText(status_label_, L"正在连接 " + ssid + L"…");
    std::weak_ptr<WifiDialog> weak = weak_from_this();
    const auto index = SendMessageW(network_list_, LB_GETCURSEL, 0, 0);
    const bool reuse = showing_saved_ && password.empty() && index >= 0 &&
        static_cast<size_t>(index) < networks_.size() && networks_[index].ssid == Utf8(ssid);
    ble_->WifiConnect(device_id_, Utf8(ssid), Utf8(password),
                      [weak](bool ok, std::string error) {
                          if (auto self = weak.lock()) self->OnConnectResult(ok, error);
                      }, reuse ? WifiAction::JoinSaved : WifiAction::Connect);
}

void WifiDialog::OnConnectResult(bool ok, const std::string& error) {
    if (!hwnd_) return;
    if (!ok) {
        EnableWindow(connect_button_, TRUE);
        SetText(status_label_, L"连接请求失败：" + Utf16(error));
    }
    // On success we wait for the wifi.changed event to report the final state.
}

void WifiDialog::Disconnect() {
    if (!ble_) return;
    EnableWindow(disconnect_button_, FALSE);
    SetText(status_label_, L"正在断开连接…");
    std::weak_ptr<WifiDialog> weak = weak_from_this();
    ble_->WifiDisconnect(device_id_, [weak](bool ok, std::string error) {
        if (auto self = weak.lock()) self->OnDisconnectResult(ok, error);
    });
}

void WifiDialog::OnDisconnectResult(bool ok, const std::string& error) {
    if (!hwnd_) return;
    if (!ok) {
        SetText(status_label_, L"断开失败：" + Utf16(error));
        EnableWindow(disconnect_button_, TRUE);
    }
}

void WifiDialog::ApplyWifiEvent(const WifiEvent& event) {
    if (!hwnd_) return;
    const std::wstring ssid = Utf16(event.ssid);
    if (event.state == "forgotten") {
        SetText(ssid_edit_, L"");
        StartScan(true);
    } else if (event.state == "save_failed") {
        SetText(status_label_, L"设备未能写入网络配置，请重试。");
    } else if (event.state == "connecting") {
        SetText(status_label_, ssid.empty() ? L"正在连接…" : L"正在连接 " + ssid + L"…");
        UpdateConnectionUi(L"connecting");
    } else if (event.state == "connected") {
        std::wstring text = ssid.empty() ? L"已连接 WiFi。" : L"已连接到 " + ssid + L"。";
        if (!event.ip.empty()) text += L"  IP：" + Utf16(event.ip);
        SetText(status_label_, text);
        if (!ssid.empty()) SetText(ssid_edit_, ssid);
        UpdateConnectionUi(L"connected");
    } else if (event.state == "failed") {
        std::wstring reason = Utf16(event.error_code);
        std::wstring text = L"连接失败";
        if (!reason.empty()) text += L"（" + reason + L"）";
        text += L"，请检查密码或稍后重试。";
        SetText(status_label_, text);
        UpdateConnectionUi(L"failed");
    } else if (event.state == "disconnected") {
        SetText(status_label_, L"WiFi 已断开。");
        UpdateConnectionUi(L"disconnected");
    }
}

void WifiDialog::UpdateConnectionUi(const std::wstring& state) {
    if (state == L"connecting") {
        EnableWindow(connect_button_, FALSE);
        EnableWindow(disconnect_button_, TRUE);
    } else if (state == L"connected") {
        EnableWindow(connect_button_, TRUE);
        EnableWindow(disconnect_button_, TRUE);
    } else {
        EnableWindow(connect_button_, TRUE);
        EnableWindow(disconnect_button_, FALSE);
    }
}

void WifiDialog::CloseDialog() {
    if (ble_) {
        ble_->SetWifiEventListener(nullptr);
        ble_ = nullptr;
    }
    if (on_close) on_close();
    if (hwnd_) {
        DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
}

INT_PTR CALLBACK WifiDialog::DialogProc(HWND hwnd, UINT message, WPARAM w_param, LPARAM l_param) {
    auto* dialog = reinterpret_cast<WifiDialog*>(GetWindowLongPtrW(hwnd, DWLP_USER));
    if (message == WM_INITDIALOG) {
        dialog = reinterpret_cast<WifiDialog*>(l_param);
        SetWindowLongPtrW(hwnd, DWLP_USER, reinterpret_cast<LONG_PTR>(dialog));
        dialog->hwnd_ = hwnd;
        dialog->dpi_ = GetDpiForHwnd(hwnd);
        dialog->BuildUi();
        dialog->CenterWindow();
        dialog->InitListener();
        dialog->StartScan();
        return TRUE;
    }
    return dialog ? dialog->HandleMessage(message, w_param, l_param) : FALSE;
}

INT_PTR WifiDialog::HandleMessage(UINT message, WPARAM w_param, LPARAM l_param) {
    switch (message) {
    case WM_COMMAND:
        switch (LOWORD(w_param)) {
        case kSavedId:
            StartScan(true);
            return TRUE;
        case kForgetId:
            ForgetSelected();
            return TRUE;
        case kScanId:
            StartScan();
            return TRUE;
        case kConnectId:
            ConnectSelected();
            return TRUE;
        case kDisconnectId:
            Disconnect();
            return TRUE;
        case kCloseId:
            CloseDialog();
            return TRUE;
        case kNetworkListId:
            if (HIWORD(w_param) == LBN_SELCHANGE) {
                OnNetworkSelectionChanged();
                return TRUE;
            }
            if (HIWORD(w_param) == LBN_DBLCLK) {
                OnNetworkSelectionChanged();
                ConnectSelected();
                return TRUE;
            }
            return TRUE;
        default:
            break;
        }
        break;
    case kWifiEventMessage: {
        auto* event = reinterpret_cast<WifiEvent*>(l_param);
        if (event) {
            ApplyWifiEvent(*event);
            delete event;
        }
        return TRUE;
    }
    case WM_CLOSE:
        CloseDialog();
        return TRUE;
    case WM_DPICHANGED: {
        UINT new_dpi = HIWORD(w_param);
        if (new_dpi != 0 && new_dpi != dpi_) {
            dpi_ = new_dpi;
            auto* rect = reinterpret_cast<const RECT*>(l_param);
            SetWindowPos(hwnd_, nullptr, rect->left, rect->top,
                         rect->right - rect->left, rect->bottom - rect->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
            BuildUi();
        }
        return TRUE;
    }
    case WM_DESTROY:
        hwnd_ = nullptr;
        DestroyControls();
        return TRUE;
    }
    return FALSE;
}

LPCDLGTEMPLATE WifiDialog::BuildDialogTemplate() {
    dialog_template_.clear();
    AlignDialogData(&dialog_template_, 4);

    DLGTEMPLATE dialog{};
    dialog.style = WS_POPUP | WS_CAPTION | WS_SYSMENU | DS_MODALFRAME | DS_SETFONT;
    dialog.dwExtendedStyle = WS_EX_DLGMODALFRAME | WS_EX_WINDOWEDGE;
    dialog.cdit = 0;
    dialog.x = 0;
    dialog.y = 0;
    dialog.cx = 250;
    dialog.cy = 190;
    AppendDialogData(&dialog_template_, &dialog, sizeof(dialog));
    AppendDialogWord(&dialog_template_, 0);
    AppendDialogWord(&dialog_template_, 0);
    AppendDialogWideString(&dialog_template_, L"WiFi 配网");
    AppendDialogWord(&dialog_template_, 9);
    AppendDialogWideString(&dialog_template_, L"Microsoft YaHei UI");
    return reinterpret_cast<LPCDLGTEMPLATE>(dialog_template_.data());
}

void WifiDialog::BuildUi() {
    DestroyControls();

    const DWORD style = static_cast<DWORD>(GetWindowLongPtrW(hwnd_, GWL_STYLE));
    const DWORD ex_style = static_cast<DWORD>(GetWindowLongPtrW(hwnd_, GWL_EXSTYLE));
    RECT desired{0, 0, Dp(kClientWidth), Dp(kClientHeight)};
    AdjustWindowRectExForDpi(&desired, style, FALSE, ex_style, dpi_);
    SetWindowPos(hwnd_, nullptr, 0, 0, desired.right - desired.left,
                 desired.bottom - desired.top, SWP_NOMOVE | SWP_NOZORDER);

    ui_font_ = CreateUiFont(dpi_);
    const HFONT font = ui_font_;
    auto remember = [&](HWND control) {
        if (control) {
            all_controls_.push_back(control);
            SendMessageW(control, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
        }
        return control;
    };

    status_label_ = remember(CreateWindowExW(0, L"STATIC", L"正在扫描附近网络…",
                                             WS_CHILD | WS_VISIBLE, Dp(20), Dp(14), Dp(420), Dp(40),
                                             hwnd_, nullptr, instance_, nullptr));
    scan_button_ = remember(CreateWindowExW(0, L"BUTTON", L"扫描网络",
                                            WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                            Dp(20), Dp(58), Dp(100), Dp(28), hwnd_,
                                            reinterpret_cast<HMENU>(static_cast<INT_PTR>(kScanId)),
                                            instance_, nullptr));
    saved_button_ = remember(CreateWindowExW(0, L"BUTTON", L"已保存网络",
        WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, Dp(135), Dp(58), Dp(112), Dp(28), hwnd_,
        reinterpret_cast<HMENU>(static_cast<INT_PTR>(kSavedId)), instance_, nullptr));
    forget_button_ = remember(CreateWindowExW(0, L"BUTTON", L"忘记所选网络",
        WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, Dp(308), Dp(58), Dp(132), Dp(28), hwnd_,
        reinterpret_cast<HMENU>(static_cast<INT_PTR>(kForgetId)), instance_, nullptr));
    EnableWindow(forget_button_, FALSE);
    network_list_ = remember(CreateWindowExW(0, L"LISTBOX", L"",
                                             WS_CHILD | WS_VISIBLE | WS_BORDER | WS_VSCROLL |
                                                 LBS_NOTIFY | LBS_NOINTEGRALHEIGHT,
                                             Dp(20), Dp(92), Dp(420), Dp(130), hwnd_,
                                             reinterpret_cast<HMENU>(static_cast<INT_PTR>(kNetworkListId)),
                                             instance_, nullptr));
    ssid_label_ = remember(CreateWindowExW(0, L"STATIC", L"网络名称",
                                           WS_CHILD | WS_VISIBLE, Dp(20), Dp(234), Dp(84), Dp(22),
                                           hwnd_, nullptr, instance_, nullptr));
    ssid_edit_ = remember(CreateWindowExW(0, L"EDIT", L"",
                                          WS_CHILD | WS_VISIBLE | WS_BORDER | ES_AUTOHSCROLL,
                                          Dp(108), Dp(230), Dp(210), Dp(26), hwnd_, nullptr,
                                          instance_, nullptr));
    password_label_ = remember(CreateWindowExW(0, L"STATIC", L"密码",
                                               WS_CHILD | WS_VISIBLE, Dp(20), Dp(266), Dp(84), Dp(22),
                                               hwnd_, nullptr, instance_, nullptr));
    password_edit_ = remember(CreateWindowExW(0, L"EDIT", L"",
                                              WS_CHILD | WS_VISIBLE | WS_BORDER | ES_PASSWORD |
                                                  ES_AUTOHSCROLL,
                                              Dp(108), Dp(262), Dp(210), Dp(26), hwnd_, nullptr,
                                              instance_, nullptr));
    connect_button_ = remember(CreateWindowExW(0, L"BUTTON", L"连接",
                                               WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                               Dp(20), Dp(300), Dp(100), Dp(30), hwnd_,
                                               reinterpret_cast<HMENU>(static_cast<INT_PTR>(kConnectId)),
                                               instance_, nullptr));
    disconnect_button_ = remember(CreateWindowExW(0, L"BUTTON", L"断开",
                                                  WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                                  Dp(130), Dp(300), Dp(100), Dp(30), hwnd_,
                                                  reinterpret_cast<HMENU>(static_cast<INT_PTR>(kDisconnectId)),
                                                  instance_, nullptr));
    close_button_ = remember(CreateWindowExW(0, L"BUTTON", L"关闭",
                                             WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                             Dp(340), Dp(300), Dp(100), Dp(30), hwnd_,
                                             reinterpret_cast<HMENU>(static_cast<INT_PTR>(kCloseId)),
                                             instance_, nullptr));
    EnableWindow(disconnect_button_, FALSE);
}

void WifiDialog::DestroyControls() {
    for (HWND control : all_controls_) {
        if (control && IsWindow(control)) DestroyWindow(control);
    }
    all_controls_.clear();
    status_label_ = nullptr;
    saved_button_ = nullptr;
    forget_button_ = nullptr;
    scan_button_ = nullptr;
    network_list_ = nullptr;
    ssid_label_ = nullptr;
    ssid_edit_ = nullptr;
    password_label_ = nullptr;
    password_edit_ = nullptr;
    connect_button_ = nullptr;
    disconnect_button_ = nullptr;
    close_button_ = nullptr;
    if (ui_font_) {
        DeleteObject(ui_font_);
        ui_font_ = nullptr;
    }
}

void WifiDialog::CenterWindow() {
    RECT window_rect{};
    GetWindowRect(hwnd_, &window_rect);
    const int window_width = window_rect.right - window_rect.left;
    const int window_height = window_rect.bottom - window_rect.top;
    RECT work_area = GetWorkAreaForWindow(hwnd_);
    const int x = work_area.left + ((work_area.right - work_area.left) - window_width) / 2;
    const int y = work_area.top + ((work_area.bottom - work_area.top) - window_height) / 2;
    SetWindowPos(hwnd_, nullptr, x, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
}

void WifiDialog::SetText(HWND control, const std::wstring& text) {
    if (control) SetWindowTextW(control, text.c_str());
}

int WifiDialog::Dp(int px) const { return voicestick::ScalePx(px, dpi_); }

} // namespace voicestick
