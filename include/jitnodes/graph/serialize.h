#pragma once

#include <algorithm>
#include <cstdint>
#include <iterator>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "jitnodes/graph/network.h"

namespace jitnodes {

// Graphs are stored as JSON (written with quoted keys); loading accepts full JSON5, so hand-edited
// files may contain comments, trailing commas and unquoted keys. Node ids, names, parameter base
// values, expressions, keyframes, spare parameters, wiring, the display node, fps and (optionally) the
// playhead are saved, and subnets store their child graph inline. Cooked geometry and caches are not
// saved. Asset definitions used by the graph are embedded so the file is self-contained.
// The text is laid out by tidyJson5 (core/tidyJson.h), and a parameter at its type's default and empty sections are left out. compact
// writes one line without indentation instead, for fingerprints and copies the machine reads.
std::string saveNetwork(const Network& net, bool includeTime = true, bool compact = false);

// Replaces the contents of net. Throws std::runtime_error describing the problem (with the node
// name where relevant); on failure net is left untouched (asset definitions embedded in the file may
// already have been registered).
void loadNetwork(Network& net, const std::string& text);

// What the latest load (loadNetwork, loadNetworkValue) or pasteNodes on this thread had to change to read what it was given, one message each:
// a promoted parameter whose name the node type now declares itself (an object transform's `tx` on a subnet) is read as `<name>_1` (the first
// free one), and `parent.<name>` inside follows it. Expressions outside the subnet that read `<subnet>.<name>` are not rewritten.
const std::vector<std::string>& loadWarnings();

void saveNetworkToFile(const Network& net, const std::string& path);
void loadNetworkFromFile(Network& net, const std::string& path);

// Assets: a subnet saved as a reusable node type. The definition holds the type name, number of inputs,
// the promoted parameters with their defaults, and the child graph. Registering it adds a node type that
// can be created like any other; instances copy the definition at creation time.
// assetVersion is stored in the definition; when a graph file embeds a newer version of an asset than the
// registered one, the embedded one is registered while loading.
std::string saveAsset(const Network& net, NodeId subnet, const std::string& typeName, int assetVersion = 1);
void saveAssetToFile(const Network& net, NodeId subnet, const std::string& typeName, const std::string& path, int assetVersion = 1);
// Registers (or replaces) the asset type described by the text. Throws if the name belongs to a built-in type.
// Existing instances keep the definition they were built from until updateAssetInstances is called.
void registerAsset(const std::string& definitionText);
void registerAssetFromFile(const std::string& path);
// Everything registerAsset checks, without registering the asset: an empty string when the text is a valid definition, else the problem.
// Assets the definition embeds are registered, as loading a graph file does.
std::string checkAsset(const std::string& definitionText);
// Replaces the contents of net from the JSON of a graph body (the "graph" member of an asset definition). Throws std::runtime_error.
void loadGraphText(Network& net, const std::string& graphText);

// Rebuilds the instances (also inside subnets and assets) whose registered definition changed since they were
// created, optionally only for one type. Parameters with the same name keep their value, expression or keyframes,
// parameters that no longer exist are dropped, and wiring that still fits is kept. Returns the number rebuilt.
// Not undoable and not allowed while the network is cooking.
size_t updateAssetInstances(Network& net, const std::string& typeName = {});
size_t outdatedAssetInstances(const Network& net, const std::string& typeName = {});

// Copies the float parameters of `from` (value, user tags, expression or keyframes) and the string parameters that `to` has onto `to`. A float that
// `to` lacks is skipped, or with `addMissing` added to it as a spare parameter. Used to hand a migration script scratch copies of two nodes.
void copyNodeParameters(const Node& from, Node& to, bool addMissing);

// Replaces an asset instance by an ordinary subnet (same id, name and wiring) holding a copy of the asset's contents and
// promoted parameters with the instance's values, so the contents can be edited. Throws std::runtime_error when the node is
// not an asset instance or has more than four inputs. Not allowed while the network cooks.
void unlockAssetInstance(Network& net, NodeId id);

// Structural snapshots of a graph's root level for undo: unchanged nodes share their cloned state with the
// previous snapshot, and restoring only touches the nodes that differ, so caches of the others survive. Subnet
// contents are part of the subnet node's text and are reloaded when it changes.
struct GraphSnapshot;

// The source of each input of a node, by input. Up to kBlock inputs are one list; more (a merge) are in blocks of kBlock that snapshots
// share: changing one input copies one block, and two lists are compared and restored without looking into the blocks they have in common.
class SnapshotInputs {
public:
    static constexpr std::size_t kBlock = 64;
    using Block = std::vector<NodeId>;   // kBlock inputs; the last block what is left

