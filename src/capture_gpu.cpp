#include "capture_gpu.hpp"
#include "localization.hpp"
#include <d2d1effects.h>
#include <d2d1effects_2.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <utility>

namespace sparkshot {
using Microsoft::WRL::ComPtr;

namespace {

constexpr float kStandardSdrWhiteNits = 80.0f;
constexpr float kDefaultHdrMaxNits = 1000.0f;
constexpr UINT kAcquireTimeoutMs = 40;
constexpr int kMaxAcquireAttempts = 2;

// Встроенные GUID эффектов D2D1 избавляют от линковки dxguid.lib и внешних зависимостей.
constexpr GUID kClsidD2D1ColorManagement = {
    0x1A28524C, 0xFDD6, 0x4AA4, {0xAE, 0x8F, 0x83, 0x7E, 0xB8, 0x26, 0x7B, 0x37}
};
constexpr GUID kClsidD2D1WhiteLevelAdjustment = {
    0x44a1cadb, 0x6cdd, 0x4818, {0x8f, 0xf4, 0x26, 0xc1, 0xcf, 0xe9, 0x5b, 0xdb}
};
constexpr GUID kClsidD2D1HdrToneMap = {
    0x7b0b748d, 0x4610, 0x4486, {0xa9, 0x0c, 0x99, 0x9d, 0x9a, 0x2e, 0x2b, 0x11}
};

constexpr std::array<DXGI_FORMAT, 2> kSupportedCaptureFormats = {
    DXGI_FORMAT_R16G16B16A16_FLOAT,
    DXGI_FORMAT_B8G8R8A8_UNORM,
};

bool SameLuid(const LUID& a, const LUID& b) noexcept {
    return a.LowPart == b.LowPart && a.HighPart == b.HighPart;
}

ComPtr<ID3D11Texture2D> CreateBgraTexture(
    ID3D11Device* device,
    int width,
    int height,
    const std::uint32_t* initialPixels = nullptr) {
    if (!device || width <= 0 || height <= 0) return {};
    if (width > std::numeric_limits<int>::max() / 4) return {};

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = static_cast<UINT>(width);
    desc.Height = static_cast<UINT>(height);
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;

    D3D11_SUBRESOURCE_DATA init{};
    init.pSysMem = initialPixels;
    init.SysMemPitch = static_cast<UINT>(width) * 4u;

    ComPtr<ID3D11Texture2D> texture;
    if (FAILED(device->CreateTexture2D(&desc, initialPixels ? &init : nullptr, &texture))) {
        return {};
    }
    return texture;
}

ComPtr<ID2D1Bitmap1> CreateZeroCopyBitmap(
    ID2D1DeviceContext* d2dContext,
    ID3D11Texture2D* texture) {
    if (!d2dContext || !texture) return {};
    ComPtr<IDXGISurface> dxgiSurface;
    if (FAILED(texture->QueryInterface(IID_PPV_ARGS(&dxgiSurface)))) return {};
    const auto props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_NONE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE),
        96.0f, 96.0f);
    ComPtr<ID2D1Bitmap1> bitmap;
    if (FAILED(d2dContext->CreateBitmapFromDxgiSurface(dxgiSurface.Get(), &props, &bitmap))) {
        return {};
    }
    return bitmap;
}

struct EnumMonitorEntry {
    HMONITOR monitor{};
    RECT screenRect{};
};

BOOL CALLBACK CollectMonitorsProc(HMONITOR monitor, HDC, LPRECT, LPARAM data) {
    auto* list = reinterpret_cast<std::vector<EnumMonitorEntry>*>(data);
    MONITORINFO info{};
    info.cbSize = sizeof(info);
    if (monitor && GetMonitorInfoW(monitor, &info) && !IsRectEmpty(&info.rcMonitor)) {
        list->push_back({monitor, info.rcMonitor});
    }
    return TRUE;
}

