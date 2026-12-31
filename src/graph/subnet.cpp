#include "jitnodes/graph/subnet.h"

#include <algorithm>
#include <memory>
#include <mutex>
#include <stdexcept>

#include "jitnodes/graph/serialize.h"
#include "nodeUtil.h"

namespace jitnodes {

namespace {

class SubnetInputNode : public Node {
public:
    SubnetInputNode() : Node("subnetInput", 0) { declareFloat("index", 0.0f); }

    GeometryHandle cook(CookContext& ctx, const std::vector<GeometryHandle>&) override {
        if (!ctx.network) throw std::runtime_error("subnetInput cooked outside a network");
        return ctx.network->externalInput(static_cast<int>(getFloat("index")));
    }
};

template <class T, class... Args>
void add(const char* typeName, const char* description, Args... args) {
    NodeRegistry::instance().registerType(typeName, [=] { return std::make_unique<T>(args...); }, description);
}

double lastKeyIn(const GraphSnapshot& graph) {
    double last = 0.0;
    for (const auto& [id, snapshot] : graph.nodes) {
        const Node& node = *snapshot.state;
        for (const std::string& name : node.floatNames()) {
            if (!node.isAnimated(name)) {
                continue;
            }
            if (!node.keyframes(name).empty()) {
                last = std::max(last, node.keyframes(name).back().time);
            }
            for (const std::uint32_t layer : node.animLayersOf(name)) {
                const std::vector<Keyframe>& keys = node.layerKeyframes(name, layer);
                if (!keys.empty()) {
                    last = std::max(last, keys.back().time);
                }
            }
        }
        if (snapshot.child) {
            last = std::max(last, lastKeyIn(*snapshot.child));
        }
    }
    return last;
}

}  // namespace

SubnetNode::SubnetNode(std::string typeName, int inputCount, bool objectTransform)
    : Node(std::move(typeName), inputCount), objectTransform_(objectTransform) {
    if (objectTransform_) {
        declareTransformParams();
    }
}

Network& SubnetNode::network() {
    if (!inner_) {
        inner_ = std::make_unique<Network>(1);
        if (attachedTo_ != nullptr) {
            inner_->setParent(attachedTo_, id());
        }
    }
    return *inner_;
}

const Network& SubnetNode::network() const {
    if (inner_) {
        return *inner_;
    }
    static const Network none(1);
    return none;
}

void SubnetNode::onAttached(Network& owner) {
    attachedTo_ = &owner;
    network().setParent(&owner, id());
}

void SubnetNode::releaseChildNetwork() {
    if (attachedTo_ == nullptr && !isAssetInstance()) {
        inner_.reset();
    }
}

void SubnetNode::setTransformOffset(const Matrix2D& offset) {
    if (!objectTransform_) {
        Node::setTransformOffset(offset);
        return;
    }
    const Matrix2D kept = floatPrecision(offset);
    if (kept == offset_) {
        return;
    }
    offset_ = kept;
    cookedStateChanged();
}

Matrix2D SubnetNode::objectMatrix() const {
    if (!objectTransform_) {
        return Matrix2D();
    }
    return transformParamsMatrix(*this).then(offset_);
}

void SubnetNode::save(NodeWriter& out) const {
    Node::save(out);
    if (objectTransform_) {
        saveTransformOffset(out, offset_);
    }
}

void SubnetNode::load(NodeReader& in) {
    Node::load(in);
    if (objectTransform_) {
        setTransformOffset(loadTransformOffset(in));
    }
}

std::shared_ptr<const GraphSnapshot> SubnetNode::wholeSnapshot() const {
    static std::mutex mutex;
    std::lock_guard<std::mutex> lock(mutex);
    const Network& inner = network();
    const NodeSnapshot* old = whole_ ? &whole_->nodes.at(1) : nullptr;
    const bool sameNode = old != nullptr && old->revision == revision() && old->meta->name == name();
    if (sameNode && old->child->touchMark == inner.touchRevision() && old->child->topology == inner.topologyRevision() &&
        old->child->display == inner.displayNode()) {
        return whole_;
    }
    NodeSnapshot node;
    node.revision = revision();
    if (sameNode) {
        node.state = old->state;
        node.meta = old->meta;
    } else {
        node.state = clone();
        node.meta = std::make_shared<const NodeMeta>(NodeMeta{typeName(), name(), spareNames(), SnapshotInputs(std::vector<NodeId>(size_t(inputCount()), invalidNodeId))});
    }
    node.child = std::make_shared<const GraphSnapshot>(snapshotNetwork(inner, old != nullptr ? old->child.get() : nullptr));
    auto whole = std::make_shared<GraphSnapshot>();
    whole->nodes.set(1, std::move(node));
    whole->display = 1;
    whole_ = std::move(whole);
    return whole_;
}

double SubnetNode::lastKeyTime() const {
    const std::shared_ptr<const GraphSnapshot> whole = wholeSnapshot();
    static std::mutex mutex;
    const std::lock_guard<std::mutex> lock(mutex);
    if (keyed_ != whole) {
        const std::shared_ptr<const GraphSnapshot>& inside = whole->nodes.at(1).child;
        lastKeyTime_ = inside ? lastKeyIn(*inside) : 0.0;
        keyed_ = whole;
    }
    return lastKeyTime_;
}

void SubnetNode::settleInside(double time) {
    if (!inner_) {
        return;
    }
    const bool previous = inner_->setPropagateToParent(false);
    if (attachedTo_ != nullptr) {
        inner_->setFps(attachedTo_->fps());
    }
    inner_->setTime(time);
    inner_->settleParams();
    inner_->setPropagateToParent(previous);
}

GeometryHandle SubnetNode::cook(CookContext& ctx, const std::vector<GeometryHandle>& inputs) {
    if (!ctx.network) throw std::runtime_error("subnet cooked outside a network");
    GeometryHandle result = cookInner(*ctx.network, ctx.time, inputs, false);
    const Matrix2D m = objectMatrix();
    if (m == Matrix2D() || !result || result->pointCount() == 0) {
        return result;
    }
    auto moved = std::make_shared<Geometry>(*result);
    float* x = moved->x();
    float* y = moved->y();
    const float a = float(m.a), b = float(m.b), c = float(m.c), d = float(m.d), e = float(m.e), f = float(m.f);
    parallelChunks(ctx.pool, moved->pointCount(), [&](size_t begin, size_t end) {
        for (size_t i = begin; i < end; ++i) {
            const float px = x[i];
            const float py = y[i];
            x[i] = a * px + c * py + e;
            y[i] = b * px + d * py + f;
        }
    });
    return moved;
}

GeometryHandle SubnetNode::cookInner(const Network& outer, double time, const std::vector<GeometryHandle>& externals, bool refresh) {
    struct PropagationGuard {
        Network& net;
        bool previous;
        explicit PropagationGuard(Network& n) : net(n), previous(n.setPropagateToParent(false)) {}
        ~PropagationGuard() { net.setPropagateToParent(previous); }
    };
    Network& inner = network();
    PropagationGuard guard(inner);

    inner.setFps(outer.fps());
    inner.setTime(time);
    inner.setExternalInputs(externals);

    std::vector<float> spare;   // every float, so `parent.tx` (the object transform) refreshes as a promoted one does
    for (const std::string& name : floatNames()) {
        spare.push_back(getFloat(name));
    }
    std::vector<std::string> ramps;   // the followed texts, so a ramp that itself follows an outer one counts
    for (const std::string& name : spareRampNames()) ramps.push_back(rampText(name));
    if (refresh || !cooked_ || spare != lastSpare_ || ramps != lastSpareRamps_) inner.invalidateReferencesTo("parent");
    // What a path that leaves the subnet reads can have changed whenever the subnet cooks (the change dirtied it through its references).
    inner.invalidateOutwardReferences();
    lastSpare_ = std::move(spare);
    lastSpareRamps_ = std::move(ramps);
    cooked_ = true;

    const NodeId output = inner.displayNode();
    if (output == invalidNodeId) throw std::runtime_error(name() + ": the subnet has no output; set a display node inside it");
    return inner.cook(output);
}

const AssetParam* AssetNode::assetParam(const std::string& name) const {
    if (!params_) {
        return nullptr;
    }
    for (const AssetParam& p : *params_) {
        if (p.name == name) {
            return &p;
        }
    }
    return nullptr;
}

bool AssetNode::floatMinimum(const std::string& name, float& value) const {
    const AssetParam* p = assetParam(name);
    if (!p || !p->minimum) {
        return false;
    }
    value = *p->minimum;
    return true;
}

bool AssetNode::floatMaximum(const std::string& name, float& value) const {
    const AssetParam* p = assetParam(name);
    if (!p || !p->maximum) {
        return false;
    }
    value = *p->maximum;
    return true;
}

void registerSubnetNodes() {
    add<SubnetInputNode>("subnetInput", "One of the inputs of the subnet it sits in, by index");
    add<SubnetNode>("subnet0", "A network of its own with no inputs", std::string("subnet0"), 0);
    add<SubnetNode>("subnet", "A network of its own with one input", std::string("subnet"), 1);
    add<SubnetNode>("subnet2", "A network of its own with two inputs", std::string("subnet2"), 2);
    add<SubnetNode>("subnet3", "A network of its own with three inputs", std::string("subnet3"), 3);
    add<SubnetNode>("subnet4", "A network of its own with four inputs", std::string("subnet4"), 4);
}

}  // namespace jitnodes
