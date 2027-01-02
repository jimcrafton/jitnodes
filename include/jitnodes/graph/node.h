#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "jitnodes/audio/audioStep.h"
#include "jitnodes/core/flatMap.h"
#include "jitnodes/core/lazyContainer.h"
#include "jitnodes/core/matrix2d.h"
#include "jitnodes/geo/geometry.h"
#include "jitnodes/graph/animation.h"
#include "jitnodes/graph/ramp.h"
#include "jitnodes/jit/kernel.h"

namespace jitnodes {

using NodeId = uint32_t;
inline constexpr NodeId invalidNodeId = 0;

class Network;
class RenderResult;   // renderer.h

// What a wire carries. Every node that existed before typed wires has geometry inputs and a geometry output.
// @scriptable ignore=true
enum class PortType { geometry, image };

// An image on a wire: the result of a render node. Shared and immutable, so caching and undo never copy pixels.
using ImageHandle = std::shared_ptr<const RenderResult>;

// A cooked result of either type; only the member that matches the port type is set.
// @scriptable ignore=true
struct Value {
    GeometryHandle geometry;
    ImageHandle image;
};

struct CookTimings {
    double compileMs = 0.0;
    double kernelMs = 0.0;
};

// @scriptable ignore=true
struct CookContext {
    KernelCompiler& compiler;
    double time = 0.0;
    ThreadPool* pool = nullptr;      // for data-parallel work inside a node; may be null
    CookTimings* timings = nullptr;  // nodes add their compile/kernel time here; may be null
    Network* network = nullptr;      // the network that is cooking this node
    NodeId node = invalidNodeId;     // the node being cooked (an id of `network`)

    // For a node whose cook takes long (a simulation step loop): `fraction` (0..1) is how far through its own work it is. Reaches the
    // network's progress callback, and, like checkCancelled(), throws CookCancelled when Network::cancel() was called. Cheap; may be called
    // from any thread of the cook. Does nothing without a network.
    void progress(double fraction) const;
    void checkCancelled() const;

    // The key a shape generator stamps on its geometry (Geometry::addShapePrimitive): the uids of the subnets around the node, then the node's
    // own uid, then "#local" for a node that makes several shapes. Built from uids only, so animating a parameter or moving the node does not
    // change it. Empty (anonymous) without a network.
    std::string shapeKey(std::string_view local = {}) const;
};

// @scriptable ignore=true
struct NodeStats {
    size_t cooks = 0;
    double lastCookMs = 0.0;
    double totalCookMs = 0.0;
    double lastCompileMs = 0.0;
    double lastKernelMs = 0.0;
    size_t lastChainLength = 1;
    NodeId fusedInto = 0;  // tail node that cooked this node as part of a fused chain (0 = none)
};

// @scriptable ignore=true
struct PointKernel {
    KernelSpec spec;
    std::vector<float> params;
};

class Node;

// What kind of value a parameter holds, as Node::paramKind says it. An editor lets only a scalar be changed by dragging. `number` is a number
// that is typed only, `none` is no such parameter.
enum class ParamKind { none, scalar, number, color, choice, ramp, text };

// What Node::save and Node::load talk to, so a node does not depend on the file format. standard() writes or reads what every node has
// (position, bypass, freeze, spare names, parameters, expressions, keyframes); number, text and geometry are fields of the node's own, kept
// apart from those. A reader returns false for a field that is not in the file (a file from before the field existed).
// @scriptable ignore=true
class NodeWriter {
public:
    virtual ~NodeWriter() = default;
    virtual void standard(const Node& node) = 0;
    virtual void number(const std::string& name, double value) = 0;
    virtual void text(const std::string& name, const std::string& value) = 0;
    virtual void geometry(const std::string& name, const GeometryHandle& value) = 0;
};

// @scriptable ignore=true
class NodeReader {
public:
    virtual ~NodeReader() = default;
    virtual void standard(Node& node) = 0;
    virtual bool number(const std::string& name, double& value) const = 0;
    virtual bool text(const std::string& name, std::string& value) const = 0;
    virtual bool geometry(const std::string& name, GeometryHandle& value) const = 0;
};

// The parameters of a `transform` node, which an object container (Node::hasObjectTransform) has too: tx ty rot sx sy skew px py.
const std::vector<std::string>& transformParamNames();
bool isTransformParam(const std::string& name);
// What such a parameter starts at: 1 for sx and sy, else 0.
float transformParamDefault(const std::string& name);
// The matrix of a node's transform parameters at the time of its latest evaluation (TransformValues, transformValuesMatrix), before any offset.
Matrix2D transformParamsMatrix(const Node& node);

// @scriptable holder=shared
class Node {
public:
    Node(std::string typeName, int inputCount);
    virtual ~Node();
    Node(const Node&) = delete;
    Node& operator=(const Node&) = delete;

