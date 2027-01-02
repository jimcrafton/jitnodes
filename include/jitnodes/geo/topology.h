#pragma once

#include <cstdint>
#include <vector>

#include "jitnodes/geo/geometry.h"

namespace jitnodes {

// A new point built from two source points: float attributes lerp(a, b, t); int attributes take
// a when t < 0.5, else b.
struct PointSample {
    uint32_t a = 0;
    uint32_t b = 0;
    float t = 0.0f;
};

// Builds a geometry whose points come from samples. Carries every point attribute, the detail
// values, and creates empty primitive attribute arrays of the same types (no primitives yet).
Geometry gatherPoints(const Geometry& src, const std::vector<PointSample>& samples);

// Fills dst's primitive attributes from src; srcIndex[i] is the source primitive of dst primitive i.
void transferPrimAttribs(const Geometry& src, Geometry& dst, const std::vector<uint32_t>& srcIndex);

// True when any primitive is a (well formed) cubic curve.
bool hasCurves(const Geometry& in);
// Replaces every cubic primitive by a polyline that stays within `tolerance` (geometry units) of the curve. Anchors keep their attributes, the
// points in between lerp them along the segment, handles disappear. Polyline primitives pass through untouched. An indexed curve becomes a
// polyline with points of its own; the other indexed primitives keep theirs.
Geometry flattenCurves(const Geometry& in, float tolerance = 0.25f);

// `in` without the points and primitives whose entry in `keepPoint` or `keepPrim` is 0. What is left of a primitive keeps its attributes: a
// polyline its other points, an indexed curve its whole segments (each run of them a primitive), a mesh its whole cells; one with nothing left
// goes. The vertex list is renumbered. Curves that are not indexed come out as polylines of their points: flatten them first, as blast does.
Geometry removePoints(const Geometry& in, const std::vector<char>& keepPoint, const std::vector<char>& keepPrim);

// `in` with the lines and curves that are indexed given points of their own, for what writes values along each path: a shared point could hold
// only one path's. Refuses meshes, as `name`. Points no primitive names go; without indexed primitives `in` comes back as it is.
Geometry withOwnPoints(const Geometry& in, const char* name);

// Whether a primitive is a mesh: triangles, Coons or tensor patches.
bool hasMeshes(const Geometry& in);

// For an operation that takes lines and curves only: throws std::runtime_error, "<name>: does not take meshes ...", when `in` has one.
void refuseMeshes(const Geometry& in, const char* name);

// The primitive attribute (a string, empty on the rest) that marks cells which are in a shape as its paint, a mesh gradient, not as a part of its
// outline. What draws a stroke along a shape's paths leaves those out instead of refusing them.
inline constexpr const char* paintMeshAttrib = "paint.mesh";
// `in` itself, or when it has such cells `lines`, which is filled with the rest of it.
const Geometry& withoutPaintMeshes(const Geometry& in, Geometry& lines);

// The polyline operations below flatten curves first.
Geometry resamplePolylines(const Geometry& in, size_t count, float spacing);
Geometry subdividePolylines(const Geometry& in, int iterations);
Geometry copyToPoints(const Geometry& source, const Geometry& targets, float scale, float angle);
Geometry blast(const Geometry& in, AttribClass cls, const std::string& group, bool keepGroup);

// The listed primitives (indices into `in`, in that order) with their points, attributes and detail values; curve kinds are kept. Points that
// belong to no listed primitive are dropped.
Geometry extractPrimitives(const Geometry& in, const std::vector<uint32_t>& prims);
// The listed points (in that order) with their attributes and detail values, and no primitives.
Geometry extractPoints(const Geometry& in, const std::vector<uint32_t>& points);

enum class SymmetryMode { mirror, rotate, kaleidoscope };

struct SymmetryOptions {
    SymmetryMode mode = SymmetryMode::mirror;
    float originX = 0.0f, originY = 0.0f;
    float angle = 90.0f;  // degrees: the mirror line's direction (90 = the vertical line through the origin)
    int folds = 2;        // rotate and kaleidoscope: copies around the origin, 1..64
    bool keepOriginal = true;
    // Float attribute pairs that turn with the points: `vx`/`vy` and, for every name listed, `name.x`/`name.y` (a point or primitive vector).
    std::vector<std::string> vectors;
};

// Copies of the input reflected or rotated about a point, merged into one geometry (attributes, groups and strings carried). Copy k of
// the output follows copy k-1, each one whole, so primitives of one copy stay together.
Geometry symmetry(const Geometry& in, const SymmetryOptions& options, ThreadPool* pool = nullptr);

}  // namespace jitnodes
