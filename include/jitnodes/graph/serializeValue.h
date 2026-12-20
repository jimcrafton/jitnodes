#pragma once

#include <json5/json5.hpp>
#include <json5/json5_builder.hpp>

#include <vector>

#include "jitnodes/graph/assetDefinition.h"
#include "jitnodes/graph/network.h"

namespace jitnodes {

// A graph as a json5 value instead of text, for files that hold a graph beside other data (curvy's .curvy documents). Same content
// and same rules as saveNetwork / loadNetwork, which are these two functions plus the text step.
//
// saveNetworkValue builds the graph object in `b`'s document and returns it, ready to be stored as a member or array item of the
// caller's own value. The value belongs to the builder's document, so it lives as long as that document does.
// The value holds numbers whole: write the document with tidyJson5 (core/tidyJson.h), which keeps 9 significant digits as saveNetwork
// does. A parameter at its node type's default and an empty section are left out: the reader starts from the defaults.
// loadNetworkValue replaces the contents of `net` from a value read from a document; it throws std::runtime_error exactly as loadNetwork
// does, and leaves `net` untouched on failure. That costs a second build of the graph (into a scratch network first): with `checkFirst`
// false the graph is built once, straight into `net`, which a failure leaves part loaded. For a caller that has already loaded the same
// value once (into its own scratch network), or whose `net` is a scratch network itself.
json5::value saveNetworkValue(json5::builder& b, const Network& net, bool includeTime = true);
void loadNetworkValue(Network& net, const json5::value& graph, bool checkFirst = true);

// The promoted parameters of an asset definition: its "params" array, or for an older file the names and defaults of "promote".
std::vector<AssetParam> readAssetParams(const json5::value& def);
json5::value writeAssetParams(json5::builder& b, const std::vector<AssetParam>& params);

}  // namespace jitnodes
