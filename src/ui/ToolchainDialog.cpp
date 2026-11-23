// SPDX-License-Identifier: MIT
// Toolchain manager dialog implementation using native Win32 controls.
#include "ui/ToolchainDialog.hpp"

#include <commdlg.h>

#include <algorithm>
#include <cstdio>

#include "core/Encoding.hpp"
#include "toolchain/ToolchainTypes.hpp"

#pragma comment(lib, "comdlg32.lib")

namespace npide::ui {
namespace {

constexpr int kIdList = 1100;
constexpr int kIdRefresh = 1001;
constexpr int kIdActivate = 1002;
constexpr int kIdBrowse = 1003;
constexpr int kIdDebugPreset = 1004;
constexpr int kIdReleasePreset = 1005;
constexpr int kIdClose = 1006;
constexpr int kIdFlags = 1200;
constexpr int kIdActiveLabel = 1300;
constexpr int kIdStatus = 1301;

std::wstring Wide(std::string_view text) { return Utf8ToWide(text); }

std::wstring TrustBadge(TrustLevel level) {
    switch (level) {
        case TrustLevel::L1System: return L"[L1 官方/系统]";
        case TrustLevel::L2User: return L"[L2 用户工具链]";
        case TrustLevel::L3Untrusted:
        default: return L"[L3 手动/高风险]";
    }
}

std::wstring DescribeToolchain(const ToolchainInfo& info) {
    std::wstring text = Wide(info.name);
    if (!info.version.empty()) text += L"  ·  " + Wide(info.version);
    if (info.arch != TargetArch::Unknown) {
        text += L"  ·  ";
        text += Wide(ToString(info.arch));
    }
    text += L"  ";
    text += TrustBadge(info.trust);
    if (!info.installSource.empty()) text += L"  ·  " + Wide(info.installSource);
    if (info.environmentCached) text += L"  ·  环境缓存就绪";
    return text;
}

}  // namespace

ToolchainDialog::~ToolchainDialog() { close(); }

bool ToolchainDialog::initialize(HINSTANCE instance) {
    instance_ = instance;
    WNDCLASSEXW windowClass{};
    windowClass.cbSize = sizeof(windowClass);
    windowClass.style = CS_HREDRAW | CS_VREDRAW;
    windowClass.lpfnWndProc = &ToolchainDialog::StaticWndProc;
    windowClass.hInstance = instance;
    windowClass.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
    windowClass.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    windowClass.lpszClassName = kWindowClass;
    if (::RegisterClassExW(&windowClass) == 0) {
        const DWORD error = ::GetLastError();
        if (error != ERROR_CLASS_ALREADY_EXISTS) return false;
    }
    return true;
}

void ToolchainDialog::show(HWND parent, std::shared_ptr<const ToolchainSnapshot> snapshot,
                           const std::string& activeToolchainId) {
    snapshot_ = std::move(snapshot);
    activeId_ = activeToolchainId;
    parent_ = parent;
    if (hwnd_ != nullptr) {
        populateList();
        setRefreshing(refreshing_);
        if (flagsEdit_ != nullptr && !customFlags_.empty()) {
            updatingFlags_ = true;
            ::SetWindowTextW(flagsEdit_, Utf8ToWide(customFlags_).c_str());
            updatingFlags_ = false;
        }
        ::ShowWindow(hwnd_, SW_SHOWNORMAL);
        ::SetForegroundWindow(hwnd_);
        return;
    }
    const UINT dpi = parent != nullptr ? ::GetDpiForWindow(parent) : 96;
    const int width = ::MulDiv(780, static_cast<int>(dpi), 96);
    const int height = ::MulDiv(540, static_cast<int>(dpi), 96);
    RECT parentRect{};
    int left = 200;
    int top = 150;
    if (parent != nullptr && ::GetWindowRect(parent, &parentRect)) {
        left = parentRect.left + 60;
        top = parentRect.top + 60;
    }
    hwnd_ = ::CreateWindowExW(WS_EX_DLGMODALFRAME, kWindowClass, L"工具链管理器",
                              WS_OVERLAPPEDWINDOW & ~WS_MAXIMIZEBOX & ~WS_MINIMIZEBOX,
                              left, top, width, height, parent, nullptr, instance_, this);
    if (hwnd_ == nullptr) return;
    ::ShowWindow(hwnd_, SW_SHOWNORMAL);
    ::SetForegroundWindow(hwnd_);
}

void ToolchainDialog::close() {
    if (hwnd_ != nullptr) {
        ::DestroyWindow(hwnd_);
        hwnd_ = nullptr;
        list_ = nullptr;
        titleLabel_ = nullptr;
        statusLabel_ = nullptr;
        flagsEdit_ = nullptr;
    }
}

bool ToolchainDialog::visible() const { return hwnd_ != nullptr && ::IsWindowVisible(hwnd_) != 0; }

void ToolchainDialog::createControls() {
    const UINT dpi = hwnd_ != nullptr ? ::GetDpiForWindow(hwnd_) : 96;
    const auto scale = [dpi](int value) { return ::MulDiv(value, static_cast<int>(dpi), 96); };
    const DWORD buttonStyle = WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON;
    ::CreateWindowW(L"STATIC", L"已探测的主机工具链（L1/L2 自动嗅探，L3 需手动确认）",
                    WS_CHILD | WS_VISIBLE, scale(14), scale(12), scale(650), scale(20), hwnd_,
                    nullptr, instance_, nullptr);
    list_ = ::CreateWindowExW(WS_EX_CLIENTEDGE, L"LISTBOX", L"",
                              WS_CHILD | WS_VISIBLE | WS_VSCROLL | LBS_NOTIFY |
                                  LBS_NOINTEGRALHEIGHT,
                              scale(14), scale(36), scale(740), scale(250), hwnd_,
                              reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdList)), instance_,
                              nullptr);
    titleLabel_ = ::CreateWindowW(L"STATIC", L"", WS_CHILD | WS_VISIBLE, scale(14), scale(294),
                                  scale(740), scale(20), hwnd_,
                                  reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdActiveLabel)),
                                  instance_, nullptr);
    statusLabel_ = ::CreateWindowW(L"STATIC", L"就绪", WS_CHILD | WS_VISIBLE, scale(14),
                                   scale(318), scale(740), scale(20), hwnd_,
                                   reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdStatus)),
                                   instance_, nullptr);
    ::CreateWindowW(L"STATIC", L"自定义编译参数（空格分隔，仅作用于单文件编译）",
                    WS_CHILD | WS_VISIBLE, scale(14), scale(344), scale(400), scale(20), hwnd_,
                    nullptr, instance_, nullptr);
    flagsEdit_ = ::CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
                                   WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL, scale(14), scale(366),
                                   scale(740), scale(26), hwnd_,
                                   reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdFlags)), instance_,
                                   nullptr);
    if (flagsEdit_ != nullptr && !customFlags_.empty()) {
        updatingFlags_ = true;
        ::SetWindowTextW(flagsEdit_, Utf8ToWide(customFlags_).c_str());
        updatingFlags_ = false;
    }
    ::CreateWindowW(L"BUTTON", L"刷新探测", buttonStyle, scale(14), scale(410), scale(120),
                    scale(32), hwnd_,
                    reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdRefresh)), instance_, nullptr);
    ::CreateWindowW(L"BUTTON", L"设为活动工具链", buttonStyle, scale(142), scale(410), scale(150),
                    scale(32), hwnd_,
                    reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdActivate)), instance_, nullptr);
    ::CreateWindowW(L"BUTTON", L"浏览添加自定义路径…", buttonStyle, scale(300), scale(410),
                    scale(180), scale(32), hwnd_,
                    reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdBrowse)), instance_, nullptr);
    ::CreateWindowW(L"BUTTON", L"Debug 预设", buttonStyle, scale(490), scale(410), scale(110),
                    scale(32), hwnd_,
                    reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdDebugPreset)), instance_,
                    nullptr);
    ::CreateWindowW(L"BUTTON", L"Release 预设", buttonStyle, scale(608), scale(410), scale(110),
                    scale(32), hwnd_,
                    reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdReleasePreset)), instance_,
                    nullptr);
    ::CreateWindowW(L"BUTTON", L"关闭", buttonStyle, scale(644), scale(456), scale(110), scale(32),
                    hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdClose)), instance_,
                    nullptr);
    if (list_ != nullptr) {
        HFONT font = reinterpret_cast<HFONT>(::GetStockObject(DEFAULT_GUI_FONT));
        if (font != nullptr) ::SendMessageW(list_, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
    }
    populateList();
    setRefreshing(refreshing_);
}

