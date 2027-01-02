#include "jitnodes/graph/serialize.h"
#include "jitnodes/graph/serializeValue.h"

#include "jitnodes/core/stackGuard.h"
#include "jitnodes/core/utf8.h"

#include <json5/json5.hpp>
#include <json5/json5_builder.hpp>
#include <json5/json5_input.hpp>
#include <json5/json5_output.hpp>

#include <algorithm>
#include <charconv>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <stdexcept>
#include <tuple>
#include <utility>
#include <variant>

#include "jitnodes/graph/subnet.h"
#include "jitnodes/core/tidyJson.h"

namespace jitnodes {

namespace {

constexpr int formatVersion = 1;
constexpr const char* graphFormat = "jitnodes";
constexpr const char* assetFormat = "jitnodes-asset";
constexpr const char* clipFormat = "jitnodes-nodes";

[[noreturn]] void fail(const std::string& message) { throw std::runtime_error("graph file: " + message); }

void transferParameters(const Node& from, Node& to);

// Shortest decimal that round-trips the float, widened to double, so files show 0.1 and not 0.100000001.
json5::value floatValue(float f) {
    char buf[32];
    const auto r = std::to_chars(buf, buf + sizeof(buf), f);
    double d = static_cast<double>(f);
    std::from_chars(buf, r.ptr, d);
    return json5::value(d);
}

const char* interpName(KeyInterp i) {
    switch (i) {
        case KeyInterp::constant: return "constant";
        case KeyInterp::linear: return "linear";
        case KeyInterp::smooth: return "smooth";
        case KeyInterp::bezier: return "bezier";
    }
    return "linear";
}

json5::value writeKeys(json5::builder& b, const std::vector<Keyframe>& keys) {
    b.push_array();
    for (const Keyframe& k : keys) {
        b.push_object();
        b["time"] = json5::value(k.time);
        b["value"] = floatValue(k.value);
        b["interp"] = b.new_string(interpName(k.interp));
        // Only what differs from a new key, so files without bezier keys stay as they were.
        const Keyframe plain;
        if (k.tangent == KeyTangent::automatic) {
            b["tangent"] = b.new_string("auto");
        }
        if (k.inSlope != plain.inSlope) {
            b["inSlope"] = floatValue(k.inSlope);
        }
        if (k.inInfluence != plain.inInfluence) {
            b["inInfluence"] = floatValue(k.inInfluence);
        }
        if (k.outSlope != plain.outSlope) {
            b["outSlope"] = floatValue(k.outSlope);
        }
        if (k.outInfluence != plain.outInfluence) {
            b["outInfluence"] = floatValue(k.outInfluence);
        }
        b += b.pop();
    }
    return b.pop();
}

KeyInterp parseInterp(const std::string& s) {
    if (s == "constant") return KeyInterp::constant;
    if (s == "linear") return KeyInterp::linear;
    if (s == "smooth") return KeyInterp::smooth;
    if (s == "bezier") return KeyInterp::bezier;
    fail("unknown keyframe interpolation '" + s + "'");
}

KeyTangent parseTangent(const std::string& s) {
    if (s == "free") {
        return KeyTangent::free;
    }
    if (s == "auto") {
        return KeyTangent::automatic;
    }
    fail("unknown keyframe tangent '" + s + "'");
}

// A compact dump is for the machine (fingerprints, copies for workers): one line. Anything a person may read is tidy (tidyJson.h).
std::string dump(const json5::document& doc, bool compact = false) {
    if (!compact) {
        return tidyJson5(doc);
    }
    json5::writer_params params;
    params.json_compatible = true;
    params.compact = true;
    std::ostringstream os;
    os << std::setprecision(9);
    json5::to_stream(os, doc, params);
    return os.str();
}

std::string dumpValue(const json5::value& v) { return tidyJson5(v); }

// Copies a value (possibly from another document) into the builder's document. `skipKey`, when set, is
// omitted from the top-level object.
json5::value copyValue(json5::builder& b, const json5::value& v, const char* skipKey = nullptr) {
    if (v.is_object()) {
        b.push_object();
        for (auto [key, child] : json5::object_view(v)) {
            if (skipKey && std::string_view(key) == skipKey) continue;
            b[key] = copyValue(b, child);
        }
        return b.pop();
    }
    if (v.is_array()) {
        b.push_array();
        for (const json5::value& child : json5::array_view(v)) b += copyValue(b, child);
        return b.pop();
    }
    if (v.is_string()) return b.new_string(v.get_c_str());
    return v;
}

void collectAssets(const Network& net, std::set<std::string>& types) {
    requireStack("the graph");
    for (NodeId id : net.nodeIds()) {
        const Node& n = net.node(id);
        if (NodeRegistry::instance().assetText(n.typeName())) types.insert(n.typeName());
        if (const Network* child = n.childNetwork()) collectAssets(*child, types);
    }
}

json5::value writeAssets(json5::builder& b, const std::set<std::string>& types) {
    b.push_array();
    for (const std::string& type : types) {
        json5::document doc;
        const json5::error err = json5::from_string(*NodeRegistry::instance().assetText(type), doc);
        if (err) fail("stored definition of asset '" + type + "' is corrupt");
        b += copyValue(b, doc, "assets");
    }
    return b.pop();
}

json5::value writeNode(json5::builder& b, const Network& net, NodeId id, bool withInputs = true, bool withGraph = true);

// {"points": n, "prims": [[start, count, closed, kind]], "attribs"/"primAttribs": [{"name": n, "values": [floats]}], "ints"/"primInts": the same
// with integers, "detail": {name: value}}; empty sections are left out. With indexed primitives there is "vertices": [point indices], and their
// entry in "prims" has a fifth number, 1: start and count are then places in that list. Attribute names are values, not keys: the JSON5 reader rejects keys
// such as "n.x".
json5::value writeGeometry(json5::builder& b, const Geometry& g) {
    b.push_object();
    b["points"] = json5::value(static_cast<double>(g.pointCount()));
    b.push_array();
    for (const Primitive& p : g.primitives()) {
        b.push_array();
        b += json5::value(static_cast<double>(p.start));
        b += json5::value(static_cast<double>(p.count));
        b += json5::value(p.closed ? 1.0 : 0.0);
        b += json5::value(static_cast<double>(p.kind));
        if (p.indexed) b += json5::value(1.0);
        b += b.pop();
    }
    b["prims"] = b.pop();
    if (g.hasVertices()) {
        b.push_array();
        for (const uint32_t i : g.vertices()) b += json5::value(static_cast<double>(i));
        b["vertices"] = b.pop();
    }
    for (AttribClass cls : {AttribClass::point, AttribClass::primitive}) {
        const bool point = cls == AttribClass::point;
        for (AttribType type : {AttribType::float32, AttribType::int32, AttribType::string}) {
            bool any = false;
            for (const auto& entry : g.attribs(cls)) any |= entry.second.type() == type;
            if (!any) continue;
            b.push_array();
            for (const auto& [name, array] : g.attribs(cls)) {
                if (array.type() != type) continue;
                b.push_object();
                b["name"] = b.new_string(name);
                b.push_array();
                for (size_t i = 0; i < array.size(); ++i) {
                    if (type == AttribType::string) {
                        const std::string& text = array.stringAt(i);
                        if (!isValidUtf8(text)) throw std::runtime_error("string attribute '" + name + "' holds text that is not valid UTF-8");
                        b += b.new_string(text);
                    } else {
                        b += type == AttribType::float32 ? floatValue(array.floats()[i]) : json5::value(static_cast<double>(array.ints()[i]));
                    }
                }
                b["values"] = b.pop();
                b += b.pop();
            }
            const char* key = type == AttribType::float32 ? (point ? "attribs" : "primAttribs")
                              : type == AttribType::int32 ? (point ? "ints" : "primInts")
                                                          : (point ? "strings" : "primStrings");
            b[key] = b.pop();
        }
    }
    if (!g.details().empty()) {
        b.push_object();
        for (const auto& [name, value] : g.details()) b[name] = floatValue(value);
        b["detail"] = b.pop();
    }
    return b.pop();
}

json5::value writeAnimLayerList(json5::builder& b, const std::vector<AnimLayer>& layers) {
    b.push_array();
    const AnimLayer plain;
    for (const AnimLayer& layer : layers) {
        b.push_object();
        b["id"] = json5::value(static_cast<double>(layer.id));
        b["name"] = b.new_string(layer.name);
        if (layer.mode != plain.mode) {
            b["mode"] = b.new_string(animLayerModeName(layer.mode));
        }
        if (layer.weight != plain.weight) {
            b["weight"] = floatValue(layer.weight);
        }
        if (!layer.weightKeys.empty()) {
            b["weightKeys"] = writeKeys(b, layer.weightKeys);
        }
        for (auto [name, flag] : {std::pair<const char*, bool>{"muted", layer.muted}, {"solo", layer.solo}, {"locked", layer.locked}}) {
            if (flag) {
                b[name] = json5::value(1.0);
            }
        }
        if (layer.colour != plain.colour) {
            b["colour"] = json5::value(static_cast<double>(layer.colour));
        }
        b += b.pop();
    }
    return b.pop();
}

void writeAnimLayers(json5::builder& b, const Network& net) {
    b.push_object();
    if (net.activeAnimLayer() != 0) {
        b["active"] = json5::value(static_cast<double>(net.activeAnimLayer()));
    }
    b["layers"] = writeAnimLayerList(b, net.animLayers());
    b["animLayers"] = b.pop();
}

// Adds fps/time/display/nodes to the currently open object. A subnet's fps is left out when it is its parent's (the reader takes the parent's).
// The root graph adds its animation layer table when it has one.
void writeGraphFields(json5::builder& b, const Network& net, bool includeTime) {
    requireStack("the graph");
    if (net.parent() == nullptr || net.parent()->fps() != net.fps()) {
        b["fps"] = json5::value(net.fps());
    }
    if (includeTime) b["time"] = json5::value(net.time());
    b["display"] = json5::value(static_cast<double>(net.displayNode()));
    if (net.imageDisplayNode() != invalidNodeId) {
        b["imageDisplay"] = json5::value(static_cast<double>(net.imageDisplayNode()));
    }
    if (net.parent() == nullptr && !net.animLayers().empty()) {
        writeAnimLayers(b, net);
    }
    b.push_array();
    for (NodeId id : net.nodeIds()) b += writeNode(b, net, id);
    b["nodes"] = b.pop();
}

// The parameter values of a node of the type as the registry makes it, which is what the reader starts from (an asset instance: its
// definition's defaults); none for a type the registry cannot make. Only the values are kept, not the node: an asset's are taken again
// when its definition changes.
struct TypeDefaults {
    std::map<std::string, float> floats;
    std::map<std::string, std::string> strings;
    size_t assetRevision = 0;
};

const TypeDefaults& defaultsOf(const std::string& type) {
    thread_local std::map<std::string, TypeDefaults> made;
    const NodeRegistry& registry = NodeRegistry::instance();
    const size_t revision = registry.assetRevision(type);
    auto it = made.find(type);
    if (it == made.end() || it->second.assetRevision != revision) {
        TypeDefaults defaults;
        defaults.assetRevision = revision;
        if (registry.has(type)) {
            try {
                const std::unique_ptr<Node> node = registry.create(type);
                for (const std::string& name : node->floatNames()) {
                    defaults.floats.emplace(name, node->baseFloat(name));
                }
                for (const std::string& name : node->stringNames()) {
                    defaults.strings.emplace(name, node->getString(name));
                }
            } catch (const std::exception&) {
            }
        }
        it = made.insert_or_assign(type, std::move(defaults)).first;
    }
    return it->second;
}

// Appends the standard fields of a node (position, flags, parameters) to the object being built; readStandardBody is its counterpart.
void writeStandardBody(json5::builder& b, const Node& n) {
    if (n.uid() != 0) b["uid"] = json5::value(static_cast<double>(n.uid()));
    if (n.hasPosition()) {
        b.push_array();
        b += floatValue(n.posX());
        b += floatValue(n.posY());
        b["pos"] = b.pop();
    }

    if (n.bypassed()) b["bypass"] = json5::value(1.0);
    if (n.frozen()) b["frozen"] = writeGeometry(b, *n.frozenGeometry());

    if (!n.tags().empty()) {
        b.push_array();
        for (const std::string& tag : n.tags()) b += b.new_string(tag);
        b["tags"] = b.pop();
    }

    if (!n.spareNames().empty()) {
        b.push_array();
        for (const std::string& name : n.spareNames()) b += b.new_string(name);
        b["spare"] = b.pop();
    }
    if (!n.spareRampNames().empty()) {
        b.push_array();
        for (const std::string& name : n.spareRampNames()) b += b.new_string(name);
        b["spareRamps"] = b.pop();
    }
    if (!n.spareStringNames().empty()) {
        b.push_array();
        for (const std::string& name : n.spareStringNames()) b += b.new_string(name);
        b["spareStrings"] = b.pop();
    }

    // Only the tags a person added to a parameter; the ones the node type declares come from the type.
    bool hasParamTags = false;
    for (const std::string& name : n.floatNames()) hasParamTags |= !n.userParamTags(name).empty();
    if (hasParamTags) {
        b.push_object();
        for (const std::string& name : n.floatNames()) {
            if (n.userParamTags(name).empty()) continue;
            b.push_array();
            for (const std::string& tag : n.userParamTags(name)) b += b.new_string(tag);
            b[name] = b.pop();
        }
        b["ptags"] = b.pop();
    }

    // What a freshly made node of the type already has is left out: the reader starts from it. A keyed or expression-driven parameter keeps
    // its value. Empty sections are left out too.
    const TypeDefaults& fresh = defaultsOf(n.typeName());
    const auto sameAsFresh = [&](const std::string& name) {
        const auto found = fresh.floats.find(name);
        return found != fresh.floats.end() && found->second == n.baseFloat(name) && n.expression(name).empty() && n.keyframes(name).empty();
    };
    std::vector<std::string> floats;
    for (const std::string& name : n.floatNames()) {
        if (sameAsFresh(name)) {
            continue;
        }
        if (n.hasObjectTransform() && isTransformParam(name) && n.baseFloat(name) == transformParamDefault(name) && n.expression(name).empty() &&
            n.keyframes(name).empty()) {
            continue;
        }
        floats.push_back(name);
    }
    if (!floats.empty()) {
        b.push_object();
        for (const std::string& name : floats) {
            b[name] = floatValue(n.baseFloat(name));
        }
        b["floats"] = b.pop();
    }

    std::vector<std::string> strings;
    for (const std::string& name : n.stringNames()) {
        const auto found = fresh.strings.find(name);
        if (found == fresh.strings.end() || found->second != n.getString(name)) {
            strings.push_back(name);
        }
    }
    if (!strings.empty()) {
        b.push_object();
        for (const std::string& name : strings) {
            b[name] = b.new_string(n.getString(name));
        }
        b["strings"] = b.pop();
    }

    bool hasGeometry = false;
    for (const std::string& name : n.geometryNames()) hasGeometry |= n.geometryParam(name)->pointCount() > 0 || n.geometryParam(name)->primitiveCount() > 0;
    if (hasGeometry) {
        b.push_object();
        for (const std::string& name : n.geometryNames()) {
            const Geometry& g = *n.geometryParam(name);
            if (g.pointCount() > 0 || g.primitiveCount() > 0) b[name] = writeGeometry(b, g);
        }
        b["geometries"] = b.pop();
    }

    bool hasExpressions = false, hasKeys = false;
    for (const std::string& name : n.floatNames()) {
        hasExpressions |= !n.expression(name).empty();
        hasKeys |= !n.keyframes(name).empty();
    }
    if (hasExpressions) {
        b.push_object();
        for (const std::string& name : n.floatNames())
            if (!n.expression(name).empty()) b[name] = b.new_string(n.expression(name));
        b["expressions"] = b.pop();
    }
    if (hasKeys) {
        b.push_object();
        for (const std::string& name : n.floatNames()) {
            if (n.keyframes(name).empty()) continue;
            b[name] = writeKeys(b, n.keyframes(name));
        }
        b["keyframes"] = b.pop();
    }

    bool hasLayered = false;
    for (const std::string& name : n.floatNames()) {
        hasLayered = hasLayered || !n.animLayersOf(name).empty();
    }
    if (hasLayered) {
        b.push_object();
        for (const std::string& name : n.floatNames()) {
            const std::vector<std::uint32_t> layers = n.animLayersOf(name);
            if (layers.empty()) {
                continue;
            }
            b.push_array();
            for (const std::uint32_t layer : layers) {
                b.push_object();
                b["layer"] = json5::value(static_cast<double>(layer));
                if (!n.layerExpression(name, layer).empty()) {
                    b["expression"] = b.new_string(n.layerExpression(name, layer));
                } else {
                    b["keys"] = writeKeys(b, n.layerKeyframes(name, layer));
                }
                b += b.pop();
            }
            b[name] = b.pop();
        }
        b["layered"] = b.pop();
    }
}

// A node's own fields are gathered and written as one "extra" object after save returns: the builder has one object open at a time, and the
// standard body writes into the node's own.
class JsonNodeWriter : public NodeWriter {
public:
    explicit JsonNodeWriter(json5::builder& b) : b_(b) {}

