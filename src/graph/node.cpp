#include "jitnodes/graph/node.h"

#include <algorithm>
#include <atomic>
#include <map>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <variant>

#include "jitnodes/graph/network.h"
#include "jitnodes/jit/exprParser.h"
#include "jitnodes/graph/paramPath.h"

namespace jitnodes {

namespace {
std::atomic<uint64_t> revisionCounter{0};
}

const std::vector<std::string>& transformParamNames() {
    static const std::vector<std::string> names = {"tx", "ty", "rot", "sx", "sy", "skew", "px", "py"};
    return names;
}

bool isTransformParam(const std::string& name) {
    const std::vector<std::string>& names = transformParamNames();
    return std::find(names.begin(), names.end(), name) != names.end();
}

float transformParamDefault(const std::string& name) { return name == "sx" || name == "sy" ? 1.0f : 0.0f; }

Matrix2D transformParamsMatrix(const Node& node) {
    TransformValues v;
    v.tx = node.getFloat("tx");
    v.ty = node.getFloat("ty");
    v.rot = node.getFloat("rot");
    v.sx = node.getFloat("sx");
    v.sy = node.getFloat("sy");
    v.skew = node.getFloat("skew");
    v.px = node.getFloat("px");
    v.py = node.getFloat("py");
    return transformValuesMatrix(v);
}

void Node::declareTransformParams() {
    for (const std::string& name : transformParamNames()) {
        declareFloat(name, transformParamDefault(name));
    }
    tagParam("sx", "unit:0.01");
    tagParam("sy", "unit:0.01");
    tagParam("sx", "combine:multiply");
    tagParam("sy", "combine:multiply");
    for (const char* length : {"tx", "ty", "px", "py"}) {
        tagParam(length, "quantity:length");
    }
    for (const char* angle : {"rot", "skew"}) {
        tagParam(angle, "quantity:angle");
    }
}

Node::Node(std::string typeName, int inputCount) : revision_(++revisionCounter), typeName_(std::move(typeName)), inputCount_(inputCount) {}

Node::~Node() = default;

GeometryHandle ValueNode::cook(CookContext&, const std::vector<GeometryHandle>&) {
    throw std::runtime_error(name() + ": a " + typeName() + " node cooks through cookValue");
}

Value Node::cookValue(CookContext& ctx, const std::vector<Value>& inputs) {
    std::vector<GeometryHandle> geometries;
    geometries.reserve(inputs.size());
    for (const Value& input : inputs) {
        geometries.push_back(input.geometry);
    }
    Value result;
    result.geometry = cook(ctx, geometries);
    return result;
}

std::string Node::uidText() const {
    if (uid_ == 0) return "0";
    std::string text;
    for (uint32_t v = uid_; v != 0; v /= 36) text.insert(text.begin(), "0123456789abcdefghijklmnopqrstuvwxyz"[v % 36]);
    return text;
}

void Node::setUid(uint32_t uid) {
    if (uid == 0 && network_ != nullptr) uid = network_->takeUid();
    else if (network_ != nullptr) network_->reserveUid(uid);
    if (uid == uid_) return;
    uid_ = uid;
    touch();
}

void Node::declareFloat(const std::string& name, float defaultValue) {
    FloatParam& p = floats_[name];
    p.value = p.resolved = defaultValue;
}

void Node::addSpareFloat(const std::string& name, float defaultValue) {
    if ((hasFloat(name) && !isSpare(name)) || hasString(name)) {
        throw std::runtime_error("parameter '" + name + "' already exists on " + typeName_);
    }
    declareFloat(name, defaultValue);
    spare_.insert(name);
    markChanged();
}

bool Node::removeSpareFloat(const std::string& name) {
    if (spare_.erase(name) == 0) {
        return false;
    }
    floats_.erase(name);
    rebuildReferences();
    touch();
    return true;
}

void Node::renameSpareFloat(const std::string& from, const std::string& to) {
    if (spare_.count(from) == 0) {
        throw std::runtime_error("'" + from + "' is not a spare parameter of '" + name_ + "'");
    }
    if (from == to) {
        return;
    }
    if (floats_.count(to) != 0) {
        throw std::runtime_error("parameter '" + to + "' already exists on '" + name_ + "'");
    }
    auto found = floats_.find(from);
    FloatParam moved = std::move(found->second);
    floats_.erase(from);
    floats_.insert({to, std::move(moved)});
    spare_.erase(from);
    spare_.insert(to);
    rebuildReferences();
    touch();
}

bool Node::floatMinimum(const std::string& name, float& value) const {
    (void)name;
    (void)value;
    return false;
}

bool Node::floatMaximum(const std::string& name, float& value) const {
    (void)name;
    (void)value;
    return false;
}

void Node::declareString(const std::string& name, const std::string& defaultValue) { strings_[name] = defaultValue; }

void Node::declareNodePath(const std::string& name) {
    strings_[name] = std::string();
    nodePathParams_.insert(name);
}

void Node::declareRamp(const std::string& name, const std::string& defaultText) {
    const std::string problem = Ramp::check(defaultText);
    if (!problem.empty()) {
        throw std::logic_error("declareRamp '" + name + "': " + problem);
    }
    strings_[name] = defaultText;
    rampParams_.insert(name);
}

Ramp Node::getRamp(const std::string& name) const {
    if (!isRampParam(name)) {
        throw std::runtime_error("'" + name + "' is not a ramp parameter on " + typeName_);
    }
    try {
        return Ramp::parse(rampText(name));
    } catch (const std::exception& e) {
        throw std::runtime_error(typeName_ + " " + name + ": " + e.what());
    }
}

std::string Node::rampText(const std::string& name) const {
    const std::string& text = getString(name);
    const std::string target = Ramp::parentReference(text);
    if (target.empty()) {
        return text;
    }
    const Network* parent = network_ != nullptr ? network_->parent() : nullptr;
    if (parent == nullptr) {
        throw std::runtime_error("'" + text + "' is only valid inside a subnet");
    }
    const Node& owner = parent->node(network_->ownerNode());
    if (!owner.isRampParam(target)) {
        throw std::runtime_error("'" + text + "': " + owner.name() + " has no ramp parameter '" + target + "'");
    }
    return owner.rampText(target);
}

void Node::addSpareRamp(const std::string& name, const std::string& defaultText) {
    if (hasFloat(name) || hasString(name)) {
        throw std::runtime_error("parameter '" + name + "' already exists on " + typeName_);
    }
    const std::string problem = Ramp::parentReference(defaultText).empty() ? Ramp::check(defaultText) : std::string();
    if (!problem.empty()) {
        throw std::runtime_error("ramp '" + name + "': " + problem);
    }
    strings_[name] = defaultText;
    rampParams_.insert(name);
    spareRamps_.insert(name);
    rebuildReferences();
    markChanged();
}

bool Node::removeSpareRamp(const std::string& name) {
    if (spareRamps_.erase(name) == 0) {
        return false;
    }
    strings_.erase(name);
    rampParams_.erase(name);
    rebuildReferences();
    markChanged();
    return true;
}

void Node::addSpareString(const std::string& name, const std::string& value) {
    if (hasFloat(name) || hasString(name)) {
        throw std::runtime_error("parameter '" + name + "' already exists on " + typeName_);
    }
    strings_[name] = value;
    spareStrings_.insert(name);
    markChanged();
}

bool Node::removeSpareString(const std::string& name) {
    if (spareStrings_.erase(name) == 0) {
        return false;
    }
    strings_.erase(name);
    markChanged();
    return true;
}

void Node::renameSpareRamp(const std::string& from, const std::string& to) {
    if (spareRamps_.count(from) == 0) {
        throw std::runtime_error("'" + from + "' is not a spare ramp of '" + name_ + "'");
    }
    if (from == to) {
        return;
    }
    if (hasFloat(to) || hasString(to)) {
        throw std::runtime_error("parameter '" + to + "' already exists on '" + name_ + "'");
    }
    auto entry = strings_.edit().extract(from);
    entry.key() = to;
    strings_.edit().insert(std::move(entry));
    rampParams_.erase(from);
    rampParams_.insert(to);
    spareRamps_.erase(from);
    spareRamps_.insert(to);
    markChanged();
}

void Node::declareGeometry(const std::string& name) { geometries_[name] = std::make_shared<const Geometry>(); }

Node::FloatParam& Node::floatParam(const std::string& name) {
    auto it = floats_.find(name);
    if (it == floats_.end()) throw std::runtime_error("unknown float parameter '" + name + "' on " + typeName_);
    return it->second;
}

const Node::FloatParam& Node::floatParam(const std::string& name) const {
    auto it = floats_.find(name);
    if (it == floats_.end()) throw std::runtime_error("unknown float parameter '" + name + "' on " + typeName_);
    return it->second;
}

void Node::setFloat(const std::string& name, float value) {
    FloatParam& p = floatParam(name);
    if (p.value == value) return;
    p.value = value;
    if (p.baseAnimated()) {
        touch();
        return;
    }
    const bool followed = dependsOnPlayhead();
    // A value with animation layers on top is their base: the result changes, and the next evaluation works it out.
    if (!p.animated()) {
        p.resolved = value;
    }
    markChanged(followed != dependsOnPlayhead());
}

void Node::publishFloat(const std::string& name, float value) {
    FloatParam& p = floatParam(name);
    if (p.value != value) touch();
    p.value = p.resolved = value;
}

float Node::getFloat(const std::string& name) const { return floatParam(name).resolved; }

float Node::baseFloat(const std::string& name) const { return floatParam(name).value; }

std::vector<std::string> Node::floatNames() const {
    std::vector<std::string> names;
    for (const auto& entry : floats_) names.push_back(entry.first);
    return names;
}

namespace {

// One shared copy of each distinct tag list. Lists no node holds any more are dropped when one is looked up again.
std::shared_ptr<const std::vector<std::string>> internTags(std::vector<std::string> tags) {
    if (tags.empty()) {
        return nullptr;
    }
    static std::mutex mutex;
    static std::map<std::vector<std::string>, std::weak_ptr<const std::vector<std::string>>> lists;
    const std::lock_guard<std::mutex> lock(mutex);
    std::weak_ptr<const std::vector<std::string>>& slot = lists[tags];
    std::shared_ptr<const std::vector<std::string>> shared = slot.lock();
    if (!shared) {
        shared = std::make_shared<const std::vector<std::string>>(std::move(tags));
        slot = shared;
    }
    return shared;
}

// The shared list `tags` with `tag` added. Every node of a type adds the same tags in the same order when it is made, so the steps are kept.
std::shared_ptr<const std::vector<std::string>> withTag(const std::shared_ptr<const std::vector<std::string>>& tags, const std::string& tag) {
    struct Steps {
        std::shared_ptr<const std::vector<std::string>> from;   // held, so its address stays its own
        std::vector<std::pair<std::string, std::shared_ptr<const std::vector<std::string>>>> to;
    };
    constexpr std::size_t maxSteps = 4096;
    static std::mutex mutex;
    static std::unordered_map<const void*, Steps> known;
    static std::size_t count = 0;
    const std::lock_guard<std::mutex> lock(mutex);
    if (count >= maxSteps) {
        known.clear();
        count = 0;
    }
    Steps& steps = known[tags.get()];
    for (const auto& step : steps.to) {
        if (step.first == tag) {
            return step.second;
        }
    }
    std::vector<std::string> more = tags ? *tags : std::vector<std::string>();
    more.push_back(tag);
    std::shared_ptr<const std::vector<std::string>> longer = internTags(std::move(more));
    steps.from = tags;
    steps.to.emplace_back(tag, longer);
    ++count;
    return longer;
}

}  // namespace

void Node::tagParam(const std::string& name, const std::string& tag) {
    FloatParam& p = floatParam(name);
    const std::vector<std::string>& tags = p.tagList();
    if (!tag.empty() && std::find(tags.begin(), tags.end(), tag) == tags.end()) {
        p.tags = withTag(p.tags, tag);
    }
}

const std::vector<std::string>& Node::paramTags(const std::string& name) const { return floatParam(name).tagList(); }

bool Node::hasParamTag(const std::string& name, const std::string& tag) const {
    const std::vector<std::string>& tags = floatParam(name).tagList();
    return std::find(tags.begin(), tags.end(), tag) != tags.end();
}

const std::vector<std::string>& Node::userParamTags(const std::string& name) const { return floatParam(name).userTags; }

void Node::setParamTags(const std::string& name, std::vector<std::string> tags) {
    FloatParam& p = floatParam(name);
    std::vector<std::string> kept;
    for (const std::string& tag : p.tagList())
        if (std::find(p.userTags.begin(), p.userTags.end(), tag) == p.userTags.end()) kept.push_back(tag);   // the declared ones
    std::vector<std::string> user;
    for (std::string& tag : tags)
        if (!tag.empty() && std::find(kept.begin(), kept.end(), tag) == kept.end() && std::find(user.begin(), user.end(), tag) == user.end()) user.push_back(std::move(tag));
    if (user == p.userTags) return;
    kept.insert(kept.end(), user.begin(), user.end());
    p.tags = internTags(std::move(kept));
    p.userTags = std::move(user);
    touch();   // the saved state changed; the cook did not
}

void Node::addParamTag(const std::string& name, const std::string& tag) {
    std::vector<std::string> user = floatParam(name).userTags;
    user.push_back(tag);
    setParamTags(name, std::move(user));
}

std::optional<std::string> Node::paramTagValue(const std::string& name, const std::string& key) const {
    const std::string prefix = key + ":";
    for (const std::string& tag : floatParam(name).tagList())
        if (tag.compare(0, prefix.size(), prefix) == 0) return tag.substr(prefix.size());
    return std::nullopt;
}

ParamKind Node::paramKind(const std::string& name) const {
    if (isRampParam(name)) {
        return ParamKind::ramp;
    }
    if (!hasFloat(name)) {
        return strings_.count(name) != 0 ? ParamKind::text : ParamKind::none;
    }
    if (const std::optional<std::string> kind = paramTagValue(name, "kind")) {
        if (*kind == "scalar") {
            return ParamKind::scalar;
        }
        return *kind == "color" ? ParamKind::color : ParamKind::number;
    }
    return paramTagValue(name, "choices") ? ParamKind::choice : ParamKind::scalar;
}

std::vector<std::string> Node::stringNames() const {
    std::vector<std::string> names;
    for (const auto& entry : strings_) names.push_back(entry.first);
    return names;
}

void Node::setExpression(const std::string& name, const std::string& text) {
    FloatParam& p = floatParam(name);
    KernelSpec spec;
    if (!text.empty()) spec = parseWrangle("__result = " + text + ";", {});
    if (text.empty()) {
        p.clearBase();
        p.resolved = p.value;
    } else {
        FloatParam::Animation& a = p.edit();
        a.expression = text;
        a.expressionSpec = std::move(spec);
        a.keys.clear();
    }
    rebuildReferences();
    markChanged();
}

const std::string& Node::expression(const std::string& name) const { return floatParam(name).expression(); }

void Node::setKeyframes(const std::string& name, std::vector<Keyframe> keys) {
    FloatParam& p = floatParam(name);
    sortKeyframes(keys);
    if (keys.empty()) {
        p.clearBase();
        p.resolved = p.value;
    } else {
        FloatParam::Animation& a = p.edit();
        a.keys = std::move(keys);
        a.expression.clear();
        a.expressionSpec = KernelSpec();
    }
    rebuildReferences();
    markChanged();
}

const std::vector<Keyframe>& Node::keyframes(const std::string& name) const { return floatParam(name).keys(); }

void Node::clearAnimation(const std::string& name) {
    FloatParam& p = floatParam(name);
    if (!p.animated()) return;
    p.clear();
    p.resolved = p.value;
    rebuildReferences();
    markChanged();
}

bool Node::isAnimated(const std::string& name) const { return floatParam(name).animated(); }

namespace {

void requireLayer(std::uint32_t layer, const std::string& name) {
    if (layer == 0) {
        throw std::runtime_error("parameter '" + name + "': layer 0 is the base; set its keys or expression directly");
    }
}

}  // namespace

void Node::setLayerKeyframes(const std::string& name, std::uint32_t layer, std::vector<Keyframe> keys) {
    requireLayer(layer, name);
    if (keys.empty()) {
        clearLayerAnimation(name, layer);
        return;
    }
    FloatParam& p = floatParam(name);
    sortKeyframes(keys);
    std::vector<FloatParam::LayerAnimation>& layers = p.edit().layers;
    auto found = std::find_if(layers.begin(), layers.end(), [layer](const FloatParam::LayerAnimation& entry) { return entry.layer == layer; });
    if (found == layers.end()) {
        layers.emplace_back();
        found = std::prev(layers.end());
        found->layer = layer;
    }
    found->keys = std::move(keys);
    found->expression.clear();
    found->expressionSpec = KernelSpec();
    rebuildReferences();
    markChanged();
}

void Node::setLayerExpression(const std::string& name, std::uint32_t layer, const std::string& text) {
    requireLayer(layer, name);
    if (text.empty()) {
        clearLayerAnimation(name, layer);
        return;
    }
    FloatParam& p = floatParam(name);
    KernelSpec spec = parseWrangle("__result = " + text + ";", {});
    std::vector<FloatParam::LayerAnimation>& layers = p.edit().layers;
    auto found = std::find_if(layers.begin(), layers.end(), [layer](const FloatParam::LayerAnimation& entry) { return entry.layer == layer; });
    if (found == layers.end()) {
        layers.emplace_back();
        found = std::prev(layers.end());
        found->layer = layer;
    }
    found->expression = text;
    found->expressionSpec = std::move(spec);
    found->keys.clear();
    rebuildReferences();
    markChanged();
}

const std::vector<Keyframe>& Node::layerKeyframes(const std::string& name, std::uint32_t layer) const {
    const FloatParam::LayerAnimation* found = floatParam(name).layer(layer);
    return found != nullptr ? found->keys : FloatParam::emptyKeys();
}

const std::string& Node::layerExpression(const std::string& name, std::uint32_t layer) const {
    const FloatParam::LayerAnimation* found = floatParam(name).layer(layer);
    return found != nullptr ? found->expression : FloatParam::emptyText();
}

void Node::clearLayerAnimation(const std::string& name, std::uint32_t layer) {
    FloatParam& p = floatParam(name);
    if (p.layer(layer) == nullptr) {
        return;
    }
    std::vector<FloatParam::LayerAnimation>& layers = p.animation->layers;
    layers.erase(std::remove_if(layers.begin(), layers.end(), [layer](const FloatParam::LayerAnimation& entry) { return entry.layer == layer; }),
                 layers.end());
    if (!p.animated()) {
        p.clear();
        p.resolved = p.value;
    }
    rebuildReferences();
    markChanged();
}

std::vector<std::uint32_t> Node::animLayersOf(const std::string& name) const {
    std::vector<std::uint32_t> ids;
    for (const FloatParam::LayerAnimation& entry : floatParam(name).layers()) {
        ids.push_back(entry.layer);
    }
    return ids;
}

bool Node::usesAnimLayer(std::uint32_t layer) const {
    for (const auto& entry : floats_) {
        for (const FloatParam::LayerAnimation& animation : entry.second.layers()) {
            if (layer == 0 || animation.layer == layer) {
                return true;
            }
        }
    }
    return false;
}

void Node::remapAnimLayers(const std::map<std::uint32_t, std::uint32_t>& ids) {
    bool changed = false;
    for (auto& entry : floats_) {
        if (!entry.second.animation) {
            continue;
        }
        for (FloatParam::LayerAnimation& animation : entry.second.animation->layers) {
            const auto to = ids.find(animation.layer);
            if (to != ids.end() && to->second != animation.layer) {
                animation.layer = to->second;
                changed = true;
            }
        }
    }
    if (changed) {
        markChanged();
    }
}

namespace {

// A node path parameter as pathSpansIn reads it; empty when there is no path in it.
std::string nodePathText(const std::string& path) {
    return parseNodePath(path) ? std::string(nodePathFunction) + "(\"" + path + "\")" : std::string();
}

}  // namespace

void Node::rewriteExpressions(const std::function<std::string(const std::string&)>& rewrite) {
    for (const std::string& param : floatNames()) {
        const std::string& base = expression(param);
        if (!base.empty()) {
            const std::string rewritten = rewrite(base);
            if (rewritten != base) {
                setExpression(param, rewritten);
            }
        }
        for (const std::uint32_t layer : animLayersOf(param)) {
            const std::string& text = layerExpression(param, layer);
            if (text.empty()) {
                continue;
            }
            const std::string rewritten = rewrite(text);
            if (rewritten != text) {
                setLayerExpression(param, layer, rewritten);
            }
        }
    }
    for (const std::string& param : nodePathNames()) {
        const std::string text = nodePathText(strings_.at(param));
        if (text.empty()) {
            continue;
        }
        const std::string rewritten = rewrite(text);
        if (rewritten != text) {
            const std::vector<PathSpan> spans = pathSpansIn(rewritten);
            if (spans.size() == 1) {
                setString(param, rewritten.substr(spans[0].begin, spans[0].end - spans[0].begin));
            }
        }
    }
}

void Node::forEachExpression(const std::function<void(const std::string&)>& visit) const {
    for (const std::string& param : floatNames()) {
        const std::string& base = expression(param);
        if (!base.empty()) {
            visit(base);
        }
        for (const std::uint32_t layer : animLayersOf(param)) {
            const std::string& text = layerExpression(param, layer);
            if (!text.empty()) {
                visit(text);
            }
        }
    }
    for (const std::string& param : nodePathNames()) {
        const std::string text = nodePathText(strings_.at(param));
        if (!text.empty()) {
            visit(text);
        }
    }
}

void Node::rebuildReferences(bool notify) {
    const std::set<std::string> before = std::move(referencedNodes_);
    referencedNodes_.clear();
    int depth = 0;
    for (const Network* net = network_; net != nullptr && net->parent() != nullptr; net = net->parent()) {
        ++depth;
    }
    // A place on the page moves with every subnet around the reader too: "parent", "../parent" and so on.
    const auto addSubnetsAround = [this, depth] {
        std::string up;
        for (int level = 0; level < depth; ++level) {
            referencedNodes_.insert(up + "parent");
            up += "../";
        }
    };
    const auto addSymbols = [this, depth, &addSubnetsAround](const KernelSpec& spec) {
        for (const std::string& symbol : spec.channels) {
            if (isPathSymbol(symbol)) {
                WorldValue world = WorldValue::x;
                ParamPath worldPath;
                std::optional<ParamPath> path;
                if (parseWorldSymbol(symbol, world, worldPath)) {
                    path = worldPath;
                    addSubnetsAround();
                } else {
                    path = parseParamPath(symbol);
                }
                const std::string reference = path ? pathReference(*path, depth) : std::string();
                if (!reference.empty()) {
                    referencedNodes_.insert(reference);
                }
                continue;
            }
            const size_t dot = symbol.find('.');
            if (dot != std::string::npos) {
                referencedNodes_.insert(symbol.substr(0, dot));
            }
        }
    };
    for (const auto& [paramName, p] : floats_) {
        addSymbols(p.expressionSpec());
        for (const FloatParam::LayerAnimation& layer : p.layers()) {
            addSymbols(layer.expressionSpec);
        }
    }
    // A path inside a subnet that leaves its network is, to the network around the subnet, a reference of the subnet node.
    if (const Network* child = childNetwork(); child != nullptr && !child->isMirrorEdge()) {
        for (const auto& [reference, count] : child->outwardReferences()) {
            referencedNodes_.insert(reference.substr(3));
        }
    }
    for (const std::string& ramp : rampParams_) {
        if (!Ramp::parentReference(strings_.at(ramp)).empty()) {
            referencedNodes_.insert("parent");
        }
    }
    for (const std::string& name : nodePathParams_.get()) {
        const std::optional<ParamPath> path = parseNodePath(strings_.at(name));
        const std::string reference = path ? pathReference(*path, depth) : std::string();
        if (!reference.empty()) {
            referencedNodes_.insert(reference);
            addSubnetsAround();
        }
    }
    std::set<std::string> read;
    readNodes(read);
    for (const std::string& name : read) {
        referencedNodes_.insert(name);
    }
    if (network_ && notify) network_->referencesChanged(id_, before, referencedNodes_);
}

void Node::setString(const std::string& name, const std::string& value) {
    auto it = strings_.find(name);
    if (it == strings_.end()) throw std::runtime_error("unknown string parameter '" + name + "' on " + typeName_);
    if (it->second == value) return;
    it->second = value;
    if (isRampParam(name) || isNodePathParam(name)) {
        rebuildReferences();
    }
    stringChanged(name);
    markChanged();
}

const std::string& Node::getString(const std::string& name) const {
    auto it = strings_.find(name);
    if (it == strings_.end()) throw std::runtime_error("unknown string parameter '" + name + "' on " + typeName_);
    return it->second;
}

void Node::setGeometryParam(const std::string& name, GeometryHandle geometry) {
    auto it = geometries_.find(name);
    if (it == geometries_.end()) throw std::runtime_error("unknown geometry parameter '" + name + "' on " + typeName_);
    if (!geometry) geometry = std::make_shared<const Geometry>();
    if (it->second == geometry || sameGeometry(*it->second, *geometry)) return;
    it->second = std::move(geometry);
    markChanged();
}

const GeometryHandle& Node::geometryParam(const std::string& name) const {
    auto it = geometries_.find(name);
    if (it == geometries_.end()) throw std::runtime_error("unknown geometry parameter '" + name + "' on " + typeName_);
    return it->second;
}

std::vector<std::string> Node::geometryNames() const {
    std::vector<std::string> names;
    for (const auto& entry : geometries_) names.push_back(entry.first);
    return names;
}

void Node::setBypassed(bool bypassed) {
    if (bypassed_ == bypassed) return;
    bypassed_ = bypassed;
    markChanged();
}

void Node::setFrozenGeometry(GeometryHandle geometry) {
    if (geometry == frozen_ || (geometry && frozen_ && sameGeometry(*geometry, *frozen_))) return;
    frozen_ = std::move(geometry);
    markChanged();
}

void Node::setTags(std::vector<std::string> tags) {
    if (tags == tags_) return;
    tags_ = std::move(tags);
    touch();
}

bool Node::addTag(const std::string& tag) {
    if (tag.empty() || hasTag(tag)) return false;
    tags_.push_back(tag);
    touch();
    return true;
}

bool Node::removeTag(const std::string& tag) {
    const auto it = std::find(tags_.begin(), tags_.end(), tag);
    if (it == tags_.end()) return false;
    tags_.erase(it);
    touch();
    return true;
}

bool Node::hasTag(const std::string& tag) const { return std::find(tags_.begin(), tags_.end(), tag) != tags_.end(); }

std::optional<std::string> Node::tagValue(const std::string& key) const {
    const std::string prefix = key + ":";
    for (const std::string& tag : tags_)
        if (tag.compare(0, prefix.size(), prefix) == 0) return tag.substr(prefix.size());
    return std::nullopt;
}

uint64_t Node::freshRevision() { return ++revisionCounter; }

namespace {

// Carries a node type's own fields from one node's save to another's load, so no node type needs a copy of its own. The standard body is
// copied member by member by copyStateFrom, so both standard() calls do nothing.
class FieldTransfer : public NodeWriter, public NodeReader {
public:
    void standard(const Node&) override {}
    void standard(Node&) override {}
    void number(const std::string& name, double value) override { fields_[name] = value; }
    void text(const std::string& name, const std::string& value) override { fields_[name] = value; }
    void geometry(const std::string& name, const GeometryHandle& value) override {
        if (value) fields_[name] = value;
    }
    bool number(const std::string& name, double& value) const override { return take(name, value); }
    bool text(const std::string& name, std::string& value) const override { return take(name, value); }
    bool geometry(const std::string& name, GeometryHandle& value) const override { return take(name, value); }

