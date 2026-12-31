#pragma once

#include <atomic>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "jitnodes/core/threadPool.h"
#include "jitnodes/graph/animLayers.h"
#include "jitnodes/graph/node.h"
#include "jitnodes/graph/paramPath.h"

namespace jitnodes {

class CookCancelled : public std::runtime_error {
public:
    CookCancelled() : std::runtime_error("cook cancelled") {}
};

// Handed to an asset migration hook. `fresh` is built from the current definition and already holds the parameters
// of `old` that exist under the same name (value, expression or keyframes); the hook fixes up the rest: renamed or
// rescaled parameters, new parameters, rewired inputs. `old` carries only the saved parameters (no child graph).
// `inputs` holds the node ids wired to the old inputs, padded or trimmed to the new input count; the hook may
// reorder it (ids must belong to the same network and must not create cycles). Throwing aborts the migration of
// that instance.
struct AssetUpgrade {
    int fromVersion;
    int toVersion;
    const Node& old;
    Node& fresh;
    std::vector<NodeId> inputs;
};
using AssetMigrationFn = std::function<void(AssetUpgrade&)>;

// What a node browser, Python's help and an asset's properties show about a type. An asset's comes from its definition.
struct NodeTypeInfo {
    std::string description;        // one line saying what the node does
    std::string icon;               // a name the application looks up (its own icon folder), or SVG text starting with "<svg"; empty: none
    std::string author;
    int version = 1;                // an asset's assetVersion; 1 for a built-in type
    std::string created;            // a date, "YYYY-MM-DD"; empty when not known
    std::string modified;
    std::vector<std::string> tags;  // words a search also matches
    std::string help;               // longer help text
};

class InstanceCooks;

class NodeRegistry {
public:
    using Creator = std::function<std::unique_ptr<Node>()>;

    static NodeRegistry& instance();
    // `description` is one line saying what the node does, for node browsers and Python help; an asset gives its definition's.
    void registerType(const std::string& typeName, Creator creator, std::string description = {});
    void registerType(const std::string& typeName, Creator creator, NodeTypeInfo info);
    // The registered type's one-line description; empty when it has none or the type is unknown.
    std::string description(const std::string& typeName) const {
        auto it = infos_.find(typeName);
        return it == infos_.end() ? std::string() : it->second.description;
    }
    void setDescription(const std::string& typeName, std::string description) { infos_[typeName].description = std::move(description); }
    // Everything known about the type; a default NodeTypeInfo for an unknown type.
    NodeTypeInfo info(const std::string& typeName) const {
        auto it = infos_.find(typeName);
        return it == infos_.end() ? NodeTypeInfo{} : it->second;
    }
    void setInfo(const std::string& typeName, NodeTypeInfo info) { infos_[typeName] = std::move(info); }
    // Gives `author` to every registered type that is not an asset and has no author yet: called after a library registers its types.
    void setAuthorOfUnauthored(const std::string& author);
    std::unique_ptr<Node> create(const std::string& typeName) const;
    std::vector<std::string> typeNames() const;
    bool has(const std::string& typeName) const { return creators_.count(typeName) != 0; }

    // Asset types are registered through registerAsset (serialize.h); the definition text is kept here.
    // The revision changes whenever the definition text does; instances remember the revision they were built from.
    void setAssetText(const std::string& typeName, std::string text, int version = 1) {
        Asset& a = assets_[typeName];
        if (a.revision == 0 || a.text != text) ++a.revision;
        a.text = std::move(text);
        a.version = version;
    }
    const std::string* assetText(const std::string& typeName) const {
        auto it = assets_.find(typeName);
        return it == assets_.end() ? nullptr : &it->second.text;
    }
    std::vector<std::string> assetNames() const {
        std::vector<std::string> names;
        for (const auto& entry : assets_) names.push_back(entry.first);
        return names;
    }
    int assetVersion(const std::string& typeName) const {
        auto it = assets_.find(typeName);
        return it == assets_.end() ? 0 : it->second.version;
    }
    size_t assetRevision(const std::string& typeName) const {
        auto it = assets_.find(typeName);
        return it == assets_.end() ? 0 : it->second.revision;
    }

    // Parameter renames of an asset type: old name to new name, accumulated over its versions. An instance built from an older version takes the
    // value, expression or keyframes of `old` into `new` when it is brought up to date (a chain a -> b -> c is followed). Set by registerAsset.
    void setAssetRenames(const std::string& typeName, std::map<std::string, std::string> renames) {
        auto it = assets_.find(typeName);
        if (it != assets_.end()) {
            it->second.renames = std::move(renames);
        }
    }
    const std::map<std::string, std::string>* assetRenames(const std::string& typeName) const {
        auto it = assets_.find(typeName);
        return it == assets_.end() || it->second.renames.empty() ? nullptr : &it->second.renames;
    }
    // Removes an asset type: its definition, creator and migration hook. Instances already in a graph keep working (they hold their own contents)
    // but can no longer be loaded from a file unless the file embeds the definition. False when there is no such asset.
    bool unregisterAsset(const std::string& typeName) {
        if (assets_.erase(typeName) == 0) {
            return false;
        }
        creators_.erase(typeName);
        infos_.erase(typeName);
        migrations_.erase(typeName);
        return true;
    }

