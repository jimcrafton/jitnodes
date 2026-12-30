#include <algorithm>
#include <chrono>
#include <cmath>
#include <memory>
#include <set>
#include <stdexcept>

#include "jitnodes/graph/network.h"
#include "jitnodes/jit/exprParser.h"
#include "nodeUtil.h"

namespace jitnodes {

namespace {

AttribClass parseAttribClass(const std::string& s) {
    if (s == "point") return AttribClass::point;
    if (s == "primitive") return AttribClass::primitive;
    throw std::runtime_error("attribute class must be 'point' or 'primitive', got '" + s + "'");
}

class LineNode : public Node {
public:
    LineNode() : Node("line", 0) {
        declareFloat("x1", 0.0f);
        declareFloat("y1", 0.0f);
        declareFloat("x2", 10.0f);
        declareFloat("y2", 0.0f);
        for (const char* length : {"x1", "y1", "x2", "y2"}) {
            tagParam(length, "quantity:length");
        }
        declareFloat("count", 2.0f);
    }

    bool floatMinimum(const std::string& name, float& value) const override {
        if (name == "count") {
            value = 2.0f;
            return true;
        }
        return Node::floatMinimum(name, value);
    }

    GeometryHandle cook(CookContext& ctx, const std::vector<GeometryHandle>&) override {
        auto geo = std::make_shared<Geometry>();
        const size_t n = static_cast<size_t>(std::max(getFloat("count"), 2.0f));
        geo->resizePoints(n);
        const float x1 = getFloat("x1"), y1 = getFloat("y1"), x2 = getFloat("x2"), y2 = getFloat("y2");
        float* x = geo->x();
        float* y = geo->y();
        for (size_t i = 0; i < n; ++i) {
            const float t = static_cast<float>(i) / static_cast<float>(n - 1);
            x[i] = x1 + (x2 - x1) * t;
            y[i] = y1 + (y2 - y1) * t;
        }
        geo->addShapePrimitive({0, static_cast<uint32_t>(n), false}, ctx.shapeKey());
        return geo;
    }
};

class KernelNode : public Node {
public:
    KernelNode(const char* typeName) : Node(typeName, 1) {}

    bool isPointwise() const override { return true; }

    GeometryHandle cook(CookContext& ctx, const std::vector<GeometryHandle>& in) override {
        PointKernel kernel;
        pointKernel(kernel);
        auto geo = std::make_shared<Geometry>(*in[0]);
        const AttribClass cls = attribClass();
        const auto compileStart = std::chrono::steady_clock::now();
        auto compiled = ctx.compiler.compileFor(kernel.spec, *geo, cls);
        const auto runStart = std::chrono::steady_clock::now();
        resolveStringParams(kernel.spec, *geo, cls, kernel.params);
        compiled->run(*geo, kernel.params, cls, ctx.pool);
        if (ctx.timings) {
            const auto runEnd = std::chrono::steady_clock::now();
            ctx.timings->compileMs += std::chrono::duration<double, std::milli>(runStart - compileStart).count();
            ctx.timings->kernelMs += std::chrono::duration<double, std::milli>(runEnd - runStart).count();
        }
        return geo;
    }
};

class TransformNode : public KernelNode {
public:
    TransformNode() : KernelNode("transform") { declareTransformParams(); }

    // Degrees. The pivot stays where it is: p + t + R Sk S (v - p), then the offset.
    bool pointKernel(PointKernel& out) override {
        static const KernelSpec spec =
            parseWrangle("_nx = a * x + c * y + e; _ny = b * x + d * y + f; x = _nx; y = _ny;", {"a", "b", "c", "d", "e", "f"});
        const Matrix2D m = transformParamsMatrix(*this).then(offset_);
        out.spec = spec;
        out.params = {float(m.a), float(m.b), float(m.c), float(m.d), float(m.e), float(m.f)};
        return true;
    }

    bool hasTransformOffset() const override { return true; }
    Matrix2D transformOffset() const override { return offset_; }
    void setTransformOffset(const Matrix2D& offset) override {
        const Matrix2D kept = floatPrecision(offset);
        if (kept == offset_) {
            return;
        }
        offset_ = kept;
        cookedStateChanged();
    }

    void save(NodeWriter& out) const override {
        Node::save(out);
        saveTransformOffset(out, offset_);
    }

    void load(NodeReader& in) override {
        Node::load(in);
        setTransformOffset(loadTransformOffset(in));
    }

private:
    Matrix2D offset_;
};

class WrangleNode : public KernelNode {
public:
    WrangleNode() : KernelNode("wrangle") {
        declareString("code", "");
        declareString("class", "point");
        for (const char* p : {"a", "b", "c", "d"}) declareFloat(p, 0.0f);
    }

