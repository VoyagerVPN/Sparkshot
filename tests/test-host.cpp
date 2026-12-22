#include "app.hpp"
#include <objbase.h>
#include <commctrl.h>

namespace {
struct ComApartment {
    bool initialized{};
    explicit ComApartment(DWORD flags) noexcept : initialized(SUCCEEDED(CoInitializeEx(nullptr, flags))) {}
    ComApartment(const ComApartment&) = delete;
    ComApartment& operator=(const ComApartment&) = delete;
    ~ComApartment() { if (initialized) CoUninitialize(); }
};
}

extern "C" __declspec(dllexport) int RunIsolatedEditor(const wchar_t* options) {
    try {
        ComApartment com(COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        if (!com.initialized) return 1;
        INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_STANDARD_CLASSES};
        InitCommonControlsEx(&controls);
        HMODULE instance{};
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&RunIsolatedEditor), &instance);
        sparkshot::App app(instance, std::wstring(L"--demo --headless --autostart ") + (options ? options : L""));
        return app.Run();
    } catch (...) {
        return 1;
    }
}
