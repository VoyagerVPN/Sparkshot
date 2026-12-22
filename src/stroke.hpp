#pragma once
#include "drawing.hpp"
namespace sparkshot {
// Векторный построитель штриха для ID2D1Ink:
// кончик штриха всегда идёт в реальной точке курсора (0 мс задержки),
// а пройденные узлы сглаживаются некаузально с сохранением острых углов и переводятся в кубические кривые Безье.
class StrokeBuilder {
public:
    void Begin(D2D1_POINT_2F origin, float radius);
    void Add(D2D1_POINT_2F point, float radius);
    bool SyncInk(ID2D1DeviceContext2* ctx, Microsoft::WRL::ComPtr<ID2D1Ink>& ink);
    std::shared_ptr<const StrokeData> Finish(ID2D1Factory1* factory, ID2D1DeviceContext2* ctx, ID2D1InkStyle* style);
    void Reset();
    bool Active() const noexcept { return active_; }
    D2D1_RECT_F Dirty() const noexcept { return dirty_; }
    void ClearDirty() noexcept { dirty_ = {}; }
    D2D1_RECT_F Bounds() const noexcept { return bounds_; }
    D2D1_POINT_2F Last() const noexcept { return {liveTip_.x, liveTip_.y}; }
private:
    void SmoothTailKnots();
    void RebuildTailSegments(size_t fromKnot);
    void ExpandRect(D2D1_RECT_F& rect, const D2D1_INK_POINT& p) const noexcept;
    void ExpandSegment(D2D1_RECT_F& rect, const D2D1_INK_POINT& start, const D2D1_INK_BEZIER_SEGMENT& seg) const noexcept;

    bool active_{};
    D2D1_POINT_2F origin_{};
    D2D1_INK_POINT start_{};
    D2D1_INK_POINT liveTip_{};
    std::vector<D2D1_INK_POINT> knots_;
    std::vector<D2D1_INK_POINT> smoothKnots_;
    std::vector<D2D1_INK_BEZIER_SEGMENT> segments_;
    size_t syncedSegments_{};
    size_t dirtyFromSegment_{};
    D2D1_RECT_F bounds_{};
    D2D1_RECT_F dirty_{};
};
}