    void standard(const Node& node) override { writeStandardBody(b_, node); }
    void number(const std::string& name, double value) override { extras_.emplace_back(name, value); }
    void text(const std::string& name, const std::string& value) override { extras_.emplace_back(name, value); }
    void geometry(const std::string& name, const GeometryHandle& value) override {
        if (value) extras_.emplace_back(name, value);
    }

    void finish() {
        if (extras_.empty()) return;
        b_.push_object();
        for (const auto& [name, value] : extras_) {
            if (const double* number = std::get_if<double>(&value)) b_[name] = json5::value(*number);
            else if (const std::string* text = std::get_if<std::string>(&value)) b_[name] = b_.new_string(*text);
            else b_[name] = writeGeometry(b_, *std::get<GeometryHandle>(value));
        }
        b_["extra"] = b_.pop();
    }

private:
    json5::builder& b_;
    std::vector<std::pair<std::string, std::variant<double, std::string, GeometryHandle>>> extras_;
};

void writeNodeBody(json5::builder& b, const Node& n) {
    JsonNodeWriter writer(b);
    n.save(writer);
    writer.finish();
}

json5::value writeNode(json5::builder& b, const Network& net, NodeId id, bool withInputs, bool withGraph) {
    const Node& n = net.node(id);
    b.push_object();
    b["id"] = json5::value(static_cast<double>(id));
    b["type"] = b.new_string(n.typeName());
    b["name"] = b.new_string(n.name());
    if (const auto* asset = dynamic_cast<const AssetNode*>(&n)) b["assetVersion"] = json5::value(asset->version());
    writeNodeBody(b, n);

    if (withInputs && n.inputCount() > 0) {
        b.push_array();
        int count = n.inputCount();
        while (count > 1 && n.inputOptional(count - 1) && net.inputOf(id, count - 1) == invalidNodeId) --count;
        for (int i = 0; i < count; ++i) b += json5::value(static_cast<double>(net.inputOf(id, i)));
        b["inputs"] = b.pop();
    }

    if (const Network* child = n.childNetwork(); withGraph && child && !n.isAssetInstance()) {
        b.push_object();
        writeGraphFields(b, *child, false);
        b["graph"] = b.pop();
    }
    return b.pop();
}

double requireNumber(const json5::value& v, const std::string& what) {
    if (!v.is_number()) fail(what + " must be a number");
    return v.get<double>();
}

std::string requireString(const json5::value& v, const std::string& what) {
    if (!v.is_string()) fail(what + " must be a string");
    return v.get_c_str();
}

// json5::value's default value is a zeroed bit pattern, which reads as the number 0, so a missing
// key must be detected through the object view instead of by inspecting the returned value.
bool member(const json5::value& obj, const char* key, json5::value& out) {
    const json5::object_view view(obj);
    const auto it = view.find(key);
    if (it == view.end()) return false;
    out = (*it).second;
    return true;
}

double requireNumberMember(const json5::value& obj, const char* key, const std::string& what) {
    json5::value v;
    if (!member(obj, key, v)) fail(what + " is missing");
    return requireNumber(v, what);
}

std::string requireStringMember(const json5::value& obj, const char* key, const std::string& what) {
    json5::value v;
    if (!member(obj, key, v)) fail(what + " is missing");
    return requireString(v, what);
}

std::vector<Keyframe> readKeys(const json5::value& value, const std::string& where) {
    std::vector<Keyframe> keys;
    const json5::array_view arr(value);
    if (!arr.is_valid()) {
        fail(where + " must be an array");
    }
    for (const json5::value& kv : arr) {
        Keyframe k;
        k.time = requireNumberMember(kv, "time", "keyframe time");
        k.value = static_cast<float>(requireNumberMember(kv, "value", "keyframe value"));
        json5::value field;
        if (member(kv, "interp", field)) {
            k.interp = parseInterp(requireString(field, "keyframe interp"));
        }
        if (member(kv, "tangent", field)) {
            k.tangent = parseTangent(requireString(field, "keyframe tangent"));
        }
        for (auto [name, target] : {std::pair<const char*, float*>{"inSlope", &k.inSlope}, {"inInfluence", &k.inInfluence},
                                    {"outSlope", &k.outSlope}, {"outInfluence", &k.outInfluence}}) {
            if (member(kv, name, field)) {
                *target = static_cast<float>(requireNumber(field, std::string("keyframe ") + name));
            }
        }
        keys.push_back(k);
    }
    return keys;
}

// The root graph's animation layer table: {active: id, layers: [{id, name, mode, weight, weightKeys, muted, solo, locked, colour}]}, each field
// left out when it has its default value.
std::vector<AnimLayer> readAnimLayerList(const json5::value& value, const std::string& where) {
    std::vector<AnimLayer> layers;
    const json5::array_view entries(value);
    if (!entries.is_valid()) {
        fail(where + " must be an array");
    }
    for (const json5::value& entry : entries) {
        AnimLayer layer;
        const double id = requireNumberMember(entry, "id", "animation layer id");
        if (id < 1.0 || id != std::floor(id)) {
            fail("animation layer id " + std::to_string(id) + " is not a whole number above 0");
        }
        layer.id = static_cast<std::uint32_t>(id);
        layer.name = requireStringMember(entry, "name", "animation layer name");
        json5::value item;
        if (member(entry, "mode", item)) {
            const std::string mode = requireString(item, "animation layer mode");
            const std::optional<AnimLayerMode> known = animLayerModeFromName(mode);
            if (!known) {
                fail("unknown animation layer mode '" + mode + "'");
            }
            layer.mode = *known;
        }
        if (member(entry, "weight", item)) {
            layer.weight = static_cast<float>(requireNumber(item, "animation layer weight"));
        }
        if (member(entry, "weightKeys", item)) {
            layer.weightKeys = readKeys(item, "animation layer weightKeys");
        }
        for (auto [name, target] : {std::pair<const char*, bool*>{"muted", &layer.muted}, {"solo", &layer.solo}, {"locked", &layer.locked}}) {
            if (member(entry, name, item)) {
                *target = requireNumber(item, std::string("animation layer ") + name) != 0.0;
            }
        }
        if (member(entry, "colour", item)) {
            const double colour = requireNumber(item, "animation layer colour");
            if (colour < 0.0 || colour > 16777215.0 || colour != std::floor(colour)) {
                fail("animation layer colour " + std::to_string(colour) + " is not 0xRRGGBB");
            }
            layer.colour = static_cast<std::uint32_t>(colour);
        }
        layers.push_back(std::move(layer));
    }
    return layers;
}

void readAnimLayers(Network& net, const json5::value& value) {
    json5::value field;
    std::vector<AnimLayer> layers;
    if (member(value, "layers", field)) {
        layers = readAnimLayerList(field, "animLayers.layers");
    }
    try {
        net.setAnimLayers(std::move(layers));
    } catch (const std::runtime_error& e) {
        fail(std::string("animLayers: ") + e.what());
    }
    if (member(value, "active", field)) {
        const std::uint32_t active = static_cast<std::uint32_t>(requireNumber(field, "animLayers.active"));
        if (active != 0 && net.findAnimLayer(active) == nullptr) {
            fail("animLayers.active names a layer that is not in the table");
        }
        net.setActiveAnimLayer(active);
    }
}

void loadGraphBody(Network& net, const json5::value& body);
void registerAssetValue(const json5::value& def, const std::string& text, bool commit = true);

std::vector<double> requireNumbers(const json5::value& v, size_t count, const std::string& what) {
    const json5::array_view arr(v);
    if (!arr.is_valid() || arr.size() != count) fail(what + " must be an array of " + std::to_string(count) + " numbers");
    std::vector<double> out;
    out.reserve(count);
    for (const json5::value& item : arr) out.push_back(requireNumber(item, what));
    return out;
}

GeometryHandle readGeometry(const json5::value& v, const std::string& what) {
    json5::value pointsValue;
    if (!member(v, "points", pointsValue)) fail(what + " has no point count");
    const double pointCount = requireNumber(pointsValue, what + ".points");
    if (pointCount < 0 || pointCount > 1e8) fail(what + " has a bad point count");
    auto g = std::make_shared<Geometry>();
    g->resizePoints(static_cast<size_t>(pointCount));
    json5::value vertices;
    if (member(v, "vertices", vertices)) {
        const json5::array_view list(vertices);
        if (!list.is_valid()) fail(what + ".vertices must be an array");
        std::vector<uint32_t> indices;
        indices.reserve(list.size());
        for (const json5::value& item : list) {
            const double index = requireNumber(item, what + ".vertices");
            if (!(index >= 0 && index < pointCount) || index != std::floor(index)) fail(what + ".vertices names a point it does not have");
            indices.push_back(static_cast<uint32_t>(index));
        }
        g->setVertices(std::move(indices));
    }
    json5::value prims;
    if (member(v, "prims", prims)) {
        const json5::array_view list(prims);
        if (!list.is_valid()) fail(what + ".prims must be an array");
        for (const json5::value& item : list) {
            const bool indexed = json5::array_view(item).size() == 5;
            const std::vector<double> f = requireNumbers(item, indexed ? 5 : 4, what + " primitive");
            if (f[0] < 0 || f[1] < 0 || f[0] + f[1] > (indexed ? static_cast<double>(g->vertices().size()) : pointCount) || f[3] != std::floor(f[3]) || f[3] < 0 ||
                f[3] > static_cast<double>(PrimKind::tensor) || (indexed && f[4] != 1)) {
                fail(what + " has a bad primitive");
            }
            const Primitive p{static_cast<uint32_t>(f[0]), static_cast<uint32_t>(f[1]), f[2] != 0, static_cast<PrimKind>(static_cast<int>(f[3])), indexed};
            const std::string problem = p.indexed || cellPoints(p.kind) != 0 ? g->primitiveProblem(p) : std::string();
            if (!problem.empty()) fail(what + ": " + problem);
            g->addPrimitive(p);
        }
    }
    struct Section {
        const char* key;
        AttribClass cls;
        AttribType type;
    };
    for (const Section& s : {Section{"attribs", AttribClass::point, AttribType::float32}, Section{"ints", AttribClass::point, AttribType::int32},
                             Section{"primAttribs", AttribClass::primitive, AttribType::float32},
                             Section{"primInts", AttribClass::primitive, AttribType::int32}, Section{"strings", AttribClass::point, AttribType::string},
                             Section{"primStrings", AttribClass::primitive, AttribType::string}}) {
        json5::value section;
        if (!member(v, s.key, section)) continue;
        const json5::array_view list(section);
        if (!list.is_valid()) fail(what + "." + s.key + " must be an array");
        for (const json5::value& entry : list) {
            const std::string name = requireStringMember(entry, "name", what + " attribute name");
            json5::value array;
            if (!member(entry, "values", array)) fail(what + " attribute '" + name + "' has no values");
            if (s.type == AttribType::string) {
                const json5::array_view texts(array);
                if (!texts.is_valid() || texts.size() != g->count(s.cls)) fail(what + " attribute '" + name + "' must be an array of " + std::to_string(g->count(s.cls)) + " strings");
                AttribArray& attrib = g->attrib(s.cls, name, s.type);
                size_t i = 0;
                for (const json5::value& item : texts) {
                    const std::string text = requireString(item, what + " attribute '" + name + "'");
                    if (!isValidUtf8(text)) fail(what + " attribute '" + name + "' holds text that is not valid UTF-8");
                    attrib.ints()[i++] = attrib.intern(text);
                }
                continue;
            }
            const std::vector<double> values = requireNumbers(array, g->count(s.cls), what + " attribute '" + name + "'");
            AttribArray& attrib = g->attrib(s.cls, name, s.type);
            for (size_t i = 0; i < values.size(); ++i) {
                if (s.type == AttribType::float32) attrib.floats()[i] = static_cast<float>(values[i]);
                else attrib.ints()[i] = static_cast<int32_t>(values[i]);
            }
        }
    }
    json5::value detail;
    if (member(v, "detail", detail))
        for (auto [name, value] : json5::object_view(detail)) g->setDetail(std::string(name), static_cast<float>(requireNumber(value, what + ".detail")));
    return g;
}

thread_local std::vector<std::string> lastWarnings;

// A spare parameter in the file whose name the node type now declares itself (an object transform's tx on a subnet) gets a free name:
// `<name>_1`, `<name>_2`, ... Returns saved name -> name used.
std::map<std::string, std::string> renameClashingSpares(const Node& n, const json5::value& nv) {
    std::set<std::string> inFile;
    for (const char* list : {"spare", "spareRamps"}) {
        json5::value names;
        if (!member(nv, list, names)) {
            continue;
        }
        for (const json5::value& s : json5::array_view(names)) {
            if (s.is_string()) {
                inFile.insert(s.get_c_str());
            }
        }
    }
    std::map<std::string, std::string> renames;
    for (const std::string& name : inFile) {
        const bool declared = (n.hasFloat(name) && !n.isSpare(name)) || (n.hasString(name) && !n.isSpareRamp(name));
        if (!declared) {
            continue;
        }
        for (int k = 1;; ++k) {
            const std::string candidate = name + "_" + std::to_string(k);
            if (!n.hasFloat(candidate) && !n.hasString(candidate) && inFile.count(candidate) == 0) {
                renames[name] = candidate;
                break;
            }
        }
    }
    return renames;
}

// Applies the standard fields of a saved node to n. Existing nodes keep their spare parameters. A spare parameter whose name clashes with
// a declared one is read under another name (renameClashingSpares), which goes into `renames`.
void readStandardBody(Node& n, const json5::value& nv, bool declareSpare, std::map<std::string, std::string>& renames) {
    renames = declareSpare ? renameClashingSpares(n, nv) : std::map<std::string, std::string>();
    const auto keyOf = [&renames](std::string_view key) {
        const auto found = renames.find(std::string(key));
        return found != renames.end() ? found->second : std::string(key);
    };
    {
        // A file from before uids keeps the one the node was just given.
        json5::value uid;
        if (member(nv, "uid", uid)) n.setUid(static_cast<uint32_t>(requireNumber(uid, "uid")));
        json5::value pos;
        if (member(nv, "pos", pos)) {
            const json5::array_view xy(pos);
            if (!xy.is_valid() || xy.size() != 2) fail("pos must be an array of two numbers");
            n.setPosition(static_cast<float>(requireNumber(xy[0], "pos x")), static_cast<float>(requireNumber(xy[1], "pos y")));
        } else {
            n.clearPosition();   // absent means unplaced, so a snapshot restored over a node that has since been moved puts it back
        }
        // Absent means off, so a snapshot restored over a node that has since been bypassed or frozen switches them off again.
        json5::value flag;
        n.setBypassed(member(nv, "bypass", flag) && requireNumber(flag, "bypass") != 0.0);
        n.setFrozenGeometry(member(nv, "frozen", flag) ? readGeometry(flag, "frozen") : GeometryHandle());
        // Absent means none, like bypass, so a restored snapshot drops tags added since.
        std::vector<std::string> tags;
        json5::value tagList;
        if (member(nv, "tags", tagList)) {
            const json5::array_view items(tagList);
            if (!items.is_valid()) fail("tags must be an array of strings");
            for (const json5::value& item : items) tags.push_back(requireString(item, "tag"));
        }
        n.setTags(std::move(tags));
        json5::value spare;
        if (declareSpare && member(nv, "spare", spare)) {
            const json5::array_view names(spare);
            if (!names.is_valid()) fail("spare must be an array of names");
            // One the node already has (an asset's parameter) keeps its default: the file leaves out a value equal to it.
            for (const json5::value& s : names) {
                const std::string spareName = keyOf(requireString(s, "spare parameter name"));
                if (!n.isSpare(spareName)) {
                    n.addSpareFloat(spareName, 0.0f);
                }
            }
        }
        json5::value spareRamps;
        if (declareSpare && member(nv, "spareRamps", spareRamps)) {
            const json5::array_view names(spareRamps);
            if (!names.is_valid()) fail("spareRamps must be an array of names");
            for (const json5::value& s : names) {
                const std::string rampName = keyOf(requireString(s, "spare ramp name"));
                if (!n.isSpareRamp(rampName)) {
                    n.addSpareRamp(rampName, Ramp().toText());
                }
            }
        }
        json5::value spareStrings;
        if (declareSpare && member(nv, "spareStrings", spareStrings)) {
            const json5::array_view names(spareStrings);
            if (!names.is_valid()) {
                fail("spareStrings must be an array of names");
            }
            for (const json5::value& s : names) {
                const std::string stringName = requireString(s, "spare string name");
                if (!n.isSpareString(stringName)) {
                    n.addSpareString(stringName, std::string());
                }
            }
        }
        for (auto [key, value] : json5::object_view(nv["floats"])) n.setFloat(keyOf(key), static_cast<float>(requireNumber(value, std::string("floats.") + key)));
        // Absent means none, like tags, so a restored snapshot drops parameter tags added since.
        for (const std::string& name : n.floatNames()) n.setParamTags(name, {});
        for (auto [key, value] : json5::object_view(nv["ptags"])) {
            if (!n.hasFloat(keyOf(key))) fail(std::string("ptags names an unknown parameter '") + std::string(key) + "'");
            std::vector<std::string> added;
            const json5::array_view items(value);
            if (!items.is_valid()) fail(std::string("ptags.") + std::string(key) + " must be an array of strings");
            for (const json5::value& item : items) added.push_back(requireString(item, "parameter tag"));
            n.setParamTags(keyOf(key), std::move(added));
        }
        for (auto [key, value] : json5::object_view(nv["strings"])) n.setString(keyOf(key), requireString(value, std::string("strings.") + key));
        for (auto [key, value] : json5::object_view(nv["geometries"])) n.setGeometryParam(key, readGeometry(value, std::string("geometries.") + key));
        for (auto [key, value] : json5::object_view(nv["expressions"])) n.setExpression(keyOf(key), requireString(value, std::string("expressions.") + key));
        for (auto [key, value] : json5::object_view(nv["keyframes"])) {
            n.setKeyframes(keyOf(key), readKeys(value, std::string("keyframes.") + key));
        }
        // A parameter's animation on animation layers: {param: [{layer: id, keys: [...]} or {layer: id, expression: "..."}]}.
        for (auto [key, value] : json5::object_view(nv["layered"])) {
            const std::string where = std::string("layered.") + key;
            const json5::array_view entries(value);
            if (!entries.is_valid()) {
                fail(where + " must be an array");
            }
            for (const json5::value& entry : entries) {
                const double layer = requireNumberMember(entry, "layer", where + " layer");
                if (layer < 1.0 || layer != std::floor(layer)) {
                    fail(where + " names layer " + std::to_string(layer) + ", which is not a layer id");
                }
                const std::uint32_t id = static_cast<std::uint32_t>(layer);
                json5::value field;
                if (member(entry, "expression", field)) {
                    n.setLayerExpression(keyOf(key), id, requireString(field, where + " expression"));
                } else if (member(entry, "keys", field)) {
                    n.setLayerKeyframes(keyOf(key), id, readKeys(field, where + " keys"));
                } else {
                    fail(where + " needs keys or an expression");
                }
            }
        }
    }
}

class JsonNodeReader : public NodeReader {
public:
    JsonNodeReader(const json5::value& nv, bool declareSpare) : nv_(nv), declareSpare_(declareSpare) { hasExtra_ = member(nv, "extra", extra_); }

