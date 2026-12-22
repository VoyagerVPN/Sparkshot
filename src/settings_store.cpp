#include "settings_store.hpp"
#include "localization.hpp"
#include <shlobj.h>
#include <algorithm>
#include <cstring>
#include <cwctype>

namespace sparkshot {
namespace {
constexpr const wchar_t* RunKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr const wchar_t* ApprovedRunKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run";

struct CoTaskMemPath {
    PWSTR ptr{};
    ~CoTaskMemPath() { if (ptr) CoTaskMemFree(ptr); }
};

std::filesystem::path KnownFolderPath(const KNOWNFOLDERID& id, DWORD flags = 0) {
    CoTaskMemPath path;
    if (SUCCEEDED(SHGetKnownFolderPath(id, flags, nullptr, &path.ptr)) && path.ptr && path.ptr[0]) {
        return std::filesystem::path(path.ptr);
    }
    return {};
}

std::wstring Trim(std::wstring_view s) {
    size_t start = 0;
    while (start < s.size() && (s[start] == L' ' || s[start] == L'\t' || s[start] == L'\r' || s[start] == L'\n')) ++start;
    size_t end = s.size();
    while (end > start && (s[end - 1] == L' ' || s[end - 1] == L'\t' || s[end - 1] == L'\r' || s[end - 1] == L'\n')) --end;
    return std::wstring(s.substr(start, end - start));
}

std::wstring ToLower(std::wstring_view s) {
    std::wstring out(s);
    for (auto& ch : out) ch = static_cast<wchar_t>(std::towlower(ch));
    return out;
}

bool ReadFileBytes(const std::filesystem::path& file, std::string& out) {
    HANDLE handle = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return false;
    struct Guard { HANDLE h; ~Guard() { CloseHandle(h); } } guard{handle};
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(handle, &size) || size.QuadPart < 0 || size.QuadPart > (4LL << 20)) return false;
    out.resize(static_cast<size_t>(size.QuadPart));
    size_t offset = 0;
    while (offset < out.size()) {
        DWORD read{};
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(out.size() - offset, 1 << 20));
        if (!ReadFile(handle, out.data() + offset, chunk, &read, nullptr) || read == 0) return false;
        offset += read;
    }
    return true;
}

std::wstring DecodeText(const std::string& bytes) {
    if (bytes.empty()) return {};
    // UTF-16 LE BOM (legacy WritePrivateProfile* Unicode)
    if (bytes.size() >= 2 && static_cast<unsigned char>(bytes[0]) == 0xFF && static_cast<unsigned char>(bytes[1]) == 0xFE) {
        const size_t chars = (bytes.size() - 2) / 2;
        std::wstring result(chars, L'\0');
        if (chars > 0) std::memcpy(result.data(), bytes.data() + 2, chars * 2);
        return result;
    }
    const char* data = bytes.data();
    size_t len = bytes.size();
    if (len >= 3 && static_cast<unsigned char>(data[0]) == 0xEF &&
        static_cast<unsigned char>(data[1]) == 0xBB && static_cast<unsigned char>(data[2]) == 0xBF) {
        data += 3;
        len -= 3;
    }
    if (len == 0) return {};
    UINT codePage = CP_UTF8;
    int wideLen = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, data, static_cast<int>(len), nullptr, 0);
    if (wideLen <= 0) {
        codePage = CP_ACP;
        wideLen = MultiByteToWideChar(CP_ACP, 0, data, static_cast<int>(len), nullptr, 0);
    }
    if (wideLen <= 0) return {};
    std::wstring result(static_cast<size_t>(wideLen), L'\0');
    MultiByteToWideChar(codePage, codePage == CP_UTF8 ? MB_ERR_INVALID_CHARS : 0, data, static_cast<int>(len), result.data(), wideLen);
    return result;
}

std::string EncodeUtf8(const std::wstring& text) {
    if (text.empty()) return {};
    const int len = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    if (len <= 0) return {};
    std::string out(static_cast<size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), len, nullptr, nullptr);
    return out;
}

std::vector<std::wstring> SplitLines(const std::wstring& text) {
    std::vector<std::wstring> lines;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t nl = text.find(L'\n', pos);
        if (nl == std::wstring::npos) {
            std::wstring line = text.substr(pos);
            if (!line.empty() && line.back() == L'\r') line.pop_back();
            lines.push_back(std::move(line));
            break;
        }
        std::wstring line = text.substr(pos, nl - pos);
        if (!line.empty() && line.back() == L'\r') line.pop_back();
        lines.push_back(std::move(line));
        pos = nl + 1;
    }
    return lines;
}