float QueryMonitorSdrWhiteNits(HMONITOR monitor) noexcept {
    if (!monitor) return kStandardSdrWhiteNits;
    MONITORINFOEXW info{};
    info.cbSize = sizeof(info);
    if (!GetMonitorInfoW(monitor, &info)) return kStandardSdrWhiteNits;

    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    LONG status = ERROR_INSUFFICIENT_BUFFER;
    for (int attempt = 0; attempt < 3 && status == ERROR_INSUFFICIENT_BUFFER; ++attempt) {
        UINT32 pathCount = 0;
        UINT32 modeCount = 0;
        status = GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount);
        if (status != ERROR_SUCCESS || pathCount == 0) return kStandardSdrWhiteNits;
        paths.resize(pathCount);
        modes.resize(modeCount);
        status = QueryDisplayConfig(
            QDC_ONLY_ACTIVE_PATHS, &pathCount, paths.data(), &modeCount, modes.data(), nullptr);
        if (status == ERROR_SUCCESS) {
            paths.resize(pathCount);
        }
    }
    if (status != ERROR_SUCCESS) return kStandardSdrWhiteNits;

    for (const auto& path : paths) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME sourceName{};
        sourceName.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        sourceName.header.size = sizeof(sourceName);
        sourceName.header.adapterId = path.sourceInfo.adapterId;
        sourceName.header.id = path.sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&sourceName.header) != ERROR_SUCCESS) continue;
        if (_wcsicmp(sourceName.viewGdiDeviceName, info.szDevice) != 0) continue;

        DISPLAYCONFIG_SDR_WHITE_LEVEL whiteLevel{};
        whiteLevel.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL;
        whiteLevel.header.size = sizeof(whiteLevel);
        whiteLevel.header.adapterId = path.targetInfo.adapterId;
        whiteLevel.header.id = path.targetInfo.id;
        if (DisplayConfigGetDeviceInfo(&whiteLevel.header) == ERROR_SUCCESS &&
            whiteLevel.SDRWhiteLevel > 0) {
            const float nits = (static_cast<float>(whiteLevel.SDRWhiteLevel) / 1000.0f) * kStandardSdrWhiteNits;
            return std::clamp(nits, kStandardSdrWhiteNits, 1000.0f);
        }
        break;
    }
    return kStandardSdrWhiteNits;
}

bool CaptureMonitorGdi(const RECT& rect, int width, int height, std::vector<std::uint32_t>& outPixels) {
    if (width <= 0 || height <= 0) return false;
    const size_t w = static_cast<size_t>(width);
    const size_t h = static_cast<size_t>(height);
    if (w > std::numeric_limits<size_t>::max() / h) return false;

    struct DesktopDc {
        HDC handle{};
        ~DesktopDc() { if (handle) ReleaseDC(nullptr, handle); }
    } screen{GetDC(nullptr)};
    if (!screen.handle) return false;

    struct MemoryDc {
        HDC handle{};
        ~MemoryDc() { if (handle) DeleteDC(handle); }
    } memory{CreateCompatibleDC(screen.handle)};
    if (!memory.handle) return false;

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
    } bitmap{CreateDIBSection(screen.handle, &info, DIB_RGB_COLORS, &bits, nullptr, 0)};
    if (!bitmap.handle || !bits) return false;

    struct SelectGuard {
        HDC dc{};
        HGDIOBJ previous{};
        ~SelectGuard() { if (dc && previous) SelectObject(dc, previous); }
    } selected{memory.handle, SelectObject(memory.handle, bitmap.handle)};
    if (!selected.previous) return false;

    if (!BitBlt(memory.handle, 0, 0, width, height, screen.handle, rect.left, rect.top, SRCCOPY | CAPTUREBLT) ||
        !GdiFlush()) {
        return false;
    }

    const size_t pixelCount = w * h;
    outPixels.resize(pixelCount);
    const auto* src = static_cast<const std::uint32_t*>(bits);
    auto* dst = outPixels.data();
    for (size_t i = 0; i < pixelCount; ++i) dst[i] = src[i] | 0xff000000u;
    return true;
}

struct FrameGuard {
    IDXGIOutputDuplication* dupl{};
    bool active{};
    ~FrameGuard() {
        if (dupl && active) dupl->ReleaseFrame();
    }
    void Release() noexcept {
        if (dupl && active) {
            dupl->ReleaseFrame();
            active = false;
        }
    }
};