void ToolchainDialog::populateList() {
    if (list_ == nullptr) return;
    ::SendMessageW(list_, LB_RESETCONTENT, 0, 0);
    if (snapshot_) {
        for (const auto& info : snapshot_->toolchains) {
            const std::wstring text = DescribeToolchain(info);
            const LRESULT index = ::SendMessageW(list_, LB_ADDSTRING, 0,
                                                 reinterpret_cast<LPARAM>(text.c_str()));
            if (index >= 0) {
                ::SendMessageW(list_, LB_SETITEMDATA, static_cast<WPARAM>(index),
                               static_cast<LPARAM>(index));
            }
        }
        if (snapshot_->toolchains.empty()) {
            ::SendMessageW(list_, LB_ADDSTRING, 0,
                           reinterpret_cast<LPARAM>(L"（未检测到工具链，请点击“刷新探测”）"));
        }
    } else {
        ::SendMessageW(list_, LB_ADDSTRING, 0,
                       reinterpret_cast<LPARAM>(L"（工具链快照尚未加载）"));
    }
    if (titleLabel_ != nullptr) {
        std::string activeText = "当前活动工具链: ";
        bool found = false;
        if (snapshot_) {
            for (const auto& info : snapshot_->toolchains) {
                if (info.id == activeId_) {
                    activeText += info.name + " (" + info.version + ")";
                    found = true;
                    break;
                }
            }
        }
        if (!found) activeText += "自动选择";
        ::SetWindowTextW(titleLabel_, Wide(activeText).c_str());
    }
}

