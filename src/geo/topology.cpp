#include "jitnodes/geo/topology.h"

#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace jitnodes {

namespace {

float distance(const float* x, const float* y, uint32_t a, uint32_t b) { return std::hypot(x[b] - x[a], y[b] - y[a]); }

void copyPoints(const PrimPoints& points, bool closed, std::vector<PointSample>& samples, std::vector<Primitive>& prims) {
    const uint32_t start = static_cast<uint32_t>(samples.size());
    for (const uint32_t i : points) samples.push_back({i, i, 0.0f});
    prims.push_back({start, points.size(), closed});
}

Geometry finish(const Geometry& in, const std::vector<PointSample>& samples, const std::vector<Primitive>& prims,
                const std::vector<uint32_t>& srcPrim) {
    Geometry out = gatherPoints(in, samples);
    for (const Primitive& p : prims) out.addPrimitive(p);
    transferPrimAttribs(in, out, srcPrim);
    return out;
}

}  // namespace

Geometry gatherPoints(const Geometry& src, const std::vector<PointSample>& samples) {
    Geometry dst;
    dst.resizePoints(samples.size());
    for (const auto& [name, array] : src.attribs(AttribClass::point)) {
        AttribArray& out = dst.attribLike(AttribClass::point, name, array);
        if (array.type() == AttribType::float32) {
            const float* s = array.floats().data();
            float* o = out.floats().data();
            for (size_t i = 0; i < samples.size(); ++i) {
                const PointSample& p = samples[i];
                o[i] = s[p.a] + (s[p.b] - s[p.a]) * p.t;
            }
        } else {
            const int32_t* s = array.ints().data();
            int32_t* o = out.ints().data();
            for (size_t i = 0; i < samples.size(); ++i) o[i] = samples[i].t < 0.5f ? s[samples[i].a] : s[samples[i].b];
        }
    }
    for (const auto& [name, value] : src.details()) dst.setDetail(name, value);
    for (const auto& [name, array] : src.attribs(AttribClass::primitive)) dst.attribLike(AttribClass::primitive, name, array);
    return dst;
}

void transferPrimAttribs(const Geometry& src, Geometry& dst, const std::vector<uint32_t>& srcIndex) {
    for (const auto& [name, array] : src.attribs(AttribClass::primitive)) {
        AttribArray& out = dst.attribLike(AttribClass::primitive, name, array);
        for (size_t i = 0; i < srcIndex.size(); ++i) {
            if (array.type() == AttribType::float32) out.floats()[i] = array.floats()[srcIndex[i]];
            else out.ints()[i] = array.ints()[srcIndex[i]];
        }
    }
}

bool hasMeshes(const Geometry& in) {
    if (!in.hasVertices()) return false;
    return std::any_of(in.primitives().begin(), in.primitives().end(), [](const Primitive& p) { return cellPoints(p.kind) != 0; });
}

void refuseMeshes(const Geometry& in, const char* name) {
    if (hasMeshes(in)) throw std::runtime_error(std::string(name) + ": does not take meshes (triangles or patches), only lines and curves");
}

const Geometry& withoutPaintMeshes(const Geometry& in, Geometry& lines) {
    const AttribArray* marks = in.hasVertices() ? in.findAttrib(AttribClass::primitive, paintMeshAttrib) : nullptr;
    if (!marks || marks->type() != AttribType::string) return in;
    std::vector<uint32_t> rest;
    for (uint32_t p = 0; p < in.primitiveCount(); ++p) {
        if (marks->ints()[p] == 0) rest.push_back(p);
    }
    if (rest.size() == in.primitiveCount()) return in;
    lines = extractPrimitives(in, rest);
    return lines;
}

Geometry withOwnPoints(const Geometry& in, const char* name) {
    refuseMeshes(in, name);
    if (!in.hasVertices()) return in;
    std::vector<PointSample> samples;
    std::vector<Primitive> prims;
    std::vector<uint32_t> srcPrim;
    for (uint32_t pi = 0; pi < in.primitiveCount(); ++pi) {
        copyPoints(in.primPoints(in.primitives()[pi]), in.primitives()[pi].closed, samples, prims);
        prims.back().kind = in.primitives()[pi].kind;
        srcPrim.push_back(pi);
    }
    return finish(in, samples, prims, srcPrim);
}

bool hasCurves(const Geometry& in) {
    for (const Primitive& p : in.primitives())
        if (cubicSegments(p) > 0) return true;
    return false;
}