struct D2DContextStateGuard {
    ID2D1DeviceContext* context{};
    ComPtr<ID2D1Image> target;
    D2D1_MATRIX_3X2_F transform{};
    float dpiX{96.0f};
    float dpiY{96.0f};
    D2D1_UNIT_MODE unitMode{D2D1_UNIT_MODE_DIPS};

    explicit D2DContextStateGuard(ID2D1DeviceContext* ctx) noexcept : context(ctx) {
        if (!context) return;
        context->GetTarget(&target);
        context->GetTransform(&transform);
        context->GetDpi(&dpiX, &dpiY);
        unitMode = context->GetUnitMode();
    }
    ~D2DContextStateGuard() {
        if (!context) return;
        context->SetTarget(target.Get());
        context->SetTransform(transform);
        context->SetDpi(dpiX, dpiY);
        context->SetUnitMode(unitMode);
    }
};

bool TryFindOutputOnPrimaryAdapter(
    IDXGIFactory6* factory,
    const LUID& primaryLuid,
    HMONITOR targetMonitor,
    const RECT& targetRect,
    ComPtr<IDXGIOutput>& outOutput) noexcept {
    ComPtr<IDXGIAdapter1> adapter;
    for (UINT a = 0; factory->EnumAdapters1(a, &adapter) != DXGI_ERROR_NOT_FOUND; ++a) {
        DXGI_ADAPTER_DESC1 adapterDesc{};
        const bool sameAdapter = SUCCEEDED(adapter->GetDesc1(&adapterDesc)) &&
            SameLuid(adapterDesc.AdapterLuid, primaryLuid);
        if (sameAdapter) {
            ComPtr<IDXGIOutput> output;
            for (UINT o = 0; adapter->EnumOutputs(o, &output) != DXGI_ERROR_NOT_FOUND; ++o) {
                DXGI_OUTPUT_DESC outDesc{};
                if (SUCCEEDED(output->GetDesc(&outDesc)) &&
                    (outDesc.Monitor == targetMonitor || EqualRect(&outDesc.DesktopCoordinates, &targetRect))) {
                    outOutput = std::move(output);
                    return true;
                }
                output.Reset();
            }
        }
        adapter.Reset();
    }
    return false;
}

} // namespace

CaptureSession::~CaptureSession() {
    Reset();
}

void CaptureSession::Reset() noexcept {
    pending_.clear();
    virtualBounds_ = {};
    armed_ = false;
}

