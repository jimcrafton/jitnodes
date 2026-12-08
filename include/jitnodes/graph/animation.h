#pragma once

#include <cstddef>
#include <vector>

namespace jitnodes {

// @scriptable
enum class KeyInterp { constant, linear, smooth, bezier };

// Where a key's bezier slopes come from: free keeps the stored ones; automatic works them out from the neighbouring keys (flat at
// the first and last key and wherever the value turns back, and never steep enough to overshoot).
// @scriptable
enum class KeyTangent { free, automatic };

// The interpolation mode of a key applies to the segment that starts at that key. A bezier segment from a to b is shaped by a's
// out handle and b's in handle (b's own interp does not matter for it). A handle is a slope, in value per second, and an influence:
// how far the handle reaches, as a fraction (0..1) of that segment's duration. Fractions keep a curve's shape when keys are retimed
// and keep it a function of time.
// @scriptable
struct Keyframe {
    double time = 0.0;
    float value = 0.0f;
    KeyInterp interp = KeyInterp::linear;
    KeyTangent tangent = KeyTangent::free;
    float inSlope = 0.0f;
    float inInfluence = 1.0f / 3.0f;
    float outSlope = 0.0f;
    float outInfluence = 1.0f / 3.0f;
};

// The slopes a key's handles have: the stored ones, or the worked-out ones for an automatic key.
// @scriptable
struct KeySlopes {
    float inSlope = 0.0f;
    float outSlope = 0.0f;
};

void sortKeyframes(std::vector<Keyframe>& keys);

// Holds the first/last value outside the keyed range. keys must be sorted by time.
float evaluateKeyframes(const std::vector<Keyframe>& keys, double time);

// keys must be sorted by time; index must be in range.
KeySlopes keySlopes(const std::vector<Keyframe>& keys, std::size_t index);

// Makes the segment that starts at keys[index] a bezier one with the shape it has now (exactly for linear and smooth; a step
// becomes an ease in and out), setting keys[index]'s out handle and the next key's in handle. Both keys become free, with an
// automatic key's slopes kept. The last key only has its interp set. keys must be sorted by time.
void makeBezier(std::vector<Keyframe>& keys, std::size_t index);

// Eases into keys[index] (easeIn: the segment before it) and / or out of it (easeOut: the segment after it): each eased segment
// becomes bezier (keeping its other end as it was), and the eased handle goes flat with the given influence (clamped to 0..1).
// keys must be sorted by time.
void easeKey(std::vector<Keyframe>& keys, std::size_t index, bool easeIn, bool easeOut, float influence);

}  // namespace jitnodes
