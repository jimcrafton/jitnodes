#include "jitnodes/geo/imageFilters.h"

#include "jitnodes/core/threadPool.h"

#define POCKETFFT_NO_MULTITHREADING
#define POCKETFFT_CACHE_SIZE 16
#ifdef _MSC_VER
#pragma warning(push, 0)
#endif
#include <pocketfft_hdronly.h>
#ifdef _MSC_VER
#pragma warning(pop)
#endif

#include <algorithm>
#include <cmath>
#include <complex>
#include <cstddef>
#include <functional>
#include <vector>

namespace jitnodes {

namespace {

using Complex = std::complex<float>;

constexpr int kDirectReach = 8;   // a wider shape goes through the Fourier transform
constexpr int kBlock = 16;        // rows or columns transformed together

void run(size_t count, ThreadPool* pool, const std::function<void(size_t)>& one) {
    if (pool != nullptr) {
        pool->parallelFor(count, one);
        return;
    }
    for (size_t i = 0; i < count; ++i) {
        one(i);
    }
}

// The opening's picture: (2 * reach + 1) squared weights that add up to 1, soft by a pixel at the rim.
std::vector<float> shapeOf(const imageFilters::Aperture& aperture) {
    const int reach = aperture.reach(), side = 2 * reach + 1;
    const double radius = std::max(double(aperture.radius), 0.5);
    std::vector<double> weights(size_t(side) * size_t(side), 0.0);
    const int blades = aperture.blades >= 3 ? aperture.blades : 0;
    constexpr double pi = 3.14159265358979323846;
    const double inner = blades > 0 ? radius * std::cos(pi / blades) : radius;   // from the centre to the middle of a side
    double total = 0.0;
    for (int y = -reach; y <= reach; ++y) {
        for (int x = -reach; x <= reach; ++x) {
            double out = std::hypot(double(x), double(y)) - radius;   // how far outside the shape
            for (int side0 = 0; side0 < blades; ++side0) {
                // At no turn a corner points straight up; y goes down.
                const double angle = double(aperture.rotation) * pi / 180.0 - pi * 0.5 + (2.0 * side0 + 1.0) * pi / blades;
                out = std::max(out, x * std::cos(angle) + y * std::sin(angle) - inner);
            }
            const double weight = std::clamp(0.5 - out, 0.0, 1.0);
            weights[size_t(y + reach) * size_t(side) + size_t(x + reach)] = weight;
            total += weight;
        }
    }
    std::vector<float> shape(weights.size());
    for (size_t i = 0; i < shape.size(); ++i) {
        shape[i] = float(weights[i] / total);
    }
    return shape;
}

struct Area {
    int left = 0, top = 0, width = 0, height = 0;
};

void spreadDirectly(const FloatImage& picture, const std::vector<float>& shape, int reach, const Area& area, FloatImage& out, ThreadPool* pool) {
    const int side = 2 * reach + 1;
    run(size_t(area.height), pool, [&](size_t row) {
        float* to = out.rgba.data() + row * size_t(area.width) * 4u;
        for (int dy = -reach; dy <= reach; ++dy) {
            const int y = area.top + int(row) - dy;
            if (y < 0 || y >= picture.height) {
                continue;
            }
            const float* from = picture.rgba.data() + size_t(y) * size_t(picture.width) * 4u;
            for (int dx = -reach; dx <= reach; ++dx) {
                const float weight = shape[size_t(dy + reach) * size_t(side) + size_t(dx + reach)];
                const int first = std::max(area.left, dx), last = std::min(area.left + area.width, picture.width + dx);
                if (weight == 0.0f || last <= first) {
                    continue;
                }
                const float* source = from + size_t(first - dx) * 4u;
                float* target = to + size_t(first - area.left) * 4u;
                const size_t count = size_t(last - first) * 4u;
                for (size_t i = 0; i < count; ++i) {
                    target[i] += source[i] * weight;
                }
            }
        }
    });
}

// The two-dimensional transform of a plane of `width` x `height`, in place, taking only the rows that are asked for.
class Plane {
public:
    Plane(size_t width, size_t height) : width_(width), height_(height), values_(width * height) {}

    Complex& at(size_t x, size_t y) { return values_[y * width_ + x]; }
    std::vector<Complex>& values() { return values_; }

    void rows(bool forward, const std::vector<size_t>& starts, ThreadPool* pool) {
        run(starts.size(), pool, [&](size_t i) {
            const size_t count = std::min(size_t(kBlock), height_ - starts[i]);
            transform({count, width_}, 1, forward, values_.data() + starts[i] * width_);
        });
    }
    void columns(bool forward, ThreadPool* pool) {
        run((width_ + kBlock - 1) / kBlock, pool, [&](size_t i) {
            const size_t start = i * kBlock;
            transform({height_, std::min(size_t(kBlock), width_ - start)}, 0, forward, values_.data() + start);
        });
    }

private:
    void transform(const pocketfft::shape_t& shape, size_t axis, bool forward, Complex* data) const {
        const pocketfft::stride_t stride = {std::ptrdiff_t(width_ * sizeof(Complex)), std::ptrdiff_t(sizeof(Complex))};
        pocketfft::c2c(shape, stride, stride, {axis}, forward, data, data, 1.0f, 1);
    }