void CaptureSession::Arm(ID3D11Device* device, bool useSoftware) {
    Reset();
    if (!device) throw LocalizedError(TextId::ErrorCouldNotCaptureTheDesktop);

    std::vector<EnumMonitorEntry> monitors;
    EnumDisplayMonitors(nullptr, nullptr, CollectMonitorsProc, reinterpret_cast<LPARAM>(&monitors));

    if (!monitors.empty()) {
        RECT bounds = monitors[0].screenRect;
        for (size_t i = 1; i < monitors.size(); ++i) {
            UnionRect(&bounds, &bounds, &monitors[i].screenRect);
        }
        virtualBounds_ = bounds;
    } else {
        const int x = GetSystemMetrics(SM_XVIRTUALSCREEN);
        const int y = GetSystemMetrics(SM_YVIRTUALSCREEN);
        const int w = GetSystemMetrics(SM_CXVIRTUALSCREEN);
        const int h = GetSystemMetrics(SM_CYVIRTUALSCREEN);
        if (w <= 0 || h <= 0) throw LocalizedError(TextId::ErrorCouldNotCaptureTheDesktop);
        virtualBounds_ = {x, y, x + w, y + h};
        monitors.push_back({nullptr, virtualBounds_});
    }

    pending_.reserve(monitors.size());
    for (const auto& entry : monitors) {
        PendingMonitor pm;
        pm.monitor = entry.monitor;
        pm.screenRect = entry.screenRect;
        pm.offsetX = entry.screenRect.left - virtualBounds_.left;
        pm.offsetY = entry.screenRect.top - virtualBounds_.top;
        pm.width = entry.screenRect.right - entry.screenRect.left;
        pm.height = entry.screenRect.bottom - entry.screenRect.top;
        if (pm.width > 0 && pm.height > 0) {
            pending_.push_back(std::move(pm));
        }
    }
    if (pending_.empty()) throw LocalizedError(TextId::ErrorCouldNotCaptureTheDesktop);

    if (!useSoftware) {
        if (!factory_ || !factory_->IsCurrent()) {
            factory_.Reset();
            CreateDXGIFactory1(IID_PPV_ARGS(&factory_));
        }
        ComPtr<IDXGIDevice> dxgiDevice;
        ComPtr<IDXGIAdapter> deviceAdapter;
        DXGI_ADAPTER_DESC deviceAdapterDesc{};
        const bool havePrimaryAdapter = factory_ &&
            SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&dxgiDevice))) &&
            SUCCEEDED(dxgiDevice->GetAdapter(&deviceAdapter)) &&
            SUCCEEDED(deviceAdapter->GetDesc(&deviceAdapterDesc));

        if (havePrimaryAdapter) {
            for (auto& pm : pending_) {
                ComPtr<IDXGIOutput> output;
                // Мониторы на другом адаптере (гибридные ноутбуки) остаются без duplication и
                // уходят в per-monitor GDI: без WGC и жёлтой рамки захвата.
                if (!TryFindOutputOnPrimaryAdapter(
                        factory_.Get(), deviceAdapterDesc.AdapterLuid, pm.monitor, pm.screenRect, output)) {
                    continue;
                }
                ComPtr<IDXGIOutput6> output6;
                if (SUCCEEDED(output.As(&output6))) {
                    DXGI_OUTPUT_DESC1 desc1{};
                    if (SUCCEEDED(output6->GetDesc1(&desc1)) && desc1.MaxLuminance > kStandardSdrWhiteNits) {
                        pm.inputMaxNits = std::clamp(desc1.MaxLuminance, kStandardSdrWhiteNits, 10000.0f);
                    }
                }
                ComPtr<IDXGIOutput5> output5;
                if (FAILED(output.As(&output5))) continue;

                ComPtr<IDXGIOutputDuplication> duplication;
                const HRESULT hr = output5->DuplicateOutput1(
                    device,
                    0,
                    static_cast<UINT>(kSupportedCaptureFormats.size()),
                    kSupportedCaptureFormats.data(),
                    &duplication);
                if (FAILED(hr) || !duplication) continue;

                DXGI_OUTDUPL_DESC duplDesc{};
                duplication->GetDesc(&duplDesc);
                // Повёрнутый монитор приходит неповёрнутым — уводим его в per-monitor GDI.
                if (duplDesc.Rotation != DXGI_MODE_ROTATION_IDENTITY ||
                    static_cast<int>(duplDesc.ModeDesc.Width) != pm.width ||
                    static_cast<int>(duplDesc.ModeDesc.Height) != pm.height) {
                    continue;
                }
                pm.duplication = std::move(duplication);
            }
        }
    }

    armed_ = true;
}

