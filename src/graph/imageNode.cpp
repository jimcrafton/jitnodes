#include "jitnodes/graph/imageNode.h"

#include "jitnodes/graph/network.h"

#include <memory>
#include <stdexcept>
#include <utility>

namespace jitnodes {

Value ImageNode::cookValue(CookContext& ctx, const std::vector<Value>& inputs) {
    if (inputs.empty() || !inputs.front().image) {
        throw std::runtime_error(name() + ": no image is connected");
    }
    ImageCook cook;
    cook.time = ctx.time;
    cook.pool = ctx.pool;
    const Network* root = ctx.network;
    while (root != nullptr && root->parent() != nullptr) {
        root = root->parent();
    }
    if (root != nullptr) {
        cook.fps = root->fps();
    }
    Value out;
    out.image = apply(inputs.front().image, cook);
    return out;
}

ImageHandle ImageNode::apply(const ImageHandle& picture, const ImageCook& cook) const {
    if (!picture || bypassed()) {
        return picture;
    }
    ImageCook own = cook;
    own.lights = picture->lights();
    if (!changesPicture(own)) {
        return picture;
    }
    FloatImage pixels;
    if (!picture->readFloatPixels(pixels)) {
        throw std::runtime_error(name() + ": the image cannot be read");
    }
    pixels.convert(true, cook.pool);
    cookImage(pixels, own);
    return std::make_shared<FloatImageResult>(picture->drawnAt(), std::move(pixels), std::move(own.lights));
}

void ImageNode::forEachRow(FloatImage& picture, ThreadPool* pool, const std::function<void(int, float*)>& row) {
    if (picture.empty()) {
        return;
    }
    const size_t stride = static_cast<size_t>(picture.width) * 4u;
    const auto one = [&](size_t y) { row(static_cast<int>(y), picture.rgba.data() + y * stride); };
    if (pool != nullptr) {
        pool->parallelFor(static_cast<size_t>(picture.height), one);
        return;
    }
    for (size_t y = 0; y < static_cast<size_t>(picture.height); ++y) {
        one(y);
    }
}

}  // namespace jitnodes
