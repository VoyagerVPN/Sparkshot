#pragma once
#include <windows.h>
#include <filesystem>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace sparkshot {

struct StartupStatus {
    std::wstring command;
    bool enabledHere{};
    bool disabledByTaskManager{};
};

// Определяет путь к settings.ini: %LOCALAPPDATA%\Sparkshot\settings.ini в обычном режиме
// (с автоматической миграцией старого data\settings.ini) и рядом с EXE в тестовом/демо-режиме.
std::filesystem::path ResolveSettingsPath(const std::filesystem::path& exeBase, bool portableOnly);

// Папка скриншотов по умолчанию: Pictures\Screenshots -> Pictures -> Lightshot (если существует) -> exeBase\Screenshots.
std::filesystem::path DefaultScreenshotsFolder(const std::filesystem::path& exeBase);

// Чтение секции [Sparkshot] из UTF-8 (или legacy UTF-16/ANSI) INI-файла.
std::unordered_map<std::wstring, std::wstring> ReadSettingsIni(const std::filesystem::path& file);

// Атомарная UTF-8 запись одного или нескольких ключей в секцию [Sparkshot] с сохранением всех остальных строк.
bool WriteSettingsIni(const std::filesystem::path& file, const std::vector<std::pair<std::wstring, std::wstring>>& updates);

// Безопасное чтение и изменение автозапуска (Run + StartupApproved\Run).
StartupStatus ReadStartupStatus(const std::wstring& expectedCommand);
void WriteStartupStatus(const std::wstring& command, bool enabled);

// Проверка допустимости глобальной горячей клавиши и форматирование её названия.
bool IsValidGlobalHotkey(UINT key, UINT modifiers) noexcept;
std::wstring FormatHotkeyName(UINT key, UINT modifiers);

}