std::vector<CapturedMonitor> CaptureSession::AcquireAndFinish(
    ID3D11Device* device,
    ID3D11DeviceContext* immediate,
    ID2D1DeviceContext* d2dContext) {
    // Забираем владение pending_ сразу: при любом выходе или исключении все
    // IDXGIOutputDuplication гарантированно освобождаются.
    auto pending = std::move(pending_);
    pending_.clear();
    armed_ = false;

    if (!device || !immediate || !d2dContext) {
        throw LocalizedError(TextId::ErrorCouldNotCaptureTheDesktop);
    }

    std::vector<CapturedMonitor> results;
    results.reserve(pending.size());
    std::vector<std::uint32_t> gdiPixels;

    for (auto& pm : pending) {
        CapturedMonitor cm;
        cm.monitor = pm.monitor;
        cm.screenRect = pm.screenRect;
        cm.offsetX = pm.offsetX;
        cm.offsetY = pm.offsetY;
        cm.width = pm.width;
        cm.height = pm.height;

        bool captured = false;
        if (pm.duplication) {
            for (int attempt = 0; attempt < kMaxAcquireAttempts; ++attempt) {
                DXGI_OUTDUPL_FRAME_INFO frameInfo{};
                ComPtr<IDXGIResource> resource;
                const HRESULT hr = pm.duplication->AcquireNextFrame(kAcquireTimeoutMs, &frameInfo, &resource);
                if (FAILED(hr)) break;

                FrameGuard frame{pm.duplication.Get(), true};
                if (frameInfo.LastPresentTime.QuadPart == 0 && frameInfo.AccumulatedFrames == 0) {
                    frame.Release();
                    continue;
                }

                ComPtr<ID3D11Texture2D> srcTexture;
                if (!resource || FAILED(resource.As(&srcTexture))) break;

                D3D11_TEXTURE2D_DESC srcDesc{};
                srcTexture->GetDesc(&srcDesc);
                if (static_cast<int>(srcDesc.Width) != pm.width ||
                    static_cast<int>(srcDesc.Height) != pm.height) {
                    break;
                }

                if (srcDesc.Format == DXGI_FORMAT_B8G8R8A8_UNORM) {
                    cm.texture = CreateBgraTexture(device, pm.width, pm.height);
                    if (!cm.texture) break;
                    const D3D11_BOX srcBox{0, 0, 0, static_cast<UINT>(pm.width), static_cast<UINT>(pm.height), 1};
                    immediate->CopySubresourceRegion(cm.texture.Get(), 0, 0, 0, 0, srcTexture.Get(), 0, &srcBox);
                    captured = true;
                } else if (srcDesc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT) {
                    D3D11_TEXTURE2D_DESC hdrDesc{};
                    hdrDesc.Width = srcDesc.Width;
                    hdrDesc.Height = srcDesc.Height;
                    hdrDesc.MipLevels = 1;
                    hdrDesc.ArraySize = 1;
                    hdrDesc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
                    hdrDesc.SampleDesc.Count = 1;
                    hdrDesc.Usage = D3D11_USAGE_DEFAULT;
                    hdrDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

                    ComPtr<ID3D11Texture2D> hdrCopy;
                    if (FAILED(device->CreateTexture2D(&hdrDesc, nullptr, &hdrCopy))) break;
                    const D3D11_BOX srcBox{0, 0, 0, srcDesc.Width, srcDesc.Height, 1};
                    immediate->CopySubresourceRegion(hdrCopy.Get(), 0, 0, 0, 0, srcTexture.Get(), 0, &srcBox);
                    frame.Release();
                    pm.duplication.Reset();

                    cm.texture = CreateBgraTexture(device, pm.width, pm.height);
                    if (cm.texture) {
                        const float sdrWhiteNits = QueryMonitorSdrWhiteNits(pm.monitor);
                        if (ToneMapHdrToSdr(
                                device, immediate, d2dContext, hdrCopy.Get(), sdrWhiteNits, pm.inputMaxNits, cm.texture.Get())) {
                            captured = true;
                            cm.usedHdrToneMap = true;
                        } else {
                            cm.texture.Reset();
                        }
                    }
                }
                break;
            }
            pm.duplication.Reset();
        }

        if (!captured) {
            if (!CaptureMonitorGdi(pm.screenRect, pm.width, pm.height, gdiPixels)) {
                throw LocalizedError(TextId::ErrorCouldNotCaptureTheDesktop);
            }
            cm.texture = CreateBgraTexture(device, pm.width, pm.height, gdiPixels.data());
            if (!cm.texture) throw LocalizedError(TextId::ErrorCouldNotCaptureTheDesktop);
            cm.usedGdiFallback = true;
        }

        cm.bitmap = CreateZeroCopyBitmap(d2dContext, cm.texture.Get());
        if (!cm.bitmap) throw LocalizedError(TextId::ErrorCouldNotCaptureTheDesktop);
        results.push_back(std::move(cm));
    }

    return results;
}

CapturedMonitor CaptureSession::CreateFromImage(
    ID3D11Device* device,
    ID2D1DeviceContext* d2dContext,
    const Image& image) {
    if (!device || !d2dContext || image.width <= 0 || image.height <= 0) {
        throw LocalizedError(TextId::ErrorCouldNotPrepareTheImage);
    }
    const size_t w = static_cast<size_t>(image.width);
    const size_t h = static_cast<size_t>(image.height);
    if (w > std::numeric_limits<size_t>::max() / h || image.pixels.size() < w * h) {
        throw LocalizedError(TextId::ErrorCouldNotPrepareTheImage);
    }

    CapturedMonitor cm;
    cm.monitor = nullptr;
    cm.screenRect = {image.x, image.y, image.x + image.width, image.y + image.height};
    cm.offsetX = 0;
    cm.offsetY = 0;
    cm.width = image.width;
    cm.height = image.height;
    cm.texture = CreateBgraTexture(device, image.width, image.height, image.pixels.data());
    if (!cm.texture) throw LocalizedError(TextId::ErrorCouldNotPrepareTheImage);
    cm.bitmap = CreateZeroCopyBitmap(d2dContext, cm.texture.Get());
    if (!cm.bitmap) throw LocalizedError(TextId::ErrorCouldNotPrepareTheImage);
    return cm;
}

