# Indexed primitives: points that several primitives share

A primitive normally owns a run of consecutive points: `start` and `count` are places in the point arrays. An **indexed** primitive
(`Primitive::indexed`) names its points instead: `start` and `count` are then places in the geometry's **vertex list**, one `uint32_t` point
index per entry, and any number of primitives can name the same point. Moving that point moves all of them.

```cpp
Geometry g;
g.resizePoints(4);                                                          // a square
g.addIndexedPrimitive(PrimKind::triangles, {0, 1, 2, 0, 2, 3});             // one primitive, two triangles, the diagonal shared
g.addIndexedPrimitive(PrimKind::polyline, {0, 2});                          // a line along it, on the same two points
for (const Primitive& p : g.primitives()) {
    for (const uint32_t i : g.primPoints(p)) use(g.x()[i], g.y()[i]);       // the same loop for both forms
}
```

Geometry without an indexed primitive has no vertex list (`hasVertices()` is false) and is what it was before they existed.

## Kinds
| Kind | Points | Indexed |
|---|---|---|
| `polyline` | any number (1 or more) | may be |
| `cubic` | 3n + 1, or 3n when closed | may be |
| `triangles` | 3 per triangle | always |
| `coons` | 12 per Coons patch, in the order of PDF's type 6 shadings: round the edge from a corner, corner, two handles, corner, ... | always |
| `tensor` | 16 per tensor-product patch, type 7's order: the same 12, then the four inner points | always |

`cellPoints(kind)` is the 3, 12 or 16, and 0 for the first two. One primitive holds any number of triangles or patches: a whole mesh is one
primitive with one set of primitive attributes. Colours and other values belong to points; there are no attributes per vertex list entry.

## Reading and making them
- `pointIndex(prim, i)` and `primPoints(prim)` (a range with `size()`, `[]`, `front()`, `back()`) give point indices for both forms. Code that
  reads points goes through them. `count` is the number of points in both forms; **`start` is not a point index in an indexed primitive**.
- `addIndexedPrimitive(kind, points, closed)` adds the indices and the primitive. Readers and nodes that have a whole list call
  `setVertices(list)` and then `addPrimitive` with `indexed` set.
- `primitiveProblem(prim)` says why a primitive does not fit the geometry (an index out of range, a count its kind cannot have, a mesh kind
  that is not indexed). Both adding functions throw `std::runtime_error` with it, so a node that copies an indexed primitive without its
  vertex list fails with an error and does not make bad geometry. Primitives that are not indexed are not checked, as before.

## What the core does with them
- `append` and `concat` offset the indices by the points, and the starts by the vertex lists, of the parts before.
- Copies and graph snapshots share the vertex list by handle (`verticesHandle()`) until one of them changes it. `sameGeometry` compares it,
  and `memoryBytes` and `unsharedBytes` count it.
- `resizePoints` refuses to cut off a point an indexed primitive names. `removePoints` (`topology.h`, which `blast` uses) renumbers the list.
  A mesh loses each triangle or patch that names a removed point, an indexed curve each segment (it can fall into several primitives, which
  keep its attributes), a polyline the point; a primitive with nothing left goes. `blast` on primitives keeps a point while a primitive
  that stays names it.
- `copyToPoints` and `extractPrimitives` keep points shared. `flattenCurves` turns an indexed curve into a polyline with points of its own.
- `.jngeo` stores them from version 1.2 ([geometryFiles.md](geometryFiles.md)). Graph JSON has `"vertices": [point indices]` beside `"prims"`,
  and an indexed primitive's entry there has a fifth number, 1: `[start, count, closed, kind, 1]`.

## Nodes

A node does one of three things with indexed primitives, and `indexedAudit()` in `tests/testMain.cpp` says which for every node type (a type that
is not in it fails a test):

- It keeps them: nodes that move points or write attributes (`transform`, `wrangle`, `noise`, `copyToPoints`, `merge`, `blast`, `sort` ...). A shared
  point moves once. `smooth` moves it to the mean of where its paths would put it, and `peak` along the sum of their normals.
- It reads lines and curves through their points and makes new ones with points of their own: `resample`, `subdivide`, `offset`, `bevel`, `join`,
  `ribbon`, `curveSample`, `scatter`, `grow`, `pathMotion`, `calligraphy`, `strokeClean`.
- It refuses meshes: the nodes of the second group, `smooth`, `springs`, the path of `strokeScatter`, and `peak` unless the points have `nx` and `ny`.
  The error ends in "does not take meshes (triangles or patches), only lines and curves".

Cells marked in the primitive string attribute `paint.mesh` are a shape's paint, not a part of its outline. `resample`, `subdivide`, `curveSample`, `ribbon`,
`scatter`, `strokeClean`, `calligraphy` and the path of `strokeScatter` leave those out (`withoutPaintMeshes`) and work on the rest.

`meshGrid` makes `rows` by `columns` (1 to 64) Coons patches with shared corners and handles over the box `x`, `y`, `width`, `height`. `colors` is
"<columns>x<rows> r g b a; ...", row by row, blended to the corners there are, as the point attributes `Cd.x`, `Cd.y`, `Cd.z` and `alpha`.

For a new node, `topology.h` has `refuseMeshes(geo, name)`, `hasMeshes(geo)` and `withOwnPoints(geo, name)`. Read points through `primPoints`, never
from `start`.
