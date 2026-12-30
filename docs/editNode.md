# The edit node

`edit` moves single points of its input: the node an editor puts behind a shape when a point of it is dragged by hand. The input stays what
it is (a rect keeps its width), and the offsets ride on top of whatever it makes.

- **Offsets** are kept per point index, anchors and handles alike, and only for points that were moved. They are added to the input's `x` and
  `y`, times `weight` (0 to 1, keyable).
- **Poses.** Without keys the node has one pose, which holds at all times. With keys on the parameter `pose`, each key holds a pose; between
  two keys every point goes from the one to the other with the first key's ease, and before the first and after the last key the pose is held.
  A point a pose says nothing about is at rest in it.
- **`pose` holds numbers of poses, not quantities.** Poses never change once made and keep their number, so moving, copying and deleting keys
  works on the plain keyframes of the parameter. Two things differ from other parameters:
  - slopes of bezier keys are parts of the way to the next pose per second. Code that works them out from values (`makeBezier`, `easeKey`)
    must first put 0, 1, 2, ... in the keys' values, and the pose numbers back afterwards;
  - its animation layers are not read.
- **The point count** of the input at the first edit is kept (`editedPointCount`) until `clear()`. When the input has another count,
  `countDiffers()` is true after a cook, and offsets go only to the indices that exist.
- **Saving.** Fields of its own: `points` (the count), `poses` (the numbers) and a geometry `pose<n>` for each: `x` and `y` are the offsets, the
  int point attribute `point` the index. A pose no key names is not written. Snapshots, clones and copies share the poses by handle.

C++: `EditNode` in `jitnodes/graph/editNode.h` (`offsetsAt`, `setOffsets`, `keyOffsets`, `poses`, `clear`).