    void standard(Node& node) override { readStandardBody(node, nv_, declareSpare_, renames_); }
    const std::map<std::string, std::string>& renames() const { return renames_; }
    bool number(const std::string& name, double& value) const override {
        json5::value v;
        if (!field(name, v)) return false;
        value = requireNumber(v, "extra." + name);
        return true;
    }
    bool text(const std::string& name, std::string& value) const override {
        json5::value v;
        if (!field(name, v)) return false;
        value = requireString(v, "extra." + name);
        return true;
    }
    bool geometry(const std::string& name, GeometryHandle& value) const override {
        json5::value v;
        if (!field(name, v)) return false;
        value = readGeometry(v, "extra." + name);
        return true;
    }

private:
    bool field(const std::string& name, json5::value& out) const { return hasExtra_ && member(extra_, name.c_str(), out); }

    const json5::value& nv_;
    bool declareSpare_;
    std::map<std::string, std::string> renames_;
    json5::value extra_;
    bool hasExtra_ = false;
};

// Returns the spare parameters read under another name (renameClashingSpares).
std::map<std::string, std::string> readNodeBody(Node& n, const json5::value& nv, bool declareSpare) {
    JsonNodeReader reader(nv, declareSpare);
    n.load(reader);
    return reader.renames();
}

// After a node's child graph is read: `parent.<old>` inside follows each renamed spare parameter, and a warning says what was renamed.
void followSpareRenames(Node& n, const std::map<std::string, std::string>& renames) {
    for (const auto& [from, to] : renames) {
        size_t rewritten = 0;
        if (Network* child = n.childNetwork(); child != nullptr && !n.isAssetInstance()) {
            rewritten = rewriteParentReferences(*child, from, to, n.isSpareRamp(to));
        }
        lastWarnings.push_back("node '" + n.name() + "' (" + n.typeName() + "): the promoted parameter '" + from + "' is now '" + to + "', since '" +
                               from + "' is a parameter of the node type; " + std::to_string(rewritten) + " reference(s) inside rewritten");
    }
}

// A subnet's child graph is kept apart from its body: a snapshot stores it as a separate chunk.
void readNodeGraph(Node& n, const json5::value& nv) {
    json5::value graph;
    if (!member(nv, "graph", graph)) return;
    Network* child = n.childNetwork();
    if (!child || n.isAssetInstance()) fail("only subnets store a graph (asset instances take theirs from the definition)");
    loadGraphBody(*child, graph);
}

std::unique_ptr<Node> instantiateAsset(const std::string& type, const std::string& text);

// The asset definitions the graph being loaded embeds, by type: their version and text.
thread_local std::map<std::string, std::pair<int, std::string>> embeddedAssets;

// An instance of an older version of an asset, to read a saved instance into before it is upgraded. It starts from that version's
// defaults when the file embeds that version (the file leaves out a parameter at its default), else with no parameters.
std::unique_ptr<Node> olderAssetInstance(const std::string& type, int version, int inputs) {
    const auto found = embeddedAssets.find(type);
    if (found != embeddedAssets.end() && found->second.first == version) {
        try {
            return instantiateAsset(type, found->second.second);
        } catch (const std::runtime_error&) {
        }
    }
    return std::make_unique<AssetNode>(type, inputs);
}

void loadNode(Network& net, const json5::value& nv, size_t index, std::vector<std::pair<NodeId, std::vector<NodeId>>>& wiring) {
    const std::string where = "node #" + std::to_string(index);
    if (!nv.is_object()) fail(where + " must be an object");
    const NodeId id = static_cast<NodeId>(requireNumberMember(nv, "id", where + ".id"));
    const std::string type = requireStringMember(nv, "type", where + ".type");
    const std::string name = requireStringMember(nv, "name", where + ".name");

    try {
        net.addNodeWithId(id, type, name);
        Node& n = net.node(id);
        json5::value savedInputs;
        const bool hasInputs = member(nv, "inputs", savedInputs);
        const json5::array_view saved(savedInputs);
        const std::string inputsWhere = "node '" + name + "' inputs";
        if (hasInputs && !saved.is_valid()) fail(inputsWhere + " must be an array of ids");
        std::vector<NodeId> inputs;
        for (size_t i = 0; i < saved.size(); ++i) inputs.push_back(static_cast<NodeId>(requireNumber(saved[i], inputsWhere)));

        auto* asset = dynamic_cast<AssetNode*>(&n);
        json5::value savedVersion;
        const int fromVersion = asset && member(nv, "assetVersion", savedVersion) ? static_cast<int>(requireNumber(savedVersion, "assetVersion")) : 1;
        if (asset && fromVersion != asset->version()) {
            const std::unique_ptr<Node> old = olderAssetInstance(type, fromVersion, static_cast<int>(inputs.size()));
            readNodeBody(*old, nv, true);
            readNodeGraph(*old, nv);
            transferParameters(*old, n);
            AssetUpgrade upgrade{fromVersion, asset->version(), *old, n, inputs};
            if (const AssetMigrationFn* hook = NodeRegistry::instance().assetMigration(type)) (*hook)(upgrade);
            inputs = std::move(upgrade.inputs);
            inputs.resize(static_cast<size_t>(n.inputCount()), invalidNodeId);
        } else {
            while (!n.hasVariableInputs() && static_cast<int>(inputs.size()) < n.inputCount() && n.inputOptional(static_cast<int>(inputs.size()))) inputs.push_back(invalidNodeId);
            if (!n.hasVariableInputs() && inputs.size() != static_cast<size_t>(n.inputCount())) fail(inputsWhere + " must be an array of " + std::to_string(n.inputCount()) + " ids");
            const std::map<std::string, std::string> renames = readNodeBody(n, nv, true);
            readNodeGraph(n, nv);
            followSpareRenames(n, renames);
        }
        wiring.emplace_back(id, std::move(inputs));
    } catch (const std::runtime_error& e) {
        throw std::runtime_error("graph file: " + where + " ('" + name + "', " + type + "): " + e.what());
    }
}

// Loads fps/time/display/nodes into net (used for both the root graph and subnet children).
void loadGraphBody(Network& net, const json5::value& body) {
    requireStack("the graph");
    if (!body.is_object()) fail("a graph must be an object");
    const json5::array_view nodes(body["nodes"]);
    if (!nodes.is_valid()) fail("nodes must be an array");

    net.clear();
    json5::value optional;
    if (member(body, "fps", optional)) {
        net.setFps(requireNumber(optional, "fps"));
    } else if (net.parent() != nullptr) {
        net.setFps(net.parent()->fps());
    }
    if (net.parent() == nullptr && member(body, "animLayers", optional)) {
        readAnimLayers(net, optional);
    }

    std::vector<std::pair<NodeId, std::vector<NodeId>>> wiring;
    for (size_t i = 0; i < nodes.size(); ++i) loadNode(net, nodes[i], i, wiring);

    for (const auto& [id, inputs] : wiring) {
        const Node& n = net.node(id);
        for (size_t i = 0; i < inputs.size(); ++i) {
            const NodeId from = inputs[i];
            if (from == invalidNodeId) continue;
            try {
                net.connect(from, id, static_cast<int>(i));
            } catch (const std::runtime_error& e) {
                fail("node '" + n.name() + "' input " + std::to_string(i) + ": " + e.what());
            }
        }
    }

    if (member(body, "display", optional)) {
        const NodeId display = static_cast<NodeId>(requireNumber(optional, "display"));
        if (display != invalidNodeId) {
            const auto ids = net.nodeIds();
            if (std::find(ids.begin(), ids.end(), display) == ids.end()) fail("display refers to a missing node");
            net.setDisplayNode(display);
        }
    }
    if (member(body, "imageDisplay", optional)) {
        const NodeId display = static_cast<NodeId>(requireNumber(optional, "imageDisplay"));
        if (!net.hasNode(display) || net.node(display).outputType() != PortType::image) {
            fail("imageDisplay refers to a missing node or one without an image");
        }
        net.setImageDisplayNode(display);
    }
    if (member(body, "time", optional)) net.setTime(requireNumber(optional, "time"));
}

int assetVersionOf(const json5::value& def) {
    json5::value v;
    return member(def, "assetVersion", v) ? static_cast<int>(requireNumber(v, "assetVersion")) : 1;
}

void registerEmbeddedAssets(const json5::value& root) {
    json5::value assets;
    if (!member(root, "assets", assets)) return;
    const json5::array_view list(assets);
    if (!list.is_valid()) fail("assets must be an array");
    for (const json5::value& def : list) {
        const std::string type = requireStringMember(def, "type", "asset type");
        embeddedAssets.emplace(type, std::make_pair(assetVersionOf(def), dumpValue(def)));
        const NodeRegistry& registry = NodeRegistry::instance();
        if (registry.assetText(type) && assetVersionOf(def) <= registry.assetVersion(type)) continue;  // registered wins unless the file's copy is newer
        registerAssetValue(def, dumpValue(def));
    }
}

void loadFromValue(Network& net, const json5::value& root) {
    lastWarnings.clear();
    embeddedAssets.clear();
    if (!root.is_object()) fail("the root must be an object");
    if (requireStringMember(root, "format", "format") != graphFormat) fail("not a jitnodes graph (format is not 'jitnodes')");
    const int version = static_cast<int>(requireNumberMember(root, "version", "version"));
    if (version != formatVersion) fail("unsupported version " + std::to_string(version) + " (this build reads version " + std::to_string(formatVersion) + ")");
    registerEmbeddedAssets(root);
    loadGraphBody(net, root);
}

// Creates a fresh instance of an asset from its definition.
std::unique_ptr<Node> instantiateAsset(const std::string& type, const std::string& text) {
    json5::document doc;
    if (json5::from_string(text, doc)) fail("stored definition of asset '" + type + "' is corrupt");
    auto node = std::make_unique<AssetNode>(type, static_cast<int>(requireNumberMember(doc, "inputs", "asset inputs")));
    auto params = std::make_shared<std::vector<AssetParam>>(readAssetParams(doc));
    for (const AssetParam& p : *params) {
        if (p.ramp) node->addSpareRamp(p.name, p.defaultRamp);
        else node->addSpareFloat(p.name, p.defaultValue);
    }
    node->setParams(std::move(params));
    json5::value graph;
    if (!member(doc, "graph", graph)) fail("asset '" + type + "' has no graph");
    loadGraphBody(node->network(), graph);
    node->setRevision(NodeRegistry::instance().assetRevision(type));
    node->setVersion(NodeRegistry::instance().assetVersion(type));
    return node;
}

// With commit false everything is checked (and assets the definition embeds are registered, as when a graph file is loaded) but this asset is not.
void registerAssetValue(const json5::value& def, const std::string& text, bool commit) {
    if (!def.is_object()) fail("an asset definition must be an object");
    if (requireStringMember(def, "format", "asset format") != assetFormat) fail("not a jitnodes asset (format is not 'jitnodes-asset')");
    const int version = static_cast<int>(requireNumberMember(def, "version", "asset version"));
    if (version != formatVersion) fail("unsupported asset version " + std::to_string(version));
    const std::string type = requireStringMember(def, "type", "asset type");
    if (type.empty()) fail("asset type must not be empty");
    const int inputs = static_cast<int>(requireNumberMember(def, "inputs", "asset inputs"));
    if (inputs < 0 || inputs > 16) fail("asset inputs must be between 0 and 16");
    json5::value graph;
    if (!member(def, "graph", graph) || !graph.is_object()) fail("asset '" + type + "' needs a graph object");

    NodeRegistry& registry = NodeRegistry::instance();
    registerEmbeddedAssets(def);
    if (registry.has(type) && !registry.assetText(type)) fail("asset type '" + type + "' conflicts with a built-in node type");

    // Validate by building one instance before replacing anything.
    instantiateAsset(type, text);
    std::map<std::string, std::string> renames;
    for (auto [from, to] : json5::object_view(def["renames"])) renames[std::string(from)] = requireString(to, std::string("renames.") + std::string(from));
    if (!commit) return;
    const auto textMember = [&def](const char* key) {
        json5::value v;
        return member(def, key, v) && v.is_string() ? std::string(v.get_c_str()) : std::string();
    };
    NodeTypeInfo info;
    info.description = textMember("description");
    info.icon = textMember("icon");
    info.author = textMember("author");
    info.version = assetVersionOf(def);
    info.created = textMember("created");
    info.modified = textMember("modified");
    info.help = textMember("help");
    json5::value tags;
    if (member(def, "tags", tags) && json5::array_view(tags).is_valid()) {
        for (const json5::value& tag : json5::array_view(tags)) {
            if (tag.is_string()) {
                info.tags.emplace_back(tag.get_c_str());
            }
        }
    }
    registry.registerType(type, [type, shared = std::make_shared<const std::string>(text)] { return instantiateAsset(type, *shared); },
                          std::move(info));
    registry.setAssetText(type, text, assetVersionOf(def));
    registry.setAssetRenames(type, std::move(renames));
}

}  // namespace

json5::value saveNetworkValue(json5::builder& b, const Network& net, bool includeTime) {
    b.push_object();
    b["format"] = b.new_string(graphFormat);
    b["version"] = json5::value(formatVersion);
    std::set<std::string> assets;
    collectAssets(net, assets);
    if (!assets.empty()) b["assets"] = writeAssets(b, assets);
    writeGraphFields(b, net, includeTime);
    return b.pop();
}

std::string saveNetwork(const Network& net, bool includeTime, bool compact) {
    json5::document doc;
    json5::builder b(doc);
    saveNetworkValue(b, net, includeTime);
    return dump(doc, compact);
}

void loadNetworkValue(Network& net, const json5::value& graph, bool checkFirst) {
    if (checkFirst) {
        Network scratch(1);
        loadFromValue(scratch, graph);  // validates everything before touching net
    }
    loadFromValue(net, graph);
}

void loadNetwork(Network& net, const std::string& text) {
    json5::document doc;
    const json5::error err = json5::from_string(text, doc);
    if (err) {
        fail(std::string("parse error at line ") + std::to_string(err.line) + ", column " + std::to_string(err.column) + ": " +
             json5::error::type_string[err.type]);
    }
    loadNetworkValue(net, doc);
}

std::string saveAsset(const Network& net, NodeId subnet, const std::string& typeName, int assetVersion) {
    const Node& n = net.node(subnet);
    const Network* child = n.childNetwork();
    if (!child) throw std::runtime_error("node '" + n.name() + "' is not a subnet");
    if (typeName.empty()) throw std::runtime_error("asset type name must not be empty");

    json5::document doc;
    json5::builder b(doc);
    b.push_object();
    b["format"] = b.new_string(assetFormat);
    b["version"] = json5::value(formatVersion);
    b["type"] = b.new_string(typeName);
    b["assetVersion"] = json5::value(assetVersion);
    b["inputs"] = json5::value(n.inputCount());
    b.push_object();
    for (const std::string& name : n.spareNames()) b[name] = floatValue(n.baseFloat(name));
    b["promote"] = b.pop();
    // "promote" holds numbers only; with a ramp among them the full list is written.
    if (!n.spareRampNames().empty()) {
        std::vector<AssetParam> params;
        for (const std::string& name : n.spareNames()) {
            AssetParam p;
            p.name = name;
            p.defaultValue = n.baseFloat(name);
            params.push_back(std::move(p));
        }
        for (const std::string& name : n.spareRampNames()) {
            AssetParam p;
            p.name = name;
            p.ramp = true;
            p.defaultRamp = n.getString(name);
            params.push_back(std::move(p));
        }
        b["params"] = writeAssetParams(b, params);
    }
    std::set<std::string> assets;
    collectAssets(*child, assets);
    assets.erase(typeName);
    if (!assets.empty()) b["assets"] = writeAssets(b, assets);
    b.push_object();
    writeGraphFields(b, *child, false);
    b["graph"] = b.pop();
    b.pop();
    return dump(doc);
}

void registerAsset(const std::string& definitionText) {
    json5::document doc;
    const json5::error err = json5::from_string(definitionText, doc);
    if (err) {
        fail(std::string("asset parse error at line ") + std::to_string(err.line) + ", column " + std::to_string(err.column) + ": " +
             json5::error::type_string[err.type]);
    }
    registerAssetValue(doc, definitionText, true);
}

std::string checkAsset(const std::string& definitionText) {
    try {
        json5::document doc;
        const json5::error err = json5::from_string(definitionText, doc);
        if (err) {
            fail(std::string("asset parse error at line ") + std::to_string(err.line) + ", column " + std::to_string(err.column) + ": " +
                 json5::error::type_string[err.type]);
        }
        registerAssetValue(doc, definitionText, false);
    } catch (const std::runtime_error& e) {
        return e.what();
    }
    return {};
}

void loadGraphText(Network& net, const std::string& graphText) {
    json5::document doc;
    const json5::error err = json5::from_string(graphText, doc);
    if (err) {
        fail(std::string("parse error at line ") + std::to_string(err.line) + ", column " + std::to_string(err.column) + ": " + json5::error::type_string[err.type]);
    }
    loadGraphBody(net, doc);
}

std::vector<AssetParam> readAssetParams(const json5::value& def) {
    std::vector<AssetParam> out;
    json5::value list;
    if (member(def, "params", list)) {
        const json5::array_view items(list);
        if (!items.is_valid()) fail("asset params must be an array");
        for (const json5::value& item : items) {
            if (!item.is_object()) fail("each asset parameter must be an object");
            AssetParam p;
            p.name = requireStringMember(item, "name", "asset parameter name");
            json5::value v;
            if (member(item, "label", v)) p.label = requireString(v, "asset parameter label");
            if (member(item, "kind", v)) p.ramp = requireString(v, "asset parameter kind") == "ramp";
            if (p.ramp) {
                p.defaultRamp = Ramp().toText();
                if (member(item, "default", v)) p.defaultRamp = requireString(v, "asset parameter default");
            } else if (member(item, "default", v)) {
                p.defaultValue = static_cast<float>(requireNumber(v, "asset parameter default"));
            }
            if (member(item, "min", v)) p.minimum = static_cast<float>(requireNumber(v, "asset parameter min"));
            if (member(item, "max", v)) p.maximum = static_cast<float>(requireNumber(v, "asset parameter max"));
            if (member(item, "step", v)) p.step = static_cast<float>(requireNumber(v, "asset parameter step"));
            if (member(item, "group", v)) p.group = requireString(v, "asset parameter group");
            if (member(item, "tooltip", v)) p.tooltip = requireString(v, "asset parameter tooltip");
            out.push_back(std::move(p));
        }
        return out;
    }
    for (auto [name, value] : json5::object_view(def["promote"])) {
        AssetParam p;
        p.name = std::string(name);
        p.defaultValue = static_cast<float>(requireNumber(value, std::string("promote.") + std::string(name)));
        out.push_back(std::move(p));
    }
    return out;
}

json5::value writeAssetParams(json5::builder& b, const std::vector<AssetParam>& params) {
    b.push_array();
    for (const AssetParam& p : params) {
        b.push_object();
        b["name"] = b.new_string(p.name);
        if (!p.label.empty()) b["label"] = b.new_string(p.label);
        if (p.ramp) {
            b["kind"] = b.new_string("ramp");
            b["default"] = b.new_string(p.defaultRamp);
        } else {
            b["default"] = floatValue(p.defaultValue);
        }
        if (p.minimum) b["min"] = floatValue(*p.minimum);
        if (p.maximum) b["max"] = floatValue(*p.maximum);
        if (p.step != 0.0f) b["step"] = floatValue(p.step);
        if (!p.group.empty()) b["group"] = b.new_string(p.group);
        if (!p.tooltip.empty()) b["tooltip"] = b.new_string(p.tooltip);
        b += b.pop();
    }
    return b.pop();
}

namespace {

std::string readFile(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) throw std::runtime_error("cannot open '" + path + "'");
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

void writeFile(const std::string& path, const std::string& text) {
    std::ofstream out(path, std::ios::binary);
    if (!out) throw std::runtime_error("cannot open '" + path + "' for writing");
    out << text;
    if (!out) throw std::runtime_error("failed writing '" + path + "'");
}

}  // namespace

void saveAssetToFile(const Network& net, NodeId subnet, const std::string& typeName, const std::string& path, int assetVersion) {
    writeFile(path, saveAsset(net, subnet, typeName, assetVersion));
}

void registerAssetFromFile(const std::string& path) { registerAsset(readFile(path)); }

namespace {

void copyFloatParameter(const Node& from, const std::string& fromName, Node& to, const std::string& toName) {
    to.setFloat(toName, from.baseFloat(fromName));
    to.setParamTags(toName, from.userParamTags(fromName));
    if (!from.expression(fromName).empty()) to.setExpression(toName, from.expression(fromName));
    else if (!from.keyframes(fromName).empty()) to.setKeyframes(toName, from.keyframes(fromName));
    for (const std::uint32_t layer : from.animLayersOf(fromName)) {
        if (!from.layerExpression(fromName, layer).empty()) {
            to.setLayerExpression(toName, layer, from.layerExpression(fromName, layer));
        } else {
            to.setLayerKeyframes(toName, layer, from.layerKeyframes(fromName, layer));
        }
    }
}

// A parameter that the asset renamed since `from` was built goes to its new name (a chain a -> b -> c is followed); one that still has a
// parameter of its own name is left to the same-name transfer.
void applyAssetRenames(const Node& from, Node& to) {
    const std::map<std::string, std::string>* renames = NodeRegistry::instance().assetRenames(to.typeName());
    if (!renames) return;
    for (const std::string& oldName : from.floatNames()) {
        if (to.hasFloat(oldName)) continue;
        std::string target = oldName;
        for (int hops = 0; hops < 16; ++hops) {
            const auto step = renames->find(target);
            if (step == renames->end()) break;
            target = step->second;
            if (to.hasFloat(target)) break;
        }
        if (target != oldName && to.hasFloat(target)) copyFloatParameter(from, oldName, to, target);
    }
    for (const std::string& oldName : from.spareRampNames()) {
        if (to.hasString(oldName)) continue;
        std::string target = oldName;
        for (int hops = 0; hops < 16; ++hops) {
            const auto step = renames->find(target);
            if (step == renames->end()) break;
            target = step->second;
            if (to.hasString(target)) break;
        }
        if (target != oldName && to.isSpareRamp(target)) to.setString(target, from.getString(oldName));
    }
}

}  // namespace

void copyNodeParameters(const Node& from, Node& to, bool addMissing) {
    for (const std::string& name : from.floatNames()) {
        if (!to.hasFloat(name)) {
            if (!addMissing) continue;
            to.addSpareFloat(name, 0.0f);
        }
        copyFloatParameter(from, name, to, name);
    }
    if (addMissing) {
        for (const std::string& name : from.spareRampNames()) {
            if (!to.hasString(name)) to.addSpareRamp(name, from.getString(name));
        }
    }
    const std::vector<std::string> kept = to.stringNames();
    for (const std::string& name : from.stringNames())
        if (std::find(kept.begin(), kept.end(), name) != kept.end()) to.setString(name, from.getString(name));
}

namespace {

void transferParameters(const Node& from, Node& to) {
    to.setTags(from.tags());
    for (const std::string& name : from.floatNames()) {
        if (!to.hasFloat(name)) continue;
        copyFloatParameter(from, name, to, name);
    }
    if (dynamic_cast<const AssetNode*>(&to)) applyAssetRenames(from, to);
    const std::vector<std::string> kept = to.stringNames();
    for (const std::string& name : from.stringNames())
        if (std::find(kept.begin(), kept.end(), name) != kept.end()) to.setString(name, from.getString(name));
    for (const std::string& name : from.geometryNames())
        if (to.hasGeometryParam(name)) to.setGeometryParam(name, from.geometryParam(name));
    if (from.hasTransformOffset() && to.hasTransformOffset()) {
        to.setTransformOffset(from.transformOffset());
    }
}

bool isOutdated(const Node& n, const std::string& typeName) {
    const auto* asset = dynamic_cast<const AssetNode*>(&n);
    return asset && (typeName.empty() || n.typeName() == typeName) && asset->revision() != NodeRegistry::instance().assetRevision(n.typeName());
}

size_t updateAssetsIn(Network& net, const std::string& typeName) {
    requireStack("the graph");
    size_t count = 0;
    for (NodeId id : net.nodeIds()) {
        Node& n = net.node(id);
        if (isOutdated(n, typeName)) {
            std::unique_ptr<Node> fresh = NodeRegistry::instance().create(n.typeName());
            transferParameters(n, *fresh);
            std::vector<NodeId> inputs;
            for (int i = 0; i < n.inputCount(); ++i) inputs.push_back(net.inputOf(id, i));
            inputs.resize(static_cast<size_t>(fresh->inputCount()), invalidNodeId);

            const int fromVersion = dynamic_cast<const AssetNode&>(n).version();
            const int toVersion = dynamic_cast<const AssetNode&>(*fresh).version();
            const AssetMigrationFn* hook = NodeRegistry::instance().assetMigration(n.typeName());
            if (hook && fromVersion != toVersion) {
                AssetUpgrade upgrade{fromVersion, toVersion, n, *fresh, std::move(inputs)};
                try {
                    (*hook)(upgrade);
                } catch (const std::runtime_error& e) {
                    throw std::runtime_error("asset migration of '" + n.name() + "' (" + n.typeName() + "): " + e.what());
                }
                inputs = std::move(upgrade.inputs);
            }
            net.replaceNode(id, std::move(fresh), &inputs);
            ++count;
        } else if (Network* child = n.childNetwork()) {
            count += updateAssetsIn(*child, typeName);
        }
    }
    return count;
}

size_t countOutdated(const Network& net, const std::string& typeName) {
    requireStack("the graph");
    size_t count = 0;
    for (NodeId id : net.nodeIds()) {
        const Node& n = net.node(id);
        if (isOutdated(n, typeName)) ++count;
        else if (const Network* child = n.childNetwork()) count += countOutdated(*child, typeName);
    }
    return count;
}

}  // namespace

size_t updateAssetInstances(Network& net, const std::string& typeName) { return updateAssetsIn(net, typeName); }

void unlockAssetInstance(Network& net, NodeId id) {
    const Node& old = net.node(id);
    if (!dynamic_cast<const AssetNode*>(&old)) throw std::runtime_error("node '" + old.name() + "' is not an asset instance");
    static const char* subnetTypes[] = {"subnet0", "subnet", "subnet2", "subnet3", "subnet4"};
    if (old.inputCount() < 0 || old.inputCount() > 4) throw std::runtime_error("subnets have at most four inputs; '" + old.name() + "' has " + std::to_string(old.inputCount()));

    std::unique_ptr<Node> fresh = NodeRegistry::instance().create(subnetTypes[old.inputCount()]);
    auto* subnet = dynamic_cast<SubnetNode*>(fresh.get());
    json5::document doc;
    if (json5::from_string(saveAsset(net, id, "unlocked"), doc)) fail("could not copy the asset contents");
    json5::value graph;
    if (!member(doc, "graph", graph)) fail("the asset has no graph");
    loadGraphBody(subnet->network(), graph);
    for (const std::string& name : old.spareNames()) subnet->addSpareFloat(name, 0.0f);
    for (const std::string& name : old.spareRampNames()) subnet->addSpareRamp(name, old.getString(name));
    transferParameters(old, *fresh);

    std::vector<NodeId> inputs;
    for (int i = 0; i < old.inputCount(); ++i) inputs.push_back(net.inputOf(id, i));
    net.replaceNode(id, std::move(fresh), &inputs);
}

size_t outdatedAssetInstances(const Network& net, const std::string& typeName) { return countOutdated(net, typeName); }

SnapshotInputs::SnapshotInputs(const std::vector<NodeId>& inputs, const SnapshotInputs* previous) {
    if (inputs.size() <= kBlock) {
        few_ = inputs;
        return;
    }
    auto blocks = std::make_shared<std::vector<std::shared_ptr<const Block>>>();
    blocks->reserve((inputs.size() + kBlock - 1) / kBlock);
    for (std::size_t at = 0; at < inputs.size(); at += kBlock) {
        const auto first = inputs.begin() + static_cast<std::ptrdiff_t>(at);
        const auto last = inputs.begin() + static_cast<std::ptrdiff_t>(std::min(at + kBlock, inputs.size()));
        const std::size_t index = blocks->size();
        const Block* old = previous && previous->blocks_ && index < previous->blocks_->size() ? (*previous->blocks_)[index].get() : nullptr;
        if (old && std::equal(first, last, old->begin(), old->end())) {
            blocks->push_back((*previous->blocks_)[index]);
        } else {
            blocks->push_back(std::make_shared<const Block>(first, last));
        }
    }
    blocks_ = std::move(blocks);
}

bool SnapshotInputs::operator==(const SnapshotInputs& o) const {
    if (!blocks_ || !o.blocks_) {
        return !blocks_ && !o.blocks_ && few_ == o.few_;
    }
    if (blocks_ == o.blocks_) {
        return true;
    }
    if (blocks_->size() != o.blocks_->size()) {
        return false;
    }
    for (std::size_t i = 0; i < blocks_->size(); ++i) {
        if ((*blocks_)[i] != (*o.blocks_)[i] && *(*blocks_)[i] != *(*o.blocks_)[i]) {
            return false;
        }
    }
    return true;
}

bool SnapshotInputs::operator==(const std::vector<NodeId>& inputs) const {
    if (!blocks_) {
        return few_ == inputs;
    }
    if (size() != inputs.size()) {
        return false;
    }
    auto at = inputs.begin();
    for (const std::shared_ptr<const Block>& block : *blocks_) {
        if (!std::equal(block->begin(), block->end(), at)) {
            return false;
        }
        at += static_cast<std::ptrdiff_t>(block->size());
    }
    return true;
}

std::size_t SnapshotInputs::unsharedBytes(const SnapshotInputs* other) const {
    std::size_t bytes = few_.capacity() * sizeof(NodeId);
    if (!blocks_ || (other && other->blocks_ == blocks_)) {
        return bytes;
    }
    bytes += sizeof(*blocks_) + blocks_->capacity() * sizeof((*blocks_)[0]);
    for (std::size_t i = 0; i < blocks_->size(); ++i) {
        if (!other || !sharesBlockWith(*other, i * kBlock)) {
            bytes += sizeof(Block) + (*blocks_)[i]->capacity() * sizeof(NodeId);
        }
    }
    return bytes;
}

namespace {

// One level of snapshotNetwork. `allowPartial`: start from `previous` and redo only the nodes its network logged as touched since (adds,
// removes and wiring are logged too, and a subnet is touched by any edit inside it), plus the asset instances.
GraphSnapshot snapshotLevel(const Network& net, const GraphSnapshot* previous, bool allowPartial) {
    GraphSnapshot snap;
    std::vector<NodeId> redo;
    bool partial = false;
    if (allowPartial && previous && previous->incremental && net.touchedSince(previous->touchMark, redo)) {
        partial = true;
        snap.nodes = previous->nodes;
        if (previous->volatileNodes) redo.insert(redo.end(), previous->volatileNodes->begin(), previous->volatileNodes->end());
        std::sort(redo.begin(), redo.end());
        redo.erase(std::unique(redo.begin(), redo.end()), redo.end());
    }
    snap.display = net.displayNode();
    snap.imageDisplay = net.imageDisplayNode();
    snap.fps = net.fps();
    snap.topology = net.topologyRevision();
    snap.touchMark = net.touchRevision();
    snap.incremental = true;
    std::vector<NodeId> volatileNodes;
    if (partial && previous->topology != net.topologyRevision()) {
        // Nodes were added or removed: the asset instances are found again among those redone, the removed ones leave.
        if (previous->volatileNodes) {
            for (const NodeId id : *previous->volatileNodes) {
                if (net.hasNode(id) && !std::binary_search(redo.begin(), redo.end(), id)) volatileNodes.push_back(id);
            }
        }
    }
    std::vector<NodeId> inputs;
    for (NodeId id : partial ? redo : net.nodeIds()) {
        if (!net.hasNode(id)) {
            snap.nodes.erase(id);   // removed since the previous snapshot
            continue;
        }
        const Node& n = net.node(id);
        NodeSnapshot s;
        std::vector<std::string> spare = n.spareNames();
        inputs.clear();
        for (int i = 0; i < n.inputCount(); ++i) inputs.push_back(net.inputOf(id, i));

        const NodeSnapshot* old = nullptr;
        if (previous) {
            auto it = previous->nodes.find(id);
            if (it != previous->nodes.end()) old = &it->second;
        }
        const NodeMeta* had = old ? old->meta.get() : nullptr;
        if (had && had->type == n.typeName() && had->name == n.name() && had->spare == spare && had->inputs == inputs) {
            s.meta = old->meta;
        } else {
            s.meta = std::make_shared<const NodeMeta>(NodeMeta{n.typeName(), n.name(), std::move(spare), SnapshotInputs(inputs, had ? &had->inputs : nullptr)});
        }
        // Edits inside a subnet do not touch the container node, so its contents are snapshotted separately (and are not part of its text).
        const Network* child = n.childNetwork();
        const bool ownsChild = child != nullptr && !n.isAssetInstance();
        s.revision = n.revision();
        if (old && old->revision == s.revision) {
            s.state = old->state;
        } else {
            std::shared_ptr<const Node> state = n.clone();
            if (old && old->state->hasSameStateAs(*state)) s.state = old->state;
            else s.state = std::move(state);
        }
        if (ownsChild) {
            GraphSnapshot inner = snapshotNetwork(*child, old ? old->child.get() : nullptr);
            // An unchanged child keeps the snapshot it had, so a step that walks many subnets keeps no new copy of each.
            if (old && old->child && sameGraph(*old->child, inner)) s.child = old->child;
            else s.child = std::make_shared<const GraphSnapshot>(std::move(inner));
        }
        if (child != nullptr && !ownsChild) volatileNodes.push_back(id);   // an owned child's edits are logged as touches of its subnet
        snap.nodes.set(id, std::move(s));
    }
    if (partial && previous->topology == net.topologyRevision()) {
        snap.volatileNodes = previous->volatileNodes;   // the same topology: the same asset instances
    } else {
        std::sort(volatileNodes.begin(), volatileNodes.end());
        volatileNodes.erase(std::unique(volatileNodes.begin(), volatileNodes.end()), volatileNodes.end());
        if (previous && previous->volatileNodes && *previous->volatileNodes == volatileNodes) {
            snap.volatileNodes = previous->volatileNodes;
        } else if (!volatileNodes.empty()) {
            snap.volatileNodes = std::make_shared<const std::vector<NodeId>>(std::move(volatileNodes));
        }
    }
    if (previous) snap.nodes.shareUnchanged(previous->nodes);
    return snap;
}

}  // namespace

GraphSnapshot snapshotNetwork(const Network& net, const GraphSnapshot* previous) {
    GraphSnapshot snap = snapshotLevel(net, previous, true);
    if (snap.nodes.size() != net.nodeCount()) {
        snap = snapshotLevel(net, previous, false);   // the log missed a change: walk every node (still sharing what is unchanged)
    }
    if (net.parent() == nullptr) {
        snap.animLayers = net.sharedAnimLayers();
        snap.activeAnimLayer = net.activeAnimLayer();
    }
    return snap;
}

namespace {

void collectAnimLayers(const Node& n, std::set<std::uint32_t>& used) {
    for (const std::string& param : n.floatNames()) {
        for (const std::uint32_t layer : n.animLayersOf(param)) {
            used.insert(layer);
        }
    }
    if (const Network* child = n.childNetwork()) {
        for (const NodeId id : child->nodeIds()) {
            collectAnimLayers(child->node(id), used);
        }
    }
}

void remapAnimLayersIn(Node& n, const std::map<std::uint32_t, std::uint32_t>& ids) {
    n.remapAnimLayers(ids);
    Network* child = n.childNetwork();
    if (child == nullptr || n.isAssetInstance()) {
        return;
    }
    for (const NodeId id : child->nodeIds()) {
        remapAnimLayersIn(child->node(id), ids);
    }
}

// The id in net's table of each of a clip's layers: the same id when it has the same name there, else the layer of that name, else a new
// layer like it (mode, weight, weight keys and colour; never muted, soloed or locked).
std::map<std::uint32_t, std::uint32_t> adoptAnimLayers(Network& net, const std::vector<AnimLayer>& layers) {
    std::map<std::uint32_t, std::uint32_t> ids;
    for (const AnimLayer& layer : layers) {
        const AnimLayer* same = net.findAnimLayer(layer.id);
        if (same != nullptr && same->name == layer.name) {
            ids[layer.id] = layer.id;
            continue;
        }
        std::uint32_t id = net.animLayerId(layer.name);
        if (id == 0) {
            id = net.addAnimLayer(layer.name, layer.mode);
            net.setAnimLayerWeight(id, layer.weight);
            if (!layer.weightKeys.empty()) {
                net.setAnimLayerWeightKeys(id, layer.weightKeys);
            }
            if (layer.colour != 0) {
                net.setAnimLayerColour(id, layer.colour);
            }
        }
        ids[layer.id] = id;
    }
    return ids;
}

}  // namespace

NodeClip copyNode(const Network& net, NodeId id) {
    const Node& n = net.node(id);
    NodeClip clip;
    clip.type = n.typeName();
    clip.name = n.name();
    for (int i = 0; i < n.inputCount(); ++i) {
        const NodeId in = net.inputOf(id, i);
        clip.inputNames.push_back(in == invalidNodeId ? std::string() : net.node(in).name());
    }
    json5::document doc;
    json5::builder b(doc);
    writeNode(b, net, id, false);
    clip.text = std::make_shared<const std::string>(dump(doc));
    std::set<std::uint32_t> used;
    collectAnimLayers(n, used);
    for (const AnimLayer& layer : net.animLayers()) {
        if (used.count(layer.id) != 0) {
            clip.animLayers.push_back(layer);
        }
    }
    return clip;
}

std::string clipsToText(const std::vector<NodeClip>& clips) {
    json5::document doc;
    json5::builder b(doc);
    b.push_object();
    b["format"] = b.new_string(clipFormat);
    b["version"] = json5::value(formatVersion);
    b.push_array();
    for (const NodeClip& clip : clips) {
        json5::document body;
        if (json5::from_string(*clip.text, body)) fail("the copied node is corrupt");
        b.push_object();
        b["type"] = b.new_string(clip.type);
        b["name"] = b.new_string(clip.name);
        if (!clip.inputNames.empty()) {
            b.push_array();
            for (const std::string& name : clip.inputNames) b += b.new_string(name);
            b["inputs"] = b.pop();
        }
        if (!clip.animLayers.empty()) {
            b["animLayers"] = writeAnimLayerList(b, clip.animLayers);
        }
        b["body"] = copyValue(b, body);
        b += b.pop();
    }
    b["nodes"] = b.pop();
    b.pop();
    return dump(doc);
}

std::vector<NodeClip> clipsFromText(const std::string& text) {
    std::vector<NodeClip> clips;
    json5::document doc;
    if (json5::from_string(text, doc) || !doc.is_object()) return clips;
    json5::value format;
    if (!member(doc, "format", format) || !format.is_string() || std::string(format.get_c_str()) != clipFormat) return clips;
    if (static_cast<int>(requireNumberMember(doc, "version", "clip version")) != formatVersion) fail("unsupported clip version");
    json5::value nodes;
    if (!member(doc, "nodes", nodes) || !nodes.is_array()) fail("a clip needs a nodes array");
    for (const json5::value& nv : json5::array_view(nodes)) {
        if (!nv.is_object()) fail("a clipped node must be an object");
        NodeClip clip;
        clip.type = requireStringMember(nv, "type", "clip type");
        clip.name = requireStringMember(nv, "name", "clip name");
        json5::value inputs, body;
        if (member(nv, "inputs", inputs)) {
            if (!inputs.is_array()) fail("a clipped node's inputs must be an array");
            for (const json5::value& in : json5::array_view(inputs)) clip.inputNames.push_back(requireString(in, "a clip input"));
        }
        json5::value layers;
        if (member(nv, "animLayers", layers)) {
            clip.animLayers = readAnimLayerList(layers, "a clip's animLayers");
        }
        if (!member(nv, "body", body) || !body.is_object()) fail("a clipped node needs a body object");
        clip.text = std::make_shared<const std::string>(dumpValue(body));
        clips.push_back(std::move(clip));
    }
    return clips;
}

// Authored geometry may carry shape keys stamped with the node's own key (a drawn stroke). A key whose last uid is `oldUid` was the node's
// own and is stamped again with its new key, keeping a "#local" part; any other key is left as it is.
static void restampOwnShapeKeys(const Network& net, Node& n, const std::string& oldUid) {
    for (const std::string& name : n.geometryNames()) {
        const GeometryHandle& held = n.geometryParam(name);
        if (!held || !held->hasShapeKeys()) {
            continue;
        }
        std::shared_ptr<Geometry> restamped;
        for (size_t prim = 0; prim < held->primitiveCount(); ++prim) {
            const std::string& key = held->shapeKey(prim);
            const size_t hash = std::min(key.find('#'), key.size());
            const size_t slash = key.rfind('/', hash == 0 ? 0 : hash - 1);
            const size_t start = slash == std::string::npos || slash >= hash ? 0 : slash + 1;
            if (key.empty() || key.compare(start, hash - start, oldUid) != 0) {
                continue;
            }
            if (!restamped) {
                restamped = std::make_shared<Geometry>(*held);
            }
            restamped->setShapeKey(prim, net.keyPrefix() + n.uidText() + key.substr(hash));
        }
        if (restamped) {
            n.setGeometryParam(name, restamped);
        }
    }
}

// A pasted node is a new node, so it and everything inside a pasted subnet takes a fresh uid instead of the copied one, and the shape keys
// its authored geometry stamped with the old uid follow.
static void renewUids(Network& net, Node& n) {
    const std::string oldUid = n.uidText();
    n.setUid(0);
    restampOwnShapeKeys(net, n, oldUid);
    Network* child = n.childNetwork();
    if (child == nullptr || n.isAssetInstance()) return;
    for (NodeId id : child->nodeIds()) renewUids(*child, child->node(id));
}

const std::vector<std::string>& loadWarnings() { return lastWarnings; }

std::vector<NodeId> pasteNodes(Network& net, const std::vector<NodeClip>& clips) {
    lastWarnings.clear();
    std::vector<NodeId> created;
    const std::shared_ptr<const std::vector<AnimLayer>> layersBefore = net.sharedAnimLayers();
    try {
        std::map<std::string, size_t> indexOf;
        std::map<std::string, std::string> renames;
        for (size_t i = 0; i < clips.size(); ++i) {
            json5::document doc;
            if (json5::from_string(*clips[i].text, doc)) fail("the copied node is corrupt");
            const NodeId id = net.addNode(clips[i].type, net.uniqueName(clips[i].name));
            created.push_back(id);
            const std::map<std::string, std::string> spareRenames = readNodeBody(net.node(id), doc, true);
            readNodeGraph(net.node(id), doc);
            followSpareRenames(net.node(id), spareRenames);
            renewUids(net, net.node(id));
            if (!clips[i].animLayers.empty()) {
                remapAnimLayersIn(net.node(id), adoptAnimLayers(net, clips[i].animLayers));
            }
            indexOf[clips[i].name] = i;
            if (net.node(id).name() != clips[i].name) renames[clips[i].name] = net.node(id).name();
        }
        for (size_t i = 0; i < clips.size(); ++i) {
            if (!renames.empty()) net.rewriteReferences(created[i], renames);
            for (size_t slot = 0; slot < clips[i].inputNames.size(); ++slot) {
                const std::string& source = clips[i].inputNames[slot];
                if (source.empty()) continue;
                const auto inside = indexOf.find(source);
                const NodeId from = inside != indexOf.end() ? created[inside->second] : net.findNode(source);
                if (from != invalidNodeId && static_cast<int>(slot) < net.node(created[i]).inputCount()) net.connect(from, created[i], static_cast<int>(slot));
            }
        }
    } catch (...) {
        for (NodeId id : created) net.removeNode(id);
        if (net.sharedAnimLayers() != layersBefore) {
            net.setAnimLayers(*layersBefore);
        }
        throw;
    }
    return created;
}

namespace {

bool sameState(const NodeSnapshot& a, const NodeSnapshot& b) { return a.state == b.state || a.state->hasSameStateAs(*b.state); }

bool sameMeta(const NodeSnapshot& a, const NodeSnapshot& b) {
    return a.meta == b.meta || (a.meta->type == b.meta->type && a.meta->name == b.meta->name && a.meta->spare == b.meta->spare);
}

bool sameInputs(const NodeSnapshot& a, const NodeSnapshot& b) { return a.meta == b.meta || a.meta->inputs == b.meta->inputs; }

}  // namespace

bool sameGraph(const GraphSnapshot& a, const GraphSnapshot& b);

namespace {

bool sameChild(const NodeSnapshot& a, const NodeSnapshot& b) {
    if (a.child == b.child) return true;
    return a.child && b.child && sameGraph(*a.child, *b.child);
}

}  // namespace

namespace {

bool sameAnimLayers(const std::shared_ptr<const std::vector<AnimLayer>>& a, const std::shared_ptr<const std::vector<AnimLayer>>& b) {
    if (a == b) {
        return true;
    }
    const std::vector<AnimLayer> none;
    const std::vector<AnimLayer>& x = a ? *a : none;
    const std::vector<AnimLayer>& y = b ? *b : none;
    if (x.size() != y.size()) {
        return false;
    }
    for (std::size_t i = 0; i < x.size(); ++i) {
        if (!sameAnimLayer(x[i], y[i])) {
            return false;
        }
    }
    return true;
}

}  // namespace

bool sameGraph(const GraphSnapshot& a, const GraphSnapshot& b) {
    if (a.display != b.display || a.imageDisplay != b.imageDisplay || a.fps != b.fps || a.nodes.size() != b.nodes.size()) return false;
    if (!sameAnimLayers(a.animLayers, b.animLayers) || a.activeAnimLayer != b.activeAnimLayer) {
        return false;
    }
    const SnapshotNodes::Chunks& ca = a.nodes.chunks();
    const SnapshotNodes::Chunks& cb = b.nodes.chunks();
    if (ca.size() != cb.size()) return false;
    for (std::size_t i = 0; i < ca.size(); ++i) {
        if (ca[i].first != cb[i].first) return false;
        if (ca[i].second == cb[i].second) continue;
        const auto& ea = ca[i].second->entries;
        const auto& eb = cb[i].second->entries;
        if (ea.size() != eb.size()) return false;
        for (std::size_t k = 0; k < ea.size(); ++k) {
            if (ea[k].first != eb[k].first || !sameMeta(ea[k].second, eb[k].second) || !sameInputs(ea[k].second, eb[k].second) ||
                !sameState(ea[k].second, eb[k].second) || !sameChild(ea[k].second, eb[k].second))
                return false;
        }
    }
    return true;
}

std::size_t unsharedBytes(const GraphSnapshot& snapshot, const GraphSnapshot* other) {
    constexpr std::size_t kControl = 2 * sizeof(void*);   // what a shared_ptr allocates beside its object
    const SnapshotNodes::Chunks& chunks = snapshot.nodes.chunks();
    std::size_t bytes = sizeof(GraphSnapshot) + chunks.capacity() * sizeof(SnapshotNodes::Chunks::value_type);
    if (snapshot.volatileNodes && !(other && other->volatileNodes == snapshot.volatileNodes)) {
        bytes += kControl + sizeof(*snapshot.volatileNodes) + snapshot.volatileNodes->capacity() * sizeof(NodeId);
    }
    if (snapshot.animLayers && !(other && other->animLayers == snapshot.animLayers)) {
        bytes += kControl + sizeof(*snapshot.animLayers) + snapshot.animLayers->capacity() * sizeof(AnimLayer);
    }
    static const SnapshotNodes::Chunks none;
    const SnapshotNodes::Chunks& theirs = other ? other->nodes.chunks() : none;
    auto their = theirs.begin();
    for (const auto& [key, chunk] : chunks) {
        while (their != theirs.end() && their->first < key) {
            ++their;
        }
        const std::vector<SnapshotNodes::Entry>* had = nullptr;
        if (their != theirs.end() && their->first == key) {
            if (their->second == chunk) {
                continue;
            }
            had = &their->second->entries;
        }
        bytes += kControl + sizeof(SnapshotNodes::Chunk) + chunk->entries.capacity() * sizeof(SnapshotNodes::Entry);
        std::size_t k = 0;
        for (const auto& [id, node] : chunk->entries) {
            const NodeSnapshot* old = nullptr;
            if (had != nullptr) {
                while (k < had->size() && (*had)[k].first < id) {
                    ++k;
                }
                if (k < had->size() && (*had)[k].first == id) {
                    old = &(*had)[k].second;
                }
            }
            if (!old || old->state != node.state) {
                bytes += kControl + node.state->stateBytes(old ? old->state.get() : nullptr);
            }
            if (!old || old->meta != node.meta) {
                const NodeMeta& meta = *node.meta;
                bytes += kControl + sizeof(NodeMeta) + meta.inputs.unsharedBytes(old ? &old->meta->inputs : nullptr);
                for (const std::string& name : meta.spare) {
                    bytes += sizeof(std::string) + name.capacity();
                }
            }
            if (node.child && !(old && old->child == node.child)) {
                bytes += kControl + unsharedBytes(*node.child, old ? old->child.get() : nullptr);
            }
        }
    }
    return bytes;
}

RestoreStats restoreSnapshot(Network& net, const GraphSnapshot& target, const GraphSnapshot* current) {
    GraphSnapshot owned;
    if (!current) {
        owned = snapshotNetwork(net);
        current = &owned;
    }
    RestoreStats stats;
    std::vector<NodeId> toAdd, toUpdate;
    // Both snapshots are ordered by id, so one walk finds what was removed, added and changed without a lookup per node; a block of ids the
    // two share (same pointer) is skipped whole.
    static const std::vector<SnapshotNodes::Entry> noEntries;
    const auto diffEntries = [&](const std::vector<SnapshotNodes::Entry>& had, const std::vector<SnapshotNodes::Entry>& want) {
        std::size_t i = 0, j = 0;
        while (i < had.size() || j < want.size()) {
            if (j == want.size() || (i < had.size() && had[i].first < want[j].first)) {
                net.removeNode(had[i].first);
                ++stats.removed;
                ++i;
            } else if (i == had.size() || want[j].first < had[i].first) {
                toAdd.push_back(want[j].first);
                ++stats.added;
                ++j;
            } else {
                if (!sameMeta(had[i].second, want[j].second)) {
                    net.removeNode(had[i].first);
                    toAdd.push_back(had[i].first);
                    ++stats.rebuilt;
                } else if (!sameState(had[i].second, want[j].second) || !sameChild(had[i].second, want[j].second)) {
                    toUpdate.push_back(had[i].first);
                }
                ++i;
                ++j;
            }
        }
    };
    const SnapshotNodes::Chunks& hadChunks = current->nodes.chunks();
    const SnapshotNodes::Chunks& wantChunks = target.nodes.chunks();
    for (std::size_t i = 0, j = 0; i < hadChunks.size() || j < wantChunks.size();) {
        if (j == wantChunks.size() || (i < hadChunks.size() && hadChunks[i].first < wantChunks[j].first)) {
            diffEntries(hadChunks[i++].second->entries, noEntries);
        } else if (i == hadChunks.size() || wantChunks[j].first < hadChunks[i].first) {
            diffEntries(noEntries, wantChunks[j++].second->entries);
        } else {
            if (hadChunks[i].second != wantChunks[j].second) diffEntries(hadChunks[i].second->entries, wantChunks[j].second->entries);
            ++i;
            ++j;
        }
    }

    for (NodeId id : toAdd) {
        const NodeSnapshot& t = target.nodes.at(id);
        net.addNodeWithId(id, t.meta->type, t.meta->name);
        net.node(id).copyStateFrom(*t.state);
        if (t.child) restoreSnapshot(*net.node(id).childNetwork(), *t.child);
    }
    for (NodeId id : toUpdate) {
        const NodeSnapshot& t = target.nodes.at(id);
        Node& n = net.node(id);
        if (!sameState(current->nodes.at(id), t)) {
            n.copyStateFrom(*t.state);
        }
        if (t.child) restoreSnapshot(*n.childNetwork(), *t.child, current->nodes.at(id).child.get());
        ++stats.updated;
    }

    // A node whose meta, or a block of its inputs, is the very object `current` holds is wired as it already is: what was removed is no input in
    // `target`, what was added none in `current`. Only a rebuilt node is in both, and lost its wires.
    const bool wiringIntact = stats.rebuilt == 0;
    std::vector<std::tuple<NodeId, int, NodeId>> connects;
    const auto wire = [&](NodeId id, const NodeSnapshot& t, const NodeSnapshot* had) {
        const SnapshotInputs& wantedInputs = t.meta->inputs;
        const size_t slots = std::max(wantedInputs.size(), static_cast<size_t>(net.node(id).inputCount()));
        for (size_t i = 0; i < slots; ++i) {
            if (had && i % SnapshotInputs::kBlock == 0 && wantedInputs.sharesBlockWith(had->meta->inputs, i)) {
                i += SnapshotInputs::kBlock - 1;
                continue;
            }
            const NodeId wanted = i < wantedInputs.size() ? wantedInputs[i] : invalidNodeId;
            const NodeId live = net.inputOf(id, static_cast<int>(i));
            if (live == wanted) continue;
            if (live != invalidNodeId) net.disconnect(id, static_cast<int>(i));
            if (wanted != invalidNodeId) connects.emplace_back(wanted, static_cast<int>(i), id);
            ++stats.rewired;
        }
    };
    auto hadChunk = hadChunks.begin();
    for (const auto& [key, chunk] : wantChunks) {
        while (hadChunk != hadChunks.end() && hadChunk->first < key) {
            ++hadChunk;
        }
        const std::vector<SnapshotNodes::Entry>* had = nullptr;
        if (wiringIntact && hadChunk != hadChunks.end() && hadChunk->first == key) {
            if (hadChunk->second == chunk) {
                continue;
            }
            had = &hadChunk->second->entries;
        }
        std::size_t k = 0;
        for (const SnapshotNodes::Entry& entry : chunk->entries) {
            const NodeSnapshot* before = nullptr;
            if (had != nullptr) {
                while (k < had->size() && (*had)[k].first < entry.first) {
                    ++k;
                }
                if (k < had->size() && (*had)[k].first == entry.first) {
                    before = &(*had)[k].second;
                }
            }
            if (before == nullptr || before->meta != entry.second.meta) {
                wire(entry.first, entry.second, before);
            }
        }
    }
    for (const auto& [from, input, to] : connects) net.connect(from, to, input);

    if (target.animLayers && net.parent() == nullptr && !sameAnimLayers(target.animLayers, net.sharedAnimLayers())) {
        net.setAnimLayers(*target.animLayers);
    }
    if (target.animLayers && net.parent() == nullptr && net.activeAnimLayer() != target.activeAnimLayer) {
        net.setActiveAnimLayer(target.activeAnimLayer);
    }
    if (net.displayNode() != target.display) net.setDisplayNode(target.display);
    if (net.imageDisplayNode() != target.imageDisplay) {
        net.setImageDisplayNode(target.imageDisplay);
    }
    // A subnet takes its rate from the network around it when it cooks.
    if (net.parent() == nullptr && net.fps() != target.fps) {
        net.setFps(target.fps);
        for (NodeId id : net.nodeIds()) net.markDirty(id);
    }
    return stats;
}

void saveNetworkToFile(const Network& net, const std::string& path) { writeFile(path, saveNetwork(net)); }

void loadNetworkFromFile(Network& net, const std::string& path) { loadNetwork(net, readFile(path)); }

}  // namespace jitnodes
