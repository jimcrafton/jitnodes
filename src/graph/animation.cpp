#include "jitnodes/graph/animation.h"

#include <algorithm>
#include <cmath>

namespace jitnodes {

namespace {

float clampInfluence(float influence) {
    if (!(influence >= 0.0f)) {
        return 0.0f;
    }
    return std::min(influence, 1.0f);
}

// The value of a bezier segment at u (0..1 of the way from a to b in time). The curve's x runs 0, outInfluence, 1 - inInfluence,
// 1; with both influences in 0..1 x never runs backwards, so x(s) = u has one root, found by Newton steps kept inside a bracket.
double bezierAt(double u, double a, double b, double duration, KeySlopes from, KeySlopes to, float outInfluence, float inInfluence) {
    const double x1 = clampInfluence(outInfluence);
    const double x2 = 1.0 - clampInfluence(inInfluence);
    const double y1 = a + double(from.outSlope) * x1 * duration;
    const double y2 = b - double(to.inSlope) * (1.0 - x2) * duration;
    const auto bezier = [](double s, double p1, double p2, double p3) {
        const double r = 1.0 - s;
        return 3.0 * r * r * s * p1 + 3.0 * r * s * s * p2 + s * s * s * p3;
    };
    double lo = 0.0, hi = 1.0, s = u;
    for (int i = 0; i < 40; ++i) {
        const double x = bezier(s, x1, x2, 1.0) - u;
        if (std::fabs(x) < 1e-12) {
            break;
        }
        if (x > 0.0) {
            hi = s;
        } else {
            lo = s;
        }
        const double r = 1.0 - s;
        const double slope = 3.0 * r * r * x1 + 6.0 * r * s * (x2 - x1) + 3.0 * s * s * (1.0 - x2);
        double next = slope > 1e-12 ? s - x / slope : 0.5 * (lo + hi);
        if (next <= lo || next >= hi) {
            next = 0.5 * (lo + hi);
        }
        s = next;
    }
    const double r = 1.0 - s;
    return r * r * r * a + 3.0 * r * r * s * y1 + 3.0 * r * s * s * y2 + s * s * s * b;
}

}  // namespace

void sortKeyframes(std::vector<Keyframe>& keys) {
    std::stable_sort(keys.begin(), keys.end(), [](const Keyframe& a, const Keyframe& b) { return a.time < b.time; });
}

KeySlopes keySlopes(const std::vector<Keyframe>& keys, std::size_t index) {
    const Keyframe& key = keys[index];
    if (key.tangent == KeyTangent::free) {
        return {key.inSlope, key.outSlope};
    }
    if (index == 0 || index + 1 >= keys.size()) {
        return {};
    }
    const Keyframe& prev = keys[index - 1];
    const Keyframe& next = keys[index + 1];
    const double left = prev.time < key.time ? (double(key.value) - prev.value) / (key.time - prev.time) : 0.0;
    const double right = key.time < next.time ? (double(next.value) - key.value) / (next.time - key.time) : 0.0;
    if (left * right <= 0.0) {
        return {};
    }
    double slope = next.time > prev.time ? (double(next.value) - prev.value) / (next.time - prev.time) : 0.0;
    // A handle of a third of the segment overshoots once the slope passes three times the segment's own (Fritsch and Carlson).
    const double limit = 3.0 * std::min(std::fabs(left), std::fabs(right));
    slope = std::clamp(slope, -limit, limit);
    return {float(slope), float(slope)};
}

float evaluateKeyframes(const std::vector<Keyframe>& keys, double time) {
    if (keys.empty()) {
        return 0.0f;
    }
    if (time <= keys.front().time) {
        return keys.front().value;
    }
    if (time >= keys.back().time) {
        return keys.back().value;
    }

    auto next = std::upper_bound(keys.begin(), keys.end(), time, [](double t, const Keyframe& k) { return t < k.time; });
    const Keyframe& b = *next;
    const Keyframe& a = *(next - 1);
    if (a.interp == KeyInterp::constant) {
        return a.value;
    }
    if (a.interp == KeyInterp::bezier) {
        const std::size_t ia = std::size_t(next - keys.begin()) - 1;
        const double duration = b.time - a.time;
        const double u = (time - a.time) / duration;
        const float outInfluence = a.tangent == KeyTangent::automatic ? 1.0f / 3.0f : a.outInfluence;
        const float inInfluence = b.tangent == KeyTangent::automatic ? 1.0f / 3.0f : b.inInfluence;
        return float(bezierAt(u, a.value, b.value, duration, keySlopes(keys, ia), keySlopes(keys, ia + 1), outInfluence, inInfluence));
    }

    float t = static_cast<float>((time - a.time) / (b.time - a.time));
    if (a.interp == KeyInterp::smooth) {
        t = t * t * (3.0f - 2.0f * t);
    }
    return a.value + (b.value - a.value) * t;
}

namespace {

// An automatic key becomes free with the slopes it has now, so changing one handle leaves the curve elsewhere alone.
void freeze(std::vector<Keyframe>& keys, std::size_t index) {
    Keyframe& key = keys[index];
    if (key.tangent == KeyTangent::automatic) {
        const KeySlopes slopes = keySlopes(keys, index);
        key.tangent = KeyTangent::free;
        key.inSlope = slopes.inSlope;
        key.outSlope = slopes.outSlope;
        key.inInfluence = 1.0f / 3.0f;
        key.outInfluence = 1.0f / 3.0f;
    }
}

}  // namespace

void makeBezier(std::vector<Keyframe>& keys, std::size_t index) {
    Keyframe& a = keys[index];
    if (a.interp == KeyInterp::bezier) {
        return;
    }
    const KeyInterp was = a.interp;
    a.interp = KeyInterp::bezier;
    if (index + 1 >= keys.size()) {
        return;
    }
    freeze(keys, index);
    freeze(keys, index + 1);
    Keyframe& from = keys[index];
    Keyframe& to = keys[index + 1];
    const double duration = to.time - from.time;
    float slope = 0.0f;
    if (was == KeyInterp::linear && duration > 0.0) {
        slope = float((double(to.value) - from.value) / duration);
    }
    from.outSlope = slope;
    from.outInfluence = 1.0f / 3.0f;
    to.inSlope = slope;
    to.inInfluence = 1.0f / 3.0f;
}

void easeKey(std::vector<Keyframe>& keys, std::size_t index, bool easeIn, bool easeOut, float influence) {
    const float reach = clampInfluence(influence);
    if (easeIn && index > 0) {
        makeBezier(keys, index - 1);
        freeze(keys, index);
        keys[index].inSlope = 0.0f;
        keys[index].inInfluence = reach;
    }
    if (easeOut && index + 1 < keys.size()) {
        makeBezier(keys, index);
        freeze(keys, index);
        keys[index].outSlope = 0.0f;
        keys[index].outInfluence = reach;
    }
}

}  // namespace jitnodes
