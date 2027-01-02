#include "jitnodes/graph/network.h"

#include <algorithm>
#include <atomic>
#include <unordered_set>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <functional>
#include <iterator>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>

#include "instanceCooks.h"
#include "jitnodes/core/stackGuard.h"
#include "jitnodes/jit/fuse.h"
#include "jitnodes/jit/scalarEval.h"

namespace jitnodes {

NodeRegistry& NodeRegistry::instance() {
    static NodeRegistry registry;
    return registry;
}

void NodeRegistry::registerType(const std::string& typeName, Creator creator, std::string description) {
    NodeTypeInfo info;
    info.description = std::move(description);
    registerType(typeName, std::move(creator), std::move(info));
}

void NodeRegistry::registerType(const std::string& typeName, Creator creator, NodeTypeInfo info) {
    creators_[typeName] = std::move(creator);
    infos_[typeName] = std::move(info);
}

void NodeRegistry::setAuthorOfUnauthored(const std::string& author) {
    for (const auto& entry : creators_) {
        if (assets_.count(entry.first) != 0) {
            continue;
        }
        NodeTypeInfo& info = infos_[entry.first];
        if (info.author.empty()) {
            info.author = author;
        }
    }
}

std::unique_ptr<Node> NodeRegistry::create(const std::string& typeName) const {
    auto it = creators_.find(typeName);
    if (it == creators_.end()) throw std::runtime_error("unknown node type '" + typeName + "'");
    return it->second();
}

std::vector<std::string> NodeRegistry::typeNames() const {
    std::vector<std::string> names;
    for (const auto& entry : creators_) names.push_back(entry.first);
    return names;
}

namespace {

size_t workersFor(size_t threads) {
    const unsigned hardware = std::thread::hardware_concurrency();
    return threads ? threads - 1 : (hardware > 1 ? std::min<size_t>(hardware - 1, 7) : 0);
}

}  // namespace

namespace {
std::uint64_t nextTimeEpoch() {
    static std::atomic<std::uint64_t> counter{1};
    return counter.fetch_add(1, std::memory_order_relaxed);
}
}

Network::Network(size_t threads) : threads_(threads), timeEpoch_(nextTimeEpoch()) {
    static std::once_flag once;
    std::call_once(once, registerBuiltinNodes);
}

KernelCompiler& Network::ownCompiler() const {
    if (!ownCompiler_) {
        ownCompiler_ = std::make_unique<KernelCompiler>();
    }
    return *ownCompiler_;
}

ThreadPool* Network::ownPool() const {
    if (!pool_) {
        pool_ = std::make_unique<ThreadPool>(workersFor(threads_));
    }
    return pool_.get();
}

void Network::setParent(Network* parent, NodeId owner) {
    const bool moved = parent != parent_;
    parent_ = parent;
    owner_ = owner;
    if (moved) {
        refreshDepthReferences();
    }
    if (parent_ != nullptr) {
        ownCompiler_.reset();
        pool_.reset();
        if (!outward_.empty() && parent_->hasNode(owner_)) {
            parent_->node(owner_).rebuildReferences();
        }
    }
}

void Network::refreshDepthReferences() {
    for (auto& [id, s] : slots_) {
        const Node& held = *s.node;
        const Network* inner = held.childNetwork();
        if (inner != nullptr && inner->nodeCount() > 0) {
            s.node->childNetwork()->refreshDepthReferences();
        }
        s.node->rebuildReferences();
    }
}

Network::Slot& Network::slot(NodeId id) {
    auto it = slots_.find(id);
    if (it == slots_.end()) throw std::runtime_error("invalid node id " + std::to_string(id));
    return it->second;
}

const Network::Slot& Network::slot(NodeId id) const {
    auto it = slots_.find(id);
    if (it == slots_.end()) throw std::runtime_error("invalid node id " + std::to_string(id));
    return it->second;
}

void Network::noteTouched(NodeId id, std::uint64_t revision) {
    touchLog_.emplace_back(revision, id);
    if (touchLog_.size() > 2 * maxTouchLog) {
        const std::size_t drop = touchLog_.size() - maxTouchLog;
        touchedFloor_ = touchLog_[drop - 1].first;
        touchLog_.erase(touchLog_.begin(), touchLog_.begin() + std::ptrdiff_t(drop));
    }
    // A change inside a subnet is a change of the subnet node to the network around it, so a snapshot there redoes only touched subnets.
    // Not during a cook: edits are refused then, and what a cook writes (a loop's counters) it puts back; it may run on several threads.
    if (parent_ != nullptr && !root().cooking_) {
        parent_->noteTouched(owner_, revision);
    }
}

void Network::setDisplayNode(NodeId id) {
    displayNode_ = id;
    if (parent_ != nullptr && !root().cooking_) {
        parent_->noteTouched(owner_, Node::freshRevision());
    }
    notifyOwner();
}

void Network::setImageDisplayNode(NodeId id) {
    if (id != invalidNodeId && node(id).outputType() != PortType::image) {
        throw std::runtime_error(node(id).name() + " does not output an image, so it cannot be the image display node");
    }
    imageDisplayNode_ = id;
    if (parent_ != nullptr && !root().cooking_) {
        parent_->noteTouched(owner_, Node::freshRevision());
    }
}

bool Network::touchedSince(std::uint64_t watermark, std::vector<NodeId>& out) const {
    if (watermark < touchedFloor_) return false;
    for (auto it = touchLog_.rbegin(); it != touchLog_.rend() && it->first > watermark; ++it) out.push_back(it->second);
    return true;
}

std::unordered_set<NodeId> Network::dependentsOf(const std::vector<NodeId>& from) const {
    std::unordered_set<NodeId> seen;
    std::vector<NodeId> pending = from;
    while (!pending.empty()) {
        const NodeId current = pending.back();
        pending.pop_back();
        if (!slots_.count(current) || !seen.insert(current).second) continue;
        if (auto it = consumers_.find(current); it != consumers_.end()) pending.insert(pending.end(), it->second.begin(), it->second.end());
        if (auto it = referrers_.find(node(current).name()); it != referrers_.end()) pending.insert(pending.end(), it->second.begin(), it->second.end());
    }
    return seen;
}

void Network::bumpTopology(NodeId affected) {
    static std::atomic<std::uint64_t> counter{0};
    topologyRevision_ = ++counter;
    rewiredAt_ = Node::freshRevision();
    if (affected != invalidNodeId) {
        noteTouched(affected, rewiredAt_);
    } else if (parent_ != nullptr && !root().cooking_) {
        parent_->noteTouched(owner_, rewiredAt_);
    }
}

NodeId Network::addNode(const std::string& typeName, const std::string& name) {
    const NodeId id = nextId_;
    return addNodeWithId(id, typeName, name.empty() ? typeName + std::to_string(id) : name);
}

NodeId Network::addNodeWithId(NodeId id, const std::string& typeName, const std::string& name) {
    if (id == invalidNodeId || slots_.count(id)) throw std::runtime_error("node id " + std::to_string(id) + " is invalid or already in use");
    std::unique_ptr<Node> n = NodeRegistry::instance().create(typeName);
    n->id_ = id;
    n->network_ = this;
    n->uid_ = takeUid();
    n->name_ = name;
    if (n->childNetwork()) {
        size_t depth = 1;
        for (const Network* p = parent_; p; p = p->parent_) ++depth;
        if (depth > maxSubnetDepth) throw std::runtime_error("subnets cannot be nested more than " + std::to_string(maxSubnetDepth) + " levels deep");
    }
    Slot s;
    s.inputs.assign(static_cast<size_t>(n->inputCount()), invalidNodeId);
    s.node = std::move(n);
    slots_.emplace(id, std::move(s));
    timeAffectedValid_ = false;
    bumpTopology(id);
    names_[name] = id;
    nextId_ = std::max(nextId_, id + 1);
    slots_.at(id).node->onAttached(*this);
    return id;
}

void Network::clear() {
    ++generation_;
    slots_.clear();
    bumpTopology();
    touchLog_.clear();
    touchedFloor_ = Node::freshRevision();   // everything is new: nobody's watermark reaches back past this
    timeAffectedValid_ = false;
    consumers_.clear();
    referrers_.clear();
    const bool hadOutward = !outward_.empty();
    outward_.clear();
    names_.clear();
    suffixHint_.clear();
    nextId_ = 1;
    if (!parent_) nextUid_ = 1;
    if (!parent_) {
        plainInstances_.clear();
        plainRevision_ = 0;
        instanceCooks_.reset();
        animLayers_ = std::make_shared<const std::vector<AnimLayer>>();
        nextAnimLayerId_ = 1;
        activeAnimLayer_ = 0;
    }
    displayNode_ = invalidNodeId;
    imageDisplayNode_ = invalidNodeId;
    evaluating_.clear();
    if (hadOutward && parent_ != nullptr && parent_->hasNode(owner_)) {
        parent_->node(owner_).rebuildReferences();
    }
}

void Network::takeContents(Network& from) {
    if (&from == this || parent_ != nullptr || from.parent_ != nullptr) {
        throw std::runtime_error("only a top network can take the contents of another top network");
    }
    if (cooking_ || from.cooking_) {
        throw std::runtime_error("a network that is cooking cannot be moved");
    }
    clear();
    std::swap(slots_, from.slots_);
    std::swap(anchors_, from.anchors_);
    std::swap(consumers_, from.consumers_);
    std::swap(referrers_, from.referrers_);
    std::swap(outward_, from.outward_);
    std::swap(names_, from.names_);
    std::swap(suffixHint_, from.suffixHint_);
    std::swap(animLayers_, from.animLayers_);
    std::swap(nextAnimLayerId_, from.nextAnimLayerId_);
    std::swap(activeAnimLayer_, from.activeAnimLayer_);
    std::swap(nextId_, from.nextId_);
    std::swap(nextUid_, from.nextUid_);
    std::swap(displayNode_, from.displayNode_);
    std::swap(imageDisplayNode_, from.imageDisplayNode_);
    for (auto& entry : slots_) {
        entry.second.node->network_ = this;
    }
    for (auto& entry : slots_) {
        entry.second.node->onAttached(*this);
    }
    from.clear();
    invalidateTimeCache();
    bumpTopology();
    touchLog_.clear();
    touchedFloor_ = Node::freshRevision();
}

std::string Network::keyPrefix() const {
    if (!parent_) return {};
    return parent_->keyPrefix() + parent_->node(owner_).uidText() + "/";
}

std::string CookContext::shapeKey(std::string_view local) const {
    if (network == nullptr || node == invalidNodeId) return std::string(local);
    std::string key = network->keyPrefix() + network->node(node).uidText();
    if (!local.empty()) {
        key += '#';
        key += local;
    }
    return key;
}

std::vector<NodeId> Network::nodeIds() const {
    std::vector<NodeId> ids;
    ids.reserve(slots_.size());
    for (const auto& entry : slots_) ids.push_back(entry.first);
    return ids;
}

void Network::fitInputs(Slot& s) {
    if (!s.node->hasVariableInputs()) return;
    size_t wanted = 2;
    for (size_t i = 0; i < s.inputs.size(); ++i)
        if (s.inputs[i] != invalidNodeId) wanted = std::max(wanted, i + 2);
    s.inputs.resize(wanted, invalidNodeId);
    s.node->setInputCount(static_cast<int>(wanted));
}

void Network::removeNode(NodeId id) {
    markDirty(id);   // what reads it by name or path has nothing to read now
    std::vector<NodeId> consumers;
    if (auto it = consumers_.find(id); it != consumers_.end()) consumers = it->second;
    std::sort(consumers.begin(), consumers.end());
    consumers.erase(std::unique(consumers.begin(), consumers.end()), consumers.end());
    consumers_.erase(id);
    for (NodeId otherId : consumers) {
        Slot& s = slot(otherId);
        for (size_t i = 0; i < s.inputs.size(); ++i)
            if (s.inputs[i] == id) s.inputs[i] = invalidNodeId;
        fitInputs(s);
        markDirty(otherId);
        noteTouched(otherId, Node::freshRevision());
    }
    for (NodeId in : slot(id).inputs)
        if (in != invalidNodeId) {
            removeEdge(in, id);
            noteTouched(in, Node::freshRevision());
        }
    indexReferences(*slot(id).node, false);
    forgetName(slot(id).node->name());
    slots_.erase(id);
    bumpTopology(id);
    timeAffectedValid_ = false;
    if (displayNode_ == id) displayNode_ = invalidNodeId;
    if (imageDisplayNode_ == id) {
        imageDisplayNode_ = invalidNodeId;
    }
}

void Network::replaceNode(NodeId id, std::unique_ptr<Node> fresh, const std::vector<NodeId>* inputs) {
    Slot& s = slot(id);
    if (inputs) {
        for (NodeId in : *inputs) {
            if (in == invalidNodeId) continue;
            slot(in);
            if (reaches(in, id)) throw std::runtime_error("new inputs of " + s.node->name() + " would create a cycle");
        }
        for (size_t i = 0; i < inputs->size(); ++i) {
            const NodeId in = (*inputs)[i];
            if (in != invalidNodeId && slot(in).node->outputType() != fresh->inputType(static_cast<int>(i))) {
                throw std::runtime_error("new inputs of " + s.node->name() + ": input " + std::to_string(i) + " has the wrong type");
            }
        }
        for (NodeId in : s.inputs)
            if (in != invalidNodeId) {
                removeEdge(in, id);
                noteTouched(in, Node::freshRevision());
            }
        s.inputs = *inputs;
        for (NodeId in : s.inputs)
            if (in != invalidNodeId) {
                addEdge(in, id);
                noteTouched(in, Node::freshRevision());
            }
    }
    indexReferences(*s.node, false);
    fresh->id_ = id;
    fresh->network_ = this;
    fresh->name_ = s.node->name_;
    if (s.node->hasPosition() && !fresh->hasPosition()) fresh->setPosition(s.node->posX(), s.node->posY());
    if (fresh->hasVariableInputs()) fresh->setInputCount(static_cast<int>(std::max<size_t>(s.inputs.size(), 2)));
    s.inputs.resize(static_cast<size_t>(fresh->inputCount()), invalidNodeId);
    s.node = std::move(fresh);
    bumpTopology(id);
    s.node->rebuildReferences(false);   // an absolute path's reference depends on how deep the node now is
    indexReferences(*s.node, true);
    fitInputs(s);
    s.node->onAttached(*this);
    markDirty(id);
}

Node& Network::node(NodeId id) { return *slot(id).node; }
const Node& Network::node(NodeId id) const { return *slot(id).node; }

NodeId Network::findNode(const std::string& name) const {
    auto it = names_.find(name);
    return it == names_.end() ? invalidNodeId : it->second;
}

void Network::forgetName(const std::string& name) {
    names_.erase(name);
    size_t letters = name.size();
    while (letters > 0 && std::isdigit(static_cast<unsigned char>(name[letters - 1]))) --letters;
    suffixHint_.erase(letters == 0 ? std::string("node") : name.substr(0, letters));
}

std::string Network::uniqueName(const std::string& base) const {
    if (!base.empty() && findNode(base) == invalidNodeId) return base;
    size_t letters = base.size();
    while (letters > 0 && std::isdigit(static_cast<unsigned char>(base[letters - 1]))) --letters;
    const std::string stem = letters == 0 ? std::string("node") : base.substr(0, letters);
    size_t& hint = suffixHint_[stem];
    for (size_t n = std::max<size_t>(hint, 1);; ++n) {
        const std::string candidate = stem + std::to_string(n);
        if (findNode(candidate) == invalidNodeId) {
            hint = n;
            return candidate;
        }
    }
}

namespace {

std::mutex& cookThreadHooksMutex() {
    static std::mutex mutex;
    return mutex;
}

Network::CookThreadHooks& cookThreadHooksStorage() {
    static Network::CookThreadHooks hooks;
    return hooks;
}

Network::CookThreadHooks cookThreadHooks() {
    std::lock_guard<std::mutex> lock(cookThreadHooksMutex());
    return cookThreadHooksStorage();
}

bool identifierChar(char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; }

// Replaces the node part of `oldName.param` symbols; other identifiers and numbers are left alone.
std::string renameReferences(const std::string& text, const std::map<std::string, std::string>& renames) {
    std::string out;
    size_t i = 0;
    while (i < text.size()) {
        const char c = text[i];
        if (std::isdigit(static_cast<unsigned char>(c)) || c == '.') {
            while (i < text.size() && (identifierChar(text[i]) || text[i] == '.')) out += text[i++];
        } else if (c == '"') {
            const size_t close = text.find('"', i + 1);
            const size_t end = close == std::string::npos ? text.size() : close + 1;
            out += text.substr(i, end - i);
            i = end;
        } else if (identifierChar(c)) {
            size_t end = i;
            while (end < text.size() && identifierChar(text[end])) ++end;
            const std::string word = text.substr(i, end - i);
            const auto it = renames.find(word);
            out += it != renames.end() && end < text.size() && text[end] == '.' ? it->second : word;
            i = end;
        } else {
            out += text[i++];
        }
    }
    return out;
}

}  // namespace

void Network::rewriteReferences(NodeId id, const std::map<std::string, std::string>& renames) {
    rewriteSymbols(id, renames);
    rewritePathsInto(id, 0, renames);
}

namespace {

// Each `ch("...")` path of `expression` handed to `edit`, which changes it and says whether it did; the expression with the changes.
std::string editPaths(const std::string& expression, const std::function<bool(ParamPath&)>& edit) {
    std::string out = expression;
    const std::vector<PathSpan> spans = pathSpansIn(expression);
    for (auto span = spans.rbegin(); span != spans.rend(); ++span) {
        std::optional<ParamPath> path = pathOfSpan(expression, *span);
        if (path && edit(*path)) {
            out.replace(span->begin, span->end - span->begin, paramPathText(*path));
        }
    }
    return out;
}

}  // namespace

void Network::rewritePathsInto(NodeId id, int depth, const std::map<std::string, std::string>& renames) {
    Node& n = *slot(id).node;
    n.rewriteExpressions([&](const std::string& expression) {
        return editPaths(expression, [&](ParamPath& path) {
            if (path.absolute || path.up != depth + 1 || path.nodes.empty()) {
                return false;
            }
            const auto it = renames.find(path.nodes.front());
            if (it == renames.end()) {
                return false;
            }
            path.nodes.front() = it->second;
            return true;
        });
    });
    Network* child = n.isAssetInstance() ? nullptr : n.childNetwork();
    if (child != nullptr) {
        for (NodeId inner : child->nodeIds()) {
            child->rewritePathsInto(inner, depth + 1, renames);
        }
    }
}

void Network::rewritePathsTo(const Network& renamed, NodeId renamedId, const std::string& newName) {
    for (NodeId id : nodeIds()) {
        Node& n = *slot(id).node;
        n.rewriteExpressions([&](const std::string& expression) {
            return editPaths(expression, [&](ParamPath& path) {
                std::vector<PathStop> steps;
                walkPath(id, path, steps);
                bool changed = false;
                for (size_t i = 0; i < steps.size() && i < path.nodes.size(); ++i) {
                    if (steps[i].network == &renamed && steps[i].id == renamedId) {
                        path.nodes[i] = newName;
                        changed = true;
                    }
                }
                return changed;
            });
        });
        Network* child = n.isAssetInstance() ? nullptr : n.childNetwork();
        if (child != nullptr) {
            child->rewritePathsTo(renamed, renamedId, newName);
        }
    }
}

bool Network::walkPath(NodeId from, const ParamPath& path, std::vector<PathStop>& steps) const {
    const Network* net = path.absolute ? &root() : this;
    NodeId at = path.absolute ? invalidNodeId : from;
    for (int i = 0; i < path.up; ++i) {
        if (at == invalidNodeId) {
            return false;
        }
        if (net->parent_ == nullptr) {
            at = invalidNodeId;
        } else {
            at = net->owner_;
            net = net->parent_;
        }
    }
    for (const std::string& name : path.nodes) {
        const Network* inside = at == invalidNodeId ? net : net->node(at).childNetwork();
        if (inside == nullptr) {
            return false;
        }
        const NodeId next = inside->findNode(name);
        if (next == invalidNodeId) {
            return false;
        }
        net = inside;
        at = next;
        steps.push_back({net, at});
    }
    steps.push_back({net, at});
    return at != invalidNodeId;
}

std::pair<const Network*, NodeId> Network::pathTarget(NodeId from, const ParamPath& path) const {
    std::vector<PathStop> steps;
    if (!walkPath(from, path, steps)) {
        return {nullptr, invalidNodeId};
    }
    return {steps.back().network, steps.back().id};
}

void Network::rewriteSymbols(NodeId id, const std::map<std::string, std::string>& renames) {
    Node& n = *slot(id).node;
    n.rewriteExpressions([&](const std::string& expression) { return renameReferences(expression, renames); });
}

bool Network::mayBeReadByPath(NodeId id) const {
    // A path that steps through the node is, at some network on the way up, a reference to the node or to the subnet that holds it.
    const Network* level = this;
    NodeId at = id;
    while (level != nullptr) {
        if (level->referrers_.count(level->node(at).name()) != 0) {
            return true;
        }
        at = level->owner_;
        level = level->parent_;
    }
    return false;
}

void Network::renameNode(NodeId id, const std::string& newName) {
    Node& target = *slot(id).node;
    if (newName == target.name_) return;
    const bool valid = !newName.empty() && !std::isdigit(static_cast<unsigned char>(newName[0])) &&
                       std::all_of(newName.begin(), newName.end(), identifierChar);
    if (!valid) throw std::runtime_error("a node name uses letters, digits and underscores and does not start with a digit");
    if (findNode(newName) != invalidNodeId) throw std::runtime_error("a node named '" + newName + "' already exists");
    const std::map<std::string, std::string> renames{{target.name_, newName}};
    if (mayBeReadByPath(id)) {
        root().rewritePathsTo(*this, id, newName);
    }
    for (auto& entry : slots_) rewriteSymbols(entry.first, renames);
    const std::string oldName = target.name_;
    forgetName(oldName);
    target.name_ = newName;
    target.touch();
    names_[newName] = id;
    if (const auto readers = referrers_.find(oldName); readers != referrers_.end()) {
        const std::vector<NodeId> ids(readers->second.begin(), readers->second.end());
        for (NodeId reader : ids) {
            slot(reader).node->readNodeRenamed(oldName, newName);
        }
    }
    markAllDirty();
}

// Whether `target` lies upstream of (or is) `from`, found by walking downstream from `target` through the consumer index; that is
// short for a node that is being wired up, which usually has no consumers yet.
bool Network::reaches(NodeId from, NodeId target) const {
    std::vector<NodeId> pending{target};
    std::unordered_set<NodeId> seen;
    while (!pending.empty()) {
        const NodeId current = pending.back();
        pending.pop_back();
        if (current == from) return true;
        if (!seen.insert(current).second) continue;
        auto it = consumers_.find(current);
        if (it != consumers_.end()) pending.insert(pending.end(), it->second.begin(), it->second.end());
    }
    return false;
}

void Network::connect(NodeId from, NodeId to, int inputIndex) {
    const Slot& src = slot(from);
    Slot& dst = slot(to);
    if (inputIndex < 0 || (static_cast<size_t>(inputIndex) >= dst.inputs.size() && !dst.node->hasVariableInputs()))
        throw std::runtime_error("input index out of range on " + dst.node->name());
    if (src.node->outputType() != dst.node->inputType(inputIndex)) {
        const auto typeText = [](PortType type) { return type == PortType::image ? "image" : "geometry"; };
        throw std::runtime_error(std::string("cannot wire ") + typeText(src.node->outputType()) + " output of " + src.node->name() + " to " +
                                 typeText(dst.node->inputType(inputIndex)) + " input " + std::to_string(inputIndex) + " of " + dst.node->name());
    }
    if (reaches(from, to)) throw std::runtime_error("connection would create a cycle");
    if (static_cast<size_t>(inputIndex) >= dst.inputs.size()) dst.inputs.resize(static_cast<size_t>(inputIndex) + 1, invalidNodeId);
    const NodeId previous = dst.inputs[static_cast<size_t>(inputIndex)];
    if (previous != invalidNodeId) removeEdge(previous, to);
    dst.inputs[static_cast<size_t>(inputIndex)] = from;
    bumpTopology(to);
    noteTouched(from, Node::freshRevision());
    if (previous != invalidNodeId) noteTouched(previous, Node::freshRevision());
    addEdge(from, to);
    fitInputs(dst);
    markDirty(to);
}

void Network::disconnect(NodeId to, int inputIndex) {
    Slot& dst = slot(to);
    if (inputIndex < 0 || static_cast<size_t>(inputIndex) >= dst.inputs.size())
        throw std::runtime_error("input index out of range on " + dst.node->name());
    const NodeId previous = dst.inputs[static_cast<size_t>(inputIndex)];
    if (previous != invalidNodeId) removeEdge(previous, to);
    dst.inputs[static_cast<size_t>(inputIndex)] = invalidNodeId;
    bumpTopology(to);
    if (previous != invalidNodeId) noteTouched(previous, Node::freshRevision());
    fitInputs(dst);
    markDirty(to);
}

NodeId Network::inputOf(NodeId to, int inputIndex) const {
    const Slot& s = slot(to);
    if (s.node->hasVariableInputs() && inputIndex >= 0 && static_cast<size_t>(inputIndex) >= s.inputs.size()) return invalidNodeId;
    return s.inputs.at(static_cast<size_t>(inputIndex));
}

void Network::markDirty(NodeId id, bool structural) {
    slot(id);
    std::unordered_set<NodeId> seen;
    markDownstream(id, seen);
    if (structural) {
        timeAffectedValid_ = false;
        for (NodeId reached : seen)
            if (Network* child = slot(reached).node->childNetwork()) child->invalidateTimeCache();
    }
    notifyOwner(structural);
}

void Network::noteEdited(NodeId id) {
    auto it = slots_.find(id);
    if (it == slots_.end()) return;
    const Node& edited = *it->second.node;
    if (!edited.isPointwise() || edited.lastPoints_ < anchorMinPoints || it->second.inputs.empty()) return;
    const NodeId up = it->second.inputs[0];
    if (up == invalidNodeId) return;
    Node& above = *slot(up).node;
    // A node that is not point-wise already ends the chain above the edit.
    if (!above.isPointwise() || above.anchor_) return;
    above.anchor_ = true;
    anchors_.push_back(up);
    while (anchors_.size() > maxAnchors) {
        auto old = slots_.find(anchors_.front());
        if (old != slots_.end()) old->second.node->anchor_ = false;
        anchors_.pop_front();
    }
}

void Network::invalidateTimeCache() {
    timeAffectedValid_ = false;
    root().timeEpoch_ = nextTimeEpoch();
}

void Network::markDownstream(NodeId id, std::unordered_set<NodeId>& seen) {
    std::vector<NodeId> pending{id};
    while (!pending.empty()) {
        const NodeId current = pending.back();
        pending.pop_back();
        if (!seen.insert(current).second) continue;
        Node& n = *slot(current).node;
        // A frozen node's output does not depend on anything upstream, so an edit there stops here and what follows keeps its cache.
        if (current != id && n.frozen_ && !n.bypassed_) continue;
        n.dirty_ = true;
        n.cooked_.reset();
        n.cookedImage_.reset();
        if (auto it = consumers_.find(current); it != consumers_.end()) pending.insert(pending.end(), it->second.begin(), it->second.end());
        if (auto it = referrers_.find(n.name()); it != referrers_.end()) pending.insert(pending.end(), it->second.begin(), it->second.end());
    }
}

void Network::markAllDirty() {
    invalidateTimeCache();
    for (auto& entry : slots_) {
        entry.second.node->dirty_ = true;
        entry.second.node->cooked_.reset();
        entry.second.node->cookedImage_.reset();
    }
    notifyOwner();
}

void Network::removeEdge(NodeId from, NodeId to) {
    auto it = consumers_.find(from);
    if (it == consumers_.end()) return;
    auto& list = it->second;
    auto pos = std::find(list.begin(), list.end(), to);
    if (pos != list.end()) {
        *pos = list.back();
        list.pop_back();
    }
    if (list.empty()) consumers_.erase(it);
}

void Network::countOutward(const std::set<std::string>& references, int delta) {
    bool changed = false;
    for (const std::string& reference : references) {
        if (reference.compare(0, 3, "../") != 0) {
            continue;
        }
        int& count = outward_[reference];
        const bool before = count > 0;
        count += delta;
        const bool after = count > 0;
        if (!after) {
            outward_.erase(reference);   // `count` goes with it
        }
        changed = changed || before != after;
    }
    if (outward_.empty()) {
        outward_.clear();
    }
    if (changed && parent_ != nullptr && !mirror_ && parent_->hasNode(owner_)) {
        parent_->node(owner_).rebuildReferences();
    }
}

void Network::invalidateOutwardReferences() {
    if (outward_.empty()) {
        return;
    }
    std::vector<NodeId> readers;
    for (const auto& [name, ids] : referrers_) {
        if (name.compare(0, 3, "../") == 0) {
            readers.insert(readers.end(), ids.begin(), ids.end());
        }
    }
    std::unordered_set<NodeId> seen;
    for (NodeId id : readers) {
        markDownstream(id, seen);
    }
}

void Network::indexReferences(const Node& n, bool add) {
    countOutward(n.referencedNodes_, add ? 1 : -1);
    for (const std::string& name : n.referencedNodes_) {
        if (add) {
            referrers_[name].insert(n.id_);
        } else if (auto it = referrers_.find(name); it != referrers_.end()) {
            it->second.erase(n.id_);
            if (it->second.empty()) referrers_.erase(it);
        }
    }
}

void Network::referencesChanged(NodeId id, const std::set<std::string>& before, const std::set<std::string>& after) {
    std::set<std::string> gone;
    std::set<std::string> added;
    std::set_difference(before.begin(), before.end(), after.begin(), after.end(), std::inserter(gone, gone.end()));
    std::set_difference(after.begin(), after.end(), before.begin(), before.end(), std::inserter(added, added.end()));
    countOutward(gone, -1);
    countOutward(added, 1);
    for (const std::string& name : before) {
        if (after.count(name)) continue;
        if (auto it = referrers_.find(name); it != referrers_.end()) {
            it->second.erase(id);
            if (it->second.empty()) referrers_.erase(it);
        }
    }
    for (const std::string& name : after)
        if (!before.count(name)) referrers_[name].insert(id);
}

bool Network::indexesConsistent() const {
    std::map<NodeId, std::vector<NodeId>> wantConsumers;
    std::map<std::string, std::set<NodeId>> wantReferrers;
    for (const auto& [id, s] : slots_) {
        for (NodeId in : s.inputs)
            if (in != invalidNodeId) wantConsumers[in].push_back(id);
        for (const std::string& name : s.node->referencedNodes_) wantReferrers[name].insert(id);
    }
    std::map<NodeId, std::vector<NodeId>> haveConsumers;
    for (const auto& [id, list] : consumers_) haveConsumers[id] = list;
    for (auto* m : {&wantConsumers, &haveConsumers})
        for (auto& entry : *m) std::sort(entry.second.begin(), entry.second.end());
    std::map<std::string, std::set<NodeId>> haveReferrers(referrers_.begin(), referrers_.end());
    std::unordered_map<std::string, NodeId> wantNames;
    for (const auto& [id, s] : slots_) wantNames[s.node->name()] = id;
    std::map<std::string, int> wantOutward;
    bool ownersHoldOutward = true;
    for (const auto& [id, s] : slots_) {
        for (const std::string& name : s.node->referencedNodes_) {
            if (name.compare(0, 3, "../") == 0) {
                ++wantOutward[name];
            }
        }
        if (const Network* child = s.node->childNetwork()) {
            for (const auto& [reference, count] : child->outwardReferences()) {
                ownersHoldOutward = ownersHoldOutward && s.node->referencedNodes_.count(reference.substr(3)) != 0;
            }
        }
    }
    const std::map<std::string, int>& haveOutward = outward_;
    return wantConsumers == haveConsumers && wantReferrers == haveReferrers && wantNames == names_ && wantOutward == haveOutward && ownersHoldOutward;
}

bool Network::setTime(double t) {
    if (t == time_) return false;
    time_ = t;
    const std::uint64_t epoch = root().timeEpoch_;
    if (!timeAffectedValid_ || timeEpochSeen_ != epoch) {
        timeEpochSeen_ = epoch;
        timeAffected_.clear();
        for (const auto& entry : slots_) {
            const Node& n = *entry.second.node;
            if (n.frozen_ && !n.bypassed_) continue;
            bool candidate = n.childNetwork() != nullptr || n.dependsOnPlayhead() || !n.nodePathParams_.empty();
            for (auto it = n.floats_.begin(); !candidate && it != n.floats_.end(); ++it) candidate = it->second.animated();
            if (candidate && dependsOnTime(entry.first)) timeAffected_.push_back(entry.first);
        }
        timeAffectedValid_ = true;
    }
    std::unordered_set<NodeId> seen;
    for (NodeId id : timeAffected_) markDownstream(id, seen);
    // Few animated nodes: keep what lies above them cached, as for an edit by hand. Many would only churn the boundaries.
    if (timeAffected_.size() <= maxAnchors)
        for (NodeId id : timeAffected_) noteEdited(id);
    if (!timeAffected_.empty()) notifyOwner(false);
    return !timeAffected_.empty();
}

float Network::resolveSymbol(NodeId owner, const std::string& symbol) {
    if (symbol == "time") return static_cast<float>(time_);
    if (symbol == "frame") return static_cast<float>(time_ * fps_);
    if (symbol == "pi") return 3.14159265358979f;
    if (isPathSymbol(symbol)) {
        PathVisits visiting;
        return pathValue(owner, symbol, time_, visiting);
    }
    const size_t dot = symbol.find('.');
    if (dot != std::string::npos && symbol.compare(0, dot, "parent") == 0) {
        if (!parent_) throw std::runtime_error("'parent.' references are only valid inside a subnet");
        return parent_->paramValue(owner_, symbol.substr(dot + 1));
    }
    if (dot != std::string::npos) {
        const NodeId target = findNode(symbol.substr(0, dot));
        if (target == invalidNodeId) throw std::runtime_error("expression references unknown node '" + symbol.substr(0, dot) + "'");
        return paramValue(target, symbol.substr(dot + 1));
    }
    if (!node(owner).hasFloat(symbol)) throw std::runtime_error("unknown symbol '" + symbol + "' in expression on " + node(owner).name());
    return paramValue(owner, symbol);
}

float Network::paramValue(NodeId id, const std::string& name) {
    Node& n = node(id);
    Node::FloatParam& p = n.floatParam(name);
    if (!p.animated()) return p.value;

    requireStack("parameter expressions");
    const auto key = std::make_pair(id, name);
    if (evaluating_.size() >= maxExpressionDepth) throw std::runtime_error("parameter expressions refer to each other more than " + std::to_string(maxExpressionDepth) + " levels deep at " + n.name() + "." + name);
    if (!evaluating_.insert(key).second) throw std::runtime_error("parameter expression cycle at " + n.name() + "." + name);
    struct Guard {
        std::set<std::pair<NodeId, std::string>>& set;
        std::pair<NodeId, std::string> key;
        ~Guard() { set.erase(key); }
    } guard{evaluating_, key};

    const auto resolve = [&](const std::string& s) { return resolveSymbol(id, s); };
    float value = p.value;
    if (!p.keys().empty()) {
        value = evaluateKeyframes(p.keys(), time_);
    } else if (!p.expression().empty()) {
        value = evaluateScalar(p.expressionSpec(), resolve);
    }
    if (!p.layers().empty()) {
        value = stackAnimLayers(id, name, p, value, time_, allAnimLayers, [&](const Node::FloatParam::LayerAnimation& layer) {
            return layer.keys.empty() ? evaluateScalar(layer.expressionSpec, resolve) : evaluateKeyframes(layer.keys, time_);
        });
    }
    p.resolved = value;
    return p.resolved;
}

template <typename LayerValue>
float Network::stackAnimLayers(NodeId id, const std::string& name, const Node::FloatParam& p, float base, double time, std::uint32_t below,
                               LayerValue layerValue) const {
    if (below == 0) {
        return base;
    }
    const std::vector<AnimLayer>& table = *root().animLayers_;
    bool anySolo = false;
    for (const AnimLayer& layer : table) {
        anySolo = anySolo || layer.solo;
    }
    std::optional<ParamCombine> combine;
    float value = base;
    for (const AnimLayer& layer : table) {
        if (layer.id == below) {
            break;
        }
        if (layer.muted || (anySolo && !layer.solo)) {
            continue;
        }
        const Node::FloatParam::LayerAnimation* own = p.layer(layer.id);
        if (own == nullptr) {
            continue;
        }
        if (!combine) {
            combine = paramCombine(id, name);
        }
        value = combineAnimLayer(layer.mode, *combine, value, layerValue(*own), animLayerWeightAt(layer, time));
    }
    return value;
}

const std::vector<AnimLayer>& Network::animLayers() const { return *root().animLayers_; }

const AnimLayer* Network::findAnimLayer(std::uint32_t id) const {
    for (const AnimLayer& layer : animLayers()) {
        if (layer.id == id) {
            return &layer;
        }
    }
    return nullptr;
}

std::uint32_t Network::animLayerId(const std::string& name) const {
    for (const AnimLayer& layer : animLayers()) {
        if (layer.name == name) {
            return layer.id;
        }
    }
    return 0;
}

AnimLayer& Network::editAnimLayer(std::uint32_t id, std::vector<AnimLayer>& table) {
    for (AnimLayer& layer : table) {
        if (layer.id == id) {
            return layer;
        }
    }
    throw std::runtime_error("no animation layer with id " + std::to_string(id));
}

void Network::markAnimLayerUsers(std::uint32_t layer) {
    for (const auto& entry : slots_) {
        Node& n = *entry.second.node;
        if (n.usesAnimLayer(layer)) {
            markDirty(entry.first, true);
        }
        if (Network* child = n.childNetwork()) {
            child->markAnimLayerUsers(layer);
        }
    }
    if (parent_ == nullptr) {
        invalidateTimeCache();
    }
}

void Network::replaceAnimLayers(std::vector<AnimLayer> table, std::uint32_t touched) {
    Network& r = root();
    r.animLayers_ = std::make_shared<const std::vector<AnimLayer>>(std::move(table));
    r.markAnimLayerUsers(touched);
}

std::uint32_t Network::addAnimLayer(const std::string& name, AnimLayerMode mode) {
    Network& r = root();
    const std::string base = name.empty() ? std::string("Layer") : name;
    std::string unique = base;
    for (int n = 2; animLayerId(unique) != 0; ++n) {
        unique = base + " " + std::to_string(n);
    }
    std::vector<AnimLayer> table = animLayers();
    AnimLayer layer;
    layer.id = r.nextAnimLayerId_++;
    layer.name = unique;
    layer.mode = mode;
    table.push_back(layer);
    // No parameter has animation on a new layer, but a new layer that is not soloed hides the others while one of them is.
    replaceAnimLayers(std::move(table), 0);
    return layer.id;
}

void Network::removeAnimLayer(std::uint32_t id) {
    std::vector<AnimLayer> table = animLayers();
    const AnimLayer& gone = editAnimLayer(id, table);
    table.erase(table.begin() + (&gone - table.data()));
    const std::function<void(Network&)> strip = [&](Network& net) {
        for (const NodeId nodeId : net.nodeIds()) {
            Node& n = net.node(nodeId);
            if (n.usesAnimLayer(id)) {
                for (const std::string& param : n.floatNames()) {
                    n.clearLayerAnimation(param, id);
                }
                net.markDirty(nodeId, true);
            }
            if (Network* child = n.childNetwork()) {
                strip(*child);
            }
        }
    };
    strip(root());
    Network& r = root();
    if (r.activeAnimLayer_ == id) {
        r.activeAnimLayer_ = 0;
    }
    replaceAnimLayers(std::move(table), 0);
}

std::uint32_t Network::duplicateAnimLayer(std::uint32_t id) {
    Network& r = root();
    std::vector<AnimLayer> table = animLayers();
    const AnimLayer& from = editAnimLayer(id, table);
    const std::size_t at = static_cast<std::size_t>(&from - table.data()) + 1;
    AnimLayer layer = from;
    const std::string base = from.name + " copy";
    layer.name = base;
    for (int n = 2; animLayerId(layer.name) != 0; ++n) {
        layer.name = base + " " + std::to_string(n);
    }
    layer.id = r.nextAnimLayerId_++;
    layer.solo = false;
    layer.locked = false;
    const std::function<void(Network&)> copy = [&](Network& net) {
        for (const NodeId nodeId : net.nodeIds()) {
            Node& n = net.node(nodeId);
            if (n.usesAnimLayer(id)) {
                for (const std::string& param : n.floatNames()) {
                    if (!n.layerKeyframes(param, id).empty()) {
                        n.setLayerKeyframes(param, layer.id, n.layerKeyframes(param, id));
                    } else if (!n.layerExpression(param, id).empty()) {
                        const std::string text = n.layerExpression(param, id);   // a copy: the new layer's entry may move the old one
                        n.setLayerExpression(param, layer.id, text);
                    }
                }
            }
            if (Network* child = n.childNetwork()) {
                copy(*child);
            }
        }
    };
    copy(r);
    table.insert(table.begin() + static_cast<std::ptrdiff_t>(at), layer);
    replaceAnimLayers(std::move(table), layer.id);
    return layer.id;
}

void Network::renameAnimLayer(std::uint32_t id, const std::string& name) {
    if (name.empty()) {
        throw std::runtime_error("an animation layer needs a name");
    }
    const std::uint32_t other = animLayerId(name);
    if (other != 0 && other != id) {
        throw std::runtime_error("there is already an animation layer named '" + name + "'");
    }
    std::vector<AnimLayer> table = animLayers();
    editAnimLayer(id, table).name = name;
    root().animLayers_ = std::make_shared<const std::vector<AnimLayer>>(std::move(table));
}

void Network::moveAnimLayer(std::uint32_t id, int index) {
    std::vector<AnimLayer> table = animLayers();
    AnimLayer& found = editAnimLayer(id, table);
    const AnimLayer moving = found;
    table.erase(table.begin() + (&found - table.data()));
    const int at = std::clamp(index, 0, static_cast<int>(table.size()));
    table.insert(table.begin() + at, moving);
    replaceAnimLayers(std::move(table), id);
}

void Network::setAnimLayerMode(std::uint32_t id, AnimLayerMode mode) {
    std::vector<AnimLayer> table = animLayers();
    editAnimLayer(id, table).mode = mode;
    replaceAnimLayers(std::move(table), id);
}

void Network::setAnimLayerWeight(std::uint32_t id, float weight) {
    std::vector<AnimLayer> table = animLayers();
    editAnimLayer(id, table).weight = weight;
    replaceAnimLayers(std::move(table), id);
}

void Network::setAnimLayerWeightKeys(std::uint32_t id, std::vector<Keyframe> keys) {
    std::vector<AnimLayer> table = animLayers();
    sortKeyframes(keys);
    editAnimLayer(id, table).weightKeys = std::move(keys);
    replaceAnimLayers(std::move(table), id);
}

void Network::setAnimLayerMuted(std::uint32_t id, bool muted) {
    std::vector<AnimLayer> table = animLayers();
    editAnimLayer(id, table).muted = muted;
    replaceAnimLayers(std::move(table), id);
}

void Network::setAnimLayerSolo(std::uint32_t id, bool solo) {
    std::vector<AnimLayer> table = animLayers();
    editAnimLayer(id, table).solo = solo;
    replaceAnimLayers(std::move(table), 0);   // solo changes what every other layer does
}

void Network::setAnimLayerLocked(std::uint32_t id, bool locked) {
    std::vector<AnimLayer> table = animLayers();
    editAnimLayer(id, table).locked = locked;
    root().animLayers_ = std::make_shared<const std::vector<AnimLayer>>(std::move(table));
}

void Network::setAnimLayerColour(std::uint32_t id, std::uint32_t colour) {
    std::vector<AnimLayer> table = animLayers();
    editAnimLayer(id, table).colour = colour & 0xFFFFFFu;
    root().animLayers_ = std::make_shared<const std::vector<AnimLayer>>(std::move(table));
}

void Network::setAnimLayers(std::vector<AnimLayer> layers) {
    Network& r = root();
    std::set<std::uint32_t> ids;
    std::set<std::string> names;
    for (const AnimLayer& layer : layers) {
        if (layer.id == 0 || !ids.insert(layer.id).second) {
            throw std::runtime_error("animation layer ids must be unique and not 0");
        }
        if (layer.name.empty() || !names.insert(layer.name).second) {
            throw std::runtime_error("animation layer names must be unique and not empty");
        }
        r.nextAnimLayerId_ = std::max(r.nextAnimLayerId_, layer.id + 1);
    }
    if (ids.count(r.activeAnimLayer_) == 0) {
        r.activeAnimLayer_ = 0;
    }
    replaceAnimLayers(std::move(layers), 0);
}

bool Network::animLayerApplies(std::uint32_t id) const {
    const AnimLayer* layer = findAnimLayer(id);
    if (layer == nullptr) {
        throw std::runtime_error("no animation layer with id " + std::to_string(id));
    }
    if (layer->muted) {
        return false;
    }
    for (const AnimLayer& other : animLayers()) {
        if (other.solo) {
            return layer->solo;
        }
    }
    return true;
}

std::uint32_t Network::activeAnimLayer() const { return root().activeAnimLayer_; }

void Network::setActiveAnimLayer(std::uint32_t id) {
    if (id != 0 && findAnimLayer(id) == nullptr) {
        throw std::runtime_error("no animation layer with id " + std::to_string(id));
    }
    root().activeAnimLayer_ = id;
}

ParamCombine Network::paramCombine(NodeId id, const std::string& name) const {
    const Node& n = node(id);
    if (const std::optional<std::string> tag = n.paramTagValue(name, "combine")) {
        if (const std::optional<ParamCombine> combine = paramCombineFromName(*tag)) {
            return *combine;
        }
    }
    return n.paramKind(name) == ParamKind::choice ? ParamCombine::override : ParamCombine::add;
}

float Network::paramValueBelowLayer(NodeId id, const std::string& name, std::uint32_t layer, double t) {
    if (layer != 0 && findAnimLayer(layer) == nullptr) {
        throw std::runtime_error("no animation layer with id " + std::to_string(layer));
    }
    PathVisits visiting;
    return quietParamValue(id, name, t, visiting, layer);
}

bool Network::layerValueFor(NodeId id, const std::string& name, std::uint32_t layer, float wanted, double t, float& value, std::string& why) {
    const Node& n = node(id);
    if (!n.hasFloat(name)) {
        throw std::runtime_error("unknown parameter '" + name + "' on " + n.name());
    }
    const AnimLayer* target = nullptr;
    if (layer != 0) {
        target = findAnimLayer(layer);
        if (target == nullptr) {
            throw std::runtime_error("no animation layer with id " + std::to_string(layer));
        }
        if (!animLayerApplies(layer)) {
            why = target->muted ? "the layer is muted" : "another layer is soloed";
            return false;
        }
    }
    const Node::FloatParam& p = n.floatParam(name);
    bool above = layer == 0;
    for (const AnimLayer& other : animLayers()) {
        if (other.id == layer) {
            above = true;
            continue;
        }
        if (above && p.layer(other.id) != nullptr && animLayerApplies(other.id)) {
            why = "layer '" + other.name + "' above it animates this parameter too";
            return false;
        }
    }
    if (target == nullptr) {
        value = wanted;
        return true;
    }
    const float below = paramValueBelowLayer(id, name, layer, t);
    return invertAnimLayer(target->mode, paramCombine(id, name), below, wanted, animLayerWeightAt(*target, t), value, why);
}

float Network::paramValueAt(NodeId id, const std::string& name, double t) {
    const double now = time_;
    time_ = t;
    float value = 0.0f;
    try {
        value = paramValue(id, name);
    } catch (...) {
        time_ = now;
        throw;
    }
    time_ = now;
    paramValue(id, name);
    return value;
}

float Network::paramValueQuiet(NodeId id, const std::string& name) const {
    PathVisits visiting;
    return quietParamValue(id, name, time_, visiting);
}

float Network::paramValueQuiet(NodeId id, const std::string& name, double t) const {
    PathVisits visiting;
    return quietParamValue(id, name, t, visiting);
}

void Network::settleParams() {
    for (auto& [id, s] : slots_) {
        evaluateParams(*s.node);
        s.node->settleInside(time_);
    }
}

InstanceCooks& Network::instanceCooks() const {
    static std::mutex mutex;
    const std::lock_guard<std::mutex> lock(mutex);
    std::shared_ptr<InstanceCooks>& cooks = root().instanceCooks_;
    if (!cooks) {
        cooks = std::make_shared<InstanceCooks>();
    }
    return *cooks;
}

void Network::dropInstanceCooks() { instanceCooks().clear(); }

size_t Network::instanceCooksMade() const { return instanceCooks().madeCount(); }

size_t Network::instanceCooksTaken() const { return instanceCooks().takenCount(); }

void Network::setPlainInstances(std::set<std::uint32_t> uids) {
    Network& top = root();
    if (uids == top.plainInstances_) {
        return;
    }
    top.plainInstances_ = std::move(uids);
    top.plainRevision_ = top.plainInstances_.empty() ? 0 : Node::freshRevision();
}

void Network::evaluateParams(Node& n) {
    for (const auto& entry : n.floats_)
        if (entry.second.animated()) paramValue(n.id_, entry.first);
}

bool Network::paramDependsOnTime(NodeId id, const std::string& name, std::set<std::pair<NodeId, std::string>>& visiting) const {
    const Node& n = node(id);
    const Node::FloatParam& p = n.floatParam(name);
    if (!p.keys().empty() || layerKeysFollowTime(p)) return true;
    const std::vector<const KernelSpec*> specs = expressionSpecsOf(p);
    if (specs.empty() || !visiting.insert({id, name}).second) return false;
    if (visiting.size() > maxExpressionDepth || stackHeadroom() < minimumStackHeadroom) return true;  // too deep to follow; treat as animated, which only costs recooks
    for (const KernelSpec* spec : specs) {
        for (const std::string& symbol : spec->channels) {
            if (symbol == "time" || symbol == "frame") return true;
            if (symbol == "pi") continue;
            if (isPathSymbol(symbol)) {
                PathVisits pathVisiting;
                pathVisiting.insert({this, id, name});
                if (symbolFollowsTime(id, symbol, pathVisiting)) return true;
                continue;
            }
            const size_t dot = symbol.find('.');
            if (dot != std::string::npos && symbol.compare(0, dot, "parent") == 0) {
                const std::string param = symbol.substr(dot + 1);
                std::set<std::pair<NodeId, std::string>> parentVisiting;
                if (parent_ && parent_->node(owner_).hasFloat(param) && parent_->paramDependsOnTime(owner_, param, parentVisiting)) return true;
                continue;
            }
            if (dot != std::string::npos) {
                const NodeId target = findNode(symbol.substr(0, dot));
                const std::string param = symbol.substr(dot + 1);
                if (target != invalidNodeId && node(target).hasFloat(param) && paramDependsOnTime(target, param, visiting)) return true;
            } else if (n.hasFloat(symbol) && paramDependsOnTime(id, symbol, visiting)) {
                return true;
            }
        }
    }
    return false;
}

std::vector<const KernelSpec*> Network::expressionSpecsOf(const Node::FloatParam& p) {
    std::vector<const KernelSpec*> specs;
    if (!p.expression().empty()) {
        specs.push_back(&p.expressionSpec());
    }
    for (const Node::FloatParam::LayerAnimation& layer : p.layers()) {
        if (!layer.expression.empty()) {
            specs.push_back(&layer.expressionSpec);
        }
    }
    return specs;
}

bool Network::layerKeysFollowTime(const Node::FloatParam& p) const {
    for (const Node::FloatParam::LayerAnimation& layer : p.layers()) {
        if (!layer.keys.empty()) {
            return true;
        }
        const AnimLayer* row = findAnimLayer(layer.layer);
        if (row != nullptr && !row->weightKeys.empty()) {
            return true;
        }
    }
    return false;
}

float Network::worldValueAt(NodeId id, WorldValue value, double time) const {
    PathVisits visiting;
    return quietWorldValue(id, value, time, visiting);
}

namespace {

bool hasOwnTransform(const Node& n) { return n.hasObjectTransform() || n.typeName() == "transform"; }

}  // namespace

Matrix2D Network::worldMatrixAt(NodeId id, double time) const {
    PathVisits visiting;
    return quietWorldMatrix(id, time, visiting, nullptr);
}

std::pair<const Network*, NodeId> Network::linkedNode(NodeId id, const std::string& param) const {
    const std::optional<ParamPath> path = parseNodePath(node(id).getString(param));
    return path ? pathTarget(id, *path) : std::pair<const Network*, NodeId>{nullptr, invalidNodeId};
}

bool Network::linksFollowTime(NodeId id) const {
    if (node(id).nodePathNames().empty()) {
        return false;
    }
    // Two nodes that name each other would ask forever.
    thread_local std::set<std::pair<const Network*, NodeId>> asked;
    const std::pair<const Network*, NodeId> self{this, id};
    if (!asked.insert(self).second) {
        return false;
    }
    struct Guard {
        std::set<std::pair<const Network*, NodeId>>& set;
        std::pair<const Network*, NodeId> key;
        ~Guard() { set.erase(key); }
    } guard{asked, self};
    for (const std::string& param : node(id).nodePathNames()) {
        const auto [network, target] = linkedNode(id, param);
        if (network == nullptr) {
            continue;
        }
        PathVisits visiting;
        if (network->dependsOnTime(target) || network->worldFollowsTime(target, visiting) || worldFollowsTime(id, visiting)) {
            return true;
        }
    }
    return false;
}

Matrix2D Network::quietWorldMatrix(NodeId id, double time, PathVisits& visiting, double* turned) const {
    Matrix2D m;
    double rot = 0.0;
    const Network* net = this;
    NodeId at = id;
    bool target = true;
    while (net != nullptr && at != invalidNodeId) {
        const Node& n = net->node(at);
        if (target ? hasOwnTransform(n) : n.hasObjectTransform()) {
            TransformValues v;
            double* const fields[] = {&v.tx, &v.ty, &v.rot, &v.sx, &v.sy, &v.skew, &v.px, &v.py};
            const std::vector<std::string>& names = transformParamNames();
            for (size_t i = 0; i < names.size() && i < 8; ++i) {
                *fields[i] = n.hasFloat(names[i]) ? net->quietParamValue(at, names[i], time, visiting) : transformParamDefault(names[i]);
            }
            m = m.then(transformValuesMatrix(v).then(n.transformOffset()));
            rot += v.rot;
        }
        target = false;
        at = net->owner_;
        net = net->parent_;
    }
    if (turned != nullptr) {
        *turned = rot;
    }
    return m;
}

float Network::quietWorldValue(NodeId id, WorldValue value, double time, PathVisits& visiting) const {
    double rot = 0.0;
    const Matrix2D m = quietWorldMatrix(id, time, visiting, &rot);
    switch (value) {
        case WorldValue::x: return static_cast<float>(m.e);
        case WorldValue::y: return static_cast<float>(m.f);
        case WorldValue::rot: return static_cast<float>(rot);
        case WorldValue::scale: return static_cast<float>(std::sqrt(std::fabs(m.a * m.d - m.b * m.c)));
    }
    return 0.0f;
}

bool Network::worldFollowsTime(NodeId id, PathVisits& visiting) const {
    const Network* net = this;
    NodeId at = id;
    bool target = true;
    while (net != nullptr && at != invalidNodeId) {
        const Node& n = net->node(at);
        if (target ? hasOwnTransform(n) : n.hasObjectTransform()) {
            for (const std::string& name : transformParamNames()) {
                if (n.hasFloat(name) && net->paramFollowsTime(at, name, visiting)) {
                    return true;
                }
            }
        }
        target = false;
        at = net->owner_;
        net = net->parent_;
    }
    return false;
}

float Network::pathValue(NodeId owner, const std::string& symbol, double time, PathVisits& visiting) const {
    WorldValue world = WorldValue::x;
    ParamPath worldPath;
    if (parseWorldSymbol(symbol, world, worldPath)) {
        std::vector<PathStop> steps;
        if (!walkPath(owner, worldPath, steps)) {
            throw std::runtime_error(std::string(worldFunctionName(world)) + "(\"" + paramPathText(worldPath) + "\") on " + node(owner).name() +
                                     " leads to no node");
        }
        return steps.back().network->quietWorldValue(steps.back().id, world, time, visiting);
    }
    const std::optional<ParamPath> path = parseParamPath(symbol);
    std::vector<PathStop> steps;
    if (!path || !walkPath(owner, *path, steps)) {
        throw std::runtime_error("expression path '" + symbol + "' on " + node(owner).name() + " leads to no node");
    }
    const Network& target = *steps.back().network;
    const NodeId id = steps.back().id;
    if (!target.node(id).hasFloat(path->param)) {
        throw std::runtime_error("expression path '" + symbol + "' on " + node(owner).name() + ": " + target.node(id).name() + " has no parameter '" +
                                 path->param + "'");
    }
    return target.quietParamValue(id, path->param, time, visiting);
}

float Network::quietParamValue(NodeId id, const std::string& name, double time, PathVisits& visiting, std::uint32_t below) const {
    const Node& n = node(id);
    const Node::FloatParam& p = n.floatParam(name);
    if (!p.animated()) {
        return p.value;
    }
    const bool layered = !p.layers().empty() && below != 0;
    if (!p.keys().empty() && !layered) {
        return evaluateKeyframes(p.keys(), time);
    }
    if (!p.baseAnimated() && !layered) {
        return p.value;
    }
    if (visiting.size() >= maxExpressionDepth || stackHeadroom() < minimumStackHeadroom) {
        throw std::runtime_error("parameter expressions refer to each other too deeply at " + n.name() + "." + name);
    }
    const auto key = std::make_tuple(this, id, name);
    if (!visiting.insert(key).second) {
        throw std::runtime_error("parameter expression cycle at " + n.name() + "." + name);
    }
    const auto resolve = [&](const std::string& s) { return quietSymbol(id, s, time, visiting); };
    float value = p.value;
    if (!p.keys().empty()) {
        value = evaluateKeyframes(p.keys(), time);
    } else if (!p.expression().empty()) {
        value = evaluateScalar(p.expressionSpec(), resolve);
    }
    if (layered) {
        value = stackAnimLayers(id, name, p, value, time, below, [&](const Node::FloatParam::LayerAnimation& layer) {
            return layer.keys.empty() ? evaluateScalar(layer.expressionSpec, resolve) : evaluateKeyframes(layer.keys, time);
        });
    }
    visiting.erase(key);
    return value;
}

float Network::quietSymbol(NodeId owner, const std::string& symbol, double time, PathVisits& visiting) const {
    if (symbol == "time") {
        return static_cast<float>(time);
    }
    if (symbol == "frame") {
        return static_cast<float>(time * fps_);
    }
    if (symbol == "pi") {
        return 3.14159265358979f;
    }
    if (isPathSymbol(symbol)) {
        return pathValue(owner, symbol, time, visiting);
    }
    const size_t dot = symbol.find('.');
    if (dot != std::string::npos && symbol.compare(0, dot, "parent") == 0) {
        if (!parent_) {
            throw std::runtime_error("'parent.' references are only valid inside a subnet");
        }
        return parent_->quietParamValue(owner_, symbol.substr(dot + 1), time, visiting);
    }
    if (dot != std::string::npos) {
        const NodeId target = findNode(symbol.substr(0, dot));
        if (target == invalidNodeId) {
            throw std::runtime_error("expression references unknown node '" + symbol.substr(0, dot) + "'");
        }
        return quietParamValue(target, symbol.substr(dot + 1), time, visiting);
    }
    if (!node(owner).hasFloat(symbol)) {
        throw std::runtime_error("unknown symbol '" + symbol + "' in expression on " + node(owner).name());
    }
    return quietParamValue(owner, symbol, time, visiting);
}

bool Network::paramFollowsTime(NodeId id, const std::string& name, PathVisits& visiting) const {
    const Node::FloatParam& p = node(id).floatParam(name);
    if (!p.keys().empty() || layerKeysFollowTime(p)) {
        return true;
    }
    const std::vector<const KernelSpec*> specs = expressionSpecsOf(p);
    if (specs.empty() || !visiting.insert(std::make_tuple(this, id, name)).second) {
        return false;
    }
    if (visiting.size() > maxExpressionDepth || stackHeadroom() < minimumStackHeadroom) {
        return true;
    }
    for (const KernelSpec* spec : specs) {
        for (const std::string& symbol : spec->channels) {
            if (symbolFollowsTime(id, symbol, visiting)) {
                return true;
            }
        }
    }
    return false;
}

bool Network::symbolFollowsTime(NodeId owner, const std::string& symbol, PathVisits& visiting) const {
    if (symbol == "time" || symbol == "frame") {
        return true;
    }
    if (symbol == "pi") {
        return false;
    }
    if (isPathSymbol(symbol)) {
        WorldValue world = WorldValue::x;
        ParamPath worldPath;
        if (parseWorldSymbol(symbol, world, worldPath)) {
            std::vector<PathStop> worldSteps;
            return walkPath(owner, worldPath, worldSteps) && worldSteps.back().network->worldFollowsTime(worldSteps.back().id, visiting);
        }
        const std::optional<ParamPath> path = parseParamPath(symbol);
        std::vector<PathStop> steps;
        if (!path || !walkPath(owner, *path, steps)) {
            return false;
        }
        const Network& target = *steps.back().network;
        return target.node(steps.back().id).hasFloat(path->param) && target.paramFollowsTime(steps.back().id, path->param, visiting);
    }
    const size_t dot = symbol.find('.');
    if (dot != std::string::npos && symbol.compare(0, dot, "parent") == 0) {
        const std::string param = symbol.substr(dot + 1);
        return parent_ && parent_->node(owner_).hasFloat(param) && parent_->paramFollowsTime(owner_, param, visiting);
    }
    if (dot != std::string::npos) {
        const NodeId target = findNode(symbol.substr(0, dot));
        const std::string param = symbol.substr(dot + 1);
        return target != invalidNodeId && node(target).hasFloat(param) && paramFollowsTime(target, param, visiting);
    }
    return node(owner).hasFloat(symbol) && paramFollowsTime(owner, symbol, visiting);
}

bool Network::dependsOnTime(NodeId id) const {
    std::set<std::pair<NodeId, std::string>> visiting;
    const Node& n = node(id);
    if (n.frozen_ && !n.bypassed_) return false;
    for (const auto& entry : n.floats_)
        // A plain number cannot depend on time; skipping it avoids the lookups by name, which dominate when a graph has thousands of nodes.
        if (entry.second.animated() && paramDependsOnTime(id, entry.first, visiting)) return true;
    return n.childDependsOnTime() || n.dependsOnPlayhead() || linksFollowTime(id);
}

bool Network::anyDependsOnTime() const {
    for (const auto& entry : slots_)
        if (dependsOnTime(entry.first)) return true;
    return false;
}

void Network::setExternalInputs(const std::vector<GeometryHandle>& inputs) {
    auto at = [](const std::vector<GeometryHandle>& v, int i) { return i >= 0 && static_cast<size_t>(i) < v.size() ? v[static_cast<size_t>(i)] : GeometryHandle(); };
    std::vector<NodeId> changed;
    for (const auto& [id, s] : slots_) {
        if (s.node->typeName() != "subnetInput") continue;
        const int index = static_cast<int>(s.node->baseFloat("index"));
        if (at(externalInputs_, index).get() != at(inputs, index).get()) changed.push_back(id);
    }
    externalInputs_ = inputs;
    for (NodeId id : changed) markDirty(id);
}

GeometryHandle Network::externalInput(int index) const {
    if (index < 0 || static_cast<size_t>(index) >= externalInputs_.size() || !externalInputs_[static_cast<size_t>(index)])
        throw std::runtime_error("subnet input " + std::to_string(index) + " is not connected");
    return externalInputs_[static_cast<size_t>(index)];
}

void Network::invalidateReferencesTo(const std::string& nodeName) {
    auto it = referrers_.find(nodeName);
    if (it == referrers_.end()) return;
    const std::vector<NodeId> affected(it->second.begin(), it->second.end());
    for (NodeId id : affected) markDirty(id);
}

size_t Network::consumerCount(NodeId id) const {
    auto it = consumers_.find(id);
    return it == consumers_.end() ? 0 : it->second.size();
}

void Network::collectMergeInputs(NodeId id, CookTask& task) {
    struct Frame {
        NodeId id;
        size_t next;
    };
    std::vector<Frame> stack{{id, 0}};
    while (!stack.empty()) {
        Frame& top = stack.back();
        const Slot& s = slot(top.id);
        if (top.next >= s.inputs.size()) {
            stack.pop_back();
            continue;
        }
        const NodeId up = s.inputs[top.next++];
        if (up == invalidNodeId) continue;
        const Node& upNode = node(up);
        const bool absorbable = upNode.isMerge() && !upNode.bypassed_ && !upNode.frozen_ && (upNode.dirty_ || !upNode.hasCooked()) && up != displayNode_ &&
                                consumerCount(up) == 1;
        if (absorbable) {
            task.absorbed.push_back(up);
            stack.push_back({up, 0});
        } else {
            task.inputs.push_back(up);
        }
    }
}

Network::CookTask Network::buildTask(NodeId id) {
    Node& n = node(id);
    CookTask task;
    task.tail = id;
    if (n.bypassed_) {
        const Slot& s = slot(id);
        if (!s.inputs.empty() && s.inputs[0] != invalidNodeId) task.inputs.push_back(s.inputs[0]);
        return task;
    }
    if (n.frozen_) return task;
    if (fusionEnabled() && n.isPointwise()) {
        task.cls = n.attribClass();
        task.chain.push_back(id);
        for (;;) {
            const NodeId up = slot(task.chain.back()).inputs[0];
            if (up == invalidNodeId) break;
            const Node& upNode = *slot(up).node;
            const bool fusable = upNode.isPointwise() && !upNode.bypassed_ && !upNode.frozen_ && !upNode.anchor_ && upNode.attribClass() == task.cls &&
                                 (upNode.dirty_ || !upNode.hasCooked()) && up != displayNode_ && consumerCount(up) == 1;
            if (!fusable) break;
            task.chain.push_back(up);
        }
        const NodeId baseId = slot(task.chain.back()).inputs[0];
        if (baseId == invalidNodeId) throw std::runtime_error(node(task.chain.back()).name() + ": input 0 is not connected");
        task.inputs.push_back(baseId);
    } else if (fusionEnabled() && n.isMerge()) {
        collectMergeInputs(id, task);
        if (task.inputs.empty() && !n.inputsOptional()) throw std::runtime_error(n.name() + ": no input is connected");
    } else if (n.selectsInput()) {
        evaluateParams(n);
        const Slot& s = slot(id);
        const int pick = n.selectedInput();
        if (pick < 0 || static_cast<size_t>(pick) >= s.inputs.size() || s.inputs[static_cast<size_t>(pick)] == invalidNodeId)
            throw std::runtime_error(n.name() + ": input " + std::to_string(pick) + " is not connected");
        task.inputs.push_back(s.inputs[static_cast<size_t>(pick)]);
    } else if (n.needsInputs()) {
        const Slot& s = slot(id);
        for (size_t i = 0; i < s.inputs.size(); ++i) {
            if (s.inputs[i] == invalidNodeId) {
                if (n.hasVariableInputs() || n.inputOptional(static_cast<int>(i))) continue;
                throw std::runtime_error(n.name() + ": input " + std::to_string(i) + " is not connected");
            }
            task.inputs.push_back(s.inputs[i]);
        }
        if (task.inputs.empty() && n.hasVariableInputs() && !n.inputsOptional()) throw std::runtime_error(n.name() + ": no input is connected");
    }

    return task;
}

// Depth first over the inputs without recursion, so a chain of any length plans without growing the stack. A task is added once
// all of its inputs have been planned, so its level is known then.
void Network::planCook(NodeId root, std::map<NodeId, CookTask>& tasks) {
    struct Frame {
        CookTask task;
        size_t next = 0;
    };
    auto needsPlan = [&](NodeId id) {
        const Node& n = node(id);
        return (n.dirty_ || !n.hasCooked()) && !tasks.count(id);
    };
    if (!needsPlan(root)) return;
    std::vector<Frame> stack;
    stack.push_back({buildTask(root), 0});
    while (!stack.empty()) {
        Frame& top = stack.back();
        if (top.next < top.task.inputs.size()) {
            const NodeId in = top.task.inputs[top.next++];
            if (needsPlan(in)) stack.push_back({buildTask(in), 0});
            continue;
        }
        CookTask task = std::move(top.task);
        stack.pop_back();
        for (NodeId in : task.inputs) {
            auto it = tasks.find(in);
            if (it != tasks.end()) task.level = std::max(task.level, it->second.level + 1);
        }
        const NodeId tail = task.tail;
        tasks.emplace(tail, std::move(task));
    }
}

void Network::runTask(const CookTask& task) {
    using Clock = std::chrono::steady_clock;
    auto millis = [](Clock::time_point a, Clock::time_point b) { return std::chrono::duration<double, std::milli>(b - a).count(); };

    if (cancelRequested()) throw CookCancelled();
    reportProgress(task.tail, 0.0);
    const auto start = Clock::now();
    Node& tail = node(task.tail);
    CookTimings timings;
    GeometryHandle result;
    ImageHandle image;

    if (!task.chain.empty()) {
        GeometryHandle base = node(task.inputs[0]).cooked_;
        PointKernel fused;
        const AttribClass chainClass = task.cls;
        auto channelType = [&](const std::string& name) {
            const AttribArray* a = base->findAttrib(chainClass, name);
            return a ? a->type() : AttribType::float32;
        };
        for (size_t i = task.chain.size(); i-- > 0;) {
            PointKernel k;
            node(task.chain[i]).pointKernel(k);
            if (i + 1 == task.chain.size()) {
                fused = std::move(k);
            } else {
                appendKernel(fused.spec, k.spec, channelType);
                fused.params.insert(fused.params.end(), k.params.begin(), k.params.end());
            }
        }

        auto geo = std::make_shared<Geometry>(*base);
        const auto compileStart = Clock::now();
        auto kernel = compiler().compileFor(fused.spec, *geo, task.cls);
        const auto runStart = Clock::now();
        resolveStringParams(fused.spec, *geo, task.cls, fused.params);
        kernel->run(*geo, fused.params, task.cls, pool());
        const auto runEnd = Clock::now();
        timings.compileMs = millis(compileStart, runStart);
        timings.kernelMs = millis(runStart, runEnd);
        result = geo;

        if (task.chain.size() > 1) ++fusedChainCount_;
        for (size_t i = 1; i < task.chain.size(); ++i) node(task.chain[i]).stats_.fusedInto = task.tail;
    } else {
        const bool image_out = tail.outputType() == PortType::image;
        std::vector<GeometryHandle> inputs;
        std::vector<Value> values;
        if (tail.usesValues() && !tail.bypassed_) {
            values.reserve(task.inputs.size());
            for (NodeId in : task.inputs) {
                const Node& source = node(in);
                Value value;
                value.geometry = source.cooked_;
                value.image = source.cookedImage_;
                values.push_back(std::move(value));
            }
        } else {
            inputs.reserve(task.inputs.size());
            for (NodeId in : task.inputs) inputs.push_back(node(in).cooked_);
        }
        if (tail.bypassed_) {
            // A bypassed node hands its first input on when that has its own output type; otherwise it has nothing to hand on.
            if (image_out) {
                if (!task.inputs.empty() && node(task.inputs.front()).outputType() == PortType::image) {
                    image = node(task.inputs.front()).cookedImage_;
                }
            } else {
                result = inputs.empty() ? std::make_shared<const Geometry>() : inputs.front();
            }
        } else if (tail.usesValues()) {
            CookContext ctx{compiler(), time_, pool(), &timings, this, task.tail};
            Value cooked = tail.cookValue(ctx, values);
            if (image_out) {
                if (!cooked.image) {
                    throw std::runtime_error(tail.name() + ": produced no image");
                }
                image = std::move(cooked.image);
            } else {
                result = cooked.geometry;
            }
        } else if (tail.frozen_) {
            result = tail.frozen_;
        } else {
            CookContext ctx{compiler(), time_, pool(), &timings, this, task.tail};
            result = tail.cook(ctx, inputs);
            if (result && stampAnonymousShapes() && result->hasAnonymousPrimitives()) {
                auto stamped = std::make_shared<Geometry>(*result);
                stamped->stampAnonymousShapes(ctx.shapeKey());
                result = stamped;
            }
        }
        for (NodeId a : task.absorbed) node(a).stats_.fusedInto = task.tail;
    }

    tail.cooked_ = result;
    tail.cookedImage_ = image;
    tail.dirty_ = false;
    tail.lastPoints_ = result ? result->pointCount() : 0;
    for (size_t i = 1; i < task.chain.size(); ++i) node(task.chain[i]).lastPoints_ = tail.lastPoints_;
    ++tail.cookCount_;

    const double total = millis(start, Clock::now());
    NodeStats& stats = tail.stats_;
    ++stats.cooks;
    stats.lastCookMs = total;
    stats.totalCookMs += total;
    stats.lastCompileMs = timings.compileMs;
    stats.lastKernelMs = timings.kernelMs;
    stats.lastChainLength = task.chain.empty() ? 1 : task.chain.size();
    stats.fusedInto = invalidNodeId;

    if (traceEnabled()) {
        static std::atomic<int> nextThread{0};
        thread_local const int thread = nextThread++;
        static const auto origin = Clock::now();
        TraceEvent event;
        event.name = tail.name();
        event.type = tail.typeName();
        event.thread = thread;
        event.startUs = std::chrono::duration<double, std::micro>(start - origin).count();
        event.durationUs = total * 1000.0;
        event.chain = stats.lastChainLength;
        recordTrace(std::move(event));
    }
    ++root().progressDone_;
    reportProgress(task.tail, 1.0);
}

void Network::reportProgress(NodeId node, double fraction) {
    Network& r = root();
    if (!r.progressCallback_) return;
    CookProgress progress;
    progress.nodesDone = r.progressDone_.load();
    progress.nodesTotal = r.progressTotal_.load();
    progress.network = this;
    progress.node = node;
    progress.fraction = std::clamp(fraction, 0.0, 1.0);
    r.progressCallback_(progress);
}

void Network::throwIfCancelled() const {
    if (cancelRequested()) throw CookCancelled();
}

void CookContext::progress(double fraction) const {
    if (!network) return;
    network->throwIfCancelled();
    network->reportProgress(node, fraction);
}

void CookContext::checkCancelled() const {
    if (network) network->throwIfCancelled();
}

void Network::recordTrace(TraceEvent event) {
    Network& r = root();
    std::lock_guard<std::mutex> lock(r.traceMutex_);
    r.traceEvents_.push_back(std::move(event));
}

void Network::clearTrace() {
    Network& r = root();
    std::lock_guard<std::mutex> lock(r.traceMutex_);
    r.traceEvents_.clear();
}

size_t Network::traceEventCount() const {
    const Network& r = root();
    std::lock_guard<std::mutex> lock(r.traceMutex_);
    return r.traceEvents_.size();
}

std::string Network::traceJson() const {
    const Network& r = root();
    std::lock_guard<std::mutex> lock(r.traceMutex_);
    auto escaped = [](const std::string& s) {
        std::string out;
        for (char c : s) {
            if (c == '"' || c == '\\') out += '\\';
            if (static_cast<unsigned char>(c) < 0x20) continue;
            out += c;
        }
        return out;
    };
    std::string out = "{\"traceEvents\":[\n";
    char line[512];
    for (size_t i = 0; i < r.traceEvents_.size(); ++i) {
        const TraceEvent& e = r.traceEvents_[i];
        std::snprintf(line, sizeof(line), "{\"name\":\"%s\",\"cat\":\"%s\",\"ph\":\"X\",\"ts\":%.3f,\"dur\":%.3f,\"pid\":1,\"tid\":%d,\"args\":{\"chain\":%zu}}%s\n",
                      escaped(e.name).c_str(), escaped(e.type).c_str(), e.startUs, e.durationUs, e.thread, e.chain,
                      i + 1 < r.traceEvents_.size() ? "," : "");
        out += line;
    }
    return out + "]}\n";
}

void Network::writeTrace(const std::string& path) const {
    const std::string json = traceJson();
    std::FILE* file = std::fopen(path.c_str(), "wb");
    if (!file) throw std::runtime_error("cannot open '" + path + "' for writing");
    const bool ok = std::fwrite(json.data(), 1, json.size(), file) == json.size();
    if (std::fclose(file) != 0 || !ok) throw std::runtime_error("cannot write '" + path + "'");
}

void Network::freezeNode(NodeId id) {
    Node& n = node(id);
    if (n.bypassed_) throw std::runtime_error(n.name() + " is bypassed, so there is nothing to freeze");
    if (n.outputType() != PortType::geometry) throw std::runtime_error(n.name() + " outputs an image, which cannot be frozen");
    GeometryHandle result = cook(id);
    n.setFrozenGeometry(result ? result : std::make_shared<const Geometry>());
}

GeometryHandle Network::cook(NodeId id) {
    const Node& n = node(id);
    if (n.outputType() != PortType::geometry) {
        throw std::runtime_error(n.name() + " outputs an image; use cookImage");
    }
    cookNode(id);
    return node(id).cooked_;
}

ImageHandle Network::cookImage(NodeId id) {
    const Node& n = node(id);
    if (n.outputType() != PortType::image) {
        throw std::runtime_error(n.name() + " outputs geometry; use cook");
    }
    cookNode(id);
    return node(id).cookedImage_;
}

void Network::cookNode(NodeId id) {
    Node& n = node(id);
    if (!n.dirty_ && n.hasCooked()) return;
    requireStack("the graph");
    if (parent_ == nullptr) {
        ownCompiler();   // made here, on the thread that starts the cook, before any worker asks for them
        ownPool();
    }

    struct CookScope {
        Network& net;
        std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
        explicit CookScope(Network& n) : net(n) {
            if (!net.parent_) {
                net.cooking_ = true;
                net.progressDone_ = 0;
                net.progressTotal_ = 0;
            }
        }
        ~CookScope() {
            if (!net.parent_) {
                net.cooking_ = false;
                net.cancelRequested_ = false;
                net.lastPassMs_ = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
                net.totalPassMs_ += net.lastPassMs_;
            }
        }
    } scope(*this);

    std::map<NodeId, CookTask> tasks;
    planCook(id, tasks);
    root().progressTotal_ += tasks.size();

    int maxLevel = 0;
    for (const auto& [tail, task] : tasks) {
        maxLevel = std::max(maxLevel, task.level);
        if (task.chain.empty()) evaluateParams(node(tail));
        for (NodeId member : task.chain) evaluateParams(node(member));
        for (NodeId member : task.absorbed) evaluateParams(node(member));
    }

    std::vector<std::vector<const CookTask*>> levels(static_cast<size_t>(maxLevel) + 1);
    for (const auto& entry : tasks) levels[static_cast<size_t>(entry.second.level)].push_back(&entry.second);
    const Network::CookThreadHooks hooks = cookThreadHooks();
    void* token = hooks.leave ? hooks.leave() : nullptr;
    struct Reenter {
        const Network::CookThreadHooks& hooks;
        void* token;
        ~Reenter() {
            if (hooks.enter) {
                hooks.enter(token);
            }
        }
    } reenter{hooks, token};
    for (const auto& level : levels) pool()->parallelFor(level.size(), [&](size_t i) { runTask(*level[i]); });
}

void Network::setCookThreadHooks(CookThreadHooks hooks) {
    std::lock_guard<std::mutex> lock(cookThreadHooksMutex());
    cookThreadHooksStorage() = std::move(hooks);
}

void Network::cancel() {
    Network* root = this;
    while (root->parent_) root = root->parent_;
    if (root->cooking_) root->cancelRequested_ = true;
}

void Network::setThreadCount(size_t threads) {
    threads_ = threads > 1 ? threads : 1;
    if (parent_ != nullptr) {
        return;   // a child runs on its root's pool
    }
    pool_ = std::make_unique<ThreadPool>(workersFor(threads_));
}

void Network::resetProfile() {
    if (!parent_) {
        lastPassMs_ = 0.0;
        totalPassMs_ = 0.0;
    }
    for (auto& entry : slots_) {
        entry.second.node->stats_ = NodeStats{};
        if (Network* child = entry.second.node->childNetwork()) child->resetProfile();
    }
}

void Network::appendProfileRows(std::string& out, int depth) const {
    char line[256];
    for (const auto& [id, s] : slots_) {
        const Node& n = *s.node;
        const NodeStats& st = n.stats_;
        std::string note;
        if (st.fusedInto != invalidNodeId) note = "fused into " + node(st.fusedInto).name();
        else if (st.lastChainLength > 1) note = "fused chain of " + std::to_string(st.lastChainLength);
        const std::string label = std::string(static_cast<size_t>(depth) * 2, ' ') + n.name();
        std::snprintf(line, sizeof(line), "%-20.20s %-12.12s %6zu %8.3f %9.3f %8.3f %7.3f  %s\n", label.c_str(), n.typeName().c_str(), st.cooks,
                      st.lastCookMs, st.totalCookMs, st.lastCompileMs, st.lastKernelMs, note.c_str());
        out += line;
        if (const Network* child = n.childNetwork()) child->appendProfileRows(out, depth + 1);
    }
}

double Network::lastCookMillis() const {
    return root().lastPassMs_;
}

double Network::totalCookMillis() const {
    return root().totalPassMs_;
}

std::string Network::profileReport() const {
    std::string out = "node                 type          cooks  last ms  total ms  compile  kernel  note\n";
    appendProfileRows(out, 0);
    char line[256];
    std::snprintf(line, sizeof(line), "kernels compiled: %zu (%.3f ms), threads: %zu\n", compiler().compileCount(),
                  compiler().compileMillis(), pool()->concurrency());
    return out + line;
}

std::vector<NodeId> Network::executionOrder(NodeId id) const {
    std::vector<NodeId> order;
    std::set<NodeId> seen;
    struct Frame {
        NodeId id;
        size_t next;
    };
    std::vector<Frame> stack;
    if (seen.insert(id).second) stack.push_back({id, 0});
    while (!stack.empty()) {
        Frame& top = stack.back();
        const auto& inputs = slot(top.id).inputs;
        if (top.next >= inputs.size()) {
            order.push_back(top.id);
            stack.pop_back();
            continue;
        }
        const NodeId in = inputs[top.next++];
        if (in != invalidNodeId && seen.insert(in).second) stack.push_back({in, 0});
    }
    return order;
}

}  // namespace jitnodes