namespace {

// Of a geometry with indexed primitives, `indexedToo` says whether its indexed curves are flattened as well.
Geometry flatten(const Geometry& in, float tolerance, bool indexedToo) {
    const float* x = in.x();
    const float* y = in.y();
    tolerance = std::max(tolerance, 1e-4f);

    struct At {
        float x = 0.0f, y = 0.0f;
        bool curve = false;   // false for anchors and the points of a polyline primitive, which keep their position
    };
    std::vector<PointSample> samples;
    std::vector<At> at;
    std::vector<Primitive> prims;
    std::vector<uint32_t> srcPrim;
    std::vector<uint32_t> vertices;
    std::vector<uint32_t> remap;
    if (in.hasVertices()) {   // what is not flattened keeps its points, each once
        std::vector<char> kept(in.pointCount(), 0);
        for (const Primitive& p : in.primitives()) {
            if (cubicSegments(p) > 0 && (indexedToo || !p.indexed)) continue;
            for (const uint32_t i : in.primPoints(p)) kept[i] = 1;
        }
        remap.assign(in.pointCount(), 0);
        for (uint32_t i = 0; i < in.pointCount(); ++i) {
            if (!kept[i]) continue;
            remap[i] = static_cast<uint32_t>(samples.size());
            samples.push_back({i, i, 0.0f});
        }
        at.resize(samples.size());
    }

    for (uint32_t pi = 0; pi < in.primitiveCount(); ++pi) {
        const Primitive& p = in.primitives()[pi];
        srcPrim.push_back(pi);
        const PrimPoints points = in.primPoints(p);
        const uint32_t segments = cubicSegments(p);
        if (p.indexed && (segments == 0 || !indexedToo)) {
            prims.push_back({static_cast<uint32_t>(vertices.size()), points.size(), p.closed, p.kind, true});
            for (const uint32_t i : points) vertices.push_back(remap[i]);
            continue;
        }
        if (segments == 0 && in.hasVertices()) {
            prims.push_back({points.empty() ? 0 : remap[points.front()], points.size(), p.closed});
            continue;
        }
        if (segments == 0) {
            copyPoints(points, p.closed, samples, prims);
            prims.back().kind = PrimKind::polyline;
            at.resize(samples.size());
            continue;
        }
        const uint32_t start = static_cast<uint32_t>(samples.size());
        for (uint32_t s = 0; s < segments; ++s) {
            const uint32_t i0 = points[3 * s], i1 = points[3 * s + 1], i2 = points[3 * s + 2], i3 = points[(3 * s + 3) % points.size()];
            // |B''| <= 6 * dd, and a chord of n pieces is off by at most |B''| / (8 n^2)
            const float dd = std::max(std::hypot(x[i0] - 2 * x[i1] + x[i2], y[i0] - 2 * y[i1] + y[i2]),
                                      std::hypot(x[i1] - 2 * x[i2] + x[i3], y[i1] - 2 * y[i2] + y[i3]));
            const int n = std::clamp(static_cast<int>(std::ceil(std::sqrt(0.75f * dd / tolerance))), 1, 64);
            for (int k = 0; k < n; ++k) {
                const float t = static_cast<float>(k) / static_cast<float>(n);
                const float u = 1.0f - t;
                const float b0 = u * u * u, b1 = 3 * u * u * t, b2 = 3 * u * t * t, b3 = t * t * t;
                samples.push_back({i0, i3, t});
                at.push_back({b0 * x[i0] + b1 * x[i1] + b2 * x[i2] + b3 * x[i3], b0 * y[i0] + b1 * y[i1] + b2 * y[i2] + b3 * y[i3], true});
            }
        }
        if (!p.closed) {
            samples.push_back({points.back(), points.back(), 0.0f});
            at.emplace_back();
        }
        prims.push_back({start, static_cast<uint32_t>(samples.size()) - start, p.closed, PrimKind::polyline});
    }

    Geometry out = gatherPoints(in, samples);
    float* ox = out.x();
    float* oy = out.y();
    for (size_t i = 0; i < samples.size(); ++i) {
        if (!at[i].curve) continue;
        ox[i] = at[i].x;
        oy[i] = at[i].y;
    }
    if (!vertices.empty()) out.setVertices(std::move(vertices));
    for (const Primitive& p : prims) out.addPrimitive(p);
    transferPrimAttribs(in, out, srcPrim);
    return out;
}

bool hasPlainCurves(const Geometry& in) {
    for (const Primitive& p : in.primitives())
        if (!p.indexed && cubicSegments(p) > 0) return true;
    return false;
}

}  // namespace

