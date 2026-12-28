#include "localization.hpp"
#include "image.hpp"
#include "libdeflate.h"
#include <array>
#include <cstring>
#include <limits>
#include <memory>
#include <stdexcept>

namespace sparkshot {
namespace {
constexpr std::array<std::uint8_t, 8> kPngSignature{0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a};
// Уровень 4 даёт лучший баланс скорости и размера внутри 4–6 и сжимает компактнее WIC.
constexpr int kPngCompressionLevel = 4;

void WriteBe32(std::uint8_t* dst, std::uint32_t value) noexcept {
    dst[0] = static_cast<std::uint8_t>(value >> 24);
    dst[1] = static_cast<std::uint8_t>(value >> 16);
    dst[2] = static_cast<std::uint8_t>(value >> 8);
    dst[3] = static_cast<std::uint8_t>(value);
}

void AppendPngChunk(std::vector<std::uint8_t>& out, const char type[4], const std::uint8_t* data, size_t size) {
    if (size > static_cast<size_t>(std::numeric_limits<std::int32_t>::max())) {
        throw LocalizedError(TextId::ErrorCouldNotReadThePng);
    }
    const size_t offset = out.size();
    out.resize(offset + 12 + size);
    WriteBe32(out.data() + offset, static_cast<std::uint32_t>(size));
    std::memcpy(out.data() + offset + 4, type, 4);
    if (size > 0) std::memcpy(out.data() + offset + 8, data, size);
    const std::uint32_t crc = libdeflate_crc32(0, out.data() + offset + 4, 4 + size);
    WriteBe32(out.data() + offset + 8 + size, crc);
}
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
    if (image.width <= 0 || image.height <= 0) {
        throw LocalizedError(TextId::ErrorCouldNotPrepareTheImage);
    }
    const size_t width = static_cast<size_t>(image.width);
    const size_t height = static_cast<size_t>(image.height);
    if (width > std::numeric_limits<size_t>::max() / height ||
        image.pixels.size() < width * height ||
        width > (std::numeric_limits<size_t>::max() - 1) / 3) {
        throw LocalizedError(TextId::ErrorCouldNotPrepareTheImage);
    }
    const size_t rowStride = width * 3 + 1;
    if (height > std::numeric_limits<size_t>::max() / rowStride) {
        throw LocalizedError(TextId::ErrorCouldNotPrepareTheImage);
    }
    const size_t rawBytes = rowStride * height;

    // Скриншоты всегда непрозрачны: 24-битный RGB PNG с фильтром Sub (1) без зависимости от WIC.
    // Буфер заполняется полностью ниже, поэтому пропускаем лишнее обнуление ~11 МБ на 2560x1440.
    auto filtered = std::make_unique_for_overwrite<std::uint8_t[]>(rawBytes);
    for (size_t y = 0; y < height; ++y) {
        const auto* src = image.pixels.data() + y * width;
        std::uint8_t* dst = filtered.get() + y * rowStride;
        dst[0] = 1; // PNG filter type: Sub
        dst += 1;
        std::uint8_t prevR = 0;
        std::uint8_t prevG = 0;
        std::uint8_t prevB = 0;
        for (size_t x = 0; x < width; ++x) {
            const std::uint32_t px = src[x];
            const auto r = static_cast<std::uint8_t>(px >> 16);
            const auto g = static_cast<std::uint8_t>(px >> 8);
            const auto b = static_cast<std::uint8_t>(px);
            dst[0] = static_cast<std::uint8_t>(r - prevR);
            dst[1] = static_cast<std::uint8_t>(g - prevG);
            dst[2] = static_cast<std::uint8_t>(b - prevB);
            prevR = r;
            prevG = g;
            prevB = b;
            dst += 3;
        }
    }

    std::unique_ptr<libdeflate_compressor, decltype(&libdeflate_free_compressor)> compressor(
        libdeflate_alloc_compressor(kPngCompressionLevel), &libdeflate_free_compressor);
    if (!compressor) throw LocalizedError(TextId::ErrorCouldNotPrepareTheImage);

    const size_t bound = libdeflate_zlib_compress_bound(compressor.get(), rawBytes);
    if (bound == 0 || bound == std::numeric_limits<size_t>::max()) {
        throw LocalizedError(TextId::ErrorCouldNotReadThePng);
    }
    auto compressed = std::make_unique_for_overwrite<std::uint8_t[]>(bound);
    const size_t compressedSize = libdeflate_zlib_compress(
        compressor.get(), filtered.get(), rawBytes, compressed.get(), bound);
    if (compressedSize == 0 ||
        compressedSize > static_cast<size_t>(std::numeric_limits<std::int32_t>::max())) {
        throw LocalizedError(TextId::ErrorCouldNotReadThePng);
    }

    std::array<std::uint8_t, 13> ihdr{};
    WriteBe32(ihdr.data(), static_cast<std::uint32_t>(image.width));
    WriteBe32(ihdr.data() + 4, static_cast<std::uint32_t>(image.height));
    ihdr[8] = 8; // bit depth
    ihdr[9] = 2; // color type: RGB
    ihdr[10] = 0; // compression: deflate
    ihdr[11] = 0; // filter: adaptive
    ihdr[12] = 0; // interlace: none

    std::vector<std::uint8_t> result;
    result.reserve(kPngSignature.size() + (12 + ihdr.size()) + (12 + compressedSize) + 12);
    result.insert(result.end(), kPngSignature.begin(), kPngSignature.end());
    AppendPngChunk(result, "IHDR", ihdr.data(), ihdr.size());
    AppendPngChunk(result, "IDAT", compressed.get(), compressedSize);
    AppendPngChunk(result, "IEND", nullptr, 0);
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