    // Migration hook of an asset type, called when an instance built from an older assetVersion is brought up to
    // date (see updateAssetInstances and loadNetwork). Independent of registerAsset; an empty function removes it.
    void setAssetMigration(const std::string& typeName, AssetMigrationFn fn) {
        if (fn) migrations_[typeName] = std::move(fn);
        else migrations_.erase(typeName);
    }
    // The hook of the type, else the fallback (null when neither exists). The fallback is for an application that decides per call what to
    // do for an asset (it looks the asset up itself), which also covers assets a graph file embeds and registers while it loads.
    const AssetMigrationFn* assetMigration(const std::string& typeName) const {
        auto it = migrations_.find(typeName);
        if (it != migrations_.end()) return &it->second;
        return fallbackMigration_ ? &fallbackMigration_ : nullptr;
    }
    void setAssetMigrationFallback(AssetMigrationFn fn) { fallbackMigration_ = std::move(fn); }

private:
    struct Asset {
        std::string text;
        int version = 1;
        size_t revision = 0;
        std::map<std::string, std::string> renames;
    };

    std::map<std::string, Creator> creators_;
    std::map<std::string, NodeTypeInfo> infos_;
    std::map<std::string, Asset> assets_;
    std::map<std::string, AssetMigrationFn> migrations_;
    AssetMigrationFn fallbackMigration_;
};

void registerBuiltinNodes();
void registerTopologyNodes();
void registerGenerateNodes();
void registerFxNodes();
void registerPatternNodes();
void registerStrokeNodes();
void registerParticleNodes();
void registerGasNodes();
void registerFieldNodes();
void registerCurveNodes();
void registerEditNode();
void registerShapeNodes();
void registerGenerativeNodes();
void registerFluidNodes();
void registerFileNodes();
void registerStringNodes();
void registerLoopNodes();
void registerSubnetNodes();
void registerInstanceNode();
void registerAudioNodes();

// @scriptable
class Network {
public:
    // Cooking, saving and undo recurse through nested subnets, so deeper nesting is refused when the subnet node is added.
    static constexpr size_t maxSubnetDepth = 64;

    // threads = 0 picks a default from the hardware; see setThreadCount.
    explicit Network(size_t threads = 0);
    Network(const Network&) = delete;
    Network& operator=(const Network&) = delete;

    // Expires when the network is destroyed. Something that reaches the network without owning it (a script handle) holds this
    // and checks it before every use; a nested network has its own, so it expires with its subnet node.
    // @scriptable ignore=true
    std::weak_ptr<void> lifetime() const { return lifetime_; }
    // Counts clear() calls (a load clears first). Ids and uids start over after a clear, so a handle remembers the generation it was
    // made in: otherwise a handle to the old node 3 would silently become the new node 3.
    // @scriptable ignore=true
    std::uint64_t generation() const { return generation_; }

