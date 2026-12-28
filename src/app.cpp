#include "app.hpp"
#include "settings_store.hpp"
#include "settings_view.hpp"
#include "settings_ids.h"
#include "drawing.hpp"
#include "image.hpp"
#include "capture_gpu.hpp"
#include "ui.hpp"
#include "save.hpp"
#include "fill.hpp"
#include "stroke.hpp"
#include "cursor.hpp"
#include "renderer.hpp"
#include "localization.hpp"
#include <windowsx.h>
#include <commctrl.h>
#include <dwmapi.h>
#include <d2d1effects.h>
#include <dwrite.h>
#include <shlobj.h>
#include <shellapi.h>
#include <wtsapi32.h>
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <filesystem>
#include <limits>
#include <numbers>
#include <optional>
#include <stdexcept>
#include <unordered_set>
#include <cwctype>
#include <vector>

namespace sparkshot {
using Microsoft::WRL::ComPtr;
namespace {
constexpr UINT CaptureMessage = WM_APP + 1;
constexpr UINT TrayMessage = WM_APP + 2;
constexpr UINT FrameMessage = WM_APP + 3;
constexpr UINT ReviewFrameMessage = WM_APP + 4;
constexpr const wchar_t* MainWindowClass = L"Sparkshot.Native";
constexpr const wchar_t* SurfaceWindowClass = L"Sparkshot.Surface";
// Встроенные GUID эффектов D2D1 избавляют от линковки dxguid.lib и внешних зависимостей.
constexpr GUID kClsidD2D1ConvolveMatrix = {
    0x407f8c08, 0x5533, 0x4331, {0xa3, 0x41, 0x23, 0xcc, 0x38, 0x77, 0x84, 0x3e}
};
constexpr GUID kClsidD2D1UnPremultiply = {
    0xfb9ac489, 0xad8d, 0x41ed, {0x99, 0x99, 0xbb, 0x63, 0x47, 0xd1, 0x10, 0xf7}
};
constexpr int ToolCount = static_cast<int>(Tool::Fill) + 1;
constexpr std::array<TextId, ToolCount> ToolNames{
    TextId::ToolSelect, TextId::ToolPen, TextId::ToolLine, TextId::ToolArrow,
    TextId::ToolRectangle, TextId::ToolEraser, TextId::ToolText, TextId::ToolPixelate,
    TextId::ToolNumber, TextId::ToolEyedropper, TextId::ToolEllipse, TextId::ToolFill
};
static_assert(ToolCount == 12, "ToolCount must match Tool enum");
static_assert(static_cast<int>(ui::Icon::Fill) == static_cast<int>(Tool::Fill),
    "ui::Icon tool prefix must stay aligned with sparkshot::Tool");
constexpr std::array<unsigned, 24> Swatches{
    0xff5757, 0xff8a45, 0xffc857, 0x99dd58, 0x54d69b, 0x51cfd0, 0x5db8ff, 0x6788ff,
    0x9b83ff, 0xd47dff, 0xff82bd, 0xffffff, 0xad313c, 0xae5830, 0xaa8837, 0x538844,
    0x278568, 0x277d88, 0x305b9e, 0x414c9d, 0x624995, 0x8b4a9f, 0xaa4b78, 0x171d2a
};

D2D1_RECT_F Normalize(D2D1_POINT_2F a, D2D1_POINT_2F b) {
    return D2D1::RectF(std::min(a.x, b.x), std::min(a.y, b.y), std::max(a.x, b.x), std::max(a.y, b.y));
}
bool Inside(D2D1_RECT_F r, D2D1_POINT_2F p) {
    return p.x >= r.left && p.x <= r.right && p.y >= r.top && p.y <= r.bottom;
}
float Distance(D2D1_POINT_2F a, D2D1_POINT_2F b) {
    const float dx = a.x - b.x, dy = a.y - b.y;
    return std::sqrt(dx * dx + dy * dy);
}
bool IsBrush(Tool tool) { return tool == Tool::Pen || tool == Tool::Eraser; }
float BrushRadius(float width) { return width * 0.5f; }
D2D1_RECT_F RectToD2D(const RECT& r) {
    return D2D1::RectF(static_cast<float>(r.left), static_cast<float>(r.top),
        static_cast<float>(r.right), static_cast<float>(r.bottom));
}
bool RectsOverlap(D2D1_RECT_F a, const RECT& b) {
    return a.left < static_cast<float>(b.right) && a.right > static_cast<float>(b.left) &&
           a.top < static_cast<float>(b.bottom) && a.bottom > static_cast<float>(b.top);
}

// Сериализуем поиск и создание окна. После публикации окна мьютекс больше не нужен.
class StartupGate {
public:
    StartupGate() = default;
    StartupGate(const StartupGate&) = delete;
    StartupGate& operator=(const StartupGate&) = delete;
    bool Lock() {
        Close();
        mutex_ = CreateMutexW(nullptr, FALSE, L"Local\\Sparkshot.Native.Startup");
        if (!mutex_) return false;
        const DWORD result = WaitForSingleObject(mutex_, 10000);
        owned_ = result == WAIT_OBJECT_0 || result == WAIT_ABANDONED;
        if (!owned_) {
            CloseHandle(mutex_);
            mutex_ = nullptr;
        }
        return owned_;
    }
    void Close() noexcept {
        if (owned_ && mutex_) ReleaseMutex(mutex_);
        if (mutex_) CloseHandle(mutex_);
        owned_ = false;
        mutex_ = nullptr;
    }
    ~StartupGate() { Close(); }
private:
    HANDLE mutex_{};
    bool owned_{};
};

struct WindowClassGuard {
    HINSTANCE instance{};
    const wchar_t* name{};
    bool registered{};
    WindowClassGuard() = default;
    WindowClassGuard(const WindowClassGuard&) = delete;
    WindowClassGuard& operator=(const WindowClassGuard&) = delete;
    bool Register(const WNDCLASSW& wc) {
        instance = wc.hInstance;
        name = wc.lpszClassName;
        registered = RegisterClassW(&wc) != 0;
        return registered;
    }
    ~WindowClassGuard() {
        if (registered && name) UnregisterClassW(name, instance);
    }
};

struct ToolsCacheKey {
    Tool tool{Tool::Select};
    unsigned color{};
    bool palette{};
    bool undoEmpty{true};
    bool redoEmpty{true};
    int hover{-1};
    Language language{Language::English};
    float step{};
    float scale{1.0f};
    bool operator==(const ToolsCacheKey&) const = default;
};

struct ActionsCacheKey {
    int hover{-1};
    Language language{Language::English};
    float scale{1.0f};
    bool operator==(const ActionsCacheKey&) const = default;
};
} // namespace

struct App::Impl {
    Impl() = default;
    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;

    // Фабрики и устройство объявлены раньше зависимых COM-ресурсов для корректного порядка разрушения.
    ComPtr<ID2D1Factory1> factory;
    ComPtr<IDWriteFactory> textFactory;
    ComPtr<IDWriteTextFormat> font, smallFont, numberFont;
    ComPtr<ID2D1StrokeStyle> lineStyle;
    Renderer renderer;
    ui::IconCache iconCache;

    struct SurfaceState {
        HWND hwnd{};
        bool ownsWindow{};
        int screenX{}, screenY{};
        int offsetX{}, offsetY{};
        int width{}, height{};
        float uiScale{1.0f};
        Renderer::Surface surface;
        ComPtr<ID3D11Texture2D> gpuTexture;
        ComPtr<ID2D1Bitmap1> background;
        ComPtr<ID2D1BitmapRenderTarget> annotationTarget;
        ComPtr<ID2D1Bitmap> annotationBitmap;
        bool annotationsDirty{true};
        int cachedExcludedObject{-2};
        bool sceneDirty{true};
        bool framePending{};
        bool slotReady{};
        RECT previousOverlay{};
        RECT previousHoverBounds{};
        RECT previousFrameBounds{};
        RECT pendingDrawDirty{};
        RECT pendingSceneDirty{};

        RECT virtualRect() const noexcept { return {offsetX, offsetY, offsetX + width, offsetY + height}; }
        RECT localBounds() const noexcept { return {0, 0, width, height}; }
    };

    HINSTANCE instance{};
    HWND window{}, edit{}, editParent{}, hexEdit{}, hexParent{}, captureHwnd{}, hoverSurfaceHwnd{};
    HFONT inputFont{};
    HFONT hexInputFont{};
    HFONT textInputFont{};
    HBRUSH inputBackground{CreateSolidBrush(RGB(38, 38, 38))};
    std::wstring command, status;
    Language language{Language::English};
    std::array<std::wstring, TextCount> localized;
    void LoadLanguage() {
        for (size_t i = 0; i < TextCount; ++i)
            localized[i] = LoadLocalizedString(instance, language, static_cast<TextId>(FirstTextId + i));
    }
    const wchar_t* Text(TextId id) const { return localized[static_cast<size_t>(id) - FirstTextId].c_str(); }
    const wchar_t* ToolName(int index) const { return Text(ToolNames[index]); }

    std::filesystem::path base, folder, executable, settingsFile;
    std::wstring startupCommand;
    UINT taskbarCreatedMsg{};
    bool wtsRegistered{};
    HICON trayIcon{};
    HWND settingsWindow{};
    SettingsView settingsView;
    std::wstring settingsStatus;
    bool startupHere{}, restoreSettings{}, folderDialogOpen{};
    UINT captureKey{'S'}, captureModifiers{MOD_CONTROL | MOD_ALT};
    bool choosingHotkey{}, menuTracking{}, captureAfterMenu{};
    enum class SessionState {
        Idle,       // Окно захвата закрыто, ресурсы свободны.
        Capturing,  // Снятие экрана, подготовка поверхностей и рендер первого кадра.
        Editing,    // Окно скриншота открыто и принимает ввод.
        Exporting,  // Подготовка итогового изображения и запись в буфер обмена или файл.
        Closing     // Уничтожение окон захвата, очистка ресурсов и сброс очереди триггеров.
    };
    SessionState state{SessionState::Idle};
    ULONGLONG lastUiDismissTick{};
    UINT64 lastUiDismissDwmFrame{};
    UINT64 lastCommitDwmFrame{};
    Image image;
    bool demo{}, headless{}, selected{}, dragging{}, picker{}, palette{}, changingHex{};
    bool hotkeyAvailable{true}, selectedBefore{}, forceSoftware{};
    int deviceRecoveryCount{};
    D2D1_RECT_F paletteBounds{};
    float paletteScale{1.0f};
    float hue{}, saturation{}, value{};
    float brightnessHue{-1}, brightnessSaturation{-1}, textSize{24};
    ComPtr<ID2D1Bitmap> colorFieldBitmap, brightnessBitmap;
    ComPtr<IDWriteTextLayout> textLayout;
    bool textSelecting{}, textDragging{}, caretVisible{true};
    UINT32 textCaret{}, textAnchor{};
    D2D1_POINT_2F textDragStart{}, textOrigin{};
    int editingText{-1};
    int paletteDrag{}, hover{-1};
    enum class Mode { None, Creating, Moving, Resizing, Drawing, MovingObject } mode{Mode::None};
    Tool tool{Tool::Select};
    bool snapShapes{}, guides{};
    NativeCursors cursors;
    HCURSOR lastCursor{};
    bool cursorApplied{};
    unsigned color{0xff5757};
    float thickness{3};
    int pixelSize{12}, wheelRemainder{};
    std::array<float, ToolCount> toolWidths{3, 3, 3, 3, 3, 24, 3, 3, 3, 3, 3, 3};
    bool mouseInside{};
    using CustomColors = std::array<std::optional<unsigned>, 12>;
    CustomColors customColors;
    D2D1_RECT_F selection{}, originalSelection{};
    D2D1_POINT_2F down{}, mouse{};
    int handle{-1}, object{-1};
    Annotation preview, originalObject;
    StrokeBuilder liveStroke;
    ComPtr<ID2D1Ink> liveInk;
    ComPtr<ID2D1InkStyle> inkStyle;
    using Snapshot = std::vector<std::shared_ptr<const Annotation>>;
    Snapshot annotations;
    std::vector<Snapshot> undoStack, redoStack;
    unsigned demoGeneration{};

    // Общие GPU-ресурсы, привязанные к текущему ID2D1DeviceContext.
    ComPtr<ID2D1SolidColorBrush> brush;
    ComPtr<ID2D1Bitmap> toolsCacheBitmap, actionsCacheBitmap;
    ToolsCacheKey toolsCacheKey{};
    ActionsCacheKey actionsCacheKey{};
    struct PixelateBounds {
        int left{}, top{}, right{}, bottom{}, width{}, height{}, block{}, cols{}, rows{};
        bool operator==(const PixelateBounds& o) const noexcept {
            return left == o.left && top == o.top && right == o.right && bottom == o.bottom && block == o.block;
        }
    };
    struct PixelateCacheEntry {
        PixelateBounds bounds;
        ComPtr<ID2D1Bitmap1> bitmap;
    };
    ComPtr<ID2D1Effect> pixelateConvolveX, pixelateConvolveY, pixelateUnpremul;
    std::vector<PixelateCacheEntry> pixelateCache;
    bool toolsCacheValid{}, actionsCacheValid{};
    mutable bool pickerCacheValid{};
    mutable int pickerCacheX{-1}, pickerCacheY{-1};
    mutable std::uint32_t pickerCacheRgb{};
    std::vector<SurfaceState> surfaces;

    ~Impl() {
        DropRenderResources(true);
        DestroySecondarySurfaces();
        settingsView.ReleaseResources();
        iconCache.Reset();
        if (textInputFont) DeleteObject(textInputFont);
        if (hexInputFont) DeleteObject(hexInputFont);
        if (inputFont) DeleteObject(inputFont);
        if (inputBackground) DeleteObject(inputBackground);
        if (trayIcon) DestroyIcon(trayIcon);
    }

    HWND OverlayWindow() const noexcept {
        return (!surfaces.empty() && surfaces[0].hwnd) ? surfaces[0].hwnd : window;
    }

    RECT PrimaryRect() const noexcept {
        if (!surfaces.empty()) return surfaces[0].virtualRect();
        return {0, 0, image.width, image.height};
    }

    const SurfaceState* FindSurface(HWND hwnd) const noexcept {
        for (const auto& s : surfaces) if (s.hwnd == hwnd) return &s;
        return nullptr;
    }
    SurfaceState* FindSurface(HWND hwnd) noexcept {
        for (auto& s : surfaces) if (s.hwnd == hwnd) return &s;
        return nullptr;
    }
    bool IsCaptureWindow(HWND hwnd) const noexcept {
        if (!hwnd) return false;
        if (hwnd == window || hwnd == edit || hwnd == hexEdit) return true;
        return FindSurface(hwnd) != nullptr;
    }

    RECT MonitorBoundsFor(D2D1_RECT_F ref) const noexcept {
        if (surfaces.size() <= 1) return PrimaryRect();
        const LONG cx = static_cast<LONG>((ref.left + ref.right) * 0.5f);
        const LONG cy = static_cast<LONG>((ref.top + ref.bottom) * 0.5f);
        const POINT center{cx, cy};
        for (const auto& s : surfaces) {
            const RECT vr = s.virtualRect();
            if (PtInRect(&vr, center)) return vr;
        }
        return PrimaryRect();
    }

    float UiScaleFor(D2D1_RECT_F ref) const noexcept {
        if (headless || demo || surfaces.empty()) return 1.0f;
        if (surfaces.size() == 1) return surfaces[0].uiScale;
        const POINT center{
            static_cast<LONG>((ref.left + ref.right) * 0.5f),
            static_cast<LONG>((ref.top + ref.bottom) * 0.5f)
        };
        for (const auto& s : surfaces) {
            const RECT vr = s.virtualRect();
            if (PtInRect(&vr, center)) return s.uiScale;
        }
        return surfaces[0].uiScale;
    }

    float PrimaryUiScale() const noexcept {
        return (!headless && !demo && !surfaces.empty()) ? surfaces[0].uiScale : 1.0f;
    }

    const SurfaceState* SurfaceForPoint(D2D1_POINT_2F p) const noexcept {
        if (surfaces.empty()) return nullptr;
        const POINT pt{static_cast<LONG>(p.x), static_cast<LONG>(p.y)};
        for (const auto& s : surfaces) {
            const RECT vr = s.virtualRect();
            if (PtInRect(&vr, pt)) return &s;
        }
        return &surfaces[0];
    }

    RECT ToLocalClipped(const SurfaceState& s, const RECT& virtualRect) const noexcept {
        if (IsRectEmpty(&virtualRect)) return {};
        RECT vr = s.virtualRect();
        RECT clipped{};
        if (!IntersectRect(&clipped, &virtualRect, &vr)) return {};
        OffsetRect(&clipped, -s.offsetX, -s.offsetY);
        return clipped;
    }

    void MarkAnnotationsDirty() noexcept {
        for (auto& s : surfaces) s.annotationsDirty = true;
    }

    bool AnyFramePending() const noexcept {
        for (const auto& s : surfaces) if (s.framePending) return true;
        return false;
    }

    void WakeMessageLoop() noexcept {
        if (window) PostMessageW(window, FrameMessage, 0, 0);
    }

    static constexpr bool CanTransition(SessionState from, SessionState to) noexcept {
        switch (from) {
        case SessionState::Idle:
            return to == SessionState::Capturing;
        case SessionState::Capturing:
            return to == SessionState::Editing || to == SessionState::Closing;
        case SessionState::Editing:
            return to == SessionState::Exporting || to == SessionState::Closing;
        case SessionState::Exporting:
            return to == SessionState::Editing || to == SessionState::Closing;
        case SessionState::Closing:
            return to == SessionState::Idle;
        }
        return false;
    }

    bool Transition(SessionState next) noexcept {
        if (!CanTransition(state, next)) {
            assert(false && "Invalid Sparkshot SessionState transition");
            return false;
        }
        state = next;
        return true;
    }

    bool HasCapture() const noexcept {
        if (image.width <= 0 || image.height <= 0 || surfaces.empty()) return false;
        for (const auto& s : surfaces) {
            if (s.gpuTexture && s.background) return true;
        }
        return !image.pixels.empty();
    }

    void ResetPickerCache() const noexcept {
        pickerCacheValid = false;
        pickerCacheX = -1;
        pickerCacheY = -1;
        pickerCacheRgb = 0;
    }

    std::uint32_t SamplePixelRgb(int x, int y) const noexcept {
        if (pickerCacheValid && pickerCacheX == x && pickerCacheY == y) {
            return pickerCacheRgb;
        }
        std::uint32_t rgb = 0;
        bool found = false;
        bool resolved = false;
        const POINT pt{x, y};
        for (const auto& s : surfaces) {
            const RECT vr = s.virtualRect();
            if (!PtInRect(&vr, pt)) continue;
            found = true;
            if (s.gpuTexture && renderer.Device() && renderer.Immediate()) {
                rgb = SampleGpuPixel(renderer.Device(), renderer.Immediate(), s.gpuTexture.Get(),
                    x - s.offsetX, y - s.offsetY) & 0xffffffu;
                resolved = true;
            } else if (!image.pixels.empty() && x >= 0 && y >= 0 && x < image.width && y < image.height) {
                rgb = image.pixels[static_cast<size_t>(y) * image.width + x] & 0xffffffu;
                resolved = true;
            }
            break;
        }
        if (!found) {
            rgb = 0;
            resolved = true;
        }
        if (resolved) {
            pickerCacheValid = true;
            pickerCacheX = x;
            pickerCacheY = y;
            pickerCacheRgb = rgb;
        }
        return rgb;
    }

    bool ReadCropPixels(int x, int y, int width, int height, std::vector<std::uint32_t>& outPixels) const {
        if (width <= 0 || height <= 0) return false;
        if (x > std::numeric_limits<int>::max() - width || y > std::numeric_limits<int>::max() - height) return false;
        const size_t w = static_cast<size_t>(width);
        const size_t h = static_cast<size_t>(height);
        if (w > std::numeric_limits<size_t>::max() / h) return false;
        outPixels.assign(w * h, 0xff000000u);
        const RECT crop{x, y, x + width, y + height};
        bool anyHit = false;
        for (const auto& s : surfaces) {
            const RECT vr = s.virtualRect();
            RECT hit{};
            if (!IntersectRect(&hit, &crop, &vr)) continue;
            const RECT localRect{
                hit.left - s.offsetX,
                hit.top - s.offsetY,
                hit.right - s.offsetX,
                hit.bottom - s.offsetY
            };
            std::uint32_t* dst = outPixels.data()
                + static_cast<size_t>(hit.top - y) * w
                + static_cast<size_t>(hit.left - x);
            if (s.gpuTexture && renderer.Device() && renderer.Immediate()) {
                if (!ReadGpuRect(renderer.Device(), renderer.Immediate(), s.gpuTexture.Get(),
                        localRect, dst, width)) {
                    return false;
                }
                anyHit = true;
            } else if (!image.pixels.empty() && hit.left >= 0 && hit.top >= 0 &&
                       hit.right <= image.width && hit.bottom <= image.height) {
                const int hitW = hit.right - hit.left;
                const int hitH = hit.bottom - hit.top;
                for (int row = 0; row < hitH; ++row) {
                    const auto* srcRow = image.pixels.data()
                        + static_cast<size_t>(hit.top + row) * static_cast<size_t>(image.width)
                        + static_cast<size_t>(hit.left);
                    auto* dstRow = dst + static_cast<size_t>(row) * w;
                    for (int col = 0; col < hitW; ++col) dstRow[col] = srcRow[col] | 0xff000000u;
                }
                anyHit = true;
            } else {
                return false;
            }
        }
        return anyHit;
    }

    bool IsEditing() const noexcept { return state == SessionState::Editing; }
    bool CanRender() const noexcept { return state == SessionState::Capturing || state == SessionState::Editing; }
    bool CanExport() const noexcept {
        return (state == SessionState::Editing || state == SessionState::Exporting) &&
               selected && HasCapture();
    }

    struct ExportScope {
        Impl& app;
        bool committed{};
        bool overlayHidden{};
        explicit ExportScope(Impl& self) noexcept : app(self) { app.Transition(SessionState::Exporting); }
        ExportScope(const ExportScope&) = delete;
        ExportScope& operator=(const ExportScope&) = delete;
        void HideOverlay() noexcept {
            if (app.headless || overlayHidden) return;
            for (const auto& s : app.surfaces) {
                if (s.hwnd) ShowWindow(s.hwnd, SW_HIDE);
            }
            if (app.window && IsWindowVisible(app.window)) ShowWindow(app.window, SW_HIDE);
            overlayHidden = true;
        }
        void Commit() noexcept { committed = true; }
        ~ExportScope() {
            if (!committed) {
                if (app.state == SessionState::Exporting) app.Transition(SessionState::Editing);
                if (overlayHidden && !app.headless) {
                    for (const auto& s : app.surfaces) {
                        if (s.hwnd) ShowWindow(s.hwnd, SW_SHOWNOACTIVATE);
                    }
                    if (!app.surfaces.empty()) {
                        if (const HWND primaryHwnd = app.OverlayWindow()) {
                            SetForegroundWindow(primaryHwnd);
                            SetFocus(primaryHwnd);
                        }
                    }
                }
            }
        }
    };

    static UINT64 CurrentDwmFrame() noexcept {
        DWM_TIMING_INFO timing{};
        timing.cbSize = sizeof(timing);
        // На Windows 11 Build 28000+ cFrame инкрементируется на каждый вызов API,
        // а qpcVBlank стабилен внутри одного VBlank и меняется ровно на тактах композитора.
        if (SUCCEEDED(DwmGetCompositionTimingInfo(nullptr, &timing))) return timing.qpcVBlank;
        return 0;
    }

    static DWORD SlowestMonitorClearMs() noexcept {
        struct RateCollector {
            DWORD minHz{0};
            static BOOL CALLBACK EnumProc(HMONITOR monitor, HDC, LPRECT, LPARAM data) {
                auto* self = reinterpret_cast<RateCollector*>(data);
                MONITORINFOEXW info{};
                info.cbSize = sizeof(info);
                if (GetMonitorInfoW(monitor, &info)) {
                    DEVMODEW dm{};
                    dm.dmSize = sizeof(dm);
                    if (EnumDisplaySettingsW(info.szDevice, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency > 1) {
                        if (self->minHz == 0 || dm.dmDisplayFrequency < self->minHz) self->minHz = dm.dmDisplayFrequency;
                    }
                }
                return TRUE;
            }
        } collector;
        EnumDisplayMonitors(nullptr, nullptr, RateCollector::EnumProc, reinterpret_cast<LPARAM>(&collector));
        const DWORD hz = collector.minHz > 0 ? collector.minHz : 60u;
        // Две кадровые развёртки самого медленного монитора + запас на композицию DWM.
        const DWORD twoFramesMs = (2000u + hz - 1u) / hz + 4u;
        return std::clamp<DWORD>(twoFramesMs, 18u, 55u);
    }

    void MarkUiDismissed() noexcept {
        if (headless) return;
        lastUiDismissTick = GetTickCount64();
        lastUiDismissDwmFrame = CurrentDwmFrame();
    }

    void WaitForDesktopClear(bool immediateDismiss) noexcept {
        if (demo || headless) return;
        const ULONGLONG now = GetTickCount64();
        constexpr ULONGLONG RecentDismissWindowMs = 100;
        const bool recentlyDismissed = lastUiDismissTick != 0 && (now - lastUiDismissTick) < RecentDismissWindowMs;
        if (!immediateDismiss && !recentlyDismissed) {
            // Обычное нажатие горячей клавиши: окон Sparkshot давно нет на экране, задержка 0 мс.
            return;
        }
        GdiFlush();
        const DWORD minClearMs = SlowestMonitorClearMs();
        const ULONGLONG originTick = immediateDismiss ? now : lastUiDismissTick;
        const UINT64 originFrame = immediateDismiss ? CurrentDwmFrame() : lastUiDismissDwmFrame;
        UINT64 lastSeenFrame = originFrame;
        int vblankTransitions = 0;
        const ULONGLONG deadline = GetTickCount64() + 70;
        for (int flush = 0; flush < 12; ++flush) {
            const HRESULT hr = DwmFlush();
            const ULONGLONG curTick = GetTickCount64();
            const UINT64 curFrame = CurrentDwmFrame();
            if (curFrame != 0 && curFrame != lastSeenFrame) {
                ++vblankTransitions;
                lastSeenFrame = curFrame;
            }
            const bool framesOk = originFrame == 0 || curFrame == 0 || vblankTransitions >= 2;
            const bool timeOk = (curTick - originTick) >= minClearMs;
            if (framesOk && timeOk) break;
            if (curTick >= deadline) break;
            if (FAILED(hr)) {
                const DWORD remain = (curTick - originTick) < minClearMs
                    ? static_cast<DWORD>(minClearMs - (curTick - originTick))
                    : 0u;
                if (remain > 0) Sleep(std::min<DWORD>(remain, 55u));
                break;
            }
        }
    }

    void DrainStaleHotkeys() noexcept {
        if (!window) return;
        MSG stale{};
        while (PeekMessageW(&stale, window, WM_HOTKEY, WM_HOTKEY, PM_REMOVE)) {}
    }

    void RequestFrame(bool sceneChanged = true, const RECT* virtualDirty = nullptr) {
        if (!CanRender()) return;
        const bool hadPending = AnyFramePending();
        bool anyMarked = false;
        for (auto& s : surfaces) {
            if (virtualDirty) {
                const RECT hit = ToLocalClipped(s, *virtualDirty);
                if (IsRectEmpty(&hit)) continue;
                if (sceneChanged) UnionRect(&s.pendingSceneDirty, &s.pendingSceneDirty, &hit);
            } else if (sceneChanged) {
                s.sceneDirty = true;
            }
            s.framePending = true;
            anyMarked = true;
        }
        if (anyMarked && !hadPending) WakeMessageLoop();
    }

    void RequestDragFrames() {
        if (!IsEditing()) return;
        const bool hadPending = AnyFramePending();
        const RECT nextVirtual = SelectionPaintBounds();
        bool anyMarked = false;
        for (auto& s : surfaces) {
            const RECT curLocal = ToLocalClipped(s, nextVirtual);
            RECT localDirty{};
            UnionRect(&localDirty, &s.previousFrameBounds, &curLocal);
            if (!s.surface.FullPresented() || !IsRectEmpty(&localDirty)) {
                s.sceneDirty = true;
                s.framePending = true;
                anyMarked = true;
            }
        }
        if (anyMarked && !hadPending) WakeMessageLoop();
    }

    void RequestBrushFrames() {
        if (!IsEditing()) return;
        const D2D1_RECT_F strokeDirty = liveStroke.Dirty();
        RECT virtualStroke{};
        const bool hasStroke = strokeDirty.left < strokeDirty.right && strokeDirty.top < strokeDirty.bottom;
        if (hasStroke) {
            virtualStroke = {
                std::clamp(static_cast<int>(std::floor(strokeDirty.left)) - 2, 0, image.width),
                std::clamp(static_cast<int>(std::floor(strokeDirty.top)) - 2, 0, image.height),
                std::clamp(static_cast<int>(std::ceil(strokeDirty.right)) + 2, 0, image.width),
                std::clamp(static_cast<int>(std::ceil(strokeDirty.bottom)) + 2, 0, image.height)
            };
            liveStroke.ClearDirty();
        }
        const RECT overlayVirtual = OverlayBounds();
        const bool hadPending = AnyFramePending();
        bool anyMarked = false;
        for (auto& s : surfaces) {
            if (hasStroke) {
                const RECT strokeLocal = ToLocalClipped(s, virtualStroke);
                if (!IsRectEmpty(&strokeLocal)) UnionRect(&s.pendingDrawDirty, &s.pendingDrawDirty, &strokeLocal);
            }
            const RECT curOverlay = ToLocalClipped(s, overlayVirtual);
            RECT localDirty{};
            UnionRect(&localDirty, &s.previousOverlay, &curOverlay);
            UnionRect(&localDirty, &localDirty, &s.pendingDrawDirty);
            if (!s.surface.FullPresented() || !IsRectEmpty(&localDirty)) {
                s.framePending = true;
                anyMarked = true;
            }
        }
        if (anyMarked && !hadPending) WakeMessageLoop();
    }

    void RequestOverlayFrames() {
        if (!IsEditing()) return;
        const bool hadPending = AnyFramePending();
        const RECT overlayVirtual = OverlayBounds();
        bool anyMarked = false;
        for (auto& s : surfaces) {
            const RECT curLocal = ToLocalClipped(s, overlayVirtual);
            RECT localDirty{};
            UnionRect(&localDirty, &s.previousOverlay, &curLocal);
            if (!IsRectEmpty(&localDirty)) {
                s.framePending = true;
                anyMarked = true;
            }
        }
        if (anyMarked && !hadPending) WakeMessageLoop();
    }

    void ReleaseSurfaceRenderResources() noexcept {
        ID2D1DeviceContext* ctx = renderer.Context();
        IDCompositionDevice* dcomp = renderer.DComp();
        for (auto& s : surfaces) {
            s.annotationBitmap.Reset();
            s.annotationTarget.Reset();
            s.background.Reset();
            s.gpuTexture.Reset();
            s.surface.Release(ctx, dcomp);
            s.annotationsDirty = true;
            s.cachedExcludedObject = -2;
            s.sceneDirty = true;
            s.framePending = false;
            s.slotReady = false;
            s.previousOverlay = {};
            s.previousHoverBounds = {};
            s.previousFrameBounds = {};
            s.pendingDrawDirty = {};
            s.pendingSceneDirty = {};
        }
        ResetPickerCache();
        pixelateCache.clear();
    }

    void DropRenderResources(bool resetDevice = false) noexcept {
        colorFieldBitmap.Reset();
        brightnessBitmap.Reset();
        liveInk.Reset();
        inkStyle.Reset();
        toolsCacheBitmap.Reset();
        actionsCacheBitmap.Reset();
        pixelateConvolveX.Reset();
        pixelateConvolveY.Reset();
        pixelateUnpremul.Reset();
        pixelateCache.clear();
        toolsCacheValid = false;
        actionsCacheValid = false;
        brush.Reset();
        ReleaseSurfaceRenderResources();
        if (resetDevice) renderer.Reset();
        else renderer.Trim();
    }

    void DestroySecondarySurfaces() noexcept {
        for (auto& s : surfaces) {
            if (s.ownsWindow && s.hwnd) {
                DestroyWindow(s.hwnd);
                s.hwnd = nullptr;
            }
        }
        surfaces.clear();
        hoverSurfaceHwnd = nullptr;
    }

    void ReleaseCaptureSafe() noexcept {
        if (captureHwnd && GetCapture() == captureHwnd) ReleaseCapture();
        captureHwnd = nullptr;
    }

    std::wstring ErrorText(const std::exception& error) const {
        if (const auto* localizedError = dynamic_cast<const LocalizedError*>(&error))
            return std::wstring(Text(localizedError->Id())) + localizedError->Detail();
        const char* description = error.what();
        int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, description, -1, nullptr, 0);
        UINT codePage = CP_UTF8;
        if (length == 0) {
            codePage = CP_ACP;
            length = MultiByteToWideChar(codePage, 0, description, -1, nullptr, 0);
        }
        std::wstring text(static_cast<size_t>(std::max(0, length)), L'\0');
        if (length > 0) {
            MultiByteToWideChar(codePage, 0, description, -1, text.data(), length);
            if (!text.empty() && text.back() == L'\0') text.pop_back();
        }
        return std::wstring(Text(TextId::UnexpectedError)) + L": " + text;
    }

