#pragma once
#include <windows.h>
#include <d2d1_1.h>
#include <d3d11.h>
#include <dcomp.h>
#include <dxgi1_3.h>
#include <wrl/client.h>
#include <vector>
#include <cstdint>

namespace sparkshot {
// Одно устройство D3D11/D2D1/DirectComposition обслуживает независимые поверхности вывода (по одной на монитор).
class Renderer {
public:
    class Surface {
    public:
        struct DrawLock {
            RECT localRect{};
            POINT atlasOffset{};
            bool partial{};
            bool active{};
            Microsoft::WRL::ComPtr<ID2D1Bitmap1> target;
        };

        Surface() = default;
        Surface(const Surface&) = delete;
        Surface& operator=(const Surface&) = delete;
        Surface(Surface&& other) noexcept;
        Surface& operator=(Surface&& other) noexcept;
        ~Surface();
        void Release(ID2D1DeviceContext* canvas = nullptr, IDCompositionDevice* dcomp = nullptr) noexcept;
        bool Valid() const noexcept { return dcompSurface_ != nullptr || offscreenTarget_ != nullptr; }
        bool IsOffscreen() const noexcept { return offscreenTexture_ != nullptr; }
        HANDLE FrameReady() const noexcept { return ready_; }
        UINT Width() const noexcept { return width_; }
        UINT Height() const noexcept { return height_; }
        bool FullPresented() const noexcept { return fullPresented_; }
        // Захватывает область поверхности для рисования Direct2D; возвращает S_FALSE при пустой грязной области.
        HRESULT BeginDraw(ID2D1DeviceContext* canvas, const RECT* dirty, DrawLock& out);
        HRESULT EndDraw(ID2D1DeviceContext* canvas, DrawLock& lock) noexcept;
        // Копирует область width_ x height_ исходной текстуры напрямую в поверхность без DXGI swap chain.
        HRESULT CopyTexture(ID3D11DeviceContext* immediate, ID3D11Texture2D* source) noexcept;
        std::vector<std::uint32_t> ReadPixels(ID3D11Device* device, ID3D11DeviceContext* immediate) const;
    private:
        friend class Renderer;
        Microsoft::WRL::ComPtr<IDCompositionTarget> dcompTarget_;
        Microsoft::WRL::ComPtr<IDCompositionVisual> dcompVisual_;
        Microsoft::WRL::ComPtr<IDCompositionSurface> dcompSurface_;
        Microsoft::WRL::ComPtr<ID2D1Bitmap1> offscreenTarget_;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> offscreenTexture_;
        HANDLE ready_{};
        UINT width_{}, height_{};
        bool fullPresented_{};
    };

    Renderer() = default;
    Renderer(const Renderer&) = delete;
    Renderer& operator=(const Renderer&) = delete;
    ~Renderer();

    void Initialize(ID2D1Factory1* factory, bool software = false);
    Surface CreateSurface(ID2D1Factory1* factory, HWND window, UINT width, UINT height, bool offscreen = false, bool software = false);
    HRESULT Commit(bool wait = false) noexcept;
    void Trim() noexcept;
    void Reset() noexcept;
    ID2D1DeviceContext* Context() const noexcept { return canvas_.Get(); }
    ID3D11Device* Device() const noexcept { return device_.Get(); }
    ID3D11DeviceContext* Immediate() const noexcept { return immediate_.Get(); }
    IDCompositionDevice* DComp() const noexcept { return dcomp_.Get(); }
    UINT32 MaximumBitmapSize() const noexcept;
    bool Hardware() const noexcept { return hardware_; }
private:
    HRESULT CreateDevice(ID2D1Factory1* factory, D3D_DRIVER_TYPE driver);
    void EnsureDComp();
    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> immediate_;
    Microsoft::WRL::ComPtr<ID2D1Device> d2dDevice_;
    Microsoft::WRL::ComPtr<ID2D1DeviceContext> canvas_;
    Microsoft::WRL::ComPtr<IDCompositionDevice> dcomp_;
    bool hardware_{};
};
}
