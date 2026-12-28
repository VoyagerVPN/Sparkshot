#include "localization.hpp"
#include "renderer.hpp"
#include <stdexcept>
#include <cstring>
#include <utility>

namespace sparkshot {
using Microsoft::WRL::ComPtr;
namespace {
void Check(HRESULT result) {
    if (FAILED(result)) throw LocalizedError(TextId::ErrorCouldNotInitializeSparkshotGraphics);
}
bool IsCompatibleBgraFormat(DXGI_FORMAT format) noexcept {
    return format == DXGI_FORMAT_B8G8R8A8_UNORM
        || format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB
        || format == DXGI_FORMAT_B8G8R8A8_TYPELESS;
}
bool SameDevice(ID3D11Device* a, ID3D11Device* b) noexcept {
    return a && b && a == b;
}
}

Renderer::Surface::Surface(Surface&& other) noexcept
    : dcompTarget_(std::move(other.dcompTarget_))
    , dcompVisual_(std::move(other.dcompVisual_))
    , dcompSurface_(std::move(other.dcompSurface_))
    , offscreenTarget_(std::move(other.offscreenTarget_))
    , offscreenTexture_(std::move(other.offscreenTexture_))
    , ready_(std::exchange(other.ready_, nullptr))
    , width_(std::exchange(other.width_, 0))
    , height_(std::exchange(other.height_, 0))
    , fullPresented_(std::exchange(other.fullPresented_, false)) {}

Renderer::Surface& Renderer::Surface::operator=(Surface&& other) noexcept {
    if (this != &other) {
        Release();
        dcompTarget_ = std::move(other.dcompTarget_);
        dcompVisual_ = std::move(other.dcompVisual_);
        dcompSurface_ = std::move(other.dcompSurface_);
        offscreenTarget_ = std::move(other.offscreenTarget_);
        offscreenTexture_ = std::move(other.offscreenTexture_);
        ready_ = std::exchange(other.ready_, nullptr);
        width_ = std::exchange(other.width_, 0);
        height_ = std::exchange(other.height_, 0);
        fullPresented_ = std::exchange(other.fullPresented_, false);
    }
    return *this;
}

Renderer::Surface::~Surface() { Release(); }

void Renderer::Surface::Release(ID2D1DeviceContext* canvas, IDCompositionDevice* dcomp) noexcept {
    if (canvas) canvas->SetTarget(nullptr);
    const bool hadDComp = dcompTarget_ != nullptr || dcompVisual_ != nullptr || dcompSurface_ != nullptr;
    if (dcompVisual_) dcompVisual_->SetContent(nullptr);
    if (dcompTarget_) dcompTarget_->SetRoot(nullptr);
    dcompVisual_.Reset();
    dcompSurface_.Reset();
    dcompTarget_.Reset();
    offscreenTarget_.Reset();
    offscreenTexture_.Reset();
    if (ready_) {
        CloseHandle(ready_);
        ready_ = nullptr;
    }
    width_ = height_ = 0;
    fullPresented_ = false;
    if (hadDComp && dcomp) dcomp->Commit();
}

HRESULT Renderer::Surface::BeginDraw(ID2D1DeviceContext* canvas, const RECT* dirty, DrawLock& out) {
    out = {};
    if (!canvas || width_ == 0 || height_ == 0) return E_UNEXPECTED;
    const RECT bounds{0, 0, static_cast<LONG>(width_), static_cast<LONG>(height_)};
    RECT area = bounds;
    if (dirty && fullPresented_) {
        if (!IntersectRect(&area, dirty, &bounds) || IsRectEmpty(&area)) return S_FALSE;
        out.partial = !EqualRect(&area, &bounds);
    }
    if (dcompSurface_) {
        ComPtr<IDXGISurface> dxgiSurface;
        HRESULT hr = dcompSurface_->BeginDraw(out.partial ? &area : nullptr, IID_PPV_ARGS(&dxgiSurface), &out.atlasOffset);
        if (FAILED(hr)) return hr;
        const auto props = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96, 96);
        hr = canvas->CreateBitmapFromDxgiSurface(dxgiSurface.Get(), &props, &out.target);
        if (FAILED(hr)) {
            dcompSurface_->EndDraw();
            return hr;
        }
        canvas->SetDpi(96, 96);
        canvas->SetTarget(out.target.Get());
        out.localRect = area;
        out.active = true;
        return S_OK;
    }
    if (offscreenTarget_) {
        out.localRect = area;
        out.atlasOffset = {area.left, area.top};
        out.target = offscreenTarget_;
        canvas->SetDpi(96, 96);
        canvas->SetTarget(offscreenTarget_.Get());
        out.active = true;
        return S_OK;
    }
    return E_UNEXPECTED;
}

