#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "jitnodes/graph/animation.h"

namespace jitnodes {

// Animation layers (docs/animLayers.md): named layers whose animation of a parameter combines on top of the parameter's own value, keys or
// expression (the base). The table belongs to the root network; each parameter keeps its own animation per layer.

// How a layer combines with what is below it. Every mode is mix(below, below op layer, weight), except that Multiply and Divide use the
// weight as a power. automatic picks by the parameter (ParamCombine).
// @scriptable
enum class AnimLayerMode { automatic, replace, add, subtract, multiply, divide, min, max, screen, overlay };

// How a parameter combines on an automatic layer, from its "combine:" tag: add for numbers, multiply for scale-like ones, override for
// discrete ones (choices, switches), which are replaced on every layer with the weight read as on or off.
// @scriptable
enum class ParamCombine { add, multiply, override };

// One row of the layer table. The id is never reused within a document; 0 is the base, which is not a row.
// @scriptable
struct AnimLayer {
    std::uint32_t id = 0;
    std::string name;
    AnimLayerMode mode = AnimLayerMode::automatic;
    float weight = 1.0f;
    std::vector<Keyframe> weightKeys;   // when not empty the weight is keyed and `weight` is not used
    bool muted = false;
    bool solo = false;
    bool locked = false;   // takes no keys (the keying code checks it)
    std::uint32_t colour = 0;   // 0xRRGGBB an editor shows the layer in; 0 when none was given
};

bool sameAnimLayer(const AnimLayer& a, const AnimLayer& b);

const char* animLayerModeName(AnimLayerMode mode);
std::optional<AnimLayerMode> animLayerModeFromName(const std::string& name);
std::optional<ParamCombine> paramCombineFromName(const std::string& name);

// The layer's weight at `time`, kept within 0..1.
float animLayerWeightAt(const AnimLayer& layer, double time);

// The mode a layer works in for a parameter that combines as `combine`: automatic follows the parameter, and a discrete one is always
// replaced.
AnimLayerMode effectiveAnimLayerMode(AnimLayerMode mode, ParamCombine combine);

// What a layer whose value is `layer` makes of `below` at weight `weight` (0..1).
float combineAnimLayer(AnimLayerMode mode, ParamCombine combine, float below, float layer, float weight);

// The layer value that makes combineAnimLayer give `wanted`; false, with the reason, when none does (the weight is 0, Multiply over 0,
// Min above what is below, ...).
bool invertAnimLayer(AnimLayerMode mode, ParamCombine combine, float below, float wanted, float weight, float& value, std::string& why);

}  // namespace jitnodes
