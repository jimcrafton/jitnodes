#include <algorithm>
#include <cmath>
#include <memory>
#include <set>
#include <stdexcept>

#include "jitnodes/geo/shapePaths.h"
#include "jitnodes/geo/topology.h"
#include "jitnodes/graph/network.h"

namespace jitnodes {

namespace {

AttribClass classFromString(const std::string& s) {
    if (s == "point") return AttribClass::point;
    if (s == "primitive") return AttribClass::primitive;
    throw std::runtime_error("attribute class must be 'point' or 'primitive', got '" + s + "'");
}

// Comma separated, spaces around an item dropped, empty items skipped.
std::vector<std::string> splitList(const std::string& list) {
    std::vector<std::string> items;
    for (size_t start = 0; start <= list.size();) {
        size_t end = list.find(',', start);
        if (end == std::string::npos) {
            end = list.size();
        }
        size_t from = start;
        size_t to = end;
        while (from < to && list[from] == ' ') {
            ++from;
        }
        while (to > from && list[to - 1] == ' ') {
            --to;
        }
        if (to > from) {
            items.push_back(list.substr(from, to - from));
        }
        start = end + 1;
    }
    return items;
}

class CircleNode : public Node {
public:
    CircleNode() : Node("circle", 0) {
        declareFloat("count", 32.0f);
        declareFloat("radius", 1.0f);
        declareFloat("cx", 0.0f);
        declareFloat("cy", 0.0f);
        for (const char* length : {"radius", "cx", "cy"}) {
            tagParam(length, "quantity:length");
        }
    }

    GeometryHandle cook(CookContext& ctx, const std::vector<GeometryHandle>&) override {
        auto geo = std::make_shared<Geometry>();
        const size_t n = static_cast<size_t>(std::max(getFloat("count"), 0.0f));
        geo->resizePoints(n);
        float* x = geo->x();
        float* y = geo->y();
        for (size_t i = 0; i < n; ++i) {
            const float a = 6.28318530718f * static_cast<float>(i) / static_cast<float>(n);
            x[i] = getFloat("cx") + getFloat("radius") * std::cos(a);
            y[i] = getFloat("cy") + getFloat("radius") * std::sin(a);
        }
        if (n) geo->addShapePrimitive({0, static_cast<uint32_t>(n), true}, ctx.shapeKey());
        return geo;
    }
};

// The closed cubic generators (rect, ellipse, polygon, star): one closed cubic path each, as the shape the cook makes.
class ShapePathNode : public Node {
public:
    using Node::Node;

    GeometryHandle cook(CookContext& ctx, const std::vector<GeometryHandle>&) override {
        const CubicPath path = makePath();
        auto geo = std::make_shared<Geometry>();
        const size_t n = path.x.size();
        geo->resizePoints(n);
        std::copy(path.x.begin(), path.x.end(), geo->x());
        std::copy(path.y.begin(), path.y.end(), geo->y());
        if (n) {
            Primitive prim;
            prim.count = static_cast<uint32_t>(n);
            prim.closed = true;
            prim.kind = PrimKind::cubic;
            geo->addShapePrimitive(prim, ctx.shapeKey());
        }
        return geo;
    }

    bool floatMinimum(const std::string& name, float& value) const override {
        if (counts_.count(name) != 0) {
            value = 3.0f;
            return true;
        }
        if (sizes_.count(name) != 0) {
            value = 0.0f;
            return true;
        }
        return Node::floatMinimum(name, value);
    }

    bool floatMaximum(const std::string& name, float& value) const override {
        if (counts_.count(name) != 0) {
            value = 64.0f;
            return true;
        }
        return Node::floatMaximum(name, value);
    }

protected:
    virtual CubicPath makePath() const = 0;