bool ToneMapHdrToSdr(
    ID3D11Device* device,
    ID3D11DeviceContext* immediate,
    ID2D1DeviceContext* d2dContext,
    ID3D11Texture2D* srcHdr,
    float sdrWhiteNits,
    float inputMaxNits,
    ID3D11Texture2D* dstBgra) noexcept {
    if (!device || !immediate || !d2dContext || !srcHdr || !dstBgra) return false;

    D3D11_TEXTURE2D_DESC srcDesc{};
    D3D11_TEXTURE2D_DESC dstDesc{};
    srcHdr->GetDesc(&srcDesc);
    dstBgra->GetDesc(&dstDesc);
    if (srcDesc.Format != DXGI_FORMAT_R16G16B16A16_FLOAT ||
        dstDesc.Format != DXGI_FORMAT_B8G8R8A8_UNORM ||
        srcDesc.Width == 0 || srcDesc.Height == 0 ||
        srcDesc.Width != dstDesc.Width || srcDesc.Height != dstDesc.Height) {
        return false;
    }

    const float clampedSdrWhite = std::clamp(
        std::isfinite(sdrWhiteNits) ? sdrWhiteNits : kStandardSdrWhiteNits,
        kStandardSdrWhiteNits, 1000.0f);
    const float rawInputMax = std::isfinite(inputMaxNits) ? inputMaxNits : kDefaultHdrMaxNits;
    const float clampedInputMax = std::clamp(rawInputMax, clampedSdrWhite, 10000.0f);

    ComPtr<IDXGISurface> srcSurface;
    ComPtr<IDXGISurface> dstSurface;
    if (FAILED(srcHdr->QueryInterface(IID_PPV_ARGS(&srcSurface))) ||
        FAILED(dstBgra->QueryInterface(IID_PPV_ARGS(&dstSurface)))) {
        return false;
    }

    ComPtr<ID2D1Bitmap1> srcBitmap;
    const auto srcPropsIgnore = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_NONE,
        D2D1::PixelFormat(DXGI_FORMAT_R16G16B16A16_FLOAT, D2D1_ALPHA_MODE_IGNORE),
        96.0f, 96.0f);
    if (FAILED(d2dContext->CreateBitmapFromDxgiSurface(srcSurface.Get(), &srcPropsIgnore, &srcBitmap))) {
        const auto srcPropsPremul = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_NONE,
            D2D1::PixelFormat(DXGI_FORMAT_R16G16B16A16_FLOAT, D2D1_ALPHA_MODE_PREMULTIPLIED),
            96.0f, 96.0f);
        if (FAILED(d2dContext->CreateBitmapFromDxgiSurface(srcSurface.Get(), &srcPropsPremul, &srcBitmap))) {
            return false;
        }
    }

    ComPtr<ID2D1Bitmap1> dstBitmap;
    const auto dstProps = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE),
        96.0f, 96.0f);
    if (FAILED(d2dContext->CreateBitmapFromDxgiSurface(dstSurface.Get(), &dstProps, &dstBitmap))) {
        return false;
    }

    ComPtr<ID2D1Effect> toneMap;
    ComPtr<ID2D1Effect> colorMgmt;
    ComPtr<ID2D1ColorContext> scrgbContext;
    ComPtr<ID2D1ColorContext> srgbContext;
    if (FAILED(d2dContext->CreateEffect(kClsidD2D1HdrToneMap, &toneMap)) ||
        FAILED(d2dContext->CreateEffect(kClsidD2D1ColorManagement, &colorMgmt)) ||
        FAILED(d2dContext->CreateColorContext(D2D1_COLOR_SPACE_SCRGB, nullptr, 0, &scrgbContext)) ||
        FAILED(d2dContext->CreateColorContext(D2D1_COLOR_SPACE_SRGB, nullptr, 0, &srgbContext))) {
        return false;
    }

    ComPtr<ID2D1Image> toneMapInput = srcBitmap;
    ComPtr<ID2D1Effect> whiteLevel;
    // D2D1WhiteLevelAdjustment умножает цвет на (InputWhiteLevel / OutputWhiteLevel),
    // поэтому для нормализации SDR-белого монитора к scRGB 1.0 (80 нит) передаём 80 / sdrWhiteNits.
    const float whiteScale = kStandardSdrWhiteNits / clampedSdrWhite;
    if (std::fabs(clampedSdrWhite - kStandardSdrWhiteNits) > 0.01f) {
        if (FAILED(d2dContext->CreateEffect(kClsidD2D1WhiteLevelAdjustment, &whiteLevel))) {
            return false;
        }
        whiteLevel->SetInput(0, srcBitmap.Get());
        if (FAILED(whiteLevel->SetValue(D2D1_WHITELEVELADJUSTMENT_PROP_INPUT_WHITE_LEVEL, kStandardSdrWhiteNits)) ||
            FAILED(whiteLevel->SetValue(D2D1_WHITELEVELADJUSTMENT_PROP_OUTPUT_WHITE_LEVEL, clampedSdrWhite))) {
            return false;
        }
        whiteLevel->GetOutput(&toneMapInput);
    }

    const float normalizedInputMax = std::max(kStandardSdrWhiteNits, clampedInputMax * whiteScale);
    toneMap->SetInput(0, toneMapInput.Get());
    // В DISPLAY_MODE_HDR кривая оставляет SDR-диапазон до 80 нит практически линейным,
    // а пики выше SDR-белого плавно прижимает без затемнения обычных UI-пикселей.
    if (FAILED(toneMap->SetValue(D2D1_HDRTONEMAP_PROP_INPUT_MAX_LUMINANCE, normalizedInputMax)) ||
        FAILED(toneMap->SetValue(D2D1_HDRTONEMAP_PROP_OUTPUT_MAX_LUMINANCE, kStandardSdrWhiteNits)) ||
        FAILED(toneMap->SetValue(D2D1_HDRTONEMAP_PROP_DISPLAY_MODE, D2D1_HDRTONEMAP_DISPLAY_MODE_HDR))) {
        return false;
    }

    ComPtr<ID2D1Image> toneMapOutput;
    toneMap->GetOutput(&toneMapOutput);
    colorMgmt->SetInput(0, toneMapOutput.Get());
    if (FAILED(colorMgmt->SetValue(D2D1_COLORMANAGEMENT_PROP_SOURCE_COLOR_CONTEXT, scrgbContext.Get())) ||
        FAILED(colorMgmt->SetValue(D2D1_COLORMANAGEMENT_PROP_DESTINATION_COLOR_CONTEXT, srgbContext.Get())) ||
        FAILED(colorMgmt->SetValue(D2D1_COLORMANAGEMENT_PROP_ALPHA_MODE, D2D1_COLORMANAGEMENT_ALPHA_MODE_PREMULTIPLIED)) ||
        FAILED(colorMgmt->SetValue(D2D1_COLORMANAGEMENT_PROP_QUALITY, D2D1_COLORMANAGEMENT_QUALITY_NORMAL))) {
        return false;
    }

    ComPtr<ID2D1Image> finalOutput;
    colorMgmt->GetOutput(&finalOutput);

    D2DContextStateGuard stateGuard(d2dContext);
    d2dContext->SetTarget(dstBitmap.Get());
    d2dContext->SetUnitMode(D2D1_UNIT_MODE_PIXELS);
    d2dContext->SetDpi(96.0f, 96.0f);
    d2dContext->SetTransform(D2D1::Matrix3x2F::Identity());
    d2dContext->BeginDraw();
    d2dContext->DrawImage(
        finalOutput.Get(),
        D2D1::Point2F(0.0f, 0.0f),
        D2D1::RectF(0.0f, 0.0f, static_cast<float>(srcDesc.Width), static_cast<float>(srcDesc.Height)),
        D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR,
        D2D1_COMPOSITE_MODE_SOURCE_COPY);
    const HRESULT endHr = d2dContext->EndDraw();
    immediate->Flush();
    return SUCCEEDED(endHr);
}