    NodeId id() const { return id_; }
    // Unlike the id, which only has to be unique in its network, the uid is unique in the whole document (a per-document counter held by the
    // root network), is saved with the node and survives undo and moving the node between subnets. Paste gives a copy a fresh one.
    // setUid(0) takes a fresh uid; any other value is a load putting back what was saved.
    uint32_t uid() const { return uid_; }
    std::string uidText() const;   // base 36
    void setUid(uint32_t uid);
    const std::string& typeName() const { return typeName_; }
    const std::string& name() const { return name_; }
    int inputCount() const { return inputCount_; }

    // Float parameters have a base value and may instead be driven by an expression or keyframes.
    // getFloat returns the value resolved for the time of the latest evaluation (cook).
    void setFloat(const std::string& name, float value);
    float getFloat(const std::string& name) const;
    bool hasFloat(const std::string& name) const { return floats_.count(name) != 0; }

    // Spare parameters are added at run time (promoted subnet parameters, user parameters). They behave
    // like declared ones and are saved with the node. Adding one that exists keeps it as spare with `defaultValue`; throws
    // std::runtime_error for the name of a declared parameter (an object transform's tx, ...) or of a string parameter.
    void addSpareFloat(const std::string& name, float defaultValue);
    // Drops a spare parameter with its expression and keyframes; false when there is no such spare parameter.
    bool removeSpareFloat(const std::string& name);
    // Gives a spare parameter another name and keeps its value, expression, keyframes and tags. Throws std::runtime_error when `from` is not a spare
    // parameter or `to` already exists. Expressions elsewhere that read it (`parent.<from>` inside a subnet) are not changed here, see renameSpareParameter.
    void renameSpareFloat(const std::string& from, const std::string& to);
    // The limits a node type gives a float (a wrangle's `| gain(0, 10) |`): what a typed or dragged value in an editor is kept within, and
    // the range of a slider when both exist. They are not enforced when the node cooks (an expression may go beyond them). False when
    // there is no such limit; Python gets `ok, value = node.float_minimum(name)`.
    // @scriptable out=value
    virtual bool floatMinimum(const std::string& name, float& value) const;
    // @scriptable out=value
    virtual bool floatMaximum(const std::string& name, float& value) const;
    bool isSpare(const std::string& name) const { return spare_.count(name) != 0; }
    std::vector<std::string> spareNames() const { return std::vector<std::string>(spare_.begin(), spare_.end()); }
    float baseFloat(const std::string& name) const;  // the stored value, ignoring any expression or keyframes
    std::vector<std::string> floatNames() const;
    std::vector<std::string> stringNames() const;

    // Parameter tags describe a float parameter the way tags describe a node: each is a plain value or "key:value". The node type adds them
    // where it declares the parameter (tagParam), so they are not saved with the node and never affect cooking. An editor reads them: parameters
    // sharing a "group:<name>" tag belong in one row, "kind:color" with "channel:r|g|b|a" says that row is a colour, "unit:<step>" is how much a
    // drag moves the value per pixel.
    const std::vector<std::string>& paramTags(const std::string& name) const;
    bool hasParamTag(const std::string& name, const std::string& tag) const;
    std::optional<std::string> paramTagValue(const std::string& name, const std::string& key) const;  // as tagValue, for one parameter
    // The tags a person added to a parameter (spare ones have no others). They are saved with the node ("ptags"); the declared ones are not.
    // setParamTags replaces the user's tags and keeps the declared ones; a tag the type already declares is not stored twice.
    const std::vector<std::string>& userParamTags(const std::string& name) const;
    void setParamTags(const std::string& name, std::vector<std::string> tags);
    void addParamTag(const std::string& name, const std::string& tag);
    // A float is a scalar unless its tags say otherwise: "kind:color", "choices:..." or any other "kind:" than "kind:scalar" (a number).
    ParamKind paramKind(const std::string& name) const;

