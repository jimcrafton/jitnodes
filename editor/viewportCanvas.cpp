#include "viewportCanvas.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <thread>
#include <vector>

#include "drawText.h"
#include "newui/mouse_constants.h"

namespace jitnodes::editor {

namespace {

constexpr size_t segmentBudget = 40000;
constexpr size_t pointBudget = 20000;
constexpr size_t fewPoints = 64;
constexpr size_t coloredBudget = 20000;
constexpr size_t spriteBudget = 5000;

Vec vec(const newui::Point& p) { return {p.x, p.y}; }

unsigned buttonsOf(std::uint32_t mask) {
    return ((mask & newui::mbmLeftButton) ? leftButton : 0) | ((mask & newui::mbmMiddleButton) ? middleButton : 0) |
           ((mask & newui::mbmRightButton) ? rightButton : 0);
}

std::string stepLabel(double step) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "grid %g", step);
    return buf;
}

// The lines a primitive is shown with: its points in order, or the outline of every cell of a mesh.
void eachOutline(const PrimPoints& points, const Primitive& prim, const std::function<void(const std::vector<uint32_t>&, bool closed)>& draw) {
    if (points.empty()) return;
    const uint32_t cell = cellPoints(prim.kind);
    if (cell == 0) {
        draw({points.begin(), points.end()}, prim.closed);
        return;
    }
    std::vector<uint32_t> ring;
    for (uint32_t from = 0; from < points.size(); from += cell) {
        ring.clear();
        for (uint32_t i = 0; i < std::min(cell, 12u); ++i) ring.push_back(points[from + i]);
        draw(ring, true);
    }
}

}  // namespace

ViewportCanvas::ViewportCanvas(ViewportController& controller)
    : controller_(controller), pool_(std::max<size_t>(std::thread::hardware_concurrency(), 2) - 1) {
    setVisible(true);

    onMouseDown.add(std::function<newui::SyncReturn(newui::View&, const newui::Point&, std::uint32_t, std::uint32_t)>(
        [this](newui::View&, const newui::Point& p, std::uint32_t buttons, std::uint32_t) {
            rightDown_ = (buttons & newui::mbmRightButton) != 0;
            rightStart_ = vec(p);
            if (controller_.mouseDown(vec(p), buttonsOf(buttons))) redraw();
            return newui::SyncReturn::Handled;
        }));
    onMouseMove.add(std::function<newui::SyncReturn(newui::View&, const newui::Point&, std::uint32_t, std::uint32_t)>(
        [this](newui::View&, const newui::Point& p, std::uint32_t, std::uint32_t) {
            if (controller_.mouseMove(vec(p))) redraw();
            return newui::SyncReturn::Handled;
        }));
    onMouseLeft.add(std::function<newui::SyncReturn(newui::View&, const newui::Point&, std::uint32_t, std::uint32_t)>(
        [this](newui::View&, const newui::Point&, std::uint32_t, std::uint32_t) {
            if (controller_.hover()) {
                controller_.clearHover();
                redraw();
            }
            return newui::SyncReturn::Handled;
        }));
    onMouseUp.add(std::function<newui::SyncReturn(newui::View&, const newui::Point&, std::uint32_t, std::uint32_t)>(
        [this](newui::View&, const newui::Point& p, std::uint32_t buttons, std::uint32_t) {
            controller_.mouseUp(vec(p));
            // A right press and release that stayed put is a click; one that moved was a pan.
            const bool click = rightDown_ && (buttons & newui::mbmRightButton) && std::fabs(p.x - rightStart_.x) < 4.0f && std::fabs(p.y - rightStart_.y) < 4.0f;
            rightDown_ = false;
            if (click && onContextMenu) onContextMenu();
            return newui::SyncReturn::Handled;
        }));
    onMouseDblClick.add(std::function<newui::SyncReturn(newui::View&, const newui::Point&, std::uint32_t, std::uint32_t)>(
        [this](newui::View&, const newui::Point&, std::uint32_t buttons, std::uint32_t) {
            if (!(buttons & (newui::mbmRightButton | newui::mbmMiddleButton)) && onToggleMaximize) onToggleMaximize();
            return newui::SyncReturn::Handled;
        }));
    onMouseWheel.add(std::function<newui::SyncReturn(newui::View&, const newui::Point&, float)>(
        [this](newui::View&, const newui::Point& p, float delta) {
            if (controller_.wheel(vec(p), delta)) redraw();
            return newui::SyncReturn::Handled;
        }));
}

