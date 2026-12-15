#include "jitnodes/geo/shapePaths.h"

#include <algorithm>
#include <cmath>

namespace jitnodes {

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kArc = 0.55228474983079339840;  // 4/3 (sqrt 2 - 1): a quarter circle as one cubic

struct P {
    double x = 0.0;
    double y = 0.0;
};

P operator+(P a, P b) { return {a.x + b.x, a.y + b.y}; }
P operator-(P a, P b) { return {a.x - b.x, a.y - b.y}; }
P operator*(P a, double s) { return {a.x * s, a.y * s}; }
double length(P a) { return std::hypot(a.x, a.y); }

struct Segment {
    P from, out, in;
};

void add(CubicPath& path, P p) {
    path.x.push_back(static_cast<float>(p.x));
    path.y.push_back(static_cast<float>(p.y));
}

CubicPath fromSegments(const std::vector<Segment>& segments) {
    CubicPath path;
    for (const Segment& s : segments) {
        add(path, s.from);
        add(path, s.out);
        add(path, s.in);
    }
    return path;
}

void straight(std::vector<Segment>& segments, P from, P to) {
    if (length(to - from) < 1e-6) {
        return;
    }
    segments.push_back({from, from + (to - from) * (1.0 / 3.0), from + (to - from) * (2.0 / 3.0)});
}

std::vector<double> turned(std::vector<double> corners, double cx, double cy, double rotation) {
    const double a = rotation * kPi / 180.0;
    const double c = std::cos(a);
    const double s = std::sin(a);
    for (std::size_t i = 0; i + 1 < corners.size(); i += 2) {
        const double dx = corners[i] - cx;
        const double dy = corners[i + 1] - cy;
        corners[i] = cx + c * dx - s * dy;
        corners[i + 1] = cy + s * dx + c * dy;
    }
    return corners;
}

std::vector<double> ring(double cx, double cy, const std::vector<double>& radii, int count, double rotation) {
    std::vector<double> corners;
    for (int i = 0; i < count; ++i) {
        const double a = (rotation - 90.0 + 360.0 * i / count) * kPi / 180.0;
        const double r = radii[static_cast<std::size_t>(i) % radii.size()];
        corners.push_back(cx + r * std::cos(a));
        corners.push_back(cy + r * std::sin(a));
    }
    return corners;
}

}  // namespace

CubicPath roundedPolygonPath(const std::vector<double>& corners, double radius) {
    const std::size_t n = corners.size() / 2;
    if (n < 2) {
        return {};
    }
    const auto corner = [&corners, n](std::size_t i) { return P{corners[2 * (i % n)], corners[2 * (i % n) + 1]}; };
    // Each corner: where the rounding starts (on the side coming in) and ends (on the side going out), and the arc's handles; no arc when the
    // corner is not rounded.
    struct Round {
        P start, end, out, in;
        bool arc = false;
    };
    std::vector<Round> rounds(n);
    for (std::size_t i = 0; i < n; ++i) {
        const P c = corner(i);
        const P prev = corner(i + n - 1);
        const P next = corner(i + 1);
        Round& r = rounds[i];
        r.start = c;
        r.end = c;
        const double toPrev = length(prev - c);
        const double toNext = length(next - c);
        if (radius <= 0.0 || toPrev < 1e-9 || toNext < 1e-9) {
            continue;
        }
        const P u = (prev - c) * (1.0 / toPrev);
        const P v = (next - c) * (1.0 / toNext);
        const double theta = std::acos(std::clamp(u.x * v.x + u.y * v.y, -1.0, 1.0));
        if (theta > kPi - 1e-6 || theta < 1e-6) {
            continue;
        }
        const double half = std::tan(theta / 2.0);
        const double d = std::min(radius / half, 0.5 * std::min(toPrev, toNext));
        const double r0 = d * half;
        const double h = 4.0 / 3.0 * std::tan((kPi - theta) / 4.0) * r0;
        r.start = c + u * d;
        r.end = c + v * d;
        r.out = r.start - u * h;
        r.in = r.end - v * h;
        r.arc = true;
    }
    std::vector<Segment> segments;
    for (std::size_t i = 0; i < n; ++i) {
        const Round& r = rounds[i];
        if (r.arc) {
            segments.push_back({r.start, r.out, r.in});
        }
        straight(segments, r.end, rounds[(i + 1) % n].start);
    }
    return fromSegments(segments);
}

CubicPath rectPath(double x, double y, double width, double height, double radius, double rotation) {
    const double left = std::min(x, x + width);
    const double top = std::min(y, y + height);
    const double right = std::max(x, x + width);
    const double bottom = std::max(y, y + height);
    const std::vector<double> corners = {left, top, right, top, right, bottom, left, bottom};
    return roundedPolygonPath(turned(corners, 0.5 * (left + right), 0.5 * (top + bottom), rotation), radius);
}

CubicPath ellipsePath(double cx, double cy, double rx, double ry, double rotation) {
    rx = std::abs(rx);
    ry = std::abs(ry);
    const std::vector<double> local = {
        cx + rx, cy,           cx + rx,       cy + kArc * ry, cx + kArc * rx, cy + ry,
        cx,      cy + ry,      cx - kArc * rx, cy + ry,       cx - rx,        cy + kArc * ry,
        cx - rx, cy,           cx - rx,       cy - kArc * ry, cx - kArc * rx, cy - ry,
        cx,      cy - ry,      cx + kArc * rx, cy - ry,       cx + rx,        cy - kArc * ry,
    };
    const std::vector<double> points = turned(local, cx, cy, rotation);
    CubicPath path;
    for (std::size_t i = 0; i + 1 < points.size(); i += 2) {
        add(path, {points[i], points[i + 1]});
    }
    return path;
}

CubicPath polygonPath(double cx, double cy, double radius, int sides, double rotation, double cornerRadius) {
    return roundedPolygonPath(ring(cx, cy, {std::abs(radius)}, std::clamp(sides, 3, 64), rotation), cornerRadius);
}

CubicPath starPath(double cx, double cy, double outer, double inner, int points, double rotation, double cornerRadius) {
    return roundedPolygonPath(ring(cx, cy, {std::abs(outer), std::abs(inner)}, 2 * std::clamp(points, 3, 64), rotation), cornerRadius);
}

}  // namespace jitnodes
