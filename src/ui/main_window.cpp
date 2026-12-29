#include "ui/main_window.hpp"

#include "core/catalog_mutator.hpp"
#include "core/catalog_sorter.hpp"
#include "core/desktop_archive_policy.hpp"
#include "core/file_identity.hpp"
#include "core/folder_sync.hpp"
#include "core/i18n.hpp"
#include "core/linked_folder_ops.hpp"
#include "core/placement_math.hpp"
#include "core/utf8.hpp"
#include "platform/autostart.hpp"
#include "platform/backdrop.hpp"
#include "platform/desktop_archive.hpp"
#include "platform/dpi_helper.hpp"
#include "platform/file_dialogs.hpp"
#include "platform/fullscreen_detector.hpp"
#include "platform/shell_file_ops.hpp"
#include "platform/shell_launcher.hpp"
#include "platform/shortcut_resolver.hpp"
#include "resource.h"
#include "storage/json_codec.hpp"
#include "ui/context_menus.hpp"
#include "ui/item_dialogs.hpp"
#include "version_info.hpp"

#ifndef PSAPI_VERSION
#define PSAPI_VERSION 2
#endif
#include <commctrl.h>
#include <imm.h>
#include <ole2.h>
#include <psapi.h>
#include <uxtheme.h>
#include <windowsx.h>
#include <wtsapi32.h>

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace geekdesk::ui {

namespace {

constexpr const wchar_t* kWindowClassName = L"GeekDeskCppMainWindow";
constexpr UINT kMsgMiddleClick = WM_APP + 1;
constexpr UINT kMsgTrayIcon = WM_APP + 2;
constexpr UINT kMsgIconReady = WM_APP + 3;
constexpr UINT kMsgFolderChanged = WM_APP + 4;
constexpr UINT kMsgDeferredExternalDrop = WM_APP + 5;
constexpr UINT kMsgRender = WM_APP + 104;

constexpr UINT_PTR kTimerCaret = 1;
constexpr UINT_PTR kTimerHoverGroup = 2;
constexpr UINT_PTR kTimerResumeRecover = 3;
constexpr UINT_PTR kTimerRenderThrottle = 4;
constexpr UINT_PTR kTimerFocusWatch = 5;

constexpr std::uint64_t kMinRenderIntervalMs = 16;

struct ModalGuard {
    int& depth;
    explicit ModalGuard(int& d) noexcept : depth(d) {
        ++depth;
    }
    ~ModalGuard() {
        --depth;
    }
};

core::LaunchItem BuildLaunchItemFromPath(const std::filesystem::path& filePath) {
    core::LaunchItem item;
    item.id = core::utf8::GenerateUuidV4();

    std::error_code ec;
    const bool isDir = std::filesystem::is_directory(filePath, ec);
    const std::string extLower =
        core::utf8::ToLowerAscii(core::utf8::PathToUtf8(filePath.extension()));
    const std::string fullUtf8 = core::utf8::PathToUtf8(filePath);

    if (isDir) {
        item.kind = core::ItemKind::Folder;
        item.name = core::utf8::PathToUtf8(filePath.filename());
        item.targetPath = fullUtf8;
        item.fileId = core::CaptureFileIdentity(filePath);
        return item;
    }

    if (extLower == ".lnk" || extLower == ".url") {
        const auto resolved = platform::ResolveShortcutFile(filePath);
        item.name = core::utf8::PathToUtf8(filePath.stem());
        if (resolved.ok) {
            item.targetPath = resolved.targetPath;
            item.arguments = resolved.arguments;
            if (!resolved.workingDirectory.empty()) {
                item.workingDirectory = resolved.workingDirectory;
            }
            item.kind = resolved.isUrl ? core::ItemKind::Url : core::ItemKind::File;
            item.lnkPath = fullUtf8;
            if (item.kind == core::ItemKind::File) {
                item.fileId =
                    core::CaptureFileIdentity(core::utf8::PathFromUtf8(item.targetPath));
            }
        } else {
            item.kind = core::ItemKind::File;
            item.targetPath = fullUtf8;
            item.fileId = core::CaptureFileIdentity(filePath);
        }
        return item;
    }

    item.kind = core::ItemKind::File;
    item.targetPath = fullUtf8;
    item.fileId = core::CaptureFileIdentity(filePath);
    if (extLower == ".exe") {
        const std::string stem = core::utf8::PathToUtf8(filePath.stem());
        item.name = stem.empty() ? core::utf8::PathToUtf8(filePath.filename()) : stem;
    } else {
        item.name = core::utf8::PathToUtf8(filePath.filename());
    }
    return item;
}

std::string CurrentUtcIsoTimestamp() {
    SYSTEMTIME st{};
    GetSystemTime(&st);
    char buf[32]{};
    std::snprintf(buf, sizeof(buf), "%04u-%02u-%02uT%02u:%02u:%02uZ", st.wYear, st.wMonth, st.wDay,
                  st.wHour, st.wMinute, st.wSecond);
    return std::string(buf);
}

void ForceWindowForeground(HWND hwnd) {
    AllowSetForegroundWindow(ASFW_ANY);
    const HWND fg = GetForegroundWindow();
    if (fg == nullptr || fg == hwnd) {
        SetForegroundWindow(hwnd);
        return;
    }
    const DWORD fgTid = GetWindowThreadProcessId(fg, nullptr);
    const DWORD curTid = GetCurrentThreadId();
    bool attached = false;
    if (fgTid != 0 && fgTid != curTid) {
        attached = (AttachThreadInput(fgTid, curTid, TRUE) != FALSE);
    }
    SetForegroundWindow(hwnd);
    BringWindowToTop(hwnd);
    SetFocus(hwnd);
    if (attached) {
        AttachThreadInput(fgTid, curTid, FALSE);
    }
}

UINT HitTestResizeWmsz(HWND hwnd, int xScreen, int yScreen, std::uint32_t dpi) {
    RECT winRect{};
    if (!GetWindowRect(hwnd, &winRect)) {
        return 0;
    }
    const int border = core::DipToPhysicalPx(6.0, dpi);
    const bool onLeft = xScreen >= winRect.left && xScreen < winRect.left + border;
    const bool onRight = xScreen <= winRect.right && xScreen >= winRect.right - border;
    const bool onTop = yScreen >= winRect.top && yScreen < winRect.top + border;
    const bool onBottom = yScreen <= winRect.bottom && yScreen >= winRect.bottom - border;

    if (onTop && onLeft) {
        return WMSZ_TOPLEFT;
    }
    if (onTop && onRight) {
        return WMSZ_TOPRIGHT;
    }
    if (onBottom && onLeft) {
        return WMSZ_BOTTOMLEFT;
    }
    if (onBottom && onRight) {
        return WMSZ_BOTTOMRIGHT;
    }
    if (onLeft) {
        return WMSZ_LEFT;
    }
    if (onRight) {
        return WMSZ_RIGHT;
    }
    if (onTop) {
        return WMSZ_TOP;
    }
    if (onBottom) {
        return WMSZ_BOTTOM;
    }
    return 0;
}

std::wstring ReadClipboardText(HWND hwnd) {
    if (!OpenClipboard(hwnd)) {
        return {};
    }
    std::wstring result;
    if (HANDLE hData = GetClipboardData(CF_UNICODETEXT); hData != nullptr) {
        if (const auto* raw = static_cast<const wchar_t*>(GlobalLock(hData)); raw != nullptr) {
            result = raw;
            GlobalUnlock(hData);
        }
    }
    CloseClipboard();
    return result;
}

} // namespace

MainWindow::MainWindow(std::filesystem::path dataRoot,
                       core::AppSettings settings,
                       core::CatalogDocument catalog,
                       storage::FileLogger* logger,
                       UINT singleInstanceMsg)
    : dataRoot_(std::move(dataRoot)),
      settings_(std::move(settings)),
      catalog_(std::move(catalog)),
      logger_(logger),
      singleInstanceMsg_(singleInstanceMsg),
      debouncedWriter_([this](const std::filesystem::path& path, const std::string& err) {
          if (logger_ != nullptr) {
              logger_->Error("Async write failed for '" + core::utf8::PathToUtf8(path) +
                             "': " + err);
          }
      }) {
    if (catalog_.groups.empty()) {
        catalog_ = core::CatalogDocument::CreateDefault();
    }

    // Ensure consistent sorting & folder sync on startup
    for (auto& grp : catalog_.groups) {
        if (grp.kind == core::GroupKind::LinkedFolder) {
            (void)core::SyncLinkedFolderGroup(grp);
        }
        core::SortItems(grp.items, settings_.behavior.itemSort);
    }
    core::SortGroups(catalog_.groups, settings_.behavior.groupSort);

    if (settings_.state.lastSelectedGroupId.has_value()) {
        for (std::size_t i = 0; i < catalog_.groups.size(); ++i) {
            if (catalog_.groups[i].id == *settings_.state.lastSelectedGroupId) {
                activeGroupIndex_ = i;
                break;
            }
        }
    }
    searchEngine_.Rebuild(catalog_);
}

MainWindow::~MainWindow() {
    Destroy();
}

bool MainWindow::Create(HINSTANCE hInstance, bool registerSystemHooks) {
    if (hwnd_ != nullptr) {
        return true;
    }

    if (!renderer_.Initialize()) {
        if (logger_ != nullptr) {
            logger_->Error("Failed to initialize Direct2D/DirectWrite factories");
        }
        return false;
    }

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_DBLCLKS | CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = &MainWindow::StaticWndProc;
    wc.hInstance = hInstance;
    wc.hIcon = LoadIconW(hInstance, MAKEINTRESOURCEW(IDI_APPICON));
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kWindowClassName;
    if (RegisterClassExW(&wc) == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        if (logger_ != nullptr) {
            logger_->Error("RegisterClassExW failed (Win32 error " +
                           std::to_string(GetLastError()) + ")");
        }
        return false;
    }

    POINT cursorPt{};
    GetCursorPos(&cursorPt);
    const auto metrics = platform::GetMonitorMetricsForPoint(cursorPt);
    dpi_ = metrics.dpi;
    const int initW = core::DipToPhysicalPx(settings_.window.width, dpi_);
    const int initH = core::DipToPhysicalPx(settings_.window.height, dpi_);
    const auto initPos = core::ComputeCenteredPosition(initW, initH, metrics.workArea);

    DWORD exStyle = WS_EX_TOOLWINDOW | WS_EX_LAYERED;
    if (settings_.window.alwaysTopmost) {
        exStyle |= WS_EX_TOPMOST;
    }

    suppressSizePersist_ = true;
    hwnd_ = CreateWindowExW(exStyle, kWindowClassName, L"GeekDeskCpp",
                            WS_POPUP | WS_CLIPCHILDREN, initPos.x, initPos.y,
                            initW, initH, nullptr, nullptr, hInstance, this);
    suppressSizePersist_ = false;

    if (hwnd_ == nullptr) {
        if (logger_ != nullptr) {
            logger_->Error("CreateWindowExW failed (Win32 error " +
                           std::to_string(GetLastError()) + ")");
        }
        return false;
    }

    dpi_ = platform::GetWindowDpi(hwnd_);

    headerTooltip_ = CreateWindowExW(
        WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr, WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX,
        CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, hwnd_, nullptr, hInstance,
        nullptr);
    if (headerTooltip_ != nullptr) {
        SendMessageW(headerTooltip_, TTM_SETMAXTIPWIDTH, 0, 320);
        SendMessageW(headerTooltip_, TTM_SETDELAYTIME, TTDT_INITIAL, 300);
        SendMessageW(headerTooltip_, TTM_SETDELAYTIME, TTDT_AUTOPOP, 5000);
        TOOLINFOW ti{};
        ti.cbSize = sizeof(ti);
        ti.uFlags = TTF_IDISHWND | TTF_SUBCLASS;
        ti.hwnd = hwnd_;
        ti.uId = reinterpret_cast<UINT_PTR>(hwnd_);
        ti.lpszText = const_cast<wchar_t*>(L"");
        SendMessageW(headerTooltip_, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&ti));
    }

    iconCache_.Initialize(dataRoot_, hwnd_, kMsgIconReady);
    ApplyBackdropAndPalette();
    RebuildDisplayedItems();

    if (registerSystemHooks) {
        hooksRegistered_ = true;
        wtsRegistered_ = (WTSRegisterSessionNotification(hwnd_, NOTIFY_FOR_THIS_SESSION) != FALSE);

        if (settings_.activation.enableHotKey) {
            std::string err;
            if (!hotKeyManager_.Register(hwnd_, settings_.activation.hotKey, err)) {
                hotKeyError_ = err;
                if (logger_ != nullptr) {
                    logger_->Warn(err);
                }
            }
        }

        if (settings_.activation.enableMiddleMouse) {
            if (!mouseHook_.Start(hwnd_, kMsgMiddleClick) && logger_ != nullptr) {
                logger_->Warn("Failed to install WH_MOUSE_LL hook");
            }
        }

        if (settings_.state.showTrayIcon) {
            trayIcon_.Show(hwnd_, kMsgTrayIcon, L"GeekDeskCpp v" GEEKDESK_VERSION_WSTR);
        }

        // Synchronize startup AutoStart registry state with settings.behavior.autoStart cleanly
        (void)platform::SetAutoStartEnabled(settings_.behavior.autoStart,
                                            settings_.behavior.autoStartSilent);

        // Register external OLE drop target (CF_HDROP & CFSTR_SHELLIDLIST) & start LinkedFolder real-time watcher
        DropTargetCallbacks dtCb;
        dtCb.onHover = [this](POINT screenPt, DWORD allowedEffects, DWORD& outEffect) {
            bool accepted = false;
            HandleExternalDropHover(screenPt, allowedEffects, outEffect, accepted);
            return accepted;
        };
        dtCb.onLeave = [this]() {
            if (dropHighlightGroupIdx_ != -1 || dropHighlightGrid_ || dropHighlightTileIdx_ != -1) {
                dropHighlightGroupIdx_ = -1;
                dropHighlightGrid_ = false;
                dropHighlightTileIdx_ = -1;
                RequestRender();
            }
        };
        dtCb.onDrop = [this](POINT screenPt, const std::vector<DroppedEntry>& entries) {
            HandleExternalDropFiles(screenPt, entries);
        };
        dropTarget_.Attach(new ExternalDropTarget(std::move(dtCb)));
        if (SUCCEEDED(RegisterDragDrop(hwnd_, dropTarget_.Get()))) {
            dropRegistered_ = true;
        } else {
            dropTarget_.Reset();
        }

        RestartFolderWatchers();
    }

    ResetDefaultStatus();
    return true;
}

void MainWindow::Destroy() {
    if (hwnd_ != nullptr) {
        DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
    renderer_.Shutdown();
    debouncedWriter_.Flush();
}

void MainWindow::ShowAndPosition() {
    if (hwnd_ == nullptr) {
        return;
    }

    POINT cursorPt{};
    GetCursorPos(&cursorPt);
    const auto metrics = platform::GetMonitorMetricsForPoint(cursorPt);
    dpi_ = metrics.dpi;

    double targetWidthDip = settings_.window.width;
    if (preferredColumns_ > 0) {
        const double sidebarW = std::clamp(settings_.window.sidebarWidth, 120.0, 260.0);
        const double tileW =
            static_cast<double>(std::clamp(settings_.appearance.iconSize, 28, 96)) + 40.0;
        const double chromeW = sidebarW + 56.0;
        const int curCols = core::ComputeGridColumns(
            static_cast<int>(std::floor(std::max(80.0, targetWidthDip - chromeW))),
            static_cast<int>(tileW), 10, 1);
        if (curCols != preferredColumns_) {
            targetWidthDip = chromeW + static_cast<double>(preferredColumns_) * tileW +
                             static_cast<double>(std::max(0, preferredColumns_ - 1)) * 10.0 + 8.0;
        }
    }

    const int maxWorkW = std::max(480, static_cast<int>(metrics.workArea.right - metrics.workArea.left) - 16);
    const int maxWorkH = std::max(320, static_cast<int>(metrics.workArea.bottom - metrics.workArea.top) - 16);
    const int widthPx = std::clamp(core::DipToPhysicalPx(targetWidthDip, dpi_), 320, maxWorkW);
    const int heightPx = std::clamp(core::DipToPhysicalPx(settings_.window.height, dpi_), 240, maxWorkH);

    const core::PixelPoint pos =
        settings_.window.followMouse
            ? core::ComputeTopLeftClampedPosition({cursorPt.x, cursorPt.y}, widthPx, heightPx,
                                                  metrics.workArea)
            : core::ComputeCenteredPosition(widthPx, heightPx, metrics.workArea);

    const HWND zOrder = settings_.window.alwaysTopmost ? HWND_TOPMOST : HWND_NOTOPMOST;
    suppressSizePersist_ = true;
    suppressDpiResize_ = true;
    SetWindowPos(hwnd_, zOrder, pos.x, pos.y, widthPx, heightPx, SWP_NOACTIVATE);
    suppressDpiResize_ = false;
    suppressSizePersist_ = false;

    ApplyBackdropAndPalette();
    (void)PresentLayeredFrame();
    if (preferredColumns_ <= 0 && layout_.gridColumns > 0) {
        preferredColumns_ = layout_.gridColumns;
    }
    ShowWindow(hwnd_, SW_SHOW);
    lastShownTickMs_ = GetTickCount64();
    reassertedForeground_ = false;
    ForceWindowForeground(hwnd_);
    {
        const HWND fg = GetForegroundWindow();
        wasForegroundSinceShow_ = (fg == hwnd_);
        initialForeignFg_ = wasForegroundSinceShow_ ? nullptr : fg;
    }
    if (core::ShouldHideOnDeactivate(settings_.window.hidePolicy, settings_.window.alwaysTopmost)) {
        SetTimer(hwnd_, kTimerFocusWatch, 120, nullptr);
    }

    caretVisible_ = true;
    SetTimer(hwnd_, kTimerCaret, 530, nullptr);
}

void MainWindow::HideWindow() {
    if (hwnd_ == nullptr || !IsWindowVisible(hwnd_)) {
        return;
    }
    renderPending_ = false;
    renderTimerArmed_ = false;
    UpdateHeaderTooltip(HeaderButton::None);
    KillTimer(hwnd_, kTimerCaret);
    KillTimer(hwnd_, kTimerHoverGroup);
    KillTimer(hwnd_, kTimerRenderThrottle);
    KillTimer(hwnd_, kTimerFocusWatch);
    wasForegroundSinceShow_ = false;
    reassertedForeground_ = false;
    initialForeignFg_ = nullptr;
    imeCompWide_.clear();
    if (HIMC himc = ImmGetContext(hwnd_); himc != nullptr) {
        ImmNotifyIME(himc, NI_COMPOSITIONSTR, CPS_CANCEL, 0);
        ImmReleaseContext(hwnd_, himc);
    }
    ShowWindow(hwnd_, SW_HIDE);
    renderer_.ReleaseBackBuffer();
}

void MainWindow::ToggleWindow() {
    if (hwnd_ == nullptr) {
        return;
    }
    if (IsWindowVisible(hwnd_)) {
        HideWindow();
    } else {
        ShowAndPosition();
    }
}

bool MainWindow::RenderSmokeFrame() {
    if (hwnd_ == nullptr) {
        return false;
    }
    ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
    const bool updated = PresentLayeredFrame();
    HideWindow();
    return updated;
}

SoakReport MainWindow::RunSoakCycles(int cycles) {
    SoakReport report;
    report.cycles = cycles;
    if (hwnd_ == nullptr || cycles <= 0) {
        return report;
    }

    const core::AppSettings savedSettings = settings_;
    const std::size_t savedGroupIdx = activeGroupIndex_;
    const std::wstring savedQuery = searchQueryWide_;

    auto pumpWindowQueue = []() {
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    };

    auto captureResources = [](std::uint32_t& outGdi, std::uint32_t& outUser,
                               std::uint32_t& outHandles, SIZE_T& outWs, SIZE_T& outPriv) {
        HANDLE self = GetCurrentProcess();
        outGdi = GetGuiResources(self, GR_GDIOBJECTS);
        outUser = GetGuiResources(self, GR_USEROBJECTS);
        DWORD hCount = 0;
        GetProcessHandleCount(self, &hCount);
        outHandles = static_cast<std::uint32_t>(hCount);
        PROCESS_MEMORY_COUNTERS_EX pmc{};
        pmc.cb = sizeof(pmc);
        GetProcessMemoryInfo(self, reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc));
        outWs = pmc.WorkingSetSize;
        outPriv = pmc.PrivateUsage;
    };

    suppressDiskPersist_ = true;

    const core::BackdropMode kModes[] = {
        core::BackdropMode::Acrylic,
        core::BackdropMode::Mica,
        core::BackdropMode::MicaAlt,
        core::BackdropMode::Gradient,
    };

    auto runStep = [&](int i) {
        ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
        (void)PresentLayeredFrame();

        if (!catalog_.groups.empty()) {
            const std::size_t nextGrp = static_cast<std::size_t>(i) % catalog_.groups.size();
            SelectGroup(nextGrp, false);
        }
        (void)searchEngine_.Search("a", 24);

        if ((i % 4) == 0) {
            core::AppSettings next = settings_;
            next.appearance.backdrop = kModes[(i / 4) % 4];
            next.appearance.backgroundOpacity = 0.25 + 0.15 * static_cast<double>((i / 4) % 5);
            next.appearance.cardOpacity = 0.10 + 0.15 * static_cast<double>((i / 4) % 4);
            ApplySettingsLive(next);
            (void)PresentLayeredFrame();
        }

        if ((i % 25) == 0) {
            RefreshHooksAndTray();
            OpenSettingsWindow();
            pumpWindowQueue();
            settingsWindow_.Close();
            pumpWindowQueue();
        }

        HideWindow();
        pumpWindowQueue();
    };

    // Warmup cycles (including visiting every group & opening Settings twice) to finish lazy OS
    // Shell/DirectWrite/Common-Controls allocations before capturing steady-state baseline.
    const int warmupCount = std::max(12, static_cast<int>(catalog_.groups.size()) + 2);
    for (int w = 0; w < warmupCount; ++w) {
        runStep(w);
    }
    OpenSettingsWindow();
    pumpWindowQueue();
    settingsWindow_.Close();
    pumpWindowQueue();
    iconCache_.WaitUntilIdle(5000);
    // Paint once more after icons arrive so ID2D1Bitmap caches are populated cleanly at baseline.
    for (std::size_t gi = 0; gi < catalog_.groups.size(); ++gi) {
        SelectGroup(gi, false);
        ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
        (void)PresentLayeredFrame();
        HideWindow();
    }
    pumpWindowQueue();
    captureResources(report.gdiStart, report.userStart, report.handlesStart,
                     report.workingSetStart, report.privateStart);

    for (int i = 0; i < cycles; ++i) {
        runStep(i);
    }

    ApplySettingsLive(savedSettings);
    activeGroupIndex_ = std::min(savedGroupIdx, catalog_.groups.size() - 1);
    searchQueryWide_ = savedQuery;
    RebuildDisplayedItems();
    HideWindow();
    pumpWindowQueue();

    captureResources(report.gdiEnd, report.userEnd, report.handlesEnd, report.workingSetEnd,
                     report.privateEnd);
    suppressDiskPersist_ = false;
    report.ok = true;
    return report;
}