    void NotifyTrayError(const std::wstring& message) noexcept {
        if (headless || !window || message.empty()) return;
        NOTIFYICONDATAW icon{sizeof(icon)};
        icon.hWnd = window;
        icon.uID = 1;
        icon.uFlags = NIF_INFO;
        icon.dwInfoFlags = NIIF_ERROR;
        wcsncpy_s(icon.szInfoTitle, L"Sparkshot", _TRUNCATE);
        wcsncpy_s(icon.szInfo, message.c_str(), _TRUNCATE);
        Shell_NotifyIconW(NIM_MODIFY, &icon);
    }

    void Error(const std::exception& error) {
        if (settingsWindow && IsWindowVisible(settingsWindow)) {
            SettingsError(error);
            return;
        }
        status = ErrorText(error);
        if (headless && window) SetWindowTextW(window, status.c_str());
        if (IsEditing() && !surfaces.empty() && (headless || IsWindowVisible(OverlayWindow()))) RequestFrame();
        else NotifyTrayError(status);
    }

    void SafeError(const std::exception& error) noexcept {
        try { Error(error); } catch (...) {}
    }

    void SafeUnknownError() noexcept {
        try {
            status = Text(TextId::UnexpectedError);
            if (settingsWindow && IsWindowVisible(settingsWindow)) {
                settingsStatus = status;
                RefreshSettings();
            } else if (IsEditing() && !surfaces.empty() && (headless || IsWindowVisible(OverlayWindow()))) {
                RequestFrame();
            } else {
                NotifyTrayError(status);
            }
        } catch (...) {}
    }

    void LoadSettings() {
        std::wstring exe(32768, L'\0');
        const DWORD length = GetModuleFileNameW(headless ? instance : nullptr, exe.data(), static_cast<DWORD>(exe.size()));
        if (!length || length >= exe.size()) throw LocalizedError(TextId::ErrorCouldNotFindThePathToSparkshotExe);
        exe.resize(length);
        executable = exe;
        base = executable.parent_path();
        settingsFile = ResolveSettingsPath(base, demo || headless);
        const auto ini = ReadSettingsIni(settingsFile);
        const auto getIni = [&](const wchar_t* key) -> std::wstring {
            const auto it = ini.find(key);
            return it == ini.end() ? std::wstring{} : it->second;
        };
        language = ChooseLanguage(getIni(L"language"), PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_RUSSIAN ? L"ru" : L"en");
        LoadLanguage();
        if (headless) {
            folder = base / L"test-output";
            return;
        }
        if (const auto storedFolder = getIni(L"savefolder"); !storedFolder.empty()) {
            folder = storedFolder;
            if (folder.is_relative()) folder = base / folder;
        }
        if (folder.empty()) folder = DefaultScreenshotsFolder(base);

        const auto storedKeyStr = getIni(L"capturekey");
        const auto storedModsStr = getIni(L"capturemodifiers");
        if (!storedKeyStr.empty()) {
            wchar_t* endKey{};
            const unsigned long parsedKey = wcstoul(storedKeyStr.c_str(), &endKey, 10);
            unsigned long parsedMods = MOD_CONTROL | MOD_ALT;
            if (!storedModsStr.empty()) {
                wchar_t* endMods{};
                const unsigned long m = wcstoul(storedModsStr.c_str(), &endMods, 10);
                if (endMods && *endMods == L'\0') parsedMods = m;
            }
            if (endKey && *endKey == L'\0' && IsValidGlobalHotkey(static_cast<UINT>(parsedKey), static_cast<UINT>(parsedMods))) {
                captureKey = static_cast<UINT>(parsedKey);
                captureModifiers = static_cast<UINT>(parsedMods);
            }
        }
        const std::wstring stored = getIni(L"customcolors");
        size_t start = 0, slot = 0;
        // Пустые поля сохраняют позиции слотов; старый непрерывный список читается без миграции.
        while (start < stored.size() && slot < customColors.size()) {
            const auto end = stored.find(L',', start);
            const auto item = stored.substr(start, end == std::wstring::npos ? end : end - start);
            bool valid = item.size() == 6;
            for (auto c : item) if (!iswxdigit(c)) valid = false;
            if (valid) customColors[slot] = static_cast<unsigned>(wcstoul(item.c_str(), nullptr, 16));
            ++slot;
            if (end == std::wstring::npos) break;
            start = end + 1;
        }
    }

    std::wstring StartupLine() const { return L"\"" + executable.wstring() + L"\" --autostart"; }

    void ReadStartup() {
        const auto startupStatus = ReadStartupStatus(StartupLine());
        startupCommand = startupStatus.command;
        startupHere = startupStatus.enabledHere;
    }

    void SetStartup(bool enabled) {
        WriteStartupStatus(StartupLine(), enabled);
        ReadStartup();
        settingsStatus = enabled ? Text(TextId::StartupEnabledForThisCopyOfSparkshot) : Text(TextId::StartupDisabled);
        RefreshSettings();
    }

    std::wstring HotkeyName() const { return FormatHotkeyName(captureKey, captureModifiers); }

