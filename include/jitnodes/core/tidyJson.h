#pragma once

#include <string>

#include <json5/json5.hpp>

namespace jitnodes {

// `v` as JSON5 text laid out to be short and still read and diffed by people (docs/architecture.md, "File layout"):
// - an object or array goes on one line when that line fits in `width` columns from where it starts;
// - a node's record (an object with a string "type" and no "graph", "geometries" or written geometry anywhere inside) always goes on
//   one line;
// - an array of plain values (numbers, strings, booleans, null) that does not fit is packed, as many values to a line as fit;
// - everything else puts one member or element on each line, indented two spaces a level.
// Keys are unquoted when they are identifiers. Numbers are written as json5's own writer writes them at 9 significant digits, so the
// text reads back with json5::from_string to the same values. Ends with a newline when `trailingNewline`.
std::string tidyJson5(const json5::value& v, int width = 120, bool trailingNewline = true);

}  // namespace jitnodes