    // Expression symbols: own parameter names, time, frame, pi, and node.param references to other
    // nodes by name. Setting an expression replaces keyframes; an empty text clears it. Throws on
    // syntax errors and leaves the parameter unchanged.
    void setExpression(const std::string& name, const std::string& text);
    const std::string& expression(const std::string& name) const;
    void setKeyframes(const std::string& name, std::vector<Keyframe> keys);
    const std::vector<Keyframe>& keyframes(const std::string& name) const;
    // Clears the base's expression and keys and the parameter's animation on every animation layer.
    void clearAnimation(const std::string& name);
    // Driven by anything: the base's expression or keys, or an animation layer.
    bool isAnimated(const std::string& name) const;

    // Animation layers (docs/animLayers.md): a parameter may have keys or an expression on any layer of its root network's table, which
    // combine on top of the base (its value, keys or expression: what setExpression and setKeyframes set). `layer` is a table id, never 0
    // (the base): that throws std::runtime_error. Setting keys replaces the layer's expression and the reverse; empty keys or text remove the
    // parameter from that layer. The node does not check that the layer is in the table (it may be outside any network).
    void setLayerKeyframes(const std::string& name, std::uint32_t layer, std::vector<Keyframe> keys);
    void setLayerExpression(const std::string& name, std::uint32_t layer, const std::string& text);
    const std::vector<Keyframe>& layerKeyframes(const std::string& name, std::uint32_t layer) const;
    const std::string& layerExpression(const std::string& name, std::uint32_t layer) const;
    void clearLayerAnimation(const std::string& name, std::uint32_t layer);
    // The layers the parameter has animation on, in the order they were added (the table's order is what counts when they combine).
    std::vector<std::uint32_t> animLayersOf(const std::string& name) const;
    // Whether any parameter has animation on `layer` (0: on any layer).
    bool usesAnimLayer(std::uint32_t layer = 0) const;
    // Moves every parameter's animation from layer `from` to `to` for each entry; a layer not in `ids` stays. Used by paste.
    // @scriptable ignore=true
    void remapAnimLayers(const std::map<std::uint32_t, std::uint32_t>& ids);
    // Hands each expression (the base's and every layer's) to `rewrite` and sets the result when it differs. A node path parameter that is
    // set comes after them as `nodepath("<its text>")`, so that whatever rewrites paths rewrites links too.
    // @scriptable ignore=true
    void rewriteExpressions(const std::function<std::string(const std::string&)>& rewrite);
    // Hands each expression that is not empty to `visit`, in the order rewriteExpressions does.
    // @scriptable ignore=true
    void forEachExpression(const std::function<void(const std::string&)>& visit) const;
    // The names of the nodes this node's expressions read (`line1` for `line1.length`, `parent` for `parent.amount` or a ramp's
    // parent reference) and those its cook reads itself (readNodes): what must still be found by that name for them to work.
    const std::set<std::string>& referencedNodes() const { return referencedNodes_; }

    void setString(const std::string& name, const std::string& value);
    const std::string& getString(const std::string& name) const;

