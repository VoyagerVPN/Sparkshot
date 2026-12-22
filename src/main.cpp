#include "app.hpp"
#include <commctrl.h>
#include <objbase.h>

namespace {
struct ComApartment {
    bool initialized{};
    explicit ComApartment(DWORD flags) noexcept : initialized(SUCCEEDED(CoInitializeEx(nullptr, flags))) {}
    ComApartment(const ComApartment&) = delete;
    ComApartment& operator=(const ComApartment&) = delete;
    ~ComApartment() { if (initialized) CoUninitialize(); }
};
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR command, int) {
    SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32);
    try {
        ComApartment com(COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        if (!com.initialized) return 1;
        INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_STANDARD_CLASSES};
        InitCommonControlsEx(&controls);
        sparkshot::App app(instance, command ? command : L"");
        return app.Run();
    } catch (...) {
        return 1;
    }
}
