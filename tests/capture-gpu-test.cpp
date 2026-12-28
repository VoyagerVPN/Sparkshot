#include "capture_gpu.hpp"
#include "image.hpp"
#include "renderer.hpp"
#include <wrl/client.h>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {
using Microsoft::WRL::ComPtr;

std::uint16_t FloatToHalf(float value) noexcept {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    const std::uint32_t sign = (bits >> 16) & 0x8000u;
    int exp = static_cast<int>((bits >> 23) & 0xffu) - 127 + 15;
    std::uint32_t mant = bits & 0x007fffffu;
    if (exp <= 0) {
        if (exp < -10) return static_cast<std::uint16_t>(sign);
        mant |= 0x00800000u;
        const int shift = 14 - exp;
        return static_cast<std::uint16_t>(sign | (mant >> shift));
    }
    if (exp >= 31) return static_cast<std::uint16_t>(sign | 0x7c00u);
    return static_cast<std::uint16_t>(sign | (static_cast<std::uint32_t>(exp) << 10) | (mant >> 13));
}

bool Check(bool cond, const char* msg) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        return false;
    }
    return true;
}

bool TestCreateSampleAndRead() {
    ComPtr<ID2D1Factory1> factory;
    if (!Check(SUCCEEDED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, IID_PPV_ARGS(&factory))), "D2D1CreateFactory")) {
        return false;
    }
    sparkshot::Renderer renderer;
    renderer.Initialize(factory.Get(), true);

    sparkshot::Image img{10, 20, 8, 6, {}};
    img.pixels.resize(8 * 6);
    for (int y = 0; y < img.height; ++y) {
        for (int x = 0; x < img.width; ++x) {
            const std::uint32_t r = static_cast<std::uint32_t>(x * 32);
            const std::uint32_t g = static_cast<std::uint32_t>(y * 40);
            const std::uint32_t b = static_cast<std::uint32_t>((x + y) * 16);
            // Намеренно нулевая альфа, чтобы проверить принудительный 0xff000000u в ReadGpuRect.
            img.pixels[static_cast<size_t>(y) * img.width + x] = (r << 16) | (g << 8) | b;
        }
    }

    auto cm = sparkshot::CaptureSession::CreateFromImage(renderer.Device(), renderer.Context(), img);
    if (!Check(cm.texture != nullptr && cm.bitmap != nullptr, "CreateFromImage resources")) return false;
    if (!Check(cm.width == 8 && cm.height == 6 && cm.offsetX == 0 && cm.offsetY == 0, "CreateFromImage geometry")) return false;
    if (!Check(cm.screenRect.left == 10 && cm.screenRect.top == 20 && cm.screenRect.right == 18 && cm.screenRect.bottom == 26, "CreateFromImage screenRect")) return false;

    D3D11_TEXTURE2D_DESC desc{};
    cm.texture->GetDesc(&desc);
    if (!Check(desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM, "texture format")) return false;
    if (!Check((desc.BindFlags & (D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET)) ==
               (D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET), "texture bind flags")) return false;

    for (int y = 0; y < img.height; ++y) {
        for (int x = 0; x < img.width; ++x) {
            const std::uint32_t expected = img.pixels[static_cast<size_t>(y) * img.width + x] & 0x00ffffffu;
            const std::uint32_t actual = sparkshot::SampleGpuPixel(renderer.Device(), renderer.Immediate(), cm.texture.Get(), x, y);
            if (!Check(actual == expected, "SampleGpuPixel exact match")) return false;
        }
    }
    if (!Check(sparkshot::SampleGpuPixel(renderer.Device(), renderer.Immediate(), cm.texture.Get(), -1, 0) == 0, "SampleGpuPixel -x")) return false;
    if (!Check(sparkshot::SampleGpuPixel(renderer.Device(), renderer.Immediate(), cm.texture.Get(), 8, 0) == 0, "SampleGpuPixel +x")) return false;
    if (!Check(sparkshot::SampleGpuPixel(renderer.Device(), renderer.Immediate(), cm.texture.Get(), 0, 6) == 0, "SampleGpuPixel +y")) return false;

    constexpr int stride = 7;
    std::vector<std::uint32_t> crop(static_cast<size_t>(stride) * 3, 0x11223344u);
    const RECT rect{2, 1, 6, 4}; // 4x3
    if (!Check(sparkshot::ReadGpuRect(renderer.Device(), renderer.Immediate(), cm.texture.Get(), rect, crop.data(), stride), "ReadGpuRect ok")) return false;
    for (int y = 0; y < 3; ++y) {
        for (int x = 0; x < 4; ++x) {
            const std::uint32_t expected = (img.pixels[static_cast<size_t>(y + 1) * img.width + (x + 2)] & 0x00ffffffu) | 0xff000000u;
            if (!Check(crop[static_cast<size_t>(y) * stride + x] == expected, "ReadGpuRect pixel + alpha")) return false;
        }
        // Поля за пределами ширины кропа внутри stride не должны перезаписываться.
        for (int x = 4; x < stride; ++x) {
            if (!Check(crop[static_cast<size_t>(y) * stride + x] == 0x11223344u, "ReadGpuRect stride guard")) return false;
        }
    }

    if (!Check(!sparkshot::ReadGpuRect(renderer.Device(), renderer.Immediate(), cm.texture.Get(), {-1, 0, 2, 2}, crop.data(), stride), "ReadGpuRect reject negative")) return false;
    if (!Check(!sparkshot::ReadGpuRect(renderer.Device(), renderer.Immediate(), cm.texture.Get(), {0, 0, 9, 2}, crop.data(), 9), "ReadGpuRect reject overflow")) return false;
    if (!Check(!sparkshot::ReadGpuRect(renderer.Device(), renderer.Immediate(), cm.texture.Get(), {2, 2, 2, 4}, crop.data(), stride), "ReadGpuRect reject empty")) return false;
    if (!Check(!sparkshot::ReadGpuRect(renderer.Device(), renderer.Immediate(), cm.texture.Get(), rect, crop.data(), 3), "ReadGpuRect reject small stride")) return false;
    return true;
}

