#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

namespace jitnodes {

// A parameter named by a path, as an expression reads it with `ch("../circle2/radius")` (docs/architecture.md, "Parameter paths").
// Relative: from the node that holds the expression, each leading `..` steps up to the subnet that holds the network the path is in;
// each name after them steps down into the network of the node it stands on; the last part names the parameter. `radius` alone is
// the node's own parameter, `../radius` its subnet's, `../circle2/radius` a sibling's. Absolute (`absolute`, the text starts with `/`):
// the names step down from the root network, `/Layer1/G/circle1/radius`.
// A node path (what worldx() and the other page-position functions take) names a node, not a parameter: `param` is empty and the
// last name is the node's, `../circle2` or `/Layer1/G`.
struct ParamPath {
    bool absolute = false;
    int up = 0;
    std::vector<std::string> nodes;
    std::string param;
};

// nullopt when `text` is not a path: an empty part, a `.`, a `..` after a name or in an absolute path, a name that is not an identifier,
// names without a `..` before them in a relative path, or an absolute path without a node.
std::optional<ParamPath> parseParamPath(const std::string& text);
// The same for a node path: its last part is a node's name. nullopt also for a relative path without a `..` (`circle2`).
std::optional<ParamPath> parseNodePath(const std::string& text);
// The text of either kind (a node path when `param` is empty).
std::string paramPathText(const ParamPath& path);

// The page-position functions: what a node's place on the page is, through its own transform (a `transform` node or an object
// transform) and those of the subnets around it. `worldx` and `worldy` are where the origin goes, `worldrot` the sum of the rotations,
// `worldscale` the square root of the matrix's area scale.
enum class WorldValue { x, y, rot, scale };
// The function's name for each, and the other way round (false for another name).
const char* worldFunctionName(WorldValue value);
bool worldFunction(const std::string& name, WorldValue& value);
// The expression symbol of `worldx("path")`: "worldx:" and the path's text. A world symbol always holds a '/' (a node path has a `..` or
// starts with '/'), so isPathSymbol is true for it.
std::string worldSymbol(WorldValue value, const ParamPath& path);
// Splits a symbol made by worldSymbol; false for any other symbol.
bool parseWorldSymbol(const std::string& symbol, WorldValue& value, ParamPath& path);

// An expression symbol that is a path (the parser makes one of every `ch("...")` that has a `/`, and of every world function).
inline bool isPathSymbol(const std::string& symbol) { return symbol.find('/') != std::string::npos; }

// What a path adds to its node's referencedNodes(): "" for the node's own parameter, "parent" or a sibling's name inside the node's
// network, and for a path that leaves the network the same with one "../" in front per network it leaves. `depth` is how many subnets
// hold the reading node's network (0 in the root network): an absolute path reads as the relative one that climbs to the root.
std::string pathReference(const ParamPath& path, int depth);

// The function a node path parameter's text stands in where expressions are gone through (Node::forEachExpression). No expression can call it.
inline constexpr const char* nodePathFunction = "nodepath";

// Where the text of each path literal in an expression starts and ends (the quotes left out): `ch("...")` holds a parameter path,
// `worldx("...")`, the other world functions and nodePathFunction a node path (`node`).
struct PathSpan {
    size_t begin = 0;
    size_t end = 0;
    bool node = false;
};
std::vector<PathSpan> pathSpansIn(const std::string& expression);
// The path a span holds, parsed as its kind.
std::optional<ParamPath> pathOfSpan(const std::string& expression, const PathSpan& span);

}  // namespace jitnodes
