#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

namespace jitnodes {

// A parameter named by a relative path, as an expression reads it with `ch("../circle2/radius")` (docs/architecture.md, "Parameter
// paths"). From the node that holds the expression, each leading `..` steps up to the subnet that holds the network the path is in;
// each name after them steps down into the network of the node it stands on; the last part names the parameter. `radius` alone is
// the node's own parameter, `../radius` its subnet's, `../circle2/radius` a sibling's.
struct ParamPath {
    int up = 0;
    std::vector<std::string> nodes;
    std::string param;
};

// nullopt when `text` is not a path: an empty part, a `.`, a `..` after a name, a name that is not an identifier, or names without a `..`
// before them.
std::optional<ParamPath> parseParamPath(const std::string& text);
std::string paramPathText(const ParamPath& path);

// An expression symbol that is a path (the parser makes one of every `ch("...")` that has a `/`).
inline bool isPathSymbol(const std::string& symbol) { return symbol.find('/') != std::string::npos; }

// What a path adds to its node's referencedNodes(): "" for the node's own parameter, "parent" or a sibling's name inside the node's
// network, and for a path that leaves the network the same with one "../" in front per network it leaves.
std::string pathReference(const ParamPath& path);

// Where the text of each `ch("...")` literal in an expression starts and ends (the quotes left out).
struct PathSpan {
    size_t begin = 0;
    size_t end = 0;
};
std::vector<PathSpan> pathSpansIn(const std::string& expression);

}  // namespace jitnodes