Geometry flattenCurves(const Geometry& in, float tolerance) { return hasCurves(in) ? flatten(in, tolerance, true) : in; }

Geometry resamplePolylines(const Geometry& source, size_t count, float spacing) {
    Geometry lines;
    const Geometry& in = withoutPaintMeshes(source, lines);
    refuseMeshes(in, "resample");
    if (hasCurves(in)) return resamplePolylines(flattenCurves(in), count, spacing);
    const float* x = in.x();
    const float* y = in.y();
    std::vector<PointSample> samples;
    std::vector<Primitive> prims;
    std::vector<uint32_t> srcPrim;

    for (uint32_t pi = 0; pi < in.primitiveCount(); ++pi) {
        const Primitive& p = in.primitives()[pi];
        srcPrim.push_back(pi);
        const PrimPoints points = in.primPoints(p);
        if (points.size() < 2) {
            copyPoints(points, p.closed, samples, prims);
            continue;
        }
        const uint32_t segments = p.closed ? points.size() : points.size() - 1;
        std::vector<float> cumulative(segments + 1, 0.0f);
        for (uint32_t s = 0; s < segments; ++s)
            cumulative[s + 1] = cumulative[s] + distance(x, y, points[s], points[(s + 1) % points.size()]);
        const float total = cumulative.back();

        size_t n = count;
        if (spacing > 0.0f) n = static_cast<size_t>(std::ceil(total / spacing)) + (p.closed ? 0 : 1);
        n = std::max<size_t>(n, p.closed ? 3 : 2);
        const float step = total / static_cast<float>(p.closed ? n : n - 1);

        const uint32_t start = static_cast<uint32_t>(samples.size());
        uint32_t s = 0;
        for (size_t i = 0; i < n; ++i) {
            const float d = (!p.closed && i + 1 == n) ? total : static_cast<float>(i) * step;
            while (s + 1 < segments && cumulative[s + 1] < d) ++s;
            const float len = cumulative[s + 1] - cumulative[s];
            const float t = len > 0.0f ? std::clamp((d - cumulative[s]) / len, 0.0f, 1.0f) : 0.0f;
            samples.push_back({points[s], points[(s + 1) % points.size()], t});
        }
        prims.push_back({start, static_cast<uint32_t>(n), p.closed});
    }
    return finish(in, samples, prims, srcPrim);
}

namespace {

Geometry subdivideOnce(const Geometry& in) {
    std::vector<PointSample> samples;
    std::vector<Primitive> prims;
    std::vector<uint32_t> srcPrim;

    for (uint32_t pi = 0; pi < in.primitiveCount(); ++pi) {
        const Primitive& p = in.primitives()[pi];
        srcPrim.push_back(pi);
        const PrimPoints points = in.primPoints(p);
        if (points.size() < 2) {
            copyPoints(points, p.closed, samples, prims);
            continue;
        }
        const uint32_t start = static_cast<uint32_t>(samples.size());
        const uint32_t segments = p.closed ? points.size() : points.size() - 1;
        if (!p.closed) samples.push_back({points.front(), points.front(), 0.0f});
        for (uint32_t s = 0; s < segments; ++s) {
            const uint32_t a = points[s];
            const uint32_t b = points[(s + 1) % points.size()];
            const bool first = !p.closed && s == 0;
            const bool last = !p.closed && s + 1 == segments;
            if (!first) samples.push_back({a, b, 0.25f});
            if (!last) samples.push_back({a, b, 0.75f});
        }
        if (!p.closed) samples.push_back({points.back(), points.back(), 0.0f});
        prims.push_back({start, static_cast<uint32_t>(samples.size()) - start, p.closed});
    }
    return finish(in, samples, prims, srcPrim);
}

}  // namespace

Geometry subdividePolylines(const Geometry& source, int iterations) {
    Geometry lines;
    const Geometry& in = withoutPaintMeshes(source, lines);
    refuseMeshes(in, "subdivide");
    if (hasCurves(in)) return subdividePolylines(flattenCurves(in), iterations);
    if (iterations <= 0) return in;
    Geometry current = subdivideOnce(in);
    for (int i = 1; i < iterations; ++i) current = subdivideOnce(current);
    return current;
}