    AttribClass attribClass() const override { return parseAttribClass(getString("class")); }

    bool pointKernel(PointKernel& out) override {
        const std::string& code = getString("code");
        if (!parsed_ || code != parsedCode_) {
            parse(code);
        }
        out.spec = spec_;
        out.params = {getFloat("a"), getFloat("b"), getFloat("c"), getFloat("d")};
        out.params.resize(static_cast<size_t>(out.spec.paramCount), 0.0f);  // the slots after the named ones belong to string literals
        for (const WrangleParam& p : declared_) {
            const size_t slot = static_cast<size_t>(p.slot);
            if (!p.ramp) {
                out.params[slot] = getFloat(p.name);
                continue;
            }
            const Ramp ramp = getRamp(p.name);
            const float first = ramp.points().front().pos;
            const float span = ramp.points().back().pos - first;
            out.params[slot] = first;
            out.params[slot + 1] = span > 0.0f ? static_cast<float>(WrangleParam::rampSamples - 1) / span : 0.0f;
            const std::vector<float> table = ramp.bake(WrangleParam::rampSamples);
            std::copy(table.begin(), table.end(), out.params.begin() + static_cast<std::ptrdiff_t>(slot + 2));
        }
        return true;
    }

    bool floatMinimum(const std::string& name, float& value) const override {
        for (const WrangleParam& p : declared_) {
            if (p.name == name && p.hasMinimum) {
                value = p.minimum;
                return true;
            }
        }
        return false;
    }

    bool floatMaximum(const std::string& name, float& value) const override {
        for (const WrangleParam& p : declared_) {
            if (p.name == name && p.hasMaximum) {
                value = p.maximum;
                return true;
            }
        }
        return false;
    }

protected:
    // A parse error leaves the declared parameters as they are; the next cook reports it.
    void stringChanged(const std::string& name) override {
        if (name != "code") {
            return;
        }
        try {
            parse(getString("code"));
            syncDeclared();
        } catch (const std::exception&) {
            parsed_ = false;
        }
    }

private:
    void parse(const std::string& code) {
        std::vector<WrangleParam> declared;
        KernelSpec spec = parseWrangle(code, {"a", "b", "c", "d"}, {}, &declared);
        for (const WrangleParam& p : declared) {
            if ((hasFloat(p.name) && !isSpare(p.name)) || (hasString(p.name) && !isSpareRamp(p.name))) {
                throw std::runtime_error("wrangle parse error: cannot declare parameter '" + p.name + "', the node has one of that name");
            }
        }
        spec_ = std::move(spec);
        declared_ = std::move(declared);
        parsedCode_ = code;
        parsed_ = true;
    }

    // Adds the spare floats of new declarations and drops those of declarations that are gone; one that stays keeps its value, expression and keys.
    void syncDeclared() {
        std::set<std::string> now, numbers, ramps;
        for (const WrangleParam& p : declared_) {
            now.insert(p.name);
            (p.ramp ? ramps : numbers).insert(p.name);
        }
        // The ones that go first, so a name may change from a number to a ramp or back.
        for (const std::string& name : declaredNames_) {
            if (numbers.count(name) == 0) {
                removeSpareFloat(name);
            }
            if (ramps.count(name) == 0) {
                removeSpareRamp(name);
            }
        }
        for (const WrangleParam& p : declared_) {
            if (p.ramp && !hasString(p.name)) {
                removeSpareFloat(p.name);
                addSpareRamp(p.name, p.rampDefault);
            } else if (!p.ramp && !hasFloat(p.name)) {
                removeSpareRamp(p.name);
                addSpareFloat(p.name, p.value);
            }
        }
        declaredNames_ = std::move(now);
    }

    KernelSpec spec_;
    std::vector<WrangleParam> declared_;
    std::set<std::string> declaredNames_;   // the spare floats this node made from `param` statements, so user-added ones are never removed
    std::string parsedCode_;
    bool parsed_ = false;
};

class MergeNode : public Node {
public:
    MergeNode() : Node("merge", 2) {}

    bool isMerge() const override { return true; }
    bool hasVariableInputs() const override { return true; }
    bool inputsOptional() const override { return true; }

    GeometryHandle cook(CookContext& ctx, const std::vector<GeometryHandle>& in) override {
        if (in.size() == 1) {
            return in[0];   // geometry never changes once made, so one input is handed on, not copied
        }
        std::vector<const Geometry*> parts;
        parts.reserve(in.size());
        for (const auto& g : in) parts.push_back(g.get());
        return std::make_shared<Geometry>(Geometry::concat(parts, ctx.pool, &tables_));
    }

private:
    MergedTables tables_;
};

// Sums the x channel of its inputs point by point and keeps the rest of the first input; the audio program compiler fuses it with its
// branches into one kernel.
class MixNode : public Node {
public:
    MixNode() : Node("mix", 2) {}

