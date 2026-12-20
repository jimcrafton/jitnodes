# Animation layers

A stack of named layers whose animation of a float parameter combines on top of the parameter's own animation, for any parameter of any
node. Code: `include/jitnodes/graph/animLayers.h` (the types and the arithmetic), `Network` (the table and evaluation), `Node` (a
parameter's animation per layer), `serialize.cpp` (files, snapshots, copy and paste). Tests: `tests/testMain.cpp`, the tests after
"Animation layers".

## Model

- **The table** belongs to the root network: `Network::animLayers()`, bottom first. A subnet's calls reach the root's, so every network
  of a document shares one table. Each row is an `AnimLayer`: a stable `id` (never reused in a document, never 0), a unique `name`, a
  `mode`, a `weight` (0..1, or `weightKeys` when it is keyed), `muted`, `solo` and `locked`.
- **The base** is a parameter's own value, keys or expression (what `setFloat`, `setKeyframes` and `setExpression` set). It is always
  there, below every layer, and is not a row of the table; id 0 names it where a layer id is expected.
- **A parameter's animation on a layer** is keys or an expression, like the base's: `Node::setLayerKeyframes(name, layer, keys)`,
  `setLayerExpression`, `layerKeyframes`, `layerExpression`, `clearLayerAnimation`, `animLayersOf(name)`. It lives in the parameter's
  out-of-line animation block, so a parameter without animation costs nothing. A layer without animation for a parameter does nothing to it.
  `clearAnimation` clears the base and every layer; `setKeyframes({})` and `setExpression("")` clear only the base.
- **The active layer** (`activeAnimLayer`, 0 for the base) is where an editor puts keys. It is saved with the root graph and kept in its
  undo snapshots (`GraphSnapshot::activeAnimLayer`), so an editor can make choosing it an undo step.

## Evaluation

`paramValue` (and the quiet evaluation paths and references read) takes the base, then for each layer of the table in order that applies
(not muted; when any layer is soloed, only the soloed ones) and on which the parameter has animation:
`value = combineAnimLayer(layer.mode, combine, value, layerValue(t), weight(t))`.

| Mode | Result at full weight | Weight |
|---|---|---|
| automatic | add, multiply or replace, by the parameter's combine | as that mode |
| replace | `layer` | linear mix |
| add / subtract | `below + layer` / `below - layer` | scales the layer value |
| multiply | `below * layer` | a power, `below * layer^w` (a layer value of 0 or below mixes linearly) |
| divide | `below / layer` | a power; a layer value of 0 holds `below` |
| min / max | `min(below, layer)` / `max(...)` | linear mix |
| screen / overlay | the colour blend modes, meant for 0..1 values | linear mix |

**Combine** (`Network::paramCombine`): a parameter's `combine:add|multiply|override` tag; without one a choice parameter is override and
anything else add. `sx` and `sy` of every object transform (`declareTransformParams`) are `combine:multiply`. An override (discrete)
parameter is replaced on every layer, whatever its mode, with the weight read as on (0.5 and above) or off.

**Time:** layer keys, a layer expression that reads time (directly or through references), and a keyed weight on a layer the parameter
uses all make the node depend on time. Expressions on layers are part of the node's references: renames, path rewrites and asset
parameter renames rewrite them as they rewrite the base's.

## Keying

`Network::layerValueFor(node, name, layer, wanted, t, value, why)` works out what to key on a layer so the parameter shows `wanted` at t:
the inverse of the layer's mode (`invertAnimLayer`) over `paramValueBelowLayer`. It refuses, with the reason, when the layer is muted or
another is soloed, when its weight is 0 (or off for a discrete parameter), when the mode cannot reach the value (multiply or divide over 0,
min above what is below, max below it, ...), and when a layer above it that applies animates the same parameter (the result would not be
the value set). For the base (layer 0) it gives `wanted` back when no layer above applies to the parameter. Locked layers are for the
caller to refuse; jitnodes does not stop a key there.

## Table edits

`addAnimLayer(name, mode)` (a free name: "Walk 2" for a second "Walk"), `removeAnimLayer` (also removes every parameter's animation on
it, in every network of the tree, and drops it as the active layer), `duplicateAnimLayer` (a layer directly above with the same row but
not soloed or locked, named "Walk copy", and a copy of every parameter's animation on it), `renameAnimLayer` (unique, not empty), `moveAnimLayer(id, index)`,
`setAnimLayerMode`, `setAnimLayerWeight`, `setAnimLayerWeightKeys`, `setAnimLayerMuted`, `setAnimLayerSolo`, `setAnimLayerLocked`,
`setAnimLayerColour` (0xRRGGBB an editor shows the layer in, 0 for none; changes no value), `setAnimLayers` (the whole table, as a load or an undo does). Each change replaces the table (it is never changed in place) and marks
dirty the nodes with animation on the layers it affects (all of them for solo and add), and the time caches are rebuilt.

## Files, undo, copy and paste

- **Files:** the root graph writes `animLayers: {active, layers: [{id, name, mode, weight, weightKeys, muted, solo, locked, colour}]}`, each
  field left out at its default, and a node writes `layered: {param: [{layer, keys} or {layer, expression}]}`. Both are left out when
  empty, so a graph without animation layers is written as before. A file without `animLayers` loads an empty table.
- **Undo:** `GraphSnapshot::animLayers` holds the root's table (shared while unchanged) and `activeAnimLayer` the active layer;
  `sameGraph` compares both and `restoreSnapshot` puts them back. A parameter's layered animation is part of the node's state, so it is snapshotted with the node.
- **Copy and paste:** `NodeClip::animLayers` holds the rows of the layers the node and its contents use, and `clipsToText` writes them.
  `pasteNodes` finds each in the receiving document: the same id with the same name, else the layer of that name, else a new layer with
  its mode, weight, weight keys and colour (not muted, soloed or locked); the pasted node's animation is moved to those ids. A failed paste puts the
  table back as it was.

## Python

`AnimLayer`, `AnimLayerMode` and `ParamCombine` are exported; the `Network` and `Node` methods above are forwarded in snake case
(`net.add_anim_layer('Walk')`, `node.set_layer_keyframes('tx', walk, keys)`, `ok, value, why = net.layer_value_for(node, 'tx', walk, 20.0,
t)`). `find_anim_layer`, `shared_anim_layers`, `remap_anim_layers` and `rewrite_expressions` are not bound.

## Limits

- An asset definition's contents may carry layered animation with the ids of the document it was made in; they combine only where the
  instance's document has layers with those ids.
- A layer id a parameter names that is not in the table is kept and ignored.
