#include "jitnodes/geo/floatImage.h"

#include "jitnodes/core/threadPool.h"

#include <algorithm>
#include <cmath>
#include <functional>

namespace jitnodes {

float FloatImage::srgbToLinear(float value) {
    if (value <= 0.04045f) {
        return value / 12.92f;
    }
    return std::pow((value + 0.055f) / 1.055f, 2.4f);
}

float FloatImage::linearToSrgb(float value) {
    if (value <= 0.0031308f) {
        return value * 12.92f;
    }
    return 1.055f * std::pow(value, 1.0f / 2.4f) - 0.055f;
}

FloatImage FloatImage::fromArgb8(const Image& image) {
    FloatImage out;
    out.width = image.width;
    out.height = image.height;
    out.linear = false;
    out.rgba.resize(image.pixels.size() * 4u);
    for (size_t i = 0; i < image.pixels.size(); ++i) {
        const uint32_t px = image.pixels[i];
        out.rgba[i * 4 + 0] = static_cast<float>((px >> 16) & 255u) / 255.0f;
        out.rgba[i * 4 + 1] = static_cast<float>((px >> 8) & 255u) / 255.0f;
        out.rgba[i * 4 + 2] = static_cast<float>(px & 255u) / 255.0f;
        out.rgba[i * 4 + 3] = static_cast<float>((px >> 24) & 255u) / 255.0f;
    }
    return out;
}

namespace {

void forEachRow(int height, ThreadPool* pool, const std::function<void(size_t)>& row) {
    const size_t rows = static_cast<size_t>(std::max(height, 0));
    if (pool != nullptr) {
        pool->parallelFor(rows, row);
        return;
    }
    for (size_t y = 0; y < rows; ++y) {
        row(y);
    }
}

// Between -0.49 and 0.49 of a level, from the pixel's place.
float ditherAt(uint32_t x, uint32_t y) {
    uint32_t h = x * 374761393u + y * 668265263u;
    h = (h ^ (h >> 13)) * 1274126177u;
    h ^= h >> 16;
    return (static_cast<float>(h & 0xFFFFu) / 65535.0f - 0.5f) * 0.98f;
}

Image toBytes(const FloatImage& picture, ThreadPool* pool, bool dithered) {
    Image out;
    out.width = picture.width;
    out.height = picture.height;
    out.pixels.resize(static_cast<size_t>(std::max(out.width, 0)) * static_cast<size_t>(std::max(out.height, 0)));
    if (picture.empty()) {
        return out;
    }
    FloatImage encoded = picture;
    encoded.convert(false, pool);
    const size_t across = static_cast<size_t>(out.width);
    forEachRow(out.height, pool, [&](size_t y) {
        for (size_t x = 0; x < across; ++x) {
            const float* px = encoded.rgba.data() + (y * across + x) * 4;
            const float shift = dithered ? ditherAt(static_cast<uint32_t>(x), static_cast<uint32_t>(y)) : 0.0f;
            const uint32_t alpha = static_cast<uint32_t>(std::lround(std::clamp(px[3], 0.0f, 1.0f) * 255.0f));
            const uint32_t most = dithered ? alpha : 255u;   // premultiplied: the dither must not lift a colour above its alpha
            const auto byteOf = [&](float v) {
                return std::min(static_cast<uint32_t>(std::lround(std::clamp(std::clamp(v, 0.0f, 1.0f) * 255.0f + shift, 0.0f, 255.0f))), most);
            };
            out.pixels[y * across + x] = (alpha << 24) | (byteOf(px[0]) << 16) | (byteOf(px[1]) << 8) | byteOf(px[2]);
        }
    });
    return out;
}

}  // namespace

Image FloatImage::toArgb8(ThreadPool* pool) const {
    return toBytes(*this, pool, false);
}

Image FloatImage::toArgb8Dithered(ThreadPool* pool) const {
    return toBytes(*this, pool, true);
}

FloatImage FloatImage::asLinear() const {
    FloatImage out = *this;
    out.convert(true);
    return out;
}

FloatImage FloatImage::asSrgb() const {
    FloatImage out = *this;
    out.convert(false);
    return out;
}

void FloatImage::convert(bool toLinear, ThreadPool* pool) {
    if (linear == toLinear) {
        return;
    }
    linear = toLinear;
    if (empty()) {
        return;
    }
    const size_t stride = static_cast<size_t>(width) * 4u;
    forEachRow(height, pool, [&](size_t y) {
        float before[4] = {}, after[3] = {};   // of the last pixel converted: a picture is mostly runs of one colour
        for (size_t i = y * stride; i < (y + 1) * stride; i += 4) {
            const float alpha = rgba[i + 3];
            if (alpha <= 0.0f) {
                continue;
            }
            if (std::equal(before, before + 4, rgba.data() + i)) {
                std::copy(after, after + 3, rgba.data() + i);
                continue;
            }
            std::copy(rgba.data() + i, rgba.data() + i + 4, before);
            for (size_t c = 0; c < 3; ++c) {
                const float straight = rgba[i + c] / alpha;
                const float sign = straight < 0.0f ? -1.0f : 1.0f;
                const float magnitude = std::fabs(straight);
                rgba[i + c] = sign * (toLinear ? srgbToLinear(magnitude) : linearToSrgb(magnitude)) * alpha;
            }
            std::copy(rgba.data() + i, rgba.data() + i + 3, after);
        }
    });
}

}  // namespace jitnodes
