#pragma once

#include <string>
#include <vector>

#include <memory>

#include "jitnodes/graph/assetDefinition.h"
#include "jitnodes/graph/network.h"
#include "jitnodes/graph/node.h"

namespace jitnodes {

struct GraphSnapshot;

// A node that contains a network. Its inputs are exposed inside as `subnetInput` nodes (parameter `index`),
// its result is the child network's display node, and parameters added with addSpareFloat ("promoted"
// parameters) are visible inside as `parent.<name>` in expressions. The child shares the parent's kernel
// cache and thread pool and follows its time and fps.
//
// With `objectTransform` (the default; loop subnets pass false) the subnet is an object container: it has the `transform` node's parameters
// (transformParamNames: same names, defaults, tags and order of operations) and offset as its own, applied to the child network's result.
// Those names cannot be promoted; they are saved only when they differ from the identity, so a file from before them reads the same.
class SubnetNode : public Node {
public:
    SubnetNode(std::string typeName, int inputCount, bool objectTransform = true);

    // The child network is made when the node is attached to a network or its child is first edited; until then (a clone kept by a
    // snapshot) the const accessors see a shared empty network.
    Network& network();
    const Network& network() const;

    Network* childNetwork() override { return &network(); }
    const Network* childNetwork() const override { return &network(); }
    bool childDependsOnTime() const override { return inner_ && inner_->anyDependsOnTime(); }
    void settleInside(double time) override;
    void onAttached(Network& owner) override;
    void releaseChildNetwork() override;

    bool hasObjectTransform() const override { return objectTransform_; }
    bool hasTransformOffset() const override { return objectTransform_; }
    Matrix2D transformOffset() const override { return offset_; }
    // Throws std::runtime_error for a subnet without an object transform.
    void setTransformOffset(const Matrix2D& offset) override;
    // The object transform's matrix at the latest evaluation: its parameters' matrix, then the offset. The identity without one.
    Matrix2D objectMatrix() const;

    void save(NodeWriter& out) const override;
    void load(NodeReader& in) override;

    GeometryHandle cook(CookContext& ctx, const std::vector<GeometryHandle>& inputs) override;

    // This subnet as a graph of one node (id 1, its display node) with everything in it, as an instance holds it (instanceNode.h). The same
    // handle is returned until something of it changes, and what did not change is shared with the one before. Any number of threads may ask.
    std::shared_ptr<const GraphSnapshot> wholeSnapshot() const;
    // The time of the last key in it, on any animation layer, in seconds; 0 without keys after the start. Any number of threads may ask.
    double lastKeyTime() const;

protected:
    // Cooks the child network at `time` with `externals` as its subnetInput geometry. `refresh` recooks every node that reads `parent.`
    // values (a loop node changes them between calls).
    GeometryHandle cookInner(const Network& outer, double time, const std::vector<GeometryHandle>& externals, bool refresh);

private:
    std::unique_ptr<Network> inner_;
    Network* attachedTo_ = nullptr;
    bool objectTransform_;
    Matrix2D offset_;
    std::vector<float> lastSpare_;
    std::vector<std::string> lastSpareRamps_;
    mutable std::shared_ptr<const GraphSnapshot> whole_;   // the latest wholeSnapshot
    mutable std::shared_ptr<const GraphSnapshot> keyed_;   // the one lastKeyTime_ is of
    mutable double lastKeyTime_ = 0.0;
    bool cooked_ = false;
};

// An instance of a registered asset definition (see serialize.h). The child graph comes from the definition
// and is not saved with the instance.
class AssetNode : public SubnetNode {
public:
    using SubnetNode::SubnetNode;
    bool isAssetInstance() const override { return true; }
    size_t revision() const { return revision_; }
    void setRevision(size_t revision) { revision_ = revision; }
    int version() const { return version_; }  // assetVersion of the definition this instance was built from
    void setVersion(int version) { version_ = version; }
    // What the definition says about the promoted parameters (labels, limits, groups), shared by all instances of one definition.
    void setParams(std::shared_ptr<const std::vector<AssetParam>> params) { params_ = std::move(params); }
    const AssetParam* assetParam(const std::string& name) const;
    bool floatMinimum(const std::string& name, float& value) const override;
    bool floatMaximum(const std::string& name, float& value) const override;

private:
    size_t revision_ = 0;
    int version_ = 1;
    std::shared_ptr<const std::vector<AssetParam>> params_;
};

}  // namespace jitnodes
