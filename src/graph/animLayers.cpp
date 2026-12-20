#include "jitnodes/graph/animLayers.h"

#include <algorithm>
#include <cmath>

namespace jitnodes {

namespace {

struct ModeName {
    AnimLayerMode mode;
    const char* name;
};

const ModeName modeNames[] = {
    {AnimLayerMode::automatic, "auto"}, {AnimLayerMode::replace, "replace"},   {AnimLayerMode::add, "add"},
    {AnimLayerMode::subtract, "subtract"}, {AnimLayerMode::multiply, "multiply"}, {AnimLayerMode::divide, "divide"},
    {AnimLayerMode::min, "min"},          {AnimLayerMode::max, "max"},           {AnimLayerMode::screen, "screen"},
    {AnimLayerMode::overlay, "overlay"},
};

float mix(float a, float b, float w) { return a + (b - a) * w; }

float screen(float below, float layer) { return 1.0f - (1.0f - below) * (1.0f - layer); }

float overlay(float below, float layer) {
    if (below < 0.5f) {
        return 2.0f * below * layer;
    }
    return 1.0f - 2.0f * (1.0f - below) * (1.0f - layer);
}

bool refuse(std::string& why, const char* reason) {
    why = reason;
    return false;
}

}  // namespace

bool sameAnimLayer(const AnimLayer& a, const AnimLayer& b) {
    if (a.id != b.id || a.name != b.name || a.mode != b.mode || a.weight != b.weight || a.muted != b.muted || a.solo != b.solo ||
        a.locked != b.locked || a.colour != b.colour || a.weightKeys.size() != b.weightKeys.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.weightKeys.size(); ++i) {
        const Keyframe& k = a.weightKeys[i];
        const Keyframe& l = b.weightKeys[i];
        if (k.time != l.time || k.value != l.value || k.interp != l.interp || k.tangent != l.tangent || k.inSlope != l.inSlope ||
            k.outSlope != l.outSlope || k.inInfluence != l.inInfluence || k.outInfluence != l.outInfluence) {
            return false;
        }
    }
    return true;
}

const char* animLayerModeName(AnimLayerMode mode) {
    for (const ModeName& entry : modeNames) {
        if (entry.mode == mode) {
            return entry.name;
        }
    }
    return "auto";
}

std::optional<AnimLayerMode> animLayerModeFromName(const std::string& name) {
    for (const ModeName& entry : modeNames) {
        if (name == entry.name) {
            return entry.mode;
        }
    }
    return std::nullopt;
}

std::optional<ParamCombine> paramCombineFromName(const std::string& name) {
    if (name == "add") {
        return ParamCombine::add;
    }
    if (name == "multiply") {
        return ParamCombine::multiply;
    }
    if (name == "override") {
        return ParamCombine::override;
    }
    return std::nullopt;
}

float animLayerWeightAt(const AnimLayer& layer, double time) {
    const float weight = layer.weightKeys.empty() ? layer.weight : evaluateKeyframes(layer.weightKeys, time);
    return std::clamp(weight, 0.0f, 1.0f);
}

AnimLayerMode effectiveAnimLayerMode(AnimLayerMode mode, ParamCombine combine) {
    if (combine == ParamCombine::override) {
        return AnimLayerMode::replace;
    }
    if (mode != AnimLayerMode::automatic) {
        return mode;
    }
    return combine == ParamCombine::multiply ? AnimLayerMode::multiply : AnimLayerMode::add;
}

float combineAnimLayer(AnimLayerMode mode, ParamCombine combine, float below, float layer, float weight) {
    const float w = std::clamp(weight, 0.0f, 1.0f);
    if (combine == ParamCombine::override) {
        return w >= 0.5f ? layer : below;
    }
    switch (effectiveAnimLayerMode(mode, combine)) {
    case AnimLayerMode::replace:
        return mix(below, layer, w);
    case AnimLayerMode::add:
        return below + layer * w;
    case AnimLayerMode::subtract:
        return below - layer * w;
    case AnimLayerMode::multiply:
        // A power keeps a layer of 2 at half weight a factor of sqrt(2); a power of a negative number is not real, so that mixes linearly.
        if (layer > 0.0f) {
            return below * std::pow(layer, w);
        }
        return mix(below, below * layer, w);
    case AnimLayerMode::divide:
        if (layer == 0.0f) {
            return below;
        }
        if (layer > 0.0f) {
            return below / std::pow(layer, w);
        }
        return mix(below, below / layer, w);
    case AnimLayerMode::min:
        return mix(below, std::min(below, layer), w);
    case AnimLayerMode::max:
        return mix(below, std::max(below, layer), w);
    case AnimLayerMode::screen:
        return mix(below, screen(below, layer), w);
    case AnimLayerMode::overlay:
        return mix(below, overlay(below, layer), w);
    case AnimLayerMode::automatic:
        break;
    }
    return below;
}

bool invertAnimLayer(AnimLayerMode mode, ParamCombine combine, float below, float wanted, float weight, float& value, std::string& why) {
    const float w = std::clamp(weight, 0.0f, 1.0f);
    if (combine == ParamCombine::override) {
        if (w < 0.5f) {
            return refuse(why, "the layer's weight is off here");
        }
        value = wanted;
        return true;
    }
    if (w <= 0.0f) {
        return refuse(why, "the layer's weight is 0 here");
    }
    // What `below op layer` must be for the weighted mix to give `wanted`.
    const float target = below + (wanted - below) / w;
    switch (effectiveAnimLayerMode(mode, combine)) {
    case AnimLayerMode::replace:
        value = target;
        return true;
    case AnimLayerMode::add:
        value = (wanted - below) / w;
        return true;
    case AnimLayerMode::subtract:
        value = (below - wanted) / w;
        return true;
    case AnimLayerMode::multiply: {
        if (below == 0.0f) {
            if (wanted == 0.0f) {
                value = 1.0f;
                return true;
            }
            return refuse(why, "Multiply cannot move a value away from 0");
        }
        const float ratio = wanted / below;
        value = ratio > 0.0f ? std::pow(ratio, 1.0f / w) : 1.0f + (ratio - 1.0f) / w;
        return true;
    }
    case AnimLayerMode::divide: {
        if (below == 0.0f) {
            if (wanted == 0.0f) {
                value = 1.0f;
                return true;
            }
            return refuse(why, "Divide cannot move a value away from 0");
        }
        const float ratio = wanted / below;
        if (ratio > 0.0f) {
            value = std::pow(1.0f / ratio, 1.0f / w);
            return true;
        }
        const float inverse = 1.0f + (ratio - 1.0f) / w;
        if (inverse == 0.0f) {
            return refuse(why, "Divide cannot reach this value at this weight");
        }
        value = 1.0f / inverse;
        return true;
    }
    case AnimLayerMode::min:
        if (wanted > below) {
            return refuse(why, "Min cannot raise a value above what is below it");
        }
        value = target;
        return true;
    case AnimLayerMode::max:
        if (wanted < below) {
            return refuse(why, "Max cannot lower a value below what is below it");
        }
        value = target;
        return true;
    case AnimLayerMode::screen:
        if (below == 1.0f) {
            if (target == 1.0f) {
                value = 0.0f;
                return true;
            }
            return refuse(why, "Screen cannot move a value away from 1");
        }
        value = 1.0f - (1.0f - target) / (1.0f - below);
        return true;
    case AnimLayerMode::overlay:
        if (below < 0.5f) {
            if (below == 0.0f) {
                if (target == 0.0f) {
                    value = 0.0f;
                    return true;
                }
                return refuse(why, "Overlay cannot move a value away from 0");
            }
            value = target / (2.0f * below);
            return true;
        }
        if (below == 1.0f) {
            if (target == 1.0f) {
                value = 1.0f;
                return true;
            }
            return refuse(why, "Overlay cannot move a value away from 1");
        }
        value = 1.0f - (1.0f - target) / (2.0f * (1.0f - below));
        return true;
    case AnimLayerMode::automatic:
        break;
    }
    return refuse(why, "unknown layer mode");
}

}  // namespace jitnodes
