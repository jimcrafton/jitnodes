#include "jitnodes/geo/imageFilters.h"

#include "jitnodes/core/threadPool.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <functional>
#include <stdexcept>
#include <vector>

namespace jitnodes {

namespace {

constexpr int kStrip = 32;   // columns a vertical pass takes at a time

void run(size_t count, ThreadPool* pool, const std::function<void(size_t)>& one) {
    if (pool != nullptr) {
        pool->parallelFor(count, one);
        return;
    }
    for (size_t i = 0; i < count; ++i) {
        one(i);
    }
}

// A box of 2 * radius + 1 pixels with a part `edge` (0..1) of the next pixel at either end.
struct Box {
    int radius = 0;
    double edge = 0.0;
    double scale = 1.0;

    explicit Box(double variance) {
        radius = static_cast<int>(std::floor((std::sqrt(12.0 * variance + 1.0) - 1.0) / 2.0));
        const double whole = 2.0 * radius + 1.0, next = radius + 1.0;
        const double spread = whole * (whole * whole - 1.0) / 12.0;
        edge = std::clamp((variance * whole - spread) / (2.0 * (next * next - variance)), 0.0, 1.0);
        scale = 1.0 / (whole + 2.0 * edge);
    }
};

// One box pass along `count` pixels that lie `step` floats apart, for `lanes` floats side by side.
template <int maxLanes>
void boxPass(const float* from, float* to, int count, std::ptrdiff_t step, int lanes, const Box& box) {
    std::array<double, static_cast<size_t>(maxLanes)> sum{};
    const auto at = [&](int i) { return from + std::ptrdiff_t(std::clamp(i, 0, count - 1)) * step; };
    for (int i = -box.radius; i <= box.radius; ++i) {
        const float* px = at(i);
        for (int c = 0; c < lanes; ++c) {
            sum[static_cast<size_t>(c)] += px[c];
        }
    }
    for (int i = 0; i < count; ++i) {
        const float* before = at(i - box.radius - 1);
        const float* after = at(i + box.radius + 1);
        const float* leaving = at(i - box.radius);
        float* out = to + std::ptrdiff_t(i) * step;
        for (int c = 0; c < lanes; ++c) {
            double& total = sum[static_cast<size_t>(c)];
            out[c] = static_cast<float>((total + box.edge * (double(before[c]) + double(after[c]))) * box.scale);
            total += double(after[c]) - double(leaving[c]);
        }
    }
}

}  // namespace

void imageFilters::blur(FloatImage& picture, float sigma, ThreadPool* pool) {
    if (picture.empty() || !(sigma > 0.0f)) {
        return;
    }
    const Box box(double(sigma) * double(sigma) / 3.0);
    const int width = picture.width, height = picture.height;
    const std::ptrdiff_t stride = std::ptrdiff_t(width) * 4;
    std::vector<float> other(picture.rgba.size());
    for (int pass = 0; pass < 3; ++pass) {
        run(static_cast<size_t>(height), pool, [&](size_t y) {
            const std::ptrdiff_t row = std::ptrdiff_t(y) * stride;
            boxPass<4>(picture.rgba.data() + row, other.data() + row, width, 4, 4, box);
        });
        picture.rgba.swap(other);
    }
    const size_t strips = static_cast<size_t>((width + kStrip - 1) / kStrip);
    for (int pass = 0; pass < 3; ++pass) {
        run(strips, pool, [&](size_t strip) {
            const int first = static_cast<int>(strip) * kStrip, columns = std::min(kStrip, width - first);
            const std::ptrdiff_t left = std::ptrdiff_t(first) * 4;
            boxPass<kStrip * 4>(picture.rgba.data() + left, other.data() + left, height, stride, columns * 4, box);
        });
        picture.rgba.swap(other);
    }
}

FloatImage imageFilters::halved(const FloatImage& picture, ThreadPool* pool) {
    FloatImage out;
    out.linear = picture.linear;
    if (picture.empty()) {
        return out;
    }
    out.width = (picture.width + 1) / 2;
    out.height = (picture.height + 1) / 2;
    out.rgba.resize(static_cast<size_t>(out.width) * static_cast<size_t>(out.height) * 4u);
    const std::ptrdiff_t stride = std::ptrdiff_t(picture.width) * 4;
    run(static_cast<size_t>(out.height), pool, [&](size_t row) {
        const int y = static_cast<int>(row);
        const float* upper = picture.rgba.data() + std::ptrdiff_t(y) * 2 * stride;
        const float* lower = picture.rgba.data() + std::ptrdiff_t(std::min(y * 2 + 1, picture.height - 1)) * stride;
        float* to = out.rgba.data() + row * static_cast<size_t>(out.width) * 4u;
        for (int x = 0; x < out.width; ++x) {
            const std::ptrdiff_t left = std::ptrdiff_t(x) * 8, right = std::ptrdiff_t(std::min(x * 2 + 1, picture.width - 1)) * 4;
            for (int c = 0; c < 4; ++c) {
                *to++ = (upper[left + c] + upper[right + c] + lower[left + c] + lower[right + c]) * 0.25f;
            }
        }
    });
    return out;
}

FloatImage imageFilters::doubled(const FloatImage& picture, int width, int height, ThreadPool* pool) {
    FloatImage out;
    out.linear = picture.linear;
    if (picture.empty() || width <= 0 || height <= 0) {
        return out;
    }
    out.width = width;
    out.height = height;
    out.rgba.resize(static_cast<size_t>(width) * static_cast<size_t>(height) * 4u);
    const std::ptrdiff_t stride = std::ptrdiff_t(picture.width) * 4;
    // The two nearest pixels: an even one lies a quarter before the middle of the pixel it was part of, an odd one a quarter after.
    const auto nearOf = [](int i, int count) { return std::min(i / 2, count - 1); };
    const auto farOf = [](int i, int count) { return std::clamp(i / 2 + (i % 2 == 0 ? -1 : 1), 0, count - 1); };
    run(static_cast<size_t>(height), pool, [&](size_t row) {
        const int y = static_cast<int>(row);
        const float* nearRow = picture.rgba.data() + std::ptrdiff_t(nearOf(y, picture.height)) * stride;
        const float* farRow = picture.rgba.data() + std::ptrdiff_t(farOf(y, picture.height)) * stride;
        float* to = out.rgba.data() + row * static_cast<size_t>(width) * 4u;
        for (int x = 0; x < width; ++x) {
            const std::ptrdiff_t a = std::ptrdiff_t(nearOf(x, picture.width)) * 4, b = std::ptrdiff_t(farOf(x, picture.width)) * 4;
            for (int c = 0; c < 4; ++c) {
                *to++ = 0.75f * (0.75f * nearRow[a + c] + 0.25f * nearRow[b + c]) + 0.25f * (0.75f * farRow[a + c] + 0.25f * farRow[b + c]);
            }
        }
    });
    return out;
}

void imageFilters::addWeighted(FloatImage& to, const FloatImage& from, float weight, ThreadPool* pool) {
    if (to.width != from.width || to.height != from.height || to.rgba.size() != from.rgba.size()) {
        throw std::invalid_argument("the pictures differ in size");
    }
    if (to.empty() || weight == 0.0f) {
        return;
    }
    const size_t stride = static_cast<size_t>(to.width) * 4u;
    run(static_cast<size_t>(to.height), pool, [&](size_t y) {
        float* out = to.rgba.data() + y * stride;
        const float* in = from.rgba.data() + y * stride;
        for (size_t i = 0; i < stride; ++i) {
            out[i] += in[i] * weight;
        }
    });
}

}  // namespace jitnodes
