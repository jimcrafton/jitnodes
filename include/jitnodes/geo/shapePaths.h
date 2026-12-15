#pragma once

#include <vector>

namespace jitnodes {

// The control points of one closed cubic path, in the layout of a closed PrimKind::cubic (anchor, out handle, in handle, ...; 3n points).
// The paths run clockwise on a y-down page. Every corner is two anchors joined by a circular arc of one cubic; with radius 0 both anchors
// and the arc's handles sit on the corner (a zero-length segment), so the point count depends only on the corners, never on a radius, and
// a radius can be animated up from 0 without changing the topology.
// @scriptable ignore=true
struct CubicPath {
    std::vector<float> x;
    std::vector<float> y;
};

// Corners (x, y pairs, in order) joined by straight sides, each corner rounded by `radius`, clamped so that no rounding takes more than half of
// either side next to it. 6 points per corner (an arc and a side), always: a side used up by its two roundings is a zero-length segment.
CubicPath roundedPolygonPath(const std::vector<double>& corners, double radius);

// x, y the top-left corner, width and height (negative ones are measured the other way), turned by `rotation` degrees about the centre.
CubicPath rectPath(double x, double y, double width, double height, double radius, double rotation);
// Four cubic arcs, starting at (cx + rx, cy) before the turn.
CubicPath ellipsePath(double cx, double cy, double rx, double ry, double rotation);
// `sides` corners on a circle of `radius`, the first straight up when rotation is 0; sides is clamped to 3..64.
CubicPath polygonPath(double cx, double cy, double radius, int sides, double rotation, double cornerRadius);
// `points` tips on the circle of `outer`, the corners between them on the circle of `inner`, the first tip straight up when rotation is 0;
// points is clamped to 3..64.
CubicPath starPath(double cx, double cy, double outer, double inner, int points, double rotation, double cornerRadius);

}  // namespace jitnodes
