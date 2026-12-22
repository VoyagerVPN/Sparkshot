#pragma once
#include <d2d1_3.h>
#include <wrl/client.h>
#include <string>
#include <vector>
#include <memory>
#include <cstdint>
namespace sparkshot {
enum class Tool { Select, Pen, Line, Arrow, Rectangle, Eraser, Text, Pixelate, Number, Eyedropper, Ellipse, Fill };
struct FillData {
    int width{}, height{};
    // Однобайтовая альфа-маска (DXGI_FORMAT_A8_UNORM): в 4 раза меньше RAM, чем 32-битная BGRA-копия.
    std::vector<std::uint8_t> mask;
};
struct StrokeData {
    D2D1_INK_POINT start{};
    std::vector<D2D1_INK_BEZIER_SEGMENT> segments;
    D2D1_RECT_F bounds{};
    Microsoft::WRL::ComPtr<ID2D1PathGeometry> geometry;
};
struct Annotation {
    Tool tool{Tool::Pen};
    std::vector<D2D1_POINT_2F> points;
    unsigned color{0xff5757};
    float width{3};
    std::wstring text;
    int pixelSize{12};
    std::shared_ptr<const FillData> fill;
    std::shared_ptr<const StrokeData> stroke;
    float fontSize{24};
};
}