void ToolchainDialog::updateSnapshot(std::shared_ptr<const ToolchainSnapshot> snapshot) {
    snapshot_ = std::move(snapshot);
    populateList();
}

void ToolchainDialog::setRefreshing(bool refreshing) {
    refreshing_ = refreshing;
    if (statusLabel_ != nullptr) {
        ::SetWindowTextW(statusLabel_,
                         refreshing ? L"正在后台扫描主机编译器，请稍候…" : L"就绪");
    }
    if (HWND refreshButton = ::GetDlgItem(hwnd_, kIdRefresh)) {
        ::EnableWindow(refreshButton, refreshing ? FALSE : TRUE);
    }
}

void ToolchainDialog::layoutControls() {}

std::string ToolchainDialog::customFlags() const {
    if (flagsEdit_ == nullptr) return {};
    const int length = ::GetWindowTextLengthW(flagsEdit_);
    if (length <= 0) return {};
    std::wstring buffer(static_cast<std::size_t>(length) + 1, L'\0');
    ::GetWindowTextW(flagsEdit_, buffer.data(), length + 1);
    buffer.resize(static_cast<std::size_t>(length));
    return Utf16ToUtf8(buffer);
}

void ToolchainDialog::setCustomFlags(const std::string& flags) {
    customFlags_ = flags;
    if (flagsEdit_ == nullptr) return;
    updatingFlags_ = true;
    ::SetWindowTextW(flagsEdit_, Utf8ToWide(flags).c_str());
    updatingFlags_ = false;
}

CompilerFamily ToolchainDialog::activeFamily() const {
    if (snapshot_ == nullptr) return CompilerFamily::Msvc;
    const std::string id = !selectedId_.empty() ? selectedId_ : activeId_;
    if (!id.empty()) {
        for (const auto& info : snapshot_->toolchains) {
            if (info.id == id) return info.family;
        }
    }
    return CompilerFamily::Msvc;
}

void ToolchainDialog::applyPreset(bool debugPreset) {
    if (flagsEdit_ == nullptr) return;
    // FUNC-R4-04: generate flags that are valid for the active compiler family.
    std::string flags;
    switch (activeFamily()) {
        case CompilerFamily::Gcc:
        case CompilerFamily::Clang:
            flags = debugPreset ? "-g -O0" : "-O2 -DNDEBUG";
            break;
        case CompilerFamily::Msvc:
        case CompilerFamily::None:
        case CompilerFamily::Lua:
        default:
            flags = debugPreset ? "/Od /Zi /utf-8" : "/O2 /utf-8 /DNDEBUG";
            break;
    }
    setCustomFlags(flags);
    if (delegate_.onPresetApplied) delegate_.onPresetApplied(debugPreset, flags);
    if (delegate_.onCustomFlagsChanged) delegate_.onCustomFlagsChanged(flags);
}