    // A ramp parameter is a string parameter whose text is a Ramp (see ramp.h), declared with declareRamp. It is saved, undone, copied and sent to
    // Python as that string; an editor that sees isRampParam shows a curve instead of a text field. A text that is not a ramp is stored as typed
    // (Ramp::check tells an editor first) and makes the cook throw.
    bool isRampParam(const std::string& name) const { return rampParams_.count(name) != 0; }
    std::vector<std::string> rampNames() const { return std::vector<std::string>(rampParams_.begin(), rampParams_.end()); }
    // The parsed ramp; throws std::runtime_error when the parameter is not a ramp parameter or its text is not a ramp.
    // @scriptable ignore=true
    Ramp getRamp(const std::string& name) const;
    // The text the ramp is made from: the parameter's own, or for `parent.<name>` (see Ramp::parentReference) that ramp of the subnet around
    // the node, followed as far as it goes. Throws std::runtime_error when there is no such parent ramp.
    std::string rampText(const std::string& name) const;

    // Spare ramp parameters are added at run time like spare floats (a subnet's or asset's promoted ramps) and saved with the node.
    // Add throws std::runtime_error when the name is taken or the text is neither a ramp nor a parent reference.
    void addSpareRamp(const std::string& name, const std::string& defaultText);
    bool removeSpareRamp(const std::string& name);
    void renameSpareRamp(const std::string& from, const std::string& to);
    bool isSpareRamp(const std::string& name) const { return spareRamps_.count(name) != 0; }
    std::vector<std::string> spareRampNames() const { return std::vector<std::string>(spareRamps_.begin(), spareRamps_.end()); }
    bool hasString(const std::string& name) const { return strings_.count(name) != 0; }

    // Spare string parameters: plain text added at run time (what an instance gives an exposed string, instanceNode.h), saved with the node.
    // Add throws std::runtime_error when the name is taken. A spare ramp is not one of them.
    void addSpareString(const std::string& name, const std::string& value);
    bool removeSpareString(const std::string& name);
    bool isSpareString(const std::string& name) const { return spareStrings_.count(name) != 0; }
    std::vector<std::string> spareStringNames() const { return std::vector<std::string>(spareStrings_.begin(), spareStrings_.end()); }

    // A node path parameter is a string parameter whose text names another node, as worldx() takes it (`../../curve1`, `/Layer1/curve1`; empty:
    // none). It is a link: an edit or a key of that node, or a move of anything around either node, reaches this one, and renaming, grouping
    // and pasting rewrite the text as they do a path in an expression. Network::linkedNode finds the node.
    bool isNodePathParam(const std::string& name) const { return nodePathParams_.count(name) != 0; }
    std::vector<std::string> nodePathNames() const { return std::vector<std::string>(nodePathParams_.begin(), nodePathParams_.end()); }

    // Geometry parameters hold authored geometry (a drawn curve, a point cloud): saved with the node in full, so they take part in undo
    // snapshots, clips and copies like any other parameter. A null handle and an empty geometry are the same, and read back as an empty one.
    void setGeometryParam(const std::string& name, GeometryHandle geometry);
    const GeometryHandle& geometryParam(const std::string& name) const;
    bool hasGeometryParam(const std::string& name) const { return geometries_.count(name) != 0; }
    std::vector<std::string> geometryNames() const;

    // Bypass: the node is skipped. It returns its first input as it is (an empty geometry when that input is not connected) and does no work of
    // its own. Wins over freeze. Saved with the node.
    void setBypassed(bool bypassed);
    bool bypassed() const { return bypassed_; }

    // Freeze: the node returns this geometry and nothing upstream of it is planned or cooked for it, and an edit upstream does not dirty it or
    // what follows it. A null handle unfreezes. The geometry is saved inline with the node. Network::freezeNode cooks the node and freezes the result.
    void setFrozenGeometry(GeometryHandle geometry);
    bool frozen() const { return frozen_ != nullptr; }
    const GeometryHandle& frozenGeometry() const { return frozen_; }

    // Tags label a node. Each is a plain value ("layer") or "key:value" ("color:red"). They are saved with the node and never affect cooking, so
    // changing them does not dirty it. Matching is on the exact text.
    const std::vector<std::string>& tags() const { return tags_; }
    void setTags(std::vector<std::string> tags);
    bool addTag(const std::string& tag);        // false for an empty tag or one already there
    bool removeTag(const std::string& tag);     // false when absent
    bool hasTag(const std::string& tag) const;
    std::optional<std::string> tagValue(const std::string& key) const;  // the text after the first ':' of the first "key:..." tag

