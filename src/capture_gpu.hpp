#pragma once
#include "image.hpp"
#include <windows.h>
#include <d2d1_1.h>
#include <d3d11.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <cstdint>
#include <vector>

namespace sparkshot {

struct CapturedMonitor {
    HMONITOR monitor{};
    RECT screenRect{};
    int offsetX{};
    int offsetY{};
    int width{};
    int height{};
    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> bitmap;
    bool usedGdiFallback{};
    bool usedHdrToneMap{};
};

// Двухфазный захват экрана: Arm() вооружает DuplicateOutput1 до скрытия UI или подготовки
// поверхностей, AcquireAndFinish() забирает кадры с per-monitor GDI-фолбэком и сразу
// освобождает все IDXGIOutputDuplication, чтобы не удерживать DWM/G-Sync в трее.
class CaptureSession {
public:
    CaptureSession() = default;
    CaptureSession(const CaptureSession&) = delete;
    CaptureSession& operator=(const CaptureSession&) = delete;
    CaptureSession(CaptureSession&&) noexcept = default;
    CaptureSession& operator=(CaptureSession&&) noexcept = default;
    ~CaptureSession();

    void Arm(ID3D11Device* device, bool useSoftware);
    std::vector<CapturedMonitor> AcquireAndFinish(
        ID3D11Device* device,
        ID3D11DeviceContext* immediate,
        ID2D1DeviceContext* d2dContext);
    void Reset() noexcept;

    const RECT& VirtualBounds() const noexcept { return virtualBounds_; }
    bool Armed() const noexcept { return armed_; }
    size_t MonitorCount() const noexcept { return pending_.size(); }

    static CapturedMonitor CreateFromImage(
        ID3D11Device* device,
        ID2D1DeviceContext* d2dContext,
        const Image& image);

private:
    struct PendingMonitor {
        HMONITOR monitor{};
        RECT screenRect{};
        int offsetX{};
        int offsetY{};
        int width{};
        int height{};
        float inputMaxNits{1000.0f};
        Microsoft::WRL::ComPtr<IDXGIOutputDuplication> duplication;
    };

    Microsoft::WRL::ComPtr<IDXGIFactory6> factory_;
    RECT virtualBounds_{};
    std::vector<PendingMonitor> pending_;
    bool armed_{};
};

// Выполняет тонмаппинг scRGB (R16G16B16A16_FLOAT) в SDR (B8G8R8A8_UNORM) через D2D1.
bool ToneMapHdrToSdr(
    ID3D11Device* device,
    ID3D11DeviceContext* immediate,
    ID2D1DeviceContext* d2dContext,
    ID3D11Texture2D* srcHdr,
    float sdrWhiteNits,
    float inputMaxNits,
    ID3D11Texture2D* dstBgra) noexcept;

// Читает 1x1 пиксель через staging-копию; возвращает RGB 0x00RRGGBB (0 вне границ или при ошибке).
std::uint32_t SampleGpuPixel(
    ID3D11Device* device,
    ID3D11DeviceContext* immediate,
    ID3D11Texture2D* texture,
    int localX,
    int localY);

// Лениво читает прямоугольник localRect из текстуры B8G8R8A8_UNORM в dstPixels с альфой 0xff000000u.
bool ReadGpuRect(
    ID3D11Device* device,
    ID3D11DeviceContext* immediate,
    ID3D11Texture2D* texture,
    const RECT& localRect,
    std::uint32_t* dstPixels,
    int dstStridePixels);

} // namespace sparkshot