LRESULT CALLBACK MainWindow::StaticWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    MainWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        self = static_cast<MainWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        self->hwnd_ = hwnd;
    } else {
        self = reinterpret_cast<MainWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }

    if (self != nullptr) {
        return self->HandleMessage(msg, wParam, lParam);
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT MainWindow::HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    if (singleInstanceMsg_ != 0 && msg == singleInstanceMsg_) {
        ShowAndPosition();
        return 0;
    }
    if (trayIcon_.TaskbarCreatedMessage() != 0 && msg == trayIcon_.TaskbarCreatedMessage()) {
        if (hooksRegistered_ && settings_.state.showTrayIcon) {
            trayIcon_.Recreate();
        }
        return 0;
    }

    switch (msg) {
    case WM_NCCALCSIZE:
        if (wParam == TRUE) {
            return 0;
        }
        break;

    case WM_GETMINMAXINFO: {
        auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
        mmi->ptMinTrackSize.x = core::DipToPhysicalPx(480.0, dpi_);
        mmi->ptMinTrackSize.y = core::DipToPhysicalPx(320.0, dpi_);
        return 0;
    }

    case WM_NCHITTEST: {
        const int x = GET_X_LPARAM(lParam);
        const int y = GET_Y_LPARAM(lParam);
        if (HitTestResizeWmsz(hwnd_, x, y, dpi_) != 0) {
            return HTCLIENT;
        }
        POINT clientPt{x, y};
        ScreenToClient(hwnd_, &clientPt);
        const float xDip = PxToDip(clientPt.x);
        const float yDip = PxToDip(clientPt.y);
        if (layout_.headerRect.Contains(xDip, yDip) && !layout_.searchBoxRect.Contains(xDip, yDip) &&
            HitTestHeaderButton(xDip, yDip) == HeaderButton::None) {
            return HTCAPTION;
        }
        return HTCLIENT;
    }

    case WM_SETCURSOR:
        if (LOWORD(lParam) == HTCLIENT) {
            POINT pt{};
            GetCursorPos(&pt);
            const UINT wmsz = HitTestResizeWmsz(hwnd_, pt.x, pt.y, dpi_);
            if (wmsz != 0) {
                LPCWSTR cursorId = IDC_ARROW;
                if (wmsz == WMSZ_LEFT || wmsz == WMSZ_RIGHT) {
                    cursorId = IDC_SIZEWE;
                } else if (wmsz == WMSZ_TOP || wmsz == WMSZ_BOTTOM) {
                    cursorId = IDC_SIZENS;
                } else if (wmsz == WMSZ_TOPLEFT || wmsz == WMSZ_BOTTOMRIGHT) {
                    cursorId = IDC_SIZENWSE;
                } else if (wmsz == WMSZ_TOPRIGHT || wmsz == WMSZ_BOTTOMLEFT) {
                    cursorId = IDC_SIZENESW;
                }
                SetCursor(LoadCursorW(nullptr, cursorId));
                return TRUE;
            }
        }
        break;

    case WM_ERASEBKGND:
        return 1;

    case WM_PAINT: {
        PAINTSTRUCT ps{};
        BeginPaint(hwnd_, &ps);
        EndPaint(hwnd_, &ps);
        return 0;
    }

    case kMsgRender:
        renderPending_ = false;
        if (IsWindowVisible(hwnd_)) {
            (void)PresentLayeredFrame();
        }
        return 0;

    case WM_MOVE:
        if (IsWindowVisible(hwnd_) &&
            (settings_.appearance.backdrop == core::BackdropMode::Mica ||
             settings_.appearance.backdrop == core::BackdropMode::MicaAlt)) {
            RequestRender();
        }
        return 0;

    case WM_SIZE:
        OnResizeOrDpiChanged();
        return 0;

    case WM_DPICHANGED: {
        dpi_ = LOWORD(wParam);
        const auto* suggested = reinterpret_cast<const RECT*>(lParam);
        if (!suppressDpiResize_ && suggested != nullptr) {
            suppressSizePersist_ = true;
            SetWindowPos(hwnd_, nullptr, suggested->left, suggested->top,
                         suggested->right - suggested->left, suggested->bottom - suggested->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
            suppressSizePersist_ = false;
        }
        if (!suppressDpiResize_ && IsWindowVisible(hwnd_)) {
            (void)PresentLayeredFrame();
        }
        return 0;
    }

    case WM_SETTINGCHANGE:
        if (wParam == SPI_SETDESKWALLPAPER) {
            renderer_.InvalidateDesktopWallpaperCache();
            RequestRender();
        } else if (lParam != 0 &&
                   std::wstring_view(reinterpret_cast<const wchar_t*>(lParam)) ==
                       L"ImmersiveColorSet") {
            ApplyBackdropAndPalette();
            RequestRender();
        }
        return 0;

    case WM_ACTIVATE:
        if (LOWORD(wParam) != WA_INACTIVE) {
            wasForegroundSinceShow_ = true;
            initialForeignFg_ = nullptr;
        } else if (core::ShouldHideOnDeactivate(settings_.window.hidePolicy,
                                                settings_.window.alwaysTopmost) &&
                   !inTrayMenu_ && modalDepth_ == 0 && !settingsWindow_.IsOpen()) {
            if (GetTickCount64() - lastShownTickMs_ > 180) {
                HideWindow();
            } else if (!reassertedForeground_) {
                reassertedForeground_ = true;
                ForceWindowForeground(hwnd_);
            }
        }
        return 0;

    case WM_MOUSEMOVE:
        OnMouseMove(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
        return 0;

    case WM_MOUSELEAVE:
        OnMouseLeave();
        return 0;

    case WM_LBUTTONDOWN:
        OnLeftButtonDown(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
        return 0;

    case WM_LBUTTONUP:
        OnLeftButtonUp(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
        return 0;

    case WM_LBUTTONDBLCLK:
        OnLeftButtonDoubleClick(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
        return 0;

    case WM_RBUTTONUP:
        OnRightButtonUp(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
        return 0;

    case WM_CAPTURECHANGED:
        CancelInternalDrag();
        return 0;

    case WM_MOUSEWHEEL:
        OnMouseWheel(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam), GET_WHEEL_DELTA_WPARAM(wParam));
        return 0;

    case WM_KEYDOWN:
        OnKeyDown(wParam);
        return 0;

    case WM_CHAR:
        OnChar(static_cast<wchar_t>(wParam));
        return 0;

    case WM_IME_STARTCOMPOSITION:
        OnImeStartComposition();
        break;

    case WM_IME_COMPOSITION:
        OnImeComposition(lParam);
        break;

    case WM_IME_ENDCOMPOSITION:
        imeCompWide_.clear();
        RequestRender();
        break;

    case WM_HOTKEY:
        if (static_cast<int>(wParam) == platform::HotKeyManager::kDefaultHotKeyId) {
            OnHotKeyTriggered("hotkey");
        }
        return 0;

    case kMsgMiddleClick:
        if (settings_.activation.enableMiddleMouse) {
            OnHotKeyTriggered("middle_mouse");
        }
        return 0;

    case kMsgTrayIcon:
        OnTrayIconEvent(lParam);
        return 0;

    case kMsgIconReady:
        if (IsWindowVisible(hwnd_)) {
            RequestRender();
        }
        return 0;

    case kMsgFolderChanged:
        OnFolderChangedNotifications();
        return 0;

    case kMsgDeferredExternalDrop:
        ProcessDeferredExternalDrops();
        return 0;

    case WM_POWERBROADCAST:
        if (wParam == PBT_APMRESUMESUSPEND || wParam == PBT_APMRESUMEAUTOMATIC) {
            SetTimer(hwnd_, kTimerResumeRecover, 300, nullptr);
        }
        return TRUE;

    case WM_WTSSESSION_CHANGE:
        if (wParam == WTS_SESSION_UNLOCK) {
            SetTimer(hwnd_, kTimerResumeRecover, 300, nullptr);
        }
        return 0;

    case WM_TIMER:
        if (wParam == kTimerCaret) {
            if (searchFocused_) {
                caretVisible_ = !caretVisible_;
                RequestRender();
            }
        } else if (wParam == kTimerHoverGroup) {
            KillTimer(hwnd_, kTimerHoverGroup);
            if (settings_.behavior.hoverSwitchGroup && hoveredGroupIdx_ >= 0 &&
                static_cast<std::size_t>(hoveredGroupIdx_) < catalog_.groups.size()) {
                SelectGroup(static_cast<std::size_t>(hoveredGroupIdx_), true);
            }
        } else if (wParam == kTimerResumeRecover) {
            KillTimer(hwnd_, kTimerResumeRecover);
            RefreshHooksAndTray();
        } else if (wParam == kTimerRenderThrottle) {
            KillTimer(hwnd_, kTimerRenderThrottle);
            renderTimerArmed_ = false;
            if (IsWindowVisible(hwnd_)) {
                (void)PresentLayeredFrame();
            }
        } else if (wParam == kTimerFocusWatch) {
            if (!IsWindowVisible(hwnd_) ||
                !core::ShouldHideOnDeactivate(settings_.window.hidePolicy,
                                              settings_.window.alwaysTopmost)) {
                KillTimer(hwnd_, kTimerFocusWatch);
                return 0;
            }
            if (inTrayMenu_ || modalDepth_ > 0 || settingsWindow_.IsOpen() ||
                (GetTickCount64() - lastShownTickMs_ <= 180)) {
                return 0;
            }
            const HWND fg = GetForegroundWindow();
            DWORD fgPid = 0;
            if (fg != nullptr) {
                GetWindowThreadProcessId(fg, &fgPid);
            }
            if (fg == hwnd_ || (fg != nullptr && fgPid == GetCurrentProcessId())) {
                wasForegroundSinceShow_ = true;
                initialForeignFg_ = nullptr;
                return 0;
            }
            if (wasForegroundSinceShow_) {
                HideWindow();
                return 0;
            }
            if (fg != initialForeignFg_) {
                HideWindow();
                return 0;
            }
            if ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0 ||
                (GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0) {
                POINT pt{};
                RECT rc{};
                if (GetCursorPos(&pt) && GetWindowRect(hwnd_, &rc) && !PtInRect(&rc, pt)) {
                    HideWindow();
                    return 0;
                }
            }
        }
        return 0;

    case WM_DESTROY:
        renderPending_ = false;
        renderTimerArmed_ = false;
        KillTimer(hwnd_, kTimerCaret);
        KillTimer(hwnd_, kTimerHoverGroup);
        KillTimer(hwnd_, kTimerResumeRecover);
        KillTimer(hwnd_, kTimerRenderThrottle);
        KillTimer(hwnd_, kTimerFocusWatch);
        wasForegroundSinceShow_ = false;
        reassertedForeground_ = false;
        initialForeignFg_ = nullptr;
        if (wtsRegistered_) {
            WTSUnRegisterSessionNotification(hwnd_);
            wtsRegistered_ = false;
        }
        settingsWindow_.Close();
        folderWatcher_.Stop();
        if (dropRegistered_) {
            RevokeDragDrop(hwnd_);
            dropRegistered_ = false;
        }
        dropTarget_.Reset();
        mouseHook_.Stop();
        hotKeyManager_.Unregister();
        trayIcon_.Hide();
        iconCache_.Shutdown();
        hwnd_ = nullptr;
        PostQuitMessage(0);
        return 0;
    }

    return DefWindowProcW(hwnd_, msg, wParam, lParam);
}

void MainWindow::RequestRender() {
    if (hwnd_ == nullptr || !IsWindowVisible(hwnd_) || renderPending_ || renderTimerArmed_) {
        return;
    }
    const std::uint64_t now = GetTickCount64();
    const std::uint64_t elapsed = (now >= lastRenderTickMs_) ? (now - lastRenderTickMs_) : 0;
    if (elapsed >= kMinRenderIntervalMs) {
        renderPending_ = true;
        PostMessageW(hwnd_, kMsgRender, 0, 0);
    } else {
        renderTimerArmed_ = true;
        const UINT delayMs =
            static_cast<UINT>(std::max<std::uint64_t>(1, kMinRenderIntervalMs - elapsed));
        SetTimer(hwnd_, kTimerRenderThrottle, delayMs, nullptr);
    }
}

bool MainWindow::PresentLayeredFrame() {
    if (hwnd_ == nullptr) {
        return false;
    }
    RECT winRc{};
    if (!GetWindowRect(hwnd_, &winRc)) {
        return false;
    }
    const int widthPx = winRc.right - winRc.left;
    const int heightPx = winRc.bottom - winRc.top;
    if (widthPx <= 0 || heightPx <= 0) {
        return false;
    }

    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    RECT monitorRc = winRc;
    if (HMONITOR mon = MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST);
        mon != nullptr && GetMonitorInfoW(mon, &mi) != FALSE) {
        monitorRc = mi.rcMonitor;
    }

    RenderState state;
    state.settings = &settings_;
    state.palette = &palette_;
    state.groups = &catalog_.groups;
    state.activeGroupIndex = activeGroupIndex_;
    state.displayedItems = &displayedItems_;
    state.isSearchActive = !searchQueryWide_.empty();
    state.searchQueryWide = searchQueryWide_;
    state.imeCompWide = imeCompWide_;
    state.searchCaretIndex = searchCaretIndex_;
    state.searchFocused = searchFocused_;
    state.caretVisible = caretVisible_;
    state.scrollOffsetDip = scrollOffsetDip_;
    state.hoveredGroupIdx = hoveredGroupIdx_;
    state.hoveredTileIdx = hoveredTileIdx_;
    state.selectedTileIdx = selectedTileIdx_;
    const bool activeIsManual =
        (activeGroupIndex_ < catalog_.groups.size() &&
         catalog_.groups[activeGroupIndex_].kind == core::GroupKind::Manual);
    const bool tileDragActive = (dragActive_ && dragCandidate_ == DragKind::Tile);
    state.dropHighlightGroupIdx = dropHighlightGroupIdx_;
    state.dropHighlightGrid = dropHighlightGrid_;
    state.draggingTileIdx = tileDragActive ? dragStartIndex_ : -1;
    state.dragTargetTileIdx =
        (activeIsManual && tileDragActive && !dragTileIntoFolder_) ? dragTargetTileIdx_ : -1;
    state.dropHighlightTileIdx =
        (tileDragActive && dragTileIntoFolder_ && dragTargetTileIdx_ >= 0) ? dragTargetTileIdx_
                                                                            : dropHighlightTileIdx_;
    state.dragTileCursorXDip = tileDragActive ? dragTileCursorXDip_ : -1.0f;
    state.dragTileCursorYDip = tileDragActive ? dragTileCursorYDip_ : -1.0f;
    state.dragTileGrabOffsetXDip = tileDragActive ? dragTileGrabOffsetXDip_ : 0.0f;
    state.dragTileGrabOffsetYDip = tileDragActive ? dragTileGrabOffsetYDip_ : 0.0f;
    state.draggingGroupIdx = (dragActive_ && dragCandidate_ == DragKind::Group) ? dragStartIndex_ : -1;
    state.dragTargetGroupIdx = dragActive_ ? dragTargetGroupIdx_ : -1;
    state.dragGroupCursorYDip = (dragActive_ && dragCandidate_ == DragKind::Group) ? dragGroupCursorYDip_ : -1.0f;
    state.hoveredHeaderButton = hoveredHeaderBtn_;
    state.hoveredSidebarButton = hoveredSidebarBtn_;
    state.alwaysTopmost = settings_.window.alwaysTopmost;
    state.statusText = statusText_;
    state.dataRoot = dataRoot_;
    state.iconCache = &iconCache_;
    state.windowScreenRect = winRc;
    state.monitorScreenRect = monitorRc;

    lastRenderTickMs_ = GetTickCount64();
    const bool ok =
        renderer_.RenderToLayeredWindow(hwnd_, widthPx, heightPx, dpi_, state, layout_);
    scrollOffsetDip_ = layout_.clampedScrollDip;
    return ok;
}

void MainWindow::OnResizeOrDpiChanged() {
    if (suppressSizePersist_ || hwnd_ == nullptr || IsIconic(hwnd_)) {
        return;
    }
    RECT rc{};
    if (!GetWindowRect(hwnd_, &rc)) {
        return;
    }
    const double scale = 96.0 / static_cast<double>(dpi_ > 0 ? dpi_ : 96u);
    const double wDip = std::round(static_cast<double>(rc.right - rc.left) * scale);
    const double hDip = std::round(static_cast<double>(rc.bottom - rc.top) * scale);
    if (wDip >= 480.0 && hDip >= 320.0 &&
        (std::abs(wDip - settings_.window.width) >= 1.0 ||
         std::abs(hDip - settings_.window.height) >= 1.0)) {
        settings_.window.width = wDip;
        settings_.window.height = hDip;
        ScheduleSaveSettings();
    }
    if (IsWindowVisible(hwnd_)) {
        if (PresentLayeredFrame() && layout_.gridColumns > 0) {
            preferredColumns_ = layout_.gridColumns;
        }
    }
}

void MainWindow::OnMouseMove(int xPx, int yPx) {
    if (!trackingMouseLeave_) {
        TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd_, 0};
        TrackMouseEvent(&tme);
        trackingMouseLeave_ = true;
    }

    const float xDip = PxToDip(xPx);
    const float yDip = PxToDip(yPx);

    if (dragCandidate_ != DragKind::None) {
        if (!dragActive_) {
            const int dx = std::abs(xPx - dragOriginPx_.x);
            const int dy = std::abs(yPx - dragOriginPx_.y);
            if (dx >= GetSystemMetrics(SM_CXDRAG) || dy >= GetSystemMetrics(SM_CYDRAG)) {
                dragActive_ = true;
            }
        }
        if (dragActive_) {
            const int hitGrp = HitTestGroup(xDip, yDip);
            const int hitTile = HitTestTile(xDip, yDip);
            int nextTargetGrp = -1;
            int nextTargetTile = -1;

            if (dragCandidate_ == DragKind::Group) {
                dragGroupCursorYDip_ = yDip;
                int visibleCount = 0;
                int gapIdx = 0;
                bool gapFound = false;
                for (std::size_t gi = 0; gi < layout_.groupRects.size(); ++gi) {
                    const RectDip& gr = layout_.groupRects[gi];
                    if (gr.Height() <= 0.0f) {
                        continue;
                    }
                    ++visibleCount;
                    const float midY = (gr.top + gr.bottom) * 0.5f;
                    if (!gapFound && yDip < midY) {
                        gapIdx = static_cast<int>(gi);
                        gapFound = true;
                    }
                }
                if (!gapFound) {
                    gapIdx = visibleCount;
                }
                if (visibleCount > 0 && dragStartIndex_ >= 0) {
                    if (gapIdx == dragStartIndex_ || gapIdx == dragStartIndex_ + 1) {
                        nextTargetGrp = -1;
                    } else if (gapIdx < dragStartIndex_) {
                        nextTargetGrp = gapIdx;
                    } else {
                        nextTargetGrp = gapIdx - 1;
                    }
                }
                dragTargetGroupIdx_ = nextTargetGrp;
                dragTargetTileIdx_ = -1;
                RequestRender();
                return;
            } else if (dragCandidate_ == DragKind::Tile) {
                dragTileCursorXDip_ = xDip;
                dragTileCursorYDip_ = yDip;
                bool nextIntoFolder = false;
                if (searchQueryWide_.empty() && activeGroupIndex_ < catalog_.groups.size() &&
                    dragStartIndex_ >= 0 &&
                    static_cast<std::size_t>(dragStartIndex_) < displayedItems_.size() &&
                    displayedItems_[static_cast<std::size_t>(dragStartIndex_)].item != nullptr) {
                    const auto& activeGrp = catalog_.groups[activeGroupIndex_];
                    const auto* srcItem =
                        displayedItems_[static_cast<std::size_t>(dragStartIndex_)].item;
                    const auto srcPhys = core::ResolvePhysicalDiskEntry(*srcItem);
                    std::error_code ec;

                    if (activeGrp.kind == core::GroupKind::Manual) {
                        if (hitGrp >= 0 && static_cast<std::size_t>(hitGrp) != activeGroupIndex_ &&
                            static_cast<std::size_t>(hitGrp) < catalog_.groups.size()) {
                            const auto& dstGrp = catalog_.groups[static_cast<std::size_t>(hitGrp)];
                            if (dstGrp.kind == core::GroupKind::Manual) {
                                nextTargetGrp = hitGrp;
                            } else if (dstGrp.kind == core::GroupKind::LinkedFolder &&
                                       srcPhys.has_value() && dstGrp.linkedFolderPath.has_value() &&
                                       !dstGrp.linkedFolderPath->empty()) {
                                const std::filesystem::path dstDir =
                                    core::utf8::PathFromUtf8(*dstGrp.linkedFolderPath);
                                if (std::filesystem::is_directory(dstDir, ec) &&
                                    core::CanMoveIntoFolder(srcPhys->path, dstDir)) {
                                    nextTargetGrp = hitGrp;
                                }
                            }
                        } else if (hitTile >= 0) {
                            nextTargetTile = hitTile;
                            if (hitTile != dragStartIndex_ && srcPhys.has_value() &&
                                static_cast<std::size_t>(hitTile) < displayedItems_.size() &&
                                static_cast<std::size_t>(hitTile) < layout_.tileRects.size()) {
                                const auto* dstItem =
                                    displayedItems_[static_cast<std::size_t>(hitTile)].item;
                                if (dstItem != nullptr &&
                                    dstItem->kind == core::ItemKind::Folder) {
                                    const std::filesystem::path dstDir =
                                        core::utf8::PathFromUtf8(dstItem->targetPath);
                                    const auto& dstRc =
                                        layout_.tileRects[static_cast<std::size_t>(hitTile)];
                                    if (std::filesystem::is_directory(dstDir, ec) &&
                                        core::CanMoveIntoFolder(srcPhys->path, dstDir) &&
                                        core::ClassifyFolderTileDropZone(xDip, dstRc.left,
                                                                         dstRc.right) ==
                                            core::TileDropZone::MoveIntoFolder) {
                                        nextIntoFolder = true;
                                    }
                                }
                            }
                        }
                    } else if (activeGrp.kind == core::GroupKind::LinkedFolder &&
                               srcPhys.has_value()) {
                        if (hitGrp >= 0 && static_cast<std::size_t>(hitGrp) != activeGroupIndex_ &&
                            static_cast<std::size_t>(hitGrp) < catalog_.groups.size()) {
                            const auto& dstGrp = catalog_.groups[static_cast<std::size_t>(hitGrp)];
                            if (dstGrp.kind == core::GroupKind::LinkedFolder &&
                                dstGrp.linkedFolderPath.has_value() &&
                                !dstGrp.linkedFolderPath->empty()) {
                                const std::filesystem::path dstDir =
                                    core::utf8::PathFromUtf8(*dstGrp.linkedFolderPath);
                                if (std::filesystem::is_directory(dstDir, ec) &&
                                    core::CanMoveIntoFolder(srcPhys->path, dstDir)) {
                                    nextTargetGrp = hitGrp;
                                }
                            }
                        } else if (hitTile >= 0 && hitTile != dragStartIndex_ &&
                                   static_cast<std::size_t>(hitTile) < displayedItems_.size()) {
                            const auto* dstItem =
                                displayedItems_[static_cast<std::size_t>(hitTile)].item;
                            if (dstItem != nullptr && dstItem->kind == core::ItemKind::Folder) {
                                const std::filesystem::path dstDir =
                                    core::utf8::PathFromUtf8(dstItem->targetPath);
                                if (std::filesystem::is_directory(dstDir, ec) &&
                                    core::CanMoveIntoFolder(srcPhys->path, dstDir)) {
                                    nextTargetTile = hitTile;
                                    nextIntoFolder = true;
                                }
                            }
                        }
                    }
                }
                dragTargetGroupIdx_ = nextTargetGrp;
                dragTargetTileIdx_ = nextTargetTile;
                dragTileIntoFolder_ = nextIntoFolder;
                RequestRender();
                return;
            }
        }
    }

    const int newGroup = HitTestGroup(xDip, yDip);
    const int newTile = HitTestTile(xDip, yDip);
    const HeaderButton newBtn = HitTestHeaderButton(xDip, yDip);
    const SidebarButton newSideBtn = HitTestSidebarButton(xDip, yDip);
    const bool groupChanged = (newGroup != hoveredGroupIdx_);

    if (groupChanged) {
        hoveredGroupIdx_ = newGroup;
        if (settings_.behavior.hoverSwitchGroup && newGroup >= 0) {
            SetTimer(hwnd_, kTimerHoverGroup, 180, nullptr);
        } else {
            KillTimer(hwnd_, kTimerHoverGroup);
        }
    }

    const bool btnChanged = (newBtn != hoveredHeaderBtn_ || newSideBtn != hoveredSidebarBtn_);
    const bool changed = (groupChanged || newTile != hoveredTileIdx_ || btnChanged);
    hoveredTileIdx_ = newTile;
    hoveredHeaderBtn_ = newBtn;
    hoveredSidebarBtn_ = newSideBtn;

    if (btnChanged) {
        UpdateHeaderTooltip(newBtn, newSideBtn);
    }
    if (changed) {
        RequestRender();
    }
}

void MainWindow::OnMouseLeave() {
    trackingMouseLeave_ = false;
    KillTimer(hwnd_, kTimerHoverGroup);
    if (hoveredGroupIdx_ != -1 || hoveredTileIdx_ != -1 ||
        hoveredHeaderBtn_ != HeaderButton::None ||
        hoveredSidebarBtn_ != SidebarButton::None) {
        hoveredGroupIdx_ = -1;
        hoveredTileIdx_ = -1;
        hoveredHeaderBtn_ = HeaderButton::None;
        hoveredSidebarBtn_ = SidebarButton::None;
        UpdateHeaderTooltip(HeaderButton::None, SidebarButton::None);
        RequestRender();
    }
}

void MainWindow::OnLeftButtonDown(int xPx, int yPx) {
    POINT screenPt{xPx, yPx};
    ClientToScreen(hwnd_, &screenPt);
    if (const UINT wmsz = HitTestResizeWmsz(hwnd_, screenPt.x, screenPt.y, dpi_); wmsz != 0) {
        ReleaseCapture();
        SendMessageW(hwnd_, WM_SYSCOMMAND, SC_SIZE | wmsz, 0);
        return;
    }

    const float xDip = PxToDip(xPx);
    const float yDip = PxToDip(yPx);

    if (const HeaderButton btn = HitTestHeaderButton(xDip, yDip); btn != HeaderButton::None) {
        if (btn == HeaderButton::Pin) {
            settings_.window.alwaysTopmost = !settings_.window.alwaysTopmost;
            SetWindowPos(hwnd_, settings_.window.alwaysTopmost ? HWND_TOPMOST : HWND_NOTOPMOST, 0,
                         0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            if (core::ShouldHideOnDeactivate(settings_.window.hidePolicy,
                                             settings_.window.alwaysTopmost)) {
                wasForegroundSinceShow_ = (GetForegroundWindow() == hwnd_);
                initialForeignFg_ = nullptr;
                lastShownTickMs_ = GetTickCount64();
                SetTimer(hwnd_, kTimerFocusWatch, 120, nullptr);
            } else {
                KillTimer(hwnd_, kTimerFocusWatch);
            }
            ScheduleSaveSettings();
            UpdateHeaderTooltip(btn, SidebarButton::None);
            RequestRender();
        } else if (btn == HeaderButton::Refresh) {
            SyncAllLinkedFolders(true);
        } else if (btn == HeaderButton::Settings) {
            OpenSettingsWindow();
        } else if (btn == HeaderButton::Hide) {
            HideWindow();
        }
        return;
    }

    if (const SidebarButton sbtn = HitTestSidebarButton(xDip, yDip);
        sbtn != SidebarButton::None) {
        searchFocused_ = false;
        KillTimer(hwnd_, kTimerCaret);
        ModalGuard guard(modalDepth_);
        if (sbtn == SidebarButton::NewGroup) {
            CreateManualGroupInteractive();
        } else {
            CreateLinkedFolderGroupInteractive();
        }
        return;
    }

    if (layout_.searchBoxRect.Contains(xDip, yDip)) {
        searchFocused_ = true;
        searchCaretIndex_ = searchQueryWide_.size();
        caretVisible_ = true;
        SetTimer(hwnd_, kTimerCaret, 530, nullptr);
        RequestRender();
        return;
    }

    searchFocused_ = false;
    KillTimer(hwnd_, kTimerCaret);

    if (const int gIdx = HitTestGroup(xDip, yDip); gIdx >= 0) {
        SelectGroup(static_cast<std::size_t>(gIdx), true);
        dragCandidate_ = DragKind::Group;
        dragActive_ = false;
        dragStartIndex_ = gIdx;
        dragOriginPx_ = {xPx, yPx};
        dragTargetGroupIdx_ = -1;
        dragTargetTileIdx_ = -1;
        SetCapture(hwnd_);
        return;
    }

    if (const int tIdx = HitTestTile(xDip, yDip); tIdx >= 0) {
        selectedTileIdx_ = tIdx;
        dragCandidate_ = DragKind::Tile;
        dragActive_ = false;
        dragStartIndex_ = tIdx;
        dragOriginPx_ = {xPx, yPx};
        dragTargetGroupIdx_ = -1;
        dragTargetTileIdx_ = -1;
        dragTileIntoFolder_ = false;
        dragTileCursorXDip_ = xDip;
        dragTileCursorYDip_ = yDip;
        if (static_cast<std::size_t>(tIdx) < layout_.tileRects.size()) {
            const RectDip& tr = layout_.tileRects[static_cast<std::size_t>(tIdx)];
            const float cx = (tr.left + tr.right) * 0.5f;
            const float cy = (tr.top + tr.bottom) * 0.5f;
            const float maxOx = std::max(8.0f, tr.Width() * 0.35f);
            const float maxOy = std::max(8.0f, tr.Height() * 0.35f);
            dragTileGrabOffsetXDip_ = std::clamp(xDip - cx, -maxOx, maxOx);
            dragTileGrabOffsetYDip_ = std::clamp(yDip - cy, -maxOy, maxOy);
        } else {
            dragTileGrabOffsetXDip_ = 0.0f;
            dragTileGrabOffsetYDip_ = 0.0f;
        }
        SetCapture(hwnd_);
        RequestRender();
        return;
    }

    if (layout_.contentCardRect.Contains(xDip, yDip)) {
        selectedTileIdx_ = -1;
    }
    RequestRender();
}

void MainWindow::OnLeftButtonUp(int xPx, int yPx) {
    if (dragCandidate_ == DragKind::None) {
        return;
    }

    const DragKind kind = dragCandidate_;
    const bool wasDragged = dragActive_;
    const int startIdx = dragStartIndex_;
    const int targetGrp = dragTargetGroupIdx_;
    const int targetTile = dragTargetTileIdx_;
    const bool intoFolder = dragTileIntoFolder_;

    CancelInternalDrag();
    if (GetCapture() == hwnd_) {
        ReleaseCapture();
    }

    if (wasDragged) {
        if (kind == DragKind::Group && startIdx >= 0 && targetGrp >= 0 && startIdx != targetGrp) {
            if (core::ReorderGroup(catalog_.groups, static_cast<std::size_t>(startIdx),
                                   static_cast<std::size_t>(targetGrp))) {
                activeGroupIndex_ = static_cast<std::size_t>(targetGrp);
                settings_.behavior.groupSort = core::SortOrder::Custom;
                settingsWindow_.SyncFromExternalSettings(settings_);
                ScheduleSaveSettings();
                ScheduleSaveCatalog();
                RebuildDisplayedItems();
                statusText_ = "\u5DF2\u8C03\u6574\u5206\u7EC4\u987A\u5E8F";
            }
        } else if (kind == DragKind::Tile && startIdx >= 0 && searchQueryWide_.empty() &&
                   activeGroupIndex_ < catalog_.groups.size() &&
                   static_cast<std::size_t>(startIdx) < displayedItems_.size() &&
                   displayedItems_[static_cast<std::size_t>(startIdx)].item != nullptr) {
            const auto& activeGrp = catalog_.groups[activeGroupIndex_];
            const core::LaunchItem* srcItemPtr =
                displayedItems_[static_cast<std::size_t>(startIdx)].item;
            const auto srcPhys = core::ResolvePhysicalDiskEntry(*srcItemPtr);

            if (intoFolder && targetTile >= 0 && targetTile != startIdx &&
                static_cast<std::size_t>(targetTile) < displayedItems_.size() &&
                displayedItems_[static_cast<std::size_t>(targetTile)].item != nullptr &&
                displayedItems_[static_cast<std::size_t>(targetTile)].item->kind ==
                    core::ItemKind::Folder &&
                srcPhys.has_value()) {
                const std::filesystem::path dstDir = core::utf8::PathFromUtf8(
                    displayedItems_[static_cast<std::size_t>(targetTile)].item->targetPath);
                std::size_t srcGroupIdx = activeGroupIndex_;
                std::size_t srcItemIdx = static_cast<std::size_t>(startIdx);
                const bool foundSrc = FindCatalogIndices(srcItemPtr, srcGroupIdx, srcItemIdx);
                if (core::CanMoveIntoFolder(srcPhys->path, dstDir)) {
                    ModalGuard guard(modalDepth_);
                    const platform::ShellMoveBatchResult moveRes =
                        platform::MovePathsWithShellOperation(hwnd_, {srcPhys->path}, dstDir);
                    if (moveRes.movedCount > 0) {
                        const bool en = core::IsEnglishUi(settings_.appearance.language);
                        if (activeGrp.kind == core::GroupKind::Manual && foundSrc) {
                            (void)core::RemoveItemFromManualGroup(catalog_.groups[srcGroupIdx],
                                                                  srcItemIdx);
                        } else if (activeGrp.kind == core::GroupKind::LinkedFolder) {
                            (void)core::SyncLinkedFolderGroup(catalog_.groups[activeGroupIndex_]);
                            core::SortItems(catalog_.groups[activeGroupIndex_].items,
                                            settings_.behavior.itemSort);
                        }
                        SyncLinkedGroupsMatchingDirectory(srcPhys->path.parent_path());
                        SyncLinkedGroupsMatchingDirectory(dstDir);
                        selectedTileIdx_ = -1;
                        searchEngine_.Rebuild(catalog_);
                        RebuildDisplayedItems();
                        ScheduleSaveCatalog();
                        const std::string folderName = core::utf8::PathToUtf8(dstDir.filename());
                        statusText_ = en ? ("Moved into \"" + folderName + "\"")
                                         : ("\u5DF2\u79FB\u52A8\u5230\u6587\u4EF6\u5939 \"" +
                                            folderName + "\"");
                        if (logger_ != nullptr) {
                            logger_->Info("MoveTileIntoFolder src='" +
                                          core::utf8::PathToUtf8(srcPhys->path) + "' dst='" +
                                          core::utf8::PathToUtf8(dstDir) + "'");
                        }
                    }
                }
            } else if (targetGrp >= 0 && static_cast<std::size_t>(targetGrp) != activeGroupIndex_ &&
                       static_cast<std::size_t>(targetGrp) < catalog_.groups.size()) {
                const auto& dstGrp = catalog_.groups[static_cast<std::size_t>(targetGrp)];
                if (activeGrp.kind == core::GroupKind::Manual &&
                    dstGrp.kind == core::GroupKind::Manual) {
                    if (core::MoveItemBetweenManualGroups(
                            catalog_, activeGroupIndex_, static_cast<std::size_t>(startIdx),
                            static_cast<std::size_t>(targetGrp))) {
                        searchEngine_.Rebuild(catalog_);
                        RebuildDisplayedItems();
                        ScheduleSaveCatalog();
                        statusText_ = "\u5DF2\u79FB\u52A8\u6761\u76EE\u81F3 \"" + dstGrp.name + "\"";
                    }
                } else if (activeGrp.kind == core::GroupKind::Manual &&
                           dstGrp.kind == core::GroupKind::LinkedFolder &&
                           dstGrp.linkedFolderPath.has_value() && srcPhys.has_value()) {
                    const std::filesystem::path dstDir =
                        core::utf8::PathFromUtf8(*dstGrp.linkedFolderPath);
                    std::size_t srcGroupIdx = activeGroupIndex_;
                    std::size_t srcItemIdx = static_cast<std::size_t>(startIdx);
                    const bool foundSrc = FindCatalogIndices(srcItemPtr, srcGroupIdx, srcItemIdx);
                    if (core::CanMoveIntoFolder(srcPhys->path, dstDir)) {
                        ModalGuard guard(modalDepth_);
                        const platform::ShellMoveBatchResult moveRes =
                            platform::MovePathsWithShellOperation(hwnd_, {srcPhys->path}, dstDir);
                        if (moveRes.movedCount > 0) {
                            const bool en = core::IsEnglishUi(settings_.appearance.language);
                            if (foundSrc) {
                                (void)core::RemoveItemFromManualGroup(catalog_.groups[srcGroupIdx],
                                                                      srcItemIdx);
                            }
                            (void)core::SyncLinkedFolderGroup(
                                catalog_.groups[static_cast<std::size_t>(targetGrp)]);
                            core::SortItems(
                                catalog_.groups[static_cast<std::size_t>(targetGrp)].items,
                                settings_.behavior.itemSort);
                            SyncLinkedGroupsMatchingDirectory(srcPhys->path.parent_path());
                            selectedTileIdx_ = -1;
                            searchEngine_.Rebuild(catalog_);
                            RebuildDisplayedItems();
                            ScheduleSaveCatalog();
                            statusText_ = en ? ("Moved into \"" + dstGrp.name + "\"")
                                             : ("\u5DF2\u79FB\u52A8\u5230 \"" + dstGrp.name + "\"");
                        }
                    }
                } else if (activeGrp.kind == core::GroupKind::LinkedFolder &&
                           dstGrp.kind == core::GroupKind::LinkedFolder &&
                           dstGrp.linkedFolderPath.has_value() && srcPhys.has_value()) {
                    const std::filesystem::path dstFolder =
                        core::utf8::PathFromUtf8(*dstGrp.linkedFolderPath);
                    MoveLinkedEntriesIntoFolder(activeGroupIndex_,
                                                static_cast<std::size_t>(targetGrp),
                                                {srcPhys->path}, dstFolder, false);
                }
            } else if (activeGrp.kind == core::GroupKind::Manual && !intoFolder &&
                       targetTile >= 0 && targetTile != startIdx) {
                if (core::ReorderItem(catalog_.groups[activeGroupIndex_].items,
                                      static_cast<std::size_t>(startIdx),
                                      static_cast<std::size_t>(targetTile))) {
                    settings_.behavior.itemSort = core::SortOrder::Custom;
                    settingsWindow_.SyncFromExternalSettings(settings_);
                    selectedTileIdx_ = targetTile;
                    searchEngine_.Rebuild(catalog_);
                    RebuildDisplayedItems();
                    ScheduleSaveSettings();
                    ScheduleSaveCatalog();
                    statusText_ = "\u5DF2\u8C03\u6574\u56FE\u6807\u6392\u5E8F";
                }
            }
        }
        RequestRender();
        return;
    }

    // Standard single-click launch when released without dragging
    if (kind == DragKind::Tile && !settings_.behavior.doubleClickToLaunch && startIdx >= 0) {
        const float xDip = PxToDip(xPx);
        const float yDip = PxToDip(yPx);
        if (HitTestTile(xDip, yDip) == startIdx) {
            LaunchDisplayedIndex(static_cast<std::size_t>(startIdx));
        }
    }
}

void MainWindow::OnLeftButtonDoubleClick(int xPx, int yPx) {
    if (!settings_.behavior.doubleClickToLaunch) {
        return;
    }
    CancelInternalDrag();
    const float xDip = PxToDip(xPx);
    const float yDip = PxToDip(yPx);
    if (const int tIdx = HitTestTile(xDip, yDip); tIdx >= 0) {
        selectedTileIdx_ = tIdx;
        LaunchDisplayedIndex(static_cast<std::size_t>(tIdx));
    }
}

void MainWindow::OnRightButtonUp(int xPx, int yPx) {
    const float xDip = PxToDip(xPx);
    const float yDip = PxToDip(yPx);
    POINT screenPt{xPx, yPx};
    ClientToScreen(hwnd_, &screenPt);

    if (layout_.sidebarRect.Contains(xDip, yDip)) {
        const int gIdx = HitTestGroup(xDip, yDip);
        const bool clickedGroup = (gIdx >= 0 && static_cast<std::size_t>(gIdx) < catalog_.groups.size());
        const bool isLinked =
            clickedGroup &&
            catalog_.groups[static_cast<std::size_t>(gIdx)].kind == core::GroupKind::LinkedFolder;

        ModalGuard guard(modalDepth_);
        const bool en = core::IsEnglishUi(settings_.appearance.language);
        const auto action = ShowGroupContextMenu(
            hwnd_, screenPt, palette_.isDark, clickedGroup, isLinked,
            clickedGroup ? static_cast<std::size_t>(gIdx) : 0u, catalog_.groups.size(), en);
        if (!action.has_value()) {
            return;
        }

        switch (*action) {
        case GroupMenuAction::NewManualGroup:
            CreateManualGroupInteractive();
            break;
        case GroupMenuAction::NewLinkedFolderGroup:
            CreateLinkedFolderGroupInteractive();
            break;
        case GroupMenuAction::RenameGroup:
            if (clickedGroup) {
                const auto idx = static_cast<std::size_t>(gIdx);
                if (auto name = ShowTextInputDialog(
                        hwnd_, palette_.isDark, en ? L"Rename Group" : L"\u91CD\u547D\u540D\u5206\u7EC4",
                        en ? L"New group name:" : L"\u65B0\u5206\u7EC4\u540D\u79F0:",
                        catalog_.groups[idx].name, en);
                    name.has_value()) {
                    if (core::RenameGroup(catalog_, idx, *name)) {
                        searchEngine_.Rebuild(catalog_);
                        RebuildDisplayedItems();
                        ScheduleSaveCatalog();
                        RequestRender();
                    }
                }
            }
            break;
        case GroupMenuAction::SyncLinkedGroup:
            if (clickedGroup) {
                const auto idx = static_cast<std::size_t>(gIdx);
                const auto res = core::SyncLinkedFolderGroup(catalog_.groups[idx]);
                core::SortItems(catalog_.groups[idx].items, settings_.behavior.itemSort);
                searchEngine_.Rebuild(catalog_);
                iconCache_.ClearMemoryCache();
                RebuildDisplayedItems();
                ScheduleSaveCatalog();
                statusText_ = "\u540C\u6B65\u5B8C\u6210 (+" + std::to_string(res.added) + " / -" +
                              std::to_string(res.removed) + ")";
                RequestRender();
            }
            break;
        case GroupMenuAction::MoveGroupUp:
            if (clickedGroup && gIdx > 0) {
                const auto idx = static_cast<std::size_t>(gIdx);
                if (core::ReorderGroup(catalog_.groups, idx, idx - 1)) {
                    activeGroupIndex_ = idx - 1;
                    settings_.behavior.groupSort = core::SortOrder::Custom;
                    settingsWindow_.SyncFromExternalSettings(settings_);
                    ScheduleSaveSettings();
                    ScheduleSaveCatalog();
                    RebuildDisplayedItems();
                    RequestRender();
                }
            }
            break;
        case GroupMenuAction::MoveGroupDown:
            if (clickedGroup && static_cast<std::size_t>(gIdx) + 1 < catalog_.groups.size()) {
                const auto idx = static_cast<std::size_t>(gIdx);
                if (core::ReorderGroup(catalog_.groups, idx, idx + 1)) {
                    activeGroupIndex_ = idx + 1;
                    settings_.behavior.groupSort = core::SortOrder::Custom;
                    settingsWindow_.SyncFromExternalSettings(settings_);
                    ScheduleSaveSettings();
                    ScheduleSaveCatalog();
                    RebuildDisplayedItems();
                    RequestRender();
                }
            }
            break;
        case GroupMenuAction::DeleteGroup:
            if (clickedGroup) {
                const auto idx = static_cast<std::size_t>(gIdx);
                const std::wstring confirm =
                    en ? (L"Delete group \"" + core::utf8::Utf8ToWide(catalog_.groups[idx].name) +
                          L"\" and all its items?")
                       : (L"\u786E\u5B9A\u5220\u9664\u5206\u7EC4 \"" +
                          core::utf8::Utf8ToWide(catalog_.groups[idx].name) +
                          L"\" \u53CA\u5176\u5185\u90E8\u6761\u76EE\u5417\uFF1F");
                if (MessageBoxW(hwnd_, confirm.c_str(),
                                en ? L"Delete Group" : L"\u5220\u9664\u5206\u7EC4",
                                MB_YESNO | MB_ICONWARNING) == IDYES) {
                    core::DeleteGroup(catalog_, idx);
                    activeGroupIndex_ =
                        std::min(activeGroupIndex_, catalog_.groups.size() - 1);
                    settings_.state.lastSelectedGroupId = catalog_.groups[activeGroupIndex_].id;
                    RestartFolderWatchers();
                    searchEngine_.Rebuild(catalog_);
                    RebuildDisplayedItems();
                    ScheduleSaveSettings();
                    ScheduleSaveCatalog();
                    RequestRender();
                }
            }
            break;
        }
        return;
    }

    if (layout_.contentCardRect.Contains(xDip, yDip) && activeGroupIndex_ < catalog_.groups.size()) {
        const int tIdx = HitTestTile(xDip, yDip);
        const bool clickedItem =
            (tIdx >= 0 && static_cast<std::size_t>(tIdx) < displayedItems_.size() &&
             displayedItems_[static_cast<std::size_t>(tIdx)].item != nullptr);

        std::size_t targetGroupIdx = activeGroupIndex_;
        std::size_t targetItemIdx = 0;
        bool foundIndices = false;
        if (clickedItem) {
            selectedTileIdx_ = tIdx;
            foundIndices = FindCatalogIndices(displayedItems_[static_cast<std::size_t>(tIdx)].item,
                                              targetGroupIdx, targetItemIdx);
        }

        const bool isManual =
            (targetGroupIdx < catalog_.groups.size() &&
             catalog_.groups[targetGroupIdx].kind == core::GroupKind::Manual);
        const bool curAdmin =
            foundIndices ? catalog_.groups[targetGroupIdx].items[targetItemIdx].runAsAdmin : false;
        bool canRestoreToDesktop = false;
        if (foundIndices && settings_.behavior.desktopArchiveDir.has_value() &&
            !settings_.behavior.desktopArchiveDir->empty()) {
            const std::filesystem::path archiveRoot =
                core::utf8::PathFromUtf8(*settings_.behavior.desktopArchiveDir);
            canRestoreToDesktop =
                core::FindArchivedPhysicalPath(catalog_.groups[targetGroupIdx].items[targetItemIdx],
                                               archiveRoot)
                    .has_value();
        }

        ModalGuard guard(modalDepth_);
        const bool en = core::IsEnglishUi(settings_.appearance.language);
        const bool allowNewDiskFolder = searchQueryWide_.empty();
        const auto phys =
            foundIndices
                ? core::ResolvePhysicalDiskEntry(catalog_.groups[targetGroupIdx].items[targetItemIdx])
                : std::nullopt;
        const bool canDeleteDiskFile = phys.has_value();
        const bool targetIsFolder =
            phys.has_value()
                ? phys->isDirectory
                : (foundIndices &&
                   catalog_.groups[targetGroupIdx].items[targetItemIdx].kind ==
                       core::ItemKind::Folder);
        const auto action = ShowItemContextMenu(
            hwnd_, screenPt, palette_.isDark, clickedItem && foundIndices, isManual, curAdmin,
            settings_.behavior.itemSort, en, canRestoreToDesktop, allowNewDiskFolder,
            canDeleteDiskFile, targetIsFolder);
        if (!action.has_value()) {
            return;
        }

        switch (*action) {
        case ItemMenuAction::OpenItem:
            if (clickedItem) {
                LaunchDisplayedIndex(static_cast<std::size_t>(tIdx));
            }
            break;
        case ItemMenuAction::RunAsAdminOnce:
            if (foundIndices) {
                bool autoRecovered = false;
                if (!EnsureLaunchTargetReady(targetGroupIdx, targetItemIdx, autoRecovered)) {
                    break;
                }
                core::LaunchItem elevated = catalog_.groups[targetGroupIdx].items[targetItemIdx];
                elevated.runAsAdmin = true;
                const auto lr = platform::LaunchCatalogItem(elevated);
                if (lr.ok) {
                    auto& launchedItem = catalog_.groups[targetGroupIdx].items[targetItemIdx];
                    if ((launchedItem.kind == core::ItemKind::File ||
                         launchedItem.kind == core::ItemKind::Folder) &&
                        (!launchedItem.fileId.has_value() || launchedItem.fileId->empty())) {
                        launchedItem.fileId = core::CaptureFileIdentity(
                            core::utf8::PathFromUtf8(launchedItem.targetPath));
                    }
                    launchedItem.launchCount += 1;
                    launchedItem.lastLaunchedAt = CurrentUtcIsoTimestamp();
                    ScheduleSaveCatalog();
                    if (core::ShouldHideAfterLaunch(settings_.window.hidePolicy)) {
                        HideWindow();
                    }
                } else {
                    statusText_ = "\u63D0\u6743\u542F\u52A8\u5931\u8D25: " + lr.error;
                }
                RequestRender();
            }
            break;
        case ItemMenuAction::OpenLocation:
            if (foundIndices) {
                const auto& item = catalog_.groups[targetGroupIdx].items[targetItemIdx];
                const auto revealRes = platform::RevealItemLocation(item);
                if (logger_ != nullptr) {
                    logger_->Info("OpenLocation item='" + item.name + "' target='" +
                                  item.targetPath + "' lnk='" + item.lnkPath.value_or("") +
                                  "' resolved='" + revealRes.resolvedPath +
                                  "' ok=" + (revealRes.ok ? "true" : "false"));
                }
                if (!revealRes.ok) {
                    statusText_ = (en ? "Open location failed: " : "\u6253\u5F00\u6240\u5728\u4F4D\u7F6E\u5931\u8D25: ") +
                                  revealRes.error;
                    RequestRender();
                }
            }
            break;
        case ItemMenuAction::RestoreToDesktop:
            if (foundIndices && settings_.behavior.desktopArchiveDir.has_value() &&
                !settings_.behavior.desktopArchiveDir->empty()) {
                core::LaunchItem& item = catalog_.groups[targetGroupIdx].items[targetItemIdx];
                const std::filesystem::path archiveRoot =
                    core::utf8::PathFromUtf8(*settings_.behavior.desktopArchiveDir);
                if (const auto archived = core::FindArchivedPhysicalPath(item, archiveRoot);
                    archived.has_value()) {
                    const auto restoreRes =
                        platform::RestoreArchivedItemToDesktop(hwnd_, *archived);
                    if (restoreRes.ok) {
                        const std::string restoredUtf8 =
                            core::utf8::PathToUtf8(restoreRes.restoredPath);
                        if (item.lnkPath.has_value() && !item.lnkPath->empty() &&
                            core::IsPathEqualOrUnder(
                                core::utf8::NormalizeWindowsPathInput(
                                    core::utf8::Utf8ToWide(*item.lnkPath)),
                                archiveRoot)) {
                            item.lnkPath = restoredUtf8;
                        } else {
                            item.targetPath = restoredUtf8;
                        }
                        if (item.kind == core::ItemKind::File ||
                            item.kind == core::ItemKind::Folder) {
                            item.fileId = core::CaptureFileIdentity(
                                core::utf8::PathFromUtf8(item.targetPath));
                        }
                        if (logger_ != nullptr) {
                            logger_->Info("RestoreToDesktop item='" + item.name + "' from='" +
                                          core::utf8::PathToUtf8(*archived) + "' to='" +
                                          restoredUtf8 + "'");
                        }
                        searchEngine_.Rebuild(catalog_);
                        iconCache_.ClearMemoryCache();
                        RebuildDisplayedItems();
                        ScheduleSaveCatalog();
                        statusText_ =
                            en ? ("Restored to Desktop: " + item.name)
                               : ("\u5DF2\u79FB\u56DE\u684C\u9762: " + item.name);
                    } else {
                        statusText_ =
                            (en ? "Restore to Desktop failed: " : "\u79FB\u56DE\u684C\u9762\u5931\u8D25: ") +
                            restoreRes.error;
                    }
                    RequestRender();
                }
            }
            break;
        case ItemMenuAction::EditItem:
            if (foundIndices) {
                core::LaunchItem& item = catalog_.groups[targetGroupIdx].items[targetItemIdx];
                if (ShowItemEditDialog(hwnd_, palette_.isDark,
                                       en ? L"Edit Launch Item" : L"\u7F16\u8F91\u542F\u52A8\u6761\u76EE",
                                       item, en)) {
                    if (item.kind == core::ItemKind::File ||
                        item.kind == core::ItemKind::Folder) {
                        item.fileId =
                            core::CaptureFileIdentity(core::utf8::PathFromUtf8(item.targetPath));
                    } else {
                        item.fileId = std::nullopt;
                    }
                    core::SortItems(catalog_.groups[targetGroupIdx].items,
                                    settings_.behavior.itemSort);
                    searchEngine_.Rebuild(catalog_);
                    iconCache_.ClearMemoryCache();
                    RebuildDisplayedItems();
                    ScheduleSaveCatalog();
                    RequestRender();
                }
            }
            break;
        case ItemMenuAction::ToggleRunAsAdmin:
            if (foundIndices) {
                auto& item = catalog_.groups[targetGroupIdx].items[targetItemIdx];
                item.runAsAdmin = !item.runAsAdmin;
                ScheduleSaveCatalog();
                RequestRender();
            }
            break;
        case ItemMenuAction::DeleteItem:
            if (foundIndices && isManual) {
                if (core::RemoveItemFromManualGroup(catalog_.groups[targetGroupIdx],
                                                    targetItemIdx)) {
                    searchEngine_.Rebuild(catalog_);
                    RebuildDisplayedItems();
                    ScheduleSaveCatalog();
                    RequestRender();
                }
            }
            break;
        case ItemMenuAction::RenameDiskItem:
            if (foundIndices) {
                RenameLinkedFolderEntryInteractive(targetGroupIdx, targetItemIdx);
            }
            break;
        case ItemMenuAction::DeleteDiskItem:
            if (foundIndices) {
                DeleteLinkedFolderEntryInteractive(targetGroupIdx, targetItemIdx);
            }
            break;
        case ItemMenuAction::NewDiskFolder:
            if (searchQueryWide_.empty()) {
                CreateLinkedFolderSubfolderInteractive(activeGroupIndex_);
            }
            break;
        case ItemMenuAction::AddFile:
            if (catalog_.groups[activeGroupIndex_].kind == core::GroupKind::Manual) {
                if (auto file = platform::PickFileDialog(hwnd_, L"\u6DFB\u52A0\u6587\u4EF6\u6216\u5E94\u7528");
                    file.has_value()) {
                    core::LaunchItem item = BuildLaunchItemFromPath(*file);
                    if (core::AddItemToManualGroup(catalog_.groups[activeGroupIndex_],
                                                   std::move(item), true)) {
                        core::SortItems(catalog_.groups[activeGroupIndex_].items,
                                        settings_.behavior.itemSort);
                        searchEngine_.Rebuild(catalog_);
                        RebuildDisplayedItems();
                        ScheduleSaveCatalog();
                        RequestRender();
                    }
                }
            }
            break;
        case ItemMenuAction::AddFolder:
            if (catalog_.groups[activeGroupIndex_].kind == core::GroupKind::Manual) {
                if (auto dir = platform::PickFolderDialog(hwnd_, L"\u6DFB\u52A0\u6587\u4EF6\u5939\u5FEB\u6377\u65B9\u5F0F");
                    dir.has_value()) {
                    core::LaunchItem item = BuildLaunchItemFromPath(*dir);
                    if (core::AddItemToManualGroup(catalog_.groups[activeGroupIndex_],
                                                   std::move(item), true)) {
                        core::SortItems(catalog_.groups[activeGroupIndex_].items,
                                        settings_.behavior.itemSort);
                        searchEngine_.Rebuild(catalog_);
                        RebuildDisplayedItems();
                        ScheduleSaveCatalog();
                        RequestRender();
                    }
                }
            }
            break;
        case ItemMenuAction::AddCustom:
            if (catalog_.groups[activeGroupIndex_].kind == core::GroupKind::Manual) {
                core::LaunchItem item;
                item.id = core::utf8::GenerateUuidV4();
                item.kind = core::ItemKind::Url;
                if (ShowItemEditDialog(
                        hwnd_, palette_.isDark,
                        en ? L"Add URL / Custom Item" : L"\u65B0\u589E\u81EA\u5B9A\u4E49\u6761\u76EE / \u7F51\u5740",
                        item, en)) {
                    if (core::AddItemToManualGroup(catalog_.groups[activeGroupIndex_],
                                                   std::move(item), true)) {
                        core::SortItems(catalog_.groups[activeGroupIndex_].items,
                                        settings_.behavior.itemSort);
                        searchEngine_.Rebuild(catalog_);
                        RebuildDisplayedItems();
                        ScheduleSaveCatalog();
                        RequestRender();
                    }
                }
            }
            break;
        case ItemMenuAction::SortCustom:
        case ItemMenuAction::SortCountDesc:
        case ItemMenuAction::SortNameAsc: {
            const core::SortOrder nextSort =
                (*action == ItemMenuAction::SortCountDesc)
                    ? core::SortOrder::LaunchCountDesc
                    : ((*action == ItemMenuAction::SortNameAsc) ? core::SortOrder::NameAsc
                                                                : core::SortOrder::Custom);
            settings_.behavior.itemSort = nextSort;
            for (auto& grp : catalog_.groups) {
                core::SortItems(grp.items, nextSort);
            }
            settingsWindow_.SyncFromExternalSettings(settings_);
            searchEngine_.Rebuild(catalog_);
            RebuildDisplayedItems();
            ScheduleSaveSettings();
            ScheduleSaveCatalog();
            RequestRender();
            break;
        }
        }
    }
}

void MainWindow::OnMouseWheel(int xScreenPx, int yScreenPx, short wheelDelta) {
    if (wheelDelta == 0) {
        return;
    }
    POINT clientPt{xScreenPx, yScreenPx};
    ScreenToClient(hwnd_, &clientPt);
    const float xDip = PxToDip(clientPt.x);
    const float yDip = PxToDip(clientPt.y);

    if (layout_.sidebarRect.Contains(xDip, yDip)) {
        SwitchGroupByDelta(wheelDelta > 0 ? -1 : 1);
        return;
    }

    const float step = 68.0f * (static_cast<float>(wheelDelta) / 120.0f);
    if (searchQueryWide_.empty()) {
        if (layout_.maxScrollDip <= 1.0f ||
            (wheelDelta > 0 && scrollOffsetDip_ <= 0.5f) ||
            (wheelDelta < 0 && scrollOffsetDip_ >= layout_.maxScrollDip - 0.5f)) {
            SwitchGroupByDelta(wheelDelta > 0 ? -1 : 1);
            return;
        }
    }

    scrollOffsetDip_ = std::clamp(scrollOffsetDip_ - step, 0.0f, layout_.maxScrollDip);
    RequestRender();
}

void MainWindow::OnKeyDown(WPARAM vk) {
    const bool ctrlDown = (GetKeyState(VK_CONTROL) & 0x8000) != 0;

    if (ctrlDown && vk == 'F') {
        searchFocused_ = true;
        searchCaretIndex_ = searchQueryWide_.size();
        caretVisible_ = true;
        SetTimer(hwnd_, kTimerCaret, 530, nullptr);
        RequestRender();
        return;
    }

    if (ctrlDown && vk == 'V' &&
        (searchFocused_ || settings_.behavior.searchActivation == core::SearchActivationMode::TypeToSearch)) {
        std::wstring clip = ReadClipboardText(hwnd_);
        clip.erase(std::remove_if(clip.begin(), clip.end(),
                                  [](wchar_t c) { return c == L'\r' || c == L'\n'; }),
                   clip.end());
        if (!clip.empty()) {
            searchFocused_ = true;
            const std::size_t pos = std::min(searchCaretIndex_, searchQueryWide_.size());
            searchQueryWide_.insert(pos, clip);
            searchCaretIndex_ = pos + clip.size();
            scrollOffsetDip_ = 0.0f;
            RebuildDisplayedItems();
            RequestRender();
        }
        return;
    }

    if (ctrlDown && vk == VK_BACK) {
        if (!searchQueryWide_.empty()) {
            searchQueryWide_.clear();
            searchCaretIndex_ = 0;
            scrollOffsetDip_ = 0.0f;
            RebuildDisplayedItems();
            RequestRender();
        }
        return;
    }

    if (vk == VK_ESCAPE) {
        if (!searchQueryWide_.empty()) {
            searchQueryWide_.clear();
            searchCaretIndex_ = 0;
            scrollOffsetDip_ = 0.0f;
            RebuildDisplayedItems();
            RequestRender();
        } else {
            HideWindow();
        }
        return;
    }

    if (vk == VK_RETURN) {
        if (!displayedItems_.empty()) {
            const std::size_t targetIdx =
                (selectedTileIdx_ >= 0 &&
                 static_cast<std::size_t>(selectedTileIdx_) < displayedItems_.size())
                    ? static_cast<std::size_t>(selectedTileIdx_)
                    : 0u;
            LaunchDisplayedIndex(targetIdx);
        }
        return;
    }

    if (vk == VK_BACK &&
        (searchFocused_ || settings_.behavior.searchActivation == core::SearchActivationMode::TypeToSearch)) {
        if (searchCaretIndex_ > 0 && !searchQueryWide_.empty()) {
            const std::size_t pos = std::min(searchCaretIndex_, searchQueryWide_.size());
            searchQueryWide_.erase(pos - 1, 1);
            searchCaretIndex_ = pos - 1;
            scrollOffsetDip_ = 0.0f;
            RebuildDisplayedItems();
            RequestRender();
        }
        return;
    }

    if (vk == VK_DELETE && searchFocused_) {
        if (searchCaretIndex_ < searchQueryWide_.size()) {
            searchQueryWide_.erase(searchCaretIndex_, 1);
            scrollOffsetDip_ = 0.0f;
            RebuildDisplayedItems();
            RequestRender();
        }
        return;
    }

    if (!searchFocused_ && (vk == VK_F2 || vk == VK_DELETE) && selectedTileIdx_ >= 0 &&
        static_cast<std::size_t>(selectedTileIdx_) < displayedItems_.size() &&
        displayedItems_[static_cast<std::size_t>(selectedTileIdx_)].item != nullptr) {
        std::size_t targetGroupIdx = activeGroupIndex_;
        std::size_t targetItemIdx = 0;
        if (FindCatalogIndices(displayedItems_[static_cast<std::size_t>(selectedTileIdx_)].item,
                               targetGroupIdx, targetItemIdx) &&
            targetGroupIdx < catalog_.groups.size()) {
            ModalGuard guard(modalDepth_);
            if (vk == VK_F2) {
                RenameLinkedFolderEntryInteractive(targetGroupIdx, targetItemIdx);
                return;
            }
            if (core::ResolvePhysicalDiskEntry(
                    catalog_.groups[targetGroupIdx].items[targetItemIdx])
                    .has_value()) {
                DeleteLinkedFolderEntryInteractive(targetGroupIdx, targetItemIdx);
                return;
            }
        }
    }

    if (vk == VK_HOME && searchFocused_) {
        searchCaretIndex_ = 0;
        RequestRender();
        return;
    }
    if (vk == VK_END && searchFocused_) {
        searchCaretIndex_ = searchQueryWide_.size();
        RequestRender();
        return;
    }

    if (!displayedItems_.empty() &&
        (vk == VK_LEFT || vk == VK_RIGHT || vk == VK_UP || vk == VK_DOWN)) {
        const int total = static_cast<int>(displayedItems_.size());
        const int cols = std::max(1, layout_.gridColumns);
        int cur = (selectedTileIdx_ >= 0 && selectedTileIdx_ < total) ? selectedTileIdx_ : 0;

        if (vk == VK_LEFT) {
            cur = std::max(0, cur - 1);
        } else if (vk == VK_RIGHT) {
            cur = std::min(total - 1, cur + 1);
        } else if (vk == VK_UP) {
            if (cur - cols >= 0) {
                cur -= cols;
            }
        } else if (vk == VK_DOWN) {
            if (cur + cols < total) {
                cur += cols;
            }
        }
        selectedTileIdx_ = cur;
        EnsureTileVisible(static_cast<std::size_t>(cur));
        RequestRender();
    }
}

void MainWindow::OnChar(wchar_t ch) {
    if (ch < 0x20 || ch == 0x7F) {
        return;
    }
    if (!searchFocused_) {
        if (settings_.behavior.searchActivation != core::SearchActivationMode::TypeToSearch) {
            return;
        }
        searchFocused_ = true;
        searchCaretIndex_ = searchQueryWide_.size();
        caretVisible_ = true;
        SetTimer(hwnd_, kTimerCaret, 530, nullptr);
    }

    const std::size_t pos = std::min(searchCaretIndex_, searchQueryWide_.size());
    searchQueryWide_.insert(pos, 1, ch);
    searchCaretIndex_ = pos + 1;
    scrollOffsetDip_ = 0.0f;
    RebuildDisplayedItems();
    RequestRender();
}

void MainWindow::OnImeStartComposition() {
    if (!searchFocused_ &&
        settings_.behavior.searchActivation == core::SearchActivationMode::TypeToSearch) {
        searchFocused_ = true;
        searchCaretIndex_ = searchQueryWide_.size();
    }
    UpdateImeCandidateWindowPosition();
}

void MainWindow::OnImeComposition(LPARAM lParam) {
    if ((lParam & GCS_COMPSTR) != 0) {
        HIMC himc = ImmGetContext(hwnd_);
        if (himc != nullptr) {
            const LONG byteLen = ImmGetCompositionStringW(himc, GCS_COMPSTR, nullptr, 0);
            if (byteLen > 0) {
                std::wstring buf(static_cast<std::size_t>(byteLen) / sizeof(wchar_t), L'\0');
                ImmGetCompositionStringW(himc, GCS_COMPSTR, buf.data(), static_cast<DWORD>(byteLen));
                imeCompWide_ = std::move(buf);
            } else {
                imeCompWide_.clear();
            }
            ImmReleaseContext(hwnd_, himc);
            UpdateImeCandidateWindowPosition();
            RequestRender();
        }
    }
}

void MainWindow::OnHotKeyTriggered(const char* source) {
    if (!IsWindowVisible(hwnd_) && settings_.activation.ignoreWhenFullScreen) {
        std::string reason;
        if (platform::IsForegroundFullScreen(hwnd_, &reason)) {
            static std::uint64_t sLastSuppressedLogMs = 0;
            const std::uint64_t now = GetTickCount64();
            if (logger_ != nullptr && now - sLastSuppressedLogMs >= 5000) {
                sLastSuppressedLogMs = now;
                logger_->Info(std::string("Activation suppressed by fullscreen guard (source=") +
                              source + ", reason=" + reason + ")");
            }
            return;
        }
    }
    ToggleWindow();
}

void MainWindow::OnTrayIconEvent(LPARAM lParam) {
    const UINT mouseMsg = static_cast<UINT>(lParam);
    if (mouseMsg == WM_LBUTTONUP || mouseMsg == WM_LBUTTONDBLCLK) {
        ToggleWindow();
    } else if (mouseMsg == WM_RBUTTONUP || mouseMsg == WM_CONTEXTMENU) {
        inTrayMenu_ = true;
        const bool en = core::IsEnglishUi(settings_.appearance.language);
        const bool autoStart = platform::IsAutoStartEnabled();
        POINT cursor{};
        GetCursorPos(&cursor);
        const std::vector<PopupMenuItem> trayItems = {
            {static_cast<UINT>(platform::TrayCommand::ToggleWindow),
             en ? L"Show / Hide Launcher" : L"\u663E\u793A / \u9690\u85CF\u4E3B\u9762\u677F"},
            {static_cast<UINT>(platform::TrayCommand::OpenSettings),
             en ? L"Settings & Backup..." : L"\u8BBE\u7F6E\u4E0E\u5907\u4EFD\u6062\u590D..."},
            {static_cast<UINT>(platform::TrayCommand::SyncCatalog),
             en ? L"Sync Linked Folders" : L"\u5237\u65B0\u5E76\u540C\u6B65\u5173\u8054\u6587\u4EF6\u5939"},
            {static_cast<UINT>(platform::TrayCommand::OpenDataDir),
             en ? L"Open Data Folder" : L"\u6253\u5F00\u6570\u636E\u76EE\u5F55"},
            {0, L"", true, false, false},
            {static_cast<UINT>(platform::TrayCommand::ToggleAutoStart),
             en ? L"Run at Startup" : L"\u5F00\u673A\u81EA\u52A8\u542F\u52A8", false, true,
             autoStart},
            {0, L"", true, false, false},
            {static_cast<UINT>(platform::TrayCommand::Exit),
             en ? L"Exit GeekDeskCpp" : L"\u9000\u51FA GeekDeskCpp"},
        };
        const auto picked = ShowThemedPopupMenu(hwnd_, cursor, palette_.isDark, trayItems);
        const std::optional<platform::TrayCommand> cmd =
            picked.has_value() ? std::optional<platform::TrayCommand>(
                                     static_cast<platform::TrayCommand>(*picked))
                               : std::nullopt;
        inTrayMenu_ = false;
        if (!cmd.has_value()) {
            return;
        }
        switch (*cmd) {
        case platform::TrayCommand::ToggleWindow:
            ToggleWindow();
            break;
        case platform::TrayCommand::OpenSettings:
            OpenSettingsWindow();
            break;
        case platform::TrayCommand::SyncCatalog:
            SyncAllLinkedFolders(true);
            break;
        case platform::TrayCommand::OpenDataDir:
            (void)platform::OpenDirectoryInExplorer(dataRoot_);
            break;
        case platform::TrayCommand::ToggleAutoStart: {
            const bool next = !platform::IsAutoStartEnabled();
            if (platform::SetAutoStartEnabled(next, settings_.behavior.autoStartSilent)) {
                settings_.behavior.autoStart = next;
                ScheduleSaveSettings();
            }
            break;
        }
        case platform::TrayCommand::Exit:
            if (hwnd_ != nullptr) {
                DestroyWindow(hwnd_);
            }
            break;
        }
    }
}

void MainWindow::ApplyBackdropAndPalette() {
    const bool isDark = platform::ResolveIsDark(settings_.appearance.theme);
    nativeBackdropActive_ = platform::ApplyWindowBackdrop(
        hwnd_, settings_.appearance.backdrop, isDark, settings_.appearance.cornerRadius);
    palette_ = BuildThemePalette(settings_.appearance, isDark, nativeBackdropActive_);
    if (headerTooltip_ != nullptr) {
        SetWindowTheme(headerTooltip_, isDark ? L"DarkMode_Explorer" : L"Explorer", nullptr);
    }
}

void MainWindow::UpdateHeaderTooltip(HeaderButton btn, SidebarButton sbtn) {
    if (headerTooltip_ == nullptr || hwnd_ == nullptr) {
        return;
    }
    const bool en = core::IsEnglishUi(settings_.appearance.language);
    const wchar_t* text = L"";
    if (btn != HeaderButton::None) {
        switch (btn) {
        case HeaderButton::Pin:
            if (settings_.window.alwaysTopmost) {
                text = en ? L"Unpin window (pinned on top, focus-lost auto-hide paused)"
                          : L"\u53D6\u6D88\u7F6E\u9876\uFF08\u5DF2\u56FA\u5B9A\u5728\u6700\u524D\u4E14\u5931\u7126\u4E0D\u9690\u85CF\uFF09";
            } else {
                text = en ? L"Pin window on top (keep visible on focus lost)"
                          : L"\u7F6E\u9876\u5E76\u9501\u5B9A\u9762\u677F\uFF08\u5931\u7126\u4E0D\u81EA\u52A8\u9690\u85CF\uFF09";
            }
            break;
        case HeaderButton::Refresh:
            text = en ? L"Refresh & sync linked folders"
                      : L"\u5237\u65B0\u5E76\u540C\u6B65\u5173\u8054\u6587\u4EF6\u5939";
            break;
        case HeaderButton::Settings:
            text = en ? L"Open Settings & Backup"
                      : L"\u6253\u5F00\u8BBE\u7F6E\u4E0E\u5907\u4EFD\u4E2D\u5FC3";
            break;
        case HeaderButton::Hide:
            text = en ? L"Hide to tray (Esc)"
                      : L"\u9690\u85CF\u5230\u7CFB\u7EDF\u6258\u76D8 (Esc)";
            break;
        case HeaderButton::None:
            text = L"";
            break;
        }
    } else if (sbtn == SidebarButton::NewGroup) {
        text = en ? L"Create a new custom group" : L"\u65B0\u5EFA\u666E\u901A\u5206\u7EC4";
    } else if (sbtn == SidebarButton::LinkFolder) {
        text = en ? L"Link a local folder as a dynamic group"
                  : L"\u65B0\u5EFA\u5173\u8054\u6587\u4EF6\u5939\u5206\u7EC4";
    }

    SendMessageW(headerTooltip_, TTM_POP, 0, 0);
    TOOLINFOW ti{};
    ti.cbSize = sizeof(ti);
    ti.hwnd = hwnd_;
    ti.uId = reinterpret_cast<UINT_PTR>(hwnd_);
    ti.lpszText = const_cast<wchar_t*>(text);
    SendMessageW(headerTooltip_, TTM_UPDATETIPTEXTW, 0, reinterpret_cast<LPARAM>(&ti));
}

void MainWindow::RebuildDisplayedItems(bool resetStatus) {
    displayedItems_.clear();
    if (!searchQueryWide_.empty()) {
        const std::string queryUtf8 = core::utf8::WideToUtf8(searchQueryWide_);
        const auto matches = searchEngine_.Search(queryUtf8, 256);
        for (const auto& match : matches) {
            for (const auto& grp : catalog_.groups) {
                if (grp.id != match.groupId) {
                    continue;
                }
                for (const auto& item : grp.items) {
                    if (item.id == match.itemId) {
                        displayedItems_.push_back(DisplayedItemView{&item, grp.name});
                        break;
                    }
                }
                break;
            }
        }
    } else if (activeGroupIndex_ < catalog_.groups.size()) {
        const auto& grp = catalog_.groups[activeGroupIndex_];
        displayedItems_.reserve(grp.items.size());
        for (const auto& item : grp.items) {
            displayedItems_.push_back(DisplayedItemView{&item, grp.name});
        }
    }

    if (displayedItems_.empty()) {
        selectedTileIdx_ = -1;
    } else if (!searchQueryWide_.empty()) {
        selectedTileIdx_ = 0;
    } else if (selectedTileIdx_ >= static_cast<int>(displayedItems_.size())) {
        selectedTileIdx_ = 0;
    }

    if (resetStatus) {
        ResetDefaultStatus();
    }
}

void MainWindow::SelectGroup(std::size_t index, bool persistSelection) {
    if (index >= catalog_.groups.size()) {
        return;
    }
    const bool clearedSearch = !searchQueryWide_.empty();
    activeGroupIndex_ = index;
    searchQueryWide_.clear();
    searchCaretIndex_ = 0;
    scrollOffsetDip_ = 0.0f;
    selectedTileIdx_ = -1;
    hoveredTileIdx_ = -1;

    if (persistSelection) {
        settings_.state.lastSelectedGroupId = catalog_.groups[index].id;
        ScheduleSaveSettings();
    }
    if (clearedSearch) {
        imeCompWide_.clear();
    }
    RebuildDisplayedItems();
    RequestRender();
}

void MainWindow::SwitchGroupByDelta(int delta) {
    if (catalog_.groups.size() <= 1 || delta == 0) {
        return;
    }
    const int count = static_cast<int>(catalog_.groups.size());
    const int cur = static_cast<int>(activeGroupIndex_);
    const int next = ((cur + delta) % count + count) % count;
    SelectGroup(static_cast<std::size_t>(next), true);
}

bool MainWindow::EnsureLaunchTargetReady(std::size_t groupIdx,
                                         std::size_t itemIdx,
                                         bool& outAutoRecovered) {
    outAutoRecovered = false;
    if (groupIdx >= catalog_.groups.size() || itemIdx >= catalog_.groups[groupIdx].items.size()) {
        return false;
    }

    auto& grp = catalog_.groups[groupIdx];
    auto& item = grp.items[itemIdx];
    if (item.kind != core::ItemKind::File && item.kind != core::ItemKind::Folder) {
        return true;
    }

    const std::filesystem::path normTarget =
        core::utf8::NormalizeWindowsPathInput(core::utf8::Utf8ToWide(item.targetPath));
    std::error_code ec;
    if (normTarget.empty() || !normTarget.has_parent_path() ||
        std::filesystem::exists(normTarget, ec)) {
        return true;
    }

    const bool en = core::IsEnglishUi(settings_.appearance.language);
    bool inRecycleBin = false;
    if (item.fileId.has_value() && !item.fileId->empty()) {
        const core::FileIdRecoveryResult rec =
            core::TryRecoverPathByFileId(*item.fileId, normTarget);
        if (rec.status == core::FileIdRecoveryStatus::Recovered) {
            const std::string oldName = item.name;
            item.targetPath = core::utf8::PathToUtf8(rec.recoveredPath);
            if (core::ShouldAutoUpdateDisplayName(item.name, normTarget)) {
                item.name = core::DeriveDisplayNameFromPath(rec.recoveredPath, item.kind);
            }
            if (item.lnkPath.has_value() && !item.lnkPath->empty()) {
                const std::filesystem::path lnkFs =
                    core::utf8::NormalizeWindowsPathInput(core::utf8::Utf8ToWide(*item.lnkPath));
                if (lnkFs.empty() || !std::filesystem::exists(lnkFs, ec)) {
                    item.lnkPath = std::nullopt;
                }
            }
            item.fileId = core::CaptureFileIdentity(rec.recoveredPath);
            if (logger_ != nullptr) {
                logger_->Info("AutoRecovered moved/renamed target: '" + oldName + "' -> '" +
                              item.targetPath + "'");
            }
            searchEngine_.Rebuild(catalog_);
            iconCache_.ClearMemoryCache();
            RebuildDisplayedItems();
            ScheduleSaveCatalog();
            outAutoRecovered = true;
            return true;
        }
        if (rec.status == core::FileIdRecoveryStatus::InRecycleBin) {
            inRecycleBin = true;
        }
    }

    const bool isManual = (grp.kind == core::GroupKind::Manual);
    ModalGuard guard(modalDepth_);
    const MissingFileAction action = ShowMissingFileDialog(
        hwnd_, palette_.isDark, core::utf8::Utf8ToWide(item.name), normTarget.wstring(), isManual,
        inRecycleBin, en);

    if (action == MissingFileAction::Relocate) {
        std::optional<std::filesystem::path> chosen;
        if (item.kind == core::ItemKind::Folder) {
            chosen = platform::PickFolderDialog(
                hwnd_, en ? L"Relocate Folder" : L"\u91CD\u65B0\u5B9A\u4F4D\u6587\u4EF6\u5939");
        } else {
            chosen = platform::PickFileDialog(
                hwnd_, en ? L"Relocate Target File" : L"\u91CD\u65B0\u5B9A\u4F4D\u76EE\u6807\u6587\u4EF6");
        }
        if (!chosen.has_value()) {
            statusText_ = en ? "Relocate canceled" : "\u5DF2\u53D6\u6D88\u91CD\u65B0\u5B9A\u4F4D";
            RequestRender();
            return false;
        }

        const std::string chosenUtf8 = core::utf8::PathToUtf8(*chosen);
        const std::string extLower =
            core::utf8::ToLowerAscii(core::utf8::PathToUtf8(chosen->extension()));
        std::filesystem::path finalTarget = *chosen;
        if (item.kind == core::ItemKind::File && (extLower == ".lnk" || extLower == ".url")) {
            const auto resolved = platform::ResolveShortcutFile(*chosen);
            if (resolved.ok) {
                item.targetPath = resolved.targetPath;
                item.lnkPath = chosenUtf8;
                item.kind = resolved.isUrl ? core::ItemKind::Url : core::ItemKind::File;
                finalTarget = core::utf8::PathFromUtf8(item.targetPath);
            } else {
                item.targetPath = chosenUtf8;
                item.lnkPath = std::nullopt;
            }
        } else {
            item.targetPath = chosenUtf8;
            item.lnkPath = std::nullopt;
        }

        if (core::ShouldAutoUpdateDisplayName(item.name, normTarget)) {
            item.name = core::DeriveDisplayNameFromPath(finalTarget, item.kind);
        }
        item.fileId = (item.kind == core::ItemKind::File || item.kind == core::ItemKind::Folder)
                          ? core::CaptureFileIdentity(finalTarget)
                          : std::nullopt;
        searchEngine_.Rebuild(catalog_);
        iconCache_.ClearMemoryCache();
        RebuildDisplayedItems();
        ScheduleSaveCatalog();
        outAutoRecovered = true;
        return true;
    }

    if (action == MissingFileAction::Remove && isManual) {
        const std::string removedName = item.name;
        if (core::RemoveItemFromManualGroup(grp, itemIdx)) {
            searchEngine_.Rebuild(catalog_);
            RebuildDisplayedItems();
            ScheduleSaveCatalog();
            statusText_ = en ? ("Removed missing item: " + removedName)
                             : ("\u5DF2\u79FB\u9664\u5931\u6548\u6761\u76EE: " + removedName);
            RequestRender();
        }
        return false;
    }

    statusText_ =
        en ? (inRecycleBin ? "Source file was deleted to Recycle Bin"
                           : "Target file not found")
           : (inRecycleBin ? "\u6E90\u6587\u4EF6\u5DF2\u88AB\u5220\u9664\u81F3\u56DE\u6536\u7AD9"
                           : "\u627E\u4E0D\u5230\u76EE\u6807\u6587\u4EF6\uFF0C\u8BF7\u68C0\u67E5\u662F\u5426\u5DF2\u5220\u9664\u6216\u6539\u540D");
    RequestRender();
    return false;
}

void MainWindow::LaunchDisplayedIndex(std::size_t index) {
    if (index >= displayedItems_.size() || displayedItems_[index].item == nullptr) {
        return;
    }
    std::size_t targetGroupIdx = 0;
    std::size_t targetItemIdx = 0;
    if (!FindCatalogIndices(displayedItems_[index].item, targetGroupIdx, targetItemIdx)) {
        return;
    }

    bool autoRecovered = false;
    if (!EnsureLaunchTargetReady(targetGroupIdx, targetItemIdx, autoRecovered)) {
        return;
    }

    core::LaunchItem* mutableItem = &catalog_.groups[targetGroupIdx].items[targetItemIdx];
    const platform::LaunchResult lr = platform::LaunchCatalogItem(*mutableItem);
    if (!lr.ok) {
        statusText_ = "\u542F\u52A8\u5931\u8D25: " + lr.error;
        if (logger_ != nullptr) {
            logger_->Warn("Launch failed for '" + mutableItem->name + "': " + lr.error);
        }
        RequestRender();
        return;
    }

    if ((mutableItem->kind == core::ItemKind::File ||
         mutableItem->kind == core::ItemKind::Folder) &&
        (!mutableItem->fileId.has_value() || mutableItem->fileId->empty())) {
        mutableItem->fileId =
            core::CaptureFileIdentity(core::utf8::PathFromUtf8(mutableItem->targetPath));
    }

    mutableItem->launchCount += 1;
    mutableItem->lastLaunchedAt = CurrentUtcIsoTimestamp();
    const std::string launchedName = mutableItem->name;
    if (settings_.behavior.itemSort == core::SortOrder::LaunchCountAsc ||
        settings_.behavior.itemSort == core::SortOrder::LaunchCountDesc) {
        for (auto& grp : catalog_.groups) {
            core::SortItems(grp.items, settings_.behavior.itemSort);
        }
    }
    searchEngine_.Rebuild(catalog_);
    RebuildDisplayedItems();
    ScheduleSaveCatalog();

    const bool en = core::IsEnglishUi(settings_.appearance.language);
    if (autoRecovered) {
        statusText_ = en ? ("Auto-updated & launched: " + launchedName)
                         : ("\u5DF2\u81EA\u52A8\u540C\u6B65\u65B0\u540D\u79F0\u5E76\u542F\u52A8: " +
                            launchedName);
    } else {
        statusText_ = "\u5DF2\u542F\u52A8: " + launchedName;
    }
    if (core::ShouldHideAfterLaunch(settings_.window.hidePolicy)) {
        HideWindow();
    } else {
        RequestRender();
    }
}

void MainWindow::SyncAllLinkedFolders(bool showFeedback) {
    std::size_t totalAdded = 0;
    std::size_t totalRemoved = 0;
    for (auto& grp : catalog_.groups) {
        if (grp.kind == core::GroupKind::LinkedFolder) {
            const auto res = core::SyncLinkedFolderGroup(grp);
            totalAdded += res.added;
            totalRemoved += res.removed;
        }
        core::SortItems(grp.items, settings_.behavior.itemSort);
    }
    core::SortGroups(catalog_.groups, settings_.behavior.groupSort);
    searchEngine_.Rebuild(catalog_);
    iconCache_.ClearMemoryCache();
    RebuildDisplayedItems();

    if (totalAdded > 0 || totalRemoved > 0) {
        ScheduleSaveCatalog();
    }
    if (showFeedback) {
        statusText_ = "\u5DF2\u540C\u6B65\u5173\u8054\u76EE\u5F55 (+" + std::to_string(totalAdded) +
                      " / -" + std::to_string(totalRemoved) + ")";
    }
    if (hwnd_ != nullptr && IsWindowVisible(hwnd_)) {
        RequestRender();
    }
}

void MainWindow::UpdateImeCandidateWindowPosition() {
    if (hwnd_ == nullptr) {
        return;
    }
    HIMC himc = ImmGetContext(hwnd_);
    if (himc == nullptr) {
        return;
    }
    COMPOSITIONFORM cf{};
    cf.dwStyle = CFS_POINT;
    cf.ptCurrentPos.x = core::DipToPhysicalPx(layout_.searchCaretX, dpi_);
    cf.ptCurrentPos.y =
        core::DipToPhysicalPx(layout_.searchCaretY + layout_.searchCaretHeight + 4.0f, dpi_);
    ImmSetCompositionWindow(himc, &cf);
    ImmReleaseContext(hwnd_, himc);
}

void MainWindow::EnsureTileVisible(std::size_t tileIndex) {
    if (tileIndex >= layout_.tileRects.size()) {
        return;
    }
    const RectDip& tile = layout_.tileRects[tileIndex];
    if (tile.top < layout_.gridViewportRect.top) {
        scrollOffsetDip_ = std::max(
            0.0f, scrollOffsetDip_ - (layout_.gridViewportRect.top - tile.top));
    } else if (tile.bottom > layout_.gridViewportRect.bottom) {
        scrollOffsetDip_ = std::min(
            layout_.maxScrollDip,
            scrollOffsetDip_ + (tile.bottom - layout_.gridViewportRect.bottom));
    }
}

void MainWindow::ScheduleSaveSettings() {
    if (suppressDiskPersist_) {
        return;
    }
    debouncedWriter_.Schedule(dataRoot_ / L"settings.json", storage::SerializeSettings(settings_),
                              std::chrono::milliseconds(300));
}

void MainWindow::ScheduleSaveCatalog() {
    if (suppressDiskPersist_) {
        return;
    }
    debouncedWriter_.Schedule(dataRoot_ / L"catalog.json", storage::SerializeCatalog(catalog_),
                              std::chrono::milliseconds(300));
}

void MainWindow::ResetDefaultStatus() {
    const bool en = core::IsEnglishUi(settings_.appearance.language);
    const std::string hkBadge =
        !hotKeyError_.empty()
            ? std::string(core::TrU8(en, "\u70ED\u952E\u51B2\u7A81: ", "Hotkey conflict: ")) +
                  settings_.activation.hotKey
            : (settings_.activation.enableHotKey
                   ? (std::string(core::TrU8(en, "\u70ED\u952E: ", "Hotkey: ")) +
                      settings_.activation.hotKey)
                   : std::string(core::TrU8(en, "\u70ED\u952E\u5DF2\u5173\u95ED", "Hotkey off")));

    if (!searchQueryWide_.empty()) {
        statusText_ = std::string(core::TrU8(en, "\u672C\u5730\u641C\u7D22\u547D\u4E2D: ", "Search hits: ")) +
                      std::to_string(displayedItems_.size()) +
                      std::string(core::TrU8(en, " \u9879  |  ", " items  |  ")) + hkBadge +
                      std::string(core::TrU8(en, "  |  Esc \u6E05\u7A7A", "  |  Esc to clear"));
    } else if (activeGroupIndex_ < catalog_.groups.size()) {
        statusText_ = catalog_.groups[activeGroupIndex_].name + " (" +
                      std::to_string(displayedItems_.size()) +
                      std::string(core::TrU8(en, " \u9879)  |  ", " items)  |  ")) + hkBadge;
    } else {
        statusText_ = hkBadge;
    }
}

void MainWindow::RefreshHooksAndTray() {
    if (!hooksRegistered_ || hwnd_ == nullptr) {
        return;
    }
    bool hookOk = true;
    if (settings_.activation.enableMiddleMouse) {
        hookOk = mouseHook_.Restart();
        if (!hookOk && logger_ != nullptr) {
            logger_->Warn("Middle-mouse WH_MOUSE_LL restart failed (Win32 error " +
                          std::to_string(GetLastError()) + ")");
        }
    }
    if (settings_.activation.enableHotKey) {
        std::string err;
        if (hotKeyManager_.Register(hwnd_, settings_.activation.hotKey, err)) {
            hotKeyError_.clear();
        } else {
            hotKeyError_ = err;
            if (logger_ != nullptr) {
                logger_->Warn("Hotkey re-register failed on resume/unlock: " + err);
            }
        }
    }
    if (settings_.state.showTrayIcon) {
        trayIcon_.Show(hwnd_, kMsgTrayIcon, L"GeekDeskCpp v" GEEKDESK_VERSION_WSTR);
    }
    if (logger_ != nullptr) {
        logger_->Info(std::string("System resume/unlock hook & tray refresh completed (mouseHook=") +
                      (hookOk ? "ok" : "failed") + ", hotkey=" +
                      (hotKeyManager_.IsRegistered() ? "ok" : "inactive") + ")");
    }
}

std::string MainWindow::BuildDiagnosticsReport() const {
    HANDLE self = GetCurrentProcess();
    const std::uint32_t gdi = GetGuiResources(self, GR_GDIOBJECTS);
    const std::uint32_t user = GetGuiResources(self, GR_USEROBJECTS);
    DWORD handles = 0;
    GetProcessHandleCount(self, &handles);
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    GetProcessMemoryInfo(self, reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc));

    std::string fsReason;
    const bool fsBlocked = platform::IsForegroundFullScreen(hwnd_, &fsReason);

    std::size_t totalItems = 0;
    for (const auto& grp : catalog_.groups) {
        totalItems += grp.items.size();
    }

    std::string out;
    out += "GeekDeskCpp Diagnostics\n";
    out += "=======================\n";
    out += std::string("Version        : ") + GEEKDESK_DISPLAY_VERSION + " (built " + __DATE__ +
           " " + __TIME__ + ")\n";
    out += "Data Dir       : " + core::utf8::PathToUtf8(dataRoot_) + "\n";
    out += "Groups / Items : " + std::to_string(catalog_.groups.size()) + " / " +
           std::to_string(totalItems) + "\n";
    out += "HotKey         : " + settings_.activation.hotKey + " (" +
           std::string(settings_.activation.enableHotKey ? "enabled" : "disabled") + ", " +
           std::string(hotKeyManager_.IsRegistered() ? "registered" : "not registered") + ")\n";
    if (!hotKeyError_.empty()) {
        out += "HotKey Error   : " + hotKeyError_ + "\n";
    }
    out += "Middle Mouse   : " +
           std::string(settings_.activation.enableMiddleMouse ? "enabled" : "disabled") + ", " +
           std::string(mouseHook_.IsRunning() ? "hook active" : "hook inactive") + "\n";
    out += "FullscreenGuard: " +
           std::string(settings_.activation.ignoreWhenFullScreen ? "enabled" : "disabled") +
           " (now=" + std::string(fsBlocked ? ("blocked: " + fsReason) : "clear") + ")\n";
    auto fmtMb = [](SIZE_T bytes) {
        char buf[32]{};
        std::snprintf(buf, sizeof(buf), "%.2f MB", static_cast<double>(bytes) / (1024.0 * 1024.0));
        return std::string(buf);
    };
    out += "Working Set    : " + fmtMb(pmc.WorkingSetSize) + "\n";
    out += "Private Bytes  : " + fmtMb(pmc.PrivateUsage) + "\n";
    out += "GDI/USER/Hnd   : " + std::to_string(gdi) + " / " + std::to_string(user) + " / " +
           std::to_string(handles) + "\n";
    return out;
}

float MainWindow::PxToDip(int px) const noexcept {
    const float safeDpi = static_cast<float>(dpi_ > 0 ? dpi_ : 96u);
    return static_cast<float>(px) * (96.0f / safeDpi);
}

int MainWindow::HitTestGroup(float xDip, float yDip) const noexcept {
    for (std::size_t i = 0; i < layout_.groupRects.size(); ++i) {
        if (layout_.groupRects[i].Contains(xDip, yDip)) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

int MainWindow::HitTestTile(float xDip, float yDip) const noexcept {
    if (!layout_.gridViewportRect.Contains(xDip, yDip)) {
        return -1;
    }
    for (std::size_t i = 0; i < layout_.tileRects.size(); ++i) {
        if (layout_.tileRects[i].Contains(xDip, yDip)) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

HeaderButton MainWindow::HitTestHeaderButton(float xDip, float yDip) const noexcept {
    for (int i = 0; i < 4; ++i) {
        if (layout_.headerButtonRects[static_cast<std::size_t>(i)].Contains(xDip, yDip)) {
            return static_cast<HeaderButton>(i);
        }
    }
    return HeaderButton::None;
}

SidebarButton MainWindow::HitTestSidebarButton(float xDip, float yDip) const noexcept {
    for (int i = 0; i < 2; ++i) {
        if (layout_.sidebarButtonRects[static_cast<std::size_t>(i)].Contains(xDip, yDip)) {
            return static_cast<SidebarButton>(i);
        }
    }
    return SidebarButton::None;
}

void MainWindow::CreateManualGroupInteractive() {
    const bool en = core::IsEnglishUi(settings_.appearance.language);
    if (auto name = ShowTextInputDialog(
            hwnd_, palette_.isDark, en ? L"New Group" : L"\u65B0\u5EFA\u666E\u901A\u5206\u7EC4",
            en ? L"Group name:" : L"\u8BF7\u8F93\u5165\u5206\u7EC4\u540D\u79F0:", "", en);
        name.has_value()) {
        const std::size_t idx = core::AddManualGroup(catalog_, *name);
        if (settings_.behavior.groupSort != core::SortOrder::Custom) {
            const std::string newId = catalog_.groups[idx].id;
            core::SortGroups(catalog_.groups, settings_.behavior.groupSort);
            for (std::size_t i = 0; i < catalog_.groups.size(); ++i) {
                if (catalog_.groups[i].id == newId) {
                    activeGroupIndex_ = i;
                    break;
                }
            }
        } else {
            activeGroupIndex_ = idx;
        }
        settings_.state.lastSelectedGroupId = catalog_.groups[activeGroupIndex_].id;
        searchEngine_.Rebuild(catalog_);
        RebuildDisplayedItems();
        ScheduleSaveSettings();
        ScheduleSaveCatalog();
        RequestRender();
    }
}

void MainWindow::CreateLinkedFolderGroupInteractive() {
    const bool en = core::IsEnglishUi(settings_.appearance.language);
    if (auto folder = platform::PickFolderDialog(
            hwnd_, en ? L"Choose Folder to Link" : L"\u9009\u62E9\u8981\u5173\u8054\u7684\u6587\u4EF6\u5939");
        folder.has_value()) {
        const std::string defName = core::utf8::PathToUtf8(folder->filename());
        if (auto name = ShowTextInputDialog(
                hwnd_, palette_.isDark,
                en ? L"New Linked Folder Group" : L"\u65B0\u5EFA\u5173\u8054\u6587\u4EF6\u5939\u5206\u7EC4",
                en ? L"Group name:" : L"\u5206\u7EC4\u540D\u79F0:", defName, en);
            name.has_value()) {
            const std::size_t idx =
                core::AddLinkedFolderGroup(catalog_, *name, core::utf8::PathToUtf8(*folder));
            const std::string newId = catalog_.groups[idx].id;
            core::SortItems(catalog_.groups[idx].items, settings_.behavior.itemSort);
            core::SortGroups(catalog_.groups, settings_.behavior.groupSort);
            for (std::size_t i = 0; i < catalog_.groups.size(); ++i) {
                if (catalog_.groups[i].id == newId) {
                    activeGroupIndex_ = i;
                    break;
                }
            }
            RestartFolderWatchers();
            settings_.state.lastSelectedGroupId = catalog_.groups[activeGroupIndex_].id;
            searchEngine_.Rebuild(catalog_);
            RebuildDisplayedItems();
            ScheduleSaveSettings();
            ScheduleSaveCatalog();
            RequestRender();
        }
    }
}

void MainWindow::OnFolderChangedNotifications() {
    std::vector<std::string> groupIds;
    {
        std::lock_guard<std::mutex> lock(folderQueueMutex_);
        groupIds.swap(pendingChangedGroups_);
    }
    if (groupIds.empty()) {
        return;
    }

    bool syncedAny = false;
    std::size_t addedTotal = 0;
    std::size_t removedTotal = 0;
    for (const auto& gid : groupIds) {
        for (auto& grp : catalog_.groups) {
            if (grp.id == gid && grp.kind == core::GroupKind::LinkedFolder) {
                const auto res = core::SyncLinkedFolderGroup(grp);
                addedTotal += res.added;
                removedTotal += res.removed;
                core::SortItems(grp.items, settings_.behavior.itemSort);
                syncedAny = true;
                break;
            }
        }
    }

    if (addedTotal > 0 || removedTotal > 0) {
        searchEngine_.Rebuild(catalog_);
        RebuildDisplayedItems(false);
        ScheduleSaveCatalog();
        statusText_ = "\u76EE\u5F55\u5DF2\u81EA\u52A8\u540C\u6B65 (+" + std::to_string(addedTotal) +
                      " / -" + std::to_string(removedTotal) + ")";
        if (hwnd_ != nullptr && IsWindowVisible(hwnd_)) {
            RequestRender();
        }
    } else if (syncedAny) {
        RebuildDisplayedItems(false);
        if (hwnd_ != nullptr && IsWindowVisible(hwnd_)) {
            RequestRender();
        }
    }
}

void MainWindow::RestartFolderWatchers() {
    std::vector<platform::WatchedFolderSpec> specs;
    for (const auto& grp : catalog_.groups) {
        if (grp.kind == core::GroupKind::LinkedFolder && grp.linkedFolderPath.has_value() &&
            !grp.linkedFolderPath->empty()) {
            specs.push_back(platform::WatchedFolderSpec{
                grp.id, core::utf8::PathFromUtf8(*grp.linkedFolderPath)});
        }
    }
    folderWatcher_.Start(
        std::move(specs),
        [this](const std::string& groupId) {
            {
                std::lock_guard<std::mutex> lock(folderQueueMutex_);
                if (std::find(pendingChangedGroups_.begin(), pendingChangedGroups_.end(),
                              groupId) == pendingChangedGroups_.end()) {
                    pendingChangedGroups_.push_back(groupId);
                }
            }
            if (hwnd_ != nullptr) {
                PostMessageW(hwnd_, kMsgFolderChanged, 0, 0);
            }
        },
        std::chrono::milliseconds(400));
}

void MainWindow::OpenSettingsWindow() {
    debouncedWriter_.Flush();

    SettingsCallbacks cb;
    cb.onSettingsChanged = [this](const core::AppSettings& next) { ApplySettingsLive(next); };
    cb.onBackupRestored = [this](const core::AppSettings& nextSettings,
                                 const core::CatalogDocument& nextCatalog,
                                 const std::filesystem::path& rollbackPath) {
        ApplyBackupRestored(nextSettings, nextCatalog, rollbackPath);
    };
    cb.onQueryStats = [this]() -> std::pair<std::size_t, std::size_t> {
        std::size_t totalItems = 0;
        for (const auto& grp : catalog_.groups) {
            totalItems += grp.items.size();
        }
        return {catalog_.groups.size(), totalItems};
    };
    cb.onQueryDiagnostics = [this]() { return BuildDiagnosticsReport(); };
    cb.onClosed = [this]() {
        if (hwnd_ != nullptr && IsWindowVisible(hwnd_)) {
            SetForegroundWindow(hwnd_);
        }
    };

    settingsWindow_.OpenOrActivate(GetModuleHandleW(nullptr), hwnd_, dataRoot_, settings_,
                                   std::move(cb));
}

void MainWindow::ApplySettingsLive(const core::AppSettings& next) {
    const core::AppSettings prev = settings_;
    settings_ = next;

    if (prev.appearance.wallpaperFileName != next.appearance.wallpaperFileName) {
        renderer_.InvalidateWallpaperCache();
    }
    if (prev.activation.enableHotKey != next.activation.enableHotKey ||
        prev.activation.hotKey != next.activation.hotKey) {
        hotKeyManager_.Unregister();
        hotKeyError_.clear();
        if (hooksRegistered_ && next.activation.enableHotKey) {
            std::string err;
            if (!hotKeyManager_.Register(hwnd_, next.activation.hotKey, err)) {
                hotKeyError_ = err;
            }
        }
    }
    if (hooksRegistered_ && prev.activation.enableMiddleMouse != next.activation.enableMiddleMouse) {
        if (next.activation.enableMiddleMouse) {
            (void)mouseHook_.Start(hwnd_, kMsgMiddleClick);
        } else {
            mouseHook_.Stop();
        }
    }
    if (prev.behavior.autoStart != next.behavior.autoStart ||
        prev.behavior.autoStartSilent != next.behavior.autoStartSilent) {
        (void)platform::SetAutoStartEnabled(next.behavior.autoStart,
                                            next.behavior.autoStartSilent);
    }
    if (hooksRegistered_ && prev.state.showTrayIcon != next.state.showTrayIcon) {
        if (next.state.showTrayIcon) {
            trayIcon_.Show(hwnd_, kMsgTrayIcon, L"GeekDeskCpp v" GEEKDESK_VERSION_WSTR);
        } else {
            trayIcon_.Hide();
        }
    }
    if (prev.behavior.groupSort != next.behavior.groupSort) {
        const std::string curId =
            (activeGroupIndex_ < catalog_.groups.size()) ? catalog_.groups[activeGroupIndex_].id
                                                         : std::string{};
        core::SortGroups(catalog_.groups, next.behavior.groupSort);
        if (!curId.empty()) {
            for (std::size_t i = 0; i < catalog_.groups.size(); ++i) {
                if (catalog_.groups[i].id == curId) {
                    activeGroupIndex_ = i;
                    break;
                }
            }
        }
    }
    if (prev.behavior.itemSort != next.behavior.itemSort) {
        for (auto& grp : catalog_.groups) {
            core::SortItems(grp.items, next.behavior.itemSort);
        }
        searchEngine_.Rebuild(catalog_);
    }

    ApplyBackdropAndPalette();
    RebuildDisplayedItems();
    ScheduleSaveSettings();
    if (hwnd_ != nullptr && IsWindowVisible(hwnd_)) {
        if (core::ShouldHideOnDeactivate(next.window.hidePolicy, next.window.alwaysTopmost)) {
            SetTimer(hwnd_, kTimerFocusWatch, 120, nullptr);
        } else {
            KillTimer(hwnd_, kTimerFocusWatch);
        }
        (void)PresentLayeredFrame();
    }
}

void MainWindow::ApplyBackupRestored(const core::AppSettings& nextSettings,
                                     const core::CatalogDocument& nextCatalog,
                                     const std::filesystem::path& rollbackPath) {
    catalog_ = nextCatalog;
    if (catalog_.groups.empty()) {
        catalog_ = core::CatalogDocument::CreateDefault();
    }
    activeGroupIndex_ = 0;
    if (nextSettings.state.lastSelectedGroupId.has_value()) {
        for (std::size_t i = 0; i < catalog_.groups.size(); ++i) {
            if (catalog_.groups[i].id == *nextSettings.state.lastSelectedGroupId) {
                activeGroupIndex_ = i;
                break;
            }
        }
    }

    searchQueryWide_.clear();
    searchCaretIndex_ = 0;
    scrollOffsetDip_ = 0.0f;
    iconCache_.ClearMemoryCache();
    renderer_.InvalidateWallpaperCache();
    searchEngine_.Rebuild(catalog_);
    RestartFolderWatchers();
    ApplySettingsLive(nextSettings);

    if (!rollbackPath.empty()) {
        statusText_ = "\u5DF2\u4ECE\u5907\u4EFD\u6062\u590D (\u5DF2\u521B\u5EFA pre-restore \u56DE\u6EDA\u5FEB\u7167)";
    } else {
        statusText_ = "\u5DF2\u4ECE\u5907\u4EFD\u6062\u590D\u914D\u7F6E";
    }
    if (logger_ != nullptr) {
        logger_->Info("Backup restored cleanly; groups=" + std::to_string(catalog_.groups.size()));
    }
    if (hwnd_ != nullptr && IsWindowVisible(hwnd_)) {
        (void)PresentLayeredFrame();
    }
}

void MainWindow::HandleExternalDropHover(POINT screenPt,
                                         DWORD,
                                         DWORD& outEffect,
                                         bool& outAccepted) {
    outAccepted = false;
    outEffect = DROPEFFECT_LINK;
    int nextDropGrp = -1;
    bool nextDropGrid = false;
    int nextDropTile = -1;

    POINT clientPt = screenPt;
    ScreenToClient(hwnd_, &clientPt);
    const float xDip = PxToDip(clientPt.x);
    const float yDip = PxToDip(clientPt.y);

    std::error_code ec;
    if (const int gIdx = HitTestGroup(xDip, yDip);
        gIdx >= 0 && static_cast<std::size_t>(gIdx) < catalog_.groups.size()) {
        const auto& grp = catalog_.groups[static_cast<std::size_t>(gIdx)];
        if (grp.kind == core::GroupKind::Manual) {
            nextDropGrp = gIdx;
            outAccepted = true;
            outEffect = DROPEFFECT_LINK;
        } else if (grp.kind == core::GroupKind::LinkedFolder && grp.linkedFolderPath.has_value() &&
                   !grp.linkedFolderPath->empty() &&
                   std::filesystem::is_directory(core::utf8::PathFromUtf8(*grp.linkedFolderPath),
                                                 ec)) {
            nextDropGrp = gIdx;
            outAccepted = true;
            outEffect = DROPEFFECT_MOVE;
        }
    } else if (layout_.contentCardRect.Contains(xDip, yDip) &&
               activeGroupIndex_ < catalog_.groups.size()) {
        const auto& grp = catalog_.groups[activeGroupIndex_];
        auto tryHitFolderTile = [&]() -> int {
            if (!searchQueryWide_.empty()) {
                return -1;
            }
            const int tIdx = HitTestTile(xDip, yDip);
            if (tIdx >= 0 && static_cast<std::size_t>(tIdx) < displayedItems_.size()) {
                const auto* tileItem = displayedItems_[static_cast<std::size_t>(tIdx)].item;
                if (tileItem != nullptr && tileItem->kind == core::ItemKind::Folder &&
                    std::filesystem::is_directory(core::utf8::PathFromUtf8(tileItem->targetPath),
                                                  ec)) {
                    return tIdx;
                }
            }
            return -1;
        };

        if (grp.kind == core::GroupKind::Manual) {
            nextDropTile = tryHitFolderTile();
            if (nextDropTile >= 0) {
                nextDropGrid = false;
                outEffect = DROPEFFECT_MOVE;
            } else {
                nextDropGrid = true;
                outEffect = DROPEFFECT_LINK;
            }
            outAccepted = true;
        } else if (grp.kind == core::GroupKind::LinkedFolder && grp.linkedFolderPath.has_value() &&
                   !grp.linkedFolderPath->empty() &&
                   std::filesystem::is_directory(core::utf8::PathFromUtf8(*grp.linkedFolderPath),
                                                 ec)) {
            nextDropTile = tryHitFolderTile();
            nextDropGrid = (nextDropTile < 0);
            outAccepted = true;
            outEffect = DROPEFFECT_MOVE;
        }
    }

    if (nextDropGrp != dropHighlightGroupIdx_ || nextDropGrid != dropHighlightGrid_ ||
        nextDropTile != dropHighlightTileIdx_) {
        dropHighlightGroupIdx_ = nextDropGrp;
        dropHighlightGrid_ = nextDropGrid;
        dropHighlightTileIdx_ = nextDropTile;
        RequestRender();
    }
}

void MainWindow::HandleExternalDropFiles(POINT screenPt,
                                         const std::vector<DroppedEntry>& entries) {
    POINT clientPt = screenPt;
    ScreenToClient(hwnd_, &clientPt);
    const float xDip = PxToDip(clientPt.x);
    const float yDip = PxToDip(clientPt.y);

    std::size_t targetGroupIdx = activeGroupIndex_;
    bool hitSidebar = false;
    if (const int gIdx = HitTestGroup(xDip, yDip);
        gIdx >= 0 && static_cast<std::size_t>(gIdx) < catalog_.groups.size()) {
        targetGroupIdx = static_cast<std::size_t>(gIdx);
        hitSidebar = true;
    } else if (!layout_.contentCardRect.Contains(xDip, yDip)) {
        return;
    }

    if (targetGroupIdx >= catalog_.groups.size() || entries.empty()) {
        return;
    }

    std::optional<std::filesystem::path> targetFolderPath;
    const auto& targetGrp = catalog_.groups[targetGroupIdx];
    std::error_code ec;
    if (!hitSidebar && searchQueryWide_.empty()) {
        if (const int tIdx = HitTestTile(xDip, yDip);
            tIdx >= 0 && static_cast<std::size_t>(tIdx) < displayedItems_.size()) {
            const auto* tileItem = displayedItems_[static_cast<std::size_t>(tIdx)].item;
            if (tileItem != nullptr && tileItem->kind == core::ItemKind::Folder) {
                const std::filesystem::path subDir = core::utf8::PathFromUtf8(tileItem->targetPath);
                if (std::filesystem::is_directory(subDir, ec)) {
                    targetFolderPath = subDir;
                }
            }
        }
    }
    if (!targetFolderPath.has_value() && targetGrp.kind == core::GroupKind::LinkedFolder &&
        targetGrp.linkedFolderPath.has_value() && !targetGrp.linkedFolderPath->empty()) {
        targetFolderPath = core::utf8::PathFromUtf8(*targetGrp.linkedFolderPath);
    }

    pendingExternalDrops_.push_back(
        PendingExternalDrop{screenPt, targetGroupIdx, entries, std::move(targetFolderPath)});
    PostMessageW(hwnd_, kMsgDeferredExternalDrop, 0, 0);
}

void MainWindow::ProcessDeferredExternalDrops() {
    while (!pendingExternalDrops_.empty()) {
        PendingExternalDrop drop = std::move(pendingExternalDrops_.front());
        pendingExternalDrops_.pop_front();

        if (drop.targetGroupIdx >= catalog_.groups.size()) {
            continue;
        }

        const bool en = core::IsEnglishUi(settings_.appearance.language);
        std::vector<std::filesystem::path> fsPaths;
        fsPaths.reserve(drop.entries.size());
        for (const auto& entry : drop.entries) {
            if (!entry.isVirtualShellItem && !entry.filePath.empty()) {
                fsPaths.push_back(entry.filePath);
            }
        }

        if (catalog_.groups[drop.targetGroupIdx].kind == core::GroupKind::LinkedFolder) {
            if (fsPaths.empty()) {
                statusText_ = en ? "System virtual items can only be added to manual groups"
                                 : "\u7CFB\u7EDF\u865A\u62DF\u9879\u53EA\u80FD\u6DFB\u52A0\u5230\u624B\u52A8\u5206\u7EC4";
                RequestRender();
                continue;
            }
            std::filesystem::path dstFolder;
            if (drop.targetFolderPath.has_value() && !drop.targetFolderPath->empty()) {
                dstFolder = *drop.targetFolderPath;
            } else if (catalog_.groups[drop.targetGroupIdx].linkedFolderPath.has_value()) {
                dstFolder = core::utf8::PathFromUtf8(
                    *catalog_.groups[drop.targetGroupIdx].linkedFolderPath);
            }

            std::error_code ec;
            if (dstFolder.empty() || !std::filesystem::is_directory(dstFolder, ec)) {
                statusText_ = en ? "Linked folder does not exist on disk"
                                 : "\u5173\u8054\u6587\u4EF6\u5939\u5728\u78C1\u76D8\u4E0A\u4E0D\u5B58\u5728";
                RequestRender();
                continue;
            }

            if (drop.targetGroupIdx != activeGroupIndex_) {
                activeGroupIndex_ = drop.targetGroupIdx;
                settings_.state.lastSelectedGroupId = catalog_.groups[drop.targetGroupIdx].id;
                ScheduleSaveSettings();
            }
            MoveLinkedEntriesIntoFolder(drop.targetGroupIdx, drop.targetGroupIdx, fsPaths,
                                        dstFolder, true);
            continue;
        }

        if (catalog_.groups[drop.targetGroupIdx].kind != core::GroupKind::Manual) {
            continue;
        }

        if (drop.targetFolderPath.has_value() && !drop.targetFolderPath->empty()) {
            if (fsPaths.empty()) {
                statusText_ = en ? "System virtual items can only be added to manual groups"
                                 : "\u7CFB\u7EDF\u865A\u62DF\u9879\u53EA\u80FD\u6DFB\u52A0\u5230\u624B\u52A8\u5206\u7EC4";
                RequestRender();
                continue;
            }
            MoveLinkedEntriesIntoFolder(drop.targetGroupIdx, drop.targetGroupIdx, fsPaths,
                                        *drop.targetFolderPath, true);
            continue;
        }

        const core::DesktopKnownFolders desktops = platform::GetSystemDesktopFolders();
        std::vector<std::size_t> desktopIndices;
        for (std::size_t i = 0; i < drop.entries.size(); ++i) {
            if (!drop.entries[i].isVirtualShellItem && !drop.entries[i].filePath.empty() &&
                core::IsDirectChildOfDesktop(drop.entries[i].filePath, desktops)) {
                desktopIndices.push_back(i);
            }
        }

        std::size_t movedCount = 0;
        std::size_t fallbackCount = 0;
        if (!desktopIndices.empty()) {
            ModalGuard guard(modalDepth_);
            const auto action = ShowDesktopDropActionMenu(hwnd_, drop.screenPt, palette_.isDark,
                                                          desktopIndices.size(), en);
            if (!action.has_value()) {
                continue;
            }

            if (*action == DesktopDropAction::ArchiveAndCleanDesktop) {
                std::filesystem::path archiveRoot;
                if (settings_.behavior.desktopArchiveDir.has_value() &&
                    !settings_.behavior.desktopArchiveDir->empty()) {
                    archiveRoot = core::utf8::NormalizeWindowsPathInput(
                        core::utf8::Utf8ToWide(*settings_.behavior.desktopArchiveDir));
                }

                if (core::ValidateArchiveDirectory(archiveRoot, desktops, dataRoot_) !=
                    core::ArchiveDirValidation::Ok) {
                    const auto picked =
                        platform::PickAndValidateDesktopArchiveDir(hwnd_, dataRoot_, en);
                    if (!picked.has_value()) {
                        statusText_ = en ? "Desktop archive canceled" : "\u5DF2\u53D6\u6D88\u684C\u9762\u6536\u7EB3";
                        RequestRender();
                        continue;
                    }
                    archiveRoot = *picked;
                    settings_.behavior.desktopArchiveDir = core::utf8::PathToUtf8(archiveRoot);
                    ScheduleSaveSettings();
                    if (settingsWindow_.IsOpen()) {
                        settingsWindow_.SyncFromExternalSettings(settings_);
                    }
                }

                const std::filesystem::path destDir =
                    archiveRoot /
                    core::SanitizeGroupFolderName(catalog_.groups[drop.targetGroupIdx].name);
                std::vector<std::filesystem::path> desktopSources;
                desktopSources.reserve(desktopIndices.size());
                for (const std::size_t idx : desktopIndices) {
                    desktopSources.push_back(drop.entries[idx].filePath);
                }

                const platform::ShellMoveBatchResult moveRes =
                    platform::MovePathsWithShellOperation(hwnd_, desktopSources, destDir);
                for (std::size_t k = 0; k < desktopIndices.size() && k < moveRes.finalPaths.size();
                     ++k) {
                    drop.entries[desktopIndices[k]].filePath = moveRes.finalPaths[k];
                }
                movedCount = moveRes.movedCount;
                fallbackCount = moveRes.fallbackCount;
                if (logger_ != nullptr) {
                    logger_->Info("DesktopDropArchive group='" +
                                  catalog_.groups[drop.targetGroupIdx].name + "' dest='" +
                                  core::utf8::PathToUtf8(destDir) + "' moved=" +
                                  std::to_string(movedCount) + " fallback=" +
                                  std::to_string(fallbackCount));
                }
            }
        }

        std::size_t added = 0;
        std::size_t refreshedExisting = 0;
        std::size_t skippedDuplicate = 0;
        core::CategoryGroup& targetGroup = catalog_.groups[drop.targetGroupIdx];
        for (const auto& entry : drop.entries) {
            core::LaunchItem item;
            if (entry.isVirtualShellItem) {
                item.id = core::utf8::GenerateUuidV4();
                item.kind = core::ItemKind::SystemItem;
                item.name = entry.displayName.empty() ? entry.parsingPath : entry.displayName;
                item.targetPath = entry.parsingPath;
            } else {
                item = BuildLaunchItemFromPath(entry.filePath);
            }
            const core::LaunchItem probe = item;
            if (core::AddItemToManualGroup(targetGroup, std::move(item), true)) {
                ++added;
            } else if (movedCount > 0 && probe.lnkPath.has_value() && !probe.lnkPath->empty()) {
                bool refreshed = false;
                for (auto& existing : targetGroup.items) {
                    if (core::AreLaunchItemsDuplicateTarget(existing, probe)) {
                        existing.lnkPath = probe.lnkPath;
                        ++refreshedExisting;
                        refreshed = true;
                        break;
                    }
                }
                if (!refreshed) {
                    ++skippedDuplicate;
                }
            } else {
                ++skippedDuplicate;
            }
        }

        if (added > 0 || refreshedExisting > 0) {
            core::SortItems(targetGroup.items, settings_.behavior.itemSort);
            if (drop.targetGroupIdx != activeGroupIndex_) {
                activeGroupIndex_ = drop.targetGroupIdx;
                settings_.state.lastSelectedGroupId = targetGroup.id;
                ScheduleSaveSettings();
            }
            searchEngine_.Rebuild(catalog_);
            RebuildDisplayedItems();
            ScheduleSaveCatalog();
        }

        if (movedCount > 0) {
            statusText_ = en ? ("Archived " + std::to_string(movedCount) + " desktop item(s)")
                             : ("\u5DF2\u6536\u7EB3 " + std::to_string(movedCount) + " \u9879\u5230\u5F52\u6863\u76EE\u5F55");
            if (fallbackCount > 0) {
                statusText_ += en ? (" (" + std::to_string(fallbackCount) + " kept on Desktop)")
                                  : ("\uFF08" + std::to_string(fallbackCount) + " \u9879\u4FDD\u7559\u5728\u684C\u9762\u4EC5\u5EFA\u5165\u53E3\uFF09");
            }
            if (skippedDuplicate > 0) {
                statusText_ += en ? (" (" + std::to_string(skippedDuplicate) + " duplicate(s) skipped)")
                                  : ("\uFF08\u8DF3\u8FC7 " + std::to_string(skippedDuplicate) + " \u4E2A\u91CD\u590D\u9879\uFF09");
            }
        } else if (fallbackCount > 0) {
            statusText_ = en ? ("Desktop move skipped; added " + std::to_string(added) + " entry(s)")
                             : ("\u672A\u79FB\u52A8\u684C\u9762\u6587\u4EF6\uFF0C\u5DF2\u964D\u7EA7\u6DFB\u52A0 " +
                                std::to_string(added) + " \u4E2A\u5165\u53E3");
            if (skippedDuplicate > 0) {
                statusText_ += en ? (" (" + std::to_string(skippedDuplicate) + " duplicate(s) skipped)")
                                  : ("\uFF08\u8DF3\u8FC7 " + std::to_string(skippedDuplicate) + " \u4E2A\u91CD\u590D\u9879\uFF09");
            }
        } else if (added > 0) {
            statusText_ = en ? ("Added " + std::to_string(added) + " item(s)")
                             : ("\u5DF2\u62D6\u5165\u6DFB\u52A0 " + std::to_string(added) + " \u4E2A\u6761\u76EE");
            if (skippedDuplicate > 0) {
                statusText_ += en ? (" (" + std::to_string(skippedDuplicate) + " duplicate(s) skipped)")
                                  : ("\uFF08\u8DF3\u8FC7 " + std::to_string(skippedDuplicate) + " \u4E2A\u91CD\u590D\u9879\uFF09");
            }
        } else {
            statusText_ = en ? "Dropped item(s) already exist" : "\u62D6\u5165\u7684\u6761\u76EE\u5DF2\u5B58\u5728";
        }
        RequestRender();
    }
}

void MainWindow::SyncLinkedGroupsMatchingDirectory(const std::filesystem::path& dir) {
    const std::filesystem::path normDir = core::utf8::NormalizeWindowsPathInput(dir.wstring());
    if (normDir.empty()) {
        return;
    }
    for (auto& grp : catalog_.groups) {
        if (grp.kind == core::GroupKind::LinkedFolder && grp.linkedFolderPath.has_value() &&
            !grp.linkedFolderPath->empty()) {
            const std::filesystem::path linkedRoot =
                core::utf8::NormalizeWindowsPathInput(core::utf8::Utf8ToWide(*grp.linkedFolderPath));
            if (!linkedRoot.empty() && core::IsPathEqualOrUnder(normDir, linkedRoot) &&
                core::IsPathEqualOrUnder(linkedRoot, normDir)) {
                (void)core::SyncLinkedFolderGroup(grp);
                core::SortItems(grp.items, settings_.behavior.itemSort);
            }
        }
    }
}

void MainWindow::ResyncLinkedGroupAndRefresh(std::size_t groupIdx, bool clearSelection) {
    if (groupIdx < catalog_.groups.size() &&
        catalog_.groups[groupIdx].kind == core::GroupKind::LinkedFolder) {
        (void)core::SyncLinkedFolderGroup(catalog_.groups[groupIdx]);
        core::SortItems(catalog_.groups[groupIdx].items, settings_.behavior.itemSort);
    }
    if (clearSelection) {
        selectedTileIdx_ = -1;
    }
    searchEngine_.Rebuild(catalog_);
    RebuildDisplayedItems();
    ScheduleSaveCatalog();
    RequestRender();
}

void MainWindow::SelectItemById(const std::string& itemId) {
    if (itemId.empty()) {
        return;
    }
    for (std::size_t i = 0; i < displayedItems_.size(); ++i) {
        if (displayedItems_[i].item != nullptr && displayedItems_[i].item->id == itemId) {
            selectedTileIdx_ = static_cast<int>(i);
            EnsureTileVisible(i);
            break;
        }
    }
}

void MainWindow::CreateLinkedFolderSubfolderInteractive(std::size_t groupIdx) {
    if (groupIdx >= catalog_.groups.size()) {
        return;
    }

    const bool en = core::IsEnglishUi(settings_.appearance.language);
    const auto& grp = catalog_.groups[groupIdx];
    std::filesystem::path root;
    std::error_code ec;

    if (grp.kind == core::GroupKind::LinkedFolder) {
        root = grp.linkedFolderPath.has_value()
                   ? core::utf8::NormalizeWindowsPathInput(
                         core::utf8::Utf8ToWide(*grp.linkedFolderPath))
                   : std::filesystem::path{};
        if (root.empty() || !std::filesystem::is_directory(root, ec)) {
            statusText_ = en ? "Linked folder does not exist on disk"
                             : "\u5173\u8054\u6587\u4EF6\u5939\u5728\u78C1\u76D8\u4E0A\u4E0D\u5B58\u5728";
            RequestRender();
            return;
        }
    } else {
        const core::DesktopKnownFolders desktops = platform::GetSystemDesktopFolders();
        std::filesystem::path archiveRoot;
        if (settings_.behavior.desktopArchiveDir.has_value() &&
            !settings_.behavior.desktopArchiveDir->empty()) {
            archiveRoot = core::utf8::NormalizeWindowsPathInput(
                core::utf8::Utf8ToWide(*settings_.behavior.desktopArchiveDir));
        }
        if (core::ValidateArchiveDirectory(archiveRoot, desktops, dataRoot_) !=
            core::ArchiveDirValidation::Ok) {
            const auto picked = platform::PickAndValidateDesktopArchiveDir(hwnd_, dataRoot_, en);
            if (!picked.has_value()) {
                statusText_ = en ? "Create folder canceled" : "\u5DF2\u53D6\u6D88\u65B0\u5EFA\u6587\u4EF6\u5939";
                RequestRender();
                return;
            }
            archiveRoot = *picked;
            settings_.behavior.desktopArchiveDir = core::utf8::PathToUtf8(archiveRoot);
            ScheduleSaveSettings();
            if (settingsWindow_.IsOpen()) {
                settingsWindow_.SyncFromExternalSettings(settings_);
            }
        }
        root = archiveRoot / core::SanitizeGroupFolderName(grp.name);
        std::filesystem::create_directories(root, ec);
        if (!std::filesystem::is_directory(root, ec)) {
            statusText_ = en ? "Failed to prepare group folder" : "\u65E0\u6CD5\u521B\u5EFA\u5206\u7EC4\u5B58\u653E\u76EE\u5F55";
            RequestRender();
            return;
        }
    }

    std::string draft = core::SuggestNewFolderName(
        root, en ? "New Folder" : "\xE6\x96\xB0\xE5\xBB\xBA\xE6\x96\x87\xE4\xBB\xB6\xE5\xA4\xB9");

    while (true) {
        const auto input = ShowTextInputDialog(
            hwnd_, palette_.isDark, en ? L"New Folder" : L"\u65B0\u5EFA\u6587\u4EF6\u5939",
            en ? L"Folder name:" : L"\u6587\u4EF6\u5939\u540D\u79F0:", draft, en, -1);
        if (!input.has_value()) {
            return;
        }
        draft = std::string(core::utf8::TrimAscii(*input));
        const auto valid = core::ValidateWindowsEntryName(draft);
        if (valid != core::EntryNameValidation::Ok) {
            MessageBoxW(
                hwnd_,
                en ? L"Invalid folder name. Avoid \\ / : * ? \" < > |, trailing dots, or Windows reserved names."
                   : L"\u6587\u4EF6\u5939\u540D\u79F0\u65E0\u6548\uFF0C\u8BF7\u52FF\u5305\u542B \\ / : * ? \" < > |\u3001\u672B\u5C3E\u53E5\u53F7\u6216\u7CFB\u7EDF\u4FDD\u7559\u540D\u79F0\u3002",
                en ? L"Invalid Name" : L"\u540D\u79F0\u65E0\u6548", MB_OK | MB_ICONWARNING);
            continue;
        }

        const std::filesystem::path candidate = root / core::utf8::PathFromUtf8(draft);
        if (std::filesystem::exists(candidate, ec)) {
            MessageBoxW(
                hwnd_,
                en ? L"A file or folder with the same name already exists in this folder."
                   : L"\u5F53\u524D\u76EE\u5F55\u4E2D\u5DF2\u5B58\u5728\u540C\u540D\u6587\u4EF6\u6216\u6587\u4EF6\u5939\u3002",
                en ? L"Already Exists" : L"\u540D\u79F0\u5DF2\u5B58\u5728", MB_OK | MB_ICONWARNING);
            continue;
        }

        const auto op = platform::CreateFolderWithShellOperation(hwnd_, root,
                                                                core::utf8::Utf8ToWide(draft));
        if (!op.ok) {
            if (!op.canceled) {
                statusText_ = (en ? "Create folder failed: " : "\u65B0\u5EFA\u6587\u4EF6\u5939\u5931\u8D25: ") +
                              op.error;
                RequestRender();
            }
            return;
        }

        const std::string createdName = core::utf8::PathToUtf8(op.finalPath.filename());
        if (catalog_.groups[groupIdx].kind == core::GroupKind::LinkedFolder) {
            const std::wstring createdPathW = op.finalPath.wstring();
            ResyncLinkedGroupAndRefresh(groupIdx, false);
            for (std::size_t i = 0; i < displayedItems_.size(); ++i) {
                if (displayedItems_[i].item != nullptr) {
                    const std::wstring itemPathW =
                        core::utf8::NormalizeWindowsPathInput(
                            core::utf8::Utf8ToWide(displayedItems_[i].item->targetPath))
                            .wstring();
                    if (itemPathW.size() == createdPathW.size() &&
                        CompareStringOrdinal(
                            itemPathW.data(), static_cast<int>(itemPathW.size()),
                            createdPathW.data(), static_cast<int>(createdPathW.size()), TRUE) ==
                            CSTR_EQUAL) {
                        selectedTileIdx_ = static_cast<int>(i);
                        EnsureTileVisible(i);
                        break;
                    }
                }
            }
        } else {
            core::LaunchItem newItem = BuildLaunchItemFromPath(op.finalPath);
            const std::string createdId = newItem.id;
            if (core::AddItemToManualGroup(catalog_.groups[groupIdx], std::move(newItem), true)) {
                core::SortItems(catalog_.groups[groupIdx].items, settings_.behavior.itemSort);
                SyncLinkedGroupsMatchingDirectory(root);
                searchEngine_.Rebuild(catalog_);
                RebuildDisplayedItems();
                SelectItemById(createdId);
                ScheduleSaveCatalog();
            }
        }
        statusText_ = en ? ("Created folder: " + createdName)
                         : ("\u5DF2\u65B0\u5EFA\u6587\u4EF6\u5939: " + createdName);
        if (logger_ != nullptr) {
            logger_->Info("CreateSubfolder path='" + core::utf8::PathToUtf8(op.finalPath) + "'");
        }
        RequestRender();
        return;
    }
}

void MainWindow::RenameLinkedFolderEntryInteractive(std::size_t groupIdx, std::size_t itemIdx) {
    if (groupIdx >= catalog_.groups.size() || itemIdx >= catalog_.groups[groupIdx].items.size()) {
        return;
    }

    const bool en = core::IsEnglishUi(settings_.appearance.language);
    auto& grp = catalog_.groups[groupIdx];
    auto& item = grp.items[itemIdx];
    const bool isLinkedGroup = (grp.kind == core::GroupKind::LinkedFolder);

    std::optional<std::filesystem::path> archiveRoot;
    if (settings_.behavior.desktopArchiveDir.has_value() &&
        !settings_.behavior.desktopArchiveDir->empty()) {
        archiveRoot = core::utf8::NormalizeWindowsPathInput(
            core::utf8::Utf8ToWide(*settings_.behavior.desktopArchiveDir));
    }

    const auto phys = core::ResolvePhysicalDiskEntry(item);
    if (isLinkedGroup && !phys.has_value()) {
        ResyncLinkedGroupAndRefresh(groupIdx, true);
        statusText_ = en ? "Target no longer exists on disk" : "\u76EE\u6807\u5728\u78C1\u76D8\u4E0A\u5DF2\u4E0D\u5B58\u5728";
        RequestRender();
        return;
    }

    const bool renameOnDisk =
        phys.has_value() &&
        (isLinkedGroup || core::ShouldRenameOnDiskInManualGroup(*phys, archiveRoot));

    if (!renameOnDisk) {
        const auto input = ShowTextInputDialog(
            hwnd_, palette_.isDark, en ? L"Rename" : L"\u91CD\u547D\u540D",
            en ? L"New display name:" : L"\u65B0\u663E\u793A\u540D\u79F0:", item.name, en, -1);
        if (!input.has_value()) {
            return;
        }
        const std::string_view trimmed = core::utf8::TrimAscii(*input);
        if (trimmed.empty() || trimmed == item.name) {
            return;
        }
        const std::string itemId = item.id;
        item.name.assign(trimmed);
        const std::string updatedName = item.name;
        core::SortItems(grp.items, settings_.behavior.itemSort);
        searchEngine_.Rebuild(catalog_);
        RebuildDisplayedItems();
        SelectItemById(itemId);
        ScheduleSaveCatalog();
        statusText_ = en ? ("Renamed to: " + updatedName) : ("\u5DF2\u91CD\u547D\u540D\u4E3A: " + updatedName);
        RequestRender();
        return;
    }

    const std::filesystem::path oldPath = phys->path;
    const bool isDir = phys->isDirectory;
    std::error_code ec;
    const core::RenameDialogSeed seed = core::BuildRenameDialogSeed(oldPath, isDir);
    std::string draft = seed.initialUtf8;
    int selectEnd = seed.selectEndUtf16;

    while (true) {
        const auto input = ShowTextInputDialog(
            hwnd_, palette_.isDark, en ? L"Rename" : L"\u91CD\u547D\u540D",
            en ? L"New name:" : L"\u65B0\u540D\u79F0:", draft, en, selectEnd);
        if (!input.has_value()) {
            return;
        }
        draft = std::string(core::utf8::TrimAscii(*input));
        selectEnd = -1;

        const core::RenameResolution resolved =
            core::ResolveRenamedEntryFileName(oldPath, isDir, draft);
        if (resolved.validation != core::EntryNameValidation::Ok) {
            MessageBoxW(
                hwnd_,
                en ? L"Invalid file or folder name. Avoid \\ / : * ? \" < > |, trailing dots, or Windows reserved names."
                   : L"\u540D\u79F0\u65E0\u6548\uFF0C\u8BF7\u52FF\u5305\u542B \\ / : * ? \" < > |\u3001\u672B\u5C3E\u53E5\u53F7\u6216\u7CFB\u7EDF\u4FDD\u7559\u540D\u79F0\u3002",
                en ? L"Invalid Name" : L"\u540D\u79F0\u65E0\u6548", MB_OK | MB_ICONWARNING);
            continue;
        }
        if (resolved.sameName) {
            return;
        }

        const std::filesystem::path nextPath =
            oldPath.parent_path() / core::utf8::PathFromUtf8(resolved.finalFileNameUtf8);
        if (!resolved.caseOnlyChange && std::filesystem::exists(nextPath, ec)) {
            MessageBoxW(
                hwnd_,
                en ? L"A file or folder with the same name already exists in this folder."
                   : L"\u5F53\u524D\u76EE\u5F55\u4E2D\u5DF2\u5B58\u5728\u540C\u540D\u6587\u4EF6\u6216\u6587\u4EF6\u5939\u3002",
                en ? L"Already Exists" : L"\u540D\u79F0\u5DF2\u5B58\u5728", MB_OK | MB_ICONWARNING);
            continue;
        }

        const auto op = platform::RenameEntryWithShellOperation(
            hwnd_, oldPath, core::utf8::Utf8ToWide(resolved.finalFileNameUtf8));
        if (!op.ok) {
            if (!op.canceled) {
                statusText_ = (en ? "Rename failed: " : "\u91CD\u547D\u540D\u5931\u8D25: ") + op.error;
                RequestRender();
            }
            return;
        }

        const std::string itemId = item.id;
        if (phys->isFromLnkPath) {
            item.lnkPath = core::utf8::PathToUtf8(op.finalPath);
        } else {
            item.targetPath = core::utf8::PathToUtf8(op.finalPath);
            if (isLinkedGroup) {
                item.relativePath = core::utf8::PathToUtf8(op.finalPath.filename());
            }
            if (item.kind == core::ItemKind::File || item.kind == core::ItemKind::Folder) {
                item.fileId = core::CaptureFileIdentity(op.finalPath);
            }
        }
        item.name = core::DeriveLinkedEntryDisplayName(op.finalPath, isDir);
        const std::string updatedName = item.name;

        core::SortItems(grp.items, settings_.behavior.itemSort);
        SyncLinkedGroupsMatchingDirectory(oldPath.parent_path());
        searchEngine_.Rebuild(catalog_);
        iconCache_.ClearMemoryCache();
        RebuildDisplayedItems();
        SelectItemById(itemId);
        ScheduleSaveCatalog();
        statusText_ = en ? ("Renamed to: " + updatedName) : ("\u5DF2\u91CD\u547D\u540D\u4E3A: " + updatedName);
        if (logger_ != nullptr) {
            logger_->Info("RenameEntry '" + core::utf8::PathToUtf8(oldPath) + "' -> '" +
                          core::utf8::PathToUtf8(op.finalPath) + "'");
        }
        RequestRender();
        return;
    }
}

void MainWindow::DeleteLinkedFolderEntryInteractive(std::size_t groupIdx, std::size_t itemIdx) {
    if (groupIdx >= catalog_.groups.size() || itemIdx >= catalog_.groups[groupIdx].items.size()) {
        return;
    }

    const bool en = core::IsEnglishUi(settings_.appearance.language);
    const auto& grp = catalog_.groups[groupIdx];
    const auto& item = grp.items[itemIdx];
    const std::string displayName = item.name;
    const bool isLinkedGroup = (grp.kind == core::GroupKind::LinkedFolder);
    const auto phys = core::ResolvePhysicalDiskEntry(item);
    if (!phys.has_value()) {
        if (isLinkedGroup) {
            ResyncLinkedGroupAndRefresh(groupIdx, true);
        }
        statusText_ = en ? "Target no longer exists on disk" : "\u76EE\u6807\u5728\u78C1\u76D8\u4E0A\u5DF2\u4E0D\u5B58\u5728";
        RequestRender();
        return;
    }

    const std::filesystem::path targetPath = phys->path;
    const bool isDir = phys->isDirectory;
    const std::wstring wName = core::utf8::Utf8ToWide(displayName);
    const std::wstring wPath = targetPath.wstring();
    std::wstring confirmText =
        en ? (std::wstring(L"Move ") + (isDir ? L"folder" : L"file") + L" \"" + wName +
              L"\" to the Windows Recycle Bin?\n\n")
           : (std::wstring(L"\u786E\u5B9A\u5C06") +
              (isDir ? L"\u6587\u4EF6\u5939" : L"\u6587\u4EF6") + L" \"" + wName +
              L"\" \u79FB\u81F3 Windows \u56DE\u6536\u7AD9\u5417\uFF1F\n\n");
    if (!isLinkedGroup) {
        confirmText += en ? (L"Path: " + wPath + L"\n\n") : (L"\u8DEF\u5F84: " + wPath + L"\n\n");
    }
    confirmText += en ? L"You can restore it later from the Recycle Bin."
                      : L"\uFF08\u5220\u9664\u540E\u53EF\u5728\u7CFB\u7EDF\u56DE\u6536\u7AD9\u4E2D\u8FD8\u539F\uFF09";
    const std::wstring confirmTitle = en ? L"Delete to Recycle Bin" : L"\u5220\u9664\u81F3\u56DE\u6536\u7AD9";
    if (MessageBoxW(hwnd_, confirmText.c_str(), confirmTitle.c_str(),
                    MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES) {
        return;
    }

    const auto op = platform::RecycleEntryWithShellOperation(hwnd_, targetPath);
    if (!op.ok) {
        if (!op.canceled) {
            statusText_ = (en ? "Delete failed: " : "\u5220\u9664\u5931\u8D25: ") + op.error;
            RequestRender();
        }
        return;
    }

    if (isLinkedGroup) {
        ResyncLinkedGroupAndRefresh(groupIdx, true);
    } else {
        (void)core::RemoveItemFromManualGroup(catalog_.groups[groupIdx], itemIdx);
        SyncLinkedGroupsMatchingDirectory(targetPath.parent_path());
        selectedTileIdx_ = -1;
        searchEngine_.Rebuild(catalog_);
        RebuildDisplayedItems();
        ScheduleSaveCatalog();
    }
    statusText_ = en ? ("Moved to Recycle Bin: " + displayName)
                     : ("\u5DF2\u79FB\u81F3\u56DE\u6536\u7AD9: " + displayName);
    if (logger_ != nullptr) {
        logger_->Info("RecycleEntry path='" + core::utf8::PathToUtf8(targetPath) + "'");
    }
    RequestRender();
}

void MainWindow::MoveLinkedEntriesIntoFolder(std::size_t srcGroupIdx,
                                             std::size_t dstGroupIdx,
                                             const std::vector<std::filesystem::path>& srcPaths,
                                             const std::filesystem::path& dstFolder,
                                             bool showNoOpNotice) {
    const bool en = core::IsEnglishUi(settings_.appearance.language);
    const std::filesystem::path normDst =
        core::utf8::NormalizeWindowsPathInput(dstFolder.wstring());
    std::error_code ec;
    if (normDst.empty() || !std::filesystem::is_directory(normDst, ec)) {
        statusText_ = en ? "Destination folder does not exist" : "\u76EE\u6807\u6587\u4EF6\u5939\u4E0D\u5B58\u5728";
        RequestRender();
        return;
    }

    std::vector<std::filesystem::path> filtered;
    filtered.reserve(srcPaths.size());
    for (const auto& raw : srcPaths) {
        const std::filesystem::path normSrc =
            core::utf8::NormalizeWindowsPathInput(raw.wstring());
        if (!normSrc.empty() && std::filesystem::exists(normSrc, ec) &&
            core::CanMoveIntoFolder(normSrc, normDst)) {
            filtered.push_back(normSrc);
        }
    }

    if (filtered.empty()) {
        if (showNoOpNotice) {
            statusText_ = en ? "Item(s) are already inside or cannot move into self"
                             : "\u6587\u4EF6\u5DF2\u5728\u76EE\u6807\u6587\u4EF6\u5939\u4E2D\u6216\u65E0\u6CD5\u79FB\u5165\u81EA\u8EAB";
            RequestRender();
        }
        return;
    }

    ModalGuard guard(modalDepth_);
    const platform::ShellMoveBatchResult moveRes =
        platform::MovePathsWithShellOperation(hwnd_, filtered, normDst);

    if (moveRes.movedCount > 0) {
        if (srcGroupIdx < catalog_.groups.size() &&
            catalog_.groups[srcGroupIdx].kind == core::GroupKind::LinkedFolder) {
            (void)core::SyncLinkedFolderGroup(catalog_.groups[srcGroupIdx]);
            core::SortItems(catalog_.groups[srcGroupIdx].items, settings_.behavior.itemSort);
        }
        if (dstGroupIdx != srcGroupIdx && dstGroupIdx < catalog_.groups.size() &&
            catalog_.groups[dstGroupIdx].kind == core::GroupKind::LinkedFolder) {
            (void)core::SyncLinkedFolderGroup(catalog_.groups[dstGroupIdx]);
            core::SortItems(catalog_.groups[dstGroupIdx].items, settings_.behavior.itemSort);
        }
        SyncLinkedGroupsMatchingDirectory(normDst);
        selectedTileIdx_ = -1;
        searchEngine_.Rebuild(catalog_);
        RebuildDisplayedItems();
        ScheduleSaveCatalog();

        const std::string folderName = core::utf8::PathToUtf8(normDst.filename());
        statusText_ = en ? ("Moved " + std::to_string(moveRes.movedCount) + " item(s) into \"" +
                            folderName + "\"")
                         : ("\u5DF2\u79FB\u52A8 " + std::to_string(moveRes.movedCount) +
                            " \u9879\u5230 \"" + folderName + "\"");
        if (logger_ != nullptr) {
            logger_->Info("MoveLinkedEntries count=" + std::to_string(moveRes.movedCount) +
                          " dest='" + core::utf8::PathToUtf8(normDst) + "'");
        }
    } else if (showNoOpNotice || moveRes.fallbackCount > 0) {
        statusText_ = en ? "Move canceled or failed" : "\u79FB\u52A8\u5DF2\u53D6\u6D88\u6216\u5931\u8D25";
    }
    RequestRender();
}

void MainWindow::CancelInternalDrag() {
    if (dragCandidate_ != DragKind::None || dragActive_) {
        dragCandidate_ = DragKind::None;
        dragActive_ = false;
        dragStartIndex_ = -1;
        dragTargetTileIdx_ = -1;
        dragTargetGroupIdx_ = -1;
        dragTileIntoFolder_ = false;
        dragTileCursorXDip_ = -1.0f;
        dragTileCursorYDip_ = -1.0f;
        dragTileGrabOffsetXDip_ = 0.0f;
        dragTileGrabOffsetYDip_ = 0.0f;
        dragGroupCursorYDip_ = -1.0f;
        RequestRender();
    }
}

bool MainWindow::FindCatalogIndices(const core::LaunchItem* ptr,
                                    std::size_t& outGroupIdx,
                                    std::size_t& outItemIdx) const noexcept {
    if (ptr == nullptr) {
        return false;
    }
    for (std::size_t gi = 0; gi < catalog_.groups.size(); ++gi) {
        const auto& items = catalog_.groups[gi].items;
        for (std::size_t ii = 0; ii < items.size(); ++ii) {
            if (&items[ii] == ptr) {
                outGroupIdx = gi;
                outItemIdx = ii;
                return true;
            }
        }
    }
    return false;
}

} // namespace geekdesk::ui
