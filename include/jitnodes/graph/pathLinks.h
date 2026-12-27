#pragma once

#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "jitnodes/graph/node.h"
#include "jitnodes/graph/paramPath.h"

namespace jitnodes {

class Network;

// What keeps parameter paths pointing at the same node when an edit moves nodes between networks (a group, an ungroup, a move
// into another subnet, a paste): record the links before, say where each moved node went, relink after (docs/architecture.md,
// "Parameter paths").

// A node named by its names from the root network down: {"Layer1", "G", "circle1"}.
using NodeChain = std::vector<std::string>;

NodeChain nodeChain(const Network& net, NodeId id);
// The node a chain names, from the root network `root`; a null network when there is none.
std::pair<Network*, NodeId> findChain(Network& root, const NodeChain& chain);
// The node a path leads to from the node `reader` names, worked out from the names alone (nothing is looked up); nullopt when it climbs
// above the root.
std::optional<NodeChain> pathChain(const NodeChain& reader, const ParamPath& path);
// The path from `reader` to `target`: absolute (`/A/B/target`) or relative with as few `..` as can be, a node path when `param` is empty.
// A relative parameter path to the reader itself is the bare parameter.
ParamPath pathBetween(const NodeChain& reader, const NodeChain& target, const std::string& param, bool absolute);

// One path in one expression: the `index`th path of the reader's expressions, counted in the order Node::forEachExpression visits them
// and pathSpansIn finds them.
struct PathLink {
    NodeChain reader;
    size_t index = 0;
    NodeChain target;
    std::string param;     // empty for a node path (the world functions)
    bool absolute = false;
    std::string text;      // the path as written
};

// The links of node `id` of `net` and of every node inside it, the node taken to be at `as` (where a pasted node was copied from).
std::vector<PathLink> pathLinksOf(const Network& net, NodeId id, const NodeChain& as);
// Every link of the document whose root network is `root`; one that leads nowhere has no target.
std::vector<PathLink> allPathLinks(const Network& root);

// Where moved nodes went: an old chain to its new one. A node inside a moved one moves with it.
using ChainMoves = std::map<NodeChain, NodeChain>;
NodeChain movedChain(const NodeChain& chain, const ChainMoves& moves);

struct Relinked {
    std::vector<std::string> changed;   // "circle1: ../../B/xb/tx -> ../../../B/xb/tx", for the log
    std::vector<std::string> lost;      // "circle1 reads ../G/tx, which is gone": nothing was changed when any is
};
// After the edit: rewrites each link whose path no longer leads to its target's new place, keeping absolute paths absolute and relative
// ones relative. A link whose target cannot be found any more is lost; when any is, nothing is rewritten. A link that led nowhere before
// (no target) or whose reader is gone is left alone.
Relinked relinkPaths(Network& root, const std::vector<PathLink>& links, const ChainMoves& moves);

// Rewrites the `name.param` and `parent.param` references of node `id` whose name is in `names` ("parent" for parent.) into the same
// parameter as a path (`ch("../name/param")`, `ch("../param")`), so relinkPaths can follow them. Returns how many it rewrote.
size_t referencesToPaths(Network& net, NodeId id, const std::vector<std::string>& names);

}  // namespace jitnodes