    size_t width_, height_;
    std::vector<Complex> values_;
};

// The starts of the blocks of rows that hold any row for which `wanted` is true.
std::vector<size_t> blocksOf(size_t height, const std::function<bool(size_t)>& wanted) {
    std::vector<size_t> starts;
    for (size_t start = 0; start < height; start += kBlock) {
        for (size_t row = start; row < std::min(start + kBlock, height); ++row) {
            if (wanted(row)) {
                starts.push_back(start);
                break;
            }
        }
    }
    return starts;
}

void spreadByTransform(const FloatImage& picture, const std::vector<float>& shape, int reach, const Area& area, FloatImage& out, ThreadPool* pool) {
    const size_t side = size_t(2 * reach + 1);
    // Room for the reach on both sides, so that nothing comes round from the other edge.
    const size_t width = pocketfft::detail::util::good_size_cmplx(size_t(picture.width) + side - 1u);
    const size_t height = pocketfft::detail::util::good_size_cmplx(size_t(picture.height) + side - 1u);
    const auto wrapped = [](int at, size_t size) { return size_t(at < 0 ? at + int(size) : at); };

    Plane kernel(width, height);
    for (int y = -reach; y <= reach; ++y) {
        for (int x = -reach; x <= reach; ++x) {
            kernel.at(wrapped(x, width), wrapped(y, height)) = shape[size_t(y + reach) * side + size_t(x + reach)];
        }
    }
    kernel.rows(true, blocksOf(height, [&](size_t y) { return y <= size_t(reach) || y >= height - size_t(reach); }), pool);
    kernel.columns(true, pool);

    const std::vector<size_t> given = blocksOf(height, [&](size_t y) { return y < size_t(picture.height); });
    const std::vector<size_t> asked = blocksOf(height, [&](size_t y) {
        const int row = int(y) >= picture.height + reach ? int(y) - int(height) : int(y);
        return row >= area.top && row < area.top + area.height;
    });
    const float scale = 1.0f / (float(width) * float(height));
    // Two channels go through one transform as its real and imaginary part, since the shape is real.
    for (size_t pair = 0; pair < 4u; pair += 2u) {
        Plane plane(width, height);
        run(size_t(picture.height), pool, [&](size_t y) {
            const float* from = picture.rgba.data() + y * size_t(picture.width) * 4u + pair;
            for (size_t x = 0; x < size_t(picture.width); ++x, from += 4) {
                plane.at(x, y) = Complex(from[0], from[1]);
            }
        });
        plane.rows(true, given, pool);
        plane.columns(true, pool);
        run(height, pool, [&](size_t y) {
            for (size_t x = 0; x < width; ++x) {
                const Complex a = plane.at(x, y), b = kernel.at(x, y);
                plane.at(x, y) = Complex((a.real() * b.real() - a.imag() * b.imag()) * scale, (a.real() * b.imag() + a.imag() * b.real()) * scale);
            }
        });
        plane.columns(false, pool);
        plane.rows(false, asked, pool);
        run(size_t(area.height), pool, [&](size_t row) {
            float* to = out.rgba.data() + row * size_t(area.width) * 4u + pair;
            const size_t y = wrapped(area.top + int(row), height);
            for (int x = 0; x < area.width; ++x, to += 4) {
                const Complex value = plane.at(wrapped(area.left + x, width), y);
                to[0] = value.real();
                to[1] = value.imag();
            }
        });
    }
    // What the transform's rounding leaves.
    run(size_t(area.height), pool, [&](size_t row) {
        float* px = out.rgba.data() + row * size_t(area.width) * 4u;
        for (int x = 0; x < area.width; ++x, px += 4) {
            const bool nothing = px[3] < 1e-7f;
            for (int c = 0; c < 4; ++c) {
                px[c] = nothing ? 0.0f : std::max(px[c], 0.0f);
            }
            px[3] = std::min(px[3], 1.0f);
        }
    });
}

}  // namespace

int imageFilters::Aperture::reach() const {
    return std::max(0, int(std::ceil(double(radius) - 0.5)));
}

FloatImage imageFilters::apertureBlur(const FloatImage& picture, const Aperture& aperture, int left, int top, int width, int height, ThreadPool* pool) {
    FloatImage out;
    out.width = std::max(width, 0);
    out.height = std::max(height, 0);
    out.linear = picture.linear;
    out.rgba.assign(size_t(out.width) * size_t(out.height) * 4u, 0.0f);

    // Only the part of the area that the picture reaches is worked out.
    const int reach = aperture.reach();
    Area area;
    area.left = std::max(left, -reach);
    area.top = std::max(top, -reach);
    area.width = std::min(left + out.width, picture.width + reach) - area.left;
    area.height = std::min(top + out.height, picture.height + reach) - area.top;
    if (picture.empty() || area.width <= 0 || area.height <= 0) {
        return out;
    }
    FloatImage part;
    part.width = area.width;
    part.height = area.height;
    part.rgba.assign(size_t(area.width) * size_t(area.height) * 4u, 0.0f);
    const std::vector<float> shape = shapeOf(aperture);
    if (reach <= kDirectReach) {
        spreadDirectly(picture, shape, reach, area, part, pool);
    } else {
        spreadByTransform(picture, shape, reach, area, part, pool);
    }
    run(size_t(area.height), pool, [&](size_t row) {
        const float* from = part.rgba.data() + row * size_t(area.width) * 4u;
        std::copy(from, from + size_t(area.width) * 4u,
                  out.rgba.data() + (size_t(area.top - top) + row) * size_t(out.width) * 4u + size_t(area.left - left) * 4u);
    });
    return out;
}

}  // namespace jitnodes