Geometry copyToPoints(const Geometry& source, const Geometry& targets, float scale, float angle) {
    const size_t srcCount = source.pointCount();
    const size_t targetCount = targets.pointCount();

    std::vector<PointSample> samples;
    samples.reserve(srcCount * targetCount);
    for (size_t t = 0; t < targetCount; ++t)
        for (uint32_t i = 0; i < srcCount; ++i) samples.push_back({i, i, 0.0f});

    Geometry out = gatherPoints(source, samples);
    std::vector<uint32_t> srcPrim, vertices;
    std::vector<Primitive> prims;
    prims.reserve(source.primitiveCount() * targetCount);
    srcPrim.reserve(source.primitiveCount() * targetCount);
    vertices.reserve(source.vertices().size() * targetCount);
    for (size_t t = 0; t < targetCount; ++t) {
        const uint32_t base = static_cast<uint32_t>(t * srcCount);
        for (uint32_t pi = 0; pi < source.primitiveCount(); ++pi) {
            const Primitive& p = source.primitives()[pi];
            const PrimPoints points = source.primPoints(p);
            const uint32_t start = p.indexed ? static_cast<uint32_t>(vertices.size()) : points.empty() ? 0 : points.front() + base;
            prims.push_back({start, points.size(), p.closed, p.kind, p.indexed});
            srcPrim.push_back(pi);
            if (!p.indexed) continue;
            for (const uint32_t i : points) vertices.push_back(i + base);
        }
    }
    if (!vertices.empty()) out.setVertices(std::move(vertices));
    for (const Primitive& p : prims) out.addPrimitive(p);
    transferPrimAttribs(source, out, srcPrim);
    if (source.hasShapeKeys()) {
        // Each copy is its own shape; without a copy number adjacent copies of one shape would merge into one.
        for (size_t i = 0; i < srcPrim.size(); ++i) {
            const std::string& key = source.shapeKey(srcPrim[i]);
            if (!key.empty()) out.setShapeKey(i, key + "@" + std::to_string(i / std::max<size_t>(source.primitiveCount(), 1)));
        }
    }

    const AttribArray* scaleAttr = targets.findAttrib(AttribClass::point, "scale");
    const AttribArray* angleAttr = targets.findAttrib(AttribClass::point, "angle");
    int32_t* pointIndex = out.attrib(AttribClass::point, "copyIndex", AttribType::int32).ints().data();
    float* ox = out.x();
    float* oy = out.y();
    const float* tx = targets.x();
    const float* ty = targets.y();
    for (size_t t = 0; t < targetCount; ++t) {
        const float s = scale * (scaleAttr ? scaleAttr->at(t) : 1.0f);
        const float a = angle + (angleAttr ? angleAttr->at(t) : 0.0f);
        const float c = std::cos(a);
        const float sn = std::sin(a);
        for (size_t i = 0; i < srcCount; ++i) {
            const size_t k = t * srcCount + i;
            const float px = ox[k];
            const float py = oy[k];
            ox[k] = s * (px * c - py * sn) + tx[t];
            oy[k] = s * (px * sn + py * c) + ty[t];
            pointIndex[k] = static_cast<int32_t>(t);
        }
    }
    int32_t* primIndex = out.attrib(AttribClass::primitive, "copyIndex", AttribType::int32).ints().data();
    for (size_t i = 0; i < srcPrim.size(); ++i) primIndex[i] = static_cast<int32_t>(i / std::max<size_t>(source.primitiveCount(), 1));
    return out;
}

namespace {

struct Linear {
    float a = 1, b = 0, c = 0, d = 1;  // [a b; c d]
    Linear then(const Linear& o) const { return {o.a * a + o.b * c, o.a * b + o.b * d, o.c * a + o.d * c, o.c * b + o.d * d}; }
};

void turnVectors(Geometry& g, AttribClass cls, const std::string& xName, const std::string& yName, const Linear& m) {
    const AttribArray* ax = g.findAttrib(cls, xName);
    const AttribArray* ay = g.findAttrib(cls, yName);
    if (ax == nullptr || ay == nullptr || ax->type() != AttribType::float32 || ay->type() != AttribType::float32) return;
    float* vx = g.attrib(cls, xName).floats().data();
    float* vy = g.attrib(cls, yName).floats().data();
    for (size_t i = 0; i < g.count(cls); ++i) {
        const float px = vx[i], py = vy[i];
        vx[i] = m.a * px + m.b * py;
        vy[i] = m.c * px + m.d * py;
    }
}

}  // namespace