    void AddTrayIcon() noexcept {
        if (headless || !window) return;
        if (!trayIcon) {
            if (FAILED(LoadIconMetric(instance, MAKEINTRESOURCEW(101), LIM_SMALL, &trayIcon)) || !trayIcon) {
                trayIcon = static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(101), IMAGE_ICON,
                    GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR));
            }
        }
        NOTIFYICONDATAW icon{sizeof(icon)};
        icon.hWnd = window;
        icon.uID = 1;
        icon.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
        icon.uCallbackMessage = TrayMessage;
        icon.hIcon = trayIcon ? trayIcon : LoadIconW(instance, MAKEINTRESOURCEW(101));
        const auto tip = L"Sparkshot — " + HotkeyName();
        wcsncpy_s(icon.szTip, tip.c_str(), _TRUNCATE);
        for (int attempt = 0; attempt < 5; ++attempt) {
            if (Shell_NotifyIconW(NIM_ADD, &icon) || Shell_NotifyIconW(NIM_MODIFY, &icon)) {
                icon.uVersion = NOTIFYICON_VERSION_4;
                Shell_NotifyIconW(NIM_SETVERSION, &icon);
                break;
            }
            Sleep(100);
        }
    }

    void UpdateTrayTip() {
        if (headless || !window) return;
        NOTIFYICONDATAW icon{sizeof(icon)};
        icon.hWnd = window;
        icon.uID = 1;
        icon.uFlags = NIF_TIP;
        const auto tip = L"Sparkshot — " + HotkeyName();
        wcsncpy_s(icon.szTip, tip.c_str(), _TRUNCATE);
        Shell_NotifyIconW(NIM_MODIFY, &icon);
    }

    void SetHotkey(UINT key, UINT modifiers) {
        const bool wasRegistered = hotkeyAvailable;
        if (wasRegistered) UnregisterHotKey(window, 1);
        if (!RegisterHotKey(window, 1, modifiers | MOD_NOREPEAT, key)) {
            hotkeyAvailable = wasRegistered && RegisterHotKey(window, 1, captureModifiers | MOD_NOREPEAT, captureKey) != FALSE;
            settingsStatus = Text(TextId::WindowsRejectedThisShortcutItMayBeInUseOrReserve);
            RefreshSettings();
            return;
        }
        // Обе части сочетания записываются атомарно одной UTF-8 записью INI.
        try {
            if (!WriteSettingsIni(settingsFile, {
                    {L"CaptureKey", std::to_wstring(key)},
                    {L"CaptureModifiers", std::to_wstring(modifiers)}})) {
                throw LocalizedError(TextId::ErrorCouldNotSaveTheShortcutNextToTheExe);
            }
        } catch (...) {
            UnregisterHotKey(window, 1);
            hotkeyAvailable = wasRegistered && RegisterHotKey(window, 1, captureModifiers | MOD_NOREPEAT, captureKey) != FALSE;
            throw;
        }
        captureKey = key;
        captureModifiers = modifiers;
        hotkeyAvailable = true;
        settingsStatus = FormatLocalized(Text(TextId::CaptureShortcutSaved), HotkeyName());
        UpdateTrayTip();
        RefreshSettings();
    }

    void HotkeyInput(WPARAM key) {
        if (key == VK_ESCAPE) {
            choosingHotkey = false;
            settingsStatus.clear();
            RefreshSettings();
            return;
        }
        if (key == VK_CONTROL || key == VK_LCONTROL || key == VK_RCONTROL ||
            key == VK_MENU || key == VK_LMENU || key == VK_RMENU ||
            key == VK_SHIFT || key == VK_LSHIFT || key == VK_RSHIFT ||
            key == VK_LWIN || key == VK_RWIN) return;
        UINT modifiers = 0;
        if (GetKeyState(VK_CONTROL) & 0x8000) modifiers |= MOD_CONTROL;
        if (GetKeyState(VK_MENU) & 0x8000) modifiers |= MOD_ALT;
        if (GetKeyState(VK_SHIFT) & 0x8000) modifiers |= MOD_SHIFT;
        if ((GetKeyState(VK_LWIN) | GetKeyState(VK_RWIN)) & 0x8000) modifiers |= MOD_WIN;
        if (!IsValidGlobalHotkey(static_cast<UINT>(key), modifiers)) {
            settingsStatus = Text(TextId::PressAKeyOrShortcutEGPrintScreenOrCtrlAltSEscCan);
            RefreshSettings();
            return;
        }
        choosingHotkey = false;
        SetHotkey(static_cast<UINT>(key), modifiers);
    }

    void ChooseFolder(HWND owner) {
        if (folderDialogOpen) return;
        struct ThreadUiRestore {
            ~ThreadUiRestore() {
                ULONG count{};
                SetThreadPreferredUILanguages(MUI_LANGUAGE_NAME, nullptr, &count);
            }
        } uiRestore;
        ULONG count{};
        const wchar_t* preferred = language == Language::Russian ? L"ru-RU\0" : L"en-US\0";
        SetThreadPreferredUILanguages(MUI_LANGUAGE_NAME, preferred, &count);
        ComPtr<IFileDialog> dialog;
        if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog)))) return;
        DWORD options{};
        dialog->GetOptions(&options);
        dialog->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
        dialog->SetTitle(Text(TextId::FolderForScreenshotNumberPng));
        ComPtr<IShellItem> current;
        if (SUCCEEDED(SHCreateItemFromParsingName(folder.c_str(), nullptr, IID_PPV_ARGS(&current))))
            dialog->SetFolder(current.Get());
        struct FlagGuard {
            bool& flag;
            explicit FlagGuard(bool& f) : flag(f) { flag = true; }
            ~FlagGuard() { flag = false; }
        } dialogGuard(folderDialogOpen);
        const HRESULT choice = dialog->Show(owner);
        if (SUCCEEDED(choice)) {
            ComPtr<IShellItem> result;
            dialog->GetResult(&result);
            struct CoTaskMemGuard {
                PWSTR ptr{};
                ~CoTaskMemGuard() { if (ptr) CoTaskMemFree(ptr); }
            } pathGuard;
            if (result && SUCCEEDED(result->GetDisplayName(SIGDN_FILESYSPATH, &pathGuard.ptr)) && pathGuard.ptr) {
                std::filesystem::path chosen(pathGuard.ptr);
                const std::filesystem::path stored = demo
                    ? ([&] {
                          const auto relative = chosen.lexically_relative(base);
                          return !relative.empty() && *relative.begin() != L".." ? relative : chosen;
                      }())
                    : chosen;
                if (!WriteSettingsIni(settingsFile, {{L"SaveFolder", stored.wstring()}}))
                    throw LocalizedError(TextId::ErrorCouldNotSaveSettingsNextToTheExe);
                folder = std::move(chosen);
                if (owner == settingsWindow) settingsStatus = FormatLocalized(Text(TextId::SaveFolder), folder.wstring());
            }
        }
        RequestFrame();
    }

    void Hide() noexcept {
        if (state == SessionState::Closing) return;
        const bool hadSession = state != SessionState::Idle;
        const bool hadVisibleOverlay = !headless && !surfaces.empty();
        if (hadSession) Transition(SessionState::Closing);
        ClosePalette();
        CancelText();
        colorFieldBitmap.Reset();
        brightnessBitmap.Reset();
        selected = false;
        selection = {};
        originalSelection = {};
        object = -1;
        handle = -1;
        editingText = -1;
        hover = -1;
        mouseInside = false;
        hoverSurfaceHwnd = nullptr;
        wheelRemainder = 0;
        dragging = false;
        picker = false;
        snapShapes = false;
        guides = false;
        cursorApplied = false;
        lastCursor = nullptr;
        mode = Mode::None;
        ReleaseCaptureSafe();
        for (auto& s : surfaces) {
            if (s.hwnd) ShowWindow(s.hwnd, SW_HIDE);
        }
        if (window) ShowWindow(window, SW_HIDE);
        liveStroke.Reset();
        liveInk.Reset();
        preview = {};
        originalObject = {};
        DropRenderResources();
        DestroySecondarySurfaces();
        image = {};
        annotations.clear();
        undoStack.clear();
        redoStack.clear();
        deviceRecoveryCount = 0;
        lastCommitDwmFrame = 0;
        if (hadVisibleOverlay) MarkUiDismissed();
        if (hadSession) {
            DrainStaleHotkeys();
            Transition(SessionState::Idle);
        }
    }

    void SetupCaptureSurfaces() {
        DestroySecondarySurfaces();
        if (headless || demo) {
            SurfaceState s;
            s.hwnd = window;
            s.ownsWindow = false;
            s.screenX = demo ? 100 : 0;
            s.screenY = demo ? 80 : 0;
            s.offsetX = 0;
            s.offsetY = 0;
            s.width = image.width;
            s.height = image.height;
            if (headless) {
                SetWindowPos(window, nullptr, 0, 0, image.width, image.height, SWP_NOACTIVATE | SWP_NOZORDER);
            } else {
                SetWindowLongPtrW(window, GWL_STYLE, WS_POPUP | WS_CLIPCHILDREN);
                SetWindowPos(window, HWND_TOP, 100, 80, image.width, image.height, SWP_FRAMECHANGED | SWP_NOACTIVATE);
            }
            surfaces.push_back(std::move(s));
            return;
        }

        // Собираем реальные прямоугольники мониторов: каждому монитору — независимый swap chain и своя герцовка.
        struct MonitorCollector {
            RECT virtualBounds{};
            std::vector<RECT> rects;
            static BOOL CALLBACK EnumProc(HMONITOR, HDC, LPRECT rect, LPARAM data) {
                auto* self = reinterpret_cast<MonitorCollector*>(data);
                RECT clipped{};
                if (rect && IntersectRect(&clipped, rect, &self->virtualBounds) && !IsRectEmpty(&clipped)) {
                    self->rects.push_back(clipped);
                }
                return TRUE;
            }
        } collector;
        collector.virtualBounds = {image.x, image.y, image.x + image.width, image.y + image.height};
        EnumDisplayMonitors(nullptr, nullptr, MonitorCollector::EnumProc, reinterpret_cast<LPARAM>(&collector));
        if (collector.rects.empty()) collector.rects.push_back(collector.virtualBounds);

        POINT cursor{};
        GetCursorPos(&cursor);
        MONITORINFO activeInfo{sizeof(activeInfo)};
        size_t primaryIndex = 0;
        if (const HMONITOR activeMonitor = MonitorFromPoint(cursor, MONITOR_DEFAULTTONEAREST);
            activeMonitor && GetMonitorInfoW(activeMonitor, &activeInfo)) {
            for (size_t i = 0; i < collector.rects.size(); ++i) {
                if (EqualRect(&collector.rects[i], &activeInfo.rcMonitor)) {
                    primaryIndex = i;
                    break;
                }
            }
        }
        if (primaryIndex != 0) std::swap(collector.rects[0], collector.rects[primaryIndex]);

        surfaces.reserve(collector.rects.size());
        for (size_t i = 0; i < collector.rects.size(); ++i) {
            const RECT& mr = collector.rects[i];
            SurfaceState s;
            s.screenX = mr.left;
            s.screenY = mr.top;
            s.offsetX = mr.left - image.x;
            s.offsetY = mr.top - image.y;
            s.width = mr.right - mr.left;
            s.height = mr.bottom - mr.top;
            // Каждый захват создаёт свежие HWND для всех мониторов: у DWM физически нет старого кадра от прошлого снимка.
            const DWORD exStyle = i == 0 ? (WS_EX_TOPMOST | WS_EX_APPWINDOW) : (WS_EX_TOPMOST | WS_EX_TOOLWINDOW);
            const HWND owner = i == 0 ? nullptr : surfaces[0].hwnd;
            s.hwnd = CreateWindowExW(
                exStyle,
                SurfaceWindowClass, L"Sparkshot",
                WS_POPUP | WS_CLIPCHILDREN,
                s.screenX, s.screenY, s.width, s.height,
                owner, nullptr, instance, this);
            if (!s.hwnd) throw LocalizedError(TextId::ErrorCouldNotInitializeSparkshotGraphics);
            const BOOL disableTransitions = TRUE;
            DwmSetWindowAttribute(s.hwnd, DWMWA_TRANSITIONS_FORCEDISABLED, &disableTransitions, sizeof(disableTransitions));
            const UINT dpi = GetDpiForWindow(s.hwnd);
            s.uiScale = dpi ? std::clamp(static_cast<float>(dpi) / 96.0f, 1.0f, 3.0f) : 1.0f;
            s.ownsWindow = true;
            surfaces.push_back(std::move(s));
        }
    }

    void BindCapturedMonitors(std::vector<CapturedMonitor>&& capturedMonitors) {
        if (capturedMonitors.size() != surfaces.size()) {
            throw LocalizedError(TextId::ErrorCouldNotCaptureTheDesktop);
        }
        for (auto& cm : capturedMonitors) {
            bool matched = false;
            for (auto& s : surfaces) {
                if (s.gpuTexture) continue;
                if (s.screenX == cm.screenRect.left && s.screenY == cm.screenRect.top &&
                    s.width == cm.width && s.height == cm.height) {
                    if (!cm.texture || !cm.bitmap) {
                        throw LocalizedError(TextId::ErrorCouldNotCaptureTheDesktop);
                    }
                    s.offsetX = cm.offsetX;
                    s.offsetY = cm.offsetY;
                    s.gpuTexture = std::move(cm.texture);
                    s.background = std::move(cm.bitmap);
                    matched = true;
                    break;
                }
            }
            if (!matched) throw LocalizedError(TextId::ErrorCouldNotCaptureTheDesktop);
        }
    }

    void Capture(bool fromTray = false, bool menuJustClosed = false) {
        if (folderDialogOpen) return;
        if (menuTracking) {
            if (state == SessionState::Idle) {
                captureAfterMenu = true;
                EndMenu();
            }
            return;
        }
        if (state != SessionState::Idle) return;

        const bool settingsVisible = settingsWindow && IsWindowVisible(settingsWindow);
        const bool returning = !fromTray && (settingsVisible || restoreSettings);
        if (!Transition(SessionState::Capturing)) return;

        try {
            if (settingsVisible) {
                // Скрываем окно настроек без анимации DWM до снятия экрана, чтобы Sparkshot не снимал сам себя.
                const BOOL disableTransitions = TRUE;
                DwmSetWindowAttribute(settingsWindow, DWMWA_TRANSITIONS_FORCEDISABLED, &disableTransitions, sizeof(disableTransitions));
                ShowWindow(settingsWindow, SW_HIDE);
                MarkUiDismissed();
            }
            WaitForDesktopClear(settingsVisible || menuJustClosed);

            CaptureSession captureSession;
            if (demo) {
                auto captured = DemoImage();
                if (headless && command.find(L"--vary-demo") != std::wstring::npos && ++demoGeneration % 2 == 0) {
                    // Разные изображения и размеры только для изолированной проверки смены снимка.
                    constexpr int width = 1000, height = 700;
                    std::vector<std::uint32_t> pixels(static_cast<size_t>(width) * height);
                    for (int y = 0; y < height; ++y) {
                        for (int x = 0; x < width; ++x) {
                            const auto pixel = captured.pixels[static_cast<size_t>(y) * captured.width + x];
                            pixels[static_cast<size_t>(y) * width + x] =
                                (pixel & 0xff00ff00) | ((pixel & 0xff) << 16) | ((pixel >> 16) & 0xff);
                        }
                    }
                    captured.width = width;
                    captured.height = height;
                    captured.pixels = std::move(pixels);
                }
                image = std::move(captured);
            } else {
                // Вооружаем DuplicateOutput1 до создания свежих окон оверлея, перекрывая ожидание кадра 0.
                EnsureSharedResources();
                captureSession.Arm(renderer.Device(), UseSoftwareRenderer());
                const RECT vb = captureSession.VirtualBounds();
                const int vw = vb.right - vb.left;
                const int vh = vb.bottom - vb.top;
                if (vw <= 0 || vh <= 0) throw LocalizedError(TextId::ErrorCouldNotCaptureTheDesktop);
                image = {vb.left, vb.top, vw, vh, {}};
            }

            restoreSettings = returning;
            selected = false;
            selection = {};
            originalSelection = {};
            annotations.clear();
            undoStack.clear();
            redoStack.clear();
            mode = Mode::None;
            status.clear();
            ResetPickerCache();
            pixelateCache.clear();
            SelectTool(Tool::Select);

            SetupCaptureSurfaces();
            if (demo) {
                EnsureSharedResources();
                if (surfaces.empty()) throw LocalizedError(TextId::ErrorCouldNotPrepareTheImage);
                auto cm = CaptureSession::CreateFromImage(renderer.Device(), renderer.Context(), image);
                surfaces[0].gpuTexture = std::move(cm.texture);
                surfaces[0].background = std::move(cm.bitmap);
            } else {
                BindCapturedMonitors(
                    captureSession.AcquireAndFinish(renderer.Device(), renderer.Immediate(), renderer.Context()));
            }
            guides = (GetKeyState(VK_TAB) & 0x8000) != 0;
            if (!hotkeyAvailable)
                status = FormatLocalized(Text(TextId::IsInUseCaptureIsAvailableFromTheSparkshotTrayIco), HotkeyName());
            // Пока первый кадр не отправлен на каждый монитор, окна остаются скрытыми.
            RequestFrame(true);
            EnsurePendingSurfaceResources();
            for (auto& s : surfaces) {
                if (s.surface.Valid() && !s.slotReady) {
                    if (s.surface.IsOffscreen()) {
                        s.slotReady = WaitForSingleObject(s.surface.FrameReady(), 0) == WAIT_OBJECT_0;
                    } else {
                        s.slotReady = true;
                    }
                }
            }
            PaintReadySurfaces(true);
            if (state != SessionState::Capturing) return;
            Transition(SessionState::Editing);
            if (!headless) {
                for (const auto& s : surfaces) {
                    if (s.hwnd) ShowWindow(s.hwnd, SW_SHOWNOACTIVATE);
                }
                const HWND primaryHwnd = OverlayWindow();
                SetForegroundWindow(primaryHwnd);
                SetFocus(primaryHwnd);
                RefreshCursor(true);
            }
        } catch (...) {
            Hide();
            if (returning && settingsWindow) {
                restoreSettings = false;
                const BOOL disableTransitions = FALSE;
                DwmSetWindowAttribute(settingsWindow, DWMWA_TRANSITIONS_FORCEDISABLED, &disableTransitions, sizeof(disableTransitions));
                ShowWindow(settingsWindow, SW_SHOW);
                SetForegroundWindow(settingsWindow);
            }
            throw;
        }
    }

    void FinishCapture() {
        if (state == SessionState::Idle || state == SessionState::Closing) return;
        Hide();
        if (restoreSettings) {
            restoreSettings = false;
            ShowSettings();
        }
    }

    bool UseSoftwareRenderer() const noexcept {
        return forceSoftware || (headless && command.find(L"--warp") != std::wstring::npos);
    }

    void EnsureSharedResources() {
        if (renderer.Device() && FAILED(renderer.Device()->GetDeviceRemovedReason())) {
            DropRenderResources(true);
        }
        renderer.Initialize(factory.Get(), UseSoftwareRenderer());
        ID2D1DeviceContext* ctx = renderer.Context();
        if (!ctx) throw LocalizedError(TextId::ErrorCouldNotInitializeSparkshotGraphics);
        if (!brush) {
            if (FAILED(ctx->CreateSolidColorBrush(D2D1::ColorF(0xffffff), &brush)) || !brush)
                throw LocalizedError(TextId::ErrorCouldNotInitializeSparkshotGraphics);
        }
        if (!inkStyle) {
            ComPtr<ID2D1DeviceContext2> ctx2;
            const D2D1_INK_STYLE_PROPERTIES props{D2D1_INK_NIB_SHAPE_ROUND, D2D1::Matrix3x2F::Identity()};
            if (FAILED(ctx->QueryInterface(IID_PPV_ARGS(&ctx2))) || !ctx2 ||
                FAILED(ctx2->CreateInkStyle(&props, &inkStyle)) || !inkStyle) {
                throw LocalizedError(TextId::ErrorCouldNotInitializeSparkshotGraphics);
            }
        }
    }

    bool EnsureSurfaceResources(SurfaceState& s) {
        if (!s.hwnd || !HasCapture()) return false;
        if (!headless && IsIconic(s.hwnd)) return false;
        RECT r{};
        GetClientRect(s.hwnd, &r);
        if (r.right <= 0 || r.bottom <= 0) return false;

        EnsureSharedResources();
        const UINT32 maxDim = renderer.MaximumBitmapSize();
        const UINT32 needDim = static_cast<UINT32>(std::max<LONG>({r.right, r.bottom, s.width, s.height}));
        if (maxDim > 0 && needDim > maxDim && renderer.Hardware() && !forceSoftware) {
            if (image.pixels.empty()) {
                throw LocalizedError(TextId::ErrorCouldNotInitializeSparkshotGraphics);
            }
            forceSoftware = true;
            DropRenderResources(true);
            EnsureSharedResources();
        }

        if (s.gpuTexture) {
            ComPtr<ID3D11Device> texDevice;
            s.gpuTexture->GetDevice(&texDevice);
            if (texDevice.Get() != renderer.Device()) {
                s.background.Reset();
                s.gpuTexture.Reset();
            }
        }

        if (!s.surface.Valid() || s.surface.Width() != static_cast<UINT>(r.right) || s.surface.Height() != static_cast<UINT>(r.bottom)) {
            s.annotationBitmap.Reset();
            s.annotationTarget.Reset();
            s.surface.Release(renderer.Context());
            s.surface = renderer.CreateSurface(factory.Get(), s.hwnd, static_cast<UINT>(r.right), static_cast<UINT>(r.bottom), headless, UseSoftwareRenderer());
            s.slotReady = WaitForSingleObject(s.surface.FrameReady(), 0) == WAIT_OBJECT_0;
            s.annotationsDirty = true;
            s.sceneDirty = true;
            s.previousOverlay = {};
            s.previousHoverBounds = {};
            s.previousFrameBounds = {};
            s.pendingDrawDirty = {};
            s.pendingSceneDirty = {};
        }

        if (!s.gpuTexture || !s.background) {
            if (s.offsetX < 0 || s.offsetY < 0 || s.width <= 0 || s.height <= 0 ||
                s.offsetX + s.width > image.width || s.offsetY + s.height > image.height) {
                throw LocalizedError(TextId::ErrorCouldNotInitializeSparkshotGraphics);
            }
            if (s.gpuTexture && !s.background) {
                ComPtr<IDXGISurface> dxgiSurface;
                const auto props = D2D1::BitmapProperties1(
                    D2D1_BITMAP_OPTIONS_NONE,
                    D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE),
                    96.0f, 96.0f);
                if (FAILED(s.gpuTexture.As(&dxgiSurface)) ||
                    FAILED(renderer.Context()->CreateBitmapFromDxgiSurface(dxgiSurface.Get(), &props, &s.background)) ||
                    !s.background) {
                    throw LocalizedError(TextId::ErrorCouldNotInitializeSparkshotGraphics);
                }
            } else if (!image.pixels.empty() &&
                       s.offsetX == 0 && s.offsetY == 0 &&
                       s.width == image.width && s.height == image.height) {
                auto cm = CaptureSession::CreateFromImage(renderer.Device(), renderer.Context(), image);
                s.gpuTexture = std::move(cm.texture);
                s.background = std::move(cm.bitmap);
            } else {
                throw LocalizedError(TextId::ErrorCouldNotInitializeSparkshotGraphics);
            }
        }
        return true;
    }

    void EnsurePendingSurfaceResources() {
        for (auto& s : surfaces) {
            if (s.framePending) EnsureSurfaceResources(s);
        }
    }

    static void SetColor(ID2D1SolidColorBrush* paint, unsigned rgb, float alpha = 1) {
        paint->SetColor(D2D1::ColorF(rgb, alpha));
    }

    void Label(ID2D1RenderTarget* canvas, ID2D1SolidColorBrush* paint, std::wstring_view label, D2D1_RECT_F r, unsigned rgb = 0xebebe8, bool compact = false) const {
        SetColor(paint, rgb);
        canvas->DrawTextW(label.data(), static_cast<UINT32>(label.size()), compact ? smallFont.Get() : font.Get(), r, paint, D2D1_DRAW_TEXT_OPTIONS_CLIP);
    }

    size_t UndoMemoryBytes() const noexcept {
        std::unordered_set<const void*> seen;
        size_t total = 0;
        const auto scan = [&](const Snapshot& snap) {
            for (const auto& ann : snap) {
                if (!ann) continue;
                if (ann->fill && seen.insert(ann->fill.get()).second) total += ann->fill->mask.size();
                if (ann->stroke && seen.insert(ann->stroke.get()).second) total += ann->stroke->segments.size() * sizeof(D2D1_INK_BEZIER_SEGMENT);
            }
        };
        for (const auto& s : undoStack) scan(s);
        for (const auto& s : redoStack) scan(s);
        scan(annotations);
        return total;
    }

    void Remember() {
        constexpr size_t MaxUndoBytes = 128u * 1024u * 1024u;
        undoStack.push_back(annotations);
        redoStack.clear();
        while (undoStack.size() > 128 || (undoStack.size() > 8 && UndoMemoryBytes() > MaxUndoBytes)) {
            undoStack.erase(undoStack.begin());
        }
        MarkAnnotationsDirty();
    }
    void Append(Annotation annotation) {
        Remember();
        annotations.push_back(std::make_shared<const Annotation>(std::move(annotation)));
    }
    void Undo() {
        if (undoStack.empty() || dragging) return;
        if (edit) CommitText();
        if (undoStack.empty()) return;
        redoStack.push_back(annotations);
        annotations = std::move(undoStack.back());
        undoStack.pop_back();
        MarkAnnotationsDirty();
        RequestFrame();
    }
    void Redo() {
        if (redoStack.empty() || dragging) return;
        if (edit) CommitText();
        if (redoStack.empty()) return;
        undoStack.push_back(annotations);
        annotations = std::move(redoStack.back());
        redoStack.pop_back();
        MarkAnnotationsDirty();
        RequestFrame();
    }

    void Icon(ID2D1RenderTarget* canvas, ID2D1SolidColorBrush* paint, ui::Icon icon, D2D1_RECT_F area, unsigned rgb = 0xebebe8) {
        SetColor(paint, rgb);
        ui::DrawIcon(canvas, paint, iconCache, icon, area);
    }

    void Panel(ID2D1RenderTarget* canvas, ID2D1SolidColorBrush* paint, D2D1_RECT_F r) const {
        SetColor(paint, 0x000000, 0.22f);
        auto shadow = r;
        shadow.left -= 3;
        shadow.right += 3;
        shadow.top += 3;
        shadow.bottom += 7;
        canvas->FillRoundedRectangle(D2D1::RoundedRect(shadow, 12, 12), paint);
        SetColor(paint, 0x1c1c1c);
        canvas->FillRoundedRectangle(D2D1::RoundedRect(r, 10, 10), paint);
        SetColor(paint, 0x3b3b3b);
        canvas->DrawRoundedRectangle(D2D1::RoundedRect(r, 10, 10), paint, 1);
    }

    void Button(ID2D1RenderTarget* canvas, ID2D1SolidColorBrush* paint, D2D1_RECT_F r, bool on = false, bool enabled = true, bool hovered = false) const {
        if (on) {
            SetColor(paint, 0xdcdcd5);
            canvas->FillRoundedRectangle(D2D1::RoundedRect(r, 3, 3), paint);
        } else if (enabled && hovered) {
            SetColor(paint, 0x333333);
            canvas->FillRoundedRectangle(D2D1::RoundedRect(r, 6, 6), paint);
        }
    }

    bool ToolsVisible() const { return selected && mode != Mode::Creating; }
    float ToolStep() const {
        const RECT mon = MonitorBoundsFor(selection);
        const float sc = UiScaleFor(selection);
        const float monHeight = static_cast<float>(mon.bottom - mon.top) / sc;
        return std::clamp((monHeight - 128.0f) / ToolCount, 22.0f, 32.0f);
    }
    D2D1_RECT_F ToolButton(int index) const {
        const auto r = Tools();
        const float sc = UiScaleFor(selection);
        const float step = ToolStep();
        const float y = r.top + (6.0f + index * step) * sc;
        return D2D1::RectF(r.left + 6.0f * sc, y, r.right - 6.0f * sc, y + (step - 2.0f) * sc);
    }
    D2D1_RECT_F UndoButton(bool redo) const {
        const auto r = Tools();
        const float sc = UiScaleFor(selection);
        const float y = r.top + (ToolCount * ToolStep() + 14.0f + (redo ? 30.0f : 0.0f)) * sc;
        return D2D1::RectF(r.left + 6.0f * sc, y, r.right - 6.0f * sc, y + 28.0f * sc);
    }
    D2D1_RECT_F ColorButton() const {
        const auto r = Tools();
        const float sc = UiScaleFor(selection);
        return D2D1::RectF(r.left + 6.0f * sc, r.bottom - 36.0f * sc, r.right - 6.0f * sc, r.bottom - 6.0f * sc);
    }
    std::array<D2D1_RECT_F, 4> ActionButtons() const {
        const auto actions = Actions();
        const float sc = UiScaleFor(selection);
        return {
            D2D1::RectF(actions.left + 5.0f * sc, actions.top + 5.0f * sc, actions.left + 140.0f * sc, actions.bottom - 5.0f * sc),
            D2D1::RectF(actions.left + 142.0f * sc, actions.top + 5.0f * sc, actions.left + 278.0f * sc, actions.bottom - 5.0f * sc),
            D2D1::RectF(actions.left + 280.0f * sc, actions.top + 5.0f * sc, actions.left + 380.0f * sc, actions.bottom - 5.0f * sc),
            D2D1::RectF(actions.left + 385.0f * sc, actions.top + 5.0f * sc, actions.right - 5.0f * sc, actions.bottom - 5.0f * sc)
        };
    }
    int ActionAt(D2D1_POINT_2F point) const {
        const auto buttons = ActionButtons();
        for (int i = 0; i < 4; ++i) if (Inside(buttons[i], point)) return i;
        return -1;
    }
    int HoverAt(D2D1_POINT_2F point) const {
        if (dragging || palette || !mouseInside) return -1;
        if (Inside(CloseButton(), point)) return ToolCount + 7;
        if (!ToolsVisible()) return -1;
        if (Inside(Actions(), point)) {
            const int action = ActionAt(point);
            return action < 0 ? -1 : ToolCount + 3 + action;
        }
        if (!Inside(Tools(), point)) return -1;
        for (int i = 0; i < ToolCount; ++i) if (Inside(ToolButton(i), point)) return i;
        if (Inside(UndoButton(false), point)) return ToolCount;
        if (Inside(UndoButton(true), point)) return ToolCount + 1;
        if (Inside(ColorButton(), point)) return ToolCount + 2;
        return -1;
    }

    D2D1_RECT_F ToolHintBounds() const {
        const auto panel = Tools();
        const float sc = UiScaleFor(selection);
        const RECT mon = MonitorBoundsFor(panel);
        const float minX = static_cast<float>(mon.left) + 8.0f * sc;
        const float maxX = std::max(minX, static_cast<float>(mon.right) - 215.0f * sc);
        const float minY = static_cast<float>(mon.top) + 8.0f * sc;
        const float maxY = std::max(minY, static_cast<float>(mon.bottom) - 42.0f * sc);
        const float x = std::clamp(panel.left - 205.0f * sc, minX, maxX);
        const float y = std::clamp(mouse.y - 18.0f * sc, minY, maxY);
        return D2D1::RectF(x, y, x + 198.0f * sc, y + 34.0f * sc);
    }

    RECT HoverPaintBounds() const {
        if (hover < 0 || dragging || palette) return {};
        D2D1_RECT_F area{};
        float sc = UiScaleFor(selection);
        if (hover == ToolCount + 7) {
            if (mode == Mode::Creating) return {};
            area = CloseButton();
            sc = PrimaryUiScale();
        } else {
            if (!ToolsVisible()) return {};
            if (hover < ToolCount) area = ToolButton(hover);
            else if (hover <= ToolCount + 1) area = UndoButton(hover == ToolCount + 1);
            else if (hover == ToolCount + 2) area = ColorButton();
            else if (hover <= ToolCount + 6) area = ActionButtons()[hover - (ToolCount + 3)];
            else return {};
            if (hover <= ToolCount + 2) {
                const auto hint = ToolHintBounds();
                area = D2D1::RectF(
                    std::min(area.left, hint.left), std::min(area.top, hint.top),
                    std::max(area.right, hint.right), std::max(area.bottom, hint.bottom));
            }
        }
        // Запас покрывает тень всплывающей подсказки (+3/+7*sc) и сглаженные края кнопки.
        const LONG pad = static_cast<LONG>(std::ceil(10.0f * sc));
        RECT bounds{
            static_cast<LONG>(std::floor(area.left)) - pad,
            static_cast<LONG>(std::floor(area.top)) - pad,
            static_cast<LONG>(std::ceil(area.right)) + pad,
            static_cast<LONG>(std::ceil(area.bottom)) + pad
        };
        const RECT frame{0, 0, image.width, image.height};
        IntersectRect(&bounds, &bounds, &frame);
        return bounds;
    }

    void EnsurePanelCaches(ID2D1DeviceContext* ctx) {
        if (!ToolsVisible() || !ctx) return;
        const int toolsHover = (hover >= 0 && hover <= ToolCount + 2) ? hover : -1;
        const int actionsHover = (hover >= ToolCount + 3 && hover <= ToolCount + 6) ? (hover - (ToolCount + 3)) : -1;
        const float step = ToolStep();
        const float sc = UiScaleFor(selection);
        const ToolsCacheKey nextToolsKey{tool, color, palette, undoStack.empty(), redoStack.empty(), toolsHover, language, step, sc};
        const ActionsCacheKey nextActionsKey{actionsHover, language, sc};
        constexpr float padL = 4.0f, padT = 4.0f, padR = 4.0f, padB = 8.0f;

        if (!toolsCacheValid || !toolsCacheBitmap || !(nextToolsKey == toolsCacheKey)) {
            const float panelW = 48.0f;
            const float panelH = ToolCount * step + 108.0f;
            const D2D1_SIZE_F rtSize = D2D1::SizeF((panelW + padL + padR) * sc, (panelH + padT + padB) * sc);
            const D2D1_PIXEL_FORMAT rtFmt = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED);
            ComPtr<ID2D1BitmapRenderTarget> rt;
            if (SUCCEEDED(ctx->CreateCompatibleRenderTarget(&rtSize, nullptr, &rtFmt, D2D1_COMPATIBLE_RENDER_TARGET_OPTIONS_NONE, &rt))) {
                ComPtr<ID2D1SolidColorBrush> paint;
                if (SUCCEEDED(rt->CreateSolidColorBrush(D2D1::ColorF(0xffffff), &paint))) {
                    rt->BeginDraw();
                    rt->SetTransform(D2D1::Matrix3x2F::Scale(sc, sc));
                    rt->Clear(D2D1::ColorF(0, 0.0f));
                    const D2D1_RECT_F panel = D2D1::RectF(padL, padT, padL + panelW, padT + panelH);
                    Panel(rt.Get(), paint.Get(), panel);
                    for (int i = 0; i < ToolCount; ++i) {
                        const float y = panel.top + 6 + i * step;
                        const auto r = D2D1::RectF(panel.left + 6, y, panel.right - 6, y + step - 2);
                        const bool on = static_cast<int>(tool) == i;
                        Button(rt.Get(), paint.Get(), r, on, true, toolsHover == i);
                        Icon(rt.Get(), paint.Get(), static_cast<ui::Icon>(i),
                            D2D1::RectF(r.left + 7, r.top + 7, r.right - 7, r.bottom - 7), on ? 0x1c1c1c : 0xebebe8);
                    }
                    SetColor(paint.Get(), 0x3b3b3b);
                    rt->DrawLine(D2D1::Point2F(panel.left + 10, panel.top + ToolCount * step + 10),
                        D2D1::Point2F(panel.right - 10, panel.top + ToolCount * step + 10), paint.Get());
                    for (bool redo : {false, true}) {
                        const float y = panel.top + ToolCount * step + 14 + (redo ? 30.0f : 0.0f);
                        const auto r = D2D1::RectF(panel.left + 6, y, panel.right - 6, y + 28);
                        const bool enabled = redo ? !redoStack.empty() : !undoStack.empty();
                        Button(rt.Get(), paint.Get(), r, false, enabled, toolsHover == (redo ? ToolCount + 1 : ToolCount));
                        Icon(rt.Get(), paint.Get(), redo ? ui::Icon::Redo : ui::Icon::Undo,
                            D2D1::RectF(r.left + 8, r.top + 4, r.right - 8, r.bottom - 4), enabled ? 0xebebe8 : 0x666666);
                    }
                    const auto colors = D2D1::RectF(panel.left + 6, panel.bottom - 36, panel.right - 6, panel.bottom - 6);
                    Button(rt.Get(), paint.Get(), colors, palette, true, toolsHover == ToolCount + 2);
                    const auto center = D2D1::Point2F((colors.left + colors.right) / 2, (colors.top + colors.bottom) / 2);
                    SetColor(paint.Get(), color);
                    rt->FillEllipse(D2D1::Ellipse(center, 9, 9), paint.Get());
                    SetColor(paint.Get(), 0xacaca8);
                    rt->DrawEllipse(D2D1::Ellipse(center, 9, 9), paint.Get(), 1);
                    if (SUCCEEDED(rt->EndDraw())) {
                        toolsCacheBitmap.Reset();
                        if (SUCCEEDED(rt->GetBitmap(&toolsCacheBitmap))) {
                            toolsCacheKey = nextToolsKey;
                            toolsCacheValid = true;
                        }
                    }
                }
            }
        }

        if (!actionsCacheValid || !actionsCacheBitmap || !(nextActionsKey == actionsCacheKey)) {
            constexpr float actW = 424.0f, actH = 44.0f;
            const D2D1_SIZE_F rtSize = D2D1::SizeF((actW + padL + padR) * sc, (actH + padT + padB) * sc);
            const D2D1_PIXEL_FORMAT rtFmt = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED);
            ComPtr<ID2D1BitmapRenderTarget> rt;
            if (SUCCEEDED(ctx->CreateCompatibleRenderTarget(&rtSize, nullptr, &rtFmt, D2D1_COMPATIBLE_RENDER_TARGET_OPTIONS_NONE, &rt))) {
                ComPtr<ID2D1SolidColorBrush> paint;
                if (SUCCEEDED(rt->CreateSolidColorBrush(D2D1::ColorF(0xffffff), &paint))) {
                    rt->BeginDraw();
                    rt->SetTransform(D2D1::Matrix3x2F::Scale(sc, sc));
                    rt->Clear(D2D1::ColorF(0, 0.0f));
                    const D2D1_RECT_F actions = D2D1::RectF(padL, padT, padL + actW, padT + actH);
                    Panel(rt.Get(), paint.Get(), actions);
                    const std::array<D2D1_RECT_F, 4> buttons{
                        D2D1::RectF(actions.left + 5, actions.top + 5, actions.left + 140, actions.bottom - 5),
                        D2D1::RectF(actions.left + 142, actions.top + 5, actions.left + 278, actions.bottom - 5),
                        D2D1::RectF(actions.left + 280, actions.top + 5, actions.left + 380, actions.bottom - 5),
                        D2D1::RectF(actions.left + 385, actions.top + 5, actions.right - 5, actions.bottom - 5)
                    };
                    for (int i = 0; i < 4; ++i) Button(rt.Get(), paint.Get(), buttons[i], false, true, actionsHover == i);
                    for (int i = 0; i < 3; ++i) {
                        const auto r = buttons[i];
                        Icon(rt.Get(), paint.Get(), i == 0 ? ui::Icon::Copy : i == 1 ? ui::Icon::Save : ui::Icon::Folder,
                            D2D1::RectF(r.left + 8, r.top + 7, r.left + 28, r.bottom - 7));
                        Label(rt.Get(), paint.Get(), i == 0 ? Text(TextId::Copy) : i == 1 ? Text(TextId::Save) : Text(TextId::Folder),
                            D2D1::RectF(r.left + 37, r.top + 7, r.right, r.bottom), 0xebebe8, true);
                    }
                    const auto close = buttons[3];
                    Icon(rt.Get(), paint.Get(), ui::Icon::Close, D2D1::RectF(close.left + 7, close.top + 7, close.right - 7, close.bottom - 7));
                    if (SUCCEEDED(rt->EndDraw())) {
                        actionsCacheBitmap.Reset();
                        if (SUCCEEDED(rt->GetBitmap(&actionsCacheBitmap))) {
                            actionsCacheKey = nextActionsKey;
                            actionsCacheValid = true;
                        }
                    }
                }
            }
        }
    }

    void PaintTools(ID2D1RenderTarget* canvas, ID2D1SolidColorBrush* paint) {
        const auto panel = Tools();
        const auto actions = Actions();
        const float sc = UiScaleFor(selection);
        const float padL = 4.0f * sc, padT = 4.0f * sc, padR = 4.0f * sc, padB = 8.0f * sc;
        if (toolsCacheBitmap) {
            canvas->DrawBitmap(toolsCacheBitmap.Get(),
                D2D1::RectF(panel.left - padL, panel.top - padT, panel.right + padR, panel.bottom + padB));
        }
        if (actionsCacheBitmap) {
            canvas->DrawBitmap(actionsCacheBitmap.Get(),
                D2D1::RectF(actions.left - padL, actions.top - padT, actions.right + padR, actions.bottom + padB));
        }
        if (hover >= 0 && hover <= ToolCount + 2) {
            const auto hint = hover < ToolCount ? ToolName(hover)
                : hover == ToolCount ? Text(TextId::UndoCtrlZ)
                : hover == ToolCount + 1 ? Text(TextId::RedoCtrlY)
                : Text(TextId::Color);
            const auto hintRect = ToolHintBounds();
            const float x = hintRect.left;
            const float y = hintRect.top;
            D2D1_MATRIX_3X2_F prev{};
            canvas->GetTransform(&prev);
            canvas->SetTransform(D2D1::Matrix3x2F::Scale(sc, sc, D2D1::Point2F(x, y)) * prev);
            Panel(canvas, paint, D2D1::RectF(x, y, x + 198, y + 34));
            Label(canvas, paint, hint, D2D1::RectF(x + 10, y + 8, x + 190, y + 32), 0xebebe8, true);
            canvas->SetTransform(prev);
        }
    }

    D2D1_RECT_F ColorField() const {
        const float s = paletteScale;
        return D2D1::RectF(paletteBounds.left + 12.0f * s, paletteBounds.top + 54.0f * s,
            paletteBounds.left + 170.0f * s, paletteBounds.top + 202.0f * s);
    }
    D2D1_RECT_F BrightnessBar() const {
        const float s = paletteScale;
        return D2D1::RectF(paletteBounds.left + 186.0f * s, paletteBounds.top + 54.0f * s,
            paletteBounds.left + 202.0f * s, paletteBounds.top + 202.0f * s);
    }
    bool OnBrightness(D2D1_POINT_2F point) const { auto r = BrightnessBar(); r.left -= 6.0f * paletteScale; r.right += 6.0f * paletteScale; return Inside(r, point); }
    D2D1_RECT_F PaletteClose() const {
        const float s = paletteScale;
        return D2D1::RectF(paletteBounds.right - 28.0f * s, paletteBounds.top + 5.0f * s,
            paletteBounds.right - 6.0f * s, paletteBounds.top + 27.0f * s);
    }
    D2D1_RECT_F ColorCell(int index, bool custom = false) const {
        const float s = paletteScale;
        const float x = paletteBounds.left + (12.0f + (index % (custom ? 6 : 8)) * (custom ? 32.0f : 24.0f)) * s;
        const float y = paletteBounds.top + ((custom ? 330.0f : 214.0f) + (index / (custom ? 6 : 8)) * (custom ? 26.0f : 22.0f)) * s;
        return D2D1::RectF(x, y, x + (custom ? 26.0f : 20.0f) * s, y + (custom ? 20.0f : 18.0f) * s);
    }
    D2D1_RECT_F ColorDelete(int index) const {
        const auto r = ColorCell(index, true);
        const float s = paletteScale;
        return D2D1::RectF(r.right - 7.0f * s, r.top - 3.0f * s, r.right + 3.0f * s, r.top + 7.0f * s);
    }
    void SyncHex() {
        if (!hexEdit) return;
        wchar_t hex[8]{};
        swprintf_s(hex, L"%06X", color & 0xffffffu);
        changingHex = true;
        SetWindowTextW(hexEdit, hex);
        changingHex = false;
    }
    void ReadHex() {
        if (!hexEdit || changingHex) return;
        wchar_t hex[8]{};
        GetWindowTextW(hexEdit, hex, 8);
        if (wcslen(hex) != 6) return;
        for (int i = 0; i < 6; ++i) if (!iswxdigit(hex[i])) return;
        color = static_cast<unsigned>(wcstoul(hex, nullptr, 16)) & 0xffffffu;
        ui::RgbToHsv(color, hue, saturation, value);
        RequestFrame();
    }
    void ClosePalette() noexcept {
        if (hexEdit) {
            const HWND prev = hexEdit;
            hexEdit = nullptr;
            hexParent = nullptr;
            DestroyWindow(prev);
        }
        palette = false;
        if (paletteDrag) {
            paletteDrag = 0;
            ReleaseCaptureSafe();
        }
        if (IsEditing()) {
            RefreshCursor(true);
            RequestFrame();
        }
    }
    static LRESULT CALLBACK HexProc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam, UINT_PTR, DWORD_PTR data) {
        if (message == WM_NCDESTROY) {
            RemoveWindowSubclass(hwnd, HexProc, 1);
            return DefSubclassProc(hwnd, message, wparam, lparam);
        }
        auto* self = reinterpret_cast<Impl*>(data);
        try {
            if ((message == WM_KEYDOWN || message == WM_KEYUP) && wparam == VK_TAB) { self->Modifier(wparam, message == WM_KEYDOWN); return 0; }
            if (message == WM_CHAR && wparam == VK_TAB) return 0;
            if (message == WM_KEYDOWN && (wparam == VK_ESCAPE || wparam == VK_RETURN)) { self->ReadHex(); self->ClosePalette(); SetFocus(self->OverlayWindow()); return 0; }
            if (message == WM_MOUSEWHEEL) { self->Wheel(GET_WHEEL_DELTA_WPARAM(wparam), GET_KEYSTATE_WPARAM(wparam)); self->RefreshCursor(); return 0; }
        } catch (const std::exception& error) {
            self->SafeError(error);
            return 0;
        } catch (...) {
            self->SafeUnknownError();
            return 0;
        }
        return DefSubclassProc(hwnd, message, wparam, lparam);
    }
    void OpenPalette(D2D1_POINT_2F at) {
        CommitText();
        ClosePalette();
        if (!selected) return;
        hover = -1;
        palette = true;
        ui::RgbToHsv(color, hue, saturation, value);
        const RECT mon = MonitorBoundsFor(D2D1::RectF(at.x, at.y, at.x, at.y));
        paletteScale = UiScaleFor(D2D1::RectF(at.x, at.y, at.x, at.y));
        const float s = paletteScale;
        const float minX = static_cast<float>(mon.left) + 8.0f * s;
        const float maxX = std::max(minX, static_cast<float>(mon.right) - 228.0f * s);
        const float minY = static_cast<float>(mon.top) + 8.0f * s;
        const float maxY = std::max(minY, static_cast<float>(mon.bottom) - 398.0f * s);
        const float x = std::clamp(at.x, minX, maxX);
        const float y = std::clamp(at.y, minY, maxY);
        paletteBounds = D2D1::RectF(x, y, x + 220.0f * s, y + 390.0f * s);
        const SurfaceState* ownerSurface = SurfaceForPoint(D2D1::Point2F(x, y));
        hexParent = ownerSurface && ownerSurface->hwnd ? ownerSurface->hwnd : OverlayWindow();
        const int ox = ownerSurface ? ownerSurface->offsetX : 0;
        const int oy = ownerSurface ? ownerSurface->offsetY : 0;
        hexEdit = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL,
            static_cast<int>(std::lround(x + 31.0f * s)) - ox,
            static_cast<int>(std::lround(y + 283.0f * s)) - oy,
            static_cast<int>(std::lround(76.0f * s)),
            static_cast<int>(std::lround(22.0f * s)), hexParent, nullptr, instance, nullptr);
        if (hexEdit) {
            HFONT editFont = inputFont;
            if (s != 1.0f) {
                if (HFONT scaled = CreateFontW(-static_cast<int>(std::lround(16.0f * s)), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI")) {
                    if (hexInputFont) DeleteObject(hexInputFont);
                    hexInputFont = scaled;
                    editFont = hexInputFont;
                }
            }
            SendMessageW(hexEdit, WM_SETFONT, reinterpret_cast<WPARAM>(editFont), TRUE);
            SendMessageW(hexEdit, EM_SETLIMITTEXT, 6, 0);
            SetWindowSubclass(hexEdit, HexProc, 1, reinterpret_cast<DWORD_PTR>(this));
            SyncHex();
        }
        SetFocus(hexParent ? hexParent : OverlayWindow());
        RequestFrame();
    }
    void PaletteValue(D2D1_POINT_2F p) {
        if (paletteDrag == 2) {
            const auto r = BrightnessBar();
            value = 1 - std::clamp((p.y - r.top) / (r.bottom - r.top), 0.0f, 1.0f);
        } else {
            ui::ColorFieldPosition(ColorField(), p, hue, saturation);
        }
        color = ui::HsvToRgb(hue, saturation, value);
        SyncHex();
        RequestFrame();
    }
    void PaletteDown(D2D1_POINT_2F p, HWND sourceHwnd) {
        if (!Inside(paletteBounds, p)) { ClosePalette(); SetFocus(OverlayWindow()); return; }
        if (Inside(PaletteClose(), p)) { ClosePalette(); return; }
        if (Inside(ColorField(), p) || OnBrightness(p)) {
            paletteDrag = OnBrightness(p) ? 2 : 1;
            if (!headless) {
                captureHwnd = sourceHwnd ? sourceHwnd : window;
                SetCapture(captureHwnd);
            }
            PaletteValue(p);
            return;
        }
        for (int i = 0; i < 12; ++i) {
            if (customColors[i] && Inside(ColorDelete(i), p)) {
                auto colors = customColors;
                colors[i].reset();
                StoreCustomColors(std::move(colors));
                return;
            }
        }
        for (int i = 0; i < 24; ++i) {
            if (Inside(ColorCell(i), p)) {
                color = Swatches[i];
                ui::RgbToHsv(color, hue, saturation, value);
                SyncHex();
                RequestFrame();
                return;
            }
        }
        for (int i = 0; i < static_cast<int>(customColors.size()); ++i) {
            if (Inside(ColorCell(i, true), p)) {
                if (!customColors[i]) {
                    ReadHex();
                    auto colors = customColors;
                    colors[i] = color;
                    StoreCustomColors(std::move(colors));
                } else {
                    color = *customColors[i];
                    ui::RgbToHsv(color, hue, saturation, value);
                    SyncHex();
                    RequestFrame();
                }
                return;
            }
        }
    }
    void StoreCustomColors(CustomColors colors) {
        std::wstring list;
        for (size_t i = 0; i < colors.size(); ++i) {
            if (i) list += L",";
            if (colors[i]) {
                wchar_t hex[8]{};
                swprintf_s(hex, L"%06X", *colors[i] & 0xffffffu);
                list += hex;
            }
        }
        if (!WriteSettingsIni(settingsFile, {{L"CustomColors", list}}))
            throw LocalizedError(TextId::ErrorCouldNotSaveCustomColorsNextToTheExe);
        customColors = std::move(colors);
        RequestFrame();
    }
    void PreparePalette(ID2D1DeviceContext* ctx) {
        if (!palette || !ctx) return;
        const auto properties = D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96, 96);
        if (!colorFieldBitmap) {
            const auto pixels = ui::ColorFieldPixels(158, 148);
            if (FAILED(ctx->CreateBitmap(D2D1::SizeU(158, 148), pixels.data(), 158 * 4, properties, &colorFieldBitmap)))
                throw LocalizedError(TextId::ErrorCouldNotCreateTheColorField);
        }
        if (brightnessBitmap && brightnessHue == hue && brightnessSaturation == saturation) return;
        const auto pixels = ui::BrightnessPixels(16, 148, hue, saturation);
        HRESULT result = S_OK;
        if (brightnessBitmap) result = brightnessBitmap->CopyFromMemory(nullptr, pixels.data(), 16 * 4);
        else result = ctx->CreateBitmap(D2D1::SizeU(16, 148), pixels.data(), 16 * 4, properties, &brightnessBitmap);
        if (FAILED(result)) throw LocalizedError(TextId::ErrorCouldNotUpdateTheBrightnessBar);
        brightnessHue = hue;
        brightnessSaturation = saturation;
    }
    void PaintPalette(ID2D1RenderTarget* canvas, ID2D1SolidColorBrush* paint) {
        const float s = paletteScale;
        const D2D1_RECT_F r = D2D1::RectF(paletteBounds.left, paletteBounds.top, paletteBounds.left + 220.0f, paletteBounds.top + 390.0f);
        const D2D1_POINT_2F m = D2D1::Point2F(r.left + (mouse.x - r.left) / s, r.top + (mouse.y - r.top) / s);
        const auto closeBtn = D2D1::RectF(r.right - 28.0f, r.top + 5.0f, r.right - 6.0f, r.top + 27.0f);
        const auto field = D2D1::RectF(r.left + 12.0f, r.top + 54.0f, r.left + 170.0f, r.top + 202.0f);
        const auto bar = D2D1::RectF(r.left + 186.0f, r.top + 54.0f, r.left + 202.0f, r.top + 202.0f);
        const auto logicalCell = [&](int index, bool custom) {
            const float cx = r.left + 12.0f + (index % (custom ? 6 : 8)) * (custom ? 32.0f : 24.0f);
            const float cy = r.top + (custom ? 330.0f : 214.0f) + (index / (custom ? 6 : 8)) * (custom ? 26.0f : 22.0f);
            return D2D1::RectF(cx, cy, cx + (custom ? 26.0f : 20.0f), cy + (custom ? 20.0f : 18.0f));
        };
        D2D1_MATRIX_3X2_F prev{};
        canvas->GetTransform(&prev);
        canvas->SetTransform(D2D1::Matrix3x2F::Scale(s, s, D2D1::Point2F(r.left, r.top)) * prev);
        Panel(canvas, paint, r);
        Label(canvas, paint, Text(TextId::Color), D2D1::RectF(r.left + 12, r.top + 8, r.left + 110, r.top + 29), 0xebebe8, true);
        Button(canvas, paint, closeBtn, false, true, mouseInside && Inside(closeBtn, m));
        Icon(canvas, paint, ui::Icon::Close, D2D1::RectF(r.right - 24, r.top + 9, r.right - 10, r.top + 23));
        Label(canvas, paint, Text(TextId::Hue), D2D1::RectF(r.left + 12, r.top + 32, r.left + 104, r.top + 52), 0xacaca8, true);
        Label(canvas, paint, Text(TextId::Brightness), D2D1::RectF(r.left + 151, r.top + 32, r.right - 8, r.top + 52), 0xacaca8, true);
        ui::DrawColorField(canvas, paint, colorFieldBitmap.Get(), field, hue, saturation);
        if (brightnessBitmap) canvas->DrawBitmap(brightnessBitmap.Get(), bar);
        const float y = bar.top + (1 - value) * (bar.bottom - bar.top);
        SetColor(paint, 0x080d16);
        canvas->DrawLine(D2D1::Point2F(bar.left - 3, y), D2D1::Point2F(bar.right + 3, y), paint, 5);
        SetColor(paint, 0xffffff);
        canvas->DrawLine(D2D1::Point2F(bar.left - 3, y), D2D1::Point2F(bar.right + 3, y), paint, 2);
        for (int i = 0; i < 24; ++i) {
            const auto cell = logicalCell(i, false);
            SetColor(paint, Swatches[i]);
            canvas->FillRoundedRectangle(D2D1::RoundedRect(cell, 3, 3), paint);
            if (color == Swatches[i]) {
                SetColor(paint, 0xffffff);
                canvas->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cell.left - 1, cell.top - 1, cell.right + 1, cell.bottom + 1), 4, 4), paint, 1);
            }
        }
        SetColor(paint, 0x262626);
        canvas->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(r.left + 12, r.top + 280, r.left + 114, r.top + 308), 4, 4), paint);
        Label(canvas, paint, L"#", D2D1::RectF(r.left + 18, r.top + 284, r.left + 31, r.top + 306), 0xacaca8, true);
        SetColor(paint, color);
        canvas->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(r.left + 124, r.top + 280, r.right - 12, r.top + 308), 4, 4), paint);
        Label(canvas, paint, Text(TextId::CustomColors), D2D1::RectF(r.left + 12, r.top + 309, r.right - 12, r.top + 328), 0xacaca8, true);
        for (int i = 0; i < 12; ++i) {
            const auto cell = logicalCell(i, true);
            Button(canvas, paint, cell, false, true, mouseInside && Inside(cell, m));
            if (customColors[i]) {
                SetColor(paint, *customColors[i]);
                canvas->FillRoundedRectangle(D2D1::RoundedRect(cell, 3, 3), paint);
                if (color == *customColors[i]) {
                    SetColor(paint, 0xffffff);
                    canvas->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cell.left - 1, cell.top - 1, cell.right + 1, cell.bottom + 1), 4, 4), paint, 1);
                }
                const auto remove = D2D1::RectF(cell.right - 7, cell.top - 3, cell.right + 3, cell.top + 7);
                SetColor(paint, Inside(remove, m) ? 0x8b3347 : 0x262626);
                canvas->FillEllipse(D2D1::Ellipse(D2D1::Point2F((remove.left + remove.right) / 2, (remove.top + remove.bottom) / 2), 6, 6), paint);
                Icon(canvas, paint, ui::Icon::Close, D2D1::RectF(remove.left + 2, remove.top + 2, remove.right - 2, remove.bottom - 2), 0xffffff);
            } else {
                SetColor(paint, 0x3b3b3b);
                canvas->DrawRoundedRectangle(D2D1::RoundedRect(cell, 3, 3), paint, 1);
                Icon(canvas, paint, ui::Icon::Add, D2D1::RectF(cell.left + 4, cell.top + 3, cell.right - 4, cell.bottom - 3), Inside(cell, m) ? 0xebebe8 : 0x888888);
            }
        }
        canvas->SetTransform(prev);
    }

    std::array<D2D1_POINT_2F, 8> Handles() const {
        const float x = (selection.left + selection.right) / 2, y = (selection.top + selection.bottom) / 2;
        return {{{selection.left, selection.top}, {x, selection.top}, {selection.right, selection.top}, {selection.right, y},
                 {selection.right, selection.bottom}, {x, selection.bottom}, {selection.left, selection.bottom}, {selection.left, y}}};
    }
    void PaintGuides(ID2D1RenderTarget* canvas, ID2D1SolidColorBrush* paint) const {
        if (!guides) return;
        const auto handles = Handles();
        constexpr std::array<std::array<int, 2>, 4> pairs{{{1, 5}, {3, 7}, {0, 4}, {2, 6}}};
        for (int pass = 0; pass < 2; ++pass) {
            SetColor(paint, pass ? 0xe5f0ff : 0x06090f, pass ? 0.8f : 0.5f);
            for (const auto& pair : pairs) canvas->DrawLine(handles[pair[0]], handles[pair[1]], paint, pass ? 1.0f : 3.0f);
        }
    }
    D2D1_RECT_F Tools() const {
        const RECT mon = MonitorBoundsFor(selection);
        const float sc = UiScaleFor(selection);
        const float width = 48.0f * sc;
        const float height = (ToolCount * ToolStep() + 108.0f) * sc;
        float x = selection.right + 12.0f * sc;
        if (x + width > static_cast<float>(mon.right) - 8.0f * sc) x = std::max(static_cast<float>(mon.left) + 8.0f * sc, selection.left - 60.0f * sc);
        const float minY = static_cast<float>(mon.top) + 10.0f * sc;
        const float maxY = std::max(minY, static_cast<float>(mon.bottom) - height - 10.0f * sc);
        const float y = std::clamp(selection.top, minY, maxY);
        return D2D1::RectF(x, y, x + width, y + height);
    }
    D2D1_RECT_F Actions() const {
        const RECT mon = MonitorBoundsFor(selection);
        const float sc = UiScaleFor(selection);
        const float actW = 424.0f * sc, actH = 44.0f * sc, gap = 8.0f * sc;
        const float minX = static_cast<float>(mon.left) + 10.0f * sc;
        const float maxX = std::max(minX, static_cast<float>(mon.right) - (actW + 10.0f * sc));
        float x = std::clamp(selection.left, minX, maxX);
        float y = selection.bottom + 12.0f * sc;
        if (y + actH + 2.0f * sc > static_cast<float>(mon.bottom) - gap) y = std::max(static_cast<float>(mon.top) + gap, selection.top - (actH + 14.0f * sc));
        const auto tools = Tools();
        if (y < tools.bottom + gap && y + actH > tools.top - gap && x < tools.right + gap && x + actW > tools.left - gap) {
            if (tools.left >= static_cast<float>(mon.left) + actW + 18.0f * sc) x = tools.left - gap - actW;
            else if (tools.right + gap + actW <= static_cast<float>(mon.right) - 10.0f * sc) x = tools.right + gap;
            else if (tools.bottom + gap + actH <= static_cast<float>(mon.bottom) - gap) y = tools.bottom + gap;
            else if (tools.top >= static_cast<float>(mon.top) + actH + 16.0f * sc) y = tools.top - gap - actH;
        }
        return D2D1::RectF(x, y, x + actW, y + actH);
    }

    void SelectTool(Tool next) {
        toolWidths[static_cast<size_t>(tool)] = thickness;
        tool = next;
        thickness = toolWidths[static_cast<size_t>(tool)];
        if (!headless) snapShapes = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
    }

    void SyncLiveStroke(ID2D1DeviceContext* ctx) {
        if (mode != Mode::Drawing || !IsBrush(preview.tool) || !liveStroke.Active() || !ctx) return;
        ComPtr<ID2D1DeviceContext2> ctx2;
        if (FAILED(ctx->QueryInterface(IID_PPV_ARGS(&ctx2))) || !ctx2 || !liveStroke.SyncInk(ctx2.Get(), liveInk)) {
            throw LocalizedError(TextId::ErrorCouldNotUpdateTheBrushMask);
        }
    }

    void DrawLiveStroke(ID2D1RenderTarget* canvas, ID2D1SolidColorBrush* paint, ID2D1Bitmap* source, D2D1_POINT_2F sourceOrigin) const {
        if (!liveInk || !canvas) return;
        ComPtr<ID2D1DeviceContext2> ctx2;
        if (FAILED(canvas->QueryInterface(IID_PPV_ARGS(&ctx2))) || !ctx2) return;
        if (preview.tool == Tool::Eraser) {
            if (!source) return;
            ComPtr<ID2D1BitmapBrush> original;
            const auto brushProps = D2D1::BrushProperties(1.0f, D2D1::Matrix3x2F::Translation(sourceOrigin.x, sourceOrigin.y));
            if (FAILED(canvas->CreateBitmapBrush(source,
                    D2D1::BitmapBrushProperties(D2D1_EXTEND_MODE_CLAMP, D2D1_EXTEND_MODE_CLAMP, D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR),
                    brushProps, &original)) || !original) return;
            ctx2->DrawInk(liveInk.Get(), original.Get(), inkStyle.Get());
        } else {
            SetColor(paint, preview.color);
            ctx2->DrawInk(liveInk.Get(), paint, inkStyle.Get());
        }
    }

    PixelateBounds ComputePixelateBounds(const Annotation& a) const noexcept {
        if (a.points.empty()) return {};
        const auto r = Normalize(a.points.front(), a.points.back());
        const int block = std::max(2, a.pixelSize);
        const int left = std::clamp(static_cast<int>(r.left), 0, image.width);
        const int top = std::clamp(static_cast<int>(r.top), 0, image.height);
        const int right = std::clamp(static_cast<int>(std::ceil(r.right)), left, image.width);
        const int bottom = std::clamp(static_cast<int>(std::ceil(r.bottom)), top, image.height);
        const int width = right - left;
        const int height = bottom - top;
        if (width <= 0 || height <= 0) return {};
        const int cols = (width + block - 1) / block;
        const int rows = (height + block - 1) / block;
        return {left, top, right, bottom, width, height, block, cols, rows};
    }

    ID2D1Bitmap* FindPixelateBitmap(const PixelateBounds& bounds) const noexcept {
        for (const auto& entry : pixelateCache) {
            if (entry.bounds == bounds) return entry.bitmap.Get();
        }
        return nullptr;
    }

    ComPtr<ID2D1Bitmap1> BuildPixelateBitmap(ID2D1DeviceContext* ctx, const PixelateBounds& b) {
        if (!ctx || b.width <= 0 || b.height <= 0 || b.cols <= 0 || b.rows <= 0 || b.block < 2) return {};
        if (b.cols > std::numeric_limits<int>::max() / b.block ||
            b.rows > std::numeric_limits<int>::max() / b.block) {
            return {};
        }
        const int paddedW = b.cols * b.block;
        const int paddedH = b.rows * b.block;
        const UINT32 maxDim = renderer.MaximumBitmapSize();
        if (maxDim > 0 && (static_cast<UINT32>(paddedW) > maxDim || static_cast<UINT32>(paddedH) > maxDim)) {
            return {};
        }

        const RECT crop{b.left, b.top, b.right, b.bottom};
        bool anyHit = false;
        for (const auto& s : surfaces) {
            const RECT vr = s.virtualRect();
            RECT hit{};
            if (!IntersectRect(&hit, &crop, &vr)) continue;
            if (!s.background) return {};
            anyHit = true;
        }
        if (!anyHit) return {};

        // Используем FP16 для промежуточного premultiplied-усреднения, чтобы неполный угловой блок
        // (например 1×1 при block=96) не терял точность и не обнулялся в 8-битном UNORM.
        const DXGI_FORMAT workFormat = ctx->IsDxgiFormatSupported(DXGI_FORMAT_R16G16B16A16_FLOAT)
            ? DXGI_FORMAT_R16G16B16A16_FLOAT
            : DXGI_FORMAT_B8G8R8A8_UNORM;
        const auto fmtWork = D2D1::PixelFormat(workFormat, D2D1_ALPHA_MODE_PREMULTIPLIED);
        const auto fmtOut = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE);

        ComPtr<ID2D1Image> prevTarget;
        D2D1_MATRIX_3X2_F prevTransform{};
        ctx->GetTarget(&prevTarget);
        ctx->GetTransform(&prevTransform);
        struct TargetRestore {
            ID2D1DeviceContext* dc{};
            ID2D1Image* prev{};
            D2D1_MATRIX_3X2_F transform{};
            ~TargetRestore() {
                if (dc) {
                    dc->SetTransform(transform);
                    dc->SetTarget(prev);
                }
            }
        } restore{ctx, prevTarget.Get(), prevTransform};

        int curW = paddedW;
        int curH = paddedH;
        ComPtr<ID2D1Bitmap1> cur;
        if (FAILED(ctx->CreateBitmap(D2D1::SizeU(static_cast<UINT32>(curW), static_cast<UINT32>(curH)), nullptr, 0,
                D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET, fmtWork, 96, 96), &cur)) || !cur) {
            return {};
        }

        ctx->SetTarget(cur.Get());
        ctx->BeginDraw();
        ctx->SetTransform(D2D1::Matrix3x2F::Identity());
        // Внешняя область [width..paddedW, height..paddedH] остаётся прозрачной для честной нормировки краёв.
        ctx->Clear(D2D1::ColorF(0, 0.0f));
        ctx->PushAxisAlignedClip(D2D1::RectF(0.0f, 0.0f, static_cast<float>(b.width), static_cast<float>(b.height)),
            D2D1_ANTIALIAS_MODE_ALIASED);
        ctx->Clear(D2D1::ColorF(0x000000, 1.0f));
        ctx->PopAxisAlignedClip();
        for (const auto& s : surfaces) {
            const RECT vr = s.virtualRect();
            RECT hit{};
            if (!IntersectRect(&hit, &crop, &vr)) continue;
            const D2D1_RECT_F dst = D2D1::RectF(
                static_cast<float>(hit.left - b.left), static_cast<float>(hit.top - b.top),
                static_cast<float>(hit.right - b.left), static_cast<float>(hit.bottom - b.top));
            const D2D1_RECT_F src = D2D1::RectF(
                static_cast<float>(hit.left - s.offsetX), static_cast<float>(hit.top - s.offsetY),
                static_cast<float>(hit.right - s.offsetX), static_cast<float>(hit.bottom - s.offsetY));
            ctx->DrawBitmap(s.background.Get(), dst, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR, src);
        }
        if (FAILED(ctx->EndDraw())) return {};

        int rem = b.block;
        while (rem > 1 && (rem % 2) == 0) {
            const int nw = curW / 2;
            const int nh = curH / 2;
            ComPtr<ID2D1Bitmap1> nxt;
            if (FAILED(ctx->CreateBitmap(D2D1::SizeU(static_cast<UINT32>(nw), static_cast<UINT32>(nh)), nullptr, 0,
                    D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET, fmtWork, 96, 96), &nxt)) || !nxt) {
                return {};
            }
            ctx->SetTarget(nxt.Get());
            ctx->BeginDraw();
            ctx->SetTransform(D2D1::Matrix3x2F::Identity());
            ctx->Clear(D2D1::ColorF(0, 0.0f));
            ctx->DrawBitmap(cur.Get(),
                D2D1::RectF(0.0f, 0.0f, static_cast<float>(nw), static_cast<float>(nh)),
                1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR,
                D2D1::RectF(0.0f, 0.0f, static_cast<float>(curW), static_cast<float>(curH)));
            if (FAILED(ctx->EndDraw())) return {};
            cur = std::move(nxt);
            curW = nw;
            curH = nh;
            rem /= 2;
        }

        ComPtr<ID2D1Bitmap1> downscaled = cur;
        if (rem > 1) {
            if (!pixelateConvolveX && FAILED(ctx->CreateEffect(kClsidD2D1ConvolveMatrix, &pixelateConvolveX))) return {};
            if (!pixelateConvolveY && FAILED(ctx->CreateEffect(kClsidD2D1ConvolveMatrix, &pixelateConvolveY))) return {};
            struct EffectInputClear {
                ID2D1Effect* fx{};
                ~EffectInputClear() { if (fx) fx->SetInput(0, nullptr); }
            };
            const std::vector<float> kernel(static_cast<size_t>(rem), 1.0f / static_cast<float>(rem));
            const auto kernelBytes = reinterpret_cast<const BYTE*>(kernel.data());
            const auto kernelSize = static_cast<UINT32>(kernel.size() * sizeof(float));

            pixelateConvolveX->SetInput(0, cur.Get());
            EffectInputClear clearX{pixelateConvolveX.Get()};
            if (FAILED(pixelateConvolveX->SetValue(D2D1_CONVOLVEMATRIX_PROP_KERNEL_SIZE_X, static_cast<UINT32>(rem))) ||
                FAILED(pixelateConvolveX->SetValue(D2D1_CONVOLVEMATRIX_PROP_KERNEL_SIZE_Y, static_cast<UINT32>(1))) ||
                FAILED(pixelateConvolveX->SetValue(D2D1_CONVOLVEMATRIX_PROP_KERNEL_MATRIX, kernelBytes, kernelSize)) ||
                FAILED(pixelateConvolveX->SetValue(D2D1_CONVOLVEMATRIX_PROP_KERNEL_OFFSET, D2D1::Vector2F(0.0f, 0.0f))) ||
                FAILED(pixelateConvolveX->SetValue(D2D1_CONVOLVEMATRIX_PROP_BORDER_MODE, D2D1_BORDER_MODE_SOFT)) ||
                FAILED(pixelateConvolveX->SetValue(D2D1_CONVOLVEMATRIX_PROP_DIVISOR, 1.0f)) ||
                FAILED(pixelateConvolveX->SetValue(D2D1_CONVOLVEMATRIX_PROP_CLAMP_OUTPUT, TRUE))) {
                return {};
            }
            ComPtr<ID2D1Bitmap1> mid;
            if (FAILED(ctx->CreateBitmap(D2D1::SizeU(static_cast<UINT32>(b.cols), static_cast<UINT32>(curH)), nullptr, 0,
                    D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET, fmtWork, 96, 96), &mid)) || !mid) {
                return {};
            }
            ComPtr<ID2D1Image> cxImg;
            pixelateConvolveX->GetOutput(&cxImg);
            ctx->SetTarget(mid.Get());
            ctx->BeginDraw();
            ctx->SetTransform(D2D1::Matrix3x2F::Identity());
            ctx->Clear(D2D1::ColorF(0, 0.0f));
            for (int bx = 0; bx < b.cols; ++bx) {
                const float sx = static_cast<float>(bx * rem + (rem / 2));
                ctx->DrawImage(cxImg.Get(), D2D1::Point2F(static_cast<float>(bx), 0.0f),
                    D2D1::RectF(sx, 0.0f, sx + 1.0f, static_cast<float>(curH)),
                    D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR, D2D1_COMPOSITE_MODE_SOURCE_OVER);
            }
            if (FAILED(ctx->EndDraw())) return {};

            pixelateConvolveY->SetInput(0, mid.Get());
            EffectInputClear clearY{pixelateConvolveY.Get()};
            if (FAILED(pixelateConvolveY->SetValue(D2D1_CONVOLVEMATRIX_PROP_KERNEL_SIZE_X, static_cast<UINT32>(1))) ||
                FAILED(pixelateConvolveY->SetValue(D2D1_CONVOLVEMATRIX_PROP_KERNEL_SIZE_Y, static_cast<UINT32>(rem))) ||
                FAILED(pixelateConvolveY->SetValue(D2D1_CONVOLVEMATRIX_PROP_KERNEL_MATRIX, kernelBytes, kernelSize)) ||
                FAILED(pixelateConvolveY->SetValue(D2D1_CONVOLVEMATRIX_PROP_KERNEL_OFFSET, D2D1::Vector2F(0.0f, 0.0f))) ||
                FAILED(pixelateConvolveY->SetValue(D2D1_CONVOLVEMATRIX_PROP_BORDER_MODE, D2D1_BORDER_MODE_SOFT)) ||
                FAILED(pixelateConvolveY->SetValue(D2D1_CONVOLVEMATRIX_PROP_DIVISOR, 1.0f)) ||
                FAILED(pixelateConvolveY->SetValue(D2D1_CONVOLVEMATRIX_PROP_CLAMP_OUTPUT, TRUE))) {
                return {};
            }
            if (FAILED(ctx->CreateBitmap(D2D1::SizeU(static_cast<UINT32>(b.cols), static_cast<UINT32>(b.rows)), nullptr, 0,
                    D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET, fmtWork, 96, 96), &downscaled)) || !downscaled) {
                return {};
            }
            ComPtr<ID2D1Image> cyImg;
            pixelateConvolveY->GetOutput(&cyImg);
            ctx->SetTarget(downscaled.Get());
            ctx->BeginDraw();
            ctx->SetTransform(D2D1::Matrix3x2F::Identity());
            ctx->Clear(D2D1::ColorF(0, 0.0f));
            for (int by = 0; by < b.rows; ++by) {
                const float sy = static_cast<float>(by * rem + (rem / 2));
                ctx->DrawImage(cyImg.Get(), D2D1::Point2F(0.0f, static_cast<float>(by)),
                    D2D1::RectF(0.0f, sy, static_cast<float>(b.cols), sy + 1.0f),
                    D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR, D2D1_COMPOSITE_MODE_SOURCE_OVER);
            }
            if (FAILED(ctx->EndDraw())) return {};
        }

        if (!pixelateUnpremul && FAILED(ctx->CreateEffect(kClsidD2D1UnPremultiply, &pixelateUnpremul))) return {};
        pixelateUnpremul->SetInput(0, downscaled.Get());
        struct UnpremulClear {
            ID2D1Effect* fx{};
            ~UnpremulClear() { if (fx) fx->SetInput(0, nullptr); }
        } clearUp{pixelateUnpremul.Get()};
        ComPtr<ID2D1Image> upImg;
        pixelateUnpremul->GetOutput(&upImg);
        ComPtr<ID2D1Bitmap1> outBmp;
        if (FAILED(ctx->CreateBitmap(D2D1::SizeU(static_cast<UINT32>(b.cols), static_cast<UINT32>(b.rows)), nullptr, 0,
                D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET, fmtOut, 96, 96), &outBmp)) || !outBmp) {
            return {};
        }
        ctx->SetTarget(outBmp.Get());
        ctx->BeginDraw();
        ctx->SetTransform(D2D1::Matrix3x2F::Identity());
        ctx->DrawImage(upImg.Get(), D2D1::Point2F(0.0f, 0.0f),
            D2D1::RectF(0.0f, 0.0f, static_cast<float>(b.cols), static_cast<float>(b.rows)),
            D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR, D2D1_COMPOSITE_MODE_SOURCE_COPY);
        if (FAILED(ctx->EndDraw())) return {};
        return outBmp;
    }

    void PreparePixelateCaches(ID2D1DeviceContext* ctx, bool includePreview = true) {
        if (!ctx) return;
        std::vector<PixelateCacheEntry> nextCache;
        const auto ensure = [&](const Annotation& a) {
            if (a.tool != Tool::Pixelate) return;
            const auto bounds = ComputePixelateBounds(a);
            if (bounds.width <= 0 || bounds.height <= 0) return;
            for (const auto& entry : nextCache) {
                if (entry.bounds == bounds) return;
            }
            for (auto& entry : pixelateCache) {
                if (entry.bounds == bounds && entry.bitmap) {
                    nextCache.push_back(std::move(entry));
                    return;
                }
            }
            if (auto bmp = BuildPixelateBitmap(ctx, bounds)) {
                nextCache.push_back({bounds, std::move(bmp)});
            }
        };
        for (const auto& a : annotations) {
            if (a) ensure(*a);
        }
        if (includePreview && (mode == Mode::Drawing || mode == Mode::MovingObject)) {
            ensure(preview);
        }
        pixelateCache = std::move(nextCache);
    }

    void DrawAnnotation(ID2D1RenderTarget* canvas, ID2D1SolidColorBrush* paint, const Annotation& a,
                        ID2D1Bitmap* source, D2D1_POINT_2F sourceOrigin, bool allowGpuCache = true) const {
        if (a.points.empty()) return;
        SetColor(paint, a.color);
        const auto p = a.points.front(), q = a.points.back();
        const float width = a.width;
        if (IsBrush(a.tool)) {
            if (!a.stroke || !a.stroke->geometry) return;
            D2D1_MATRIX_3X2_F prevTransform{};
            canvas->GetTransform(&prevTransform);
            canvas->SetTransform(D2D1::Matrix3x2F::Translation(p.x, p.y) * prevTransform);
            if (a.tool == Tool::Eraser) {
                if (source) {
                    ComPtr<ID2D1BitmapBrush> original;
                    const auto brushProps = D2D1::BrushProperties(1.0f, D2D1::Matrix3x2F::Translation(sourceOrigin.x - p.x, sourceOrigin.y - p.y));
                    if (SUCCEEDED(canvas->CreateBitmapBrush(source,
                            D2D1::BitmapBrushProperties(D2D1_EXTEND_MODE_CLAMP, D2D1_EXTEND_MODE_CLAMP, D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR),
                            brushProps, &original)) && original) {
                        canvas->FillGeometry(a.stroke->geometry.Get(), original.Get());
                    }
                }
            } else {
                canvas->FillGeometry(a.stroke->geometry.Get(), paint);
            }
            canvas->SetTransform(prevTransform);
        } else if (a.tool == Tool::Line || a.tool == Tool::Arrow) {
            if (a.tool == Tool::Line) {
                canvas->DrawLine(p, q, paint, width, lineStyle.Get());
            } else {
                const float length = Distance(p, q);
                if (length < 0.01f) return;
                const float dx = (q.x - p.x) / length, dy = (q.y - p.y) / length;
                const float head = std::min(std::max(12.0f, width * 4), length * 0.8f), half = head * 0.4f;
                const auto headBase = D2D1::Point2F(q.x - dx * head, q.y - dy * head);
                const float shaftLen = std::max(0.0f, length - head * 0.65f);
                if (shaftLen > 0.5f) {
                    canvas->DrawLine(p, D2D1::Point2F(p.x + dx * shaftLen, p.y + dy * shaftLen), paint, width);
                }
                ComPtr<ID2D1PathGeometry> geometry;
                ComPtr<ID2D1GeometrySink> sink;
                if (SUCCEEDED(factory->CreatePathGeometry(&geometry)) && SUCCEEDED(geometry->Open(&sink))) {
                    sink->BeginFigure(q, D2D1_FIGURE_BEGIN_FILLED);
                    sink->AddLine(D2D1::Point2F(headBase.x - dy * half, headBase.y + dx * half));
                    sink->AddLine(D2D1::Point2F(headBase.x + dy * half, headBase.y - dx * half));
                    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                    sink->Close();
                    canvas->FillGeometry(geometry.Get(), paint);
                }
            }
        } else if (a.tool == Tool::Rectangle) {
            canvas->DrawRectangle(Normalize(p, q), paint, width);
        } else if (a.tool == Tool::Fill && a.fill && !a.fill->mask.empty()) {
            ComPtr<ID2D1Bitmap> mask;
            const auto& fill = *a.fill;
            if (SUCCEEDED(canvas->CreateBitmap(D2D1::SizeU(fill.width, fill.height), fill.mask.data(),
                    static_cast<UINT32>(fill.width),
                    D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96, 96), &mask))) {
                const auto prevAA = canvas->GetAntialiasMode();
                canvas->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);
                const D2D1_RECT_F dst = D2D1::RectF(p.x, p.y, p.x + fill.width, p.y + fill.height);
                const D2D1_RECT_F src = D2D1::RectF(0, 0, static_cast<float>(fill.width), static_cast<float>(fill.height));
                canvas->FillOpacityMask(mask.Get(), paint, D2D1_OPACITY_MASK_CONTENT_GRAPHICS, &dst, &src);
                canvas->SetAntialiasMode(prevAA);
            }
        } else if (a.tool == Tool::Ellipse) {
            const auto r = Normalize(p, q);
            canvas->DrawEllipse(D2D1::Ellipse(D2D1::Point2F((r.left + r.right) / 2, (r.top + r.bottom) / 2),
                (r.right - r.left) / 2, (r.bottom - r.top) / 2), paint, width);
        } else if (a.tool == Tool::Text) {
            const auto layout = CreateTextLayout(a);
            if (layout) {
                const auto previous = canvas->GetTextAntialiasMode();
                canvas->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
                canvas->DrawTextLayout(p, layout.Get(), paint, D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
                canvas->SetTextAntialiasMode(previous);
            }
        } else if (a.tool == Tool::Number) {
            const float halfW = a.text.size() >= 3 ? 21.0f : 15.0f;
            canvas->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(p.x - halfW, p.y - 15.0f, p.x + halfW, p.y + 15.0f), 15.0f, 15.0f), paint);
            SetColor(paint, 0xffffff);
            if (numberFont) {
                canvas->DrawTextW(a.text.c_str(), static_cast<UINT32>(a.text.size()), numberFont.Get(),
                    D2D1::RectF(p.x - halfW, p.y - 15.0f, p.x + halfW, p.y + 15.0f), paint);
            }
        } else if (a.tool == Tool::Pixelate) {
            const auto bounds = ComputePixelateBounds(a);
            if (bounds.width <= 0 || bounds.height <= 0) return;
            ComPtr<ID2D1Bitmap> bitmap;
            if (allowGpuCache) bitmap = FindPixelateBitmap(bounds);
            if (!bitmap) {
                // Резервный путь через ReadCropPixels только для программного ID2D1DCRenderTarget или лимита GPU.
                std::vector<std::uint32_t> cropPixels;
                if (!ReadCropPixels(bounds.left, bounds.top, bounds.width, bounds.height, cropPixels)) return;
                std::vector<std::uint32_t> blocks(static_cast<size_t>(bounds.cols) * static_cast<size_t>(bounds.rows));
                for (int by = 0; by < bounds.rows; ++by) {
                    const int y0 = by * bounds.block;
                    const int y1 = std::min(bounds.height, y0 + bounds.block);
                    for (int bx = 0; bx < bounds.cols; ++bx) {
                        const int x0 = bx * bounds.block;
                        const int x1 = std::min(bounds.width, x0 + bounds.block);
                        unsigned rr = 0, gg = 0, bb = 0, count = 0;
                        for (int sy = y0; sy < y1; ++sy) {
                            const auto* row = cropPixels.data() + static_cast<size_t>(sy) * static_cast<size_t>(bounds.width);
                            for (int sx = x0; sx < x1; ++sx) {
                                const auto pixel = row[sx];
                                rr += (pixel >> 16) & 255;
                                gg += (pixel >> 8) & 255;
                                bb += pixel & 255;
                                ++count;
                            }
                        }
                        blocks[static_cast<size_t>(by) * static_cast<size_t>(bounds.cols) + static_cast<size_t>(bx)] =
                            count ? (0xff000000u | ((rr / count) << 16) | ((gg / count) << 8) | (bb / count)) : 0xff000000u;
                    }
                }
                if (FAILED(canvas->CreateBitmap(D2D1::SizeU(static_cast<UINT32>(bounds.cols), static_cast<UINT32>(bounds.rows)),
                        blocks.data(), static_cast<UINT32>(bounds.cols) * 4,
                        D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96, 96), &bitmap))) {
                    return;
                }
            }
            const D2D1_RECT_F clip = D2D1::RectF(static_cast<float>(bounds.left), static_cast<float>(bounds.top),
                static_cast<float>(bounds.right), static_cast<float>(bounds.bottom));
            const D2D1_RECT_F aligned = D2D1::RectF(static_cast<float>(bounds.left), static_cast<float>(bounds.top),
                static_cast<float>(bounds.left + bounds.cols * bounds.block), static_cast<float>(bounds.top + bounds.rows * bounds.block));
            canvas->PushAxisAlignedClip(clip, D2D1_ANTIALIAS_MODE_ALIASED);
            canvas->DrawBitmap(bitmap.Get(), aligned, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
            canvas->PopAxisAlignedClip();
        }
    }

    void CacheSurfaceAnnotations(SurfaceState& s, ID2D1DeviceContext* ctx) {
        const int exclude = mode == Mode::MovingObject ? object : -1;
        if (!s.annotationsDirty && s.cachedExcludedObject == exclude) return;
        if (annotations.empty()) {
            s.annotationBitmap.Reset();
            s.annotationTarget.Reset();
            s.annotationsDirty = false;
            s.cachedExcludedObject = exclude;
            return;
        }
        if (!s.annotationTarget) {
            const D2D1_SIZE_F rtSize = D2D1::SizeF(static_cast<float>(s.width), static_cast<float>(s.height));
            const D2D1_PIXEL_FORMAT rtFmt = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED);
            if (FAILED(ctx->CreateCompatibleRenderTarget(&rtSize, nullptr, &rtFmt, D2D1_COMPATIBLE_RENDER_TARGET_OPTIONS_NONE, &s.annotationTarget))) return;
        }
        ComPtr<ID2D1SolidColorBrush> paint;
        if (FAILED(s.annotationTarget->CreateSolidColorBrush(D2D1::ColorF(color), &paint)) || !paint) return;
        s.annotationTarget->BeginDraw();
        s.annotationTarget->Clear(D2D1::ColorF(0, 0.0f));
        s.annotationTarget->SetTransform(D2D1::Matrix3x2F::Translation(static_cast<float>(-s.offsetX), static_cast<float>(-s.offsetY)));
        const D2D1_POINT_2F origin{static_cast<float>(s.offsetX), static_cast<float>(s.offsetY)};
        for (size_t i = 0; i < annotations.size(); ++i) {
            if (static_cast<int>(i) == exclude) continue;
            if (!edit || editingText != static_cast<int>(i))
                DrawAnnotation(s.annotationTarget.Get(), paint.Get(), *annotations[i], s.background.Get(), origin);
        }
        if (SUCCEEDED(s.annotationTarget->EndDraw())) {
            s.annotationBitmap.Reset();
            if (SUCCEEDED(s.annotationTarget->GetBitmap(&s.annotationBitmap))) {
                s.annotationsDirty = false;
                s.cachedExcludedObject = exclude;
            }
        }
    }

    void DrawScene(ID2D1RenderTarget* canvas, ID2D1SolidColorBrush* paint, const SurfaceState& s, const RECT* virtualClip = nullptr, D2D1_POINT_2F targetOffset = {}) {
        const D2D1_POINT_2F origin{static_cast<float>(s.offsetX), static_cast<float>(s.offsetY)};
        const D2D1_RECT_F surfRect = D2D1::RectF(origin.x, origin.y, origin.x + s.width, origin.y + s.height);
        canvas->SetTransform(D2D1::Matrix3x2F::Translation(targetOffset.x - origin.x, targetOffset.y - origin.y));
        if (s.background) canvas->DrawBitmap(s.background.Get(), surfRect);
        const int exclude = mode == Mode::MovingObject ? object : -1;
        if (s.annotationsDirty || s.cachedExcludedObject != exclude) {
            for (size_t i = 0; i < annotations.size(); ++i) {
                if (!edit || editingText != static_cast<int>(i))
                    DrawAnnotation(canvas, paint, mode == Mode::MovingObject && object == static_cast<int>(i) ? preview : *annotations[i], s.background.Get(), origin);
            }
        } else {
            if (s.annotationBitmap) canvas->DrawBitmap(s.annotationBitmap.Get(), surfRect);
            if (mode == Mode::MovingObject && object >= 0) {
                DrawAnnotation(canvas, paint, preview, s.background.Get(), origin);
            }
        }
        if (mode == Mode::Drawing) {
            if (IsBrush(preview.tool)) DrawLiveStroke(canvas, paint, s.background.Get(), origin);
            else DrawAnnotation(canvas, paint, preview, s.background.Get(), origin);
        }
        SetColor(paint, 0x080808, 0.56f);
        if (selected) {
            canvas->FillRectangle(D2D1::RectF(0, 0, static_cast<float>(image.width), selection.top), paint);
            canvas->FillRectangle(D2D1::RectF(0, selection.bottom, static_cast<float>(image.width), static_cast<float>(image.height)), paint);
            canvas->FillRectangle(D2D1::RectF(0, selection.top, selection.left, selection.bottom), paint);
            canvas->FillRectangle(D2D1::RectF(selection.right, selection.top, static_cast<float>(image.width), selection.bottom), paint);
            PaintGuides(canvas, paint);
            SetColor(paint, 0xebebe8);
            canvas->DrawRectangle(selection, paint, 1);
            const float selScale = UiScaleFor(selection);
            for (auto p : Handles()) {
                SetColor(paint, 0xffffff);
                canvas->FillRectangle(D2D1::RectF(p.x - 4.0f * selScale, p.y - 4.0f * selScale, p.x + 4.0f * selScale, p.y + 4.0f * selScale), paint);
                SetColor(paint, 0xacaca8);
                canvas->FillRectangle(D2D1::RectF(p.x - 3.0f * selScale, p.y - 3.0f * selScale, p.x + 3.0f * selScale, p.y + 3.0f * selScale), paint);
            }
            if (ToolsVisible()) PaintTools(canvas, paint);
            const float sizeTop = selection.top >= 30.0f * selScale ? selection.top - 29.0f * selScale : selection.top + 6.0f * selScale;
            const auto sizeRect = D2D1::RectF(selection.left + 8.0f * selScale, sizeTop, selection.left + 180.0f * selScale, sizeTop + 26.0f * selScale);
            if (!virtualClip || RectsOverlap(sizeRect, *virtualClip)) {
                const auto dims = std::to_wstring(static_cast<int>(selection.right - selection.left)) + L" × " +
                                  std::to_wstring(static_cast<int>(selection.bottom - selection.top));
                D2D1_MATRIX_3X2_F prev{};
                canvas->GetTransform(&prev);
                canvas->SetTransform(D2D1::Matrix3x2F::Scale(selScale, selScale, D2D1::Point2F(sizeRect.left, sizeRect.top)) * prev);
                Label(canvas, paint, dims, D2D1::RectF(sizeRect.left, sizeRect.top, sizeRect.left + 172.0f, sizeRect.top + 26.0f), 0xffffff, true);
                canvas->SetTransform(prev);
            }
        } else {
            canvas->FillRectangle(surfRect, paint);
        }
        const RECT primary = PrimaryRect();
        const float primaryScale = PrimaryUiScale();
        if (mode != Mode::Creating) {
            const auto close = CloseButton();
            if (RectsOverlap(close, s.virtualRect()) && (!virtualClip || RectsOverlap(close, *virtualClip))) {
                const float inset = 8.0f * primaryScale;
                Button(canvas, paint, close, false, true, hover == ToolCount + 7);
                Icon(canvas, paint, ui::Icon::Close, D2D1::RectF(close.left + inset, close.top + inset, close.right - inset, close.bottom - inset));
            }
        }
        if (mode != Mode::Creating && !status.empty()) {
            const float px = static_cast<float>(primary.left), py = static_cast<float>(primary.top);
            const float logicalMaxW = std::max(120.0f, std::min(830.0f, (static_cast<float>(primary.right) - px - 80.0f * primaryScale) / primaryScale));
            const D2D1_RECT_F banner = D2D1::RectF(px + 20.0f * primaryScale, py + 12.0f * primaryScale,
                px + (20.0f + logicalMaxW) * primaryScale, py + 60.0f * primaryScale);
            if (RectsOverlap(banner, s.virtualRect()) && (!virtualClip || RectsOverlap(banner, *virtualClip))) {
                D2D1_MATRIX_3X2_F prev{};
                canvas->GetTransform(&prev);
                canvas->SetTransform(D2D1::Matrix3x2F::Scale(primaryScale, primaryScale, D2D1::Point2F(banner.left, banner.top)) * prev);
                Panel(canvas, paint, D2D1::RectF(banner.left, banner.top, banner.left + logicalMaxW, banner.top + 48.0f));
                Label(canvas, paint, status, D2D1::RectF(banner.left + 14.0f, banner.top + 14.0f, banner.left + logicalMaxW - 14.0f, banner.top + 44.0f), 0xffc857, true);
                canvas->SetTransform(prev);
            }
        }
        if (edit) PaintTextEditor(canvas, paint);
        if (palette) PaintPalette(canvas, paint);
    }

    void PaintPicker(ID2D1RenderTarget* canvas, ID2D1SolidColorBrush* paint, const SurfaceState& s) const {
        if (!PickerAtMouse()) return;
        const int x = std::clamp(static_cast<int>(mouse.x), 0, std::max(0, image.width - 1));
        const int y = std::clamp(static_cast<int>(mouse.y), 0, std::max(0, image.height - 1));
        const RECT mon = MonitorBoundsFor(D2D1::RectF(mouse.x, mouse.y, mouse.x, mouse.y));
        const float sc = UiScaleFor(D2D1::RectF(mouse.x, mouse.y, mouse.x, mouse.y));
        const float minX = static_cast<float>(mon.left) + 8.0f * sc;
        const float maxX = std::max(minX, static_cast<float>(mon.right) - 136.0f * sc);
        const float minY = static_cast<float>(mon.top) + 8.0f * sc;
        const float maxY = std::max(minY, static_cast<float>(mon.bottom) - 161.0f * sc);
        const float lx = std::clamp(mouse.x + 24.0f * sc, minX, maxX);
        const float ly = std::clamp(mouse.y + 24.0f * sc, minY, maxY);
        if (!RectsOverlap(D2D1::RectF(lx - 5.0f * sc, ly - 5.0f * sc, lx + 132.0f * sc, ly + 155.0f * sc), s.virtualRect())) return;
        D2D1_MATRIX_3X2_F prev{};
        canvas->GetTransform(&prev);
        canvas->SetTransform(D2D1::Matrix3x2F::Scale(sc, sc, D2D1::Point2F(lx, ly)) * prev);
        SetColor(paint, 0x1c1c1c);
        canvas->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(lx - 3, ly - 3, lx + 129, ly + 152), 5, 5), paint);
        // 21×21 пиксель: выбранный всегда в центре; при переходе границы монитора рисуем смежные срезы.
        const RECT sample{std::max(0, x - 10), std::max(0, y - 10), std::min(image.width, x + 11), std::min(image.height, y + 11)};
        for (const auto& src : surfaces) {
            if (!src.background) continue;
            RECT vr = src.virtualRect();
            RECT hit{};
            if (!IntersectRect(&hit, &sample, &vr)) continue;
            const auto dst = D2D1::RectF(
                lx + (hit.left - x + 10) * 6.0f, ly + (hit.top - y + 10) * 6.0f,
                lx + (hit.right - x + 10) * 6.0f, ly + (hit.bottom - y + 10) * 6.0f);
            const auto srcRect = D2D1::RectF(
                static_cast<float>(hit.left - src.offsetX), static_cast<float>(hit.top - src.offsetY),
                static_cast<float>(hit.right - src.offsetX), static_cast<float>(hit.bottom - src.offsetY));
            canvas->DrawBitmap(src.background.Get(), dst, 1, D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR, srcRect);
        }
        SetColor(paint, 0x06090f);
        canvas->DrawRectangle(D2D1::RectF(lx + 60, ly + 60, lx + 66, ly + 66), paint, 3);
        SetColor(paint, 0xffffff);
        canvas->DrawRectangle(D2D1::RectF(lx + 60, ly + 60, lx + 66, ly + 66), paint, 1);
        wchar_t hex[12]{};
        swprintf_s(hex, L"#%06X", SamplePixelRgb(x, y));
        Label(canvas, paint, hex, D2D1::RectF(lx + 15, ly + 128, lx + 126, ly + 150), 0xffffff, true);
        canvas->SetTransform(prev);
    }

    RECT OverlayBounds() const {
        if (!ToolPointerAtMouse()) return {};
        const float radius = tool == Tool::Number ? 25.0f : std::max(2.0f, (tool == Tool::Pixelate ? pixelSize : thickness) * 0.5f);
        RECT area{
            static_cast<LONG>(std::floor(mouse.x - radius - 14)),
            static_cast<LONG>(std::floor(mouse.y - radius - 26)),
            static_cast<LONG>(std::ceil(mouse.x + radius + 100)),
            static_cast<LONG>(std::ceil(mouse.y + radius + 44))
        };
        if (PickerAtMouse()) {
            const RECT mon = MonitorBoundsFor(D2D1::RectF(mouse.x, mouse.y, mouse.x, mouse.y));
            const float sc = UiScaleFor(D2D1::RectF(mouse.x, mouse.y, mouse.x, mouse.y));
            const float minX = static_cast<float>(mon.left) + 8.0f * sc;
            const float maxX = std::max(minX, static_cast<float>(mon.right) - 136.0f * sc);
            const float minY = static_cast<float>(mon.top) + 8.0f * sc;
            const float maxY = std::max(minY, static_cast<float>(mon.bottom) - 161.0f * sc);
            const float x = std::clamp(mouse.x + 24.0f * sc, minX, maxX);
            const float y = std::clamp(mouse.y + 24.0f * sc, minY, maxY);
            RECT lens{
                static_cast<LONG>(std::floor(x - 5.0f * sc)),
                static_cast<LONG>(std::floor(y - 5.0f * sc)),
                static_cast<LONG>(std::ceil(x + 132.0f * sc)),
                static_cast<LONG>(std::ceil(y + 155.0f * sc))
            };
            UnionRect(&area, &area, &lens);
        }
        const RECT bounds{0, 0, image.width, image.height};
        IntersectRect(&area, &area, &bounds);
        return area;
    }

    void HandleRenderFailure(const std::exception& error) {
        if (state == SessionState::Idle || state == SessionState::Closing) return;
        if (headless) {
            DropRenderResources(true);
            Error(error);
            for (auto& s : surfaces) s.framePending = false;
            return;
        }
        // При живом захвате нет CPU-копии экрана: закрываем сессию и сбрасываем устройство для следующих снимков.
        if (image.pixels.empty()) {
            const std::wstring message = ErrorText(error);
            FinishCapture();
            DropRenderResources(true);
            NotifyTrayError(message);
            return;
        }
        ++deviceRecoveryCount;
        if (deviceRecoveryCount == 1) {
            DropRenderResources(true);
            RequestFrame(true);
            return;
        }
        if (deviceRecoveryCount == 2 && !forceSoftware) {
            forceSoftware = true;
            DropRenderResources(true);
            RequestFrame(true);
            return;
        }
        const std::wstring message = ErrorText(error);
        FinishCapture();
        NotifyTrayError(message);
    }

    void HandlePresentFailure(HRESULT result) {
        if (!CanRender()) return;
        if (headless) {
            DropRenderResources(true);
            throw LocalizedError(TextId::ErrorFramePresentationError, std::to_wstring(static_cast<unsigned>(result)));
        }
        // При живом захвате нет CPU-копии экрана: закрываем сессию и сбрасываем устройство для следующих снимков.
        if (image.pixels.empty()) {
            const std::wstring message = FormatLocalized(Text(TextId::ErrorFramePresentationError), std::to_wstring(static_cast<unsigned>(result)));
            FinishCapture();
            DropRenderResources(true);
            NotifyTrayError(message);
            return;
        }
        ++deviceRecoveryCount;
        if (deviceRecoveryCount == 1) {
            DropRenderResources(true);
            RequestFrame(true);
        } else if (deviceRecoveryCount == 2 && !forceSoftware) {
            forceSoftware = true;
            DropRenderResources(true);
            RequestFrame(true);
        } else {
            const std::wstring message = FormatLocalized(Text(TextId::ErrorFramePresentationError), std::to_wstring(static_cast<unsigned>(result)));
            FinishCapture();
            NotifyTrayError(message);
        }
    }

    RECT SelectionPaintBounds() const {
        const float sc = UiScaleFor(selection);
        // Размеры рисуются над левым краем, ручки выступают на 4*sc пикселей.
        D2D1_RECT_F visual = D2D1::RectF(
            selection.left - 8.0f * sc, selection.top - 32.0f * sc,
            std::max(selection.right + 8.0f * sc, selection.left + 184.0f * sc),
            std::max(selection.bottom + 8.0f * sc, selection.top + 38.0f * sc));
        if (ToolsVisible()) {
            for (const auto& panel : {Tools(), Actions()}) {
                visual.left = std::min(visual.left, panel.left - 8.0f * sc);
                visual.top = std::min(visual.top, panel.top - 8.0f * sc);
                visual.right = std::max(visual.right, panel.right + 8.0f * sc);
                visual.bottom = std::max(visual.bottom, panel.bottom + 12.0f * sc);
            }
        }
        const RECT frame{0, 0, image.width, image.height};
        RECT bounds{
            static_cast<LONG>(std::floor(visual.left)), static_cast<LONG>(std::floor(visual.top)),
            static_cast<LONG>(std::ceil(visual.right)), static_cast<LONG>(std::ceil(visual.bottom))
        };
        IntersectRect(&bounds, &bounds, &frame);
        return bounds;
    }

    bool PaintSurface(SurfaceState& s) {
        if (!CanRender() || !HasCapture()) return false;
        if (!EnsureSurfaceResources(s)) {
            s.framePending = false;
            return false;
        }
        ID2D1DeviceContext* ctx = renderer.Context();
        const RECT fullLocal = s.localBounds();
        RECT dirty{};
        bool partial = false;
        RECT currentOverlay{};
        RECT currentHoverBounds{};
        if (dragging) {
            if (DraggingFrame()) {
                const RECT boundsLocal = ToLocalClipped(s, SelectionPaintBounds());
                if (!s.surface.FullPresented()) {
                    dirty = fullLocal;
                } else if (!IsRectEmpty(&s.previousFrameBounds)) {
                    UnionRect(&dirty, &s.previousFrameBounds, &boundsLocal);
                } else {
                    dirty = fullLocal;
                }
                s.previousFrameBounds = boundsLocal;
                if (IsRectEmpty(&dirty)) {
                    s.framePending = false;
                    return false;
                }
            } else if (mode == Mode::Drawing && IsBrush(preview.tool)) {
                const RECT curOverlay = ToLocalClipped(s, OverlayBounds());
                if (!s.surface.FullPresented()) {
                    dirty = fullLocal;
                } else {
                    UnionRect(&dirty, &s.previousOverlay, &curOverlay);
                    UnionRect(&dirty, &dirty, &s.pendingDrawDirty);
                }
                s.previousOverlay = curOverlay;
                s.pendingDrawDirty = {};
                if (IsRectEmpty(&dirty)) {
                    s.framePending = false;
                    return false;
                }
            } else {
                dirty = fullLocal;
            }
            partial = s.surface.FullPresented() && !EqualRect(&dirty, &fullLocal);
        } else {
            const bool rebuild = s.sceneDirty || !s.surface.FullPresented();
            currentOverlay = ToLocalClipped(s, OverlayBounds());
            currentHoverBounds = ToLocalClipped(s, HoverPaintBounds());
            if (rebuild) {
                dirty = fullLocal;
            } else {
                UnionRect(&dirty, &s.previousOverlay, &currentOverlay);
                UnionRect(&dirty, &dirty, &s.previousHoverBounds);
                UnionRect(&dirty, &dirty, &currentHoverBounds);
                UnionRect(&dirty, &dirty, &s.pendingSceneDirty);
            }
            if (IsRectEmpty(&dirty)) {
                s.previousOverlay = currentOverlay;
                s.previousHoverBounds = currentHoverBounds;
                s.previousFrameBounds = {};
                s.pendingSceneDirty = {};
                s.framePending = false;
                return false;
            }
            partial = !rebuild && s.surface.FullPresented() && !EqualRect(&dirty, &fullLocal);
        }

        Renderer::Surface::DrawLock lock;
        const HRESULT lockHr = s.surface.BeginDraw(ctx, partial ? &dirty : nullptr, lock);
        if (lockHr == S_FALSE) {
            s.framePending = false;
            return false;
        }
        if (FAILED(lockHr)) {
            s.framePending = false;
            s.slotReady = false;
            HandlePresentFailure(lockHr);
            return false;
        }
        struct DrawLockGuard {
            Renderer::Surface& surf;
            ID2D1DeviceContext* ctx{};
            Renderer::Surface::DrawLock& lock;
            bool released{};
            ~DrawLockGuard() {
                if (!released && lock.active) surf.EndDraw(ctx, lock);
            }
        } lockGuard{s.surface, ctx, lock};

        PreparePixelateCaches(ctx);
        CacheSurfaceAnnotations(s, ctx);
        SyncLiveStroke(ctx);
        PreparePalette(ctx);
        EnsurePanelCaches(ctx);

        const D2D1_POINT_2F targetOffset{
            static_cast<float>(lock.atlasOffset.x - lock.localRect.left),
            static_cast<float>(lock.atlasOffset.y - lock.localRect.top)
        };
        const D2D1_RECT_F atlasClip = D2D1::RectF(
            static_cast<float>(lock.atlasOffset.x),
            static_cast<float>(lock.atlasOffset.y),
            static_cast<float>(lock.atlasOffset.x + (lock.localRect.right - lock.localRect.left)),
            static_cast<float>(lock.atlasOffset.y + (lock.localRect.bottom - lock.localRect.top)));

        ctx->BeginDraw();
        ctx->SetTransform(D2D1::Matrix3x2F::Identity());
        ctx->PushAxisAlignedClip(atlasClip, D2D1_ANTIALIAS_MODE_ALIASED);
        RECT virtualClip = lock.localRect;
        OffsetRect(&virtualClip, s.offsetX, s.offsetY);
        DrawScene(ctx, brush.Get(), s, lock.partial ? &virtualClip : nullptr, targetOffset);
        ctx->SetTransform(D2D1::Matrix3x2F::Translation(targetOffset.x - static_cast<float>(s.offsetX), targetOffset.y - static_cast<float>(s.offsetY)));
        if (dragging) {
            PaintBrushPreview(ctx, brush.Get(), s);
        } else {
            PaintPicker(ctx, brush.Get(), s);
            PaintBrushPreview(ctx, brush.Get(), s);
            if (PickerAtMouse()) PaintToolPointer(ctx, brush.Get(), ui::Icon::Eyedropper);
        }
        ctx->SetTransform(D2D1::Matrix3x2F::Identity());
        ctx->PopAxisAlignedClip();
        const HRESULT drawHr = ctx->EndDraw();

        const HRESULT endHr = s.surface.EndDraw(ctx, lock);
        lockGuard.released = true;
        s.framePending = false;
        s.slotReady = false;
        if (dragging) {
            s.sceneDirty = true;
            s.previousHoverBounds = {};
            s.pendingSceneDirty = {};
            if (!(mode == Mode::Drawing && IsBrush(preview.tool))) s.previousOverlay = {};
        } else {
            s.sceneDirty = false;
            s.previousOverlay = currentOverlay;
            s.previousHoverBounds = currentHoverBounds;
            s.previousFrameBounds = {};
            s.pendingSceneDirty = {};
        }
        const HRESULT result = FAILED(drawHr) ? drawHr : endHr;
        if (FAILED(result)) {
            HandlePresentFailure(result);
            return false;
        }
        deviceRecoveryCount = 0;
        return true;
    }

    void PaintReadySurfaces(bool waitCommit = false) {
        if (!CanRender() || !HasCapture()) return;
        if (dragging && DraggingFrame()) {
            SampleFramePointer();
            RequestDragFrames();
        }
        bool anyPainted = false;
        for (size_t i = 0; i < surfaces.size(); ++i) {
            if (!CanRender()) return;
            auto& s = surfaces[i];
            if (s.framePending && s.slotReady) {
                if (PaintSurface(s)) anyPainted = true;
            }
        }
        if (anyPainted && !headless) {
            const HRESULT commitHr = renderer.Commit(waitCommit);
            if (FAILED(commitHr)) {
                HandlePresentFailure(commitHr);
                return;
            }
            lastCommitDwmFrame = CurrentDwmFrame();
        }
    }

    Image Export() {
        if (!CanExport())
            throw LocalizedError(TextId::ErrorCouldNotPrepareTheImage);
        if (edit && state == SessionState::Editing) CommitText();
        const int x = std::clamp(static_cast<int>(selection.left), 0, image.width - 1);
        const int y = std::clamp(static_cast<int>(selection.top), 0, image.height - 1);
        const int width = std::clamp(static_cast<int>(selection.right) - x, 1, image.width - x);
        const int height = std::clamp(static_cast<int>(selection.bottom) - y, 1, image.height - y);
        Image result{x, y, width, height, {}};
        if (annotations.empty()) {
            if (!ReadCropPixels(x, y, width, height, result.pixels))
                throw LocalizedError(TextId::ErrorCouldNotPrepareTheImage);
            return result;
        }

        // Аппаратный/WARP рендер через Direct2D 1.1 ID2D1DeviceContext (поддерживает цветные эмодзи и GPU-ускорение).
        try {
            EnsureSharedResources();
            ID2D1DeviceContext* ctx = renderer.Context();
            const UINT32 maxDim = renderer.MaximumBitmapSize();
            if (ctx && maxDim > 0 && static_cast<UINT32>(width) <= maxDim && static_cast<UINT32>(height) <= maxDim) {
                const RECT cropRect{x, y, x + width, y + height};
                const SurfaceState* singleSurface = nullptr;
                bool hasAnyIntersection = false;
                bool allHaveBackground = true;
                for (const auto& s : surfaces) {
                    const RECT vr = s.virtualRect();
                    RECT hit{};
                    if (!IntersectRect(&hit, &cropRect, &vr)) continue;
                    hasAnyIntersection = true;
                    if (!s.background) {
                        allHaveBackground = false;
                        break;
                    }
                    if (!singleSurface &&
                        vr.left <= cropRect.left && vr.top <= cropRect.top &&
                        vr.right >= cropRect.right && vr.bottom >= cropRect.bottom) {
                        singleSurface = &s;
                    }
                }
                if (hasAnyIntersection && allHaveBackground) {
                    const auto fmt = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE);
                    ComPtr<ID2D1Bitmap1> targetBmp, composedSourceBmp, stagingBmp;
                    ComPtr<ID2D1SolidColorBrush> paint;
                    HRESULT d2dHr = ctx->CreateBitmap(D2D1::SizeU(width, height), nullptr, 0,
                        D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET, fmt, 96, 96), &targetBmp);
                    if (SUCCEEDED(d2dHr) && !singleSurface) {
                        d2dHr = ctx->CreateBitmap(D2D1::SizeU(width, height), nullptr, 0,
                            D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET, fmt, 96, 96), &composedSourceBmp);
                    }
                    if (SUCCEEDED(d2dHr)) {
                        d2dHr = ctx->CreateBitmap(D2D1::SizeU(width, height), nullptr, 0,
                            D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW, fmt, 96, 96), &stagingBmp);
                    }
                    if (SUCCEEDED(d2dHr)) d2dHr = ctx->CreateSolidColorBrush(D2D1::ColorF(color), &paint);
                    if (SUCCEEDED(d2dHr) && targetBmp && stagingBmp && paint && (singleSurface || composedSourceBmp)) {
                        ComPtr<ID2D1Image> prevTarget;
                        D2D1_MATRIX_3X2_F prevTransform{};
                        ctx->GetTarget(&prevTarget);
                        ctx->GetTransform(&prevTransform);
                        struct TargetRestore {
                            ID2D1DeviceContext* dc{};
                            ID2D1Image* prev{};
                            D2D1_MATRIX_3X2_F transform{};
                            ~TargetRestore() {
                                if (dc) {
                                    dc->SetTransform(transform);
                                    dc->SetTarget(prev);
                                }
                            }
                        } restore{ctx, prevTarget.Get(), prevTransform};

                        ID2D1Bitmap* drawSource = nullptr;
                        D2D1_POINT_2F drawSourceOrigin{static_cast<float>(x), static_cast<float>(y)};
                        if (singleSurface) {
                            drawSource = singleSurface->background.Get();
                            drawSourceOrigin = {static_cast<float>(singleSurface->offsetX), static_cast<float>(singleSurface->offsetY)};
                        } else {
                            ctx->SetTarget(composedSourceBmp.Get());
                            ctx->BeginDraw();
                            ctx->SetTransform(D2D1::Matrix3x2F::Identity());
                            ctx->Clear(D2D1::ColorF(0x000000, 1.0f));
                            for (const auto& s : surfaces) {
                                const RECT vr = s.virtualRect();
                                RECT hit{};
                                if (!IntersectRect(&hit, &cropRect, &vr)) continue;
                                const D2D1_RECT_F dst = D2D1::RectF(
                                    static_cast<float>(hit.left - x), static_cast<float>(hit.top - y),
                                    static_cast<float>(hit.right - x), static_cast<float>(hit.bottom - y));
                                const D2D1_RECT_F src = D2D1::RectF(
                                    static_cast<float>(hit.left - s.offsetX), static_cast<float>(hit.top - s.offsetY),
                                    static_cast<float>(hit.right - s.offsetX), static_cast<float>(hit.bottom - s.offsetY));
                                ctx->DrawBitmap(s.background.Get(), dst, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR, src);
                            }
                            d2dHr = ctx->EndDraw();
                            ctx->SetTarget(nullptr);
                            drawSource = composedSourceBmp.Get();
                        }
                        if (SUCCEEDED(d2dHr) && drawSource) {
                            PreparePixelateCaches(ctx, false);
                            ctx->SetTarget(targetBmp.Get());
                            ctx->BeginDraw();
                            ctx->SetTransform(D2D1::Matrix3x2F::Translation(static_cast<float>(-x), static_cast<float>(-y)));
                            const D2D1_RECT_F dstRect = D2D1::RectF(
                                static_cast<float>(x), static_cast<float>(y),
                                static_cast<float>(x + width), static_cast<float>(y + height));
                            const D2D1_RECT_F srcRect = D2D1::RectF(
                                static_cast<float>(x) - drawSourceOrigin.x,
                                static_cast<float>(y) - drawSourceOrigin.y,
                                static_cast<float>(x + width) - drawSourceOrigin.x,
                                static_cast<float>(y + height) - drawSourceOrigin.y);
                            ctx->DrawBitmap(drawSource, dstRect, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR, srcRect);
                            for (const auto& a : annotations) DrawAnnotation(ctx, paint.Get(), *a, drawSource, drawSourceOrigin);
                            d2dHr = ctx->EndDraw();
                        }
                        ctx->SetTransform(prevTransform);
                        ctx->SetTarget(prevTarget.Get());
                        restore.dc = nullptr;
                        if (SUCCEEDED(d2dHr)) d2dHr = stagingBmp->CopyFromBitmap(nullptr, targetBmp.Get(), nullptr);
                        if (SUCCEEDED(d2dHr)) {
                            D2D1_MAPPED_RECT mapped{};
                            if (SUCCEEDED(stagingBmp->Map(D2D1_MAP_OPTIONS_READ, &mapped))) {
                                struct UnmapGuard {
                                    ID2D1Bitmap1* bmp{};
                                    ~UnmapGuard() { if (bmp) bmp->Unmap(); }
                                } unmap{stagingBmp.Get()};
                                result.pixels.resize(static_cast<size_t>(width) * static_cast<size_t>(height));
                                for (int row = 0; row < height; ++row) {
                                    const auto* srcRow = reinterpret_cast<const std::uint32_t*>(mapped.bits + static_cast<size_t>(row) * mapped.pitch);
                                    auto* dstRow = result.pixels.data() + static_cast<size_t>(row) * static_cast<size_t>(width);
                                    for (int col = 0; col < width; ++col) dstRow[col] = srcRow[col] | 0xff000000u;
                                }
                                return result;
                            }
                        }
                    }
                }
            }
        } catch (...) {
            // Резервный программный путь ниже обработает сверхбольшие выделения или сброс устройства.
        }

        std::vector<std::uint32_t> cropPixels;
        if (!ReadCropPixels(x, y, width, height, cropPixels)) {
            throw LocalizedError(TextId::ErrorCouldNotPrepareTheImage);
        }

        struct MemoryDc {
            HDC handle{};
            ~MemoryDc() { if (handle) DeleteDC(handle); }
        } dc{CreateCompatibleDC(nullptr)};
        if (!dc.handle) throw LocalizedError(TextId::ErrorCouldNotPrepareTheImage);

        BITMAPINFO info{};
        info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        info.bmiHeader.biWidth = width;
        info.bmiHeader.biHeight = -height;
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        void* bits{};
        struct BitmapGuard {
            HBITMAP handle{};
            ~BitmapGuard() { if (handle) DeleteObject(handle); }
        } bitmap{CreateDIBSection(dc.handle, &info, DIB_RGB_COLORS, &bits, nullptr, 0)};
        if (!bitmap.handle || !bits) throw LocalizedError(TextId::ErrorCouldNotPrepareTheImage);

        struct SelectGuard {
            HDC hdc{};
            HGDIOBJ prev{};
            ~SelectGuard() { if (hdc && prev) SelectObject(hdc, prev); }
        } selectedObj{dc.handle, SelectObject(dc.handle, bitmap.handle)};
        if (!selectedObj.prev) throw LocalizedError(TextId::ErrorCouldNotPrepareTheImage);

        HRESULT hr = S_OK;
        {
            ComPtr<ID2D1DCRenderTarget> canvas;
            const auto properties = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96, 96);
            hr = factory->CreateDCRenderTarget(&properties, &canvas);
            RECT r{0, 0, width, height};
            if (SUCCEEDED(hr)) hr = canvas->BindDC(dc.handle, &r);
            if (SUCCEEDED(hr)) {
                ComPtr<ID2D1Bitmap> bg;
                ComPtr<ID2D1SolidColorBrush> paint;
                hr = canvas->CreateBitmap(D2D1::SizeU(width, height), cropPixels.data(), static_cast<UINT32>(width) * 4,
                    D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE)), &bg);
                if (SUCCEEDED(hr)) hr = canvas->CreateSolidColorBrush(D2D1::ColorF(color), &paint);
                if (SUCCEEDED(hr) && paint) {
                    canvas->BeginDraw();
                    canvas->SetTransform(D2D1::Matrix3x2F::Translation(static_cast<float>(-x), static_cast<float>(-y)));
                    const D2D1_POINT_2F origin{static_cast<float>(x), static_cast<float>(y)};
                    canvas->DrawBitmap(bg.Get(), D2D1::RectF(origin.x, origin.y, origin.x + width, origin.y + height));
                    for (const auto& a : annotations) DrawAnnotation(canvas.Get(), paint.Get(), *a, bg.Get(), origin, false);
                    hr = canvas->EndDraw();
                    if (SUCCEEDED(hr)) {
                        auto* pixels = static_cast<std::uint32_t*>(bits);
                        result.pixels.assign(pixels, pixels + static_cast<size_t>(width) * height);
                        for (auto& pixel : result.pixels) pixel |= 0xff000000;
                    }
                }
            }
            // canvas освобождается здесь — строго до отвязки HBITMAP и удаления HDC.
        }
        if (FAILED(hr) || result.pixels.empty()) throw LocalizedError(TextId::ErrorCouldNotRenderTheScreenshot);
        return result;
    }

    void Copy() {
        if (state != SessionState::Editing || !selected || dragging || !HasCapture()) return;
        CommitText();
        ExportScope exportScope(*this);
        const Image exported = Export();
        exportScope.HideOverlay();
        CopyImage(exported, window);
        exportScope.Commit();
        FinishCapture();
    }
    void Save();

    enum class EditorCommand { Copy, Save, Folder, Close, Undo, Redo };
    bool Execute(EditorCommand action, HWND source = nullptr) {
        if (!IsEditing()) return false;
        try {
            switch (action) {
            case EditorCommand::Copy:
                // Выделенные символы копирует сам EDIT.
                if (source && source == edit && TextHasSelection()) return false;
                Copy();
                break;
            case EditorCommand::Save: Save(); break;
            case EditorCommand::Folder: CommitText(); ChooseFolder(OverlayWindow()); break;
            case EditorCommand::Close: FinishCapture(); break;
            case EditorCommand::Undo: Undo(); break;
            case EditorCommand::Redo: Redo(); break;
            }
        } catch (const std::exception& error) {
            Error(error);
        }
        return true;
    }

    bool EditorShortcut(WPARAM key, HWND source) {
        if (!IsEditing()) return false;
        const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
        if (ctrl && key == 'C') return Execute(EditorCommand::Copy, source);
        if (ctrl && key == 'S') return Execute(EditorCommand::Save);
        if (key == VK_F2) return Execute(EditorCommand::Folder);
        if (source == edit) return false;
        if (ctrl && key == 'Z') return Execute(GetKeyState(VK_SHIFT) & 0x8000 ? EditorCommand::Redo : EditorCommand::Undo);
        if (ctrl && key == 'Y') return Execute(EditorCommand::Redo);
        if (key == VK_RETURN) return Execute(EditorCommand::Copy);
        return false;
    }

    ComPtr<IDWriteTextLayout> CreateTextLayout(const Annotation& annotation) const {
        ComPtr<IDWriteTextFormat> format;
        ComPtr<IDWriteTextLayout> layout;
        if (FAILED(textFactory->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL,
                DWRITE_FONT_STRETCH_NORMAL, annotation.fontSize, L"", &format))) return {};
        format->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        if (FAILED(textFactory->CreateTextLayout(annotation.text.c_str(), static_cast<UINT32>(annotation.text.size()),
                format.Get(), 16384, 16384, &layout))) return {};
        return layout;
    }
    void ResetTextCaret() {
        caretVisible = true;
        const UINT blink = GetCaretBlinkTime();
        if (blink == INFINITE) KillTimer(window, 1);
        else SetTimer(window, 1, std::max(100u, blink), nullptr);
        RequestFrame();
    }
    void SyncEditPosition() noexcept {
        if (!edit || preview.points.empty()) return;
        const SurfaceState* owner = FindSurface(editParent);
        const int ox = owner ? owner->offsetX : 0;
        const int oy = owner ? owner->offsetY : 0;
        float cx = preview.points.front().x;
        float cy = preview.points.front().y;
        if (textLayout) {
            float hx{}, hy{};
            DWRITE_HIT_TEST_METRICS hit{};
            if (SUCCEEDED(textLayout->HitTestTextPosition(textCaret, FALSE, &hx, &hy, &hit))) {
                cx += hx;
                cy += hy;
            }
        }
        const int maxX = owner ? std::max(0, owner->width - 1) : std::max(0, image.width - 1);
        const int maxY = owner ? std::max(0, owner->height - 1) : std::max(0, image.height - 1);
        const int lx = std::clamp(static_cast<int>(std::lround(cx)) - ox, 0, maxX);
        const int ly = std::clamp(static_cast<int>(std::lround(cy)) - oy, 0, maxY);
        SetWindowPos(edit, nullptr, lx, ly, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    }
    void ReadText(WPARAM navigation = 0) {
        if (!edit) return;
        const int length = GetWindowTextLengthW(edit);
        std::wstring content(static_cast<size_t>(std::max(0, length)) + 1, 0);
        const int copied = length > 0 ? GetWindowTextW(edit, content.data(), static_cast<int>(content.size())) : 0;
        content.resize(static_cast<size_t>(std::max(0, copied)));
        if (content != preview.text || !textLayout) {
            preview.text = std::move(content);
            textLayout = CreateTextLayout(preview);
        }
        DWORD start{}, end{};
        SendMessageW(edit, EM_GETSEL, reinterpret_cast<WPARAM>(&start), reinterpret_cast<LPARAM>(&end));
        const UINT32 textLen = static_cast<UINT32>(preview.text.size());
        const UINT32 selStart = std::min<UINT32>(start, textLen);
        const UINT32 selEnd = std::min<UINT32>(end, textLen);
        if (selStart == selEnd) {
            textCaret = selStart;
            textAnchor = selStart;
        } else if (navigation != 0 && (GetKeyState(VK_SHIFT) & 0x8000)) {
            if (textAnchor == selStart) textCaret = selEnd;
            else if (textAnchor == selEnd) textCaret = selStart;
            else {
                textCaret = (navigation == VK_LEFT || navigation == VK_HOME || navigation == VK_UP) ? selStart : selEnd;
                textAnchor = textCaret == selStart ? selEnd : selStart;
            }
        } else {
            textCaret = (navigation == VK_LEFT || navigation == VK_HOME || navigation == VK_UP) ? selStart : selEnd;
            textAnchor = textCaret == selStart ? selEnd : selStart;
        }
        SyncEditPosition();
        ResetTextCaret();
    }
    void UpdateTextFont() {
        const HFONT next = CreateFontW(-static_cast<int>(preview.fontSize), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
        if (next) {
            SendMessageW(edit, WM_SETFONT, reinterpret_cast<WPARAM>(next), FALSE);
            if (textInputFont) DeleteObject(textInputFont);
            textInputFont = next;
        }
        textLayout = CreateTextLayout(preview);
        ResetTextCaret();
    }
    D2D1_RECT_F TextBounds() const {
        const auto p = preview.points.front();
        DWRITE_TEXT_METRICS metrics{};
        if (textLayout) textLayout->GetMetrics(&metrics);
        return D2D1::RectF(p.x - 3, p.y - 3,
            p.x + std::max(40.0f, metrics.widthIncludingTrailingWhitespace) + 6,
            p.y + std::max(preview.fontSize * 1.3f, metrics.height) + 3);
    }
    void PaintTextEditor(ID2D1RenderTarget* canvas, ID2D1SolidColorBrush* paint) const {
        if (!textLayout) return;
        const auto p = preview.points.front();
        const auto bounds = TextBounds();
        SetColor(paint, 0xdcdcd5, 0.8f);
        canvas->DrawRectangle(bounds, paint, 1);
        DWORD start{}, end{};
        SendMessageW(edit, EM_GETSEL, reinterpret_cast<WPARAM>(&start), reinterpret_cast<LPARAM>(&end));
        if (end > start) {
            UINT32 count{};
            textLayout->HitTestTextRange(start, end - start, p.x, p.y, nullptr, 0, &count);
            if (count) {
                std::vector<DWRITE_HIT_TEST_METRICS> hits(count);
                if (SUCCEEDED(textLayout->HitTestTextRange(start, end - start, p.x, p.y, hits.data(), count, &count))) {
                    SetColor(paint, 0xacaca8, 0.4f);
                    for (const auto& hit : hits)
                        canvas->FillRectangle(D2D1::RectF(hit.left, hit.top, hit.left + hit.width, hit.top + hit.height), paint);
                }
            }
        }
        const auto previous = canvas->GetTextAntialiasMode();
        canvas->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        SetColor(paint, preview.color);
        canvas->DrawTextLayout(p, textLayout.Get(), paint, D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
        canvas->SetTextAntialiasMode(previous);
        if (caretVisible && GetFocus() == edit) {
            float x{}, y{};
            DWRITE_HIT_TEST_METRICS hit{};
            if (SUCCEEDED(textLayout->HitTestTextPosition(textCaret, FALSE, &x, &y, &hit))) {
                SetColor(paint, 0xffffff);
                canvas->DrawLine(D2D1::Point2F(p.x + x, p.y + y), D2D1::Point2F(p.x + x, p.y + y + std::max(hit.height, preview.fontSize)), paint, 1);
            }
        }
    }
    UINT32 TextPosition(D2D1_POINT_2F point) const {
        BOOL trailing{}, inside{};
        DWRITE_HIT_TEST_METRICS hit{};
        const auto p = preview.points.front();
        if (!textLayout || FAILED(textLayout->HitTestPoint(point.x - p.x, point.y - p.y, &trailing, &inside, &hit))) return 0;
        UINT32 pos = std::min(hit.textPosition + (trailing ? hit.length : 0), static_cast<UINT32>(preview.text.size()));
        // Не ставим каретку между \r и \n в многострочном тексте Win32 EDIT.
        if (pos > 0 && pos < preview.text.size() && preview.text[pos - 1] == L'\r' && preview.text[pos] == L'\n') --pos;
        return pos;
    }
    void SelectTextAt(D2D1_POINT_2F point, bool extend) {
        if (!extend) textAnchor = TextPosition(point);
        textCaret = TextPosition(point);
        SendMessageW(edit, EM_SETSEL, textAnchor, textCaret);
        SetFocus(edit);
        SyncEditPosition();
        ResetTextCaret();
    }
    void StartText(D2D1_POINT_2F point) {
        editingText = HitObject(point);
        if (editingText >= 0 && editingText < static_cast<int>(annotations.size()) && annotations[editingText]->tool == Tool::Text) {
            preview = *annotations[editingText];
            textSize = preview.fontSize;
            MarkAnnotationsDirty();
        } else {
            editingText = -1;
            preview = {Tool::Text, {point}, color, thickness, {}};
            preview.fontSize = textSize;
        }
        // EDIT обеспечивает нативный ввод, IME/Win+. и буфер текста; пустой регион полностью скрывает окно,
        // оставляя реальные экранные координаты рядом с кареткой, а видимую часть рисует DirectWrite.
        const SurfaceState* ownerSurface = SurfaceForPoint(preview.points.front());
        editParent = ownerSurface && ownerSurface->hwnd ? ownerSurface->hwnd : OverlayWindow();
        const int ox = ownerSurface ? ownerSurface->offsetX : 0;
        const int oy = ownerSurface ? ownerSurface->offsetY : 0;
        const int lx = std::max(0, static_cast<int>(std::lround(preview.points.front().x)) - ox);
        const int ly = std::max(0, static_cast<int>(std::lround(preview.points.front().y)) - oy);
        edit = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_MULTILINE | ES_AUTOVSCROLL | ES_AUTOHSCROLL,
            lx, ly, 1, 1, editParent, nullptr, instance, nullptr);
        if (!edit) {
            editParent = nullptr;
            editingText = -1;
            MarkAnnotationsDirty();
            throw LocalizedError(TextId::ErrorCouldNotStartTextInput);
        }
        if (HRGN emptyRgn = CreateRectRgn(0, 0, 0, 0)) {
            if (!SetWindowRgn(edit, emptyRgn, FALSE)) DeleteObject(emptyRgn);
        }
        SetWindowSubclass(edit, EditProc, 1, reinterpret_cast<DWORD_PTR>(this));
        SendMessageW(edit, EM_SETLIMITTEXT, 32767, 0);
        SetWindowTextW(edit, preview.text.c_str());
        SendMessageW(edit, EM_SETSEL, preview.text.size(), preview.text.size());
        UpdateTextFont();
        SetFocus(edit);
        HideCaret(edit);
        ReadText();
        RefreshCursor();
    }
    void CancelText() noexcept {
        if (!edit) return;
        const HWND previous = edit;
        edit = nullptr;
        editParent = nullptr;
        const bool hadCapture = textSelecting || textDragging;
        // Сбрасываем флаги жеста до ReleaseCapture, чтобы WM_CAPTURECHANGED не откатил позицию текста.
        textSelecting = false;
        textDragging = false;
        editingText = -1;
        DestroyWindow(previous);
        if (window) KillTimer(window, 1);
        textLayout.Reset();
        if (hadCapture) ReleaseCaptureSafe();
        MarkAnnotationsDirty();
        if (IsEditing()) RequestFrame();
    }
    void CommitText() {
        if (!edit) return;
        ReadText();
        const int replace = editingText;
        CancelText();
        SetFocus(OverlayWindow());
        if (replace >= 0 && replace < static_cast<int>(annotations.size()) && annotations[replace]->tool == Tool::Text) {
            const auto& original = *annotations[replace];
            if (original.text != preview.text || original.fontSize != preview.fontSize ||
                original.color != preview.color || Distance(original.points.front(), preview.points.front()) > 0.1f) {
                Remember();
                if (preview.text.empty()) annotations.erase(annotations.begin() + replace);
                else annotations[replace] = std::make_shared<const Annotation>(preview);
            }
        } else if (!preview.text.empty()) {
            Append(preview);
        }
        RefreshCursor(true);
        RequestFrame();
    }
    bool TextHasSelection() const {
        if (!edit) return false;
        DWORD start{}, end{};
        SendMessageW(edit, EM_GETSEL, reinterpret_cast<WPARAM>(&start), reinterpret_cast<LPARAM>(&end));
        return end > start;
    }
    static LRESULT CALLBACK EditProc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam, UINT_PTR, DWORD_PTR data) {
        if (message == WM_NCDESTROY) {
            RemoveWindowSubclass(hwnd, EditProc, 1);
            return DefSubclassProc(hwnd, message, wparam, lparam);
        }
        auto* self = reinterpret_cast<Impl*>(data);
        try {
            if ((message == WM_SYSKEYDOWN || message == WM_SYSKEYUP) && wparam == VK_MENU) { self->Modifier(wparam, message == WM_SYSKEYDOWN); return 0; }
            if (message == WM_COPY && self->Execute(EditorCommand::Copy, hwnd)) return 0;
            if (message == WM_KEYDOWN && self->EditorShortcut(wparam, hwnd)) return 0;
            if ((message == WM_KEYDOWN || message == WM_KEYUP) && wparam == VK_TAB) { self->Modifier(wparam, message == WM_KEYDOWN); return 0; }
            if (message == WM_CHAR && wparam == VK_TAB) return 0;
            if (message == WM_KEYDOWN && wparam == 'A' && (GetKeyState(VK_CONTROL) & 0x8000)) { SendMessageW(hwnd, EM_SETSEL, 0, -1); self->ReadText(); return 0; }
            if (message == WM_CHAR && wparam == 1) return 0;
            if (message == WM_KEYDOWN && wparam == VK_RETURN && !(GetKeyState(VK_SHIFT) & 0x8000)) { self->CommitText(); return 0; }
            if (message == WM_KEYDOWN && wparam == VK_ESCAPE) { self->CancelText(); SetFocus(self->OverlayWindow()); self->RefreshCursor(true); return 0; }
            if (message == WM_MOUSEWHEEL) { self->Wheel(GET_WHEEL_DELTA_WPARAM(wparam), GET_KEYSTATE_WPARAM(wparam)); self->RefreshCursor(); return 0; }
            const auto result = DefSubclassProc(hwnd, message, wparam, lparam);
            if (self->edit == hwnd && (message == WM_CHAR || message == WM_KEYDOWN || message == WM_PASTE ||
                                       message == WM_CUT || message == WM_CLEAR || message == WM_UNDO || message == WM_IME_COMPOSITION)) {
                self->ReadText(message == WM_KEYDOWN ? wparam : 0);
            }
            return result;
        } catch (const std::exception& error) {
            self->SafeError(error);
            return 0;
        } catch (...) {
            self->SafeUnknownError();
            return 0;
        }
    }

    bool HitAnnotation(const Annotation& a, D2D1_POINT_2F point) const {
        if (a.points.empty()) return false;
        const auto p = a.points.front(), q = a.points.back();
        const auto segment = [&](D2D1_POINT_2F start, D2D1_POINT_2F end) {
            const float dx = end.x - start.x, dy = end.y - start.y, length = dx * dx + dy * dy;
            const float t = length > 0.0001f ? std::clamp(((point.x - start.x) * dx + (point.y - start.y) * dy) / length, 0.0f, 1.0f) : 0;
            return Distance(point, D2D1::Point2F(start.x + t * dx, start.y + t * dy));
        };
        if (IsBrush(a.tool)) {
            if (!a.stroke || !a.stroke->geometry) return false;
            const D2D1_POINT_2F local{point.x - p.x, point.y - p.y};
            const auto& b = a.stroke->bounds;
            if (local.x < b.left - 4 || local.x > b.right + 4 || local.y < b.top - 4 || local.y > b.bottom + 4) return false;
            BOOL hit = FALSE;
            if (SUCCEEDED(a.stroke->geometry->FillContainsPoint(local, nullptr, &hit)) && hit) return true;
            if (SUCCEEDED(a.stroke->geometry->StrokeContainsPoint(local, 6.0f, nullptr, nullptr, &hit)) && hit) return true;
            return false;
        }
        if (a.tool == Tool::Fill && a.fill && !a.fill->mask.empty()) {
            const int x = static_cast<int>(std::floor(point.x - p.x));
            const int y = static_cast<int>(std::floor(point.y - p.y));
            return x >= 0 && y >= 0 && x < a.fill->width && y < a.fill->height && a.fill->mask[static_cast<size_t>(y) * static_cast<size_t>(a.fill->width) + static_cast<size_t>(x)] != 0;
        }
        const float tolerance = a.width / 2 + 3;
        const auto r = Normalize(p, q);
        if (a.tool == Tool::Line) return segment(p, q) <= tolerance;
        if (a.tool == Tool::Arrow) {
            if (segment(p, q) <= tolerance) return true;
            const float length = Distance(p, q);
            if (length < 0.01f) return false;
            const float dx = (q.x - p.x) / length, dy = (q.y - p.y) / length;
            const float head = std::min(std::max(12.0f, a.width * 4), length * 0.8f), half = head * 0.4f;
            const auto b = D2D1::Point2F(q.x - dx * head - dy * half, q.y - dy * head + dx * half);
            const auto c = D2D1::Point2F(q.x - dx * head + dy * half, q.y - dy * head - dx * half);
            const auto cross = [&](D2D1_POINT_2F u, D2D1_POINT_2F v) { return (point.x - v.x) * (u.y - v.y) - (u.x - v.x) * (point.y - v.y); };
            const float x = cross(q, b), y = cross(b, c), z = cross(c, q);
            return (x >= 0 && y >= 0 && z >= 0) || (x <= 0 && y <= 0 && z <= 0);
        }
        if (a.tool == Tool::Rectangle) {
            return segment(D2D1::Point2F(r.left, r.top), D2D1::Point2F(r.right, r.top)) <= tolerance ||
                   segment(D2D1::Point2F(r.right, r.top), D2D1::Point2F(r.right, r.bottom)) <= tolerance ||
                   segment(D2D1::Point2F(r.right, r.bottom), D2D1::Point2F(r.left, r.bottom)) <= tolerance ||
                   segment(D2D1::Point2F(r.left, r.bottom), D2D1::Point2F(r.left, r.top)) <= tolerance;
        }
        if (a.tool == Tool::Ellipse) {
            const float rx = (r.right - r.left) / 2, ry = (r.bottom - r.top) / 2;
            if (rx < 0.01f || ry < 0.01f) return false;
            const float nx = (point.x - (r.left + r.right) / 2) / rx, ny = (point.y - (r.top + r.bottom) / 2) / ry;
            return std::abs(std::sqrt(nx * nx + ny * ny) - 1) * std::min(rx, ry) <= tolerance;
        }
        if (a.tool == Tool::Number) return Distance(p, point) <= 18;
        if (a.tool == Tool::Text) {
            const auto layout = CreateTextLayout(a);
            if (!layout) return false;
            DWRITE_TEXT_METRICS metrics{};
            layout->GetMetrics(&metrics);
            return Inside(D2D1::RectF(p.x, p.y, p.x + metrics.widthIncludingTrailingWhitespace, p.y + metrics.height), point);
        }
        return Inside(r, point);
    }

    int HitObject(D2D1_POINT_2F point) const {
        for (int i = static_cast<int>(annotations.size()) - 1; i >= 0; --i) {
            const auto& a = *annotations[i];
            if (HitAnnotation(a, point)) return a.tool == Tool::Eraser ? -1 : i;
        }
        return -1;
    }

    void FillAt(D2D1_POINT_2F point) {
        const auto composite = Export();
        auto annotation = FillConnectedRegion(composite, static_cast<int>(point.x) - composite.x, static_cast<int>(point.y) - composite.y, color);
        if (annotation.fill) Append(std::move(annotation));
        RequestFrame();
    }

    void Down(D2D1_POINT_2F point, HWND sourceHwnd) {
        if (!IsEditing() || !HasCapture()) return;
        point.x = std::clamp(point.x, 0.0f, static_cast<float>(image.width));
        point.y = std::clamp(point.y, 0.0f, static_cast<float>(image.height));
        if (palette) { PaletteDown(point, sourceHwnd); return; }
        if (edit && !OverControls() && Inside(TextBounds(), point)) {
            mouse = point;
            if (picker) { textDragging = true; textDragStart = point; textOrigin = preview.points.front(); }
            else { SelectTextAt(point, (GetKeyState(VK_SHIFT) & 0x8000) != 0); textSelecting = true; }
            if (!headless) { captureHwnd = sourceHwnd ? sourceHwnd : window; SetCapture(captureHwnd); }
            RefreshCursor();
            return;
        }
        CommitText();
        mouse = point;
        if (!headless) snapShapes = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        if (Inside(CloseButton(), point)) {
            if (demo) DestroyWindow(window);
            else FinishCapture();
            return;
        }
        if (selected && !dragging) {
            const auto panel = Tools(), actions = Actions();
            if (Inside(panel, point)) {
                bool handled = false;
                for (int i = 0; i < ToolCount; ++i) {
                    if (Inside(ToolButton(i), point)) { SelectTool(static_cast<Tool>(i)); handled = true; break; }
                }
                if (!handled) {
                    if (Inside(UndoButton(false), point)) Execute(EditorCommand::Undo);
                    else if (Inside(UndoButton(true), point)) Execute(EditorCommand::Redo);
                    else if (Inside(ColorButton(), point)) OpenPalette(D2D1::Point2F(panel.right + 10, panel.top));
                }
                RequestFrame();
                return;
            }
            if (Inside(actions, point)) {
                constexpr std::array commands{EditorCommand::Copy, EditorCommand::Save, EditorCommand::Folder, EditorCommand::Close};
                const auto action = ActionAt(point);
                if (action >= 0) Execute(commands[action]);
                return;
            }
        }
        if (PickerAtMouse()) {
            const int x = std::clamp(static_cast<int>(point.x), 0, image.width - 1);
            const int y = std::clamp(static_cast<int>(point.y), 0, image.height - 1);
            color = SamplePixelRgb(x, y);
            RequestFrame();
            return;
        }

        const RECT priorVisual = selected ? SelectionPaintBounds() : RECT{};
        down = point;
        originalSelection = selection;
        selectedBefore = selected;
        handle = -1;
        if (selected) {
            const auto handles = Handles();
            for (int i = 0; i < 8; ++i) if (Distance(point, handles[i]) < 10) handle = i;
        }
        if (handle >= 0) {
            mode = Mode::Resizing;
        } else if (!selected || !Inside(selection, point)) {
            mode = Mode::Creating;
            selected = true;
            selection = Normalize(point, point);
        } else if (tool == Tool::Select) {
            object = HitObject(point);
            if (object >= 0) {
                mode = Mode::MovingObject;
                originalObject = *annotations[object];
                preview = originalObject;
            } else {
                mode = Mode::Moving;
            }
        } else if (tool == Tool::Eraser && (GetKeyState(VK_SHIFT) & 0x8000)) {
            const int hit = HitObject(point);
            if (hit >= 0) {
                Remember();
                annotations.erase(annotations.begin() + hit);
            }
            RequestFrame();
            return;
        } else if (tool == Tool::Fill) {
            FillAt(point);
            return;
        } else if (tool == Tool::Text) {
            StartText(point);
            RequestFrame();
            return;
        } else if (tool == Tool::Number) {
            Append({tool, {point}, color, thickness, std::to_wstring(NextNumber())});
            RequestFrame();
            return;
        } else {
            mode = Mode::Drawing;
            preview = {tool, {point}, color, thickness, {}};
            preview.pixelSize = pixelSize;
            if (IsBrush(tool)) {
                liveStroke.Begin(point, BrushRadius(thickness));
                liveInk.Reset();
            } else {
                preview.points.push_back(point);
            }
        }

        // Сохраняем прежние границы рамки, чтобы уже первый кадр сдвига/ресайза был частичным и быстрым.
        for (size_t i = 0; i < surfaces.size(); ++i) {
            auto& s = surfaces[i];
            s.pendingDrawDirty = {};
            if (mode == Mode::Moving || mode == Mode::Resizing) {
                s.previousFrameBounds = ToLocalClipped(s, priorVisual);
            } else if (mode == Mode::Creating) {
                if (i == 0) s.previousFrameBounds = {};
                else if (selectedBefore) s.previousFrameBounds = ToLocalClipped(s, priorVisual);
                else s.previousFrameBounds = ToLocalClipped(s, SelectionPaintBounds());
            } else {
                s.previousFrameBounds = {};
            }
        }
        hover = -1;
        dragging = true;
        if (!headless) {
            captureHwnd = sourceHwnd ? sourceHwnd : window;
            SetCapture(captureHwnd);
        }
        if (DraggingFrame()) RequestDragFrames();
        else if (mode == Mode::Drawing && IsBrush(preview.tool)) RequestBrushFrames();
        else RequestFrame();
    }

    bool DraggingFrame() const { return mode == Mode::Creating || mode == Mode::Moving || mode == Mode::Resizing; }

    D2D1_POINT_2F ConstrainSquare(D2D1_POINT_2F origin, D2D1_POINT_2F point) const noexcept {
        const float dx = point.x - origin.x;
        const float dy = point.y - origin.y;
        const float sx = dx < 0 ? -1.0f : 1.0f;
        const float sy = dy < 0 ? -1.0f : 1.0f;
        const float maxW = sx < 0 ? origin.x : static_cast<float>(image.width) - origin.x;
        const float maxH = sy < 0 ? origin.y : static_cast<float>(image.height) - origin.y;
        const float size = std::min({std::max(std::abs(dx), std::abs(dy)), maxW, maxH});
        return D2D1::Point2F(origin.x + sx * size, origin.y + sy * size);
    }

    void UpdateSelection(D2D1_POINT_2F point) {
        const float dx = point.x - down.x, dy = point.y - down.y;
        if (mode == Mode::Creating) {
            selection = Normalize(down, snapShapes ? ConstrainSquare(down, point) : point);
        } else if (mode == Mode::Moving) {
            const float width = originalSelection.right - originalSelection.left;
            const float height = originalSelection.bottom - originalSelection.top;
            const float maxX = std::max(0.0f, static_cast<float>(image.width) - width);
            const float maxY = std::max(0.0f, static_cast<float>(image.height) - height);
            const float x = std::clamp(originalSelection.left + dx, 0.0f, maxX);
            const float y = std::clamp(originalSelection.top + dy, 0.0f, maxY);
            selection = D2D1::RectF(x, y, x + width, y + height);
        } else if (mode == Mode::Resizing) {
            if (snapShapes) {
                const bool corner = handle == 0 || handle == 2 || handle == 4 || handle == 6;
                if (corner) {
                    const D2D1_POINT_2F anchor{
                        (handle == 0 || handle == 6) ? originalSelection.right : originalSelection.left,
                        (handle == 0 || handle == 2) ? originalSelection.bottom : originalSelection.top
                    };
                    selection = Normalize(anchor, ConstrainSquare(anchor, point));
                } else if (handle == 1 || handle == 5) {
                    const float ay = handle == 1 ? originalSelection.bottom : originalSelection.top;
                    const float ry = point.y - ay;
                    const float sy = ry < 0 ? -1.0f : 1.0f;
                    const float maxH = sy < 0 ? ay : static_cast<float>(image.height) - ay;
                    const float side = std::min({std::abs(ry), maxH, static_cast<float>(image.width)});
                    const float cx = std::round((originalSelection.left + originalSelection.right) * 0.5f);
                    const float left = std::clamp(std::round(cx - side * 0.5f), 0.0f, std::max(0.0f, static_cast<float>(image.width) - side));
                    selection = Normalize(D2D1::Point2F(left, ay), D2D1::Point2F(left + side, ay + sy * side));
                } else {
                    const float ax = handle == 7 ? originalSelection.right : originalSelection.left;
                    const float rx = point.x - ax;
                    const float sx = rx < 0 ? -1.0f : 1.0f;
                    const float maxW = sx < 0 ? ax : static_cast<float>(image.width) - ax;
                    const float side = std::min({std::abs(rx), maxW, static_cast<float>(image.height)});
                    const float cy = std::round((originalSelection.top + originalSelection.bottom) * 0.5f);
                    const float top = std::clamp(std::round(cy - side * 0.5f), 0.0f, std::max(0.0f, static_cast<float>(image.height) - side));
                    selection = Normalize(D2D1::Point2F(ax, top), D2D1::Point2F(ax + sx * side, top + side));
                }
            } else {
                auto r = originalSelection;
                if (handle == 0 || handle == 6 || handle == 7) r.left = point.x;
                if (handle == 2 || handle == 3 || handle == 4) r.right = point.x;
                if (handle == 0 || handle == 1 || handle == 2) r.top = point.y;
                if (handle == 4 || handle == 5 || handle == 6) r.bottom = point.y;
                selection = Normalize(D2D1::Point2F(r.left, r.top), D2D1::Point2F(r.right, r.bottom));
            }
        }
    }

    void SampleFramePointer() {
        if (headless || !captureHwnd || GetCapture() != captureHwnd || surfaces.empty()) return;
        const int primary = GetSystemMetrics(SM_SWAPBUTTON) ? VK_RBUTTON : VK_LBUTTON;
        if (!(GetAsyncKeyState(primary) & 0x8000)) return;
        POINT position{};
        if (!GetCursorPos(&position) || !ScreenToClient(surfaces[0].hwnd, &position)) return;
        const float vx = static_cast<float>(position.x + surfaces[0].offsetX);
        const float vy = static_cast<float>(position.y + surfaces[0].offsetY);
        mouse = D2D1::Point2F(
            std::clamp(vx, 0.0f, static_cast<float>(image.width)),
            std::clamp(vy, 0.0f, static_cast<float>(image.height)));
        snapShapes = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
        UpdateSelection(mouse);
    }

    void Move(D2D1_POINT_2F point) {
        if (!IsEditing() || !HasCapture()) return;
        if (textDragging) {
            mouse = point;
            preview.points.front() = D2D1::Point2F(
                std::clamp(textOrigin.x + point.x - textDragStart.x, 0.0f, static_cast<float>(image.width)),
                std::clamp(textOrigin.y + point.y - textDragStart.y, 0.0f, static_cast<float>(image.height)));
            SyncEditPosition();
            RequestFrame();
            return;
        }
        if (textSelecting) { mouse = point; SelectTextAt(point, true); return; }
        if (paletteDrag) { mouse = point; PaletteValue(point); return; }
        point.x = std::clamp(point.x, 0.0f, static_cast<float>(image.width));
        point.y = std::clamp(point.y, 0.0f, static_cast<float>(image.height));
        const RECT oldHoverBounds = dragging ? RECT{} : HoverPaintBounds();
        mouse = point;
        if (dragging) {
            const float dx = point.x - down.x, dy = point.y - down.y;
            if (DraggingFrame()) {
                UpdateSelection(point);
                RequestDragFrames();
                return;
            }
            if (mode == Mode::Drawing) {
                if (IsBrush(preview.tool)) {
                    liveStroke.Add(point, BrushRadius(thickness));
                    RequestBrushFrames();
                    return;
                }
                preview.points.back() = ConstrainEndpoint(down, point, preview.tool);
            } else if (mode == Mode::MovingObject && object >= 0) {
                preview = originalObject;
                for (auto& p : preview.points) { p.x += dx; p.y += dy; }
            }
            RequestFrame(true);
            return;
        }
        const int nextHover = HoverAt(point);
        const bool changed = nextHover != hover;
        hover = nextHover;
        if (changed) {
            const RECT newHoverBounds = HoverPaintBounds();
            RECT dirty{};
            UnionRect(&dirty, &oldHoverBounds, &newHoverBounds);
            if (!IsRectEmpty(&dirty)) RequestFrame(true, &dirty);
            if (!palette) RequestOverlayFrames();
        } else if (!palette) {
            if (hover >= 0 && hover <= ToolCount + 2) {
                const RECT newHoverBounds = HoverPaintBounds();
                if (!EqualRect(&oldHoverBounds, &newHoverBounds)) {
                    RECT dirty{};
                    UnionRect(&dirty, &oldHoverBounds, &newHoverBounds);
                    if (!IsRectEmpty(&dirty)) RequestFrame(true, &dirty);
                }
            }
            RequestOverlayFrames();
        }
    }

    void Up(D2D1_POINT_2F point) {
        if (!IsEditing() || !HasCapture()) return;
        if (textDragging) { Move(point); textDragging = false; ReleaseCaptureSafe(); SetFocus(edit); RefreshCursor(); return; }
        if (textSelecting) { SelectTextAt(point, true); textSelecting = false; ReleaseCaptureSafe(); return; }
        if (paletteDrag) { mouse = point; PaletteValue(point); paletteDrag = 0; ReleaseCaptureSafe(); return; }
        if (!dragging) return;
        Move(point);
        if (mode == Mode::Drawing) {
            if (IsBrush(preview.tool)) {
                EnsureSharedResources();
                ComPtr<ID2D1DeviceContext2> ctx2;
                if (renderer.Context() && SUCCEEDED(renderer.Context()->QueryInterface(IID_PPV_ARGS(&ctx2))) && ctx2) {
                    preview.stroke = liveStroke.Finish(factory.Get(), ctx2.Get(), inkStyle.Get());
                }
                if (preview.stroke) Append(std::move(preview));
            } else {
                Append(std::move(preview));
            }
        } else if (mode == Mode::MovingObject && object >= 0 && object < static_cast<int>(annotations.size()) && Distance(point, down) > 0.1f) {
            Remember();
            annotations[object] = std::make_shared<const Annotation>(preview);
        }
        liveStroke.Reset();
        liveInk.Reset();
        dragging = false;
        mode = Mode::None;
        ReleaseCaptureSafe();
        if (selection.right - selection.left < 2 || selection.bottom - selection.top < 2) selected = false;
        RequestFrame();
    }

    void CancelPointerInteraction() {
        if (!dragging && !textDragging && !textSelecting && !paletteDrag) return;
        if (dragging) {
            selection = originalSelection;
            selected = selectedBefore;
            liveStroke.Reset();
            liveInk.Reset();
            preview = {};
        }
        if (textDragging) preview.points.front() = textOrigin;
        dragging = textDragging = textSelecting = false;
        paletteDrag = 0;
        mode = Mode::None;
        ReleaseCaptureSafe();
        RefreshCursor();
        RequestFrame();
    }

    void Key(WPARAM key) {
        if (!IsEditing() || !HasCapture()) return;
        const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
        if (palette) { if (key == VK_ESCAPE || key == VK_RETURN) ClosePalette(); return; }
        if (key == VK_ESCAPE) {
            if (dragging) CancelPointerInteraction();
            else Execute(EditorCommand::Close);
            return;
        }
        if (dragging) return;
        if (EditorShortcut(key, window)) return;
        if (key == 'P' && !ctrl) SelectTool(Tool::Pen);
        else if (key == 'A' && !ctrl) SelectTool(Tool::Arrow);
        else if (key == 'T' && !ctrl) SelectTool(Tool::Text);
        else if (key >= '1' && key <= '9' && !ctrl) SelectTool(static_cast<Tool>(key - '1'));
        RequestFrame();
    }

    void Wheel(int delta, UINT modifiers) {
        if (!IsEditing() || !HasCapture()) return;
        RefreshCursor(true);
        wheelRemainder += delta;
        const int steps = wheelRemainder / WHEEL_DELTA;
        wheelRemainder %= WHEEL_DELTA;
        if (!steps) return;
        if (modifiers & MK_SHIFT) {
            if (dragging || paletteDrag || textSelecting || textDragging) return;
            CommitText();
            if (palette) ClosePalette();
            const int next = (static_cast<int>(tool) - steps % ToolCount + ToolCount) % ToolCount;
            SelectTool(static_cast<Tool>(next));
            RefreshCursor(true);
            RequestFrame();
            return;
        }
        if (palette) {
            if (Inside(ColorField(), mouse) || OnBrightness(mouse)) {
                value = std::clamp(value + steps * 0.04f, 0.0f, 1.0f);
                color = ui::HsvToRgb(hue, saturation, value);
                SyncHex();
                RequestFrame();
            }
            return;
        }
        if (edit || tool == Tool::Text) {
            textSize = std::clamp(textSize + steps * 2, 8.0f, 192.0f);
            if (edit) { preview.fontSize = textSize; UpdateTextFont(); }
            RequestFrame();
            return;
        }
        if (tool == Tool::Pixelate) {
            pixelSize = std::clamp(pixelSize + steps * 2, 2, 96);
            if (mode == Mode::Drawing && preview.tool == Tool::Pixelate) preview.pixelSize = pixelSize;
        } else {
            const float next = std::clamp(thickness + steps, 1.0f, 128.0f);
            if (next == thickness) return;
            thickness = next;
            if (mode == Mode::Drawing) {
                if (IsBrush(preview.tool)) {
                    liveStroke.Add(mouse, BrushRadius(thickness));
                    RequestBrushFrames();
                    return;
                }
                preview.width = thickness;
            }
        }
        RequestFrame();
    }

    D2D1_POINT_2F ConstrainEndpoint(D2D1_POINT_2F origin, D2D1_POINT_2F point, Tool shape) const {
        if (!snapShapes) return point;
        if (shape == Tool::Rectangle || shape == Tool::Ellipse) {
            return ConstrainSquare(origin, point);
        }
        float dx = point.x - origin.x, dy = point.y - origin.y;
        if (shape == Tool::Line || shape == Tool::Arrow) {
            constexpr float step = std::numbers::pi_v<float> / 4;
            const float angle = std::round(std::atan2(dy, dx) / step) * step;
            const float length = std::sqrt(dx * dx + dy * dy);
            dx = std::cos(angle) * length;
            dy = std::sin(angle) * length;
            float scale = 1;
            if (std::abs(dx) > 0.0001f) scale = std::min(scale, (dx < 0 ? origin.x : image.width - origin.x) / std::abs(dx));
            if (std::abs(dy) > 0.0001f) scale = std::min(scale, (dy < 0 ? origin.y : image.height - origin.y) / std::abs(dy));
            return D2D1::Point2F(origin.x + dx * scale, origin.y + dy * scale);
        }
        return point;
    }

    D2D1_RECT_F CloseButton() const {
        const RECT primary = PrimaryRect();
        const float s = PrimaryUiScale();
        return D2D1::RectF(static_cast<float>(primary.right) - 44.0f * s, static_cast<float>(primary.top) + 12.0f * s,
            static_cast<float>(primary.right) - 12.0f * s, static_cast<float>(primary.top) + 44.0f * s);
    }
    int HandleAtMouse() const {
        if (!ToolsVisible() || dragging) return -1;
        const auto handles = Handles();
        const float radius = 10.0f * UiScaleFor(selection);
        for (int i = 0; i < 8; ++i) if (Distance(mouse, handles[i]) < radius) return i;
        return -1;
    }
    bool OverControls() const { return Inside(CloseButton(), mouse) || (ToolsVisible() && (Inside(Tools(), mouse) || Inside(Actions(), mouse))); }
    bool CanvasAtMouse() const { return IsEditing() && mouseInside && !palette && !edit && (mode == Mode::Drawing || (!dragging && !OverControls() && HandleAtMouse() < 0)); }
    bool PickerAtMouse() const { return CanvasAtMouse() && !dragging && (picker || tool == Tool::Eyedropper); }
    bool BrushAtMouse() const {
        return CanvasAtMouse() && selected && !PickerAtMouse() && (mode == Mode::None || mode == Mode::Drawing) &&
               (mode == Mode::Drawing || Inside(selection, mouse)) &&
               (tool == Tool::Pen || tool == Tool::Eraser || tool == Tool::Pixelate || tool == Tool::Line ||
                tool == Tool::Arrow || tool == Tool::Rectangle || tool == Tool::Ellipse);
    }
    bool ToolPointerAtMouse() const {
        return BrushAtMouse() || PickerAtMouse() ||
               (CanvasAtMouse() && selected && Inside(selection, mouse) && (tool == Tool::Fill || tool == Tool::Number || tool == Tool::Eraser));
    }
    bool InteractiveAtMouse() const {
        if (palette) {
            if (Inside(PaletteClose(), mouse) || Inside(ColorField(), mouse) || OnBrightness(mouse)) return true;
            for (int i = 0; i < 24; ++i) if (Inside(ColorCell(i), mouse)) return true;
            for (int i = 0; i < 12; ++i) if (Inside(ColorCell(i, true), mouse) || (customColors[i] && Inside(ColorDelete(i), mouse))) return true;
            return false;
        }
        if (dragging) return false;
        if (mode != Mode::Creating && Inside(CloseButton(), mouse)) return true;
        if (!ToolsVisible() || dragging) return false;
        for (int i = 0; i < ToolCount; ++i) if (Inside(ToolButton(i), mouse)) return true;
        if (Inside(ColorButton(), mouse) || (!undoStack.empty() && Inside(UndoButton(false), mouse)) || (!redoStack.empty() && Inside(UndoButton(true), mouse))) return true;
        if (Inside(Actions(), mouse)) return ActionAt(mouse) >= 0;
        return false;
    }
    HCURSOR CursorAtMouse() const {
        if (edit && (textDragging || (picker && !OverControls() && Inside(TextBounds(), mouse)))) return LoadCursorW(nullptr, IDC_SIZEALL);
        if (edit && (textSelecting || (!OverControls() && Inside(TextBounds(), mouse)))) return LoadCursorW(nullptr, IDC_IBEAM);
        if (hexEdit && Inside(D2D1::RectF(paletteBounds.left + 31.0f * paletteScale, paletteBounds.top + 283.0f * paletteScale,
                paletteBounds.left + 107.0f * paletteScale, paletteBounds.top + 305.0f * paletteScale), mouse))
            return LoadCursorW(nullptr, IDC_IBEAM);
        if (InteractiveAtMouse()) return cursors.Hand();
        if (palette) return cursors.Arrow();
        if (dragging && (mode == Mode::Moving || mode == Mode::MovingObject)) return LoadCursorW(nullptr, IDC_SIZEALL);
        const int grip = mode == Mode::Resizing ? handle : HandleAtMouse();
        if (grip >= 0) return LoadCursorW(nullptr, grip == 0 || grip == 4 ? IDC_SIZENWSE : grip == 2 || grip == 6 ? IDC_SIZENESW : grip == 1 || grip == 5 ? IDC_SIZENS : IDC_SIZEWE);
        // Отрисованный указатель инструмента заменяет системную стрелку на холсте.
        if (ToolPointerAtMouse()) return nullptr;
        if (CanvasAtMouse() && selected && Inside(selection, mouse)) {
            if (tool == Tool::Text) return LoadCursorW(nullptr, IDC_IBEAM);
            if (tool == Tool::Select) return LoadCursorW(nullptr, IDC_SIZEALL);
        }
        return cursors.Arrow();
    }
    void RefreshCursor(bool readPosition = false, bool forceSet = false) {
        if (!IsEditing() || headless) return;
        if (readPosition && !surfaces.empty()) {
            POINT screenPos{};
            GetCursorPos(&screenPos);
            POINT local0 = screenPos;
            ScreenToClient(surfaces[0].hwnd, &local0);
            mouse = D2D1::Point2F(static_cast<float>(local0.x + surfaces[0].offsetX), static_cast<float>(local0.y + surfaces[0].offsetY));
            HWND insideHwnd = nullptr;
            for (const auto& s : surfaces) {
                if (!s.hwnd) continue;
                POINT pt = screenPos;
                ScreenToClient(s.hwnd, &pt);
                RECT bounds{};
                GetClientRect(s.hwnd, &bounds);
                if (PtInRect(&bounds, pt)) { insideHwnd = s.hwnd; break; }
            }
            if (insideHwnd && (!mouseInside || hoverSurfaceHwnd != insideHwnd)) {
                TRACKMOUSEEVENT tracking{sizeof(tracking), TME_LEAVE, insideHwnd, 0};
                TrackMouseEvent(&tracking);
            }
            mouseInside = insideHwnd != nullptr;
            hoverSurfaceHwnd = insideHwnd;
        }
        if (mouseInside || dragging) {
            const HCURSOR desired = CursorAtMouse();
            if (forceSet || !cursorApplied || desired != lastCursor) {
                SetCursor(desired);
                lastCursor = desired;
                cursorApplied = true;
            }
        }
    }
    void Modifier(WPARAM key, bool pressed) {
        if (key == VK_MENU || key == VK_LMENU || key == VK_RMENU) {
            if (picker == pressed) return;
            picker = pressed;
        } else if (key == VK_SHIFT || key == VK_LSHIFT || key == VK_RSHIFT) {
            if (snapShapes == pressed) return;
            snapShapes = pressed;
            if (mode == Mode::Drawing && !IsBrush(preview.tool)) {
                Move(mouse);
                return;
            }
            if (dragging && (mode == Mode::Creating || mode == Mode::Resizing)) {
                UpdateSelection(mouse);
                RequestDragFrames();
                RefreshCursor(false, true);
                return;
            }
        } else if (key == VK_TAB) {
            if (guides == pressed) return;
            guides = pressed;
        } else {
            return;
        }
        RefreshCursor(!dragging, true);
        RequestFrame();
    }

    void PaintToolPointer(ID2D1RenderTarget* canvas, ID2D1SolidColorBrush* paint, ui::Icon icon) {
        if (icon == ui::Icon::Eyedropper) {
            const float x = static_cast<float>(std::clamp(static_cast<int>(mouse.x), 0, std::max(0, image.width - 1))) + 0.5f;
            const float y = static_cast<float>(std::clamp(static_cast<int>(mouse.y), 0, std::max(0, image.height - 1))) + 0.5f;
            const auto antialias = canvas->GetAntialiasMode();
            canvas->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);
            for (int i = 0; i < 2; ++i) {
                SetColor(paint, i ? 0xffffff : 0x06090f);
                const float width = i ? 1.0f : 3.0f;
                canvas->DrawLine(D2D1::Point2F(x - 9, y), D2D1::Point2F(x - 4, y), paint, width);
                canvas->DrawLine(D2D1::Point2F(x + 4, y), D2D1::Point2F(x + 9, y), paint, width);
                canvas->DrawLine(D2D1::Point2F(x, y - 9), D2D1::Point2F(x, y - 4), paint, width);
                canvas->DrawLine(D2D1::Point2F(x, y + 4), D2D1::Point2F(x, y + 9), paint, width);
            }
            SetColor(paint, 0x06090f);
            canvas->FillRectangle(D2D1::RectF(x - 1.5f, y - 1.5f, x + 1.5f, y + 1.5f), paint);
            SetColor(paint, 0xffffff);
            canvas->FillRectangle(D2D1::RectF(x - 0.5f, y - 0.5f, x + 0.5f, y + 0.5f), paint);
            canvas->SetAntialiasMode(antialias);
        }
        if (icon == ui::Icon::Eraser && snapShapes) {
            SetColor(paint, 0x06090f);
            canvas->FillEllipse(D2D1::Ellipse(mouse, 2.6f, 2.6f), paint);
            SetColor(paint, 0xffffff);
            canvas->FillEllipse(D2D1::Ellipse(mouse, 1.1f, 1.1f), paint);
        }
        const auto r = D2D1::RectF(mouse.x + 12, mouse.y - 21, mouse.x + 28, mouse.y - 5);
        Icon(canvas, paint, icon, D2D1::RectF(r.left + 1, r.top + 1, r.right + 1, r.bottom + 1), 0x080d16);
        Icon(canvas, paint, icon, r, 0xebebe8);
        if (icon == ui::Icon::Eraser && snapShapes) {
            const auto trash = D2D1::RectF(r.right - 4, r.bottom - 8, r.right + 8, r.bottom + 4);
            Icon(canvas, paint, ui::Icon::Trash, D2D1::RectF(trash.left + 1, trash.top + 1, trash.right + 1, trash.bottom + 1), 0x080d16);
            Icon(canvas, paint, ui::Icon::Trash, trash, 0xffa8b6);
        }
    }
    int NextNumber() const {
        int number = 1;
        for (const auto& a : annotations) if (a->tool == Tool::Number) ++number;
        return number;
    }
    void PaintPlacementReticle(ID2D1RenderTarget* canvas, ID2D1SolidColorBrush* paint, float inner, float outer) const {
        const auto previous = canvas->GetAntialiasMode();
        canvas->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);
        for (int pass = 0; pass < 2; ++pass) {
            SetColor(paint, pass ? 0xffffff : 0x06090f);
            const float width = pass ? 1.0f : 3.0f;
            canvas->DrawLine(D2D1::Point2F(mouse.x - outer, mouse.y), D2D1::Point2F(mouse.x - inner, mouse.y), paint, width);
            canvas->DrawLine(D2D1::Point2F(mouse.x + inner, mouse.y), D2D1::Point2F(mouse.x + outer, mouse.y), paint, width);
            canvas->DrawLine(D2D1::Point2F(mouse.x, mouse.y - outer), D2D1::Point2F(mouse.x, mouse.y - inner), paint, width);
            canvas->DrawLine(D2D1::Point2F(mouse.x, mouse.y + inner), D2D1::Point2F(mouse.x, mouse.y + outer), paint, width);
        }
        SetColor(paint, 0x06090f);
        canvas->FillEllipse(D2D1::Ellipse(mouse, 2.5f, 2.5f), paint);
        SetColor(paint, 0xffffff);
        canvas->FillEllipse(D2D1::Ellipse(mouse, 1.0f, 1.0f), paint);
        canvas->SetAntialiasMode(previous);
    }
    void PaintBrushPreview(ID2D1RenderTarget* canvas, ID2D1SolidColorBrush* paint, const SurfaceState& s) {
        if (!BrushAtMouse()) {
            if (ToolPointerAtMouse() && !PickerAtMouse()) {
                if (tool == Tool::Number) {
                    Annotation stamp{Tool::Number, {mouse}, color, thickness, std::to_wstring(NextNumber())};
                    DrawAnnotation(canvas, paint, stamp, s.background.Get(), {static_cast<float>(s.offsetX), static_cast<float>(s.offsetY)});
                    PaintPlacementReticle(canvas, paint, 18, 24);
                } else if (tool == Tool::Fill) {
                    PaintPlacementReticle(canvas, paint, 4, 11);
                }
                PaintToolPointer(canvas, paint, static_cast<ui::Icon>(tool));
            }
            return;
        }
        const float size = tool == Tool::Pixelate ? static_cast<float>(pixelSize) : thickness;
        const float radius = std::max(0.5f, size / 2);
        for (int i = 0; i < 2; ++i) {
            SetColor(paint, i ? 0xffffff : 0x06090f);
            const float width = i ? 1.0f : 3.0f;
            if (tool == Tool::Pixelate) canvas->DrawRectangle(D2D1::RectF(mouse.x - radius, mouse.y - radius, mouse.x + radius, mouse.y + radius), paint, width);
            else canvas->DrawEllipse(D2D1::Ellipse(mouse, radius, radius), paint, width);
        }
        PaintToolPointer(canvas, paint, static_cast<ui::Icon>(tool));
        const auto label = std::to_wstring(tool == Tool::Pixelate ? pixelSize : static_cast<int>(thickness)) + L" px";
        Label(canvas, paint, label, D2D1::RectF(mouse.x + radius + 8, mouse.y + radius + 6, mouse.x + radius + 80, mouse.y + radius + 31), 0xffffff, true);
    }

    void ShowTrayMenu() {
        if (menuTracking || folderDialogOpen ||
            state == SessionState::Capturing || state == SessionState::Exporting || state == SessionState::Closing) return;
        const auto captureLabel = std::wstring(Text(TextId::ScreenCapture2)) + L"\t" + HotkeyName();
        HMENU menu = CreatePopupMenu();
        if (!menu) return;
        enum { CaptureItem = 1, SettingsItem, FolderItem, ExitItem };
        const UINT idleFlag = state == SessionState::Idle ? MF_STRING : (MF_STRING | MF_GRAYED);
        AppendMenuW(menu, idleFlag, CaptureItem, captureLabel.c_str());
        AppendMenuW(menu, idleFlag, SettingsItem, Text(TextId::Settings));
        AppendMenuW(menu, idleFlag, FolderItem, Text(TextId::SaveFolder2));
        AppendMenuW(menu, MF_STRING, ExitItem, Text(TextId::Exit));
        POINT point{};
        GetCursorPos(&point);
        HWND owner = settingsWindow && IsWindowVisible(settingsWindow) ? settingsWindow : (IsEditing() ? OverlayWindow() : window);
        SetForegroundWindow(owner);
        menuTracking = true;
        const UINT choice = TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON, point.x, point.y, owner, nullptr);
        menuTracking = false;
        DestroyMenu(menu);
        PostMessageW(owner, WM_NULL, 0, 0);
        MarkUiDismissed();
        if (captureAfterMenu) { captureAfterMenu = false; if (state == SessionState::Idle) Capture(false, true); }
        else if (choice == CaptureItem && state == SessionState::Idle) Capture(true, true);
        else if (choice == SettingsItem && state == SessionState::Idle) ShowSettings();
        else if (choice == FolderItem && state == SessionState::Idle) { ShowSettings(); SettingsAction(IDC_CHOOSE_FOLDER); }
        else if (choice == ExitItem) DestroyWindow(window);
    }

    void SetLanguage(Language chosen) {
        if (!WriteSettingsIni(settingsFile, {{L"Language", chosen == Language::Russian ? L"ru" : L"en"}}))
            throw LocalizedError(TextId::ErrorCouldNotSaveSettingsNextToTheExe);
        language = chosen;
        LoadLanguage();
        settingsStatus.clear();
    }

    void RefreshSettings() {
        if (!settingsWindow) return;
        HWND dlg = settingsWindow;
        SetWindowTextW(dlg, Text(TextId::Settings));
        const auto label = [&](int id, TextId text) { SetDlgItemTextW(dlg, id, Text(text)); };
        label(IDC_TITLE, TextId::Settings);
        label(IDC_SUBTITLE, TextId::SparkshotCaptureSavingAndStartup);
        label(IDCANCEL, TextId::Close);
        label(IDC_CAPTURE_TITLE, TextId::ScreenCapture2);
        label(IDC_CAPTURE_HINT, hotkeyAvailable ? TextId::ShortcutStartsAreaSelection : TextId::ShortcutIsInUseChooseAnother);
        SetDlgItemTextW(dlg, IDC_HOTKEY_VALUE, choosingHotkey ? Text(TextId::PressANewShortcut) : HotkeyName().c_str());
        label(IDC_CHANGE_KEY, TextId::Change);
        label(IDC_SAVE_TITLE, TextId::Saving);
        label(IDC_FOLDER_HINT, TextId::ScreenshotFolderScreenshotNumberPng);
        label(IDC_CHOOSE_FOLDER, TextId::Choose);
        SetDlgItemTextW(dlg, IDC_FOLDER_PATH, folder.c_str());
        label(IDC_STARTUP_TITLE, TextId::Startup);
        const auto startupHint = startupHere ? TextId::OnLaunchThisCopyWhenYouSignInToWindows
            : startupCommand.empty() ? TextId::OffUseTheSwitchOnTheRight
            : TextId::AnotherCopyTurnOnToReplaceItsPath;
        label(IDC_STARTUP_HINT, startupHint);
        label(IDC_STARTUP, startupHint);
        label(IDC_LOCATION_LABEL, TextId::ApplicationLocation);
        SetDlgItemTextW(dlg, IDC_EXE_PATH, executable.c_str());
        const bool other = !startupCommand.empty() && !startupHere;
        label(IDC_STARTUP_DETAIL, other ? TextId::YouCanDisableTheOldEntry : TextId::StartQuietlyInTheTrayWithoutCapturing);
        label(IDC_DISABLE_OLD, TextId::Disable);
        ShowWindow(GetDlgItem(dlg, IDC_DISABLE_OLD), other ? SW_SHOW : SW_HIDE);
        SetDlgItemTextW(dlg, IDC_STATUS, settingsStatus.c_str());
        RedrawWindow(dlg, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN);
    }

    void ApplySettingsWindowChrome(HWND dlg) noexcept {
        if (!dlg) return;
        if (HICON bigIcon = LoadIconW(instance, MAKEINTRESOURCEW(101))) {
            SendMessageW(dlg, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(bigIcon));
        }
        if (trayIcon) {
            SendMessageW(dlg, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(trayIcon));
        }
        const BOOL dark = settingsView.HighContrast() ? FALSE : TRUE;
        DwmSetWindowAttribute(dlg, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
        const DWM_WINDOW_CORNER_PREFERENCE corner = DWMWCP_ROUND;
        DwmSetWindowAttribute(dlg, DWMWA_WINDOW_CORNER_PREFERENCE, &corner, sizeof(corner));
        const COLORREF border = settingsView.HighContrast() ? DWMWA_COLOR_DEFAULT : RGB(59, 59, 59);
        DwmSetWindowAttribute(dlg, DWMWA_BORDER_COLOR, &border, sizeof(border));
    }

    void CenterSettingsWindow(HWND dlg) noexcept {
        POINT point{};
        GetCursorPos(&point);
        MONITORINFO monitor{sizeof(monitor)};
        if (!GetMonitorInfoW(MonitorFromPoint(point, MONITOR_DEFAULTTONEAREST), &monitor)) return;
        RECT r{};
        GetWindowRect(dlg, &r);
        SetWindowPos(dlg, nullptr,
            std::max(monitor.rcWork.left, (monitor.rcWork.left + monitor.rcWork.right - (r.right - r.left)) / 2),
            std::max(monitor.rcWork.top, (monitor.rcWork.top + monitor.rcWork.bottom - (r.bottom - r.top)) / 2),
            0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    }

    void ShowSettings() {
        if (state != SessionState::Idle) return;
        ReadStartup();
        settingsView.RefreshTheme();
        if (!settingsWindow) {
            if (!CreateDialogParamW(instance, MAKEINTRESOURCEW(IDD_SETTINGS), nullptr, SettingsProc, reinterpret_cast<LPARAM>(this)))
                throw std::runtime_error("CreateDialogParamW failed");
            CenterSettingsWindow(settingsWindow);
        } else {
            RECT r{};
            if (GetWindowRect(settingsWindow, &r) && !MonitorFromRect(&r, MONITOR_DEFAULTTONULL)) {
                CenterSettingsWindow(settingsWindow);
            }
            ApplySettingsWindowChrome(settingsWindow);
        }
        const BOOL disableTransitions = FALSE;
        DwmSetWindowAttribute(settingsWindow, DWMWA_TRANSITIONS_FORCEDISABLED, &disableTransitions, sizeof(disableTransitions));
        RefreshSettings();
        ShowWindow(settingsWindow, SW_SHOW);
        SetForegroundWindow(settingsWindow);
    }

    void CloseSettings() {
        choosingHotkey = false;
        settingsStatus.clear();
        const bool wasVisible = settingsWindow && IsWindowVisible(settingsWindow);
        if (settingsWindow) ShowWindow(settingsWindow, SW_HIDE);
        settingsView.ReleaseResources();
        if (wasVisible) MarkUiDismissed();
    }

    void SettingsAction(int id) {
        if (id == IDCANCEL) { CloseSettings(); return; }
        if (choosingHotkey) { choosingHotkey = false; settingsStatus.clear(); }
        switch (id) {
        case IDC_ENGLISH: SetLanguage(Language::English); break;
        case IDC_RUSSIAN: SetLanguage(Language::Russian); break;
        case IDC_STARTUP: SetStartup(!startupHere); break;
        case IDC_DISABLE_OLD: SetStartup(false); break;
        case IDC_CHOOSE_FOLDER: ChooseFolder(settingsWindow); break;
        case IDC_CHANGE_KEY:
        case IDC_HOTKEY_VALUE:
            choosingHotkey = true;
            settingsStatus = Text(TextId::PressAKeyOrShortcutEGPrintScreenOrCtrlAltSEscCan);
            break;
        default: return;
        }
        RefreshSettings();
    }

    bool DialogInput(MSG& msg) {
        if (!settingsWindow || !IsWindowVisible(settingsWindow) ||
            (msg.hwnd != settingsWindow && !IsChild(settingsWindow, msg.hwnd))) return false;
        const bool keyDown = msg.message == WM_KEYDOWN || msg.message == WM_SYSKEYDOWN;
        if (choosingHotkey && (keyDown || (msg.message == WM_KEYUP && msg.wParam == VK_SNAPSHOT))) {
            try { HotkeyInput(msg.wParam); }
            catch (const std::exception& error) { SettingsError(error); }
            catch (...) { SafeUnknownError(); }
            return true;
        }
        if (keyDown && msg.wParam == VK_F2) { SendMessageW(settingsWindow, WM_COMMAND, IDC_CHOOSE_FOLDER, 0); return true; }
        if (msg.message == WM_KEYDOWN && !(msg.lParam & 0x40000000) && msg.wParam == VK_RETURN && msg.hwnd != settingsWindow) {
            SendMessageW(msg.hwnd, BM_CLICK, 0, 0);
            return true;
        }
        return IsDialogMessageW(settingsWindow, &msg) != FALSE;
    }

    void SettingsError(const std::exception& error) {
        settingsStatus = ErrorText(error);
        RefreshSettings();
    }

    static INT_PTR CALLBACK SettingsProc(HWND dlg, UINT message, WPARAM wp, LPARAM lp) {
        auto* self = reinterpret_cast<Impl*>(GetWindowLongPtrW(dlg, DWLP_USER));
        try {
            if (message == WM_INITDIALOG) {
                self = reinterpret_cast<Impl*>(lp);
                SetWindowLongPtrW(dlg, DWLP_USER, lp);
                self->settingsWindow = dlg;
                self->settingsView.RefreshTheme();
                self->settingsView.SetFonts(dlg);
                self->ApplySettingsWindowChrome(dlg);
                return TRUE;
            }
            if (!self) return FALSE;
            switch (message) {
            case WM_DPICHANGED: {
                if (const auto* suggested = reinterpret_cast<const RECT*>(lp)) {
                    SetWindowPos(dlg, nullptr, suggested->left, suggested->top,
                        suggested->right - suggested->left, suggested->bottom - suggested->top,
                        SWP_NOZORDER | SWP_NOACTIVATE);
                }
                self->settingsView.SetFonts(dlg);
                RedrawWindow(dlg, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN);
                return TRUE;
            }
            case WM_SYSCOLORCHANGE:
            case WM_SETTINGCHANGE:
                self->settingsView.RefreshTheme();
                self->ApplySettingsWindowChrome(dlg);
                RedrawWindow(dlg, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN);
                return TRUE;
            case WM_PAINT: {
                PAINTSTRUCT ps{};
                HDC dc = BeginPaint(dlg, &ps);
                self->settingsView.Paint(dlg, dc, self->factory.Get(), !self->settingsStatus.empty());
                EndPaint(dlg, &ps);
                return TRUE;
            }
            case WM_ERASEBKGND: return TRUE;
            case WM_CTLCOLORSTATIC: return reinterpret_cast<INT_PTR>(self->settingsView.StaticColor(reinterpret_cast<HWND>(lp), reinterpret_cast<HDC>(wp)));
            case WM_DRAWITEM: {
                const auto& item = *reinterpret_cast<DRAWITEMSTRUCT*>(lp);
                const bool isSelected = (item.CtlID == IDC_STARTUP && self->startupHere) ||
                    (item.CtlID == IDC_CHANGE_KEY && self->choosingHotkey) ||
                    (item.CtlID == IDC_ENGLISH && self->language == Language::English) ||
                    (item.CtlID == IDC_RUSSIAN && self->language == Language::Russian);
                self->settingsView.DrawButton(item, isSelected);
                return TRUE;
            }
            case WM_NCHITTEST: {
                POINT p{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
                ScreenToClient(dlg, &p);
                RECT r{};
                GetClientRect(dlg, &r);
                HWND hit = ChildWindowFromPointEx(dlg, p, CWP_SKIPINVISIBLE | CWP_SKIPDISABLED);
                const int id = GetDlgCtrlID(hit);
                if (PtInRect(&r, p) && p.y < r.bottom * 94 / 664 && id != IDC_ENGLISH && id != IDC_RUSSIAN && id != IDCANCEL) {
                    SetWindowLongPtrW(dlg, DWLP_MSGRESULT, HTCAPTION);
                    return TRUE;
                }
                break;
            }
            case WM_ACTIVATE:
                if (LOWORD(wp) == WA_INACTIVE && self->choosingHotkey) {
                    self->choosingHotkey = false;
                    self->settingsStatus = self->Text(TextId::ShortcutSelectionCancelled);
                    self->RefreshSettings();
                }
                break;
            case WM_COMMAND:
                if (HIWORD(wp) == BN_CLICKED) { self->SettingsAction(LOWORD(wp)); return TRUE; }
                break;
            case WM_CLOSE: self->CloseSettings(); return TRUE;
            case WM_NCDESTROY: self->settingsWindow = nullptr; break;
            }
        } catch (const std::exception& error) {
            if (self) { try { self->SettingsError(error); } catch (...) {} }
            return TRUE;
        } catch (...) {
            if (self) self->SafeUnknownError();
            return TRUE;
        }
        return FALSE;
    }

    D2D1_POINT_2F CanvasPointFromLParam(HWND hwnd, LPARAM lparam) const noexcept {
        const SurfaceState* s = FindSurface(hwnd);
        const float ox = s ? static_cast<float>(s->offsetX) : 0.0f;
        const float oy = s ? static_cast<float>(s->offsetY) : 0.0f;
        return D2D1::Point2F(static_cast<float>(GET_X_LPARAM(lparam)) + ox, static_cast<float>(GET_Y_LPARAM(lparam)) + oy);
    }

    LRESULT HandleSurfaceMessage(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam, bool isMainWindow) {
        if (isMainWindow && taskbarCreatedMsg && message == taskbarCreatedMsg && !headless) {
            AddTrayIcon();
            return 0;
        }
        switch (message) {
        case CaptureMessage:
            if (!isMainWindow) return 0;
            if (state == SessionState::Editing) {
                if (wparam == 1 && !headless && !folderDialogOpen) SetForegroundWindow(OverlayWindow());
                return 0;
            }
            if (state == SessionState::Idle) Capture();
            return 0;
        case FrameMessage: return 0;
        case WM_COPY: if (IsEditing()) Execute(EditorCommand::Copy, hwnd); return 0;
        // Кадр нужен только для изолированной проверки настоящего исполняемого файла.
        case ReviewFrameMessage:
            if (isMainWindow && headless && IsEditing() && !surfaces.empty()) {
                EnsureSurfaceResources(surfaces[0]);
                if (surfaces[0].framePending) PaintSurface(surfaces[0]);
                auto pixels = surfaces[0].surface.ReadPixels(renderer.Device(), renderer.Immediate());
                if (!pixels.empty()) {
                    Image frame{0, 0, static_cast<int>(surfaces[0].surface.Width()), static_cast<int>(surfaces[0].surface.Height()), std::move(pixels)};
                    SaveScreenshot(base / L"test-output", EncodePng(frame));
                    return 1;
                }
            }
            return 0;
        case WM_HOTKEY:
            if (!isMainWindow) return 0;
            if (choosingHotkey) HotkeyInput(captureKey);
            else if (state == SessionState::Idle) Capture();
            return 0;
        case WM_PAINT: {
            PAINTSTRUCT paint{};
            BeginPaint(hwnd, &paint);
            EndPaint(hwnd, &paint);
            if (auto* s = FindSurface(hwnd); s && IsEditing() && !s->surface.FullPresented()) {
                s->framePending = true;
                WakeMessageLoop();
            }
            return 0;
        }
        case WM_PRINT:
        case WM_PRINTCLIENT: {
            if (!IsEditing()) return 0;
            auto* s = FindSurface(hwnd);
            if (!s || !s->surface.Valid()) return 0;
            const auto pixels = s->surface.ReadPixels(renderer.Device(), renderer.Immediate());
            if (pixels.empty()) return 0;
            const int w = static_cast<int>(s->surface.Width());
            const int h = static_cast<int>(s->surface.Height());
            BITMAPINFO info{};
            info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            info.bmiHeader.biWidth = w;
            info.bmiHeader.biHeight = -h;
            info.bmiHeader.biPlanes = 1;
            info.bmiHeader.biBitCount = 32;
            return SetDIBitsToDevice(reinterpret_cast<HDC>(wparam), 0, 0, w, h, 0, 0, 0, h, pixels.data(), &info, DIB_RGB_COLORS);
        }
        case WM_ERASEBKGND: return 1;
        case WM_CAPTURECHANGED: CancelPointerInteraction(); return 0;
        case WM_CANCELMODE: CancelPointerInteraction(); break;
        case WM_LBUTTONDOWN:
            if (!IsEditing() || !HasCapture()) return 0;
            Down(CanvasPointFromLParam(hwnd, lparam), hwnd);
            RefreshCursor();
            return 0;
        case WM_MOUSEMOVE:
            if (!IsEditing() || !HasCapture()) return 0;
            if (!mouseInside || hoverSurfaceHwnd != hwnd) {
                mouseInside = true;
                hoverSurfaceHwnd = hwnd;
                if (!headless) {
                    TRACKMOUSEEVENT tracking{sizeof(tracking), TME_LEAVE, hwnd, 0};
                    TrackMouseEvent(&tracking);
                }
            }
            Move(CanvasPointFromLParam(hwnd, lparam));
            RefreshCursor();
            return 0;
        case WM_MOUSELEAVE:
            if (hoverSurfaceHwnd == hwnd) {
                const RECT oldHoverBounds = HoverPaintBounds();
                mouseInside = false;
                hoverSurfaceHwnd = nullptr;
                cursorApplied = false;
                if (hover != -1) {
                    hover = -1;
                    if (!IsRectEmpty(&oldHoverBounds)) RequestFrame(true, &oldHoverBounds);
                }
                RequestOverlayFrames();
            }
            return 0;
        case WM_SETCURSOR:
            if (LOWORD(lparam) == HTCLIENT) {
                if (reinterpret_cast<HWND>(wparam) != hwnd) return FALSE;
                RefreshCursor(true, true);
                return TRUE;
            }
            break;
        case WM_LBUTTONUP:
            if (!IsEditing() || !HasCapture()) return 0;
            Up(CanvasPointFromLParam(hwnd, lparam));
            RefreshCursor();
            return 0;
        case WM_KEYDOWN:
            if (!IsEditing() || !HasCapture()) return 0;
            Modifier(wparam, true);
            Key(wparam);
            RefreshCursor();
            return 0;
        case WM_KEYUP:
            if (!IsEditing() || !HasCapture()) return 0;
            Modifier(wparam, false);
            return 0;
        case WM_RBUTTONUP:
            if (IsEditing() && !dragging && selected && HasCapture()) {
                mouse = CanvasPointFromLParam(hwnd, lparam);
                if (!palette) OpenPalette(mouse);
            }
            RefreshCursor();
            return 0;
        case WM_CONTEXTMENU: return 0;
        case WM_COMMAND:
            if (reinterpret_cast<HWND>(lparam) == hexEdit && HIWORD(wparam) == EN_CHANGE) ReadHex();
            else if (reinterpret_cast<HWND>(lparam) == edit && HIWORD(wparam) == EN_CHANGE) ReadText();
            return 0;
        case WM_TIMER:
            if (isMainWindow && wparam == 1 && edit && IsEditing()) {
                caretVisible = !caretVisible;
                const auto tb = TextBounds();
                const RECT dirty{
                    std::clamp(static_cast<int>(std::floor(tb.left)) - 8, 0, image.width),
                    std::clamp(static_cast<int>(std::floor(tb.top)) - 8, 0, image.height),
                    std::clamp(static_cast<int>(std::ceil(tb.right)) + 8, 0, image.width),
                    std::clamp(static_cast<int>(std::ceil(tb.bottom)) + 8, 0, image.height)
                };
                RequestFrame(true, &dirty);
            }
            return 0;
        case WM_CTLCOLOREDIT: {
            const HDC dc = reinterpret_cast<HDC>(wparam);
            SetTextColor(dc, RGB(235, 235, 232));
            SetBkColor(dc, RGB(38, 38, 38));
            return reinterpret_cast<LRESULT>(inputBackground);
        }
        case WM_ACTIVATE: {
            const HWND other = reinterpret_cast<HWND>(lparam);
            if (LOWORD(wparam) == WA_INACTIVE) {
                if (!IsCaptureWindow(other)) {
                    const bool modChanged = picker || snapShapes || guides;
                    picker = false;
                    snapShapes = false;
                    guides = false;
                    if (modChanged && IsEditing()) RequestFrame(true);
                }
            } else if (IsEditing()) {
                const bool nextSnap = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
                const bool nextGuides = (GetKeyState(VK_TAB) & 0x8000) != 0;
                const bool modChanged = (nextSnap != snapShapes) || (nextGuides != guides);
                snapShapes = nextSnap;
                guides = nextGuides;
                if (edit && other != edit) SetFocus(edit);
                RefreshCursor(true, true);
                if (modChanged) RequestFrame(true);
            }
            break;
        }
        case WM_SYSKEYDOWN:
            if (!IsEditing() || !HasCapture()) return 0;
            if (wparam == VK_MENU || wparam == VK_SHIFT || wparam == VK_TAB) { Modifier(wparam, true); return 0; }
            break;
        case WM_SYSKEYUP:
            if (!IsEditing() || !HasCapture()) return 0;
            if (wparam == VK_MENU || wparam == VK_SHIFT || wparam == VK_TAB) { Modifier(wparam, false); return 0; }
            break;
        case WM_MOUSEWHEEL:
            if (!IsEditing() || !HasCapture()) return 0;
            Wheel(GET_WHEEL_DELTA_WPARAM(wparam), GET_KEYSTATE_WPARAM(wparam));
            RefreshCursor();
            return 0;
        case WM_SIZE: {
            auto* s = FindSurface(hwnd);
            if (s && IsEditing() && s->surface.Valid()) {
                RECT bounds{};
                GetClientRect(hwnd, &bounds);
                if (bounds.right > 0 && bounds.bottom > 0 &&
                    (s->surface.Width() != static_cast<UINT>(bounds.right) || s->surface.Height() != static_cast<UINT>(bounds.bottom))) {
                    s->surface.Release(renderer.Context(), renderer.DComp());
                    s->sceneDirty = true;
                    s->previousHoverBounds = {};
                    s->pendingSceneDirty = {};
                    s->framePending = true;
                    WakeMessageLoop();
                }
            }
            return 0;
        }
        case WM_DISPLAYCHANGE:
            if (isMainWindow && IsEditing() && !demo && !headless) FinishCapture();
            return 0;
        case WM_WTSSESSION_CHANGE:
            if (isMainWindow && wparam == WTS_SESSION_LOCK && IsEditing()) FinishCapture();
            return 0;
        case WM_CLOSE:
            if (state == SessionState::Capturing || state == SessionState::Exporting || state == SessionState::Closing) return 0;
            if (demo) DestroyWindow(window);
            else FinishCapture();
            return 0;
        case TrayMessage: {
            if (!isMainWindow) return 0;
            const UINT event = LOWORD(lparam);
            if (event == WM_LBUTTONDBLCLK || event == NIN_SELECT || event == NIN_KEYSELECT) {
                if (state == SessionState::Editing) {
                    if (!headless && !folderDialogOpen) SetForegroundWindow(OverlayWindow());
                } else if (state == SessionState::Idle) {
                    Capture();
                }
            } else if (event == WM_RBUTTONUP || event == WM_CONTEXTMENU) {
                ShowTrayMenu();
            }
            return 0;
        }
        case WM_DESTROY:
            if (isMainWindow) {
                if (wtsRegistered) {
                    WTSUnRegisterSessionNotification(hwnd);
                    wtsRegistered = false;
                }
                Hide();
                if (settingsWindow) DestroyWindow(settingsWindow);
                DropRenderResources(true);
                settingsView.ReleaseResources();
                iconCache.Reset();
                UnregisterHotKey(hwnd, 1);
                NOTIFYICONDATAW icon{sizeof(icon)};
                icon.hWnd = hwnd;
                icon.uID = 1;
                Shell_NotifyIconW(NIM_DELETE, &icon);
                PostQuitMessage(0);
            }
            return 0;
        }
        return DefWindowProcW(hwnd, message, wparam, lparam);
    }

    static LRESULT CALLBACK Procedure(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
        auto* self = reinterpret_cast<Impl*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (message == WM_NCCREATE) {
            self = static_cast<Impl*>(reinterpret_cast<CREATESTRUCTW*>(lparam)->lpCreateParams);
            self->window = hwnd;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
        if (!self) return DefWindowProcW(hwnd, message, wparam, lparam);
        try {
            return self->HandleSurfaceMessage(hwnd, message, wparam, lparam, true);
        } catch (const std::exception& error) {
            self->SafeError(error);
        } catch (...) {
            self->SafeUnknownError();
        }
        return DefWindowProcW(hwnd, message, wparam, lparam);
    }

    static LRESULT CALLBACK SurfaceProc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
        auto* self = reinterpret_cast<Impl*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (message == WM_NCCREATE) {
            self = static_cast<Impl*>(reinterpret_cast<CREATESTRUCTW*>(lparam)->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
        if (!self) return DefWindowProcW(hwnd, message, wparam, lparam);
        try {
            return self->HandleSurfaceMessage(hwnd, message, wparam, lparam, false);
        } catch (const std::exception& error) {
            self->SafeError(error);
        } catch (...) {
            self->SafeUnknownError();
        }
        return DefWindowProcW(hwnd, message, wparam, lparam);
    }
};

void App::Impl::Save() {
    if (state != SessionState::Editing || !selected || dragging || !HasCapture()) return;
    CommitText();
    ExportScope exportScope(*this);
    const Image exported = Export();
    exportScope.HideOverlay();
    const auto file = SaveScreenshot(folder, EncodePng(exported));
    if (!headless && window) {
        NOTIFYICONDATAW icon{sizeof(icon)};
        icon.hWnd = window;
        icon.uID = 1;
        icon.uFlags = NIF_TIP;
        const std::wstring tip = L"Sparkshot — " + HotkeyName() + L" (" + file.filename().wstring() + L")";
        wcsncpy_s(icon.szTip, tip.c_str(), _TRUNCATE);
        Shell_NotifyIconW(NIM_MODIFY, &icon);
    }
    exportScope.Commit();
    FinishCapture();
}

App::App(HINSTANCE instance, std::wstring command) : impl_(std::make_unique<Impl>()) {
    impl_->instance = instance;
    impl_->command = std::move(command);
}
App::~App() = default;

int App::Run() {
    impl_->demo = impl_->command.find(L"--demo") != std::wstring::npos;
    impl_->headless = impl_->demo && impl_->command.find(L"--headless") != std::wstring::npos;
    const bool autostart = impl_->command.find(L"--autostart") != std::wstring::npos;
    StartupGate startupGate;
    if (!impl_->demo) {
        if (!startupGate.Lock()) return 3;
        if (const HWND existing = FindWindowW(MainWindowClass, nullptr)) {
            if (!autostart) {
                DWORD pid{};
                GetWindowThreadProcessId(existing, &pid);
                AllowSetForegroundWindow(pid);
                return PostMessageW(existing, CaptureMessage, 1, 0) ? 0 : 3;
            }
            return 0;
        }
    }
    impl_->language = ChooseLanguage(L"", PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_RUSSIAN ? L"ru" : L"en");
    try {
        impl_->LoadLanguage();
        impl_->LoadSettings();
    } catch (const std::exception& error) {
        startupGate.Close();
        impl_->Error(error);
        if (!impl_->headless) MessageBoxW(nullptr, impl_->status.c_str(), L"Sparkshot", MB_OK | MB_ICONERROR);
        return 1;
    }
    impl_->inputFont = CreateFontW(-16, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
        OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, impl_->factory.GetAddressOf()))) return 2;
    // При автозапуске в трей не создаём D3D11/DirectComposition до первого захвата (0 МБ VRAM в простое).
    if (!autostart) {
        try {
            impl_->renderer.Initialize(impl_->factory.Get(), impl_->UseSoftwareRenderer());
        } catch (const std::exception& error) {
            startupGate.Close();
            impl_->Error(error);
            if (!impl_->headless) MessageBoxW(nullptr, impl_->status.c_str(), L"Sparkshot", MB_OK | MB_ICONERROR);
            return 2;
        }
    }
    if (FAILED(impl_->factory->CreateStrokeStyle(
            D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND),
            nullptr, 0, &impl_->lineStyle))) return 2;
    if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
            reinterpret_cast<IUnknown**>(impl_->textFactory.GetAddressOf())))) return 2;
    if (FAILED(impl_->textFactory->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 21, L"", &impl_->font)) ||
        FAILED(impl_->textFactory->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 14, L"", &impl_->smallFont)) ||
        FAILED(impl_->textFactory->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 18, L"", &impl_->numberFont))) return 2;
    impl_->numberFont->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    impl_->numberFont->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

    WNDCLASSW mainClass{};
    mainClass.hInstance = impl_->instance;
    mainClass.lpfnWndProc = Impl::Procedure;
    mainClass.lpszClassName = MainWindowClass;
    mainClass.hCursor = impl_->cursors.Arrow();
    mainClass.hIcon = LoadIconW(impl_->instance, MAKEINTRESOURCEW(101));
    WindowClassGuard mainClassGuard;
    if (!mainClassGuard.Register(mainClass)) return 3;

    WNDCLASSW surfaceClass{};
    surfaceClass.hInstance = impl_->instance;
    surfaceClass.lpfnWndProc = Impl::SurfaceProc;
    surfaceClass.lpszClassName = SurfaceWindowClass;
    surfaceClass.hCursor = impl_->cursors.Arrow();
    surfaceClass.hIcon = mainClass.hIcon;
    WindowClassGuard surfaceClassGuard;
    if (!surfaceClassGuard.Register(surfaceClass)) return 3;

    const HWND window = CreateWindowExW(WS_EX_APPWINDOW, MainWindowClass, L"Sparkshot",
        WS_POPUP | WS_CLIPCHILDREN, 0, 0, 100, 100, nullptr, nullptr, impl_->instance, impl_.get());
    if (!window) return 3;
    impl_->taskbarCreatedMsg = RegisterWindowMessageW(L"TaskbarCreated");
    ChangeWindowMessageFilterEx(window, CaptureMessage, MSGFLT_ALLOW, nullptr);
    if (!impl_->headless) impl_->wtsRegistered = WTSRegisterSessionNotification(window, NOTIFY_FOR_THIS_SESSION) != FALSE;
    if (!impl_->demo) impl_->hotkeyAvailable = RegisterHotKey(window, 1, impl_->captureModifiers | MOD_NOREPEAT, impl_->captureKey) != FALSE;
    if (!impl_->headless) impl_->AddTrayIcon();
    if (!autostart) PostMessageW(window, CaptureMessage, 0, 0);
    startupGate.Close();

    MSG message{};
    bool quit = false;
    const auto dispatch = [&](MSG& next) {
        if (next.message == WM_QUIT) { message = next; quit = true; return; }
        if (impl_->DialogInput(next)) return;
        TranslateMessage(&next);
        DispatchMessageW(&next);
    };
    while (!quit) {
        if (impl_->IsEditing() && impl_->AnyFramePending()) {
            try {
                impl_->EnsurePendingSurfaceResources();
            } catch (const std::exception& error) {
                impl_->HandleRenderFailure(error);
                continue;
            }
            if (impl_->headless) {
                std::vector<HANDLE> waitHandles;
                std::vector<size_t> waitSurfaces;
                bool anyReady = false;
                for (size_t i = 0; i < impl_->surfaces.size(); ++i) {
                    auto& s = impl_->surfaces[i];
                    if (!s.framePending || !s.surface.Valid()) continue;
                    if (s.slotReady) {
                        anyReady = true;
                    } else if (HANDLE ready = s.surface.FrameReady()) {
                        if (WaitForSingleObject(ready, 0) == WAIT_OBJECT_0) {
                            s.slotReady = true;
                            anyReady = true;
                        } else {
                            waitHandles.push_back(ready);
                            waitSurfaces.push_back(i);
                        }
                    }
                }
                if (!anyReady && !waitHandles.empty()) {
                    const DWORD result = MsgWaitForMultipleObjectsEx(
                        static_cast<DWORD>(waitHandles.size()),
                        waitHandles.data(),
                        INFINITE,
                        QS_ALLINPUT,
                        MWMO_INPUTAVAILABLE);
                    if (result >= WAIT_OBJECT_0 && result < WAIT_OBJECT_0 + waitHandles.size()) {
                        impl_->surfaces[waitSurfaces[result - WAIT_OBJECT_0]].slotReady = true;
                        for (size_t j = 0; j < waitHandles.size(); ++j) {
                            const size_t idx = waitSurfaces[j];
                            if (!impl_->surfaces[idx].slotReady && WaitForSingleObject(waitHandles[j], 0) == WAIT_OBJECT_0)
                                impl_->surfaces[idx].slotReady = true;
                        }
                    } else if (result == WAIT_FAILED) {
                        for (auto& s : impl_->surfaces) s.framePending = false;
                    }
                }
            } else {
                // DirectComposition: один Commit на такт композитора DWM (нативная герцовка без голодания от мыши).
                const UINT64 curDwmFrame = Impl::CurrentDwmFrame();
                if (impl_->lastCommitDwmFrame != 0 && curDwmFrame != 0 && curDwmFrame == impl_->lastCommitDwmFrame) {
                    DwmFlush();
                }
                for (auto& s : impl_->surfaces) {
                    if (s.framePending && s.surface.Valid()) s.slotReady = true;
                }
            }
            // Ввод обрабатывается перед готовым кадром; размер очереди сообщений не определяет FPS.
            MSG next{};
            for (int count = 0; count < 64 && PeekMessageW(&next, nullptr, 0, 0, PM_REMOVE); ++count) {
                dispatch(next);
                if (quit) break;
            }
            if (!quit && impl_->IsEditing()) {
                try {
                    impl_->PaintReadySurfaces();
                } catch (const std::exception& error) {
                    impl_->HandleRenderFailure(error);
                }
            }
        } else {
            const int result = GetMessageW(&message, nullptr, 0, 0);
            if (result <= 0) break;
            dispatch(message);
        }
    }
    return static_cast<int>(message.wParam);
}
} // namespace sparkshot