bool TestHdrToneMap() {
    ComPtr<ID2D1Factory1> factory;
    if (!Check(SUCCEEDED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, IID_PPV_ARGS(&factory))), "HDR D2D1CreateFactory")) {
        return false;
    }
    sparkshot::Renderer renderer;
    renderer.Initialize(factory.Get(), true);

    constexpr int w = 4;
    constexpr int h = 1;
    // scRGB: 1.0 = 80 нит. При SDR white = 240 нит (3.0):
    // x=0: чёрный (0), x=1: ~средний серый (0.214 * 3.0), x=2: SDR-белый (3.0), x=3: HDR-пик (12.5 = 1000 нит).
    const float samples[4] = {0.0f, 0.214041f * 3.0f, 3.0f, 12.5f};
    std::uint16_t hdrData[w * h * 4]{};
    for (int x = 0; x < w; ++x) {
        const std::uint16_t v = FloatToHalf(samples[x]);
        hdrData[x * 4 + 0] = v;
        hdrData[x * 4 + 1] = v;
        hdrData[x * 4 + 2] = v;
        hdrData[x * 4 + 3] = FloatToHalf(1.0f);
    }

    D3D11_TEXTURE2D_DESC hdrDesc{};
    hdrDesc.Width = w;
    hdrDesc.Height = h;
    hdrDesc.MipLevels = 1;
    hdrDesc.ArraySize = 1;
    hdrDesc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    hdrDesc.SampleDesc.Count = 1;
    hdrDesc.Usage = D3D11_USAGE_DEFAULT;
    hdrDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init{hdrData, w * 8, 0};
    ComPtr<ID3D11Texture2D> hdrTex;
    if (!Check(SUCCEEDED(renderer.Device()->CreateTexture2D(&hdrDesc, &init, &hdrTex)), "Create HDR tex")) return false;

    D3D11_TEXTURE2D_DESC sdrDesc{};
    sdrDesc.Width = w;
    sdrDesc.Height = h;
    sdrDesc.MipLevels = 1;
    sdrDesc.ArraySize = 1;
    sdrDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sdrDesc.SampleDesc.Count = 1;
    sdrDesc.Usage = D3D11_USAGE_DEFAULT;
    sdrDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    ComPtr<ID3D11Texture2D> sdrTex;
    if (!Check(SUCCEEDED(renderer.Device()->CreateTexture2D(&sdrDesc, nullptr, &sdrTex)), "Create SDR tex")) return false;

    if (!Check(sparkshot::ToneMapHdrToSdr(
            renderer.Device(), renderer.Immediate(), renderer.Context(), hdrTex.Get(), 240.0f, 1000.0f, sdrTex.Get()),
            "ToneMapHdrToSdr")) {
        return false;
    }

    std::uint32_t out[w]{};
    const RECT rect{0, 0, w, h};
    if (!Check(sparkshot::ReadGpuRect(renderer.Device(), renderer.Immediate(), sdrTex.Get(), rect, out, w), "Read HDR result")) return false;

    const auto r = [](std::uint32_t px) { return static_cast<int>((px >> 16) & 0xffu); };
    const int c0 = r(out[0]);
    const int c1 = r(out[1]);
    const int c2 = r(out[2]);
    const int c3 = r(out[3]);
    std::printf("HDR ToneMap (240 nit SDR white, 1000 nit max): 0.0->%d, mid->%d, sdrWhite->%d, peak->%d\n", c0, c1, c2, c3);
    if (!Check(c0 <= 2, "HDR black near 0")) return false;
    if (!Check(c1 >= 120 && c1 <= 136, "HDR mid gray accurate near 128")) return false;
    if (!Check(c2 >= 215 && c2 <= 255, "HDR SDR white bright")) return false;
    if (!Check(c3 > c2 && c3 >= 250, "HDR peak monotonic above SDR white near 255")) return false;
    if (!Check((out[0] >> 24) == 0xffu && (out[2] >> 24) == 0xffu, "HDR alpha forced opaque")) return false;

    // Дополнительно проверяем режим 80 нит (standard scRGB -> sRGB без WhiteLevel scaling).
    if (!Check(sparkshot::ToneMapHdrToSdr(
            renderer.Device(), renderer.Immediate(), renderer.Context(), hdrTex.Get(), 80.0f, 1000.0f, sdrTex.Get()),
            "ToneMapHdrToSdr 80 nits")) {
        return false;
    }
    if (!Check(sparkshot::ReadGpuRect(renderer.Device(), renderer.Immediate(), sdrTex.Get(), rect, out, w), "Read HDR 80 nits result")) return false;
    std::printf("HDR ToneMap (80 nit SDR white, 1000 nit max): 0.0->%d, mid->%d, sdrWhite->%d, peak->%d\n",
        r(out[0]), r(out[1]), r(out[2]), r(out[3]));
    if (!Check(r(out[0]) <= 2 && r(out[3]) >= 250 && r(out[3]) >= r(out[2]), "HDR 80 nit bounds")) return false;
    // Также проверяем невалидные аргументы (несовпадение размеров, nullptr).
    if (!Check(!sparkshot::ToneMapHdrToSdr(
            renderer.Device(), renderer.Immediate(), renderer.Context(), nullptr, 80.0f, 1000.0f, sdrTex.Get()),
            "ToneMapHdrToSdr reject null")) {
        return false;
    }
    if (!Check(!sparkshot::ToneMapHdrToSdr(
            renderer.Device(), renderer.Immediate(), renderer.Context(), sdrTex.Get(), 80.0f, 1000.0f, sdrTex.Get()),
            "ToneMapHdrToSdr reject wrong format")) {
        return false;
    }
    return true;
}