Geometry symmetry(const Geometry& in, const SymmetryOptions& o, ThreadPool* pool) {
    const int folds = std::clamp(o.folds, 1, 64);
    constexpr float degrees = 3.14159265358979f / 180.0f;
    const float theta = o.angle * degrees;
    const Linear reflect{std::cos(2 * theta), std::sin(2 * theta), std::sin(2 * theta), -std::cos(2 * theta)};

    std::vector<Linear> copies;
    const auto turn = [&](int k) {
        const float phi = 2.0f * 3.14159265358979f * static_cast<float>(k) / static_cast<float>(folds);
        return Linear{std::cos(phi), -std::sin(phi), std::sin(phi), std::cos(phi)};
    };
    if (o.mode == SymmetryMode::mirror) {
        if (o.keepOriginal) copies.push_back({});
        copies.push_back(reflect);
    } else {
        for (int k = 0; k < folds; ++k) {
            if (k > 0 || o.keepOriginal) copies.push_back(turn(k));
            if (o.mode == SymmetryMode::kaleidoscope) copies.push_back(reflect.then(turn(k)));
        }
    }
    if (copies.empty()) return Geometry();

    std::vector<std::pair<std::string, std::string>> pairs = {{"vx", "vy"}};
    for (const std::string& name : o.vectors) pairs.push_back({name + ".x", name + ".y"});

    // The flattened input is shared by every copy; each copy detaches only the arrays it changes.
    std::vector<Geometry> made;
    made.reserve(copies.size());
    for (const Linear& m : copies) {
        Geometry g = in;
        if (g.hasShapeKeys()) {
            const std::string suffix = "@" + std::to_string(made.size());
            for (size_t i = 0; i < g.primitiveCount(); ++i) {
                const std::string key = g.shapeKey(i);
                if (!key.empty()) g.setShapeKey(i, key + suffix);
            }
        }
        if (g.pointCount() > 0) {
            float* x = g.x();
            float* y = g.y();
            for (size_t i = 0; i < g.pointCount(); ++i) {
                const float px = x[i] - o.originX, py = y[i] - o.originY;
                x[i] = o.originX + m.a * px + m.b * py;
                y[i] = o.originY + m.c * px + m.d * py;
            }
        }
        for (AttribClass cls : {AttribClass::point, AttribClass::primitive})
            for (const auto& [xn, yn] : pairs) turnVectors(g, cls, xn, yn, m);
        made.push_back(std::move(g));
    }
    std::vector<const Geometry*> parts;
    for (const Geometry& g : made) parts.push_back(&g);
    return Geometry::concat(parts, pool);
}

namespace {

// The cells, segments or points of an indexed primitive that are left, as the point lists of the primitives they make.
std::vector<std::vector<uint32_t>> survivorsOf(const Geometry& in, const Primitive& p, const std::vector<char>& keep, bool& closed) {
    const PrimPoints points = in.primPoints(p);
    const auto left = [&](uint32_t i) { return keep[points[i % points.size()]] != 0; };
    closed = p.closed;
    std::vector<std::vector<uint32_t>> out(1);
    if (const uint32_t cell = cellPoints(p.kind); cell != 0) {
        for (uint32_t c = 0; c < points.size(); c += cell) {
            bool whole = true;
            for (uint32_t i = 0; i < cell; ++i) whole = whole && left(c + i);
            for (uint32_t i = 0; whole && i < cell; ++i) out[0].push_back(points[c + i]);
        }
        return out;
    }
    bool all = true;
    for (uint32_t i = 0; i < points.size(); ++i) all = all && left(i);
    if (all || p.kind == PrimKind::polyline) {
        closed = p.closed && all;
        for (uint32_t i = 0; i < points.size(); ++i)
            if (left(i)) out[0].push_back(points[i]);
        return out;
    }
    closed = false;
    const uint32_t segments = cubicSegments(p);
    const auto whole = [&](uint32_t s) { return left(3 * s) && left(3 * s + 1) && left(3 * s + 2) && left(3 * s + 3); };
    uint32_t first = 0;   // of a closed one, the segment after a gap, so that no run is cut where the curve starts
    while (p.closed && first < segments && whole(first)) ++first;
    for (uint32_t k = 0; k < segments; ++k) {
        const uint32_t s = (first + k) % segments;
        if (!whole(s)) {
            if (!out.back().empty()) out.emplace_back();
            continue;
        }
        for (uint32_t i = out.back().empty() ? 0 : 1; i < 4; ++i) out.back().push_back(points[(3 * s + i) % points.size()]);
    }
    return out;
}

}  // namespace