    void declare(std::initializer_list<std::pair<const char*, float>> lengths, std::initializer_list<const char*> sizes) {
        for (const auto& [name, value] : lengths) {
            declareFloat(name, value);
            tagParam(name, "quantity:length");
        }
        sizes_.insert(sizes.begin(), sizes.end());
        declareFloat("rotation", 0.0f);
        tagParam("rotation", "quantity:angle");
    }
    void declareCount(const char* name, float value) {
        declareFloat(name, value);
        counts_.insert(name);
    }
    int count(const char* name) const { return static_cast<int>(std::lround(getFloat(name))); }

private:
    std::set<std::string> sizes_;
    std::set<std::string> counts_;
};

class RectNode : public ShapePathNode {
public:
    RectNode() : ShapePathNode("rect", 0) {
        declare({{"x", 0.0f}, {"y", 0.0f}, {"width", 100.0f}, {"height", 100.0f}, {"radius", 0.0f}}, {"radius"});
    }

protected:
    CubicPath makePath() const override {
        return rectPath(getFloat("x"), getFloat("y"), getFloat("width"), getFloat("height"), getFloat("radius"), getFloat("rotation"));
    }
};

class EllipseNode : public ShapePathNode {
public:
    EllipseNode() : ShapePathNode("ellipse", 0) { declare({{"cx", 0.0f}, {"cy", 0.0f}, {"rx", 50.0f}, {"ry", 50.0f}}, {"rx", "ry"}); }

protected:
    CubicPath makePath() const override { return ellipsePath(getFloat("cx"), getFloat("cy"), getFloat("rx"), getFloat("ry"), getFloat("rotation")); }
};

class PolygonNode : public ShapePathNode {
public:
    PolygonNode() : ShapePathNode("polygon", 0) {
        declare({{"cx", 0.0f}, {"cy", 0.0f}, {"radius", 50.0f}, {"cornerRadius", 0.0f}}, {"radius", "cornerRadius"});
        declareCount("sides", 6.0f);
    }

protected:
    CubicPath makePath() const override {
        return polygonPath(getFloat("cx"), getFloat("cy"), getFloat("radius"), count("sides"), getFloat("rotation"), getFloat("cornerRadius"));
    }
};

class StarNode : public ShapePathNode {
public:
    StarNode() : ShapePathNode("star", 0) {
        declare({{"cx", 0.0f}, {"cy", 0.0f}, {"outer", 50.0f}, {"inner", 25.0f}, {"cornerRadius", 0.0f}}, {"outer", "inner", "cornerRadius"});
        declareCount("points", 5.0f);
    }

protected:
    CubicPath makePath() const override {
        return starPath(getFloat("cx"), getFloat("cy"), getFloat("outer"), getFloat("inner"), count("points"), getFloat("rotation"),
                        getFloat("cornerRadius"));
    }
};

class ResampleNode : public Node {
public:
    ResampleNode() : Node("resample", 1) {
        declareFloat("count", 16.0f);
        declareFloat("spacing", 0.0f);
    }

    GeometryHandle cook(CookContext&, const std::vector<GeometryHandle>& in) override {
        return std::make_shared<Geometry>(
            resamplePolylines(*in[0], static_cast<size_t>(std::max(getFloat("count"), 0.0f)), getFloat("spacing")));
    }
};

class SubdivideNode : public Node {
public:
    SubdivideNode() : Node("subdivide", 1) { declareFloat("iterations", 1.0f); }

    GeometryHandle cook(CookContext&, const std::vector<GeometryHandle>& in) override {
        const int iterations = std::clamp(static_cast<int>(getFloat("iterations")), 0, 10);
        return std::make_shared<Geometry>(subdividePolylines(*in[0], iterations));
    }
};

class FlattenNode : public Node {
public:
    FlattenNode() : Node("flatten", 1) { declareFloat("tolerance", 0.25f); }

    GeometryHandle cook(CookContext&, const std::vector<GeometryHandle>& in) override {
        return std::make_shared<Geometry>(flattenCurves(*in[0], getFloat("tolerance")));
    }
};

class CopyToPointsNode : public Node {
public:
    CopyToPointsNode() : Node("copyToPoints", 2) {
        declareFloat("scale", 1.0f);
        declareFloat("angle", 0.0f);
    }

    GeometryHandle cook(CookContext&, const std::vector<GeometryHandle>& in) override {
        return std::make_shared<Geometry>(copyToPoints(*in[0], *in[1], getFloat("scale"), getFloat("angle")));
    }
};

class BlastNode : public Node {
public:
    BlastNode() : Node("blast", 1) {
        declareString("group", "");
        declareString("class", "point");
        declareFloat("keepGroup", 0.0f);
    }

    GeometryHandle cook(CookContext&, const std::vector<GeometryHandle>& in) override {
        return std::make_shared<Geometry>(
            blast(*in[0], classFromString(getString("class")), getString("group"), getFloat("keepGroup") != 0.0f));
    }
};

class MirrorNode : public Node {
public:
    MirrorNode() : Node("mirror", 1) {
        declareString("mode", "mirror");
        declareFloat("originX", 0.0f);
        declareFloat("originY", 0.0f);
        declareFloat("angle", 90.0f);
        declareFloat("folds", 2.0f);
        declareFloat("keepOriginal", 1.0f);
        declareString("vectors", "");
    }