    NodeId addNode(const std::string& typeName, const std::string& name = {});
    // Used when restoring saved graphs so node ids stay stable. Throws if the id is invalid or taken.
    NodeId addNodeWithId(NodeId id, const std::string& typeName, const std::string& name);
    void clear();  // removes every node; the kernel cache and thread pool are kept
    // Replaces everything here with the nodes, wires, display nodes and animation layers of `from`, which is left empty: ids and uids stay and
    // no node is copied. The time and frame rate of this network stay. Both must be top networks (not a subnet's) and not cooking.
    // @scriptable ignore=true
    void takeContents(Network& from);
    std::vector<NodeId> nodeIds() const;
    size_t nodeCount() const { return slots_.size(); }
    // Changes whenever a node is added, removed or replaced or an input is wired or unwired in this network (not its subnets), and never
    // otherwise, so a derived table can be kept while it stays the same.
    std::uint64_t topologyRevision() const { return topologyRevision_; }
    NodeId displayNode() const { return displayNode_; }
    // The node whose image is shown and is what the graph renders to: the end of a chain of image nodes. Kept beside the display node (which an
    // editor may set to a geometry node to look at it) and saved with the network. invalidNodeId when none was set, or when it was removed.
    NodeId imageDisplayNode() const { return imageDisplayNode_; }
    void removeNode(NodeId id);
    // Swaps the node for a fresh one (same id and name), keeping the wiring that still fits unless `inputs` gives
    // the new wiring. Not allowed while cooking.
    // @scriptable ignore=true
    void replaceNode(NodeId id, std::unique_ptr<Node> fresh, const std::vector<NodeId>* inputs = nullptr);
    Node& node(NodeId id);
    const Node& node(NodeId id) const;
    bool hasNode(NodeId id) const { return slots_.count(id) != 0; }
    NodeId findNode(const std::string& name) const;
    // A name no node of this network has: `base` itself, or its letters followed by the smallest free number.
    std::string uniqueName(const std::string& base) const;
    // Renames a node. Names are identifiers (letters, digits, underscore; not starting with a digit) and unique in the
    // network. Expressions of this network that refer to `oldName.param`, and every parameter path in the whole graph that steps
    // through the node, are rewritten; throws std::runtime_error otherwise.
    void renameNode(NodeId id, const std::string& newName);
    // Rewrites the `old.param` expression references of one node according to `renames` (old name to new name, applied
    // together so that swapping names works), and the parameter paths of the node and of the nodes inside it whose first name
    // is looked up in this network.
    void rewriteReferences(NodeId id, const std::map<std::string, std::string>& renames);
    // The node a parameter path leads to from node `from`: its network and id, or a null network when it leads nowhere.
    std::pair<const Network*, NodeId> pathTarget(NodeId from, const ParamPath& path) const;
    // What worldx() and the other page-position functions give for node `id` at `time` (see WorldValue): its own transform when it is a
    // `transform` node or has an object transform, then the object transforms (values, then offset) of the subnets around it, out to the
    // root. Values are the shown ones (animation layers included). Throws std::runtime_error on an expression cycle.
    float worldValueAt(NodeId id, WorldValue value, double time) const;
    // The matrix those come from: from the node's space (what a `transform` node takes in, what an object transform is applied to) to the
    // page's. Like worldValueAt it writes nothing, so a node may ask while other networks cook.
    // @scriptable ignore=true
    Matrix2D worldMatrixAt(NodeId id, double time) const;
    // Whether a path may lead to node `id` or through it: false says that none does, without going through the graph.
    // @scriptable ignore=true
    bool mayBeReadByPath(NodeId id) const;
    // The node a node path parameter of node `id` names (Node::isNodePathParam); a null network when it is empty or leads nowhere.
    // @scriptable ignore=true
    std::pair<const Network*, NodeId> linkedNode(NodeId id, const std::string& param) const;
    // The references of this network's nodes that leave it ("../name" and the like, see pathReference), with how many nodes hold each.
    const std::map<std::string, int>& outwardReferences() const { return outward_; }
    // Marks every node that reads a parameter outside this network dirty (the owning subnet does when it cooks).
    void invalidateOutwardReferences();

    // Throws if the connection would create a cycle or the input index is out of range.
    void connect(NodeId from, NodeId to, int inputIndex = 0);
    void disconnect(NodeId to, int inputIndex);
    NodeId inputOf(NodeId to, int inputIndex) const;

    // Called by a node that was edited by hand. A fused chain gives up its cached intermediate results, so editing near its end would
    // recook all of it; a point-wise node that carries enough points therefore makes its input a cache boundary, which keeps the
    // part of the chain above the edit cooked. At most maxAnchors boundaries exist at a time.
    void noteEdited(NodeId id);
    static constexpr size_t maxAnchors = 16;
    static inline size_t anchorMinPoints = 1024;  // process-wide tuning knob; SIZE_MAX turns the boundaries off

    // Called by a node whenever its revision changes. The network remembers the last few so a caller that holds a watermark (a revision it
    // has dealt with) can ask which nodes changed since, instead of looking at all of them. A child network also logs the touch in its
    // parent as a touch of the subnet node that owns it (as do its topology and display changes).
    void noteTouched(NodeId id, std::uint64_t revision);
    // The newest revision any node of this network was touched at (0 when none was).
    std::uint64_t touchRevision() const { return touchLog_.empty() ? touchedFloor_ : touchLog_.back().first; }
    // Adds the ids of the nodes touched after `watermark` to `out`; false when the log no longer reaches back that far (look at everything).
    // @scriptable ignore=true
    bool touchedSince(std::uint64_t watermark, std::vector<NodeId>& out) const;
    // The touch revision of the last change of the topology (see topologyRevision), so a watermark tells whether nodes or wires changed since.
    // @scriptable ignore=true
    std::uint64_t rewiredAt() const { return rewiredAt_; }
    // The nodes with an input wired to `id` (one entry per wired input), in no particular order.
    const std::vector<NodeId>& consumersOf(NodeId id) const {
        static const std::vector<NodeId> none;
        const auto it = consumers_.find(id);
        return it == consumers_.end() ? none : it->second;
    }
    // The nodes that depend on any of `from` (they included): through wiring and through expression references.
    std::unordered_set<NodeId> dependentsOf(const std::vector<NodeId>& from) const;