void ViewportCanvas::drawSprites(BLContext& ctx) {
    const Geometry& geo = *controller_.geometry();
    const float zoom = controller_.zoom();
    const AttribArray* radius = geo.findAttrib(AttribClass::point, "radius");
    const AttribArray* red = geo.findAttrib(AttribClass::point, "Cd.x");
    const AttribArray* green = geo.findAttrib(AttribClass::point, "Cd.y");
    const AttribArray* blue = geo.findAttrib(AttribClass::point, "Cd.z");
    const AttribArray* alpha = geo.findAttrib(AttribClass::point, "alpha");
    const AttribArray* softness = geo.findAttrib(AttribClass::point, "softness");
    const AttribArray* aspect = geo.findAttrib(AttribClass::point, "aspect");
    const AttribArray* shape = geo.findAttrib(AttribClass::point, "shape");
    auto channel = [](const AttribArray* a, size_t i, float fallback) { return a ? a->at(i) : fallback; };
    auto byte = [](float v) { return static_cast<uint32_t>(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f)); };

    const size_t stride = ViewportController::drawStride(geo.pointCount(), spriteBudget);
    for (size_t i = 0; i < geo.pointCount(); i += stride) {
        const float r = radius->at(i) * zoom;
        if (!(r > 0.25f)) continue;
        const Vec s = controller_.toScreen({geo.x()[i], geo.y()[i]});
        const uint32_t cr = byte(channel(red, i, 1.0f)), cg = byte(channel(green, i, 1.0f)), cb = byte(channel(blue, i, 1.0f));
        const float a = std::clamp(channel(alpha, i, 1.0f), 0.0f, 1.0f);
        const float soft = std::clamp(channel(softness, i, 1.0f), 0.0f, 1.0f);
        ctx.save();
        ctx.translate(s.x, s.y);
        const float stretch = channel(aspect, i, 1.0f);
        ctx.scale(stretch > 0.0f ? stretch : 1.0f, 1.0f);
        if (channel(shape, i, 0.0f) >= 0.5f) {
            ctx.set_fill_style(BLRgba32(cr, cg, cb, byte(a)));
            ctx.fill_rect(BLRect(-r, -r, 2.0 * r, 2.0 * r));
        } else if (soft < 0.01f) {
            ctx.set_fill_style(BLRgba32(cr, cg, cb, byte(a)));
            ctx.fill_circle(0.0, 0.0, r);
        } else {
            const float core = 1.0f - soft;
            BLGradient gradient(BLRadialGradientValues(0.0, 0.0, 0.0, 0.0, r));
            gradient.add_stop(0.0, BLRgba32(cr, cg, cb, byte(a)));
            if (core > 0.01f) gradient.add_stop(core, BLRgba32(cr, cg, cb, byte(a)));
            gradient.add_stop(core + soft * 0.25f, BLRgba32(cr, cg, cb, byte(a * 0.78f)));
            gradient.add_stop(core + soft * 0.5f, BLRgba32(cr, cg, cb, byte(a * 0.4f)));
            gradient.add_stop(core + soft * 0.75f, BLRgba32(cr, cg, cb, byte(a * 0.12f)));
            gradient.add_stop(1.0, BLRgba32(cr, cg, cb, 0));
            ctx.set_fill_style(gradient);
            ctx.fill_circle(0.0, 0.0, r);
        }
        ctx.restore();
    }
}

void ViewportCanvas::drawRaster(BLContext& ctx, float width, float height) {
    const GeometryHandle& geo = controller_.geometry();
    const int w = std::max(1, static_cast<int>(width)), h = std::max(1, static_cast<int>(height));
    if (geo != imageGeometry_ || controller_.zoom() != imageZoom_ || controller_.pan().x != imagePan_.x || controller_.pan().y != imagePan_.y ||
        image_.width != w || image_.height != h) {
        RenderSettings settings = renderSettingsFromDetails(*geo, w, h);
        const Vec topLeft = controller_.toWorld({0, 0}), bottomRight = controller_.toWorld({static_cast<float>(w), static_cast<float>(h)});
        settings.minX = topLeft.x;
        settings.maxX = bottomRight.x;
        settings.maxY = topLeft.y;
        settings.minY = bottomRight.y;
        image_ = renderSplats(*geo, settings, &pool_);
        imageGeometry_ = geo;
        imageZoom_ = controller_.zoom();
        imagePan_ = controller_.pan();
    }
    BLImage image;
    image.create_from_data(w, h, BL_FORMAT_PRGB32, image_.pixels.data(), static_cast<intptr_t>(w) * 4, BL_DATA_ACCESS_READ, nullptr, nullptr);
    ctx.blit_image(BLPoint(0, 0), image);
}