bool TestSessionSoftwareAndBounds() {
    ComPtr<ID2D1Factory1> factory;
    if (!Check(SUCCEEDED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, IID_PPV_ARGS(&factory))), "Session D2D1CreateFactory")) {
        return false;
    }
    sparkshot::Renderer renderer;
    renderer.Initialize(factory.Get(), true);

    sparkshot::CaptureSession session;
    session.Arm(renderer.Device(), true);
    if (!Check(session.Armed(), "Session armed")) return false;
    if (!Check(session.MonitorCount() >= 1, "Session monitor count")) return false;
    const RECT vb = session.VirtualBounds();
    if (!Check(!IsRectEmpty(&vb), "Session virtualBounds non-empty")) return false;

    const auto monitors = session.AcquireAndFinish(renderer.Device(), renderer.Immediate(), renderer.Context());
    if (!Check(!session.Armed(), "Session disarmed after AcquireAndFinish")) return false;
    if (!Check(monitors.size() >= 1, "Session captured monitors")) return false;
    for (const auto& m : monitors) {
        if (!Check(m.usedGdiFallback, "Software session uses per-monitor GDI fallback")) return false;
        if (!Check(m.texture != nullptr && m.bitmap != nullptr, "Monitor GPU resources valid")) return false;
        if (!Check(m.width == m.screenRect.right - m.screenRect.left &&
                   m.height == m.screenRect.bottom - m.screenRect.top, "Monitor dimensions match screenRect")) return false;
        if (!Check(m.offsetX == m.screenRect.left - vb.left &&
                   m.offsetY == m.screenRect.top - vb.top, "Monitor offsets match virtualBounds")) return false;
    }

    // Повторный Arm с !useSoftware на WARP проверяет путь CreateDXGIFactory1/IsCurrent/EnumAdapters1
    // и фолбэк монитора с чужого адаптера в per-monitor GDI без WGC.
    session.Arm(renderer.Device(), false);
    if (!Check(session.Armed(), "Session re-armed (non-software on WARP)")) return false;
    session.Arm(renderer.Device(), false);
    if (!Check(session.Armed(), "Session re-armed while armed (IsCurrent reuse)")) return false;
    const auto fallbackMonitors = session.AcquireAndFinish(renderer.Device(), renderer.Immediate(), renderer.Context());
    if (!Check(!session.Armed() && fallbackMonitors.size() == monitors.size(), "Fallback monitor count preserved")) return false;
    for (const auto& m : fallbackMonitors) {
        if (!Check(m.usedGdiFallback && m.texture != nullptr && m.bitmap != nullptr, "Different-adapter monitor fell back cleanly to GDI")) return false;
    }
    return true;
}

} // namespace

int main() {
    if (!TestCreateSampleAndRead()) return 1;
    if (!TestHdrToneMap()) return 2;
    if (!TestSessionSoftwareAndBounds()) return 3;
    std::puts("OK: capture_gpu tests passed");
    return 0;
}