    // structural = false is for an edit that cannot change which nodes depend on time (a plain parameter value), so setTime keeps its cache.
    void markDirty(NodeId id, bool structural = true);

    // Called by a node when the node names its expressions refer to change.
    void referencesChanged(NodeId id, const std::set<std::string>& before, const std::set<std::string>& after);
    // True when the reverse indexes agree with a scan of the graph (for tests).
    bool indexesConsistent() const;

    // @scriptable release_gil
    GeometryHandle cook(NodeId id);
    // The same for a node whose output is an image (a render node); each throws for a node of the other output type.
    // @scriptable ignore=true
    ImageHandle cookImage(NodeId id);
    // Cooks the node (what is upstream of it too) and keeps the result as its frozen geometry; throws for a bypassed node.
    // Node::setFrozenGeometry(nullptr) unfreezes.
    // @scriptable release_gil
    void freezeNode(NodeId id);
    void setDisplayNode(NodeId id);
    // Throws std::runtime_error for a node that does not output an image; invalidNodeId clears it.
    void setImageDisplayNode(NodeId id);
    // @scriptable release_gil
    GeometryHandle cookDisplay() { return cook(displayNode_); }

    // Upstream nodes of id (inclusive) in execution order.
    std::vector<NodeId> executionOrder(NodeId id) const;

    // Chains of point-wise nodes are compiled into one kernel; intermediate nodes of a fused chain
    // are not cooked or cached, and the display node and fan-out points always break a chain.
    void setFusionEnabled(bool enabled) { fusionEnabled_ = enabled; }
    // A network inside a subnet follows its parent's setting.
    bool fusionEnabled() const { return parent_ ? parent_->fusionEnabled() : fusionEnabled_; }
    size_t fusedChainCount() const { return fusedChainCount_.load(); }

    // Independent branches and large kernels run on a pool of `threads` threads in total (1 = single
    // threaded, the caller only). Cooking plans the dirty nodes, groups them by dependency level and runs
    // each level in parallel; results do not depend on the thread count.
    void setThreadCount(size_t threads);
    size_t threadCount() const { return pool()->concurrency(); }

    // Called around the parallel part of every cook, on the thread that started the cook. `leave` may return a token that `enter` receives
    // back; the Python module uses them to give up the interpreter lock while worker threads run nodes (a thread that holds the lock
    // and waits for workers that need it would never finish). Set once at startup, not during a cook.
    struct CookThreadHooks {
        std::function<void*()> leave;
        std::function<void(void*)> enter;
    };
    static void setCookThreadHooks(CookThreadHooks hooks);

    // Callable from any thread: makes the cook in progress throw CookCancelled before it starts its next node.
    // Nodes that already finished keep their results; ignored when no cook is running.
    void cancel();
    // True from cancel() until the cook ends; a node that cannot poll (a running Python script) is stopped from another thread by it.
    bool isCancelRequested() const { return cancelRequested(); }

    // Progress of the cook in progress, for a status display. Set it before cooking, not during. The callback is called on whatever thread
    // runs a node (independent branches run in parallel, so calls can overlap: keep it short and thread-safe), when a node starts (fraction 0),
    // when it finishes (1) and whenever it calls CookContext::progress. nodesTotal counts the nodes planned so far; a subnet or loop adds its
    // inner nodes when it starts, so the total grows while the cook runs. Counts restart with each cook of the root network.
    struct CookProgress {
        size_t nodesDone = 0;
        size_t nodesTotal = 0;
        const Network* network = nullptr;   // the network `node` belongs to (a subnet's inner network is not the root)
        NodeId node = invalidNodeId;
        double fraction = 0.0;              // within `node`
    };
    using ProgressCallback = std::function<void(const CookProgress&)>;
    void setProgressCallback(ProgressCallback callback) { root().progressCallback_ = std::move(callback); }
    // What CookContext::progress and checkCancelled call.
    void reportProgress(NodeId node, double fraction);
    void throwIfCancelled() const;

    // Per-node timings of the latest cooks; see Node::stats().
    std::string profileReport() const;
    void resetProfile();
    // Wall-clock milliseconds of the root's latest cook pass (a cook that found something dirty; a request answered from the cache is not a
    // pass), and of all passes since this network was made or resetProfile.
    double lastCookMillis() const;
    double totalCookMillis() const;

    // Records one event per cooked task (node, thread, start, duration) while enabled; a subnet's network records into its root's.
    // writeTrace emits Chrome trace JSON for chrome://tracing and Perfetto. Recording does not change any result.
    // Off by default (geometry that never gets keys allocates nothing). When on, a node whose output has anonymous primitives gets them
    // stamped with `<node key>#p<index>` right after it cooks, so every shape that leaves the graph can be selected and bound by key.
    void setStampAnonymousShapes(bool enabled) { root().stampAnonymousShapes_ = enabled; }
    bool stampAnonymousShapes() const { return root().stampAnonymousShapes_.load(); }
    void setTraceEnabled(bool enabled) { root().traceEnabled_ = enabled; }
    bool traceEnabled() const { return root().traceEnabled_.load(); }
    void clearTrace();
    size_t traceEventCount() const;
    std::string traceJson() const;
    void writeTrace(const std::string& path) const;

