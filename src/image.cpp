#include "localization.hpp"
#include "image.hpp"
#include <wincodec.h>
#include <wrl/client.h>
#include <limits>
#include <stdexcept>
#include <cstring>

namespace sparkshot {
using Microsoft::WRL::ComPtr;
namespace {
void Check(HRESULT result) { if (FAILED(result)) throw LocalizedError(TextId::ErrorWindowsApiErrorWhileProcessingTheImage); }
}

Image CaptureDesktop() {
    Image image;
    image.x = GetSystemMetrics(SM_XVIRTUALSCREEN);
    image.y = GetSystemMetrics(SM_YVIRTUALSCREEN);
    image.width = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    image.height = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    if (image.width <= 0 || image.height <= 0) throw LocalizedError(TextId::ErrorCouldNotCaptureTheDesktop);
    struct DesktopDc {
        HDC handle{};
        ~DesktopDc() { if (handle) ReleaseDC(nullptr, handle); }
    } screen{GetDC(nullptr)};
    if (!screen.handle) throw LocalizedError(TextId::ErrorCouldNotCaptureTheDesktop);
    struct MemoryDc {
        HDC handle{};
        ~MemoryDc() { if (handle) DeleteDC(handle); }
    } memory{CreateCompatibleDC(screen.handle)};
    if (!memory.handle) throw LocalizedError(TextId::ErrorCouldNotCaptureTheDesktop);
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = image.width;
    info.bmiHeader.biHeight = -image.height;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    void* bits{};
    struct BitmapGuard {
        HBITMAP handle{};
        ~BitmapGuard() { if (handle) DeleteObject(handle); }
    } bitmap{CreateDIBSection(screen.handle, &info, DIB_RGB_COLORS, &bits, nullptr, 0)};
    if (!bitmap.handle || !bits) throw LocalizedError(TextId::ErrorCouldNotCaptureTheDesktop);
    struct SelectGuard {
        HDC dc{};
        HGDIOBJ previous{};
        ~SelectGuard() { if (dc && previous) SelectObject(dc, previous); }
    } selected{memory.handle, SelectObject(memory.handle, bitmap.handle)};
    if (!selected.previous || !BitBlt(memory.handle, 0, 0, image.width, image.height, screen.handle, image.x, image.y, SRCCOPY | CAPTUREBLT) || !GdiFlush()) {
        throw LocalizedError(TextId::ErrorCouldNotCaptureTheDesktop);
    }
    const size_t pixelCount = static_cast<size_t>(image.width) * static_cast<size_t>(image.height);
    image.pixels.resize(pixelCount);
    const auto* src = static_cast<const std::uint32_t*>(bits);
    auto* dst = image.pixels.data();
    // Один проход копирования с установкой непрозрачного альфа-канала (без двойного чтения 33–66 МБ).
    for (size_t i = 0; i < pixelCount; ++i) dst[i] = src[i] | 0xff000000u;
    return image;
}

Image DemoImage() {
    Image image{0, 0, 1200, 780, {}};
    image.pixels.resize(static_cast<size_t>(image.width) * image.height);
    for (int y = 0; y < image.height; ++y) for (int x = 0; x < image.width; ++x) {
        std::uint32_t color = 0x151c28;
        if (x > 110 && x < 1080 && y > 105 && y < 640) color = 0x222e41;
        if (x > 160 && x < 1030 && y > 185 && y < 195) color = 0x8aa2c1;
        if (x > 160 && x < 570 && y > 240 && y < 570) color = 0x3b63ab;
        if (x > 615 && x < 1020 && y > 240 && y < 390) color = 0x2a4354;
        if (x > 615 && x < 1020 && y > 420 && y < 570) color = 0x58436b;
        image.pixels[static_cast<size_t>(y) * image.width + x] = 0xff000000 | color;
    }
    return image;
}

std::vector<std::uint8_t> EncodePng(const Image& image) {
    if (image.width <= 0 || image.height <= 0 ||
        image.pixels.size() < static_cast<size_t>(image.width) * static_cast<size_t>(image.height)) {
        throw LocalizedError(TextId::ErrorCouldNotPrepareTheImage);
    }
    ComPtr<IWICImagingFactory> factory;
    Check(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory)));
    ComPtr<IStream> stream;
    Check(CreateStreamOnHGlobal(nullptr, TRUE, &stream));
    ComPtr<IWICBitmapEncoder> encoder;
    Check(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder));
    Check(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache));
    ComPtr<IWICBitmapFrameEncode> frame;
    ComPtr<IPropertyBag2> options;
    Check(encoder->CreateNewFrame(&frame, &options));
    if (options) {
        PROPBAG2 option{};
        option.pstrName = const_cast<LPOLESTR>(L"FilterOption");
        VARIANT value{};
        VariantInit(&value);
        value.vt = VT_UI1;
        value.bVal = static_cast<BYTE>(WICPngFilterSub);
        options->Write(1, &option, &value);
    }
    Check(frame->Initialize(options.Get()));
    Check(frame->SetSize(static_cast<UINT>(image.width), static_cast<UINT>(image.height)));

    // Скриншоты всегда непрозрачны: 24bppBGR на ~25% компактнее и заметно быстрее кодируется, чем 32bppBGRA.
    WICPixelFormatGUID format = GUID_WICPixelFormat24bppBGR;
    Check(frame->SetPixelFormat(&format));
    if (format == GUID_WICPixelFormat24bppBGR) {
        const size_t stride = static_cast<size_t>(image.width) * 3;
        std::vector<BYTE> row(stride);
        for (int y = 0; y < image.height; ++y) {
            const auto* src = image.pixels.data() + static_cast<size_t>(y) * static_cast<size_t>(image.width);
            BYTE* dst = row.data();
            for (int x = 0; x < image.width; ++x) {
                const std::uint32_t px = src[x];
                dst[0] = static_cast<BYTE>(px & 0xffu);
                dst[1] = static_cast<BYTE>((px >> 8) & 0xffu);
                dst[2] = static_cast<BYTE>((px >> 16) & 0xffu);
                dst += 3;
            }
            Check(frame->WritePixels(1, static_cast<UINT>(stride), static_cast<UINT>(stride), row.data()));
        }
    } else if (format == GUID_WICPixelFormat32bppBGRA) {
        const size_t stride = static_cast<size_t>(image.width) * 4;
        Check(frame->WritePixels(static_cast<UINT>(image.height), static_cast<UINT>(stride),
            static_cast<UINT>(image.pixels.size() * 4),
            reinterpret_cast<BYTE*>(const_cast<std::uint32_t*>(image.pixels.data()))));
    } else {
        throw LocalizedError(TextId::ErrorUnexpectedPngFormat);
    }

    Check(frame->Commit());
    Check(encoder->Commit());
    STATSTG stats{};
    Check(stream->Stat(&stats, STATFLAG_NONAME));
    if (stats.cbSize.QuadPart > std::numeric_limits<ULONG>::max()) {
        throw LocalizedError(TextId::ErrorCouldNotReadThePng);
    }
    std::vector<std::uint8_t> result(static_cast<size_t>(stats.cbSize.QuadPart));
    LARGE_INTEGER zero{};
    Check(stream->Seek(zero, STREAM_SEEK_SET, nullptr));
    ULONG read{};
    Check(stream->Read(result.data(), static_cast<ULONG>(result.size()), &read));
    if (read != result.size()) throw LocalizedError(TextId::ErrorCouldNotReadThePng);
    return result;
}