    SnapshotInputs() = default;
    // Takes `previous`'s block in place of each block that says the same at the same place.
    explicit SnapshotInputs(const std::vector<NodeId>& inputs, const SnapshotInputs* previous = nullptr);

    std::size_t size() const { return blocks_ ? (blocks_->size() - 1) * kBlock + blocks_->back()->size() : few_.size(); }
    bool empty() const { return size() == 0; }
    NodeId operator[](std::size_t i) const { return blocks_ ? (*(*blocks_)[i / kBlock])[i % kBlock] : few_[i]; }
    // Whether the block input `i` is in is the very one `o` holds there.
    bool sharesBlockWith(const SnapshotInputs& o, std::size_t i) const {
        const std::size_t block = i / kBlock;
        return blocks_ && o.blocks_ && block < blocks_->size() && block < o.blocks_->size() && (*blocks_)[block] == (*o.blocks_)[block];
    }
    bool operator==(const SnapshotInputs& o) const;
    bool operator==(const std::vector<NodeId>& inputs) const;
    // The bytes of the lists and blocks this holds and `other` (null: none) does not.
    std::size_t unsharedBytes(const SnapshotInputs* other) const;

private:
    std::vector<NodeId> few_;
    std::shared_ptr<const std::vector<std::shared_ptr<const Block>>> blocks_;   // instead of few_ for more than kBlock inputs
};

struct NodeMeta {
    std::string type;
    std::string name;
    std::vector<std::string> spare;
    SnapshotInputs inputs;
    bool operator==(const NodeMeta& o) const { return type == o.type && name == o.name && spare == o.spare && inputs == o.inputs; }
};

struct NodeSnapshot {
    std::shared_ptr<const Node> state;        // a clone of the node (Node::clone): its saved state without wiring, and without a subnet's child graph (see child)
    uint64_t revision = 0;                    // Node::revision() when the clone was made; the next snapshot reuses the clone while the node still has it
    std::shared_ptr<const GraphSnapshot> child;  // a subnet's contents, snapshotted the same way so an edit inside costs what an edit at the root does
    std::shared_ptr<const NodeMeta> meta;     // shared with the previous snapshot while it is unchanged, so copying and comparing stay cheap
    // Holds the very same state, child and meta as `o` (not only equal ones).
    bool sharesAllWith(const NodeSnapshot& o) const { return state == o.state && revision == o.revision && child == o.child && meta == o.meta; }
};

// The nodes of a snapshot by id, in blocks of 64 ids that snapshots share: copying one copies a pointer per block, writing a node copies
// only its block, and two snapshots can skip every block they hold in common (same pointer) when they are compared or restored.
class SnapshotNodes {
public:
    using Entry = std::pair<NodeId, NodeSnapshot>;
    struct Chunk {
        std::vector<Entry> entries;   // by id, never empty
    };
    using Chunks = std::vector<std::pair<std::uint32_t, std::shared_ptr<Chunk>>>;   // by block number

    class const_iterator {
    public:
        using iterator_category = std::forward_iterator_tag;
        using value_type = Entry;
        using difference_type = std::ptrdiff_t;
        using pointer = const Entry*;
        using reference = const Entry&;

        const_iterator() = default;
        const_iterator(const Chunks* chunks, std::size_t chunk, std::size_t at) : chunks_(chunks), chunk_(chunk), at_(at) {}
        reference operator*() const { return (*chunks_)[chunk_].second->entries[at_]; }
        pointer operator->() const { return &**this; }
        const_iterator& operator++() {
            if (++at_ >= (*chunks_)[chunk_].second->entries.size()) {
                ++chunk_;
                at_ = 0;
            }
            return *this;
        }
        bool operator==(const const_iterator& o) const { return chunk_ == o.chunk_ && at_ == o.at_; }
        bool operator!=(const const_iterator& o) const { return !(*this == o); }