void ToolchainDialog::browseManualToolchain() {
    if (hwnd_ == nullptr) return;
    wchar_t fileBuffer[MAX_PATH * 2]{};
    OPENFILENAMEW dialog{};
    dialog.lStructSize = sizeof(dialog);
    dialog.hwndOwner = hwnd_;
    dialog.lpstrFilter = L"可执行文件 (*.exe)\0*.exe\0所有文件\0*.*\0";
    dialog.lpstrFile = fileBuffer;
    dialog.nMaxFile = static_cast<DWORD>(std::size(fileBuffer));
    dialog.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    dialog.lpstrTitle = L"选择自定义编译器可执行文件（将按 L3 高风险路径处理）";
    if (::GetOpenFileNameW(&dialog) == FALSE) return;
    const int answer = ::MessageBoxW(
        hwnd_,
        L"该路径不在系统或官方安装目录中，属于 L3 高风险来源。\n\n"
        L"仅在你完全确认该文件安全时才继续；恶意编译器可在编译时执行任意代码。\n\n"
        L"是否继续添加并手动信任此工具链？",
        L"高风险操作确认", MB_ICONWARNING | MB_YESNO | MB_DEFBUTTON2);
    if (answer != IDYES) return;
    if (delegate_.onManualAddRequested) {
        delegate_.onManualAddRequested(std::filesystem::path(std::wstring(fileBuffer)));
    }
    if (statusLabel_ != nullptr) {
        ::SetWindowTextW(statusLabel_, L"已添加手动工具链（L3），请确认后使用。");
    }
}

LRESULT CALLBACK ToolchainDialog::StaticWndProc(HWND hwnd, UINT message, WPARAM wParam,
                                                LPARAM lParam) {
    if (message == WM_NCCREATE) {
        const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        auto* self = static_cast<ToolchainDialog*>(create->lpCreateParams);
        if (self != nullptr) {
            self->hwnd_ = hwnd;
            ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
            return self->handleMessage(hwnd, message, wParam, lParam);
        }
    }
    auto* self = reinterpret_cast<ToolchainDialog*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (self != nullptr) return self->handleMessage(hwnd, message, wParam, lParam);
    return ::DefWindowProcW(hwnd, message, wParam, lParam);
}

LRESULT ToolchainDialog::handleMessage(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
        case WM_CREATE:
            createControls();
            return 0;
        case WM_SIZE:
            layoutControls();
            return 0;
        case WM_COMMAND: {
            const int id = LOWORD(wParam);
            const int notification = HIWORD(wParam);
            if (id == kIdFlags && notification == EN_CHANGE) {
                if (!updatingFlags_ && delegate_.onCustomFlagsChanged) {
                    delegate_.onCustomFlagsChanged(customFlags());
                }
                return 0;
            }
            if (id == kIdList && notification == LBN_SELCHANGE) {
                const LRESULT selected = ::SendMessageW(list_, LB_GETCURSEL, 0, 0);
                if (selected >= 0 && snapshot_ &&
                    selected < static_cast<LRESULT>(snapshot_->toolchains.size())) {
                    selectedId_ = snapshot_->toolchains[static_cast<std::size_t>(selected)].id;
                    if (statusLabel_ != nullptr) {
                        ::SetWindowTextW(statusLabel_, L"已选择工具链，点击“设为活动工具链”生效。");
                    }
                }
                return 0;
            }
            if (id == kIdRefresh) {
                setRefreshing(true);
                if (delegate_.onRefreshRequested) delegate_.onRefreshRequested();
                return 0;
            }
            if (id == kIdActivate) {
                if (!selectedId_.empty()) {
                    activeId_ = selectedId_;
                    if (delegate_.onSelectToolchain) delegate_.onSelectToolchain(selectedId_);
                    populateList();
                }
                return 0;
            }
            if (id == kIdBrowse) {
                browseManualToolchain();
                return 0;
            }
            if (id == kIdDebugPreset) {
                applyPreset(true);
                return 0;
            }
            if (id == kIdReleasePreset) {
                applyPreset(false);
                return 0;
            }
            if (id == kIdClose) {
                close();
                if (delegate_.onClosed) delegate_.onClosed();
                return 0;
            }
            return 0;
        }
        case WM_CLOSE:
            close();
            if (delegate_.onClosed) delegate_.onClosed();
            return 0;
        case WM_DESTROY:
            hwnd_ = nullptr;
            list_ = nullptr;
            titleLabel_ = nullptr;
            statusLabel_ = nullptr;
            flagsEdit_ = nullptr;
            return 0;
        default:
            break;
    }
    return ::DefWindowProcW(hwnd, message, wParam, lParam);
}

}  // namespace npide::ui