    bool sameAs(const FieldTransfer& other) const {
        if (fields_.size() != other.fields_.size()) {
            return false;
        }
        for (auto a = fields_.begin(), b = other.fields_.begin(); a != fields_.end(); ++a, ++b) {
            if (a->first != b->first || a->second.index() != b->second.index()) {
                return false;
            }
            if (const double* number = std::get_if<double>(&a->second)) {
                if (!sameNumber(*number, std::get<double>(b->second))) {
                    return false;
                }
            } else if (const GeometryHandle* shape = std::get_if<GeometryHandle>(&a->second)) {
                if (!sameShape(*shape, std::get<GeometryHandle>(b->second))) {
                    return false;
                }
            } else if (std::get<std::string>(a->second) != std::get<std::string>(b->second)) {
                return false;
            }
        }
        return true;
    }

    static bool sameNumber(double a, double b) { return a == b || (a != a && b != b); }
    static bool sameShape(const GeometryHandle& a, const GeometryHandle& b) { return a == b || (a && b && sameGeometry(*a, *b)); }

private:
    template <typename T>
    bool take(const std::string& name, T& value) const {
        const auto found = fields_.find(name);
        if (found == fields_.end()) return false;
        const T* held = std::get_if<T>(&found->second);
        if (held == nullptr) return false;
        value = *held;
        return true;
    }