HRESULT Renderer::Surface::EndDraw(ID2D1DeviceContext* canvas, DrawLock& lock) noexcept {
    if (!lock.active) return S_OK;
    if (canvas) canvas->SetTarget(nullptr);
    lock.target.Reset();
    lock.active = false;
    if (dcompSurface_) {
        const HRESULT hr = dcompSurface_->EndDraw();
        if (SUCCEEDED(hr)) fullPresented_ = true;
        return hr;
    }
    fullPresented_ = true;
    if (ready_) SetEvent(ready_);
    return S_OK;
}

HRESULT Renderer::Surface::CopyTexture(ID3D11DeviceContext* immediate, ID3D11Texture2D* source) noexcept {
    if (!immediate || !source) return E_INVALIDARG;
    if (width_ == 0 || height_ == 0) return E_UNEXPECTED;
    D3D11_TEXTURE2D_DESC srcDesc{};
    source->GetDesc(&srcDesc);
    if (srcDesc.Width < width_ || srcDesc.Height < height_ || srcDesc.SampleDesc.Count != 1
        || !IsCompatibleBgraFormat(srcDesc.Format)) {
        return E_INVALIDARG;
    }
    // CopySubresourceRegion возвращает void и молча игнорирует вызов между разными устройствами.
    ComPtr<ID3D11Device> immediateDevice;
    ComPtr<ID3D11Device> sourceDevice;
    immediate->GetDevice(&immediateDevice);
    source->GetDevice(&sourceDevice);
    if (!SameDevice(immediateDevice.Get(), sourceDevice.Get())) return E_INVALIDARG;
    const D3D11_BOX box{0, 0, 0, width_, height_, 1};
    if (dcompSurface_) {
        ComPtr<ID3D11Texture2D> dstTex;
        POINT offset{};
        HRESULT hr = dcompSurface_->BeginDraw(nullptr, IID_PPV_ARGS(&dstTex), &offset);
        if (FAILED(hr)) return hr;
        if (!dstTex || offset.x < 0 || offset.y < 0) {
            dstTex.Reset();
            dcompSurface_->EndDraw();
            return E_UNEXPECTED;
        }
        ComPtr<ID3D11Device> dstDevice;
        dstTex->GetDevice(&dstDevice);
        if (!SameDevice(immediateDevice.Get(), dstDevice.Get())) {
            dstTex.Reset();
            dcompSurface_->EndDraw();
            return E_INVALIDARG;
        }
        D3D11_TEXTURE2D_DESC dstDesc{};
        dstTex->GetDesc(&dstDesc);
        if (static_cast<UINT64>(offset.x) + width_ > dstDesc.Width ||
            static_cast<UINT64>(offset.y) + height_ > dstDesc.Height) {
            dstTex.Reset();
            dcompSurface_->EndDraw();
            return E_UNEXPECTED;
        }
        if (!IsCompatibleBgraFormat(dstDesc.Format)) {
            dstTex.Reset();
            dcompSurface_->EndDraw();
            return E_INVALIDARG;
        }
        if (dstTex.Get() != source) {
            immediate->CopySubresourceRegion(
                dstTex.Get(), 0, static_cast<UINT>(offset.x), static_cast<UINT>(offset.y), 0, source, 0, &box);
        }
        // DComp требует освободить выданную текстуру перед EndDraw.
        dstTex.Reset();
        hr = dcompSurface_->EndDraw();
        if (SUCCEEDED(hr)) fullPresented_ = true;
        return hr;
    }
    if (offscreenTexture_) {
        ComPtr<ID3D11Device> dstDevice;
        offscreenTexture_->GetDevice(&dstDevice);
        if (!SameDevice(immediateDevice.Get(), dstDevice.Get())) return E_INVALIDARG;
        if (offscreenTexture_.Get() != source) {
            immediate->CopySubresourceRegion(offscreenTexture_.Get(), 0, 0, 0, 0, source, 0, &box);
        }
        fullPresented_ = true;
        if (ready_) SetEvent(ready_);
        return S_OK;
    }
    return E_UNEXPECTED;
}

std::vector<std::uint32_t> Renderer::Surface::ReadPixels(ID3D11Device* device, ID3D11DeviceContext* immediate) const {
    if (!device || !immediate || !offscreenTexture_ || width_ == 0 || height_ == 0) return {};
    D3D11_TEXTURE2D_DESC desc{};
    offscreenTexture_->GetDesc(&desc);
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    desc.MiscFlags = 0;
    ComPtr<ID3D11Texture2D> staging;
    Check(device->CreateTexture2D(&desc, nullptr, &staging));
    immediate->CopyResource(staging.Get(), offscreenTexture_.Get());
    D3D11_MAPPED_SUBRESOURCE mapped{};
    Check(immediate->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped));
    std::vector<std::uint32_t> result(static_cast<size_t>(width_) * height_);
    const size_t rowBytes = static_cast<size_t>(width_) * 4;
    for (UINT y = 0; y < height_; ++y) {
        std::memcpy(result.data() + static_cast<size_t>(y) * width_,
            static_cast<const char*>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch, rowBytes);
    }
    immediate->Unmap(staging.Get(), 0);
    for (auto& pixel : result) pixel |= 0xff000000;
    return result;
}