std::uint32_t SampleGpuPixel(
    ID3D11Device* device,
    ID3D11DeviceContext* immediate,
    ID3D11Texture2D* texture,
    int localX,
    int localY) {
    if (!device || !immediate || !texture) return 0;

    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);
    if (desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM || desc.SampleDesc.Count != 1 ||
        localX < 0 || localY < 0 ||
        static_cast<UINT>(localX) >= desc.Width || static_cast<UINT>(localY) >= desc.Height) {
        return 0;
    }

    D3D11_TEXTURE2D_DESC stagingDesc{};
    stagingDesc.Width = 1;
    stagingDesc.Height = 1;
    stagingDesc.MipLevels = 1;
    stagingDesc.ArraySize = 1;
    stagingDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    stagingDesc.SampleDesc.Count = 1;
    stagingDesc.Usage = D3D11_USAGE_STAGING;
    stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(device->CreateTexture2D(&stagingDesc, nullptr, &staging))) return 0;

    const D3D11_BOX box{
        static_cast<UINT>(localX),
        static_cast<UINT>(localY),
        0,
        static_cast<UINT>(localX) + 1u,
        static_cast<UINT>(localY) + 1u,
        1
    };
    immediate->CopySubresourceRegion(staging.Get(), 0, 0, 0, 0, texture, 0, &box);

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(immediate->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped)) || !mapped.pData) {
        return 0;
    }
    const std::uint32_t bgra = *static_cast<const std::uint32_t*>(mapped.pData);
    immediate->Unmap(staging.Get(), 0);
    return bgra & 0x00ffffffu;
}

