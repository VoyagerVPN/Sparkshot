#include "stroke.hpp"
#include <algorithm>
#include <cmath>
namespace sparkshot {
namespace {
bool RectEmpty(const D2D1_RECT_F& r) noexcept { return r.left >= r.right || r.top >= r.bottom; }
D2D1_RECT_F UnionRectF(const D2D1_RECT_F& a, const D2D1_RECT_F& b) noexcept {
    if (RectEmpty(a)) return b;
    if (RectEmpty(b)) return a;
    return D2D1::RectF(std::min(a.left, b.left), std::min(a.top, b.top), std::max(a.right, b.right), std::max(a.bottom, b.bottom));
}
float Dist(const D2D1_INK_POINT& a, const D2D1_INK_POINT& b) noexcept {
    return std::hypot(b.x - a.x, b.y - a.y);
}
float TurnCross(const D2D1_INK_POINT& a, const D2D1_INK_POINT& b, const D2D1_INK_POINT& c) noexcept {
    return (b.x - a.x) * (c.y - b.y) - (b.y - a.y) * (c.x - b.x);
}
D2D1_INK_BEZIER_SEGMENT CatmullRomSegment(
    const D2D1_INK_POINT& p0, const D2D1_INK_POINT& p1,
    const D2D1_INK_POINT& p2, const D2D1_INK_POINT& p3) noexcept {
    const float segLen = Dist(p1, p2);
    if (segLen < 0.001f) return {p1, p1, p2};
    const float maxHandle = segLen * 0.4f;
    float t1x = (p2.x - p0.x) / 6.0f, t1y = (p2.y - p0.y) / 6.0f;
    const float t1Len = std::hypot(t1x, t1y);
    if (t1Len > maxHandle) {
        const float s = maxHandle / t1Len;
        t1x *= s;
        t1y *= s;
    }
    float t2x = (p3.x - p1.x) / 6.0f, t2y = (p3.y - p1.y) / 6.0f;
    const float t2Len = std::hypot(t2x, t2y);
    if (t2Len > maxHandle) {
        const float s = maxHandle / t2Len;
        t2x *= s;
        t2y *= s;
    }
    const float r1 = std::max(0.25f, p1.radius + (p2.radius - p1.radius) / 3.0f);
    const float r2 = std::max(0.25f, p2.radius - (p2.radius - p1.radius) / 3.0f);
    return {
        D2D1_INK_POINT{p1.x + t1x, p1.y + t1y, r1},
        D2D1_INK_POINT{p2.x - t2x, p2.y - t2y, r2},
        p2
    };
}
}

void StrokeBuilder::ExpandRect(D2D1_RECT_F& rect, const D2D1_INK_POINT& p) const noexcept {
    const float pad = std::max(1.0f, p.radius) + 3.0f;
    rect = UnionRectF(rect, D2D1::RectF(p.x - pad, p.y - pad, p.x + pad, p.y + pad));
}

void StrokeBuilder::ExpandSegment(D2D1_RECT_F& rect, const D2D1_INK_POINT& start, const D2D1_INK_BEZIER_SEGMENT& seg) const noexcept {
    ExpandRect(rect, start);
    ExpandRect(rect, seg.point1);
    ExpandRect(rect, seg.point2);
    ExpandRect(rect, seg.point3);
}

void StrokeBuilder::Begin(D2D1_POINT_2F origin, float radius) {
    Reset();
    active_ = true;
    origin_ = origin;
    start_ = {origin.x, origin.y, std::max(0.25f, radius)};
    liveTip_ = start_;
    knots_.push_back(start_);
    smoothKnots_.push_back(start_);
    segments_.push_back({start_, start_, start_});
    dirtyFromSegment_ = 0;
    syncedSegments_ = 0;
    ExpandRect(bounds_, start_);
    dirty_ = bounds_;
}

void StrokeBuilder::SmoothTailKnots() {
    const size_t n = knots_.size();
    if (n < 3) return;
    // Некаузальное сглаживание по знаку поворота:
    // гасит чередующуюся дрожь руки и 1 px ступеньки, но НЕ «схлопывает» мелкие дуги (маленький «?», «е», «о»).
    const size_t first = n > 8 ? n - 8 : 1;
    const size_t last = n - 2;
    for (size_t i = first; i <= last; ++i) smoothKnots_[i] = knots_[i];
    const size_t span = last - first + 1;
    std::vector<float> z(span + 2, 0.0f);
    std::vector<D2D1_INK_POINT> next(span);
    for (int pass = 0; pass < 2; ++pass) {
        for (size_t k = 0; k < span + 2; ++k) {
            const size_t idx = (first - 1) + k;
            z[k] = (idx > 0 && idx + 1 < n) ? TurnCross(smoothKnots_[idx - 1], smoothKnots_[idx], smoothKnots_[idx + 1]) : 0.0f;
        }
        for (size_t i = first; i <= last; ++i) {
            const size_t k = i - first + 1;
            const auto& prev = smoothKnots_[i - 1];
            const auto& cur = smoothKnots_[i];
            const auto& nxt = smoothKnots_[i + 1];
            const float ax = cur.x - prev.x, ay = cur.y - prev.y;
            const float bx = nxt.x - cur.x, by = nxt.y - cur.y;
            const float la = std::hypot(ax, ay), lb = std::hypot(bx, by);
            const float cosTheta = (la > 0.001f && lb > 0.001f) ? (ax * bx + ay * by) / (la * lb) : 1.0f;
            const float clen = Dist(prev, nxt);
            const float perp = clen > 0.001f ? std::abs(z[k]) / clen : 0.0f;
            const bool doubleFlip = (z[k] * z[k - 1] < 0.0f) && (z[k] * z[k + 1] < 0.0f);
            const bool singleFlip = (z[k] * z[k - 1] < 0.0f) || (z[k] * z[k + 1] < 0.0f);
            float w = 0.0f;
            if (doubleFlip && perp < 8.5f) {
                w = 0.34f;
            } else if (singleFlip && perp < 2.2f) {
                w = 0.24f;
            } else if (perp < 1.0f && cosTheta > 0.7f) {
                w = 0.20f;
            } else {
                w = 0.02f * std::clamp((cosTheta - 0.2f) / 0.5f, 0.0f, 1.0f);
            }
            next[i - first] = {
                w * prev.x + (1.0f - 2.0f * w) * cur.x + w * nxt.x,
                w * prev.y + (1.0f - 2.0f * w) * cur.y + w * nxt.y,
                cur.radius
            };
        }
        for (size_t i = first; i <= last; ++i) smoothKnots_[i] = next[i - first];
    }
}

void StrokeBuilder::RebuildTailSegments(size_t fromKnot) {
    const bool appendTip = Dist(smoothKnots_.back(), liveTip_) >= 0.25f ||
                           std::abs(smoothKnots_.back().radius - liveTip_.radius) >= 0.05f;
    const size_t totalPoints = smoothKnots_.size() + (appendTip ? 1 : 0);
    const auto pointAt = [&](size_t idx) -> const D2D1_INK_POINT& {
        return idx < smoothKnots_.size() ? smoothKnots_[idx] : liveTip_;
    };

    if (totalPoints < 2) {
        if (!segments_.empty()) ExpandSegment(dirty_, start_, segments_[0]);
        segments_.assign(1, {start_, start_, start_});
        dirtyFromSegment_ = 0;
        ExpandSegment(dirty_, start_, segments_[0]);
        bounds_ = UnionRectF(bounds_, dirty_);
        return;
    }

    const size_t newSegCount = totalPoints - 1;
    const size_t startSeg = fromKnot > 1 ? fromKnot - 1 : 0;

    // Включаем старые границы перестраиваемых хвостовых сегментов в dirty, чтобы стереть их при уточнении кривой.
    for (size_t s = startSeg; s < segments_.size(); ++s) {
        const auto& segStart = (s == 0) ? start_ : segments_[s - 1].point3;
        ExpandSegment(dirty_, segStart, segments_[s]);
    }

    segments_.resize(newSegCount);
    for (size_t s = startSeg; s < newSegCount; ++s) {
        const auto& p0 = pointAt(s > 0 ? s - 1 : 0);
        const auto& p1 = pointAt(s);
        const auto& p2 = pointAt(s + 1);
        const auto& p3 = pointAt(s + 2 < totalPoints ? s + 2 : totalPoints - 1);
        segments_[s] = CatmullRomSegment(p0, p1, p2, p3);
        ExpandSegment(dirty_, p1, segments_[s]);
        ExpandSegment(bounds_, p1, segments_[s]);
    }
    dirtyFromSegment_ = std::min(dirtyFromSegment_, startSeg);
}

void StrokeBuilder::Add(D2D1_POINT_2F point, float radius) {
    if (!active_) return;
    const D2D1_INK_POINT tip{point.x, point.y, std::max(0.25f, radius)};
    const float tipDelta = Dist(liveTip_, tip);
    if (tipDelta < 0.1f && std::abs(tip.radius - liveTip_.radius) < 0.05f) return;

    liveTip_ = tip;

    // Шаг 2.5 px сохраняет даже мелкие символы (12–16 px «?»), но отсекает 1 px лесенку.
    constexpr float KnotSpacing = 2.5f;
    const float distFromKnot = Dist(knots_.back(), tip);
    size_t rebuildFrom = smoothKnots_.size() > 1 ? smoothKnots_.size() - 1 : 0;

    if (distFromKnot >= KnotSpacing || (std::abs(tip.radius - knots_.back().radius) >= 0.5f && distFromKnot >= 1.5f)) {
        knots_.push_back(tip);
        smoothKnots_.push_back(tip);
        SmoothTailKnots();
        const size_t n = smoothKnots_.size();
        rebuildFrom = n > 9 ? n - 9 : 0;
    } else if (knots_.size() == 1 && distFromKnot < 0.25f) {
        // Неподвижное изменение радиуса колесом на точке-клике.
        start_.radius = tip.radius;
        knots_[0].radius = tip.radius;
        smoothKnots_[0].radius = tip.radius;
        rebuildFrom = 0;
    }

    RebuildTailSegments(rebuildFrom);
}

bool StrokeBuilder::SyncInk(ID2D1DeviceContext2* ctx, Microsoft::WRL::ComPtr<ID2D1Ink>& ink) {
    if (!active_ || !ctx || segments_.empty()) return false;
    if (!ink) {
        if (FAILED(ctx->CreateInk(&start_, &ink)) || !ink) return false;
        if (FAILED(ink->AddSegments(segments_.data(), static_cast<UINT32>(segments_.size())))) {
            ink.Reset();
            return false;
        }
        syncedSegments_ = segments_.size();
        dirtyFromSegment_ = syncedSegments_;
        return true;
    }
    if (dirtyFromSegment_ == 0 && syncedSegments_ == 1 && segments_.size() == 1) {
        ink->SetStartPoint(&start_);
    }
    if (segments_.size() < syncedSegments_) {
        if (FAILED(ink->RemoveSegmentsAtEnd(static_cast<UINT32>(syncedSegments_ - segments_.size())))) return false;
        syncedSegments_ = segments_.size();
    }
    const size_t updateEnd = std::min(syncedSegments_, segments_.size());
    if (dirtyFromSegment_ < updateEnd) {
        const UINT32 count = static_cast<UINT32>(updateEnd - dirtyFromSegment_);
        if (FAILED(ink->SetSegments(static_cast<UINT32>(dirtyFromSegment_), segments_.data() + dirtyFromSegment_, count))) return false;
    }
    if (segments_.size() > syncedSegments_) {
        const UINT32 addCount = static_cast<UINT32>(segments_.size() - syncedSegments_);
        if (FAILED(ink->AddSegments(segments_.data() + syncedSegments_, addCount))) return false;
    }
    syncedSegments_ = segments_.size();
    dirtyFromSegment_ = syncedSegments_;
    return true;
}

std::shared_ptr<const StrokeData> StrokeBuilder::Finish(ID2D1Factory1* factory, ID2D1DeviceContext2* ctx, ID2D1InkStyle* style) {
    if (!active_ || !factory || !ctx) return {};
    if (Dist(knots_.back(), liveTip_) >= 0.25f) {
        knots_.push_back(liveTip_);
        smoothKnots_.push_back(liveTip_);
        SmoothTailKnots();
        const size_t n = smoothKnots_.size();
        RebuildTailSegments(n > 9 ? n - 9 : 0);
    }
    auto result = std::make_shared<StrokeData>();
    const float ox = origin_.x, oy = origin_.y;
    result->start = {start_.x - ox, start_.y - oy, start_.radius};
    result->segments.reserve(segments_.size());
    for (const auto& s : segments_) {
        result->segments.push_back({
            {s.point1.x - ox, s.point1.y - oy, s.point1.radius},
            {s.point2.x - ox, s.point2.y - oy, s.point2.radius},
            {s.point3.x - ox, s.point3.y - oy, s.point3.radius}
        });
    }
    Microsoft::WRL::ComPtr<ID2D1Ink> localInk;
    if (FAILED(ctx->CreateInk(&result->start, &localInk)) || !localInk) return {};
    if (!result->segments.empty()) {
        if (FAILED(localInk->AddSegments(result->segments.data(), static_cast<UINT32>(result->segments.size())))) return {};
    }
    if (FAILED(localInk->GetBounds(style, nullptr, &result->bounds))) {
        result->bounds = D2D1::RectF(bounds_.left - ox, bounds_.top - oy, bounds_.right - ox, bounds_.bottom - oy);
    }
    Microsoft::WRL::ComPtr<ID2D1PathGeometry> geom;
    Microsoft::WRL::ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(factory->CreatePathGeometry(&geom)) || !geom || FAILED(geom->Open(&sink)) || !sink) return {};
    HRESULT hr = localInk->StreamAsGeometry(style, nullptr, sink.Get());
    const HRESULT closeHr = sink->Close();
    if (FAILED(hr) || FAILED(closeHr)) return {};
    result->geometry = std::move(geom);
    return result;
}

void StrokeBuilder::Reset() {
    active_ = false;
    origin_ = {};
    start_ = {};
    liveTip_ = {};
    knots_.clear();
    smoothKnots_.clear();
    segments_.clear();
    syncedSegments_ = 0;
    dirtyFromSegment_ = 0;
    bounds_ = {};
    dirty_ = {};
}
}