Renderer::~Renderer() { Reset(); }

HRESULT Renderer::CreateDevice(ID2D1Factory1* factory, D3D_DRIVER_TYPE driver) {
    dcomp_.Reset();
    device_.Reset();
    immediate_.Reset();
    d2dDevice_.Reset();
    canvas_.Reset();
    constexpr D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0
    };
    HRESULT result = D3D11CreateDevice(nullptr, driver, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
        levels, static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION, &device_, nullptr, &immediate_);
    if (result == E_INVALIDARG) {
        result = D3D11CreateDevice(nullptr, driver, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
            levels + 1, static_cast<UINT>(std::size(levels) - 1), D3D11_SDK_VERSION, &device_, nullptr, &immediate_);
    }
    ComPtr<IDXGIDevice> dxgi;
    if (SUCCEEDED(result)) result = device_.As(&dxgi);
    if (SUCCEEDED(result)) result = factory->CreateDevice(dxgi.Get(), &d2dDevice_);
    if (SUCCEEDED(result)) result = d2dDevice_->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &canvas_);
    return result;
}

void Renderer::EnsureDComp() {
    if (dcomp_) return;
    ComPtr<IDXGIDevice> dxgi;
    Check(device_.As(&dxgi));
    Check(DCompositionCreateDevice(dxgi.Get(), IID_PPV_ARGS(&dcomp_)));
}

void Renderer::Initialize(ID2D1Factory1* factory, bool software) {
    if (device_ && canvas_) return;
    // WARP — резерв при недоступном аппаратном устройстве, а не реакция на временную загрузку игры.
    hardware_ = !software && SUCCEEDED(CreateDevice(factory, D3D_DRIVER_TYPE_HARDWARE));
    if (!hardware_) Check(CreateDevice(factory, D3D_DRIVER_TYPE_WARP));
}

Renderer::Surface Renderer::CreateSurface(ID2D1Factory1* factory, HWND window, UINT width, UINT height, bool offscreen, bool software) {
    if (width == 0 || height == 0) throw LocalizedError(TextId::ErrorCouldNotInitializeSparkshotGraphics);
    Initialize(factory, software);
    Surface surface;
    surface.width_ = width;
    surface.height_ = height;
    if (!offscreen) {
        // DirectComposition surface без DXGI swap chain: аппаратный Direct2D в композиторе Windows
        // без повышения окна до DirectFlip/Independent Flip (не переводит G-Sync в игровой режим).
        EnsureDComp();
        Check(dcomp_->CreateTargetForHwnd(window, FALSE, &surface.dcompTarget_));
        Check(dcomp_->CreateVisual(&surface.dcompVisual_));
        Check(dcomp_->CreateSurface(width, height, DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_ALPHA_MODE_IGNORE, &surface.dcompSurface_));
        Check(surface.dcompVisual_->SetContent(surface.dcompSurface_.Get()));
        Check(surface.dcompTarget_->SetRoot(surface.dcompVisual_.Get()));
    } else {
        // Изолированные проверки не создают видимого окна и не вмешиваются в ввод пользователя.
        surface.ready_ = CreateEventW(nullptr, FALSE, TRUE, nullptr);
        if (!surface.ready_) throw LocalizedError(TextId::ErrorTheRenderingTestEventIsUnavailable);
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = width;
        desc.Height = height;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        Check(device_->CreateTexture2D(&desc, nullptr, &surface.offscreenTexture_));
        ComPtr<IDXGISurface> backBuffer;
        Check(surface.offscreenTexture_.As(&backBuffer));
        const auto props = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_TARGET,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96, 96);
        Check(canvas_->CreateBitmapFromDxgiSurface(backBuffer.Get(), &props, &surface.offscreenTarget_));
    }
    return surface;
}

HRESULT Renderer::Commit(bool wait) noexcept {
    if (!dcomp_) return S_OK;
    HRESULT hr = dcomp_->Commit();
    if (SUCCEEDED(hr) && wait) hr = dcomp_->WaitForCommitCompletion();
    return hr;
}

void Renderer::Trim() noexcept {
    if (canvas_) canvas_->SetTarget(nullptr);
    if (immediate_) {
        immediate_->ClearState();
        immediate_->Flush();
    }
    if (device_) {
        ComPtr<IDXGIDevice3> dxgi3;
        if (SUCCEEDED(device_.As(&dxgi3))) dxgi3->Trim();
    }
}

void Renderer::Reset() noexcept {
    if (canvas_) canvas_->SetTarget(nullptr);
    if (immediate_) {
        immediate_->ClearState();
        immediate_->Flush();
    }
    dcomp_.Reset();
    canvas_.Reset();
    d2dDevice_.Reset();
    immediate_.Reset();
    device_.Reset();
    hardware_ = false;
}

UINT32 Renderer::MaximumBitmapSize() const noexcept {
    return canvas_ ? canvas_->GetMaximumBitmapSize() : 0;
}
}