    // Editor layout hint, saved with the graph; it never affects cooking and does not dirty the node.
    void setPosition(float x, float y) {
        if (hasPosition_ && posX_ == x && posY_ == y) return;
        posX_ = x;
        posY_ = y;
        hasPosition_ = true;
        touch();
    }
    // Back to "no saved position" (the editor lays the node out itself).
    void clearPosition() {
        if (!hasPosition_) return;
        posX_ = posY_ = 0.0f;
        hasPosition_ = false;
        touch();
    }
    // Changes to a fresh process-wide value whenever anything the node saves changes (also for a different node made under the
    // same id), so a snapshot can reuse the text it wrote for a node whose revision it still sees.
    uint64_t revision() const { return revision_; }
    // A revision no node has had and none will: for recording a change that is not an edit of one node's own data.
    static uint64_t freshRevision();
    bool hasPosition() const { return hasPosition_; }
    float posX() const { return posX_; }
    float posY() const { return posY_; }

    // Drops this node's cached result so the next cook runs it again. Unlike a parameter edit it touches no revision, notifies nobody and does not
    // reach the nodes downstream: for state the node keeps outside its parameters (a renderer's view). A frozen node keeps its frozen result.
    void invalidateCook() {
        dirty_ = true;
        cooked_.reset();
        cookedImage_.reset();
    }
    bool dirty() const { return dirty_; }
    size_t cookCount() const { return cookCount_; }
    const NodeStats& stats() const { return stats_; }

    // The type of input `index` and of the output. Network::connect refuses a wire whose output type is not the input's type. Geometry unless a
    // node type says otherwise.
    // @scriptable ignore=true
    virtual PortType inputType(int index) const {
        (void)index;
        return PortType::geometry;
    }
    // @scriptable ignore=true
    virtual PortType outputType() const { return PortType::geometry; }
    // True for a node with an image port: the network then cooks it through cookValue instead of cook.
    // @scriptable ignore=true
    virtual bool usesValues() const { return false; }

    // The cook of a geometry-to-geometry node. A node with an image port derives from ValueNode instead and overrides cookValue.
    virtual GeometryHandle cook(CookContext& ctx, const std::vector<GeometryHandle>& inputs) = 0;
    // The cook of a node with an image port: `inputs` holds one Value per cooked input, of the type inputType gives for it, and the result's
    // member for outputType() is the output.
    // @scriptable ignore=true
    virtual Value cookValue(CookContext& ctx, const std::vector<Value>& inputs);
    // The cooked image of an image-output node (null while dirty or for a geometry node).
    // @scriptable ignore=true
    const ImageHandle& cookedImage() const { return cookedImage_; }

    // Point-wise nodes have one input, keep topology, and only rewrite point channels; the
    // network can fuse chains of them into a single kernel.
    virtual bool isPointwise() const { return false; }
    virtual AttribClass attribClass() const { return AttribClass::point; }
    virtual bool pointKernel(PointKernel&) { return false; }

    // Sequential audio nodes (delay, biquad) have one input and are neither point-wise nor fusable: an AudioProgram runs the returned
    // step between kernel stages. `params` receives the values the step reads each block. cook() runs the same step over the whole input.
    virtual std::unique_ptr<AudioStep> audioStep(std::vector<float>&) { return nullptr; }

    // Merge nodes accept any number of inputs in cook, so the network flattens trees of them into one task.
    virtual bool isMerge() const { return false; }

    // Whether the node cooks without this input. An unconnected one is left out of what cook gets, so only the last inputs can be optional. Files
    // leave it out while it is unconnected, and load without it.
    virtual bool inputOptional(int) const { return false; }

    // Nodes with variable inputs start with inputCount() inputs and the network keeps exactly one unconnected input after
    // the last connected one; unconnected inputs are skipped when cooking.
    virtual bool hasVariableInputs() const { return false; }
    // For variable-input nodes: cook() also works with no input connected.
    virtual bool inputsOptional() const { return false; }