bool ReadGpuRect(
    ID3D11Device* device,
    ID3D11DeviceContext* immediate,
    ID3D11Texture2D* texture,
    const RECT& localRect,
    std::uint32_t* dstPixels,
    int dstStridePixels) {
    if (!device || !immediate || !texture || !dstPixels || dstStridePixels <= 0) return false;

    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);
    if (desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM || desc.SampleDesc.Count != 1 ||
        localRect.left < 0 || localRect.top < 0 ||
        localRect.right <= localRect.left || localRect.bottom <= localRect.top ||
        static_cast<UINT>(localRect.right) > desc.Width ||
        static_cast<UINT>(localRect.bottom) > desc.Height) {
        return false;
    }

    const int width = localRect.right - localRect.left;
    const int height = localRect.bottom - localRect.top;
    if (dstStridePixels < width) return false;

    D3D11_TEXTURE2D_DESC stagingDesc{};
    stagingDesc.Width = static_cast<UINT>(width);
    stagingDesc.Height = static_cast<UINT>(height);
    stagingDesc.MipLevels = 1;
    stagingDesc.ArraySize = 1;
    stagingDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    stagingDesc.SampleDesc.Count = 1;
    stagingDesc.Usage = D3D11_USAGE_STAGING;
    stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(device->CreateTexture2D(&stagingDesc, nullptr, &staging))) return false;

    const D3D11_BOX box{
        static_cast<UINT>(localRect.left),
        static_cast<UINT>(localRect.top),
        0,
        static_cast<UINT>(localRect.right),
        static_cast<UINT>(localRect.bottom),
        1
    };
    immediate->CopySubresourceRegion(staging.Get(), 0, 0, 0, 0, texture, 0, &box);

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(immediate->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped)) || !mapped.pData) {
        return false;
    }

    const auto* srcBase = static_cast<const std::uint8_t*>(mapped.pData);
    for (int y = 0; y < height; ++y) {
        const auto* srcRow = reinterpret_cast<const std::uint32_t*>(srcBase + static_cast<size_t>(y) * mapped.RowPitch);
        std::uint32_t* dstRow = dstPixels + static_cast<size_t>(y) * static_cast<size_t>(dstStridePixels);
        for (int x = 0; x < width; ++x) {
            dstRow[x] = srcRow[x] | 0xff000000u;
        }
    }
    immediate->Unmap(staging.Get(), 0);
    return true;
}

} // namespace sparkshot