    // A network owned by a subnet node shares its parent's kernel cache and thread pool, and keeps none of its own. A root makes its own the
    // first time it cooks or is asked for them (call these on one thread before cooking from several).
    KernelCompiler& compiler() { return parent_ ? parent_->compiler() : ownCompiler(); }
    const KernelCompiler& compiler() const { return parent_ ? parent_->compiler() : ownCompiler(); }
    ThreadPool* pool() const { return parent_ ? parent_->pool() : ownPool(); }
    Network* parent() const { return parent_; }
    NodeId ownerNode() const { return owner_; }
    // Node uids (Node::uid) come from one counter per document, kept by the root network. reserveUid is for a node loaded with a saved uid:
    // the counter moves past it so a later node never takes the same one.
    uint32_t takeUid() { return isMirror() ? 0 : root().nextUid_++; }
    void reserveUid(uint32_t uid) { if (isMirror()) return; Network& r = root(); if (uid >= r.nextUid_) r.nextUid_ = uid + 1; }
    // A mirror holds copies of nodes that are elsewhere in the document (an instance's contents, instanceNode.h), as does every network inside
    // it: its nodes take no uids. It changes while the document cooks, so nothing of it may reach the networks around it: the paths that leave
    // it are no references of the subnet node at its edge (those of the nodes it copies already are).
    bool isMirror() const { return mirror_ || (parent_ != nullptr && parent_->isMirror()); }
    bool isMirrorEdge() const { return mirror_; }

    // What the instances of the document made, shared among those that would make the same (docs/instances.md); the root's.
    // @scriptable ignore=true
    InstanceCooks& instanceCooks() const;
    // Forgets it, for a change that no revision shows (a font that was installed).
    void dropInstanceCooks();
    // How many times an instance cooked its copy, and how many times one took what another had made.
    size_t instanceCooksMade() const;
    size_t instanceCooksTaken() const;
    // The instances, by uid, that show their definition at their network's own time instead of the time they work out: those an editor is
    // editing in place. View state: neither saved nor kept by undo. The caller marks the nodes dirty.
    // @scriptable ignore=true
    void setPlainInstances(std::set<std::uint32_t> uids);
    bool isPlainInstance(std::uint32_t uid) const { return root().plainInstances_.count(uid) != 0; }
    // 0 while there are none.
    std::uint64_t plainInstancesRevision() const { return root().plainRevision_; }
    void setMirror(bool mirror) { mirror_ = mirror; }
    // The uids of the subnets around this network, outermost first, each followed by '/'; the start of every shape key made inside it.
    std::string keyPrefix() const;
    void setParent(Network* parent, NodeId owner);
    // Rebuilds every node's references, inner networks first: an absolute path's reference depends on how deep its network is.
    void refreshDepthReferences();
    // Edits inside a child network dirty the owning subnet node. The subnet turns this off while it updates its
    // own child during a cook. Returns the previous setting.
    bool setPropagateToParent(bool enabled) {
        const bool previous = propagateToParent_;
        propagateToParent_ = enabled;
        return previous;
    }

    // Geometry fed to `subnetInput` nodes of this network (set by the owning subnet before it cooks).
    void setExternalInputs(const std::vector<GeometryHandle>& inputs);
    GeometryHandle externalInput(int index) const;
    // Marks every node whose expressions reference `nodeName` (e.g. "parent") dirty.
    void invalidateReferencesTo(const std::string& nodeName);
    bool anyDependsOnTime() const;
    // Only nodes whose parameters depend on time (keyframes, `time`/`frame` in expressions, or references
    // to such parameters on other nodes) are invalidated when the time changes. Returns whether any node was.
    bool setTime(double t);
    double time() const { return time_; }
    // Evaluates every animated parameter of the network and of those inside it at its current time, as a cook of all of it would.
    // @scriptable ignore=true
    void settleParams();
    void setFps(double fps) { fps_ = fps; }
    double fps() const { return fps_; }

    // Value of a float parameter at the current time (evaluates expressions and keyframes).
    float paramValue(NodeId id, const std::string& name);
    // The same at time t (seconds), for drawing a parameter over time: the current time stays, nothing is marked dirty, and the
    // parameters it reached are resolved at the current time again before it returns. A `parent.` reference reads the parent network at
    // the parent's own time.
    float paramValueAt(NodeId id, const std::string& name, double t);
    // The same at the current time, changing nothing at all, not even the values the nodes hold resolved: safe beside another reader.
    // @scriptable ignore=true
    float paramValueQuiet(NodeId id, const std::string& name) const;
    // The same at time t.
    // @scriptable ignore=true
    float paramValueQuiet(NodeId id, const std::string& name, double t) const;
    bool dependsOnTime(NodeId id) const;