std::filesystem::path ExtractStartupExeDir() {
    DWORD bytes{};
    if (RegGetValueW(HKEY_CURRENT_USER, RunKey, L"Sparkshot", RRF_RT_REG_SZ, nullptr, nullptr, &bytes) != ERROR_SUCCESS || bytes < 4) {
        return {};
    }
    std::wstring cmd(bytes / sizeof(wchar_t) + 1, L'\0');
    bytes = static_cast<DWORD>(cmd.size() * sizeof(wchar_t));
    if (RegGetValueW(HKEY_CURRENT_USER, RunKey, L"Sparkshot", RRF_RT_REG_SZ, nullptr, cmd.data(), &bytes) != ERROR_SUCCESS) {
        return {};
    }
    cmd.resize(wcslen(cmd.c_str()));
    std::wstring exePath;
    if (!cmd.empty() && cmd.front() == L'"') {
        const size_t close = cmd.find(L'"', 1);
        if (close != std::wstring::npos) exePath = cmd.substr(1, close - 1);
    } else {
        const size_t space = cmd.find(L' ');
        exePath = space == std::wstring::npos ? cmd : cmd.substr(0, space);
    }
    if (exePath.empty()) return {};
    return std::filesystem::path(exePath).parent_path();
}

bool AtomicWriteUtf8(const std::filesystem::path& file, const std::string& utf8) {
    std::error_code ec;
    std::filesystem::create_directories(file.parent_path(), ec);
    if (ec) return false;
    const auto tempPath = file.parent_path() / (file.filename().wstring() + L"." + std::to_wstring(GetCurrentProcessId()) + L".tmp");
    HANDLE handle = CreateFileW(tempPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return false;
    bool ok = true;
    size_t offset = 0;
    while (offset < utf8.size()) {
        DWORD written{};
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(utf8.size() - offset, 1 << 20));
        if (!WriteFile(handle, utf8.data() + offset, chunk, &written, nullptr) || written == 0) {
            ok = false;
            break;
        }
        offset += written;
    }
    if (ok) FlushFileBuffers(handle);
    CloseHandle(handle);
    if (!ok) {
        DeleteFileW(tempPath.c_str());
        return false;
    }
    if (!MoveFileExW(tempPath.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        const bool copied = CopyFileW(tempPath.c_str(), file.c_str(), FALSE) != FALSE;
        DeleteFileW(tempPath.c_str());
        return copied;
    }
    return true;
}

void MigrateLegacyIni(const std::filesystem::path& legacy, const std::filesystem::path& target) {
    std::string raw;
    if (!ReadFileBytes(legacy, raw) || raw.empty()) return;
    const std::wstring decoded = DecodeText(raw);
    if (decoded.empty()) return;
    AtomicWriteUtf8(target, EncodeUtf8(decoded));
}
}

std::filesystem::path ResolveSettingsPath(const std::filesystem::path& exeBase, bool portableOnly) {
    const auto portable = exeBase / L"data" / L"settings.ini";
    if (portableOnly) return portable;
    const auto localAppData = KnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_CREATE);
    if (localAppData.empty()) return portable;
    const auto standard = localAppData / L"Sparkshot" / L"settings.ini";
    std::error_code ec;
    if (!std::filesystem::exists(standard, ec)) {
        if (std::filesystem::exists(portable, ec)) {
            MigrateLegacyIni(portable, standard);
        } else {
            const auto startupDir = ExtractStartupExeDir();
            if (!startupDir.empty()) {
                const auto installedLegacy = startupDir / L"data" / L"settings.ini";
                if (std::filesystem::exists(installedLegacy, ec)) {
                    MigrateLegacyIni(installedLegacy, standard);
                }
            }
        }
    }
    return standard;
}

std::filesystem::path DefaultScreenshotsFolder(const std::filesystem::path& exeBase) {
    if (const auto screenshots = KnownFolderPath(FOLDERID_Screenshots, KF_FLAG_CREATE); !screenshots.empty()) {
        return screenshots;
    }
    if (const auto pictures = KnownFolderPath(FOLDERID_Pictures, KF_FLAG_CREATE); !pictures.empty()) {
        return pictures / L"Screenshots";
    }
    std::wstring path(32768, L'\0');
    DWORD bytes = static_cast<DWORD>(path.size() * sizeof(wchar_t));
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Skillbrains\\Lightshot", L"LastSavedDir", RRF_RT_REG_SZ, nullptr, path.data(), &bytes) == ERROR_SUCCESS && path[0]) {
        std::filesystem::path lightshotDir(path.c_str());
        std::error_code ec;
        if (std::filesystem::is_directory(lightshotDir, ec)) return lightshotDir;
    }
    return exeBase / L"Screenshots";
}