    bool hasVariableInputs() const override { return true; }

    GeometryHandle cook(CookContext&, const std::vector<GeometryHandle>& in) override {
        auto geo = std::make_shared<Geometry>(*in[0]);
        float* x = geo->x();
        for (size_t k = 1; k < in.size(); ++k) {
            if (in[k]->pointCount() != geo->pointCount()) throw std::runtime_error("mix: inputs have different point counts");
            const float* other = in[k]->x();
            for (size_t i = 0; i < geo->pointCount(); ++i) x[i] += other[i];
        }
        return geo;
    }
};

// Passes one of its inputs through. Only the selected input is cooked, so a branch that is switched off costs nothing; `index` is clamped
// to the connected inputs, and the selected input must be connected.
class SwitchNode : public Node {
public:
    SwitchNode() : Node("switch", 2) { declareFloat("index", 0.0f); }

    bool hasVariableInputs() const override { return true; }
    bool selectsInput() const override { return true; }
    int selectedInput() const override {
        const float index = getFloat("index");
        const int last = std::max(inputCount() - 2, 0);
        return std::isnan(index) ? 0 : static_cast<int>(std::clamp(std::floor(index), 0.0f, static_cast<float>(last)));
    }

    GeometryHandle cook(CookContext&, const std::vector<GeometryHandle>& in) override { return in[0]; }
};

class AttribCreateNode : public Node {
public:
    AttribCreateNode() : Node("attribCreate", 1) {
        declareString("name", "attr");
        declareString("class", "point");
        declareString("type", "float");
        declareFloat("value", 0.0f);
        declareString("text", "");
    }

    GeometryHandle cook(CookContext&, const std::vector<GeometryHandle>& in) override {
        auto geo = std::make_shared<Geometry>(*in[0]);
        const std::string& type = getString("type");
        if (type != "float" && type != "int" && type != "string") throw std::runtime_error("attribCreate: type must be 'float', 'int' or 'string'");
        AttribArray& a = geo->attrib(parseAttribClass(getString("class")), getString("name"),
                                     type == "float" ? AttribType::float32 : type == "int" ? AttribType::int32 : AttribType::string);
        const float v = getFloat("value");
        const int32_t id = a.type() == AttribType::string ? a.intern(getString("text")) : 0;
        for (size_t i = 0; i < a.size(); ++i) {
            if (a.type() == AttribType::string) a.ints()[i] = id;
            else if (a.type() == AttribType::int32) a.ints()[i] = static_cast<int32_t>(v);
            else a.floats()[i] = v;
        }
        return geo;
    }
};

class NullNode : public Node {
public:
    NullNode() : Node("null", 1) {}

    GeometryHandle cook(CookContext&, const std::vector<GeometryHandle>& in) override { return in[0]; }
};

template <class T>
void add(const char* typeName, const char* description) {
    NodeRegistry::instance().registerType(typeName, [] { return std::make_unique<T>(); }, description);
}

}  // namespace

void registerBuiltinNodes() {
    add<LineNode>("line", "A straight line from (x1, y1) to (x2, y2) of count points (at least 2)");
    add<TransformNode>("transform", "Move, rotate, scale and skew the geometry");
    add<WrangleNode>("wrangle", "Run expression code on every point or primitive");
    add<MergeNode>("merge", "Combine all inputs into one geometry");
    add<MixNode>("mix", "Sum the inputs' x channel point by point, as audio mixing");
    add<SwitchNode>("switch", "Pass one of the inputs through, chosen by index");
    add<AttribCreateNode>("attribCreate", "Add an attribute with one value to every element");
    add<NullNode>("null", "Pass the input through unchanged: a named tap");
    registerTopologyNodes();
    registerGenerateNodes();
    registerFxNodes();
    registerPatternNodes();
    registerStrokeNodes();
    registerParticleNodes();
    registerGasNodes();
    registerFieldNodes();
    registerCurveNodes();
    registerEditNode();
    registerShapeNodes();
    registerGenerativeNodes();
    registerFluidNodes();
    registerFileNodes();
    registerStringNodes();
    registerLoopNodes();
    registerSubnetNodes();
    registerInstanceNode();
    registerAudioNodes();
    NodeRegistry::instance().setAuthorOfUnauthored("jitnodes");
}

}  // namespace jitnodes
