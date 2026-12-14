#pragma once

#include <algorithm>
#include <cmath>
#include <utility>

namespace jitnodes {

// A 2D affine transform, the six numbers of a 3x3 matrix whose last row is (0, 0, 1). Same layout as SVG's matrix(a b c d e f) and Blend2D's
// BLMatrix2D (m00 m01 m10 m11 m20 m21):
//
//     x' = a * x + c * y + e
//     y' = b * x + d * y + f
//
// The y axis points down in the images it is used for. then() composes in drawing order: `first.then(second)` applies first, then second.
// @scriptable
struct Matrix2D {
    double a = 1.0, b = 0.0, c = 0.0, d = 1.0, e = 0.0, f = 0.0;

    static Matrix2D identity() { return Matrix2D(); }
    static Matrix2D translation(double tx, double ty) { return {1.0, 0.0, 0.0, 1.0, tx, ty}; }
    static Matrix2D scaling(double sx, double sy) { return {sx, 0.0, 0.0, sy, 0.0, 0.0}; }
    static Matrix2D scaling(double s) { return scaling(s, s); }
    static Matrix2D rotation(double radians) {
        const double cs = std::cos(radians), sn = std::sin(radians);
        return {cs, sn, -sn, cs, 0.0, 0.0};
    }

    std::pair<double, double> apply(double x, double y) const { return {a * x + c * y + e, b * x + d * y + f}; }
    // The vector (x, y) without the translation.
    std::pair<double, double> applyVector(double x, double y) const { return {a * x + c * y, b * x + d * y}; }

    // This transform followed by `next`.
    Matrix2D then(const Matrix2D& next) const {
        return {next.a * a + next.c * b, next.b * a + next.d * b, next.a * c + next.c * d, next.b * c + next.d * d,
                next.a * e + next.c * f + next.e, next.b * e + next.d * f + next.f};
    }

    double determinant() const { return a * d - b * c; }
    bool invertible() const { return std::fabs(determinant()) > 1e-12; }
    // The transform that undoes this one; the identity when it is not invertible.
    Matrix2D inverse() const {
        const double det = determinant();
        if (std::fabs(det) <= 1e-12) {
            return Matrix2D();
        }
        const double ia = d / det, ib = -b / det, ic = -c / det, id = a / det;
        return {ia, ib, ic, id, -(ia * e + ic * f), -(ib * e + id * f)};
    }

    // Length of the image of a unit step along x: the scale of a transform that only scales, turns and moves.
    double scaleX() const { return std::hypot(a, b); }
    double scaleY() const { return std::hypot(c, d); }
    // True when it only moves and scales alike in x and y (no turn, no shear, no flip): what a picture can be stretched by without resampling
    // errors beyond blur.
    bool isTranslateScale(double tolerance = 1e-9) const {
        return std::fabs(b) <= tolerance && std::fabs(c) <= tolerance && std::fabs(a - d) <= tolerance * (std::max)(1.0, std::fabs(a)) && a > 0.0;
    }

    bool operator==(const Matrix2D& o) const { return a == o.a && b == o.b && c == o.c && d == o.d && e == o.e && f == o.f; }
    bool operator!=(const Matrix2D& o) const { return !(*this == o); }
};

// The values of a `transform` node: move, rotation and skew in degrees, scale, and the pivot. The matrix is p + t + R(rot) Sk(skew) S(sx, sy) (v - p).
// @scriptable
struct TransformValues {
    double tx = 0.0, ty = 0.0, rot = 0.0, sx = 1.0, sy = 1.0, skew = 0.0, px = 0.0, py = 0.0;
};

inline Matrix2D transformValuesMatrix(const TransformValues& v) {
    constexpr double degToRad = 3.14159265358979323846 / 180.0;
    const double r = v.rot * degToRad;
    const double k = std::tan(v.skew * degToRad);
    const double cs = std::cos(r), sn = std::sin(r);
    Matrix2D m;
    m.a = cs * v.sx;
    m.b = sn * v.sx;
    m.c = cs * k * v.sy - sn * v.sy;
    m.d = sn * k * v.sy + cs * v.sy;
    m.e = v.px + v.tx - m.a * v.px - m.c * v.py;
    m.f = v.py + v.ty - m.b * v.px - m.d * v.py;
    return m;
}

// The values with the pivot (px, py) whose matrix is m. Of the rotations that give m (any whole turn added, or a half turn with both scales
// negated), the one nearest `nearRot` is taken, so values worked out frame after frame do not jump. False when m flattens to nothing.
inline bool decomposeTransform(const Matrix2D& m, double px, double py, double nearRot, TransformValues& out) {
    constexpr double degToRad = 3.14159265358979323846 / 180.0;
    constexpr double tiny = 1e-12;
    double sx = std::hypot(m.a, m.b);
    if (sx < tiny) {
        return false;
    }
    double rot = std::atan2(m.b, m.a) / degToRad;
    const double cs = m.a / sx, sn = m.b / sx;
    double sy = -sn * m.c + cs * m.d;
    if (std::fabs(sy) < tiny) {
        return false;
    }
    const double k = (cs * m.c + sn * m.d) / sy;
    const auto nearest = [nearRot](double angle) {
        return angle + 360.0 * std::round((nearRot - angle) / 360.0);
    };
    const double straight = nearest(rot);
    const double flipped = nearest(rot + 180.0);
    if (std::fabs(flipped - nearRot) < std::fabs(straight - nearRot)) {
        rot = flipped;
        sx = -sx;
        sy = -sy;
    } else {
        rot = straight;
    }
    out.rot = rot;
    out.sx = sx;
    out.sy = sy;
    out.skew = std::atan(k) / degToRad;
    out.px = px;
    out.py = py;
    out.tx = m.e - px + m.a * px + m.c * py;
    out.ty = m.f - py + m.b * px + m.d * py;
    return true;
}

}  // namespace jitnodes
