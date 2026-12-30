# Instances of a subnet

An `InstanceNode` (type `instance`, `graph/instanceNode.h`) cooks to what another subnet of the same document makes. That subnet is its
**definition**. An asset, by comparison, is text in the `NodeRegistry` that the whole process shares, and its instances change only when
`updateAssetInstances` is called; an instance follows its definition as it is edited, and the definition is saved, copied and undone with the
document because it is part of it.

```cpp
NodeId star = net.addNode("subnet0", "star");   // the definition: wire it to nothing when only instances should draw it
NodeId one = net.addNode("instance", "one");
net.node(one).setString("source", "/star");     // a node path, from the instance or absolute
```

- `source` follows renames as any node path does. Empty or naming no subnet, the instance makes empty geometry. An instance inside its own
  definition throws when it cooks.
- The instance holds a copy of the definition as its child network. When it cooks it brings the copy in line with the definition's snapshot,
  so only nodes that changed are redone. The copy is not saved and undo does not keep it: a snapshot of an instance is its name, wiring and
  parameters.
- The copied nodes have the uids of the originals. A shape key made in an instance is the instance's own uids followed by the definition's, so
  whoever shows the geometry finds both.
- The definition's own object transform is not used. Expressions inside the copy that point into the definition read the copy. A relative
  expression that points out of the definition is resolved from the instance.

## Exposed parameters

The tag `expose:<name>=<param>` on a node in the definition exposes that parameter as `<name>` (`exposeTag`, `parseExposeTag`). An instance with
a spare float or spare string `<name>` gives the parameter its own value: the value is written onto the copied node when the instance cooks.

- A spare float can hold an expression, so one that should follow the definition reads its parameter: `ch("/star/circle1/radius")`.
- A string has no expressions. `followString(name, text)` makes the spare string follow: it holds the definition's text for whoever shows it,
  and is not written onto the copy. Setting it to another text ends that. What follows is saved with the node.

Tests: `instance*` in `tests/testMain.cpp`.
