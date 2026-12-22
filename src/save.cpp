#include "localization.hpp"
#include "save.hpp"
#include <windows.h>
#include <algorithm>
#include <limits>
#include <stdexcept>
#include <string_view>

namespace sparkshot {
std::filesystem::path SaveScreenshot(const std::filesystem::path& directory, const std::vector<std::uint8_t>& png) {
    std::error_code ec;
    std::filesystem::create_directories(directory, ec);
    if (ec) throw LocalizedError(TextId::ErrorCouldNotCreateTheFileCheckTheFolderAndPermission);

    // Быстрый поиск по маске Screenshot_*.png: устойчив к битым симлинкам и чужим файлам.
    std::uint64_t next = 1;
    const auto pattern = (directory / L"Screenshot_*.png").wstring();
    WIN32_FIND_DATAW data{};
    HANDLE find = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &data, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (find != INVALID_HANDLE_VALUE) {
        struct FindGuard { HANDLE h; ~FindGuard() { FindClose(h); } } guard{find};
        do {
            if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            const std::wstring_view name(data.cFileName);
            // Минимум "Screenshot_0.png" (16 символов)
            if (name.size() < 16 || _wcsnicmp(name.data(), L"Screenshot_", 11) != 0) continue;
            if (_wcsicmp(name.data() + name.size() - 4, L".png") != 0) continue;
            const auto digits = name.substr(11, name.size() - 15);
            std::uint64_t number = 0;
            bool valid = !digits.empty();
            for (wchar_t digit : digits) {
                if (digit < L'0' || digit > L'9' || number > (std::numeric_limits<std::uint64_t>::max() - 9) / 10) {
                    valid = false;
                    break;
                }
                number = number * 10 + static_cast<std::uint64_t>(digit - L'0');
            }
            if (valid) {
                if (number == std::numeric_limits<std::uint64_t>::max())
                    throw LocalizedError(TextId::ErrorScreenshotNumberingHasBeenExhausted);
                next = std::max(next, number + 1);
            }
        } while (FindNextFileW(find, &data));
    }

    // Пишем PNG во временный файл без права DELETE (работает и на сетевых шарах), затем атомарно переименовываем.
    std::filesystem::path tempPath;
    HANDLE tempFile = INVALID_HANDLE_VALUE;
    const DWORD pid = GetCurrentProcessId();
    const ULONGLONG tick = GetTickCount64();
    for (unsigned attempt = 0; attempt < 64; ++attempt) {
        tempPath = directory / (L".sparkshot_" + std::to_wstring(pid) + L"_" + std::to_wstring(tick) + L"_" + std::to_wstring(attempt) + L".tmp");
        tempFile = CreateFileW(tempPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_TEMPORARY | FILE_ATTRIBUTE_HIDDEN, nullptr);
        if (tempFile != INVALID_HANDLE_VALUE) break;
        const DWORD err = GetLastError();
        if (err != ERROR_FILE_EXISTS && err != ERROR_ALREADY_EXISTS) {
            throw LocalizedError(TextId::ErrorCouldNotCreateTheFileCheckTheFolderAndPermission);
        }
    }
    if (tempFile == INVALID_HANDLE_VALUE) {
        throw LocalizedError(TextId::ErrorCouldNotCreateTheFileCheckTheFolderAndPermission);
    }

    size_t offset = 0;
    bool writtenOk = true;
    while (offset < png.size()) {
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(png.size() - offset, 1 << 20));
        DWORD written{};
        if (!WriteFile(tempFile, png.data() + offset, chunk, &written, nullptr) || written == 0) {
            writtenOk = false;
            break;
        }
        offset += written;
    }
    CloseHandle(tempFile);
    if (!writtenOk) {
        DeleteFileW(tempPath.c_str());
        throw LocalizedError(TextId::ErrorCouldNotWriteThePngTheDiskMayBeFull);
    }

    for (;;) {
        const auto target = directory / (L"Screenshot_" + std::to_wstring(next) + L".png");
        // Без MOVEFILE_REPLACE_EXISTING: чужой файл никогда не перезаписывается даже при гонке двух процессов.
        if (MoveFileExW(tempPath.c_str(), target.c_str(), 0)) {
            SetFileAttributesW(target.c_str(), FILE_ATTRIBUTE_NORMAL);
            return target;
        }
        const DWORD err = GetLastError();
        if (err == ERROR_ALREADY_EXISTS || err == ERROR_FILE_EXISTS) {
            if (next == std::numeric_limits<std::uint64_t>::max()) {
                DeleteFileW(tempPath.c_str());
                throw LocalizedError(TextId::ErrorScreenshotNumberingHasBeenExhausted);
            }
            ++next;
            continue;
        }
        DeleteFileW(tempPath.c_str());
        throw LocalizedError(TextId::ErrorCouldNotCreateTheFileCheckTheFolderAndPermission);
    }
}
}
