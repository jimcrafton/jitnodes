#pragma once

#include <cmath>
#include <functional>
#include <string>
#include <vector>

#include "jitnodes/core/threadPool.h"
#include "jitnodes/geo/floatImage.h"
#include "jitnodes/graph/renderer.h"

namespace jitnodes {

// What an image node is given besides the picture.
// @scriptable ignore=true
struct ImageCook {
    double time = 0.0;
    ThreadPool* pool = nullptr;   // may be null
    double fps = 24.0;            // the document's frame rate
    std::vector<SceneLight> lights;   // those of the picture; ImageNode::apply fills them in

    long long frame() const { return std::llround(time * fps); }
};

// Base of the nodes that change a picture: one image in, one image out (a colour grade, a vignette). The picture they work on is linear float
// with premultiplied alpha and may hold values above 1, which a node keeps; its lights (RenderResult::lights) go on unchanged. A bypassed node, or one that says it changes nothing, hands on the
// image it got, so it costs nothing.
// @scriptable ignore=true
class ImageNode : public ValueNode {
public:
    explicit ImageNode(std::string typeName) : ValueNode(std::move(typeName), 1) {}

    PortType inputType(int) const override { return PortType::image; }
    PortType outputType() const override { return PortType::image; }
    Value cookValue(CookContext& ctx, const std::vector<Value>& inputs) override;

    // What the node makes of `picture`, without touching its cooked result: how a picture drawn outside the graph's cook (a camera's, at the size
    // of a view) goes through it. The parameters are as they were resolved last (Network::paramValue resolves one). Throws std::runtime_error when
    // the picture cannot be read.
    ImageHandle apply(const ImageHandle& picture, const ImageCook& cook) const;

protected:
    // False when the parameters are such that the picture would stay as it is.
    virtual bool changesPicture() const { return true; }
    // The same for a node that also needs something of the picture's (its lights).
    virtual bool changesPicture(const ImageCook& cook) const {
        (void)cook;
        return changesPicture();
    }
    // Changes `picture` (linear, premultiplied) in place. Sizes and distances are fractions of the picture's own size, never pixels.
    virtual void cookImage(FloatImage& picture, const ImageCook& cook) const = 0;

    // Runs row(y, first float of the row) for every row, on the pool when there is one.
    static void forEachRow(FloatImage& picture, ThreadPool* pool, const std::function<void(int, float*)>& row);
};

}  // namespace jitnodes