    // Container nodes (subnets, assets) own a child network.
    virtual Network* childNetwork() { return nullptr; }
    virtual const Network* childNetwork() const { return nullptr; }
    virtual bool isAssetInstance() const { return false; }  // child graph comes from the asset definition, not the file
    // Drops the child network of a node in no network (clone uses it: a clone keeps no child graph). Nothing for other nodes.
    virtual void releaseChildNetwork() {}
    virtual bool childDependsOnTime() const { return false; }
    // Brings the parameters of everything inside to their values at `time` without cooking anything (Network::settleParams).
    // @scriptable ignore=true
    virtual void settleInside(double time) { (void)time; }
    // True for nodes that read the playhead (CookContext::time) themselves, such as a simulation: the network recooks them when the time changes.
    // The answer may depend on the node's parameters.
    virtual bool dependsOnPlayhead() const { return false; }
    // Asked while planning a cook: false means cook() will not look at its inputs, so they are neither cooked nor required to be connected.
    virtual bool needsInputs() { return true; }
    // A selector node (switch) cooks only one of its inputs. selectedInput() is asked while planning, after the node's parameters have
    // been evaluated for the current time; it returns the input slot to use, and cook() then receives that one geometry.
    virtual bool selectsInput() const { return false; }
    virtual int selectedInput() const { return -1; }
    virtual void onAttached(Network&) {}  // called once the node has an id and owner

    // How the node writes and reads its body: saving, undo snapshots, copy and paste, and loading all go through these. The defaults write and
    // read the standard body only. An override that keeps state of its own writes it with the NodeWriter fields and reads it back in load; it calls
    // Node::save / Node::load for the standard body, and savedStateChanged() whenever that state changes. A subnet's child graph is not part of the
    // body (a snapshot keeps it apart).
    virtual void save(NodeWriter& out) const { out.standard(*this); }
    virtual void load(NodeReader& in) { in.standard(*this); }

    // A node of the same type, name, input count and saved state, outside any network (no id, no wiring, nothing cooked, so it is dirty). Made through
    // the registry. The saved state is what save writes: the standard body and the node type's own fields. A subnet's child graph is not copied
    // (it is not part of the body): a subnet's clone has an empty child, whatever its type's constructor puts there. Geometry is shared, not
    // copied: a GeometryHandle never changes.
    // @scriptable ignore=true
    std::unique_ptr<Node> clone() const;
    // Makes this node's saved state equal to `source`'s without text: the uid, position, bypass, freeze, tags, spare and all parameters with their
    // expressions (already compiled), keyframes, parameter tags and geometry, then the node type's own fields through its save and load. Name,
    // id and wiring stay. A string that differs from the node's own goes through stringChanged afterwards, so a node type that derives state from
    // its text (the wrangle's compiled code, declared parameters and limits) has it. Throws std::runtime_error when the types differ. In a
    // network the node is marked changed.
    // @scriptable ignore=true
    void copyStateFrom(const Node& source);
    // True when `other` is of the same type and holds the same saved state as copyStateFrom copies: the uid, position, flags, tags, spare names,
    // parameter values with their expressions, keyframes and tags, geometry (the same handle, or equal contents) and the node type's own fields.
    // Not compared: id, name, wiring and anything cooked. An override that keeps state outside save and load calls this first.
    // @scriptable ignore=true
    virtual bool hasSameStateAs(const Node& other) const;
    // About how many bytes the state of this clone takes (copyStateFrom's, not what is cooked), without the geometry `other` (null: none)
    // holds too. Of a node type's own fields only what ownStateBytes says is counted.
    // @scriptable ignore=true
    std::size_t stateBytes(const Node* other) const;
    // What a node type that keeps something large by handle (a picture) adds to that: the part of it that `other`, a node of the same type or
    // null, does not hold too.
    // @scriptable ignore=true
    virtual std::size_t ownStateBytes(const Node* other) const {
        (void)other;
        return 0;
    }