    private:
        const Chunks* chunks_ = nullptr;
        std::size_t chunk_ = 0;
        std::size_t at_ = 0;
    };

    std::size_t size() const { return size_; }
    bool empty() const { return size_ == 0; }
    const_iterator begin() const { return const_iterator(&chunks_, 0, 0); }
    const_iterator end() const { return const_iterator(&chunks_, chunks_.size(), 0); }
    const Chunks& chunks() const { return chunks_; }

    const_iterator find(NodeId id) const {
        const auto block = findChunk(id >> kBlockBits);
        if (block == chunks_.end() || block->first != (id >> kBlockBits)) return end();
        const auto& entries = block->second->entries;
        const auto at = std::lower_bound(entries.begin(), entries.end(), id, [](const Entry& e, NodeId key) { return e.first < key; });
        if (at == entries.end() || at->first != id) return end();
        return const_iterator(&chunks_, static_cast<std::size_t>(block - chunks_.begin()), static_cast<std::size_t>(at - entries.begin()));
    }
    std::size_t count(NodeId id) const { return find(id) != end() ? 1 : 0; }
    const NodeSnapshot& at(NodeId id) const {
        const const_iterator it = find(id);
        if (it == end()) throw std::out_of_range("SnapshotNodes::at: no such node");
        return it->second;
    }

    void set(NodeId id, NodeSnapshot value) {
        const std::uint32_t key = id >> kBlockBits;
        auto block = std::lower_bound(chunks_.begin(), chunks_.end(), key, [](const Chunks::value_type& c, std::uint32_t k) { return c.first < k; });
        if (block == chunks_.end() || block->first != key) {
            auto fresh = std::make_shared<Chunk>();
            fresh->entries.emplace_back(id, std::move(value));
            chunks_.insert(block, {key, std::move(fresh)});
            ++size_;
            return;
        }
        if (block->second.use_count() != 1) block->second = std::make_shared<Chunk>(*block->second);
        auto& entries = block->second->entries;
        const auto at = std::lower_bound(entries.begin(), entries.end(), id, [](const Entry& e, NodeId k) { return e.first < k; });
        if (at != entries.end() && at->first == id) {
            at->second = std::move(value);
        } else {
            entries.emplace(at, id, std::move(value));
            ++size_;
        }
    }

    void erase(NodeId id) {
        const std::uint32_t key = id >> kBlockBits;
        auto block = std::lower_bound(chunks_.begin(), chunks_.end(), key, [](const Chunks::value_type& c, std::uint32_t k) { return c.first < k; });
        if (block == chunks_.end() || block->first != key) {
            return;
        }
        const auto& entries = block->second->entries;
        const auto at = std::lower_bound(entries.begin(), entries.end(), id, [](const Entry& e, NodeId k) { return e.first < k; });
        if (at == entries.end() || at->first != id) {
            return;
        }
        if (entries.size() == 1) {
            chunks_.erase(block);
        } else {
            if (block->second.use_count() != 1) {
                block->second = std::make_shared<Chunk>(*block->second);
            }
            auto& mine = block->second->entries;
            mine.erase(std::lower_bound(mine.begin(), mine.end(), id, [](const Entry& e, NodeId k) { return e.first < k; }));
        }
        --size_;
    }

    // Takes `previous`'s block in place of each of these blocks whose entries share all they hold with it, so a snapshot that rebuilt
    // its blocks keeps in memory only the ones that changed.
    void shareUnchanged(const SnapshotNodes& previous) {
        auto theirs = previous.chunks_.begin();
        for (auto& [key, chunk] : chunks_) {
            while (theirs != previous.chunks_.end() && theirs->first < key) {
                ++theirs;
            }
            if (theirs == previous.chunks_.end()) {
                return;
            }
            if (theirs->first != key || theirs->second == chunk || theirs->second->entries.size() != chunk->entries.size()) {
                continue;
            }
            const auto& mine = chunk->entries;
            const auto& old = theirs->second->entries;
            bool same = true;
            for (std::size_t k = 0; k < mine.size() && same; ++k) {
                same = mine[k].first == old[k].first && mine[k].second.sharesAllWith(old[k].second);
            }
            if (same) {
                chunk = theirs->second;
            }
        }
    }

private:
    static constexpr unsigned kBlockBits = 6;