    GeometryHandle cook(CookContext& ctx, const std::vector<GeometryHandle>& in) override {
        SymmetryOptions o;
        const std::string& mode = getString("mode");
        if (mode == "mirror") o.mode = SymmetryMode::mirror;
        else if (mode == "rotate") o.mode = SymmetryMode::rotate;
        else if (mode == "kaleidoscope") o.mode = SymmetryMode::kaleidoscope;
        else throw std::runtime_error("mirror: mode must be 'mirror', 'rotate' or 'kaleidoscope', got '" + mode + "'");
        o.originX = getFloat("originX");
        o.originY = getFloat("originY");
        o.angle = getFloat("angle");
        o.folds = static_cast<int>(std::clamp(getFloat("folds"), 1.0f, 64.0f));
        o.keepOriginal = getFloat("keepOriginal") != 0.0f;
        o.vectors = splitList(getString("vectors"));
        return std::make_shared<Geometry>(symmetry(*in[0], o, ctx.pool));
    }
};

// The first rig node: moves, turns and scales only the shapes a binding names, leaving every other shape and every key as it was. Several
// bindings are separated by commas. The turn and scale happen around the pivot (the centre of the bound shapes, or a given point), then the move.
class ShapeTransformNode : public Node {
public:
    ShapeTransformNode() : Node("shapeTransform", 1) {
        declareString("bind", "");
        declareFloat("tx", 0.0f);
        declareFloat("ty", 0.0f);
        declareFloat("angle", 0.0f);
        declareFloat("scaleX", 1.0f);
        declareFloat("scaleY", 1.0f);
        declareString("pivot", "centre");
        declareFloat("pivotX", 0.0f);
        declareFloat("pivotY", 0.0f);
    }

    GeometryHandle cook(CookContext&, const std::vector<GeometryHandle>& in) override {
        const std::string& pivotMode = getString("pivot");
        if (pivotMode != "centre" && pivotMode != "point") {
            throw std::runtime_error("shapeTransform: pivot must be 'centre' or 'point', got '" + pivotMode + "'");
        }
        auto geo = std::make_shared<Geometry>(*in[0]);
        const std::vector<std::string> bindings = splitList(getString("bind"));
        if (bindings.empty() || geo->pointCount() == 0) {
            return geo;
        }

        std::vector<char> bound(geo->pointCount(), 0);
        bool any = false;
        for (const ShapeRange& shape : geo->shapes()) {
            const bool matches = std::any_of(bindings.begin(), bindings.end(), [&](const std::string& b) { return shapeKeyMatches(shape.key, b); });
            if (!matches) {
                continue;
            }
            for (uint32_t p = shape.first; p < shape.first + shape.count; ++p) {
                const Primitive& prim = geo->primitives()[p];
                std::fill(bound.begin() + prim.start, bound.begin() + prim.start + prim.count, char(1));
                any = true;
            }
        }
        if (!any) {
            return geo;
        }

        float* x = geo->x();
        float* y = geo->y();
        float px = getFloat("pivotX"), py = getFloat("pivotY");
        if (pivotMode == "centre") {
            float minX = 0, maxX = 0, minY = 0, maxY = 0;
            bool first = true;
            for (size_t i = 0; i < bound.size(); ++i) {
                if (!bound[i]) {
                    continue;
                }
                minX = first ? x[i] : std::min(minX, x[i]);
                maxX = first ? x[i] : std::max(maxX, x[i]);
                minY = first ? y[i] : std::min(minY, y[i]);
                maxY = first ? y[i] : std::max(maxY, y[i]);
                first = false;
            }
            px = 0.5f * (minX + maxX);
            py = 0.5f * (minY + maxY);
        }
        const float a = getFloat("angle") * 0.01745329252f;
        const float c = std::cos(a), s = std::sin(a);
        const float sx = getFloat("scaleX"), sy = getFloat("scaleY"), tx = getFloat("tx"), ty = getFloat("ty");
        for (size_t i = 0; i < bound.size(); ++i) {
            if (!bound[i]) {
                continue;
            }
            const float dx = (x[i] - px) * sx, dy = (y[i] - py) * sy;
            x[i] = px + c * dx - s * dy + tx;
            y[i] = py + s * dx + c * dy + ty;
        }
        return geo;
    }
};

template <class T>
void add(const char* typeName, const char* description) {
    NodeRegistry::instance().registerType(typeName, [] { return std::make_unique<T>(); }, description);
}

}  // namespace

void registerTopologyNodes() {
    add<CircleNode>("circle", "Polygon circle of N points");
    add<RectNode>("rect", "Rectangle: position, size, corner radius, rotation");
    add<EllipseNode>("ellipse", "Ellipse of cubic curves: centre, radii, rotation");
    add<PolygonNode>("polygon", "Regular polygon: sides, radius, corner radius");
    add<StarNode>("star", "Star: points, outer and inner radius, corner radius");
    add<ResampleNode>("resample", "Even point spacing along curves, by count or spacing");
    add<SubdivideNode>("subdivide", "Add points between existing points, over several iterations");
    add<FlattenNode>("flatten", "Turn cubic curves into polylines within a tolerance");
    add<CopyToPointsNode>("copyToPoints", "Copy the first input onto every point of the second");
    add<BlastNode>("blast", "Delete the points or primitives of a group, or keep only them");
    add<MirrorNode>("mirror", "Mirror, rotate or kaleidoscope copies about a point");
    add<ShapeTransformNode>("shapeTransform", "Move, rotate and scale only the shapes a binding names");
}

}  // namespace jitnodes
