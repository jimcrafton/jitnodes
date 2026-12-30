#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <vector>

#include "jitnodes/graph/node.h"

namespace jitnodes {

// How far one point is moved.
// @scriptable ignore=true
struct PointOffset {
    uint32_t point = 0;
    float dx = 0.0f;
    float dy = 0.0f;
};

// Moves points of its input by offsets kept per point index (docs/editNode.md), anchors and handles alike. Only moved points are stored; a
// point without an offset stays where the input has it.
// The offsets are poses. Without keys on the parameter `pose` one pose holds at all times; each key of `pose` holds one, and in between the
// points go from pose to pose with the key's ease. A key's value is the number of its pose, not a quantity, so its slopes mean something else
// than on other parameters: they are parts of the way to the next pose per second. The animation layers of `pose` are not read.
// @scriptable ignore=true
class EditNode : public Node {
public:
    using Offsets = std::vector<PointOffset>;   // by point

    // One pose and the key that holds it.
    // @scriptable ignore=true
    struct Pose {
        Keyframe key;
        GeometryHandle offsets;
    };

    static constexpr const char* poseParam = "pose";

    EditNode();

    GeometryHandle cook(CookContext& ctx, const std::vector<GeometryHandle>& inputs) override;
    bool dependsOnPlayhead() const override { return !keyframes(poseParam).empty(); }
    bool floatMinimum(const std::string& name, float& value) const override;
    bool floatMaximum(const std::string& name, float& value) const override;
    void save(NodeWriter& out) const override;
    void load(NodeReader& in) override;
    std::size_t ownStateBytes(const Node* other) const override;

    // The offsets at a time, before the weight.
    Offsets offsetsAt(double time) const;
    // Replaces the one pose that holds at all times; the keys go. `pointCount` is the input's: what the first edit was made on is kept until
    // clear() (see editedPointCount).
    void setOffsets(const Offsets& offsets, std::size_t pointCount);
    // Puts these offsets in the key at `time`, which keeps its ease, or in a new linear one.
    void keyOffsets(double time, const Offsets& offsets, std::size_t pointCount);
    // The poses with their keys in time order, or the single one of a node without keys, under a key at time 0. Empty without edits.
    std::vector<Pose> poses() const;
    // Drops every pose and key. The weight stays.
    void clear();
    bool edited() const { return editedPoints_ != 0; }

    // The pose a key value names; null for none. addPose stores one and returns the value for a key: a key made with setKeyframes, as pasting
    // does. A pose no key names is not saved, and goes at the next edit.
    GeometryHandle poseOf(float value) const;
    float addPose(GeometryHandle offsets);

    // The points of the input the edits were made on, 0 without edits, and of the input at the latest cook, 0 before it. When they differ the
    // offsets go to the points with the same index, which may be other points.
    std::size_t editedPointCount() const { return editedPoints_; }
    std::size_t inputPointCount() const { return inputPoints_; }
    bool countDiffers() const { return editedPoints_ != 0 && inputPoints_ != 0 && editedPoints_ != inputPoints_; }

    static Offsets readOffsets(const GeometryHandle& pose);
    static GeometryHandle writeOffsets(const Offsets& offsets);

private:
    int currentPose() const;
    void dropUnused();
    void noteCount(std::size_t pointCount);

    std::map<int, GeometryHandle> poses_;
    int nextPose_ = 1;
    std::size_t editedPoints_ = 0;
    std::size_t inputPoints_ = 0;
};

}  // namespace jitnodes