    std::map<std::string, std::variant<double, std::string, GeometryHandle>> fields_;
};

// What a string keeps outside itself (a short one is kept in it).
std::size_t heapBytes(const std::string& text) { return text.capacity() > std::string().capacity() ? text.capacity() + 1 : 0; }

constexpr std::size_t kTreeNodeBytes = 4 * sizeof(void*);   // a map's or set's node, besides its value

std::size_t heapBytes(const std::set<std::string>& names) {
    std::size_t bytes = names.empty() ? 0 : sizeof(names) + kTreeNodeBytes + sizeof(std::string);   // with the container's own end node
    for (const std::string& name : names) {
        bytes += kTreeNodeBytes + sizeof(std::string) + heapBytes(name);
    }
    return bytes;
}

std::size_t heapBytes(const std::vector<std::string>& texts) {
    std::size_t bytes = texts.capacity() * sizeof(std::string);
    for (const std::string& text : texts) {
        bytes += heapBytes(text);
    }
    return bytes;
}

std::size_t unsharedGeometryBytes(const GeometryHandle& mine, const GeometryHandle& theirs) {
    if (!mine || mine == theirs) {
        return 0;
    }
    return theirs ? mine->unsharedBytes(*theirs) : mine->memoryBytes();
}

}  // namespace

std::size_t Node::stateBytes(const Node* other) const {
    std::size_t bytes = sizeof(Node) + heapBytes(typeName_) + heapBytes(name_) + heapBytes(tags_);
    bytes += floats_.size() * sizeof(std::pair<std::string, FloatParam>);
    for (const auto& [name, param] : floats_) {
        bytes += heapBytes(name) + heapBytes(param.userTags);
        if (param.animation) {
            bytes += sizeof(FloatParam::Animation) + heapBytes(param.animation->expression) + param.animation->keys.capacity() * sizeof(Keyframe) +
                     param.animation->layers.capacity() * sizeof(FloatParam::LayerAnimation);
            for (const FloatParam::LayerAnimation& layer : param.animation->layers) {
                bytes += heapBytes(layer.expression) + layer.keys.capacity() * sizeof(Keyframe);
            }
        }
    }
    for (const auto& [name, text] : strings_) {
        bytes += kTreeNodeBytes + 2 * sizeof(std::string) + heapBytes(name) + heapBytes(text);
    }
    for (const LazyContainer<std::set<std::string>>* names : {&rampParams_, &nodePathParams_, &referencedNodes_, &spare_, &spareRamps_, &spareStrings_}) {
        bytes += heapBytes(names->get());
    }
    bytes += unsharedGeometryBytes(frozen_, other != nullptr ? other->frozen_ : nullptr);
    for (const auto& [name, geometry] : geometries_) {
        bytes += kTreeNodeBytes + sizeof(std::string) + sizeof(GeometryHandle);
        const bool held = other != nullptr && other->hasGeometryParam(name);
        bytes += unsharedGeometryBytes(geometry, held ? other->geometryParam(name) : nullptr);
    }
    return bytes + ownStateBytes(other);
}

std::unique_ptr<Node> Node::clone() const {
    std::unique_ptr<Node> copy = NodeRegistry::instance().create(typeName_);
    copy->name_ = name_;
    copy->inputCount_ = inputCount_;
    copy->copyStateFrom(*this);
    // A clone is the node's state, never its child graph (snapshots keep that apart): what the type's constructor put there goes.
    copy->releaseChildNetwork();
    return copy;
}

void Node::copyStateFrom(const Node& source) {
    if (source.typeName_ != typeName_) {
        throw std::runtime_error("cannot copy the state of a " + source.typeName_ + " node onto a " + typeName_ + " node");
    }
    if (&source == this) {
        return;
    }
    if (network_ != nullptr && source.uid_ != 0) {
        network_->reserveUid(source.uid_);
    }
    uid_ = source.uid_;
    posX_ = source.posX_;
    posY_ = source.posY_;
    hasPosition_ = source.hasPosition_;
    bypassed_ = source.bypassed_;
    frozen_ = source.frozen_;
    tags_ = source.tags_;
    // Only a change to what drives the cook through time or other nodes (expressions, keys, spare parameters, text) is structural; a plain value
    // change must not drop the time caches of the whole network.
    bool structural = spare_ != source.spare_;
    const bool followed = dependsOnPlayhead();
    for (const auto& entry : floats_) {
        structural = structural || entry.second.animated();
    }
    for (const auto& entry : source.floats_) {
        structural = structural || entry.second.animated();
    }
    structural = structural || spareRamps_ != source.spareRamps_;
    spare_ = source.spare_;
    spareRamps_ = source.spareRamps_;
    spareStrings_ = source.spareStrings_;
    rampParams_ = source.rampParams_;
    floats_ = source.floats_;
    std::vector<std::string> changedStrings;
    for (const auto& [name, value] : source.strings_) {
        const auto mine = strings_.find(name);
        if (mine == strings_.end() || mine->second != value) {
            changedStrings.push_back(name);
        }
    }
    structural = structural || !changedStrings.empty();
    strings_ = source.strings_;
    geometries_ = source.geometries_;
    for (const std::string& name : changedStrings) {
        stringChanged(name);   // a node type derives state from its text (a wrangle's compiled code and declared parameters)
    }
    FieldTransfer fields;
    source.save(fields);
    load(fields);
    rebuildReferences();
    markChanged(structural || followed != dependsOnPlayhead());
}

void Node::setTransformOffset(const Matrix2D&) {
    throw std::runtime_error("node '" + name_ + "' (" + typeName_ + ") has no transform offset");
}

namespace {

bool sameKeys(const std::vector<Keyframe>& a, const std::vector<Keyframe>& b) {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        const Keyframe& k = a[i];
        const Keyframe& l = b[i];
        if (k.time != l.time || !FieldTransfer::sameNumber(k.value, l.value) || k.interp != l.interp || k.tangent != l.tangent ||
            !FieldTransfer::sameNumber(k.inSlope, l.inSlope) || !FieldTransfer::sameNumber(k.outSlope, l.outSlope) ||
            !FieldTransfer::sameNumber(k.inInfluence, l.inInfluence) || !FieldTransfer::sameNumber(k.outInfluence, l.outInfluence)) {
            return false;
        }
    }
    return true;
}

}  // namespace