    // Animation layers (docs/animLayers.md). The table, bottom first, belongs to the root network: a subnet's calls reach the root's. A
    // parameter's own value, keys or expression are the base, below every layer; each layer that applies (not muted, and soloed when any
    // layer is) combines the parameter's animation on it, if it has any, by the layer's mode and weight. A call naming an id that is not in
    // the table throws std::runtime_error. Every change marks the nodes with animation on the layers it touches dirty; it is part of the
    // graph's undo state (GraphSnapshot), and saved with the root graph.
    const std::vector<AnimLayer>& animLayers() const;
    // The table itself, which undo snapshots keep: it is never changed in place, so it stays what it was when taken.
    // @scriptable ignore=true
    std::shared_ptr<const std::vector<AnimLayer>> sharedAnimLayers() const { return root().animLayers_; }
    // @scriptable ignore=true
    const AnimLayer* findAnimLayer(std::uint32_t id) const;
    // The id of the layer of that name, 0 when there is none.
    std::uint32_t animLayerId(const std::string& name) const;
    // Adds a layer at the top and returns its id. The name is made unique ("Layer 2" for a second "Layer"); an empty one becomes "Layer".
    std::uint32_t addAnimLayer(const std::string& name, AnimLayerMode mode = AnimLayerMode::automatic);
    // Removes the layer and every parameter's animation on it, in every network of the tree.
    void removeAnimLayer(std::uint32_t id);
    // A new layer directly above this one, named "<name> copy" (made unique), with its mode, weight, weight keys, colour and mute (not solo
    // or lock), and a copy of every parameter's animation on it, in every network of the tree. Returns its id.
    std::uint32_t duplicateAnimLayer(std::uint32_t id);
    // Throws std::runtime_error for an empty name or one another layer has.
    void renameAnimLayer(std::uint32_t id, const std::string& name);
    // Moves the layer to `index` in the table (0 is the bottom, clamped to the table).
    void moveAnimLayer(std::uint32_t id, int index);
    void setAnimLayerMode(std::uint32_t id, AnimLayerMode mode);
    void setAnimLayerWeight(std::uint32_t id, float weight);
    // Keys for the weight (empty keys: back to the plain weight).
    void setAnimLayerWeightKeys(std::uint32_t id, std::vector<Keyframe> keys);
    void setAnimLayerMuted(std::uint32_t id, bool muted);
    void setAnimLayerSolo(std::uint32_t id, bool solo);
    void setAnimLayerLocked(std::uint32_t id, bool locked);
    // The colour an editor shows the layer in, 0xRRGGBB (0: none given). It changes no value.
    void setAnimLayerColour(std::uint32_t id, std::uint32_t colour);
    // Makes the table this one, as a load or an undo does: ids, names and order as given.
    void setAnimLayers(std::vector<AnimLayer> layers);
    // Whether the layer combines at all now: not muted, and soloed when any layer is.
    bool animLayerApplies(std::uint32_t id) const;
    // Where keys go: an editor's choice, saved with the root graph and kept in its undo snapshots. 0 is the base. Setting an id not in the table throws.
    std::uint32_t activeAnimLayer() const;
    void setActiveAnimLayer(std::uint32_t id);
    // How the parameter combines on an automatic layer, from its "combine:" tag (add, multiply, override); without one a choice is override
    // and anything else add.
    ParamCombine paramCombine(NodeId id, const std::string& name) const;
    // The parameter's value at time t from the base and the applying layers below `layer` (`layer` 0: the base alone).
    float paramValueBelowLayer(NodeId id, const std::string& name, std::uint32_t layer, double t);
    // The value to key on `layer` (0: the base) at time t so that the parameter shows `wanted` there. False, with the reason, when there is
    // none: the layer does not apply, its weight is 0 (or off for a discrete parameter), its mode cannot reach the value, or a layer above it
    // that applies animates the parameter too. Locked layers are the caller's to refuse.
    // @scriptable out=value,why
    bool layerValueFor(NodeId id, const std::string& name, std::uint32_t layer, float wanted, double t, float& value, std::string& why);

private:
    std::shared_ptr<void> lifetime_ = std::make_shared<char>();
    std::uint64_t generation_ = 0;

    struct Slot {
        std::unique_ptr<Node> node;
        std::vector<NodeId> inputs;
    };