    // A `transform` node's offset: a matrix applied after its own values, so what it does to a point is offset x values. It lets the values
    // be zeroed while the result stays where it is. It is never keyed or driven by an expression; it is saved, undone and copied with the
    // node, and a file without it reads as the identity. It is kept at float precision, as parameters are. Other node types have none:
    // transformOffset is the identity, hasTransformOffset is
    // false and setTransformOffset throws std::runtime_error.
    virtual bool hasTransformOffset() const { return false; }
    virtual Matrix2D transformOffset() const { return Matrix2D(); }
    virtual void setTransformOffset(const Matrix2D& offset);

    // An object container (a subnet, an asset instance) carries the `transform` node's parameters (transformParamNames) and offset as its own and
    // applies them to its result. Loop subnets (foreach, solver) and every other node type have none.
    virtual bool hasObjectTransform() const { return false; }

protected:
    // Declares the `transform` node's parameters (transformParamNames) with its defaults and tags.
    void declareTransformParams();
    // For overrides of save and load: a change to the state they write, so a snapshot writes the node out again. It does not dirty the cook.
    void savedStateChanged() { touch(); }
    // The same for a change to that state which also changes what the node cooks: it is marked dirty, as a parameter change does.
    void cookedStateChanged() { markChanged(false); }
    void declareFloat(const std::string& name, float defaultValue);
    // Adds a tag to a declared float parameter (throws for an unknown one); a repeated tag is ignored.
    void tagParam(const std::string& name, const std::string& tag);
    void declareString(const std::string& name, const std::string& defaultValue);
    // A string parameter that holds a Ramp; `defaultText` must be a valid ramp.
    void declareRamp(const std::string& name, const std::string& defaultText);
    void declareNodePath(const std::string& name);
    // Called by setString after a string parameter changed value, before the node is marked dirty. A node type whose text defines
    // parameters (the wrangle's declared ones) adds and removes spare floats here. Must not throw.
    virtual void stringChanged(const std::string& name) { (void)name; }
    // Adds the names of the nodes of this node's network whose parameters cook() reads itself, neither wired in nor named by an expression:
    // an edit, a key or the time then reaches this node through them as through an expression (they are part of referencedNodes()).
    virtual void readNodes(std::set<std::string>& names) const { (void)names; }
    // A node readNodes() named has been renamed: a node type that keeps the name replaces it and calls readNodesChanged().
    virtual void readNodeRenamed(const std::string& from, const std::string& to) { (void)from; (void)to; }
    // Call it when readNodes() would answer something else than before.
    void readNodesChanged() { rebuildReferences(); }
    void declareGeometry(const std::string& name);
    const Network* owner() const { return network_; }
    // For container nodes that hand a value to the graph inside them (the loop counter, read there as `parent.name`): sets a declared
    // parameter during a cook without marking the node dirty.
    void publishFloat(const std::string& name, float value);

private:
    friend class Network;

    void setInputCount(int count) { inputCount_ = count; }

