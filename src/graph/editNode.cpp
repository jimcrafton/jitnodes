#include "jitnodes/graph/editNode.h"

#include <algorithm>
#include <cmath>
#include <set>
#include <sstream>
#include <string>

#include "jitnodes/graph/network.h"

namespace jitnodes {

namespace {

constexpr const char* kIndex = "point";
constexpr double kSameTime = 1e-6;

int poseNumber(float value) { return static_cast<int>(std::lround(value)); }

std::string poseField(int number) { return "pose" + std::to_string(number); }

// Both by point; a point only one of them has is at rest in the other.
EditNode::Offsets blend(const EditNode::Offsets& a, const EditNode::Offsets& b, float t) {
    EditNode::Offsets out;
    out.reserve(std::max(a.size(), b.size()));
    std::size_t i = 0, j = 0;
    while (i < a.size() || j < b.size()) {
        const bool fromA = j == b.size() || (i < a.size() && a[i].point <= b[j].point);
        const bool fromB = i == a.size() || (j < b.size() && b[j].point <= a[i].point);
        PointOffset one;
        one.point = fromA ? a[i].point : b[j].point;
        const PointOffset from = fromA ? a[i++] : PointOffset();
        const PointOffset to = fromB ? b[j++] : PointOffset();
        one.dx = from.dx + (to.dx - from.dx) * t;
        one.dy = from.dy + (to.dy - from.dy) * t;
        out.push_back(one);
    }
    return out;
}

}  // namespace

EditNode::EditNode() : Node("edit", 1) {
    declareFloat("weight", 1.0f);
    declareFloat(poseParam, 0.0f);
    tagParam(poseParam, "kind:pose");
}

bool EditNode::floatMinimum(const std::string& name, float& value) const {
    if (name != "weight") {
        return false;
    }
    value = 0.0f;
    return true;
}

bool EditNode::floatMaximum(const std::string& name, float& value) const {
    if (name != "weight") {
        return false;
    }
    value = 1.0f;
    return true;
}

GeometryHandle EditNode::writeOffsets(const Offsets& offsets) {
    Offsets kept;
    for (const PointOffset& one : offsets) {
        if (one.dx != 0.0f || one.dy != 0.0f) {
            kept.push_back(one);
        }
    }
    std::stable_sort(kept.begin(), kept.end(), [](const PointOffset& a, const PointOffset& b) { return a.point < b.point; });
    auto pose = std::make_shared<Geometry>();
    pose->resizePoints(kept.size());
    int32_t* index = pose->attrib(AttribClass::point, kIndex, AttribType::int32).ints().data();
    float* x = pose->x();
    float* y = pose->y();
    for (std::size_t i = 0; i < kept.size(); ++i) {
        index[i] = static_cast<int32_t>(kept[i].point);
        x[i] = kept[i].dx;
        y[i] = kept[i].dy;
    }
    return pose;
}

EditNode::Offsets EditNode::readOffsets(const GeometryHandle& pose) {
    Offsets out;
    const AttribArray* index = pose ? pose->findAttrib(AttribClass::point, kIndex) : nullptr;
    if (index == nullptr || index->type() != AttribType::int32) {
        return out;
    }
    const int32_t* at = index->ints().data();
    const float* x = pose->x();
    const float* y = pose->y();
    out.reserve(pose->pointCount());
    for (std::size_t i = 0; i < pose->pointCount(); ++i) {
        if (at[i] >= 0) {
            out.push_back({static_cast<uint32_t>(at[i]), x[i], y[i]});
        }
    }
    return out;
}

GeometryHandle EditNode::poseOf(float value) const {
    const auto found = poses_.find(poseNumber(value));
    return found == poses_.end() ? nullptr : found->second;
}

float EditNode::addPose(GeometryHandle offsets) {
    const int number = nextPose_++;
    poses_[number] = offsets ? std::move(offsets) : writeOffsets({});
    cookedStateChanged();
    return static_cast<float>(number);
}

int EditNode::currentPose() const { return poseNumber(expression(poseParam).empty() ? baseFloat(poseParam) : getFloat(poseParam)); }

EditNode::Offsets EditNode::offsetsAt(double time) const {
    std::vector<Keyframe> keys = keyframes(poseParam);
    if (keys.empty()) {
        return readOffsets(poseOf(static_cast<float>(currentPose())));
    }
    if (time <= keys.front().time) {
        return readOffsets(poseOf(keys.front().value));
    }
    if (time >= keys.back().time) {
        return readOffsets(poseOf(keys.back().value));
    }
    const auto next = std::upper_bound(keys.begin(), keys.end(), time, [](double at, const Keyframe& key) { return at < key.time; });
    const std::size_t index = static_cast<std::size_t>(next - keys.begin()) - 1;
    const Offsets from = readOffsets(poseOf(keys[index].value));
    const Offsets to = readOffsets(poseOf(keys[index + 1].value));
    for (std::size_t i = 0; i < keys.size(); ++i) {
        keys[i].value = static_cast<float>(i);
    }
    return blend(from, to, evaluateKeyframes(keys, time) - static_cast<float>(index));
}

GeometryHandle EditNode::cook(CookContext& ctx, const std::vector<GeometryHandle>& inputs) {
    const GeometryHandle& input = inputs.front();
    const std::size_t count = input->pointCount();
    inputPoints_ = count;
    const float weight = std::clamp(getFloat("weight"), 0.0f, 1.0f);
    const Offsets offsets = weight > 0.0f ? offsetsAt(ctx.time) : Offsets();
    if (offsets.empty()) {
        return input;
    }
    auto out = std::make_shared<Geometry>(*input);
    float* x = out->x();
    float* y = out->y();
    for (const PointOffset& one : offsets) {
        if (one.point < count) {
            x[one.point] += one.dx * weight;
            y[one.point] += one.dy * weight;
        }
    }
    return out;
}

void EditNode::noteCount(std::size_t pointCount) {
    if (editedPoints_ == 0) {
        editedPoints_ = pointCount;
    }
}

void EditNode::dropUnused() {
    std::set<int> used;
    for (const Pose& pose : poses()) {
        used.insert(poseNumber(pose.key.value));
    }
    for (auto at = poses_.begin(); at != poses_.end();) {
        at = used.count(at->first) != 0 ? std::next(at) : poses_.erase(at);
    }
}

void EditNode::setOffsets(const Offsets& offsets, std::size_t pointCount) {
    noteCount(pointCount);
    const float value = addPose(writeOffsets(offsets));
    if (isAnimated(poseParam)) {
        clearAnimation(poseParam);
    }
    setFloat(poseParam, value);
    dropUnused();
}

void EditNode::keyOffsets(double time, const Offsets& offsets, std::size_t pointCount) {
    noteCount(pointCount);
    const float value = addPose(writeOffsets(offsets));
    std::vector<Keyframe> keys = keyframes(poseParam);
    const auto found = std::find_if(keys.begin(), keys.end(), [time](const Keyframe& key) { return std::abs(key.time - time) < kSameTime; });
    if (found != keys.end()) {
        found->value = value;
    } else {
        Keyframe key;
        key.time = time;
        key.value = value;
        keys.push_back(key);
    }
    setKeyframes(poseParam, std::move(keys));
    dropUnused();
}

std::vector<EditNode::Pose> EditNode::poses() const {
    std::vector<Pose> out;
    for (const Keyframe& key : keyframes(poseParam)) {
        out.push_back({key, poseOf(key.value)});
    }
    if (out.empty()) {
        Keyframe key;
        key.value = static_cast<float>(currentPose());
        if (GeometryHandle pose = poseOf(key.value)) {
            out.push_back({key, std::move(pose)});
        }
    }
    return out;
}

void EditNode::clear() {
    if (isAnimated(poseParam)) {
        clearAnimation(poseParam);
    }
    setFloat(poseParam, 0.0f);
    poses_.clear();
    editedPoints_ = 0;
    cookedStateChanged();
}

void EditNode::save(NodeWriter& out) const {
    Node::save(out);
    if (editedPoints_ != 0) {
        out.number("points", static_cast<double>(editedPoints_));
    }
    std::map<int, GeometryHandle> used;
    for (const Pose& pose : poses()) {
        if (pose.offsets) {
            used[poseNumber(pose.key.value)] = pose.offsets;
        }
    }
    if (used.empty()) {
        return;
    }
    std::string numbers;
    for (const auto& [number, pose] : used) {
        numbers += (numbers.empty() ? "" : " ") + std::to_string(number);
        out.geometry(poseField(number), pose);
    }
    out.text("poses", numbers);
}

void EditNode::load(NodeReader& in) {
    Node::load(in);
    double points = 0.0;
    in.number("points", points);
    editedPoints_ = points > 0.0 ? static_cast<std::size_t>(points) : 0;
    poses_.clear();
    std::string numbers;
    in.text("poses", numbers);
    std::istringstream list(numbers);
    int number = 0;
    while (list >> number) {
        GeometryHandle pose;
        if (number > 0 && in.geometry(poseField(number), pose) && pose) {
            poses_[number] = pose;
            nextPose_ = std::max(nextPose_, number + 1);
        }
    }
}

std::size_t EditNode::ownStateBytes(const Node* other) const {
    std::size_t bytes = 0;
    const auto* theirs = dynamic_cast<const EditNode*>(other);
    for (const auto& [number, pose] : poses_) {
        const auto same = theirs != nullptr ? theirs->poses_.find(number) : poses_.end();
        const bool shared = theirs != nullptr && same != theirs->poses_.end() && same->second == pose;
        bytes += sizeof(GeometryHandle) + (shared ? 0 : pose->memoryBytes());
    }
    return bytes;
}

void registerEditNode() {
    NodeRegistry::instance().registerType("edit", [] { return std::make_unique<EditNode>(); },
                                          "Move single points, still or as poses keyed over time");
}

}  // namespace jitnodes