    Slot& slot(NodeId id);
    const Slot& slot(NodeId id) const;
    bool reaches(NodeId from, NodeId target) const;
    void fitInputs(Slot& s);
    size_t consumerCount(NodeId id) const;
    void addEdge(NodeId from, NodeId to) { consumers_[from].push_back(to); }
    void removeEdge(NodeId from, NodeId to);
    void indexReferences(const Node& n, bool add);
    void markAllDirty();
    struct CookTask {
        NodeId tail = invalidNodeId;
        std::vector<NodeId> chain;  // fused point-wise chain, tail first (empty for ordinary nodes)
        std::vector<NodeId> inputs;
        std::vector<NodeId> absorbed;  // merge nodes folded into this merge task
        AttribClass cls = AttribClass::point;
        int level = 0;
    };
    void cookNode(NodeId id);
    CookTask buildTask(NodeId id);
    void planCook(NodeId id, std::map<NodeId, CookTask>& tasks);
    void appendProfileRows(std::string& out, int depth) const;
    void runTask(const CookTask& task);
    Network& root() { return parent_ ? parent_->root() : *this; }
    const Network& root() const { return parent_ ? parent_->root() : *this; }
    struct TraceEvent {
        std::string name, type;
        int thread = 0;
        double startUs = 0.0, durationUs = 0.0;
        size_t chain = 1;
    };
    void recordTrace(TraceEvent event);
    void collectMergeInputs(NodeId id, CookTask& task);
    bool cancelRequested() const { return parent_ ? parent_->cancelRequested() : cancelRequested_.load(); }
    void evaluateParams(Node& n);
    float resolveSymbol(NodeId owner, const std::string& symbol);
    bool paramDependsOnTime(NodeId id, const std::string& name, std::set<std::pair<NodeId, std::string>>& visiting) const;
    // A parameter read through a path is evaluated without writing anything (no resolved value, no evaluating_), so networks that cook
    // on other threads can be read; the visits span networks so a cycle through several of them is found.
    using PathVisits = std::set<std::tuple<const Network*, NodeId, std::string>>;
    // `below`: stack only the layers below this one (0: the base alone); allAnimLayers stacks them all.
    static constexpr std::uint32_t allAnimLayers = 0xFFFFFFFFu;
    float quietParamValue(NodeId id, const std::string& name, double time, PathVisits& visiting, std::uint32_t below = allAnimLayers) const;
    float quietSymbol(NodeId owner, const std::string& symbol, double time, PathVisits& visiting) const;
    bool paramFollowsTime(NodeId id, const std::string& name, PathVisits& visiting) const;
    bool symbolFollowsTime(NodeId owner, const std::string& symbol, PathVisits& visiting) const;
    float pathValue(NodeId owner, const std::string& symbol, double time, PathVisits& visiting) const;
    float quietWorldValue(NodeId id, WorldValue value, double time, PathVisits& visiting) const;
    bool worldFollowsTime(NodeId id, PathVisits& visiting) const;
    // `turned`: the sum of the rotations too, when it is not null.
    Matrix2D quietWorldMatrix(NodeId id, double time, PathVisits& visiting, double* turned) const;
    // Whether what a node path parameter of the node names changes with time, or where either of the two is on the page does.
    bool linksFollowTime(NodeId id) const;
    struct PathStop {
        const Network* network = nullptr;
        NodeId id = invalidNodeId;   // invalidNodeId with a network: the top network itself, which no node holds
    };
    // The stops after each name of `path`, then the node it ends on; false when it leads nowhere.
    bool walkPath(NodeId from, const ParamPath& path, std::vector<PathStop>& steps) const;
    void rewriteSymbols(NodeId id, const std::map<std::string, std::string>& renames);
    void rewritePathsTo(const Network& renamed, NodeId renamedId, const std::string& newName);
    void rewritePathsInto(NodeId id, int depth, const std::map<std::string, std::string>& renames);
    void countOutward(const std::set<std::string>& references, int delta);

    // Expressions are evaluated recursively; a longer chain of parameters that refer to each other is an error instead of a stack overflow.
    static constexpr size_t maxExpressionDepth = 400;