bool Node::hasSameStateAs(const Node& other) const {
    if (&other == this) {
        return true;
    }
    if (other.typeName_ != typeName_ || other.uid_ != uid_ || other.hasPosition_ != hasPosition_ || other.bypassed_ != bypassed_ ||
        other.tags_ != tags_ || other.spare_ != spare_ || other.spareRamps_ != spareRamps_ || other.spareStrings_ != spareStrings_ || other.strings_ != strings_ ||
        other.floats_.size() != floats_.size() ||
        other.geometries_.size() != geometries_.size()) {
        return false;
    }
    if (hasPosition_ && (other.posX_ != posX_ || other.posY_ != posY_)) {
        return false;
    }
    if (!FieldTransfer::sameShape(frozen_, other.frozen_)) {
        return false;
    }
    for (auto a = floats_.begin(), b = other.floats_.begin(); a != floats_.end(); ++a, ++b) {
        const FloatParam& x = a->second;
        const FloatParam& y = b->second;
        if (a->first != b->first || !FieldTransfer::sameNumber(x.value, y.value) || x.userTags != y.userTags || x.expression() != y.expression() ||
            x.keys().size() != y.keys().size()) {
            return false;
        }
        if (!sameKeys(x.keys(), y.keys()) || x.layers().size() != y.layers().size()) {
            return false;
        }
        for (size_t i = 0; i < x.layers().size(); ++i) {
            const FloatParam::LayerAnimation& m = x.layers()[i];
            const FloatParam::LayerAnimation& n = y.layers()[i];
            if (m.layer != n.layer || m.expression != n.expression || !sameKeys(m.keys, n.keys)) {
                return false;
            }
        }
    }
    for (auto a = geometries_.begin(), b = other.geometries_.begin(); a != geometries_.end(); ++a, ++b) {
        if (a->first != b->first || !FieldTransfer::sameShape(a->second, b->second)) {
            return false;
        }
    }
    FieldTransfer mine, theirs;
    save(mine);
    other.save(theirs);
    return mine.sameAs(theirs);
}

void Node::touch() {
    revision_ = ++revisionCounter;
    if (network_) network_->noteTouched(id_, revision_);
}

void Node::markChanged(bool structural) {
    touch();
    if (network_) {
        network_->markDirty(id_, structural);
        network_->noteEdited(id_);
    }
    else dirty_ = true;
}

}  // namespace jitnodes
