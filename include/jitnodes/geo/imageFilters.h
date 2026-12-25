#pragma once

#include "jitnodes/geo/floatImage.h"

namespace jitnodes {

class ThreadPool;

// Filters on float pictures that several image nodes share. They work on all four channels as they are, so on premultiplied colour, keep values
// above 1, and run on the pool when there is one with the same result. Sizes are pixels of the picture given; a node turns its fractions of the
// picture into them. Beyond the picture its edge pixels go on.
namespace imageFilters {

// A Gaussian-like blur with standard deviation `sigma`: three box passes each way whose variances add up to sigma squared exactly, fractions of a
// pixel included. The time does not depend on sigma. Nothing for a sigma of 0 or less.
void blur(FloatImage& picture, float sigma, ThreadPool* pool = nullptr);

// The picture at half the size (rounded up): each pixel the mean of the four it covers.
FloatImage halved(const FloatImage& picture, ThreadPool* pool = nullptr);

// A halved picture at twice the size, interpolated: `width` x `height` is the size it was halved from (twice its own, or one less).
FloatImage doubled(const FloatImage& picture, int width, int height, ThreadPool* pool = nullptr);

// Adds `from` times `weight` to `to`. Throws std::invalid_argument when their sizes differ.
void addWeighted(FloatImage& to, const FloatImage& from, float weight, ThreadPool* pool = nullptr);

// The opening of a lens: a round one, or a polygon with `blades` corners (3 or more) `radius` pixels from its middle, the first one straight up,
// turned clockwise by `rotation` degrees. A radius of half a pixel or less is a point.
// @scriptable ignore=true
struct Aperture {
    float radius = 0.0f;
    int blades = 0;
    float rotation = 0.0f;

    // How many pixels past itself a pixel spreads.
    int reach() const;
};

// The part `width` x `height` at (left, top), which may lie outside it, of the picture out of focus: every pixel spread evenly over the shape of
// the opening, so a bright point becomes that shape. Beyond the picture there is nothing (transparent). Small shapes are spread directly, big
// ones by a Fourier transform; the two agree but for its rounding.
FloatImage apertureBlur(const FloatImage& picture, const Aperture& aperture, int left, int top, int width, int height, ThreadPool* pool = nullptr);

}  // namespace imageFilters

}  // namespace jitnodes