std::unordered_map<std::wstring, std::wstring> ReadSettingsIni(const std::filesystem::path& file) {
    std::unordered_map<std::wstring, std::wstring> values;
    std::string raw;
    if (!ReadFileBytes(file, raw)) return values;
    const auto lines = SplitLines(DecodeText(raw));
    bool inSection = false;
    for (const auto& line : lines) {
        const std::wstring trimmed = Trim(line);
        if (trimmed.empty() || trimmed[0] == L';' || trimmed[0] == L'#') continue;
        if (trimmed.front() == L'[' && trimmed.back() == L']') {
            inSection = ToLower(Trim(std::wstring_view(trimmed).substr(1, trimmed.size() - 2))) == L"sparkshot";
            continue;
        }
        if (!inSection) continue;
        const size_t eq = trimmed.find(L'=');
        if (eq == std::wstring::npos || eq == 0) continue;
        const std::wstring key = ToLower(Trim(std::wstring_view(trimmed).substr(0, eq)));
        const std::wstring val = Trim(std::wstring_view(trimmed).substr(eq + 1));
        values[key] = val;
    }
    return values;
}

bool WriteSettingsIni(const std::filesystem::path& file, const std::vector<std::pair<std::wstring, std::wstring>>& updates) {
    std::string raw;
    std::vector<std::wstring> lines;
    if (ReadFileBytes(file, raw)) lines = SplitLines(DecodeText(raw));

    std::vector<bool> written(updates.size(), false);
    std::vector<std::wstring> lowerKeys;
    lowerKeys.reserve(updates.size());
    for (const auto& [k, _] : updates) lowerKeys.push_back(ToLower(k));

    bool foundSection = false;
    bool inSection = false;
    size_t insertPos = lines.size();

    for (size_t i = 0; i < lines.size(); ++i) {
        const std::wstring trimmed = Trim(lines[i]);
        if (!trimmed.empty() && trimmed.front() == L'[' && trimmed.back() == L']') {
            if (inSection) {
                insertPos = i;
                inSection = false;
            }
            if (ToLower(Trim(std::wstring_view(trimmed).substr(1, trimmed.size() - 2))) == L"sparkshot") {
                foundSection = true;
                inSection = true;
            }
            continue;
        }
        if (!inSection) continue;
        insertPos = i + 1;
        if (trimmed.empty() || trimmed[0] == L';' || trimmed[0] == L'#') continue;
        const size_t eq = trimmed.find(L'=');
        if (eq == std::wstring::npos || eq == 0) continue;
        const std::wstring key = ToLower(Trim(std::wstring_view(trimmed).substr(0, eq)));
        for (size_t u = 0; u < updates.size(); ++u) {
            if (key == lowerKeys[u]) {
                lines[i] = updates[u].first + L"=" + updates[u].second;
                written[u] = true;
                break;
            }
        }
    }

    if (!foundSection) {
        if (!lines.empty() && !lines.back().empty()) lines.emplace_back();
        lines.emplace_back(L"[Sparkshot]");
        insertPos = lines.size();
    }

    std::vector<std::wstring> toInsert;
    for (size_t u = 0; u < updates.size(); ++u) {
        if (!written[u]) toInsert.push_back(updates[u].first + L"=" + updates[u].second);
    }
    if (!toInsert.empty()) {
        lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(insertPos), toInsert.begin(), toInsert.end());
    }

    std::wstring output;
    for (const auto& line : lines) {
        output += line;
        output += L"\r\n";
    }
    return AtomicWriteUtf8(file, EncodeUtf8(output));
}

StartupStatus ReadStartupStatus(const std::wstring& expectedCommand) {
    StartupStatus status;
    DWORD bytes{};
    const auto probe = RegGetValueW(HKEY_CURRENT_USER, RunKey, L"Sparkshot", RRF_RT_REG_SZ, nullptr, nullptr, &bytes);
    if (probe == ERROR_FILE_NOT_FOUND || probe == ERROR_UNSUPPORTED_TYPE) {
        return status;
    }
    if (probe != ERROR_SUCCESS) throw LocalizedError(TextId::ErrorCouldNotReadWindowsStartupSettings);
    std::wstring stored(bytes / sizeof(wchar_t) + 1, L'\0');
    bytes = static_cast<DWORD>(stored.size() * sizeof(wchar_t));
    const auto result = RegGetValueW(HKEY_CURRENT_USER, RunKey, L"Sparkshot", RRF_RT_REG_SZ, nullptr, stored.data(), &bytes);
    if (result != ERROR_SUCCESS && result != ERROR_FILE_NOT_FOUND) {
        throw LocalizedError(TextId::ErrorCouldNotReadWindowsStartupSettings);
    }
    status.command = result == ERROR_SUCCESS ? stored.c_str() : L"";
    const bool matchesHere = _wcsicmp(status.command.c_str(), expectedCommand.c_str()) == 0;

    // Проверяем, не отключён ли автозапуск пользователем через Диспетчер задач (StartupApproved\Run).
    BYTE approved[16]{};
    DWORD approvedSize = sizeof(approved);
    if (RegGetValueW(HKEY_CURRENT_USER, ApprovedRunKey, L"Sparkshot", RRF_RT_REG_BINARY, nullptr, approved, &approvedSize) == ERROR_SUCCESS &&
        approvedSize >= 1 && (approved[0] & 0x01) != 0) {
        status.disabledByTaskManager = true;
    }
    status.enabledHere = matchesHere && !status.disabledByTaskManager;
    return status;
}