Geometry removePoints(const Geometry& in, const std::vector<char>& keepPoint, const std::vector<char>& keepPrim) {
    const size_t n = in.pointCount();
    std::vector<uint32_t> remap(n, 0);
    std::vector<PointSample> samples;
    for (uint32_t i = 0; i < n; ++i) {
        if (!keepPoint[i]) continue;
        remap[i] = static_cast<uint32_t>(samples.size());
        samples.push_back({i, i, 0.0f});
    }

    Geometry out = gatherPoints(in, samples);
    std::vector<uint32_t> srcPrim;
    for (uint32_t pi = 0; pi < in.primitiveCount(); ++pi) {
        if (!keepPrim[pi]) continue;
        const Primitive& p = in.primitives()[pi];
        if (p.indexed) {
            bool closed = false;
            for (std::vector<uint32_t>& points : survivorsOf(in, p, keepPoint, closed)) {
                if (points.empty()) continue;
                for (uint32_t& i : points) i = remap[i];
                out.addIndexedPrimitive(p.kind, points, closed);
                srcPrim.push_back(pi);
            }
            continue;
        }
        const PrimPoints points = in.primPoints(p);
        uint32_t survivors = 0, first = 0;
        for (const uint32_t i : points) {
            if (!keepPoint[i]) continue;
            if (survivors++ == 0) first = remap[i];
        }
        if (survivors == 0) continue;
        out.addPrimitive({first, survivors, p.closed && survivors == points.size()});
        srcPrim.push_back(pi);
    }
    transferPrimAttribs(in, out, srcPrim);
    return out;
}

Geometry blast(const Geometry& in, AttribClass cls, const std::string& group, bool keepGroup) {
    if (hasPlainCurves(in)) return blast(flatten(in, 0.25f, false), cls, group, keepGroup);
    const size_t n = in.pointCount();
    std::vector<char> keepPoint(n, 1);
    std::vector<char> keepPrim(in.primitiveCount(), 1);

    if (cls == AttribClass::point) {
        for (size_t i = 0; i < n; ++i) keepPoint[i] = in.inGroup(AttribClass::point, group, i) == keepGroup;
    } else {
        for (size_t pi = 0; pi < in.primitiveCount(); ++pi) {
            keepPrim[pi] = in.inGroup(AttribClass::primitive, group, pi) == keepGroup;
            if (keepPrim[pi]) continue;
            for (const uint32_t i : in.primPoints(in.primitives()[pi])) keepPoint[i] = 0;
        }
        // A point stays while a primitive that stays names it.
        for (size_t pi = 0; in.hasVertices() && pi < in.primitiveCount(); ++pi) {
            if (!keepPrim[pi]) continue;
            for (const uint32_t i : in.primPoints(in.primitives()[pi])) keepPoint[i] = 1;
        }
    }
    return removePoints(in, keepPoint, keepPrim);
}

Geometry extractPrimitives(const Geometry& in, const std::vector<uint32_t>& prims) {
    constexpr uint32_t none = ~0u;
    std::vector<PointSample> samples;
    std::vector<Primitive> made;
    std::vector<uint32_t> vertices;
    std::vector<uint32_t> remap(in.hasVertices() ? in.pointCount() : 0, none);   // of the points indexed primitives name, which stay shared
    for (uint32_t pi : prims) {
        const Primitive& p = in.primitives()[pi];
        const PrimPoints points = in.primPoints(p);
        made.push_back({static_cast<uint32_t>(p.indexed ? vertices.size() : samples.size()), points.size(), p.closed, p.kind, p.indexed});
        if (p.indexed) {
            for (const uint32_t i : points) {
                if (remap[i] == none) {
                    remap[i] = static_cast<uint32_t>(samples.size());
                    samples.push_back({i, i, 0.0f});
                }
                vertices.push_back(remap[i]);
            }
        } else {
            for (const uint32_t i : points) samples.push_back({i, i, 0.0f});
        }
    }
    Geometry out = gatherPoints(in, samples);
    if (!vertices.empty()) out.setVertices(std::move(vertices));
    for (const Primitive& p : made) out.addPrimitive(p);
    transferPrimAttribs(in, out, prims);
    return out;
}

Geometry extractPoints(const Geometry& in, const std::vector<uint32_t>& points) {
    std::vector<PointSample> samples;
    samples.reserve(points.size());
    for (uint32_t i : points) samples.push_back({i, i, 0.0f});
    return gatherPoints(in, samples);
}

}  // namespace jitnodes
