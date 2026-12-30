#include "jitnodes/graph/instanceNode.h"

#include <mutex>
#include <sstream>
#include <stdexcept>

#include "jitnodes/graph/network.h"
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

InstanceNode::InstanceNode() : AssetNode(instanceNodeType, 0, false) { declareNodePath("source"); }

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
    dropOverrides();
    exposed_.clear();
    Network& copy = network();
    const std::shared_ptr<const GraphSnapshot> had = std::move(held_);
    restoreSnapshot(copy, *wanted, had.get());
    held_ = wanted;
    findExposed(copy, *wanted);
}

void InstanceNode::applyOverrides() {
    std::vector<Override> wanted;
    for (size_t i = 0; i < exposed_.size(); ++i) {
        const Exposed& at = exposed_[i];
        const Node& node = at.network->node(at.node);
        if (isSpare(at.name) && node.hasFloat(at.param)) {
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
    {
        const StillGuard still(this->network());
        follow(source.wholeSnapshot());
        applyOverrides();
    }
    return keyedInside(cookInner(*ctx.network, ctx.time, {}, false), this->network().keyPrefix());
}

void registerInstanceNode() {
    NodeTypeInfo info;
    info.description = "What another subnet of the document makes, followed as it changes";
    info.tags = {"instance", "symbol", "copy"};
    NodeRegistry::instance().registerType(instanceNodeType, [] { return std::make_unique<InstanceNode>(); }, std::move(info));
}

}  // namespace jitnodes
