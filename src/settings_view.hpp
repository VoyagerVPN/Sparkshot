#pragma once
#include "ui.hpp"
#include <windows.h>
#include <d2d1.h>
#include <wrl/client.h>

namespace sparkshot {
class SettingsView {
public:
    SettingsView();
    SettingsView(const SettingsView&) = delete;
    SettingsView& operator=(const SettingsView&) = delete;
    ~SettingsView();
    void RefreshTheme() noexcept;
    bool HighContrast() const noexcept { return highContrast_; }
    void SetFonts(HWND dialog);
    void Paint(HWND dialog,HDC dc,ID2D1Factory* factory,bool hasStatus);
    void ReleaseResources() noexcept;
    HBRUSH StaticColor(HWND control,HDC dc)const;
    void DrawButton(const DRAWITEMSTRUCT& item,bool selected)const;
private:
    HFONT bodyFont_{},titleFont_{},sectionFont_{};
    HBRUSH background_{},card_{};
    bool highContrast_{};
    ui::IconCache iconCache_;
    Microsoft::WRL::ComPtr<ID2D1DCRenderTarget> canvas_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brush_;
};
}