    std::map<NodeId, Slot> slots_;
    // The nodes setTime recooks: those with an expression, keys or a playhead dependency, and subnets that contain one. Rebuilt after any edit
    // that can change which nodes those are (a structural markDirty, node added or removed).
    std::deque<NodeId> anchors_;
    mutable std::vector<NodeId> timeAffected_;
    mutable bool timeAffectedValid_ = false;
    // invalidateTimeCache bumps the root's timeEpoch_ instead of walking every network below: a network whose timeEpochSeen_ is behind
    // rebuilds timeAffected_ at its next setTime. That drops more caches than the walk did (all of them), never fewer. Epochs come from
    // one process-wide counter, so a subnet moved into another tree never matches its new root by chance.
    std::atomic<std::uint64_t> timeEpoch_;   // only the root's is used; an instance may bump it while others cook
    mutable std::uint64_t timeEpochSeen_ = 0;
    // Reverse indexes, kept in step with every change of wiring and of expression references: consumers_ holds one entry per wired
    // input (so a node wired twice into one consumer appears twice), referrers_ the nodes whose expressions mention a node name.
    // Lazy (LazyContainer): most subnets leave all but names_ empty, and an empty standard map allocates.
    LazyContainer<std::unordered_map<NodeId, std::vector<NodeId>>> consumers_;
    LazyContainer<std::map<std::string, std::set<NodeId>>> referrers_;
    LazyContainer<std::map<std::string, int>> outward_;
    std::unordered_map<std::string, NodeId> names_;
    mutable LazyContainer<std::map<std::string, size_t>> suffixHint_;  // uniqueName: every number below the hint is taken for that stem
    void forgetName(const std::string& name);
    void markDownstream(NodeId id, std::unordered_set<NodeId>& seen);
    // A subnet's `parent.x` expressions follow the owner's parameters, so its cache goes stale with the owner's.
    void invalidateTimeCache();
    // The animation layer table, the next layer id and the active layer: only the root's are used. A table is never changed in place, so
    // undo snapshots share it until it changes.
    std::shared_ptr<const std::vector<AnimLayer>> animLayers_ = std::make_shared<const std::vector<AnimLayer>>();
    std::uint32_t nextAnimLayerId_ = 1;
    std::uint32_t activeAnimLayer_ = 0;
    AnimLayer& editAnimLayer(std::uint32_t id, std::vector<AnimLayer>& table);
    void replaceAnimLayers(std::vector<AnimLayer> table, std::uint32_t touched);
    void markAnimLayerUsers(std::uint32_t layer);
    // The compiled expressions of the base and of every layer, and whether a layer's keys or keyed weight make the parameter follow time.
    static std::vector<const KernelSpec*> expressionSpecsOf(const Node::FloatParam& p);
    bool layerKeysFollowTime(const Node::FloatParam& p) const;
    template <typename LayerValue>
    float stackAnimLayers(NodeId id, const std::string& name, const Node::FloatParam& p, float base, double time, std::uint32_t below,
                          LayerValue layerValue) const;
    NodeId nextId_ = 1;
    uint32_t nextUid_ = 1;   // only the root's is used
    std::uint64_t topologyRevision_ = 0;
    std::uint64_t rewiredAt_ = 0;
    // Holds at least the newest maxTouchLog touches and at most twice that (trimmed in halves). A vector: a deque of these 16 byte entries
    // allocates each one apart on MSVC.
    static constexpr size_t maxTouchLog = 8192;
    std::vector<std::pair<std::uint64_t, NodeId>> touchLog_;
    std::uint64_t touchedFloor_ = 0;   // the newest revision dropped from the log
    void bumpTopology(NodeId affected = invalidNodeId);   // also logs `affected` as touched; takes a number from a process-wide counter, so no two networks ever share a revision
    NodeId displayNode_ = invalidNodeId;
    NodeId imageDisplayNode_ = invalidNodeId;
    // Made on first use and dropped when the network gets a parent, so subnets (and their copies in undo snapshots) carry none.
    KernelCompiler& ownCompiler() const;
    ThreadPool* ownPool() const;
    mutable std::unique_ptr<KernelCompiler> ownCompiler_;
    size_t threads_ = 0;
    void notifyOwner(bool structural = true) {
        if (parent_ && propagateToParent_) parent_->markDirty(owner_, structural);
    }

    Network* parent_ = nullptr;
    NodeId owner_ = invalidNodeId;
    bool propagateToParent_ = true;
    bool mirror_ = false;
    mutable std::shared_ptr<InstanceCooks> instanceCooks_;   // the root's
    std::set<std::uint32_t> plainInstances_;                 // the root's
    std::uint64_t plainRevision_ = 0;
    std::vector<GeometryHandle> externalInputs_;
    double time_ = 0.0;
    double fps_ = 24.0;
    std::set<std::pair<NodeId, std::string>> evaluating_;
    bool fusionEnabled_ = true;
    std::atomic<size_t> fusedChainCount_{0};
    std::atomic<bool> cooking_{false};
    double lastPassMs_ = 0.0;   // the root's; see lastCookMillis
    double totalPassMs_ = 0.0;
    std::atomic<bool> cancelRequested_{false};
    std::atomic<size_t> progressDone_{0}, progressTotal_{0};   // the root's; nested networks add to it
    ProgressCallback progressCallback_;
    mutable std::unique_ptr<ThreadPool> pool_;
    std::atomic<bool> traceEnabled_{false};
    std::atomic<bool> stampAnonymousShapes_{false};
    mutable std::mutex traceMutex_;
    std::vector<TraceEvent> traceEvents_;
};

}  // namespace jitnodes