Image ViewportCanvas::renderForExport() {
    const GeometryHandle& geo = controller_.geometry();
    if (!geo) return {};
    if (controller_.rasterActive()) return renderSplats(*geo, renderSettingsFromDetails(*geo), &pool_);

    const int w = std::max(1, static_cast<int>(bounds().width())), h = std::max(1, static_cast<int>(bounds().height()));
    BLImage canvas(w, h, BL_FORMAT_PRGB32);
    {
        BLContext ctx(canvas);
        paint(ctx);
        ctx.end();
    }
    BLImageData data;
    canvas.get_data(&data);
    Image out;
    out.width = w;
    out.height = h;
    out.pixels.resize(static_cast<size_t>(w) * static_cast<size_t>(h));
    for (int y = 0; y < h; ++y) {
        const auto* row = reinterpret_cast<const std::uint32_t*>(static_cast<const char*>(data.pixel_data) + static_cast<size_t>(y) * static_cast<size_t>(data.stride));
        std::copy(row, row + w, out.pixels.begin() + static_cast<std::ptrdiff_t>(y) * w);
    }
    return out;
}

void ViewportCanvas::paint(BLContext& ctx) {
    const float w = bounds().width(), h = bounds().height();
    controller_.setViewSize(w, h);
    const float zoom = controller_.zoom();

    ctx.save();
    ctx.set_fill_style(BLRgba32(0xFF1A1B1E));
    ctx.fill_rect(BLRect(0, 0, w, h));

    // Grid lines at a power of ten that keeps them at least about 60 px apart.
    const double step = std::pow(10.0, std::ceil(std::log10(60.0 / zoom)));
    const Vec topLeft = controller_.toWorld({0, 0}), bottomRight = controller_.toWorld({w, h});
    auto gridLines = [&](bool vertical) {
        const double lo = vertical ? topLeft.x : bottomRight.y, hi = vertical ? bottomRight.x : topLeft.y;
        if ((hi - lo) / step > 200) return;
        for (double v = std::ceil(lo / step) * step; v <= hi; v += step) {
            const Vec s = controller_.toScreen(vertical ? Vec{static_cast<float>(v), 0.0f} : Vec{0.0f, static_cast<float>(v)});
            if (std::fabs(v) < step * 0.5) continue;
            ctx.set_fill_style(BLRgba32(0xFF24262A));
            if (vertical) ctx.fill_rect(BLRect(s.x, 0, 1, h));
            else ctx.fill_rect(BLRect(0, s.y, w, 1));
        }
    };
    gridLines(true);
    gridLines(false);
    const Vec origin = controller_.toScreen({0, 0});
    ctx.set_fill_style(BLRgba32(0xFF3A3D43));
    ctx.fill_rect(BLRect(origin.x, 0, 1, h));
    ctx.fill_rect(BLRect(0, origin.y, w, 1));
    drawText(ctx, stepLabel(step), 10.0f, 6.0f, h - 6.0f, BLRgba32(0xFF6A6D75));

    const bool raster = controller_.rasterActive();
    if (raster) drawRaster(ctx, w, h);
    else if (controller_.spritesActive() && controller_.geometry()->pointCount() > 0) drawSprites(ctx);

    if (const GeometryHandle& geo = controller_.geometry(); geo && geo->pointCount() > 0 && !raster && !controller_.spritesActive()) {
        const float* xs = geo->x();
        const float* ys = geo->y();
        const bool pointValues = controller_.hasValues() && controller_.valueClass() == AttribClass::point;
        const bool primValues = controller_.hasValues() && controller_.valueClass() == AttribClass::primitive;
        const size_t stride = ViewportController::drawStride(geo->pointCount(), pointValues ? coloredBudget : segmentBudget);
        const auto screenOf = [&](size_t i) { return controller_.toScreen({xs[i], ys[i]}); };

        if (pointValues) {
            const std::vector<float>& values = controller_.values();
            ctx.set_stroke_width(2.0f);
            auto segment = [&](size_t a, size_t b) {
                const Vec p = screenOf(a), q = screenOf(b);
                ctx.set_stroke_style(BLRgba32(controller_.colorOf((values[a] + values[b]) * 0.5f)));
                ctx.stroke_line(p.x, p.y, q.x, q.y);
            };
            for (const Primitive& prim : geo->primitives()) {
                eachOutline(geo->primPoints(prim), prim, [&](const std::vector<uint32_t>& points, bool closed) {
                    if (points.size() < 2) return;
                    size_t previous = points.front();
                    for (size_t i = stride;; i += stride) {
                        const size_t at = std::min(i, points.size() - 1);
                        segment(previous, points[at]);
                        previous = points[at];
                        if (at == points.size() - 1) break;
                    }
                    if (closed) segment(previous, points.front());
                });
            }
        } else {
            ctx.set_stroke_width(1.5f);
            const std::vector<float>& values = controller_.values();
            BLPath all;
            size_t primIndex = 0;
            for (const Primitive& prim : geo->primitives()) {
                ++primIndex;
                BLPath single;
                BLPath& path = primValues ? single : all;
                eachOutline(geo->primPoints(prim), prim, [&](const std::vector<uint32_t>& points, bool closed) {
                    for (size_t i = 0; i < points.size(); i += stride) {
                        const Vec s = screenOf(points[i]);
                        if (i == 0) path.move_to(s.x, s.y);
                        else path.line_to(s.x, s.y);
                    }
                    const Vec last = screenOf(points.back());
                    if (closed) path.close();
                    else path.line_to(last.x, last.y);
                });
                if (primValues) {
                    ctx.set_stroke_style(BLRgba32(primIndex - 1 < values.size() ? controller_.colorOf(values[primIndex - 1]) : 0xFF808080u));
                    ctx.stroke_path(path);
                }
            }
            if (!primValues) {
                ctx.set_stroke_style(BLRgba32(0xFF5A7CFF));
                ctx.stroke_path(all);
            }
        }

        // Dots on top of the lines only when they stay readable; point clouds without primitives are all dots.
        const bool lines = geo->primitiveCount() > 0;
        if (!lines || geo->pointCount() <= fewPoints) {
            const size_t dotStride = ViewportController::drawStride(geo->pointCount(), pointBudget);
            ctx.set_fill_style(BLRgba32(0xFFE6E6E6));
            for (size_t i = 0; i < geo->pointCount(); i += dotStride) {
                const Vec s = screenOf(i);
                if (pointValues) ctx.set_fill_style(BLRgba32(controller_.colorOf(controller_.values()[i])));
                ctx.fill_rect(BLRect(s.x - 2.0, s.y - 2.0, 4, 4));
            }
        }

        if (const auto hover = controller_.hover()) {
            const Vec s = screenOf(*hover);
            ctx.set_stroke_width(1.5f);
            ctx.set_stroke_style(BLRgba32(0xFFFFFFFF));
            ctx.stroke_round_rect(BLRoundRect(s.x - 6, s.y - 6, 12, 12, 6, 6));
            drawText(ctx, controller_.describePoint(*hover), 11.0f, 8.0f, 16.0f, BLRgba32(0xFFE6E6E6));
        }
    }

    if (controller_.hasValues()) {
        // Legend: the colour map from the smallest to the largest value.
        const float barW = 120.0f, barH = 8.0f, x0 = w - barW - 10.0f, y0 = h - 24.0f;
        const int steps = 40;
        for (int i = 0; i < steps; ++i) {
            ctx.set_fill_style(BLRgba32(ViewportController::colormap(static_cast<float>(i) / (steps - 1), controller_.colorMap())));
            ctx.fill_rect(BLRect(x0 + barW * static_cast<float>(i) / steps, y0, barW / steps + 0.5f, barH));
        }
        char lo[32], hi[32];
        std::snprintf(lo, sizeof(lo), "%.4g", static_cast<double>(controller_.valueMin()));
        std::snprintf(hi, sizeof(hi), "%.4g", static_cast<double>(controller_.valueMax()));
        const BLRgba32 muted(0xFFB8BBC2);
        drawText(ctx, controller_.valueLabel(), 10.0f, x0, y0 - 4.0f, muted);
        drawText(ctx, lo, 10.0f, x0, y0 + barH + 11.0f, muted);
        drawText(ctx, hi, 10.0f, x0 + barW - 5.5f * static_cast<float>(std::strlen(hi)), y0 + barH + 11.0f, muted);
    }
    ctx.restore();
}

}  // namespace jitnodes::editor