void CopyImage(const Image& image, HWND owner) {
    // Копирование размещает снимок тремя форматами: CF_DIB и CF_DIBV5 с нижним
    // порядком строк (положительная высота) + зарегистрированный формат "PNG".
    if (image.width <= 0 || image.height <= 0 ||
        image.pixels.size() < static_cast<size_t>(image.width) * static_cast<size_t>(image.height)) {
        throw LocalizedError(TextId::ErrorCouldNotPrepareTheImage);
    }
    const UINT pngFormat = RegisterClipboardFormatW(L"PNG");
    const auto png = EncodePng(image);
    const size_t pixelBytes = static_cast<size_t>(image.width) * static_cast<size_t>(image.height) * 4;
    if (pixelBytes > std::numeric_limits<DWORD>::max()) {
        throw LocalizedError(TextId::ErrorNotEnoughMemoryForTheClipboard);
    }
    const HGLOBAL pngBlock = pngFormat ? GlobalAlloc(GMEM_MOVEABLE, png.size()) : nullptr;
    const HGLOBAL v5Block = GlobalAlloc(GMEM_MOVEABLE, sizeof(BITMAPV5HEADER) + pixelBytes);
    const HGLOBAL dibBlock = GlobalAlloc(GMEM_MOVEABLE, sizeof(BITMAPINFOHEADER) + pixelBytes);
    bool allocated = (!pngFormat || pngBlock) && v5Block && dibBlock;
    if (allocated) {
        if (pngBlock) {
            auto* data = static_cast<std::uint8_t*>(GlobalLock(pngBlock));
            if (data) { std::memcpy(data, png.data(), png.size()); GlobalUnlock(pngBlock); }
            else allocated = false;
        }
        // Первые 40 байт BITMAPV5HEADER совместимы по раскладке с BITMAPINFOHEADER.
        BITMAPV5HEADER header{};
        header.bV5Size = sizeof(BITMAPV5HEADER);
        header.bV5Width = image.width;
        header.bV5Height = image.height;
        header.bV5Planes = 1;
        header.bV5BitCount = 32;
        header.bV5Compression = BI_RGB;
        header.bV5SizeImage = static_cast<DWORD>(pixelBytes);
        header.bV5CSType = LCS_sRGB;
        header.bV5Intent = LCS_GM_IMAGES;
        const size_t rowBytes = static_cast<size_t>(image.width) * 4;
        for (int pass = 0; allocated && pass < 2; ++pass) {
            const HGLOBAL block = pass ? dibBlock : v5Block;
            auto* target = static_cast<std::uint8_t*>(GlobalLock(block));
            if (!target) { allocated = false; break; }
            header.bV5Size = pass ? sizeof(BITMAPINFOHEADER) : sizeof(BITMAPV5HEADER);
            std::memcpy(target, &header, header.bV5Size);
            auto* pixels = reinterpret_cast<std::uint32_t*>(target + header.bV5Size);
            for (int y = 0; y < image.height; ++y) {
                std::memcpy(pixels + static_cast<size_t>(image.height - 1 - y) * static_cast<size_t>(image.width),
                    image.pixels.data() + static_cast<size_t>(y) * static_cast<size_t>(image.width), rowBytes);
            }
            GlobalUnlock(block);
        }
    }
    if (!allocated) {
        if (pngBlock) GlobalFree(pngBlock);
        if (v5Block) GlobalFree(v5Block);
        if (dibBlock) GlobalFree(dibBlock);
        throw LocalizedError(TextId::ErrorNotEnoughMemoryForTheClipboard);
    }

    // Короткие повторы защищают от временной блокировки буфера обмена историей Windows (Win+V), RDP и мессенджерами.
    bool opened = false;
    for (int attempt = 0; attempt < 10; ++attempt) {
        if (OpenClipboard(owner)) { opened = true; break; }
        Sleep(10);
    }
    if (!opened) {
        if (pngBlock) GlobalFree(pngBlock);
        GlobalFree(v5Block);
        GlobalFree(dibBlock);
        throw LocalizedError(TextId::ErrorTheClipboardIsInUseByAnotherApplication);
    }
    if (!EmptyClipboard()) {
        CloseClipboard();
        if (pngBlock) GlobalFree(pngBlock);
        GlobalFree(v5Block);
        GlobalFree(dibBlock);
        throw LocalizedError(TextId::ErrorCouldNotCopyTheImage);
    }
    // Система забирает память успешно размещённых блоков; неудачные освобождаем сами.
    const bool pngOk = pngFormat && pngBlock && SetClipboardData(pngFormat, pngBlock) != nullptr;
    const bool v5Ok = SetClipboardData(CF_DIBV5, v5Block) != nullptr;
    const bool dibOk = SetClipboardData(CF_DIB, dibBlock) != nullptr;
    CloseClipboard();
    if (pngBlock && !pngOk) GlobalFree(pngBlock);
    if (!v5Ok) GlobalFree(v5Block);
    if (!dibOk) GlobalFree(dibBlock);
    if (!dibOk && !v5Ok && !pngOk) throw LocalizedError(TextId::ErrorCouldNotCopyTheImage);
}
}
