#include "jitnodes/graph/instanceNode.h"

#include <algorithm>
#include <cmath>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <unordered_map>

#include "instanceCooks.h"
#include "jitnodes/graph/network.h"
#include "jitnodes/graph/paramPath.h"
#include "jitnodes/graph/serialize.h"

namespace jitnodes {

namespace {

const std::string exposePrefix = "expose:";

struct StillGuard {
    Network& net;
    bool previous;
    explicit StillGuard(Network& n) : net(n), previous(n.setPropagateToParent(false)) {}
    ~StillGuard() { net.setPropagateToParent(previous); }
};

// Authored geometry carries the keys its nodes have in the definition; the instance's own go around them.
GeometryHandle keyedInside(const GeometryHandle& made, const std::string& prefix) {
    if (!made || !made->hasShapeKeys()) {
        return made;
    }
    std::shared_ptr<Geometry> keyed;
    for (size_t prim = 0; prim < made->primitiveCount(); ++prim) {
        const std::string& key = made->shapeKey(prim);
        if (key.empty() || key.compare(0, prefix.size(), prefix) == 0) {
            continue;
        }
        if (!keyed) {
            keyed = std::make_shared<Geometry>(*made);
        }
        keyed->setShapeKey(prim, prefix + key);
    }
    return keyed ? GeometryHandle(keyed) : made;
}

// `made` with the start `from` of its shape keys replaced.
GeometryHandle rekeyed(const GeometryHandle& made, const std::string& from, const std::string& to) {
    if (!made || !made->hasShapeKeys() || from == to) {
        return made;
    }
    auto keyed = std::make_shared<Geometry>(*made);
    const AttribArray& old = *made->findAttrib(AttribClass::primitive, shapeKeyAttrib);
    keyed->removeAttrib(AttribClass::primitive, shapeKeyAttrib);
    AttribArray& fresh = keyed->attrib(AttribClass::primitive, shapeKeyAttrib, AttribType::string);
    std::unordered_map<int32_t, int32_t> ids{{0, 0}};
    for (size_t prim = 0; prim < made->primitiveCount(); ++prim) {
        const int32_t id = old.ints()[prim];
        auto known = ids.find(id);
        if (known == ids.end()) {
            const std::string& key = old.stringAt(prim);
            known = ids.emplace(id, fresh.intern(key.compare(0, from.size(), from) == 0 ? to + key.substr(from.size()) : key)).first;
        }
        fresh.ints()[prim] = known->second;
    }
    return keyed;
}

// Frames come from seconds and back, so one that should be whole may miss it by a little.
double wholeWhenNear(double frame) {
    const double near = std::round(frame);
    return std::abs(frame - near) < 1e-4 ? near : frame;
}

// Past this a keyed speed is taken to stay as it is.
constexpr double kMostTravel = 200000.0;

}  // namespace

bool parseExposeTag(const std::string& tag, std::string& name, std::string& param) {
    if (tag.compare(0, exposePrefix.size(), exposePrefix) != 0) {
        return false;
    }
    const size_t equals = tag.find('=', exposePrefix.size());
    if (equals == std::string::npos || equals == exposePrefix.size() || equals + 1 == tag.size()) {
        return false;
    }
    name = tag.substr(exposePrefix.size(), equals - exposePrefix.size());
    param = tag.substr(equals + 1);
    return true;
}

std::string exposeTag(const std::string& name, const std::string& param) { return exposePrefix + name + "=" + param; }

InstanceNode::InstanceNode() : AssetNode(instanceNodeType, 0, false) {
    declareNodePath("source");
    declareFloat("timeMode", 0.0f);
    tagParam("timeMode", "choices:Loop,Play once,One frame");
    tagParam("timeMode", "keys:hold");
    declareFloat("timeOffset", 0.0f);
    declareFloat("timeSpeed", 1.0f);
    tagParam("timeSpeed", "unit:0.01");
    declareFloat("timeFrame", 0.0f);
    tagParam("timeFrame", "min:0");
    tagParam("timeFrame", "keys:hold");   // an editor makes its new keys constant
}

InstanceTime InstanceNode::timeMode() const {
    const long mode = std::lround(owner() != nullptr ? owner()->paramValueQuiet(id(), "timeMode") : getFloat("timeMode"));
    return mode == 1 ? InstanceTime::once : mode == 2 ? InstanceTime::frame : InstanceTime::loop;
}

double InstanceNode::lengthInFrames() const {
    const auto [network, id] = definition();
    if (network == nullptr) {
        return 0.0;
    }
    const auto& source = static_cast<const SubnetNode&>(network->node(id));
    if (source.isSpare(definitionLengthParam) && source.baseFloat(definitionLengthParam) > 0.0f) {
        return double(source.baseFloat(definitionLengthParam));
    }
    return wholeWhenNear(source.lastKeyTime() * owner()->fps());
}

double InstanceNode::travelled(double frame) const {
    const Network& net = *owner();
    if (!isAnimated("timeSpeed")) {
        return frame * double(baseFloat("timeSpeed"));
    }
    const double fps = net.fps();
    const auto speedAt = [&](double at) { return double(net.paramValueQuiet(id(), "timeSpeed", at / fps)); };
    const Network* root = &net;
    while (root->parent() != nullptr) {
        root = root->parent();
    }
    const std::lock_guard<std::mutex> lock(travelMutex_);
    const std::shared_ptr<const void> layers = root->sharedAnimLayers();
    if (travel_.revision != root->touchRevision() || travel_.own != revision() || travel_.fps != fps || travel_.animLayers != layers) {
        travel_ = Travel{root->touchRevision(), revision(), fps, layers, {0.0}, {0.0}};
    }
    const double way = frame < 0.0 ? -1.0 : 1.0;
    std::vector<double>& reached = frame < 0.0 ? travel_.behind : travel_.ahead;
    const double distance = std::abs(frame);
    const size_t whole = size_t(std::floor((std::min)(distance, kMostTravel)));
    while (reached.size() <= whole) {
        const double middle = double(reached.size()) - 0.5;
        reached.push_back(reached.back() + way * speedAt(way * middle));
    }
    const double rest = distance - double(whole);
    return rest > 0.0 ? reached[whole] + way * rest * speedAt(way * (double(whole) + rest * 0.5)) : reached[whole];
}

double InstanceNode::positionAt(double frame) const {
    if (owner() == nullptr) {
        return frame;
    }
    const double offset = double(owner()->paramValueQuiet(id(), "timeOffset", frame / owner()->fps()));
    return wholeWhenNear(travelled(frame) - travelled(offset));
}

double InstanceNode::frameAt(double frame) const {
    if (owner() == nullptr) {
        return frame;
    }
    const double length = lengthInFrames();
    const InstanceTime mode = timeMode();
    if (mode == InstanceTime::frame) {
        const double held = (std::max)(0.0, std::floor(double(owner()->paramValueQuiet(id(), "timeFrame", frame / owner()->fps())) + 1e-4));
        return length > 0.0 ? (std::min)(held, length) : held;
    }
    const double position = positionAt(frame);
    if (mode == InstanceTime::once) {
        return length > 0.0 ? std::clamp(position, 0.0, length) : (std::max)(0.0, position);
    }
    if (length <= 0.0) {
        return position;
    }
    const double into = wholeWhenNear(position - std::floor(position / length) * length);
    return into >= length ? 0.0 : into;
}

double InstanceNode::innerTime(double outer) const {
    if (owner()->isPlainInstance(uid())) {
        return outer;
    }
    const double fps = owner()->fps();
    return fps > 0.0 ? frameAt(wholeWhenNear(outer * fps)) / fps : outer;
}

std::pair<const Network*, NodeId> InstanceNode::definition() const {
    if (owner() == nullptr) {
        return {nullptr, invalidNodeId};
    }
    const std::pair<const Network*, NodeId> found = owner()->linkedNode(id(), "source");
    if (found.first == nullptr) {
        return found;
    }
    const Node& target = found.first->node(found.second);
    if (dynamic_cast<const SubnetNode*>(&target) == nullptr || target.isAssetInstance()) {
        return {nullptr, invalidNodeId};
    }
    return found;
}

void InstanceNode::followString(const std::string& name, const std::string& text) {
    if (!isSpareString(name)) {
        throw std::runtime_error("'" + name + "' is not a spare string of '" + this->name() + "'");
    }
    setString(name, text);
    if (following_.insert(name).second) {
        cookedStateChanged();
    }
}

void InstanceNode::stringChanged(const std::string& name) { following_.erase(name); }

void InstanceNode::onAttached(Network& owner) {
    network().setMirror(true);
    AssetNode::onAttached(owner);
}

void InstanceNode::save(NodeWriter& out) const {
    AssetNode::save(out);
    std::string names;
    for (const std::string& name : following_) {
        names += (names.empty() ? "" : " ") + name;
    }
    if (!names.empty()) {
        out.text("follows", names);
    }
}

void InstanceNode::load(NodeReader& in) {
    AssetNode::load(in);
    std::string names;
    in.text("follows", names);
    std::istringstream words(names);
    std::set<std::string> following;
    for (std::string name; words >> name;) {
        following.insert(name);
    }
    if (following != following_) {
        following_ = std::move(following);
        cookedStateChanged();
    }
}

void InstanceNode::findExposed(Network& copy, const GraphSnapshot& original) {
    for (const auto& [id, node] : original.nodes) {
        std::string name;
        std::string param;
        for (const std::string& tag : node.state->tags()) {
            if (parseExposeTag(tag, name, param)) {
                exposed_.push_back({&copy, id, param, name, node.state});
            }
        }
        if (node.child) {
            findExposed(*copy.node(id).childNetwork(), *node.child);
        }
    }
}

void InstanceNode::dropOverrides() {
    for (const Override& one : overrides_) {
        const Exposed& at = exposed_[one.exposed];
        at.network->node(at.node).copyStateFrom(*at.original);
    }
    overrides_.clear();
}

void InstanceNode::follow(const std::shared_ptr<const GraphSnapshot>& wanted) {
    if (held_ == wanted) {
        return;
    }
    settledAt_.reset();
    dropOverrides();
    exposed_.clear();
    Network& copy = network();
    const std::shared_ptr<const GraphSnapshot> had = std::move(held_);
    restoreSnapshot(copy, *wanted, had.get());
    held_ = wanted;
    findExposed(copy, *wanted);
}

bool InstanceNode::followsParam(const std::string& name, const Exposed& at) const {
    const std::string& text = expression(name);
    if (text.empty() || owner() == nullptr || !animLayersOf(name).empty()) {
        return false;
    }
    const std::vector<PathSpan> spans = pathSpansIn(text);
    if (spans.size() != 1 || spans.front().node || text.substr(0, spans.front().begin) != "ch(\"" || text.substr(spans.front().end) != "\")") {
        return false;
    }
    const std::optional<ParamPath> path = pathOfSpan(text, spans.front());
    if (!path || path->param != at.param) {
        return false;
    }
    const auto [network, target] = owner()->pathTarget(id(), *path);
    return network != nullptr && network->node(target).uid() == at.original->uid();
}

void InstanceNode::bringInLine(const SubnetNode& source) {
    const StillGuard still(network());
    follow(source.wholeSnapshot());
    applyOverrides();
}

void InstanceNode::settleInside(double time) {
    const auto [network, id] = definition();
    if (network == nullptr) {
        return;
    }
    bringInLine(static_cast<const SubnetNode&>(network->node(id)));
    settledAt_.reset();
    SubnetNode::settleInside(innerTime(time));
}

void InstanceNode::applyOverrides() {
    std::vector<Override> wanted;
    for (size_t i = 0; i < exposed_.size(); ++i) {
        const Exposed& at = exposed_[i];
        const Node& node = at.network->node(at.node);
        if (isSpare(at.name) && node.hasFloat(at.param) && !followsParam(at.name, at)) {
            wanted.push_back({i, false, getFloat(at.name), {}});
        } else if (isSpareString(at.name) && !follows(at.name) && node.hasString(at.param)) {
            wanted.push_back({i, true, 0.0f, getString(at.name)});
        }
    }
    bool sameOnes = wanted.size() == overrides_.size();
    for (size_t i = 0; sameOnes && i < wanted.size(); ++i) {
        sameOnes = wanted[i].exposed == overrides_[i].exposed && wanted[i].text == overrides_[i].text;
    }
    if (!sameOnes) {
        dropOverrides();
    }
    for (const Override& one : wanted) {
        const Exposed& at = exposed_[one.exposed];
        Node& node = at.network->node(at.node);
        if (one.text) {
            node.setString(at.param, one.string);
            continue;
        }
        if (node.isAnimated(at.param)) {
            node.clearAnimation(at.param);
        }
        node.setFloat(at.param, one.number);
    }
    overrides_ = std::move(wanted);
}

GeometryHandle InstanceNode::cook(CookContext& ctx, const std::vector<GeometryHandle>&) {
    if (ctx.network == nullptr) {
        throw std::runtime_error("an instance cooked outside a network");
    }
    const auto [network, id] = definition();
    if (network == nullptr) {
        return std::make_shared<Geometry>();
    }
    const auto& source = static_cast<const SubnetNode&>(network->node(id));
    for (const Network* around = ctx.network; around->parent() != nullptr; around = around->parent()) {
        const Node& holder = around->parent()->node(around->ownerNode());
        const auto* outer = dynamic_cast<const InstanceNode*>(&holder);
        if (&holder == &source || (outer != nullptr && outer->definition() == std::make_pair(network, id))) {
            throw std::runtime_error("'" + source.name() + "' contains an instance of itself");
        }
    }
    bringInLine(source);
    const double time = innerTime(ctx.time);
    const std::string prefix = this->network().keyPrefix();
    const auto make = [&] {
        settledAt_.reset();
        return keyedInside(cookInner(*ctx.network, time, {}, false), prefix);
    };
    InstanceCooks& cooks = network->instanceCooks();
    const std::optional<InstanceCooks::Key> key =
        overrides_.empty() && network->parent() == nullptr ? cooks.keyFor(*network, source, time, ctx.network->fps()) : std::nullopt;
    if (!key) {
        return make();
    }
    if (const std::optional<InstanceCooks::Made> made = cooks.take(*key)) {
        const bool again = keyed_ != nullptr && taken_ == made->geometry && takenPrefix_ == prefix;
        if (!again || settledAt_ != time) {
            SubnetNode::settleInside(time);   // whoever reads the copy finds the values that were drawn
            settledAt_ = time;
        }
        if (!again) {
            keyed_ = rekeyed(made->geometry, made->prefix, prefix);
            taken_ = made->geometry;
            takenPrefix_ = prefix;
        }
        return keyed_;
    }
    try {
        const GeometryHandle made = make();
        cooks.finish(*key, {made, prefix});
        return made;
    } catch (...) {
        cooks.abandon(*key);
        throw;
    }
}

void registerInstanceNode() {
    NodeTypeInfo info;
    info.description = "What another subnet of the document makes, followed as it changes";
    info.tags = {"instance", "symbol", "copy"};
    NodeRegistry::instance().registerType(instanceNodeType, [] { return std::make_unique<InstanceNode>(); }, std::move(info));
}

}  // namespace jitnodes