    // Almost every parameter is a plain number, and nodes are made by the thousand, so the expression and keys live out of line.
    struct FloatParam {
        // The parameter's animation on one animation layer: keys or an expression, as the base has.
        struct LayerAnimation {
            std::uint32_t layer = 0;
            std::string expression;
            KernelSpec expressionSpec;
            std::vector<Keyframe> keys;
        };
        struct Animation {
            std::string expression;
            KernelSpec expressionSpec;
            std::vector<Keyframe> keys;
            std::vector<LayerAnimation> layers;
        };
        FloatParam() = default;
        FloatParam(const FloatParam& other)
            : value(other.value), resolved(other.resolved), tags(other.tags), userTags(other.userTags),
              animation(other.animation ? std::make_unique<Animation>(*other.animation) : nullptr) {}
        FloatParam(FloatParam&&) = default;
        FloatParam& operator=(const FloatParam& other) {
            if (this != &other) {
                FloatParam copy(other);
                *this = std::move(copy);
            }
            return *this;
        }
        FloatParam& operator=(FloatParam&&) = default;
        float value = 0.0f;
        float resolved = 0.0f;
        // The declared ones, then the user's. Interned (internTags): every node of a type shares its parameters' lists.
        std::shared_ptr<const std::vector<std::string>> tags;
        std::vector<std::string> userTags;   // the part of tags a person added; the only part a file keeps
        const std::vector<std::string>& tagList() const { return tags ? *tags : emptyTags(); }
        static const std::vector<std::string>& emptyTags() { static const std::vector<std::string> none; return none; }
        std::unique_ptr<Animation> animation;
        bool animated() const { return animation && (!animation->expression.empty() || !animation->keys.empty() || !animation->layers.empty()); }
        bool baseAnimated() const { return animation && (!animation->expression.empty() || !animation->keys.empty()); }
        const std::string& expression() const { return animation ? animation->expression : emptyText(); }
        const KernelSpec& expressionSpec() const { return animation ? animation->expressionSpec : emptySpec(); }
        const std::vector<Keyframe>& keys() const { return animation ? animation->keys : emptyKeys(); }
        const std::vector<LayerAnimation>& layers() const { return animation ? animation->layers : emptyLayers(); }
        const LayerAnimation* layer(std::uint32_t id) const {
            for (const LayerAnimation& entry : layers()) {
                if (entry.layer == id) {
                    return &entry;
                }
            }
            return nullptr;
        }
        Animation& edit() {
            if (!animation) animation = std::make_unique<Animation>();
            return *animation;
        }
        void clear() { animation.reset(); }
        // Drops the base's expression and keys and keeps the layers' animation.
        void clearBase() {
            if (!animation) {
                return;
            }
            if (animation->layers.empty()) {
                animation.reset();
                return;
            }
            animation->expression.clear();
            animation->expressionSpec = KernelSpec();
            animation->keys.clear();
        }
        static const std::vector<LayerAnimation>& emptyLayers() { static const std::vector<LayerAnimation> none; return none; }
        static const std::string& emptyText() { static const std::string none; return none; }
        static const KernelSpec& emptySpec() { static const KernelSpec none; return none; }
        static const std::vector<Keyframe>& emptyKeys() { static const std::vector<Keyframe> none; return none; }
    };

    FloatParam& floatParam(const std::string& name);
    const FloatParam& floatParam(const std::string& name) const;
    // `notify` false: only recomputes referencedNodes_ (a node being attached, whose network indexes it next).
    void rebuildReferences(bool notify = true);
    void markChanged(bool structural = true);
    void touch();

    NodeId id_ = invalidNodeId;
    uint32_t uid_ = 0;
    uint64_t revision_;
    std::string typeName_;
    std::string name_;
    int inputCount_ = 0;
    Network* network_ = nullptr;
    FlatMap<std::string, FloatParam> floats_;   // see FlatMap: a reference to one parameter lasts only until the next is added or removed
    LazyContainer<std::map<std::string, std::string>> strings_;
    LazyContainer<std::set<std::string>> rampParams_;
    LazyContainer<std::set<std::string>> nodePathParams_;
    LazyContainer<std::map<std::string, GeometryHandle>> geometries_;
    LazyContainer<std::set<std::string>> referencedNodes_;
    LazyContainer<std::set<std::string>> spare_;
    LazyContainer<std::set<std::string>> spareRamps_;
    LazyContainer<std::set<std::string>> spareStrings_;
    std::vector<std::string> tags_;
    bool dirty_ = true;
    bool bypassed_ = false;
    GeometryHandle frozen_;
    bool anchor_ = false;    // a fused chain stops below this node (see Network::noteEdited)
    size_t lastPoints_ = 0;   // points in the latest cook of the node, or of the fused chain it was part of
    float posX_ = 0.0f;
    float posY_ = 0.0f;
    bool hasPosition_ = false;
    size_t cookCount_ = 0;
    NodeStats stats_;
    GeometryHandle cooked_;
    ImageHandle cookedImage_;
    bool hasCooked() const { return outputType() == PortType::image ? cookedImage_ != nullptr : cooked_ != nullptr; }
};

// Base of the node types that have an image port. The network cooks them through cookValue, so cook() is closed off here.
// @scriptable ignore=true
class ValueNode : public Node {
public:
    using Node::Node;
    bool usesValues() const final { return true; }
    GeometryHandle cook(CookContext&, const std::vector<GeometryHandle>&) final;
};

}  // namespace jitnodes