void WriteStartupStatus(const std::wstring& command, bool enabled) {
    if (enabled && command.size() > 260) {
        throw LocalizedError(TextId::ErrorThePathIsTooLongForWindowsStartupMoveSparkshotTo);
    }
    HKEY key{};
    const auto opened = RegCreateKeyExW(HKEY_CURRENT_USER, RunKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr);
    if (opened != ERROR_SUCCESS) throw LocalizedError(TextId::ErrorCouldNotOpenWindowsStartupSettings);
    const auto result = enabled
        ? RegSetValueExW(key, L"Sparkshot", 0, REG_SZ, reinterpret_cast<const BYTE*>(command.c_str()), static_cast<DWORD>((command.size() + 1) * sizeof(wchar_t)))
        : RegDeleteValueW(key, L"Sparkshot");
    RegCloseKey(key);
    if (result != ERROR_SUCCESS && !(result == ERROR_FILE_NOT_FOUND && !enabled)) {
        throw LocalizedError(TextId::ErrorCouldNotChangeWindowsStartupSettings);
    }
    // При включении снимаем блокировку Диспетчера задач в StartupApproved\Run (если она была).
    if (enabled) {
        HKEY approvedKey{};
        if (RegOpenKeyExW(HKEY_CURRENT_USER, ApprovedRunKey, 0, KEY_SET_VALUE, &approvedKey) == ERROR_SUCCESS) {
            const BYTE enabledState[12]{0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
            RegSetValueExW(approvedKey, L"Sparkshot", 0, REG_BINARY, enabledState, sizeof(enabledState));
            RegCloseKey(approvedKey);
        }
    }
}

bool IsValidGlobalHotkey(UINT key, UINT modifiers) noexcept {
    if (key == 0 || key >= 255) return false;
    if ((modifiers & ~(MOD_CONTROL | MOD_ALT | MOD_SHIFT | MOD_WIN)) != 0) return false;
    if (key == VK_CONTROL || key == VK_LCONTROL || key == VK_RCONTROL ||
        key == VK_MENU || key == VK_LMENU || key == VK_RMENU ||
        key == VK_SHIFT || key == VK_LSHIFT || key == VK_RSHIFT ||
        key == VK_LWIN || key == VK_RWIN || key == VK_ESCAPE) {
        return false;
    }
    // Безопасные одиночные служебные клавиши (без риска перехватить ввод текста во всех приложениях Windows).
    const bool dedicatedStandalone =
        key == VK_SNAPSHOT ||
        (key >= VK_F1 && key <= VK_F24) ||
        key == VK_PAUSE ||
        key == VK_SCROLL;
    if (dedicatedStandalone) return true;
    // Остальные клавиши требуют хотя бы Ctrl, Alt или Win (один Shift на букве сломает набор заглавных).
    return (modifiers & (MOD_CONTROL | MOD_ALT | MOD_WIN)) != 0;
}

std::wstring FormatHotkeyName(UINT key, UINT modifiers) {
    std::wstring name;
    if (modifiers & MOD_CONTROL) name += L"Ctrl+";
    if (modifiers & MOD_ALT) name += L"Alt+";
    if (modifiers & MOD_SHIFT) name += L"Shift+";
    if (modifiers & MOD_WIN) name += L"Win+";
    if (key == VK_SNAPSHOT) return name + L"Print Screen";
    const UINT scan = MapVirtualKeyW(key, MAPVK_VK_TO_VSC);
    LONG flags = static_cast<LONG>(scan << 16);
    if (key == VK_LEFT || key == VK_RIGHT || key == VK_UP || key == VK_DOWN ||
        key == VK_HOME || key == VK_END || key == VK_PRIOR || key == VK_NEXT ||
        key == VK_INSERT || key == VK_DELETE || key == VK_DIVIDE || key == VK_NUMLOCK) {
        flags |= 1 << 24;
    }
    wchar_t label[128]{};
    if (GetKeyNameTextW(flags, label, 128)) return name + label;
    return name + L"VK " + std::to_wstring(key);
}

}