    Chunks::const_iterator findChunk(std::uint32_t key) const {
        return std::lower_bound(chunks_.begin(), chunks_.end(), key, [](const Chunks::value_type& c, std::uint32_t k) { return c.first < k; });
    }

    Chunks chunks_;
    std::size_t size_ = 0;
};

struct GraphSnapshot {
    SnapshotNodes nodes;
    NodeId display = invalidNodeId;
    NodeId imageDisplay = invalidNodeId;
    double fps = 24.0;
    // What the network looked like when this was taken, so the next snapshot can start from it and redo only the touched nodes.
    std::uint64_t topology = 0;
    std::uint64_t touchMark = 0;
    bool incremental = false;
    // Asset instances, whose contents change without a touch (a definition update); redone by every snapshot. A subnet's own edits are
    // logged as touches of the subnet node (Network::noteTouched), so it is redone only when touched. Shared while the same.
    std::shared_ptr<const std::vector<NodeId>> volatileNodes;
    // The root's animation layer table (shared with the network while it is unchanged); none in a subnet's snapshot.
    std::shared_ptr<const std::vector<AnimLayer>> animLayers;
    std::uint32_t activeAnimLayer = 0;
};

// @scriptable ignore=true
struct RestoreStats {
    size_t added = 0;
    size_t removed = 0;
    size_t rebuilt = 0;  // type, name or spare parameters changed: removed and created again
    size_t updated = 0;  // parameters or child graph changed in place
    size_t rewired = 0;
};

// A node copied out of a network (parameters, expressions, keyframes, spare parameters and a subnet's contents) for
// pasting into the same or another network. The inputs are kept as the names of the nodes they came from.
struct NodeClip {
    std::string type;
    std::string name;
    std::shared_ptr<const std::string> text;
    std::vector<std::string> inputNames;  // empty string for an unconnected input
    // The animation layers the node and its contents have animation on, as the copied-from document has them. pasteNodes finds each in
    // the receiving document (the same id and name, else the same name) or adds it there.
    std::vector<AnimLayer> animLayers;
};

NodeClip copyNode(const Network& net, NodeId id);
// Clips as text (a JSON document with format "jitnodes-nodes") for the system clipboard or a file. clipsFromText returns
// no clips for text that is not such a document (so arbitrary clipboard text is ignored) and throws std::runtime_error for
// one that is but is corrupt. Asset definitions are not included: pasting an instance of an asset the receiving side has not
// registered fails in pasteNodes.
std::string clipsToText(const std::vector<NodeClip>& clips);
std::vector<NodeClip> clipsFromText(const std::string& text);
// Adds copies with fresh ids and unique names (a clip's name when free). Inputs coming from another clip of the same call
// connect to its copy (and expressions that refer to it follow its new name); other inputs connect to the node of that
// name in net when there is one. Throws std::runtime_error for an unknown type or corrupt clip, leaving net unchanged.
std::vector<NodeId> pasteNodes(Network& net, const std::vector<NodeClip>& clips);
inline NodeId pasteNode(Network& net, const NodeClip& clip) { return pasteNodes(net, {clip}).front(); }

GraphSnapshot snapshotNetwork(const Network& net, const GraphSnapshot* previous = nullptr);
bool sameGraph(const GraphSnapshot& a, const GraphSnapshot& b);
// About how many bytes `snapshot` keeps in memory that `other` (null: nothing) does not hold too: the blocks, node states, wiring, subnet
// snapshots and geometry columns only it has. What an undo step costs is this for its "before" against its "after". Blocks both hold are not
// looked into, so it costs what differs. Data shared with a third snapshot or with another node is counted.
std::size_t unsharedBytes(const GraphSnapshot& snapshot, const GraphSnapshot* other = nullptr);
// Makes net match target, starting from `current` (a snapshot of net's present state; taken when null).
RestoreStats restoreSnapshot(Network& net, const GraphSnapshot& target, const GraphSnapshot* current = nullptr);

}  // namespace jitnodes
