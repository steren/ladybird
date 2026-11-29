/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/Base64.h>
#include <AK/FixedArray.h>
#include <AK/Math.h>
#include <AK/MemoryStream.h>
#include <AK/TemporaryChange.h>
#include <Compositor/CanvasSurfaceRegistry.h>
#include <Compositor/DisplayListPlayerSVG.h>
#include <Compositor/FontSkia.h>
#include <Compositor/PaintingSurface.h>
#include <Compositor/SkiaUtils.h>
#include <Compositor/VideoFrameSkia.h>
#include <LibCompositing/DisplayList/DisplayListCommand.h>
#include <LibGfx/Bitmap.h>
#include <LibGfx/ColorFilterType.h>
#include <LibGfx/DecodedImageFrame.h>
#include <LibGfx/Font/Font.h>
#include <LibGfx/Gradients.h>
#include <LibGfx/ImageFormats/JPEGWriter.h>
#include <LibGfx/ImageFormats/PNGWriter.h>
#include <LibGfx/PathData.h>
#include <LibGfx/RustFFI.h>
#include <core/SkCanvas.h>
#include <core/SkColorSpace.h>
#include <core/SkFont.h>
#include <core/SkImage.h>
#include <core/SkMatrix.h>
#include <core/SkPaint.h>
#include <core/SkPath.h>
#include <core/SkRRect.h>
#include <core/SkRect.h>
#include <core/SkTextBlob.h>
#include <effects/SkGradient.h>

namespace Compositor {

struct SvgNum {
    char buffer[32] {};
    size_t length { 0 };
    StringView view() const { return { buffer, length }; }
};

}

template<>
struct AK::Formatter<Compositor::SvgNum> : Formatter<StringView> {
    ErrorOr<void> format(FormatBuilder& builder, Compositor::SvgNum const& value)
    {
        return Formatter<StringView>::format(builder, value.view());
    }
};

namespace Compositor {

using namespace Compositing;

namespace {

static constexpr size_t MAXIMUM_SVG_RASTER_FALLBACK_DIMENSION = 4096;
// Security: Cap total serialized SVG size in the shared Compositor process so a page with many large bitmaps,
// canvases, or deep geometry cannot OOM-crash ladybird-gpu and take down other tabs.
static constexpr size_t MAXIMUM_SVG_OUTPUT_BYTES = 64 * MiB;
// Security: Cap filter graph recursion depth so a maliciously nested serialized filter cannot stack-overflow
// ladybird-gpu.
static constexpr size_t MAXIMUM_FILTER_RECURSION_DEPTH = 64;

static SvgNum svg_num(double value, int max_decimals = 2)
{
    SvgNum out;
    if (!isfinite(value))
        value = 0.0;
    double scale = 1.0;
    for (int i = 0; i < max_decimals; ++i)
        scale *= 10.0;

    if (fabs(value) < 1e12) {
        long long scaled = llround(value * scale);
        if (scaled == 0) {
            out.buffer[0] = '0';
            out.length = 1;
            return out;
        }
        bool negative = scaled < 0;
        unsigned long long abs_scaled = negative ? static_cast<unsigned long long>(-(scaled + 1)) + 1ULL : static_cast<unsigned long long>(scaled);
        unsigned long long int_scale = static_cast<unsigned long long>(scale);
        unsigned long long int_part = abs_scaled / int_scale;
        unsigned long long frac_part = abs_scaled % int_scale;

        char* p = out.buffer;
        if (negative)
            *p++ = '-';
        char tmp[24];
        size_t tmp_len = 0;
        do {
            tmp[tmp_len++] = static_cast<char>('0' + (int_part % 10));
            int_part /= 10;
        } while (int_part > 0);
        while (tmp_len > 0)
            *p++ = tmp[--tmp_len];

        if (frac_part > 0 && max_decimals > 0) {
            *p++ = '.';
            char frac_buf[16];
            for (int i = max_decimals - 1; i >= 0; --i) {
                frac_buf[i] = static_cast<char>('0' + (frac_part % 10));
                frac_part /= 10;
            }
            int trimmed_len = max_decimals;
            while (trimmed_len > 0 && frac_buf[trimmed_len - 1] == '0')
                --trimmed_len;
            for (int i = 0; i < trimmed_len; ++i)
                *p++ = frac_buf[i];
        }
        out.length = static_cast<size_t>(p - out.buffer);
        return out;
    }

    StringBuilder sb;
    sb.appendff("{:.2f}", value);
    auto sv = sb.string_view();
    if (sv.contains('.')) {
        while (sv.ends_with('0'))
            sv = sv.substring_view(0, sv.length() - 1);
        if (sv.ends_with('.'))
            sv = sv.substring_view(0, sv.length() - 1);
    }
    size_t copy_len = min(sv.length(), sizeof(out.buffer));
    memcpy(out.buffer, sv.characters_without_null_termination(), copy_len);
    out.length = copy_len;
    return out;
}

static String format_hex_color(Gfx::Color color)
{
    return MUST(String::formatted("#{:02x}{:02x}{:02x}", color.red(), color.green(), color.blue()));
}

static bool bitmap_is_fully_opaque(Gfx::Bitmap const& bitmap)
{
    if (bitmap.format() == Gfx::BitmapFormat::BGRx8888 || bitmap.format() == Gfx::BitmapFormat::RGBx8888)
        return true;
    if (bitmap.format() != Gfx::BitmapFormat::BGRA8888 && bitmap.format() != Gfx::BitmapFormat::RGBA8888)
        return false;
    for (int y = 0; y < bitmap.height(); ++y) {
        auto const* row = bitmap.scanline(y);
        for (int x = 0; x < bitmap.width(); ++x) {
            if ((row[x] >> 24) != 0xFF)
                return false;
        }
    }
    return true;
}

static SkGradient::Interpolation to_skia_gradient_interpolation(Gfx::GradientInterpolationMethod interpolation_method)
{
    SkGradient::Interpolation interpolation;

    if (interpolation_method.type == Gfx::GradientInterpolationMethod::Type::Rectangular) {
        switch (interpolation_method.rectangular_color_space) {
        case Gfx::RectangularColorSpace::Srgb:
            interpolation.fColorSpace = SkGradient::Interpolation::ColorSpace::kSRGB;
            break;
        case Gfx::RectangularColorSpace::SrgbLinear:
            interpolation.fColorSpace = SkGradient::Interpolation::ColorSpace::kSRGBLinear;
            break;
        case Gfx::RectangularColorSpace::Lab:
            interpolation.fColorSpace = SkGradient::Interpolation::ColorSpace::kLab;
            break;
        case Gfx::RectangularColorSpace::Oklab:
            interpolation.fColorSpace = SkGradient::Interpolation::ColorSpace::kOKLab;
            break;
        case Gfx::RectangularColorSpace::DisplayP3:
            interpolation.fColorSpace = SkGradient::Interpolation::ColorSpace::kDisplayP3;
            break;
        case Gfx::RectangularColorSpace::A98Rgb:
            interpolation.fColorSpace = SkGradient::Interpolation::ColorSpace::kA98RGB;
            break;
        case Gfx::RectangularColorSpace::ProphotoRgb:
            interpolation.fColorSpace = SkGradient::Interpolation::ColorSpace::kProphotoRGB;
            break;
        case Gfx::RectangularColorSpace::Rec2020:
            interpolation.fColorSpace = SkGradient::Interpolation::ColorSpace::kRec2020;
            break;
        default:
            interpolation.fColorSpace = SkGradient::Interpolation::ColorSpace::kOKLab;
            break;
        }
    } else {
        switch (interpolation_method.polar_color_space) {
        case Gfx::PolarColorSpace::Hsl:
            interpolation.fColorSpace = SkGradient::Interpolation::ColorSpace::kHSL;
            break;
        case Gfx::PolarColorSpace::Hwb:
            interpolation.fColorSpace = SkGradient::Interpolation::ColorSpace::kHWB;
            break;
        case Gfx::PolarColorSpace::Lch:
            interpolation.fColorSpace = SkGradient::Interpolation::ColorSpace::kLCH;
            break;
        case Gfx::PolarColorSpace::Oklch:
            interpolation.fColorSpace = SkGradient::Interpolation::ColorSpace::kOKLCH;
            break;
        }

        switch (interpolation_method.hue_interpolation_method) {
        case Gfx::HueInterpolationMethod::Shorter:
            interpolation.fHueMethod = SkGradient::Interpolation::HueMethod::kShorter;
            break;
        case Gfx::HueInterpolationMethod::Longer:
            interpolation.fHueMethod = SkGradient::Interpolation::HueMethod::kLonger;
            break;
        case Gfx::HueInterpolationMethod::Increasing:
            interpolation.fHueMethod = SkGradient::Interpolation::HueMethod::kIncreasing;
            break;
        case Gfx::HueInterpolationMethod::Decreasing:
            interpolation.fHueMethod = SkGradient::Interpolation::HueMethod::kDecreasing;
            break;
        }
    }

    interpolation.fInPremul = SkGradient::Interpolation::InPremul::kYes;
    return interpolation;
}

static bool is_plain_srgb_gradient(Gfx::GradientInterpolationMethod method)
{
    return method.type == Gfx::GradientInterpolationMethod::Type::Rectangular
        && method.rectangular_color_space == Gfx::RectangularColorSpace::Srgb;
}

static void append_single_gradient_stop(StringBuilder& defs, float offset, Color color)
{
    defs.appendff("<stop offset=\"{}\" stop-color=\"{}\"", svg_num(offset, 4), format_hex_color(color));
    if (color.alpha() < 255)
        defs.appendff(" stop-opacity=\"{}\"", svg_num(color.alpha() / 255.0f, 4));
    defs.append("/>"sv);
}

static void append_gradient_stops(StringBuilder& defs, ReadonlySpan<Color> colors, ReadonlySpan<float> positions)
{
    for (size_t i = 0; i < colors.size(); ++i) {
        float offset = i < positions.size() ? positions[i] : 0.0f;
        append_single_gradient_stop(defs, offset, colors[i]);
    }
}

// SVG 1.1 gradients interpolate stops in sRGB. For CSS Color 4 spaces (oklch, oklab, lab, hsl, srgb-linear, etc.),
// sample intermediate sRGB stops via Skia per stop interval so the output remains 100% vector while matching the browser.
static void append_interpolated_gradient_stops(StringBuilder& defs, ReadonlySpan<Color> colors, ReadonlySpan<float> positions, Gfx::GradientInterpolationMethod method)
{
    if (is_plain_srgb_gradient(method) || colors.size() < 2) {
        append_gradient_stops(defs, colors, positions);
        return;
    }

    int samples_per_interval = 8;
    if (method.type == Gfx::GradientInterpolationMethod::Type::Polar
        && method.hue_interpolation_method != Gfx::HueInterpolationMethod::Shorter) {
        samples_per_interval = 16;
    }

    auto interpolation = to_skia_gradient_interpolation(method);
    auto srgb = SkColorSpace::MakeSRGB();
    auto strip_or_error = Gfx::Bitmap::create(Gfx::BitmapFormat::BGRA8888, Gfx::AlphaType::Unpremultiplied, { samples_per_interval + 1, 1 });
    if (strip_or_error.is_error()) {
        append_gradient_stops(defs, colors, positions);
        return;
    }
    auto strip = strip_or_error.release_value();
    auto strip_surface = Gfx::PaintingSurface::wrap_bitmap(*strip);
    auto& canvas = strip_surface->canvas();

    for (size_t i = 0; i + 1 < colors.size(); ++i) {
        float p0 = i < positions.size() ? positions[i] : 0.0f;
        float p1 = (i + 1) < positions.size() ? positions[i + 1] : 1.0f;
        if (i == 0)
            append_single_gradient_stop(defs, p0, colors[i]);

        if (p1 <= p0 + 1e-5f || colors[i] == colors[i + 1]) {
            append_single_gradient_stop(defs, p1, colors[i + 1]);
            continue;
        }

        SkColor4f pair_colors[2] = { Gfx::to_skia_color4f(colors[i]), Gfx::to_skia_color4f(colors[i + 1]) };
        float pair_pos[2] = { 0.0f, 1.0f };
        SkPoint pts[2] = { SkPoint::Make(0.5f, 0.5f), SkPoint::Make(static_cast<float>(samples_per_interval) + 0.5f, 0.5f) };
        SkGradient gradient { SkGradient::Colors { { pair_colors, 2 }, { pair_pos, 2 }, SkTileMode::kClamp, srgb }, interpolation };
        auto shader = SkShaders::LinearGradient(pts, gradient, nullptr);
        SkPaint paint;
        paint.setBlendMode(SkBlendMode::kSrc);
        paint.setShader(shader);
        canvas.drawRect(SkRect::MakeIWH(samples_per_interval + 1, 1), paint);

        auto const* row = strip->scanline(0);
        for (int s = 1; s < samples_per_interval; ++s) {
            float t = static_cast<float>(s) / static_cast<float>(samples_per_interval);
            float offset = p0 + (p1 - p0) * t;
            append_single_gradient_stop(defs, offset, Color::from_bgra(row[s]));
        }
        append_single_gradient_stop(defs, p1, colors[i + 1]);
    }
}

static StringView blend_mode_to_css(Gfx::CompositingAndBlendingOperator op)
{
    switch (op) {
    case Gfx::CompositingAndBlendingOperator::Normal:
    case Gfx::CompositingAndBlendingOperator::SourceOver:
        return {};
    case Gfx::CompositingAndBlendingOperator::Multiply:
        return "multiply"sv;
    case Gfx::CompositingAndBlendingOperator::Screen:
        return "screen"sv;
    case Gfx::CompositingAndBlendingOperator::Overlay:
        return "overlay"sv;
    case Gfx::CompositingAndBlendingOperator::Darken:
        return "darken"sv;
    case Gfx::CompositingAndBlendingOperator::Lighten:
        return "lighten"sv;
    case Gfx::CompositingAndBlendingOperator::ColorDodge:
        return "color-dodge"sv;
    case Gfx::CompositingAndBlendingOperator::ColorBurn:
        return "color-burn"sv;
    case Gfx::CompositingAndBlendingOperator::HardLight:
        return "hard-light"sv;
    case Gfx::CompositingAndBlendingOperator::SoftLight:
        return "soft-light"sv;
    case Gfx::CompositingAndBlendingOperator::Difference:
        return "difference"sv;
    case Gfx::CompositingAndBlendingOperator::Exclusion:
        return "exclusion"sv;
    case Gfx::CompositingAndBlendingOperator::Hue:
        return "hue"sv;
    case Gfx::CompositingAndBlendingOperator::Saturation:
        return "saturation"sv;
    case Gfx::CompositingAndBlendingOperator::Color:
        return "color"sv;
    case Gfx::CompositingAndBlendingOperator::Luminosity:
        return "luminosity"sv;
    case Gfx::CompositingAndBlendingOperator::PlusLighter:
    case Gfx::CompositingAndBlendingOperator::Lighter:
        return "plus-lighter"sv;
    case Gfx::CompositingAndBlendingOperator::PlusDarker:
        return "plus-darker"sv;
    default:
        return {};
    }
}

static StringView cap_style_to_svg(Gfx::CapStyle cap)
{
    switch (cap) {
    case Gfx::CapStyle::Butt:
        return "butt"sv;
    case Gfx::CapStyle::Round:
        return "round"sv;
    case Gfx::CapStyle::Square:
        return "square"sv;
    }
    return "butt"sv;
}

static StringView join_style_to_svg(Gfx::JoinStyle join)
{
    switch (join) {
    case Gfx::JoinStyle::Miter:
        return "miter"sv;
    case Gfx::JoinStyle::Round:
        return "round"sv;
    case Gfx::JoinStyle::Bevel:
        return "bevel"sv;
    }
    return "miter"sv;
}

static StringView spread_method_to_svg(DisplayListGradientSpreadMethod spread)
{
    switch (spread) {
    case DisplayListGradientSpreadMethod::Pad:
        return "pad"sv;
    case DisplayListGradientSpreadMethod::Reflect:
        return "reflect"sv;
    case DisplayListGradientSpreadMethod::Repeat:
        return "repeat"sv;
    }
    return "pad"sv;
}

static void append_conic_as_quads(StringBuilder& out, Gfx::FloatPoint p0, Gfx::FloatPoint p1, Gfx::FloatPoint p2, float w, int depth = 0)
{
    if (depth >= 3 || fabsf(w - 1.0f) < 0.01f || w <= 0.0f) {
        out.appendff("Q{} {} {} {}", svg_num(p1.x()), svg_num(p1.y()), svg_num(p2.x()), svg_num(p2.y()));
        return;
    }
    float denom = 1.0f + w;
    Gfx::FloatPoint q0 { (p0.x() + w * p1.x()) / denom, (p0.y() + w * p1.y()) / denom };
    Gfx::FloatPoint q1 { (w * p1.x() + p2.x()) / denom, (w * p1.y() + p2.y()) / denom };
    Gfx::FloatPoint mid { (q0.x() + q1.x()) * 0.5f, (q0.y() + q1.y()) * 0.5f };
    float next_w = sqrtf(denom * 0.5f);
    append_conic_as_quads(out, p0, q0, mid, next_w, depth + 1);
    append_conic_as_quads(out, mid, q1, p2, next_w, depth + 1);
}

static String path_data_to_svg_d(Gfx::PathData const& data)
{
    StringBuilder out;
    size_t pt_idx = 0;
    size_t weight_idx = 0;
    Gfx::FloatPoint current { 0, 0 };
    Gfx::FloatPoint subpath_start { 0, 0 };

    for (auto verb : data.verbs) {
        switch (verb) {
        case Gfx::PathVerb::Move:
            if (pt_idx < data.points.size()) {
                current = data.points[pt_idx++];
                subpath_start = current;
                out.appendff("M{} {}", svg_num(current.x()), svg_num(current.y()));
            }
            break;
        case Gfx::PathVerb::Line:
            if (pt_idx < data.points.size()) {
                current = data.points[pt_idx++];
                out.appendff("L{} {}", svg_num(current.x()), svg_num(current.y()));
            }
            break;
        case Gfx::PathVerb::Quad:
            if (pt_idx + 1 < data.points.size()) {
                auto c = data.points[pt_idx++];
                current = data.points[pt_idx++];
                out.appendff("Q{} {} {} {}", svg_num(c.x()), svg_num(c.y()), svg_num(current.x()), svg_num(current.y()));
            }
            break;
        case Gfx::PathVerb::Conic:
            if (pt_idx + 1 < data.points.size() && weight_idx < data.conic_weights.size()) {
                auto c = data.points[pt_idx++];
                auto end = data.points[pt_idx++];
                auto w = data.conic_weights[weight_idx++];
                append_conic_as_quads(out, current, c, end, w);
                current = end;
            }
            break;
        case Gfx::PathVerb::Cubic:
            if (pt_idx + 2 < data.points.size()) {
                auto c1 = data.points[pt_idx++];
                auto c2 = data.points[pt_idx++];
                current = data.points[pt_idx++];
                out.appendff("C{} {} {} {} {} {}",
                    svg_num(c1.x()), svg_num(c1.y()), svg_num(c2.x()), svg_num(c2.y()), svg_num(current.x()), svg_num(current.y()));
            }
            break;
        case Gfx::PathVerb::Close:
            out.append('Z');
            current = subpath_start;
            break;
        }
    }
    return MUST(out.to_string());
}

static String serialized_path_to_svg_d(ReadonlyBytes serialized_path)
{
    String result;
    Gfx::with_contours_of_serialized_path(serialized_path, [&](Gfx::PathData const& data) {
        result = path_data_to_svg_d(data);
    });
    return result;
}

static void append_rounded_rect_path(StringBuilder& out, Gfx::FloatRect const& rect, Gfx::CornerRadii const& radii)
{
    float x = rect.x();
    float y = rect.y();
    float w = rect.width();
    float h = rect.height();
    if (w <= 0 || h <= 0)
        return;

    if (!radii.has_any_radius()) {
        out.appendff("M{} {}H{}V{}H{}Z", svg_num(x), svg_num(y), svg_num(x + w), svg_num(y + h), svg_num(x));
        return;
    }

    float tl_rx = max(0.0f, static_cast<float>(radii.top_left.horizontal_radius));
    float tl_ry = max(0.0f, static_cast<float>(radii.top_left.vertical_radius));
    float tr_rx = max(0.0f, static_cast<float>(radii.top_right.horizontal_radius));
    float tr_ry = max(0.0f, static_cast<float>(radii.top_right.vertical_radius));
    float br_rx = max(0.0f, static_cast<float>(radii.bottom_right.horizontal_radius));
    float br_ry = max(0.0f, static_cast<float>(radii.bottom_right.vertical_radius));
    float bl_rx = max(0.0f, static_cast<float>(radii.bottom_left.horizontal_radius));
    float bl_ry = max(0.0f, static_cast<float>(radii.bottom_left.vertical_radius));

    // Scale radii down uniformly if adjacent corners overlap (CSS Backgrounds 3).
    float scale = 1.0f;
    if (tl_rx + tr_rx > w && (tl_rx + tr_rx) > 0)
        scale = min(scale, w / (tl_rx + tr_rx));
    if (bl_rx + br_rx > w && (bl_rx + br_rx) > 0)
        scale = min(scale, w / (bl_rx + br_rx));
    if (tl_ry + bl_ry > h && (tl_ry + bl_ry) > 0)
        scale = min(scale, h / (tl_ry + bl_ry));
    if (tr_ry + br_ry > h && (tr_ry + br_ry) > 0)
        scale = min(scale, h / (tr_ry + br_ry));

    tl_rx *= scale;
    tl_ry *= scale;
    tr_rx *= scale;
    tr_ry *= scale;
    br_rx *= scale;
    br_ry *= scale;
    bl_rx *= scale;
    bl_ry *= scale;

    auto emit_arc = [&](float rx, float ry, float end_x, float end_y) {
        if (rx > 0 && ry > 0)
            out.appendff("A{} {} 0 0 1 {} {}", svg_num(rx), svg_num(ry), svg_num(end_x), svg_num(end_y));
        else
            out.appendff("L{} {}", svg_num(end_x), svg_num(end_y));
    };

    out.appendff("M{} {}", svg_num(x + tl_rx), svg_num(y));
    out.appendff("H{}", svg_num(x + w - tr_rx));
    emit_arc(tr_rx, tr_ry, x + w, y + tr_ry);
    out.appendff("V{}", svg_num(y + h - br_ry));
    emit_arc(br_rx, br_ry, x + w - br_rx, y + h);
    out.appendff("H{}", svg_num(x + bl_rx));
    emit_arc(bl_rx, bl_ry, x, y + h - bl_ry);
    out.appendff("V{}", svg_num(y + tl_ry));
    emit_arc(tl_rx, tl_ry, x + tl_rx, y);
    out.append('Z');
}

static bool matrix_has_perspective(Gfx::FloatMatrix4x4 const& m)
{
    return fabsf(m[3, 0]) > 1e-6f || fabsf(m[3, 1]) > 1e-6f || fabsf(m[3, 2]) > 1e-6f || fabsf(m[3, 3] - 1.0f) > 1e-5f;
}

static bool matrix_is_axis_aligned_2d(Gfx::FloatMatrix4x4 const& m)
{
    if (matrix_has_perspective(m))
        return false;
    return fabsf(m[1, 0]) < 1e-5f && fabsf(m[0, 1]) < 1e-5f && m[0, 0] > 0.0f && m[1, 1] > 0.0f;
}

static SkMatrix to_skia_perspective_matrix(Gfx::FloatMatrix4x4 const& m)
{
    return SkMatrix::MakeAll(
        m[0, 0], m[0, 1], m[0, 3],
        m[1, 0], m[1, 1], m[1, 3],
        m[3, 0], m[3, 1], m[3, 3]);
}

static Optional<Gfx::FloatPoint> project_point_through_matrix(Gfx::FloatMatrix4x4 const& m, float px, float py)
{
    auto v = m * Gfx::FloatVector4 { px, py, 0.0f, 1.0f };
    if (v.w() <= 1e-5f)
        return {};
    if (v.w() != 1.0f)
        return Gfx::FloatPoint { v.x() / v.w(), v.y() / v.w() };
    return Gfx::FloatPoint { v.x(), v.y() };
}

static Optional<String> projected_rect_svg_path(Gfx::FloatMatrix4x4 const& m, Gfx::FloatRect const& rect)
{
    auto p0 = project_point_through_matrix(m, rect.left(), rect.top());
    auto p1 = project_point_through_matrix(m, rect.right(), rect.top());
    auto p2 = project_point_through_matrix(m, rect.right(), rect.bottom());
    auto p3 = project_point_through_matrix(m, rect.left(), rect.bottom());
    if (!p0.has_value() || !p1.has_value() || !p2.has_value() || !p3.has_value())
        return {};
    StringBuilder out;
    out.appendff("M{} {}L{} {}L{} {}L{} {}Z",
        svg_num(p0->x()), svg_num(p0->y()),
        svg_num(p1->x()), svg_num(p1->y()),
        svg_num(p2->x()), svg_num(p2->y()),
        svg_num(p3->x()), svg_num(p3->y()));
    return MUST(out.to_string());
}

static Gfx::FloatRect map_rect_through_matrix(Gfx::FloatMatrix4x4 const& m, Gfx::FloatRect const& rect)
{
    auto map_pt = [&](float px, float py) -> Gfx::FloatPoint {
        auto v = m * Gfx::FloatVector4 { px, py, 0.0f, 1.0f };
        if (fabsf(v.w()) > 1e-5f && v.w() != 1.0f)
            return { v.x() / v.w(), v.y() / v.w() };
        return { v.x(), v.y() };
    };
    auto p0 = map_pt(rect.left(), rect.top());
    auto p1 = map_pt(rect.right(), rect.top());
    auto p2 = map_pt(rect.right(), rect.bottom());
    auto p3 = map_pt(rect.left(), rect.bottom());
    float min_x = min(min(p0.x(), p1.x()), min(p2.x(), p3.x()));
    float max_x = max(max(p0.x(), p1.x()), max(p2.x(), p3.x()));
    float min_y = min(min(p0.y(), p1.y()), min(p2.y(), p3.y()));
    float max_y = max(max(p0.y(), p1.y()), max(p2.y(), p3.y()));
    return { min_x, min_y, max_x - min_x, max_y - min_y };
}

static bool matrix_is_identity(Gfx::FloatMatrix4x4 const& m)
{
    if (matrix_has_perspective(m))
        return false;
    auto affine = Gfx::extract_2d_affine_transform(m);
    return affine.is_identity();
}

static Gfx::FloatMatrix4x4 vertical_glyph_run_rotation_matrix(Gfx::IntRect const& rect, Gfx::GlyphRunOrientation orientation)
{
    // Matches DisplayListPlayerSkia::vertical_glyph_run_rotation.
    Gfx::AffineTransform t;
    float cx = static_cast<float>(rect.x());
    float cy = static_cast<float>(rect.y());
    if (orientation == Gfx::GlyphRunOrientation::VerticalCounterclockwise) {
        t.translate(0.0f, static_cast<float>(rect.height()));
        t.translate(cx, cy);
        t.rotate_radians(AK::to_radians(-90.0f));
        t.translate(-cx, -cy);
    } else {
        t.translate(static_cast<float>(rect.width()), 0.0f);
        t.translate(cx, cy);
        t.rotate_radians(AK::to_radians(90.0f));
        t.translate(-cx, -cy);
    }
    return t.to_matrix();
}

// Translates a serialized LibGfx filter graph into SVG filter primitives inside <filter>.
class SVGFilterWriter {
public:
    SVGFilterWriter(ReadonlyBytes bytes, StringBuilder& out, Function<Optional<String>(u64)> encode_image_id)
        : m_bytes(bytes)
        , m_stream(bytes)
        , m_out(out)
        , m_encode_image_id(move(encode_image_id))
        , m_next_result(m_owned_next_result)
    {
    }

    Optional<String> write_graph()
    {
        auto result = read_filter("SourceGraphic"_string, 0);
        if (result.is_error() || !m_stream.is_eof())
            return {};
        return result.release_value();
    }

private:
    SVGFilterWriter(ReadonlyBytes bytes, StringBuilder& out, Function<Optional<String>(u64)> encode_image_id, u32& next_result)
        : m_bytes(bytes)
        , m_stream(bytes)
        , m_out(out)
        , m_encode_image_id(move(encode_image_id))
        , m_next_result(next_result)
    {
    }

    template<typename T>
    ErrorOr<T> read_value()
    {
        return m_stream.read_value<T>();
    }

    String next_result()
    {
        return MUST(String::formatted("r{}", m_next_result++));
    }

    ErrorOr<String> read_optional_filter(String const& default_in, size_t depth)
    {
        if (!TRY(read_value<bool>()))
            return default_in;
        return read_filter(default_in, depth + 1);
    }

    ErrorOr<ReadonlyBytes> read_optional_color_table()
    {
        if (!TRY(read_value<bool>()))
            return ReadonlyBytes {};
        auto size = TRY(read_value<u32>());
        if (size != 256 || m_stream.offset() + size > m_bytes.size())
            return Error::from_string_literal("Invalid filter color table");
        auto table = m_bytes.slice(m_stream.offset(), size);
        TRY(m_stream.discard(size));
        return table;
    }

    void emit_color_matrix(StringView in_name, StringView result_name, float const (&m)[20])
    {
        m_out.appendff("<feColorMatrix in=\"{}\" type=\"matrix\" values=\"", in_name);
        for (size_t i = 0; i < 20; ++i) {
            if (i > 0)
                m_out.append(' ');
            m_out.appendff("{}", svg_num(m[i], 4));
        }
        m_out.appendff("\" result=\"{}\"/>", result_name);
    }

    ErrorOr<String> read_filter(String const& default_in, size_t depth)
    {
        // Security: Bound recursion depth to prevent stack exhaustion from crafted filter graphs.
        if (depth >= MAXIMUM_FILTER_RECURSION_DEPTH)
            return Error::from_string_literal("Filter graph exceeded maximum recursion depth");

        using FilterOperationType = Gfx::FFI::FilterOperationType;
        auto op = TRY(read_value<FilterOperationType>());

        switch (op) {
        case FilterOperationType::Arithmetic: {
            auto bg = TRY(read_optional_filter(default_in, depth));
            auto fg = TRY(read_optional_filter(default_in, depth));
            auto k1 = TRY(read_value<float>());
            auto k2 = TRY(read_value<float>());
            auto k3 = TRY(read_value<float>());
            auto k4 = TRY(read_value<float>());
            auto res = next_result();
            m_out.appendff("<feComposite in=\"{}\" in2=\"{}\" operator=\"arithmetic\" k1=\"{}\" k2=\"{}\" k3=\"{}\" k4=\"{}\" result=\"{}\"/>",
                fg, bg, svg_num(k1, 4), svg_num(k2, 4), svg_num(k3, 4), svg_num(k4, 4), res);
            return res;
        }
        case FilterOperationType::Compose: {
            // Serialized as (outer, inner): inner executes first, feeding outer.
            // Buffer outer into a temporary builder using a unique sentinel so inner's primitives are emitted first.
            auto inner_sentinel = MUST(String::formatted("__INNER_{}__", m_next_result++));
            StringBuilder outer_builder;
            String outer_result;
            {
                SVGFilterWriter outer_sub(m_bytes.slice(m_stream.offset()), outer_builder, [this](u64 id) { return m_encode_image_id(id); }, m_next_result);
                outer_result = TRY(outer_sub.read_filter(inner_sentinel, depth + 1));
                TRY(m_stream.discard(outer_sub.m_stream.offset()));
            }
            auto inner_res = TRY(read_filter(default_in, depth + 1));
            auto outer_str = TRY(outer_builder.to_string());
            auto patched = TRY(outer_str.replace(inner_sentinel.bytes_as_string_view(), inner_res.bytes_as_string_view(), ReplaceMode::All));
            m_out.append(patched);
            return outer_result;
        }
        case FilterOperationType::Blend: {
            auto bg = TRY(read_optional_filter(default_in, depth));
            auto fg = TRY(read_optional_filter(default_in, depth));
            auto mode = TRY(read_value<Gfx::CompositingAndBlendingOperator>());
            auto res = next_result();
            // Emit Porter-Duff compositing operators natively via <feComposite> rather than dropping them to normal.
            switch (mode) {
            case Gfx::CompositingAndBlendingOperator::Clear:
                m_out.appendff("<feComposite in=\"{}\" in2=\"{}\" operator=\"arithmetic\" k1=\"0\" k2=\"0\" k3=\"0\" k4=\"0\" result=\"{}\"/>", fg, bg, res);
                return res;
            case Gfx::CompositingAndBlendingOperator::Copy:
                m_out.appendff("<feComposite in=\"{}\" in2=\"{}\" operator=\"arithmetic\" k1=\"0\" k2=\"1\" k3=\"0\" k4=\"0\" result=\"{}\"/>", fg, bg, res);
                return res;
            case Gfx::CompositingAndBlendingOperator::SourceOver:
                m_out.appendff("<feComposite in=\"{}\" in2=\"{}\" operator=\"over\" result=\"{}\"/>", fg, bg, res);
                return res;
            case Gfx::CompositingAndBlendingOperator::SourceIn:
                m_out.appendff("<feComposite in=\"{}\" in2=\"{}\" operator=\"in\" result=\"{}\"/>", fg, bg, res);
                return res;
            case Gfx::CompositingAndBlendingOperator::SourceOut:
                m_out.appendff("<feComposite in=\"{}\" in2=\"{}\" operator=\"out\" result=\"{}\"/>", fg, bg, res);
                return res;
            case Gfx::CompositingAndBlendingOperator::SourceATop:
                m_out.appendff("<feComposite in=\"{}\" in2=\"{}\" operator=\"atop\" result=\"{}\"/>", fg, bg, res);
                return res;
            case Gfx::CompositingAndBlendingOperator::DestinationOver:
                m_out.appendff("<feComposite in=\"{}\" in2=\"{}\" operator=\"over\" result=\"{}\"/>", bg, fg, res);
                return res;
            case Gfx::CompositingAndBlendingOperator::DestinationIn:
                m_out.appendff("<feComposite in=\"{}\" in2=\"{}\" operator=\"in\" result=\"{}\"/>", bg, fg, res);
                return res;
            case Gfx::CompositingAndBlendingOperator::DestinationOut:
                m_out.appendff("<feComposite in=\"{}\" in2=\"{}\" operator=\"out\" result=\"{}\"/>", bg, fg, res);
                return res;
            case Gfx::CompositingAndBlendingOperator::DestinationATop:
                m_out.appendff("<feComposite in=\"{}\" in2=\"{}\" operator=\"atop\" result=\"{}\"/>", bg, fg, res);
                return res;
            case Gfx::CompositingAndBlendingOperator::Xor:
                m_out.appendff("<feComposite in=\"{}\" in2=\"{}\" operator=\"xor\" result=\"{}\"/>", fg, bg, res);
                return res;
            default:
                break;
            }
            auto mode_str = blend_mode_to_css(mode);
            if (mode_str.is_empty())
                mode_str = "normal"sv;
            m_out.appendff("<feBlend in=\"{}\" in2=\"{}\" mode=\"{}\" result=\"{}\"/>", fg, bg, mode_str, res);
            return res;
        }
        case FilterOperationType::Flood: {
            auto color = Gfx::Color::from_bgra(TRY(read_value<u32>()));
            auto opacity = TRY(read_value<float>());
            float alpha = (color.alpha() / 255.0f) * opacity;
            auto res = next_result();
            m_out.appendff("<feFlood flood-color=\"{}\" flood-opacity=\"{}\" result=\"{}\"/>", format_hex_color(color), svg_num(alpha, 4), res);
            return res;
        }
        case FilterOperationType::DisplacementMap: {
            auto color_in = TRY(read_optional_filter(default_in, depth));
            auto disp_in = TRY(read_optional_filter(default_in, depth));
            auto scale = TRY(read_value<float>());
            auto x_sel = TRY(read_value<Gfx::FFI::ChannelSelector>());
            auto y_sel = TRY(read_value<Gfx::FFI::ChannelSelector>());
            auto ch = [](Gfx::FFI::ChannelSelector s) -> char {
                switch (s) {
                case Gfx::FFI::ChannelSelector::Red:
                    return 'R';
                case Gfx::FFI::ChannelSelector::Green:
                    return 'G';
                case Gfx::FFI::ChannelSelector::Blue:
                    return 'B';
                case Gfx::FFI::ChannelSelector::Alpha:
                    return 'A';
                }
                return 'A';
            };
            auto res = next_result();
            m_out.appendff("<feDisplacementMap in=\"{}\" in2=\"{}\" scale=\"{}\" xChannelSelector=\"{}\" yChannelSelector=\"{}\" result=\"{}\"/>",
                color_in, disp_in, svg_num(scale), ch(x_sel), ch(y_sel), res);
            return res;
        }
        case FilterOperationType::DropShadow: {
            auto dx = TRY(read_value<float>());
            auto dy = TRY(read_value<float>());
            auto radius = TRY(read_value<float>());
            auto color = Gfx::Color::from_bgra(TRY(read_value<u32>()));
            auto input = TRY(read_optional_filter(default_in, depth));
            auto res = next_result();
            m_out.appendff("<feDropShadow in=\"{}\" dx=\"{}\" dy=\"{}\" stdDeviation=\"{}\" flood-color=\"{}\" flood-opacity=\"{}\" result=\"{}\"/>",
                input, svg_num(dx), svg_num(dy), svg_num(radius), format_hex_color(color), svg_num(color.alpha() / 255.0f, 4), res);
            return res;
        }
        case FilterOperationType::Blur: {
            auto rx = TRY(read_value<float>());
            auto ry = TRY(read_value<float>());
            (void)TRY(read_value<bool>());
            auto input = TRY(read_optional_filter(default_in, depth));
            auto res = next_result();
            m_out.appendff("<feGaussianBlur in=\"{}\" stdDeviation=\"{} {}\" result=\"{}\"/>", input, svg_num(rx), svg_num(ry), res);
            return res;
        }
        case FilterOperationType::ColorFilter: {
            auto type = TRY(read_value<Gfx::ColorFilterType>());
            auto a = TRY(read_value<float>());
            auto input = TRY(read_optional_filter(default_in, depth));
            auto res = next_result();
            switch (type) {
            case Gfx::ColorFilterType::Grayscale: {
                float m[20] = {
                    0.2126f + 0.7874f * (1 - a), 0.7152f - 0.7152f * (1 - a), 0.0722f - 0.0722f * (1 - a), 0, 0,
                    0.2126f - 0.2126f * (1 - a), 0.7152f + 0.2848f * (1 - a), 0.0722f - 0.0722f * (1 - a), 0, 0,
                    0.2126f - 0.2126f * (1 - a), 0.7152f - 0.7152f * (1 - a), 0.0722f + 0.9278f * (1 - a), 0, 0,
                    0, 0, 0, 1, 0
                };
                emit_color_matrix(input, res, m);
                return res;
            }
            case Gfx::ColorFilterType::Brightness: {
                float m[20] = { a, 0, 0, 0, 0, 0, a, 0, 0, 0, 0, 0, a, 0, 0, 0, 0, 0, 1, 0 };
                emit_color_matrix(input, res, m);
                return res;
            }
            case Gfx::ColorFilterType::Contrast: {
                float intercept = -0.5f * a + 0.5f;
                float m[20] = { a, 0, 0, 0, intercept, 0, a, 0, 0, intercept, 0, 0, a, 0, intercept, 0, 0, 0, 1, 0 };
                emit_color_matrix(input, res, m);
                return res;
            }
            case Gfx::ColorFilterType::Invert: {
                float m[20] = { 1 - 2 * a, 0, 0, 0, a, 0, 1 - 2 * a, 0, 0, a, 0, 0, 1 - 2 * a, 0, a, 0, 0, 0, 1, 0 };
                emit_color_matrix(input, res, m);
                return res;
            }
            case Gfx::ColorFilterType::Opacity: {
                float m[20] = { 1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, a, 0 };
                emit_color_matrix(input, res, m);
                return res;
            }
            case Gfx::ColorFilterType::Sepia: {
                float m[20] = {
                    0.393f + 0.607f * (1 - a), 0.769f - 0.769f * (1 - a), 0.189f - 0.189f * (1 - a), 0, 0,
                    0.349f - 0.349f * (1 - a), 0.686f + 0.314f * (1 - a), 0.168f - 0.168f * (1 - a), 0, 0,
                    0.272f - 0.272f * (1 - a), 0.534f - 0.534f * (1 - a), 0.131f + 0.869f * (1 - a), 0, 0,
                    0, 0, 0, 1, 0
                };
                emit_color_matrix(input, res, m);
                return res;
            }
            case Gfx::ColorFilterType::Saturate: {
                m_out.appendff("<feColorMatrix in=\"{}\" type=\"saturate\" values=\"{}\" result=\"{}\"/>", input, svg_num(a, 4), res);
                return res;
            }
            default:
                return input;
            }
        }
        case FilterOperationType::ColorMatrix: {
            float m[20];
            for (auto& entry : m)
                entry = TRY(read_value<float>());
            auto input = TRY(read_optional_filter(default_in, depth));
            auto res = next_result();
            emit_color_matrix(input, res, m);
            return res;
        }
        case FilterOperationType::ColorTable: {
            auto a = TRY(read_optional_color_table());
            auto r = TRY(read_optional_color_table());
            auto g = TRY(read_optional_color_table());
            auto b = TRY(read_optional_color_table());
            auto input = TRY(read_optional_filter(default_in, depth));
            auto res = next_result();
            m_out.appendff("<feComponentTransfer in=\"{}\" result=\"{}\">", input, res);
            auto emit_func = [&](StringView tag, ReadonlyBytes table) {
                if (table.is_empty())
                    return;
                m_out.appendff("<{} type=\"table\" tableValues=\"", tag);
                for (size_t i = 0; i < table.size(); ++i) {
                    if (i > 0)
                        m_out.append(' ');
                    m_out.appendff("{}", svg_num(table[i] / 255.0f, 4));
                }
                m_out.append("\"/>"sv);
            };
            emit_func("feFuncR"sv, r);
            emit_func("feFuncG"sv, g);
            emit_func("feFuncB"sv, b);
            emit_func("feFuncA"sv, a);
            m_out.append("</feComponentTransfer>"sv);
            return res;
        }
        case FilterOperationType::Saturate: {
            auto sat = TRY(read_value<float>());
            auto input = TRY(read_optional_filter(default_in, depth));
            auto res = next_result();
            m_out.appendff("<feColorMatrix in=\"{}\" type=\"saturate\" values=\"{}\" result=\"{}\"/>", input, svg_num(sat, 4), res);
            return res;
        }
        case FilterOperationType::HueRotate: {
            auto angle = TRY(read_value<float>());
            auto input = TRY(read_optional_filter(default_in, depth));
            auto res = next_result();
            m_out.appendff("<feColorMatrix in=\"{}\" type=\"hueRotate\" values=\"{}\" result=\"{}\"/>", input, svg_num(angle), res);
            return res;
        }
        case FilterOperationType::Image: {
            auto image_id = TRY(read_value<u64>());
            (void)TRY(read_value<i32>());
            (void)TRY(read_value<i32>());
            (void)TRY(read_value<i32>());
            (void)TRY(read_value<i32>());
            auto dx = TRY(read_value<float>());
            auto dy = TRY(read_value<float>());
            auto dw = TRY(read_value<float>());
            auto dh = TRY(read_value<float>());
            (void)TRY(read_value<Gfx::ScalingMode>());
            auto res = next_result();
            if (auto uri = m_encode_image_id(image_id); uri.has_value()) {
                m_out.appendff("<feImage href=\"{}\" x=\"{}\" y=\"{}\" width=\"{}\" height=\"{}\" preserveAspectRatio=\"none\" result=\"{}\"/>",
                    *uri, svg_num(dx), svg_num(dy), svg_num(dw), svg_num(dh), res);
                return res;
            }
            return default_in;
        }
        case FilterOperationType::Merge: {
            auto count = TRY(read_value<u32>());
            // Security: Each merge input consumes at least one byte in the stream; reject impossible counts before allocating.
            if (count > m_bytes.size() - m_stream.offset())
                return Error::from_string_literal("Filter merge input count exceeds stream size");
            Vector<String> inputs;
            TRY(inputs.try_ensure_capacity(count));
            for (u32 i = 0; i < count; ++i)
                inputs.unchecked_append(TRY(read_optional_filter(default_in, depth)));
            auto res = next_result();
            m_out.appendff("<feMerge result=\"{}\">", res);
            for (auto const& in : inputs)
                m_out.appendff("<feMergeNode in=\"{}\"/>", in);
            m_out.append("</feMerge>"sv);
            return res;
        }
        case FilterOperationType::Offset: {
            auto dx = TRY(read_value<float>());
            auto dy = TRY(read_value<float>());
            auto input = TRY(read_optional_filter(default_in, depth));
            auto res = next_result();
            m_out.appendff("<feOffset in=\"{}\" dx=\"{}\" dy=\"{}\" result=\"{}\"/>", input, svg_num(dx), svg_num(dy), res);
            return res;
        }
        case FilterOperationType::Erode:
        case FilterOperationType::Dilate: {
            auto rx = TRY(read_value<float>());
            auto ry = TRY(read_value<float>());
            auto input = TRY(read_optional_filter(default_in, depth));
            auto res = next_result();
            auto op_name = op == FilterOperationType::Erode ? "erode"sv : "dilate"sv;
            m_out.appendff("<feMorphology in=\"{}\" operator=\"{}\" radius=\"{} {}\" result=\"{}\"/>", input, op_name, svg_num(rx), svg_num(ry), res);
            return res;
        }
        case FilterOperationType::Turbulence: {
            auto type = TRY(read_value<Gfx::FFI::TurbulenceType>());
            auto bfx = TRY(read_value<float>());
            auto bfy = TRY(read_value<float>());
            auto octaves = TRY(read_value<i32>());
            auto seed = TRY(read_value<float>());
            (void)TRY(read_value<i32>());
            (void)TRY(read_value<i32>());
            auto res = next_result();
            auto type_str = type == Gfx::FFI::TurbulenceType::FractalNoise ? "fractalNoise"sv : "turbulence"sv;
            m_out.appendff("<feTurbulence type=\"{}\" baseFrequency=\"{} {}\" numOctaves=\"{}\" seed=\"{}\" result=\"{}\"/>",
                type_str, svg_num(bfx, 4), svg_num(bfy, 4), octaves, svg_num(seed), res);
            return res;
        }
        case FilterOperationType::ColorSpaceConversion: {
            (void)TRY(read_value<Gfx::InterpolationColorSpace>());
            (void)TRY(read_value<Gfx::InterpolationColorSpace>());
            return read_optional_filter(default_in, depth);
        }
        default:
            return Error::from_string_literal("Unsupported filter operation");
        }
    }

    ReadonlyBytes m_bytes;
    FixedMemoryStream m_stream;
    StringBuilder& m_out;
    Function<Optional<String>(u64)> m_encode_image_id;
    u32 m_owned_next_result { 1 };
    u32& m_next_result;
};

} // namespace

struct DisplayListPlayerSVG::PainterCallbacks {
    static DisplayListPlayerSVG& player(void* context) { return *static_cast<DisplayListPlayerSVG*>(context); }

    static RustFFI::FfiRasterPainter for_player(DisplayListPlayerSVG& player)
    {
        return {
            .context = &player,
            .canvas_matrix = [](void* context) -> Gfx::FloatMatrix4x4 { return PainterCallbacks::player(context).canvas_matrix(); },
            .set_matrix = [](void* context, Gfx::FloatMatrix4x4 const* matrix) { PainterCallbacks::player(context).set_matrix(*matrix); },
            .would_be_fully_clipped_by_painter = [](void* context, Gfx::IntRect rect) -> bool { return PainterCallbacks::player(context).would_be_fully_clipped_by_painter(rect); },
            .device_clip_bounds = [](void* context) -> Gfx::IntRect { return PainterCallbacks::player(context).device_clip_bounds(); },
            .push_clip = [](void* context, ReplayClip const* clip) { PainterCallbacks::player(context).push_clip(*clip); },
            .push_clip_path = [](void* context, Gfx::FFI::PathGeometryData const* path, u64 path_identity, Gfx::WindingRule winding_rule) { PainterCallbacks::player(context).push_clip_path(Gfx::PathData::from_ffi(*path), path_identity, winding_rule); },
            .push_layer = [](void* context, ReplayLayer const* layer) { PainterCallbacks::player(context).push_layer(*layer); },
            .push_mask = [](void* context, ReplayMask const* mask, ReplayLayer const* backdrop) { PainterCallbacks::player(context).push_mask(*mask, backdrop); },
            .begin_mask_content = [](void* context, ReplayMask const* mask) { PainterCallbacks::player(context).begin_mask_content(*mask); },
            .pop_mask = [](void* context) { PainterCallbacks::player(context).pop_mask(); },
            .pop = [](void* context) { PainterCallbacks::player(context).pop(); },
            .push_device_space_plane_clip = [](void* context, Gfx::FloatVector3 const* vertices, size_t vertex_count) { PainterCallbacks::player(context).push_device_space_plane_clip({ vertices, vertex_count }); },
            .push_transform = [](void* context, Gfx::AffineTransform const* transform) { PainterCallbacks::player(context).push_transform(*transform); },
            .push_clip_path_bytes = [](void* context, u8 const* path_bytes, size_t path_bytes_size, Gfx::WindingRule winding_rule, Compositing::ClipMode mode) { PainterCallbacks::player(context).push_clip_path_bytes({ path_bytes, path_bytes_size }, winding_rule, mode); },
            .play_command = [](void* context, DisplayListCommandType command_type, u8 const* command, u8 const* payload, size_t payload_size) { PainterCallbacks::player(context).play_command_bytes(command_type, command, { payload, payload_size }); },
            .fill_rect = [](void* context, RustFFI::ResolvedFillRect const* fill) { PainterCallbacks::player(context).fill_rect(*fill); },
            .fill_rect_with_rounded_corners = [](void* context, RustFFI::ResolvedFillRectWithRoundedCorners const* fill) { PainterCallbacks::player(context).fill_rect_with_rounded_corners(*fill); },
            .paint_scrollbar = [](void* context, PresentedScrollbar const* scrollbar) { PainterCallbacks::player(context).paint_scrollbar(*scrollbar); },
            .draw_composited_context = [](void* context, RustFFI::CompositedContextDraw const* draw) { PainterCallbacks::player(context).draw_composited_context(*draw); },
            .begin_isolated_group = [](void* context, RustFFI::IsolatedGroup const* group) { PainterCallbacks::player(context).begin_isolated_group(*group); },
            .begin_isolated_group_mask = [](void* context, Gfx::MaskKind kind) { PainterCallbacks::player(context).begin_isolated_group_mask(kind); },
            .end_isolated_group_mask = [](void* context) { PainterCallbacks::player(context).end_isolated_group_mask(); },
            .end_isolated_group = [](void* context) { PainterCallbacks::player(context).end_isolated_group(); },
            .begin_tile_raster = [](void* context, RustFFI::TileRaster const* tile) -> bool { return PainterCallbacks::player(context).begin_tile_raster(*tile); },
            .end_tile_raster = [](void* context) { PainterCallbacks::player(context).end_tile_raster(); },
            .begin_vector_image = [](void* context, RustFFI::VectorImagePlacement const* placement, bool requires_direct_replay) { return PainterCallbacks::player(context).begin_vector_image(*placement, requires_direct_replay); },
            .end_vector_image = [](void* context) { PainterCallbacks::player(context).end_vector_image(); },
            .draw_surface = [](void* context, RustFFI::SurfaceDraw const* draw) { PainterCallbacks::player(context).draw_surface(*draw); },
        };
    }
};

DisplayListPlayerSVG::DisplayListPlayerSVG(Gfx::IntRect capture_rect, double device_pixel_ratio)
    : m_capture_rect(capture_rect)
    // Security: Guard against non-finite or extreme DPR values that would serialize as NaN/inf in SVG attributes.
    , m_device_pixel_ratio(isfinite(device_pixel_ratio) && device_pixel_ratio >= 0.1 && device_pixel_ratio <= 16.0 ? device_pixel_ratio : 1.0)
{
    m_state_stack.append(StateFrame {
        .ctm = Gfx::FloatMatrix4x4::identity(),
        .device_clip_bounds = capture_rect.to_type<float>(),
        .open_groups = 0,
        .opened_group_start_offset = {},
        .opened_group_end_offset = 0,
        .opened_group_buffer_depth = 0,
    });
}

bool DisplayListPlayerSVG::check_output_budget(size_t additional_bytes)
{
    if (m_exceeded_output_limit)
        return false;
    size_t total = m_defs.length() + m_body.length();
    for (auto const& group : m_buffered_groups)
        total += group.content_buffer.length() + group.mask_buffer.length();
    if (additional_bytes > MAXIMUM_SVG_OUTPUT_BYTES || total > MAXIMUM_SVG_OUTPUT_BYTES - additional_bytes) {
        m_exceeded_output_limit = true;
        return false;
    }
    return true;
}

DisplayListPlayerSVG::~DisplayListPlayerSVG() = default;

RustFFI::FfiRasterPainter DisplayListPlayerSVG::begin_painting(DrawnFonts const& fonts, DrawnImageFrames const* image_frames, OwnedCanvasSurfaces const* canvas_surfaces, CurrentVideoFrame current_video_frame)
{
    m_resource_stack.append(ResourceScope {
        .fonts = &fonts,
        .image_frames = image_frames,
        .canvas_surfaces = canvas_surfaces,
        .current_video_frame = move(current_video_frame),
    });
    return PainterCallbacks::for_player(*this);
}

void DisplayListPlayerSVG::end_painting()
{
    VERIFY(!m_resource_stack.is_empty());
    m_resource_stack.take_last();
}

ErrorOr<ByteBuffer> DisplayListPlayerSVG::finish_svg()
{
    VERIFY(m_resource_stack.is_empty());
    VERIFY(m_buffered_groups.is_empty());
    while (m_state_stack.size() > 1)
        pop_state_and_close_groups();

    if (!check_output_budget())
        return Error::from_string_literal("SVG screenshot exceeded maximum output size");

    double css_width = m_capture_rect.width() / m_device_pixel_ratio;
    double css_height = m_capture_rect.height() / m_device_pixel_ratio;

    StringBuilder svg;
    svg.appendff("<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"{}\" height=\"{}\" viewBox=\"0 0 {} {}\">\n",
        svg_num(css_width), svg_num(css_height), svg_num(css_width), svg_num(css_height));

    if (!m_defs.is_empty()) {
        svg.append("<defs>\n"sv);
        svg.append(m_defs.string_view());
        svg.append("\n</defs>\n"sv);
    }

    double inv_dpr = 1.0 / m_device_pixel_ratio;
    bool needs_scale = fabs(m_device_pixel_ratio - 1.0) > 1e-4;
    bool needs_translate = m_capture_rect.x() != 0 || m_capture_rect.y() != 0;
    if (needs_scale || needs_translate) {
        svg.append("<g transform=\""sv);
        if (needs_scale)
            svg.appendff("scale({})", svg_num(inv_dpr, 6));
        if (needs_scale && needs_translate)
            svg.append(' ');
        if (needs_translate)
            svg.appendff("translate({} {})", -m_capture_rect.x(), -m_capture_rect.y());
        svg.append("\">\n"sv);
        svg.append(m_body.string_view());
        svg.append("\n</g>\n"sv);
    } else {
        svg.append(m_body.string_view());
        svg.append('\n');
    }

    svg.append("</svg>\n"sv);
    return ByteBuffer::copy(svg.string_view().bytes());
}

ErrorOr<Core::AnonymousBuffer> DisplayListPlayerSVG::finish_svg_buffer()
{
    auto bytes = TRY(finish_svg());
    auto buffer = TRY(Core::AnonymousBuffer::create_with_size(bytes.size()));
    if (!bytes.is_empty())
        memcpy(buffer.data<void>(), bytes.data(), bytes.size());
    return buffer;
}

StringBuilder& DisplayListPlayerSVG::current_output()
{
    if (!m_buffered_groups.is_empty()) {
        auto& group = m_buffered_groups.last();
        return group.writing_mask ? group.mask_buffer : group.content_buffer;
    }
    return m_body;
}

String DisplayListPlayerSVG::next_id(StringView prefix)
{
    return MUST(String::formatted("{}{}", prefix, m_next_def_id++));
}

String DisplayListPlayerSVG::intern_def(StringView prefix, StringView tag, StringView body_after_id)
{
    if (m_exceeded_output_limit)
        return next_id(prefix);

    // Security: Bound the deduplication table's memory so huge unique paths/filters cannot double peak memory usage.
    constexpr size_t maximum_dedup_def_bytes = 4096;
    constexpr size_t maximum_dedup_def_entries = 4096;
    bool should_cache = body_after_id.length() <= maximum_dedup_def_bytes;
    Optional<String> key;
    if (should_cache) {
        key = MUST(String::formatted("<{}{}", tag, body_after_id));
        if (auto existing = m_dedup_defs.get(*key); existing.has_value())
            return *existing;
    }

    auto id = next_id(prefix);
    if (!check_output_budget(tag.length() + id.bytes().size() + body_after_id.length() + 8))
        return id;
    m_defs.appendff("<{} id=\"{}\"{}", tag, id, body_after_id);
    if (key.has_value() && m_dedup_defs.size() < maximum_dedup_def_entries)
        m_dedup_defs.set(key.release_value(), id);
    return id;
}

void DisplayListPlayerSVG::push_state_copy()
{
    auto copy = current_state();
    copy.open_groups = 0;
    copy.opened_group_start_offset.clear();
    copy.opened_group_end_offset = 0;
    copy.opened_group_buffer_depth = 0;
    m_state_stack.append(copy);
}

void DisplayListPlayerSVG::open_tracked_group(Function<void(StringBuilder&)> const& write_open_tag)
{
    auto& out = current_output();
    auto& state = current_state();
    size_t start_offset = out.length();
    write_open_tag(out);
    if (state.open_groups == 0) {
        state.opened_group_start_offset = start_offset;
        state.opened_group_end_offset = out.length();
        state.opened_group_buffer_depth = m_buffered_groups.size();
    } else {
        state.opened_group_start_offset.clear();
    }
    state.open_groups += 1;
}

void DisplayListPlayerSVG::pop_state_and_close_groups()
{
    VERIFY(m_state_stack.size() > 1);
    auto frame = m_state_stack.take_last();
    auto& out = current_output();
    if (frame.open_groups == 1
        && frame.opened_group_start_offset.has_value()
        && m_buffered_groups.size() == frame.opened_group_buffer_depth
        && out.length() == frame.opened_group_end_offset) {
        out.trim(out.length() - *frame.opened_group_start_offset);
        return;
    }
    for (size_t i = 0; i < frame.open_groups; ++i)
        out.append("</g>"sv);
}

void DisplayListPlayerSVG::append_transform_attr(StringBuilder& out, Gfx::FloatMatrix4x4 const& matrix) const
{
    if (matrix_is_identity(matrix))
        return;
    auto affine = Gfx::extract_2d_affine_transform(matrix);
    if (affine.is_identity_or_translation()) {
        out.appendff(" transform=\"translate({} {})\"", svg_num(affine.e()), svg_num(affine.f()));
        return;
    }
    out.appendff(" transform=\"matrix({} {} {} {} {} {})\"",
        svg_num(affine.a(), 4), svg_num(affine.b(), 4), svg_num(affine.c(), 4), svg_num(affine.d(), 4),
        svg_num(affine.e()), svg_num(affine.f()));
}

void DisplayListPlayerSVG::append_current_transform_attr(StringBuilder& out) const
{
    append_transform_attr(out, current_state().ctm);
}

void DisplayListPlayerSVG::append_blend_style_attr(StringBuilder& out, Gfx::CompositingAndBlendingOperator op) const
{
    auto css = blend_mode_to_css(op);
    if (!css.is_empty())
        out.appendff(" style=\"mix-blend-mode:{}\"", css);
}

void DisplayListPlayerSVG::append_color_attrs(StringBuilder& out, StringView prop, Color color) const
{
    if (color.alpha() == 0) {
        out.appendff(" {}=\"none\"", prop);
        return;
    }
    out.appendff(" {}=\"{}\"", prop, format_hex_color(color));
    if (color.alpha() < 255)
        out.appendff(" {}-opacity=\"{}\"", prop, svg_num(color.alpha() / 255.0f, 4));
}

ReadonlySpan<Color> DisplayListPlayerSVG::gradient_colors(DisplayListGradientColorStops color_stops) const
{
    return inline_objects<Color>(color_stops.colors);
}

ReadonlySpan<float> DisplayListPlayerSVG::gradient_positions(DisplayListGradientColorStops color_stops) const
{
    return inline_objects<float>(color_stops.positions);
}

String DisplayListPlayerSVG::define_clip_path_rect(Gfx::FloatRect const& rect, Gfx::CornerRadii const& radii, Gfx::FloatMatrix4x4 const& matrix)
{
    StringBuilder body;
    body.append('>');
    if (!radii.has_any_radius() && matrix_has_perspective(matrix)) {
        if (auto projected_d = projected_rect_svg_path(matrix, rect); projected_d.has_value()) {
            body.appendff("<path d=\"{}\"/></clipPath>", *projected_d);
            return intern_def("cp"sv, "clipPath"sv, body.string_view());
        }
    }
    if (radii.has_any_radius()) {
        StringBuilder path;
        append_rounded_rect_path(path, rect, radii);
        body.appendff("<path d=\"{}\"", path.string_view());
        append_transform_attr(body, matrix);
        body.append("/>"sv);
    } else {
        body.appendff("<rect x=\"{}\" y=\"{}\" width=\"{}\" height=\"{}\"",
            svg_num(rect.x()), svg_num(rect.y()), svg_num(max(0.0f, rect.width())), svg_num(max(0.0f, rect.height())));
        append_transform_attr(body, matrix);
        body.append("/>"sv);
    }
    body.append("</clipPath>"sv);
    return intern_def("cp"sv, "clipPath"sv, body.string_view());
}

String DisplayListPlayerSVG::define_clip_path_data(StringView path_d, Gfx::WindingRule winding_rule, Gfx::FloatMatrix4x4 const& matrix)
{
    StringBuilder body;
    body.appendff("><path d=\"{}\"", path_d);
    if (winding_rule == Gfx::WindingRule::EvenOdd)
        body.append(" clip-rule=\"evenodd\""sv);
    append_transform_attr(body, matrix);
    body.append("/></clipPath>"sv);
    return intern_def("cp"sv, "clipPath"sv, body.string_view());
}

String DisplayListPlayerSVG::define_difference_mask(Function<void(StringBuilder&)> const& emit_cutout)
{
    auto b = m_capture_rect;
    StringBuilder body;
    body.appendff(" maskUnits=\"userSpaceOnUse\" x=\"{}\" y=\"{}\" width=\"{}\" height=\"{}\">"
                  "<rect x=\"{}\" y=\"{}\" width=\"{}\" height=\"{}\" fill=\"#ffffff\"/>",
        b.x(), b.y(), b.width(), b.height(), b.x(), b.y(), b.width(), b.height());
    emit_cutout(body);
    body.append("</mask>"sv);
    return intern_def("dm"sv, "mask"sv, body.string_view());
}

String DisplayListPlayerSVG::define_difference_mask_rect(Gfx::FloatRect const& rect, Gfx::CornerRadii const& radii, Gfx::FloatMatrix4x4 const& matrix)
{
    return define_difference_mask([&](StringBuilder& defs) {
        if (radii.has_any_radius()) {
            StringBuilder path;
            append_rounded_rect_path(path, rect, radii);
            defs.appendff("<path d=\"{}\" fill=\"#000000\"", path.string_view());
        } else {
            defs.appendff("<rect x=\"{}\" y=\"{}\" width=\"{}\" height=\"{}\" fill=\"#000000\"",
                svg_num(rect.x()), svg_num(rect.y()), svg_num(max(0.0f, rect.width())), svg_num(max(0.0f, rect.height())));
        }
        append_transform_attr(defs, matrix);
        defs.append("/>"sv);
    });
}

String DisplayListPlayerSVG::define_difference_mask_path(StringView path_d, Gfx::WindingRule winding_rule, Gfx::FloatMatrix4x4 const& matrix)
{
    return define_difference_mask([&](StringBuilder& defs) {
        defs.appendff("<path d=\"{}\" fill=\"#000000\"", path_d);
        if (winding_rule == Gfx::WindingRule::EvenOdd)
            defs.append(" fill-rule=\"evenodd\""sv);
        append_transform_attr(defs, matrix);
        defs.append("/>"sv);
    });
}

Optional<String> DisplayListPlayerSVG::define_blur_filter_for_radius(float blur_radius)
{
    if (blur_radius <= 0.0f || !check_output_budget())
        return {};
    float sigma = blur_radius * 0.5f;
    // Use userSpaceOnUse spanning the capture rect (inflated for blur) so large blurs on thin elements are not clipped.
    int pad = static_cast<int>(ceilf(sigma * 3.0f)) + 8;
    auto b = m_capture_rect.inflated(pad * 2, pad * 2);
    StringBuilder body;
    body.appendff(" filterUnits=\"userSpaceOnUse\" x=\"{}\" y=\"{}\" width=\"{}\" height=\"{}\">"
                  "<feGaussianBlur stdDeviation=\"{} {}\"/></filter>",
        b.x(), b.y(), b.width(), b.height(), svg_num(sigma), svg_num(sigma));
    return intern_def("fl"sv, "filter"sv, body.string_view());
}

Optional<String> DisplayListPlayerSVG::define_filter_from_bytes(ReadonlyBytes filter_bytes)
{
    if (filter_bytes.is_empty() || !check_output_budget())
        return {};

    StringBuilder primitives;
    SVGFilterWriter writer(filter_bytes, primitives, [this](u64 image_id) -> Optional<String> {
        auto const* registered = try_image_frame(ImageFrameResourceId { image_id });
        if (!registered)
            return {};
        auto bitmap = registered->frame().bitmap_sharing_pixels();
        return encode_bitmap_data_uri(*bitmap);
    });
    auto final_result = writer.write_graph();
    if (!final_result.has_value() || primitives.is_empty() || !check_output_budget(primitives.length()))
        return {};

    // Use userSpaceOnUse spanning the capture rect (with generous padding) so filters on thin elements are not clipped.
    static constexpr int FILTER_USER_SPACE_PADDING = 256;
    auto b = m_capture_rect.inflated(FILTER_USER_SPACE_PADDING * 2, FILTER_USER_SPACE_PADDING * 2);
    StringBuilder body;
    body.appendff(" filterUnits=\"userSpaceOnUse\" x=\"{}\" y=\"{}\" width=\"{}\" height=\"{}\">{}</filter>",
        b.x(), b.y(), b.width(), b.height(), primitives.string_view());
    return intern_def("fl"sv, "filter"sv, body.string_view());
}

Optional<String> DisplayListPlayerSVG::encode_bitmap_data_uri(Gfx::Bitmap const& bitmap)
{
    if (bitmap.width() <= 0 || bitmap.height() <= 0 || !check_output_budget())
        return {};

    size_t area = static_cast<size_t>(bitmap.width()) * static_cast<size_t>(bitmap.height());
    ByteBuffer encoded_bytes;
    StringView mime_type = "image/png"sv;

    // Encode large fully-opaque bitmaps (photos, video frames, opaque canvases) as JPEG to shrink SVGs by 5-10x.
    // For medium opaque bitmaps (64x64..256x256), compare PNG vs JPEG so crisp flat UI graphics stay lossless when smaller.
    constexpr size_t min_jpeg_pixels = 64 * 64;
    constexpr size_t max_compare_png_pixels = 256 * 256;
    if (area >= min_jpeg_pixels && bitmap_is_fully_opaque(bitmap)) {
        AllocatingMemoryStream jpeg_stream;
        if (!Gfx::JPEGWriter::encode(jpeg_stream, bitmap, { .icc_data = {}, .quality = 88 }).is_error()) {
            if (auto jpeg_bytes = jpeg_stream.read_until_eof(); !jpeg_bytes.is_error()) {
                encoded_bytes = jpeg_bytes.release_value();
                mime_type = "image/jpeg"sv;
            }
        }
        if (area <= max_compare_png_pixels || encoded_bytes.is_empty()) {
            if (auto png_bytes = Gfx::PNGWriter::encode(bitmap); !png_bytes.is_error()) {
                if (encoded_bytes.is_empty() || png_bytes.value().size() <= encoded_bytes.size()) {
                    encoded_bytes = png_bytes.release_value();
                    mime_type = "image/png"sv;
                }
            }
        }
    } else {
        auto png_bytes = Gfx::PNGWriter::encode(bitmap);
        if (png_bytes.is_error())
            return {};
        encoded_bytes = png_bytes.release_value();
    }

    if (encoded_bytes.is_empty())
        return {};

    // Base64 expands bytes by ~4/3; check budget before allocating the base64 string.
    size_t estimated_uri_bytes = ((encoded_bytes.size() + 2) / 3) * 4 + 32;
    if (!check_output_budget(estimated_uri_bytes))
        return {};
    auto base64 = AK::encode_base64(encoded_bytes.bytes());
    if (base64.is_error())
        return {};
    return MUST(String::formatted("data:{};base64,{}", mime_type, base64.value()));
}

Optional<DisplayListPlayerSVG::ImageDef> DisplayListPlayerSVG::ensure_image_def(ImageFrameResourceId frame_id)
{
    if (!check_output_budget())
        return {};
    auto const* registered = try_image_frame(frame_id);
    if (!registered)
        return {};
    ImageDefKey key { reinterpret_cast<FlatPtr>(resources().image_frames), frame_id.value() };
    if (auto existing = m_image_defs.get(key); existing.has_value())
        return *existing;

    auto const& frame = registered->frame();
    auto bitmap = frame.bitmap_sharing_pixels();
    auto data_uri = encode_bitmap_data_uri(*bitmap);
    if (!data_uri.has_value() || !check_output_budget(data_uri->bytes().size()))
        return {};

    auto id = next_id("im"sv);
    m_defs.appendff("<image id=\"{}\" width=\"{}\" height=\"{}\" preserveAspectRatio=\"none\" href=\"{}\"/>",
        id, frame.width(), frame.height(), *data_uri);
    ImageDef def { id, frame.width(), frame.height() };
    m_image_defs.set(key, def);
    return def;
}

void DisplayListPlayerSVG::emit_bitmap_image(Gfx::Bitmap const& bitmap, Gfx::FloatRect const& dst_rect, Optional<Gfx::FloatRect> const& src_rect, Gfx::CompositingAndBlendingOperator blend_mode)
{
    if (dst_rect.is_empty() || bitmap.width() <= 0 || bitmap.height() <= 0)
        return;

    if (matrix_has_perspective(current_state().ctm)) {
        auto src = src_rect.value_or(bitmap.rect().to_type<float>());
        emit_perspective_rasterized(dst_rect, blend_mode, [&](SkCanvas& canvas) {
            auto image = Gfx::sk_image_from_bitmap(bitmap, {});
            if (!image)
                return;
            SkPaint paint;
            paint.setAntiAlias(true);
            canvas.drawImageRect(image, Gfx::to_skia_rect(src), Gfx::to_skia_rect(dst_rect), SkSamplingOptions(SkFilterMode::kLinear, SkMipmapMode::kLinear), &paint, SkCanvas::kStrict_SrcRectConstraint);
        });
        return;
    }

    RefPtr<Gfx::Bitmap const> source_bitmap = bitmap;
    if (src_rect.has_value()) {
        auto crop = Gfx::enclosing_int_rect(*src_rect).intersected(bitmap.rect());
        if (crop.is_empty())
            return;
        if (crop != bitmap.rect()) {
            auto cropped = bitmap.cropped(crop);
            if (cropped.is_error())
                return;
            source_bitmap = cropped.release_value();
        }
    }

    auto data_uri = encode_bitmap_data_uri(*source_bitmap);
    if (!data_uri.has_value())
        return;

    auto& out = current_output();
    out.appendff("<image x=\"{}\" y=\"{}\" width=\"{}\" height=\"{}\" preserveAspectRatio=\"none\" href=\"{}\"",
        svg_num(dst_rect.x()), svg_num(dst_rect.y()), svg_num(dst_rect.width()), svg_num(dst_rect.height()), *data_uri);
    append_current_transform_attr(out);
    append_blend_style_attr(out, blend_mode);
    out.append("/>"sv);
}

void DisplayListPlayerSVG::emit_perspective_rasterized(Gfx::FloatRect const& local_bounds, Gfx::CompositingAndBlendingOperator blend_mode, Function<void(SkCanvas&)> const& draw)
{
    if (local_bounds.is_empty() || !check_output_budget())
        return;
    auto mapped = map_rect_through_matrix(current_state().ctm, local_bounds).inflated(2.0f, 2.0f);
    auto device_bounds = Gfx::enclosing_int_rect(mapped).intersected(m_capture_rect);
    if (device_bounds.is_empty()
        || static_cast<size_t>(device_bounds.width()) > MAXIMUM_SVG_RASTER_FALLBACK_DIMENSION
        || static_cast<size_t>(device_bounds.height()) > MAXIMUM_SVG_RASTER_FALLBACK_DIMENSION)
        return;

    auto bitmap_or_error = Gfx::Bitmap::create(Gfx::BitmapFormat::BGRA8888, Gfx::AlphaType::Premultiplied, device_bounds.size());
    if (bitmap_or_error.is_error())
        return;
    auto bitmap = bitmap_or_error.release_value();
    auto surface = Gfx::PaintingSurface::wrap_bitmap(*bitmap);
    auto& canvas = surface->canvas();
    canvas.clear(SK_ColorTRANSPARENT);
    canvas.translate(-device_bounds.x(), -device_bounds.y());
    canvas.concat(to_skia_perspective_matrix(current_state().ctm));
    draw(canvas);

    auto data_uri = encode_bitmap_data_uri(*bitmap);
    if (!data_uri.has_value())
        return;

    auto& out = current_output();
    out.appendff("<image x=\"{}\" y=\"{}\" width=\"{}\" height=\"{}\" preserveAspectRatio=\"none\" href=\"{}\"",
        device_bounds.x(), device_bounds.y(), device_bounds.width(), device_bounds.height(), *data_uri);
    append_blend_style_attr(out, blend_mode);
    out.append("/>"sv);
}

void DisplayListPlayerSVG::emit_painting_surface(Gfx::PaintingSurface const& painting_surface, Gfx::IntRect const& src_rect, Gfx::FloatRect const& dst_rect)
{
    if (dst_rect.is_empty() || src_rect.is_empty())
        return;
    auto clamped = src_rect.intersected(painting_surface.rect());
    if (clamped.is_empty())
        return;
    auto bitmap_or_error = Gfx::Bitmap::create(Gfx::BitmapFormat::BGRA8888, Gfx::AlphaType::Premultiplied, clamped.size());
    if (bitmap_or_error.is_error())
        return;
    auto bitmap = bitmap_or_error.release_value();
    painting_surface.read_into_bitmap(*bitmap, clamped.location());
    emit_bitmap_image(*bitmap, dst_rect, {}, Gfx::CompositingAndBlendingOperator::Normal);
}

void DisplayListPlayerSVG::emit_filled_rect_with_url(Gfx::FloatRect const& rect, StringView url_id, Gfx::CompositingAndBlendingOperator blend_mode)
{
    if (rect.is_empty())
        return;
    auto& out = current_output();
    out.appendff("<rect x=\"{}\" y=\"{}\" width=\"{}\" height=\"{}\" fill=\"url(#{})\"",
        svg_num(rect.x()), svg_num(rect.y()), svg_num(rect.width()), svg_num(rect.height()), url_id);
    append_current_transform_attr(out);
    append_blend_style_attr(out, blend_mode);
    out.append("/>"sv);
}

void DisplayListPlayerSVG::emit_buffered_group(BufferedGroup&& group)
{
    if (group.content_buffer.is_empty())
        return;

    Optional<String> mask_id;
    if (group.has_mask && !group.mask_buffer.is_empty()) {
        mask_id = next_id("mk"sv);
        auto b = m_capture_rect;
        m_defs.appendff("<mask id=\"{}\" maskUnits=\"userSpaceOnUse\" x=\"{}\" y=\"{}\" width=\"{}\" height=\"{}\" style=\"mask-type:{}\">{}</mask>",
            *mask_id, b.x(), b.y(), b.width(), b.height(),
            group.mask_kind == Gfx::MaskKind::Luminance ? "luminance"sv : "alpha"sv,
            group.mask_buffer.string_view());
    }

    bool needs_clip = !(matrix_is_axis_aligned_2d(group.entry_ctm)
        && map_rect_through_matrix(group.entry_ctm, group.clip_rect).contains(current_state().device_clip_bounds));
    Optional<String> clip_id;
    if (needs_clip)
        clip_id = define_clip_path_rect(group.clip_rect, {}, group.entry_ctm);

    auto& out = current_output();
    out.append("<g"sv);
    if (clip_id.has_value())
        out.appendff(" clip-path=\"url(#{})\"", *clip_id);
    if (group.opacity < 1.0f)
        out.appendff(" opacity=\"{}\"", svg_num(group.opacity, 4));
    if (group.filter_id.has_value())
        out.appendff(" filter=\"url(#{})\"", *group.filter_id);
    if (mask_id.has_value())
        out.appendff(" mask=\"url(#{})\"", *mask_id);
    append_blend_style_attr(out, group.blend_mode);
    out.append('>');
    out.append(group.content_buffer.string_view());
    out.append("</g>"sv);
}

Optional<String> DisplayListPlayerSVG::ensure_glyph_path_def(Gfx::Font const& gfx_font, float scale, u32 glyph_id)
{
    GlyphDefKey key { gfx_font.id(), bit_cast<u32>(scale), glyph_id };
    if (auto cached = m_glyph_defs.get(key); cached.has_value())
        return *cached;

    StringBuilder path_d;
    if (!gfx_font.append_glyph_svg_path(glyph_id, scale, path_d) || path_d.is_empty()) {
        m_glyph_defs.set(key, Optional<String> {});
        return {};
    }

    auto id = next_id("g"sv);
    m_defs.appendff("<path id=\"{}\" d=\"{}\"/>", id, path_d.string_view());
    m_glyph_defs.set(key, id);
    return id;
}

void DisplayListPlayerSVG::emit_rasterized_glyph_run(Gfx::Font const& gfx_font, float scale, ReadonlySpan<DisplayListGlyph> glyphs, Gfx::IntRect const& rect, Gfx::FloatPoint translation, Gfx::GlyphRunOrientation orientation, Color color, float stroke_width)
{
    if (glyphs.is_empty() || rect.is_empty())
        return;
    auto maybe_sk_font = Compositor::skia_font(gfx_font, scale, false);
    if (!maybe_sk_font.has_value())
        return;

    SkTextBlobBuilder builder;
    auto const& run = builder.allocRunPos(*maybe_sk_font, glyphs.size());
    auto font_ascent = gfx_font.pixel_metrics().ascent;
    for (size_t i = 0; i < glyphs.size(); ++i) {
        run.glyphs[i] = glyphs[i].glyph_id;
        run.pos[i * 2] = glyphs[i].position.x() * scale;
        run.pos[i * 2 + 1] = (glyphs[i].position.y() + font_ascent) * scale;
    }
    auto blob = builder.make();
    if (!blob)
        return;

    auto bounds = blob->bounds().makeOffset(translation.x(), translation.y());
    if (orientation != Gfx::GlyphRunOrientation::Horizontal) {
        auto rot = Gfx::to_skia_matrix(Gfx::extract_2d_affine_transform(vertical_glyph_run_rotation_matrix(rect, orientation)));
        bounds = rot.mapRect(bounds);
    }
    bounds.outset(max(2.0f, stroke_width), max(2.0f, stroke_width));
    auto int_bounds = Gfx::IntRect {
        static_cast<int>(floorf(bounds.left())),
        static_cast<int>(floorf(bounds.top())),
        static_cast<int>(ceilf(bounds.width())),
        static_cast<int>(ceilf(bounds.height())),
    };
    if (int_bounds.is_empty() || static_cast<size_t>(int_bounds.width()) > MAXIMUM_SVG_RASTER_FALLBACK_DIMENSION || static_cast<size_t>(int_bounds.height()) > MAXIMUM_SVG_RASTER_FALLBACK_DIMENSION)
        return;

    auto bitmap_or_error = Gfx::Bitmap::create(Gfx::BitmapFormat::BGRA8888, Gfx::AlphaType::Premultiplied, int_bounds.size());
    if (bitmap_or_error.is_error())
        return;
    auto bitmap = bitmap_or_error.release_value();
    auto surface = Gfx::PaintingSurface::wrap_bitmap(*bitmap);
    auto& canvas = surface->canvas();
    canvas.clear(SK_ColorTRANSPARENT);
    canvas.translate(-int_bounds.x(), -int_bounds.y());
    if (orientation != Gfx::GlyphRunOrientation::Horizontal)
        canvas.concat(Gfx::to_skia_matrix(Gfx::extract_2d_affine_transform(vertical_glyph_run_rotation_matrix(rect, orientation))));

    SkPaint paint;
    paint.setColor(Gfx::to_skia_color(color));
    paint.setAntiAlias(true);
    if (stroke_width > 0) {
        paint.setStyle(SkPaint::kStroke_Style);
        paint.setStrokeWidth(stroke_width);
        paint.setStrokeMiter(4);
    }
    canvas.drawTextBlob(blob.get(), translation.x(), translation.y(), paint);

    // Skip invisible/whitespace glyphs (e.g. spaces whose HarfBuzz draw produces no contours).
    bool has_visible_pixels = false;
    for (int y = 0; y < bitmap->height() && !has_visible_pixels; ++y) {
        auto const* row = bitmap->scanline(y);
        for (int x = 0; x < bitmap->width(); ++x) {
            if (row[x] != 0) {
                has_visible_pixels = true;
                break;
            }
        }
    }
    if (!has_visible_pixels)
        return;

    emit_bitmap_image(*bitmap, int_bounds.to_type<float>(), {}, Gfx::CompositingAndBlendingOperator::Normal);
}

void DisplayListPlayerSVG::play_command_bytes(DisplayListCommandType command_type, u8 const* command, ReadonlyBytes payload)
{
    if (!check_output_budget())
        return;
    TemporaryChange current_command_payload_change { m_current_command_payload, payload };
    switch (command_type) {
#define PLAY_DISPLAY_LIST_COMMAND(command_type)                                                  \
    case DisplayListCommandType::command_type:                                                   \
        play_command(read_display_list_object<command_type>({ command, sizeof(command_type) })); \
        break;
        ENUMERATE_DISPLAY_LIST_COMMANDS_PLAYED_AS_RECORDED(PLAY_DISPLAY_LIST_COMMAND)
#undef PLAY_DISPLAY_LIST_COMMAND
    default:
        VERIFY_NOT_REACHED();
    }
}

void DisplayListPlayerSVG::play_command(DrawGlyphRun const& command)
{
    auto glyphs = inline_objects<DisplayListGlyph>(command.glyphs);
    if (glyphs.is_empty() || command.color.alpha() == 0)
        return;

    auto const* gfx_font_ptr = try_font(command.font_id);
    if (!gfx_font_ptr || gfx_font_ptr->is_invisible())
        return;
    auto const& gfx_font = *gfx_font_ptr;

    if (gfx_font.is_emoji_font() || matrix_has_perspective(current_state().ctm)) {
        emit_rasterized_glyph_run(gfx_font, command.scale, glyphs, command.rect, command.translation, command.orientation, command.color, command.stroke_width);
        return;
    }

    auto effective_matrix = current_state().ctm;
    if (command.orientation != Gfx::GlyphRunOrientation::Horizontal)
        effective_matrix = effective_matrix * vertical_glyph_run_rotation_matrix(command.rect, command.orientation);

    auto font_ascent = gfx_font.pixel_metrics().ascent;
    bool has_any_vector = false;
    Vector<DisplayListGlyph> fallback_glyphs;

    StringBuilder uses;
    for (auto const& glyph : glyphs) {
        auto def_id = ensure_glyph_path_def(gfx_font, command.scale, glyph.glyph_id);
        if (!def_id.has_value()) {
            fallback_glyphs.append(glyph);
            continue;
        }
        has_any_vector = true;
        float gx = command.translation.x() + glyph.position.x() * command.scale;
        float gy = command.translation.y() + (glyph.position.y() + font_ascent) * command.scale;
        uses.appendff("<use href=\"#{}\" x=\"{}\" y=\"{}\"/>", *def_id, svg_num(gx), svg_num(gy));
    }

    if (has_any_vector) {
        auto& out = current_output();
        out.append("<g"sv);
        if (command.stroke_width > 0) {
            out.append(" fill=\"none\""sv);
            append_color_attrs(out, "stroke"sv, command.color);
            out.appendff(" stroke-width=\"{}\" stroke-miterlimit=\"4\"", svg_num(command.stroke_width));
        } else {
            append_color_attrs(out, "fill"sv, command.color);
            if (gfx_font.synthesis().bold) {
                float synthetic_stroke = max(0.35f, gfx_font.pixel_size() * command.scale * 0.03f);
                append_color_attrs(out, "stroke"sv, command.color);
                out.appendff(" stroke-width=\"{}\"", svg_num(synthetic_stroke));
            }
        }
        append_transform_attr(out, effective_matrix);
        out.append('>');
        out.append(uses.string_view());
        out.append("</g>"sv);
    }

    if (!fallback_glyphs.is_empty())
        emit_rasterized_glyph_run(gfx_font, command.scale, fallback_glyphs.span(), command.rect, command.translation, command.orientation, command.color, command.stroke_width);
}

void DisplayListPlayerSVG::fill_rect(RustFFI::ResolvedFillRect const& fill)
{
    if (fill.color.alpha() == 0 || fill.rect.is_empty() || !check_output_budget())
        return;
    auto& out = current_output();
    if (matrix_has_perspective(current_state().ctm)) {
        if (auto projected_d = projected_rect_svg_path(current_state().ctm, fill.rect.to_type<float>()); projected_d.has_value()) {
            out.appendff("<path d=\"{}\"", *projected_d);
            append_color_attrs(out, "fill"sv, fill.color);
            append_blend_style_attr(out, fill.compositing_and_blending_operator);
            out.append("/>"sv);
        }
        return;
    }
    out.appendff("<rect x=\"{}\" y=\"{}\" width=\"{}\" height=\"{}\"",
        fill.rect.x(), fill.rect.y(), fill.rect.width(), fill.rect.height());
    append_color_attrs(out, "fill"sv, fill.color);
    append_current_transform_attr(out);
    append_blend_style_attr(out, fill.compositing_and_blending_operator);
    out.append("/>"sv);
}

void DisplayListPlayerSVG::fill_rect_with_rounded_corners(RustFFI::ResolvedFillRectWithRoundedCorners const& fill)
{
    if (fill.color.alpha() == 0 || fill.rect.is_empty() || !check_output_budget())
        return;
    if (matrix_has_perspective(current_state().ctm)) {
        if (!fill.corner_radii.has_any_radius()) {
            if (auto projected_d = projected_rect_svg_path(current_state().ctm, fill.rect.to_type<float>()); projected_d.has_value()) {
                auto& out = current_output();
                out.appendff("<path d=\"{}\"", *projected_d);
                append_color_attrs(out, "fill"sv, fill.color);
                out.append("/>"sv);
            }
            return;
        }
        emit_perspective_rasterized(fill.rect.to_type<float>(), Gfx::CompositingAndBlendingOperator::Normal, [&](SkCanvas& canvas) {
            SkPaint paint;
            paint.setAntiAlias(true);
            paint.setColor(Gfx::to_skia_color(fill.color));
            SkVector radii[4] = {
                { static_cast<float>(fill.corner_radii.top_left.horizontal_radius), static_cast<float>(fill.corner_radii.top_left.vertical_radius) },
                { static_cast<float>(fill.corner_radii.top_right.horizontal_radius), static_cast<float>(fill.corner_radii.top_right.vertical_radius) },
                { static_cast<float>(fill.corner_radii.bottom_right.horizontal_radius), static_cast<float>(fill.corner_radii.bottom_right.vertical_radius) },
                { static_cast<float>(fill.corner_radii.bottom_left.horizontal_radius), static_cast<float>(fill.corner_radii.bottom_left.vertical_radius) },
            };
            SkRRect rrect;
            rrect.setRectRadii(Gfx::to_skia_rect(fill.rect), radii);
            canvas.drawRRect(rrect, paint);
        });
        return;
    }
    auto& out = current_output();
    if (!fill.corner_radii.has_any_radius()) {
        out.appendff("<rect x=\"{}\" y=\"{}\" width=\"{}\" height=\"{}\"",
            fill.rect.x(), fill.rect.y(), fill.rect.width(), fill.rect.height());
    } else {
        StringBuilder path;
        append_rounded_rect_path(path, fill.rect.to_type<float>(), fill.corner_radii);
        out.appendff("<path d=\"{}\"", path.string_view());
    }
    append_color_attrs(out, "fill"sv, fill.color);
    append_current_transform_attr(out);
    out.append("/>"sv);
}

void DisplayListPlayerSVG::play_command(PaintCaret const& command)
{
    if (command.color.alpha() == 0 || command.rect.is_empty())
        return;
    auto& out = current_output();
    out.appendff("<rect x=\"{}\" y=\"{}\" width=\"{}\" height=\"{}\"",
        command.rect.x(), command.rect.y(), command.rect.width(), command.rect.height());
    append_color_attrs(out, "fill"sv, command.color);
    append_current_transform_attr(out);
    out.append("/>"sv);
}

void DisplayListPlayerSVG::paint_scrollbar(PresentedScrollbar const& scrollbar)
{
    if (scrollbar.opacity <= 0.0f)
        return;

    auto& out = current_output();
    out.append("<g"sv);
    if (scrollbar.opacity < 1.0f)
        out.appendff(" opacity=\"{}\"", svg_num(scrollbar.opacity, 4));
    append_current_transform_attr(out);
    out.append('>');

    if (scrollbar.track_color.alpha() > 0 && !scrollbar.gutter_rect.is_empty()) {
        out.appendff("<rect x=\"{}\" y=\"{}\" width=\"{}\" height=\"{}\"",
            svg_num(scrollbar.gutter_rect.x()), svg_num(scrollbar.gutter_rect.y()),
            svg_num(scrollbar.gutter_rect.width()), svg_num(scrollbar.gutter_rect.height()));
        append_color_attrs(out, "fill"sv, scrollbar.track_color);
        out.append("/>"sv);
    }

    if (!scrollbar.thumb_rect.is_empty()) {
        float radius = min(scrollbar.thumb_rect.width(), scrollbar.thumb_rect.height()) * 0.5f;
        out.appendff("<rect x=\"{}\" y=\"{}\" width=\"{}\" height=\"{}\" rx=\"{}\" ry=\"{}\"",
            svg_num(scrollbar.thumb_rect.x()), svg_num(scrollbar.thumb_rect.y()),
            svg_num(scrollbar.thumb_rect.width()), svg_num(scrollbar.thumb_rect.height()),
            svg_num(radius), svg_num(radius));
        append_color_attrs(out, "fill"sv, scrollbar.thumb_color);
        if (scrollbar.thumb_outline_color.alpha() > 0) {
            append_color_attrs(out, "stroke"sv, scrollbar.thumb_outline_color);
            out.append(" stroke-width=\"1\""sv);
        }
        out.append("/>"sv);
    }

    out.append("</g>"sv);
}

void DisplayListPlayerSVG::draw_composited_context(RustFFI::CompositedContextDraw const& command)
{
    // Fallback when a nested context could not be replayed directly in vector mode.
    auto* painting_surface = static_cast<Gfx::PaintingSurface*>(command.surface);
    if (!painting_surface)
        return;
    emit_painting_surface(*painting_surface, Gfx::enclosing_int_rect(command.src_rect), command.dst_rect);
}

void DisplayListPlayerSVG::draw_surface(RustFFI::SurfaceDraw const& draw)
{
    auto* painting_surface = static_cast<Gfx::PaintingSurface*>(draw.surface);
    if (!painting_surface)
        return;
    emit_painting_surface(*painting_surface, draw.source_rect, draw.target_rect.to_type<float>());
}

void DisplayListPlayerSVG::play_command(DrawCanvas const& command)
{
    auto const* surfaces = resources().canvas_surfaces;
    if (!surfaces)
        return;
    auto* canvas_surface = surfaces->canvas_surface(command.canvas_id);
    if (!canvas_surface)
        return;
    emit_painting_surface(*canvas_surface, canvas_surface->rect(), command.dst_rect.to_type<float>());
}

void DisplayListPlayerSVG::play_command(DrawVideoFrame const& command)
{
    if (!resources().current_video_frame || command.dst_rect.is_empty())
        return;
    auto frame = resources().current_video_frame(command.video_sink_handle);
    if (!frame)
        return;

    auto image = sk_image_from_video_frame(*frame, nullptr);
    if (!image || image->width() <= 0 || image->height() <= 0)
        return;

    auto bitmap_or_error = Gfx::Bitmap::create(Gfx::BitmapFormat::BGRA8888, Gfx::AlphaType::Premultiplied, { image->width(), image->height() });
    if (bitmap_or_error.is_error())
        return;
    auto bitmap = bitmap_or_error.release_value();
    auto surface = Gfx::PaintingSurface::wrap_bitmap(*bitmap);
    surface->canvas().clear(SK_ColorTRANSPARENT);
    surface->canvas().drawImage(image.get(), 0, 0);
    emit_bitmap_image(*bitmap, command.dst_rect.to_type<float>(), {}, Gfx::CompositingAndBlendingOperator::Normal);
}

void DisplayListPlayerSVG::play_command(DrawScaledDecodedImageFrame const& command)
{
    if (command.dst_rect.is_empty())
        return;

    if (command.src_rect.has_value() || matrix_has_perspective(current_state().ctm)) {
        auto const* registered = try_image_frame(command.frame_id);
        if (!registered)
            return;
        auto bitmap = registered->frame().bitmap_sharing_pixels();
        emit_bitmap_image(*bitmap, command.dst_rect, command.src_rect, command.compositing_and_blending_operator);
        return;
    }

    auto image_def = ensure_image_def(command.frame_id);
    if (!image_def.has_value() || image_def->width <= 0 || image_def->height <= 0)
        return;

    float sx = command.dst_rect.width() / static_cast<float>(image_def->width);
    float sy = command.dst_rect.height() / static_cast<float>(image_def->height);
    Gfx::AffineTransform placement;
    placement.translate(command.dst_rect.x(), command.dst_rect.y());
    placement.scale(sx, sy);
    auto total = current_state().ctm * placement.to_matrix();

    auto& out = current_output();
    out.appendff("<use href=\"#{}\"", image_def->id);
    append_transform_attr(out, total);
    append_blend_style_attr(out, command.compositing_and_blending_operator);
    out.append("/>"sv);
}

void DisplayListPlayerSVG::play_command(DrawRepeatedDecodedImageFrame const& command)
{
    if (command.dst_rect.is_empty() || command.clip_rect.is_empty() || !resources().image_frames)
        return;

    auto image_def = ensure_image_def(command.frame_id);
    if (!image_def.has_value() || image_def->width <= 0 || image_def->height <= 0)
        return;

    auto tile_rect = command.dst_rect.to_type<float>();
    auto clip = command.clip_rect.to_type<float>();

    if (!command.repeat.x && !command.repeat.y) {
        auto clip_id = define_clip_path_rect(clip, {}, current_state().ctm);
        float sx = tile_rect.width() / static_cast<float>(image_def->width);
        float sy = tile_rect.height() / static_cast<float>(image_def->height);
        Gfx::AffineTransform placement;
        placement.translate(tile_rect.x(), tile_rect.y());
        placement.scale(sx, sy);
        auto& out = current_output();
        out.appendff("<g clip-path=\"url(#{})\"><use href=\"#{}\"", clip_id, image_def->id);
        append_transform_attr(out, current_state().ctm * placement.to_matrix());
        append_blend_style_attr(out, command.compositing_and_blending_operator);
        out.append("/></g>"sv);
        return;
    }

    auto pattern_id = next_id("pt"sv);
    float sx = tile_rect.width() / static_cast<float>(image_def->width);
    float sy = tile_rect.height() / static_cast<float>(image_def->height);
    m_defs.appendff("<pattern id=\"{}\" patternUnits=\"userSpaceOnUse\" x=\"{}\" y=\"{}\" width=\"{}\" height=\"{}\">"
                    "<use href=\"#{}\" transform=\"scale({} {})\"/></pattern>",
        pattern_id, svg_num(tile_rect.x()), svg_num(tile_rect.y()), svg_num(tile_rect.width()), svg_num(tile_rect.height()),
        image_def->id, svg_num(sx, 4), svg_num(sy, 4));

    auto fill_rect = clip;
    if (!command.repeat.x) {
        fill_rect.set_x(tile_rect.x());
        fill_rect.set_width(tile_rect.width());
    }
    if (!command.repeat.y) {
        fill_rect.set_y(tile_rect.y());
        fill_rect.set_height(tile_rect.height());
    }
    fill_rect.intersect(clip);
    emit_filled_rect_with_url(fill_rect, pattern_id, command.compositing_and_blending_operator);
}

void DisplayListPlayerSVG::play_command(DrawTiledDecodedImageFrame const& command)
{
    if (command.tile_rect.is_empty() || command.clip_rect.is_empty())
        return;
    auto const* registered = try_image_frame(command.frame_id);
    if (!registered)
        return;
    auto bitmap = registered->frame().bitmap_sharing_pixels();
    auto src_crop = Gfx::enclosing_int_rect(command.src_rect).intersected(bitmap->rect());
    if (src_crop.is_empty())
        return;
    RefPtr<Gfx::Bitmap const> tile_bitmap = bitmap;
    if (src_crop != bitmap->rect()) {
        auto cropped = bitmap->cropped(src_crop);
        if (cropped.is_error())
            return;
        tile_bitmap = cropped.release_value();
    }
    auto data_uri = encode_bitmap_data_uri(*tile_bitmap);
    if (!data_uri.has_value())
        return;

    float step_x = command.tile_step.width() > 0 ? command.tile_step.width() : command.tile_rect.width();
    float step_y = command.tile_step.height() > 0 ? command.tile_step.height() : command.tile_rect.height();
    if (step_x <= 0 || step_y <= 0)
        return;

    auto pattern_id = next_id("pt"sv);
    m_defs.appendff("<pattern id=\"{}\" patternUnits=\"userSpaceOnUse\" x=\"{}\" y=\"{}\" width=\"{}\" height=\"{}\">"
                    "<image width=\"{}\" height=\"{}\" preserveAspectRatio=\"none\" href=\"{}\"/></pattern>",
        pattern_id, svg_num(command.tile_rect.x()), svg_num(command.tile_rect.y()), svg_num(step_x), svg_num(step_y),
        svg_num(command.tile_rect.width()), svg_num(command.tile_rect.height()), *data_uri);

    auto clip = command.clip_rect.to_type<float>();
    auto fill_rect = clip;
    if (command.tile_count_x.has_value()) {
        fill_rect.set_x(command.tile_rect.x());
        fill_rect.set_width(*command.tile_count_x * step_x);
    }
    if (command.tile_count_y.has_value()) {
        fill_rect.set_y(command.tile_rect.y());
        fill_rect.set_height(*command.tile_count_y * step_y);
    }
    fill_rect.intersect(clip);
    emit_filled_rect_with_url(fill_rect, pattern_id, Gfx::CompositingAndBlendingOperator::Normal);
}

void DisplayListPlayerSVG::play_command(DrawRepeatedTile const& command)
{
    auto captured = exchange(m_tile_svg_for_next_command, {});
    if (!captured.has_value() || captured->size.is_empty() || command.dst_rect.is_empty() || command.clip_rect.is_empty())
        return;

    float step_x = command.tile_step.width() > 0 ? command.tile_step.width() : command.dst_rect.width();
    float step_y = command.tile_step.height() > 0 ? command.tile_step.height() : command.dst_rect.height();
    float sx = command.dst_rect.width() / static_cast<float>(captured->size.width());
    float sy = command.dst_rect.height() / static_cast<float>(captured->size.height());

    auto pattern_id = next_id("pt"sv);
    m_defs.appendff("<pattern id=\"{}\" patternUnits=\"userSpaceOnUse\" x=\"{}\" y=\"{}\" width=\"{}\" height=\"{}\">"
                    "<g transform=\"scale({} {})\">{}</g></pattern>",
        pattern_id, svg_num(command.dst_rect.x()), svg_num(command.dst_rect.y()), svg_num(step_x), svg_num(step_y),
        svg_num(sx, 4), svg_num(sy, 4), captured->markup);

    auto clip = command.clip_rect.to_type<float>();
    auto fill_rect = clip;
    if (!command.repeat.x) {
        fill_rect.set_x(command.dst_rect.x());
        fill_rect.set_width(command.dst_rect.width());
    }
    if (!command.repeat.y) {
        fill_rect.set_y(command.dst_rect.y());
        fill_rect.set_height(command.dst_rect.height());
    }
    fill_rect.intersect(clip);
    emit_filled_rect_with_url(fill_rect, pattern_id, command.compositing_and_blending_operator);
}

bool DisplayListPlayerSVG::begin_tile_raster(RustFFI::TileRaster const& tile)
{
    m_tile_svg_for_next_command.clear();
    if (tile.size.is_empty())
        return false;

    BufferedGroup group;
    group.kind = BufferedGroup::Kind::Tile;
    group.tile_size = tile.size;
    group.saved_state_depth = m_state_stack.size();
    m_buffered_groups.append(move(group));

    m_state_stack.append(StateFrame {
        .ctm = Gfx::FloatMatrix4x4::identity(),
        .device_clip_bounds = Gfx::FloatRect { 0, 0, static_cast<float>(tile.size.width()), static_cast<float>(tile.size.height()) },
        .open_groups = 0,
        .opened_group_start_offset = {},
        .opened_group_end_offset = 0,
        .opened_group_buffer_depth = 0,
    });
    return true;
}

void DisplayListPlayerSVG::end_tile_raster()
{
    auto group = m_buffered_groups.take_last();
    VERIFY(group.kind == BufferedGroup::Kind::Tile);
    while (m_state_stack.size() > group.saved_state_depth) {
        auto frame = m_state_stack.take_last();
        for (size_t i = 0; i < frame.open_groups; ++i)
            group.content_buffer.append("</g>"sv);
    }
    m_tile_svg_for_next_command = CapturedTileSVG {
        .size = group.tile_size,
        .markup = MUST(group.content_buffer.to_string()),
    };
}

void DisplayListPlayerSVG::play_command(PaintLinearGradient const& command)
{
    auto colors = gradient_colors(command.color_stops);
    auto positions = gradient_positions(command.color_stops);
    if (colors.is_empty() || command.gradient_rect.is_empty())
        return;

    auto rect = command.gradient_rect.to_type<float>();
    auto length = Gfx::calculate_gradient_length<float>(rect.size(), command.gradient_angle);
    auto rect_center = rect.center();
    auto start = rect_center.translated(0, (0.5f - command.first_stop_position) * length);
    auto end = start.translated(0, command.repeat_length * -length);

    if (matrix_has_perspective(current_state().ctm)) {
        emit_perspective_rasterized(rect, command.compositing_and_blending_operator, [&](SkCanvas& canvas) {
            Vector<SkColor4f> sk_colors;
            sk_colors.ensure_capacity(colors.size());
            for (auto c : colors)
                sk_colors.unchecked_append(Gfx::to_skia_color4f(c));
            SkPoint pts[2] = { Gfx::to_skia_point(start), Gfx::to_skia_point(end) };
            SkMatrix rot;
            rot.setRotate(command.gradient_angle, rect_center.x(), rect_center.y());
            SkGradient gradient {
                SkGradient::Colors { { sk_colors.data(), sk_colors.size() }, { positions.data(), positions.size() }, command.color_stops.repeating ? SkTileMode::kRepeat : SkTileMode::kClamp, SkColorSpace::MakeSRGB() },
                to_skia_gradient_interpolation(command.interpolation_method)
            };
            SkPaint paint;
            paint.setAntiAlias(true);
            paint.setShader(SkShaders::LinearGradient(pts, gradient, &rot));
            canvas.drawRect(Gfx::to_skia_rect(rect), paint);
        });
        return;
    }

    StringBuilder body;
    body.appendff(" gradientUnits=\"userSpaceOnUse\" x1=\"{}\" y1=\"{}\" x2=\"{}\" y2=\"{}\" spreadMethod=\"{}\" gradientTransform=\"rotate({} {} {})\">",
        svg_num(start.x()), svg_num(start.y()), svg_num(end.x()), svg_num(end.y()),
        command.color_stops.repeating ? "repeat"sv : "pad"sv,
        svg_num(command.gradient_angle), svg_num(rect_center.x()), svg_num(rect_center.y()));
    append_interpolated_gradient_stops(body, colors, positions, command.interpolation_method);
    body.append("</linearGradient>"sv);
    auto id = intern_def("lg"sv, "linearGradient"sv, body.string_view());

    emit_filled_rect_with_url(rect, id, command.compositing_and_blending_operator);
}

void DisplayListPlayerSVG::play_command(PaintRadialGradient const& command)
{
    auto colors = gradient_colors(command.color_stops);
    auto positions = gradient_positions(command.color_stops);
    if (colors.is_empty() || command.rect.is_empty())
        return;

    auto rect = command.rect.to_type<float>();
    auto center = command.center.translated(command.rect.location()).to_type<float>();
    auto size = command.size.to_type<float>();
    float radius = size.height();
    float aspect_ratio = radius > 0.0f ? (size.width() / radius) : 1.0f;
    float sx = isinf(aspect_ratio) || isnan(aspect_ratio) ? 1.0f : aspect_ratio;

    if (matrix_has_perspective(current_state().ctm)) {
        emit_perspective_rasterized(rect, command.compositing_and_blending_operator, [&](SkCanvas& canvas) {
            Vector<SkColor4f> sk_colors;
            sk_colors.ensure_capacity(colors.size());
            for (auto c : colors)
                sk_colors.unchecked_append(Gfx::to_skia_color4f(c));
            SkMatrix grad_mat;
            grad_mat.setScale(sx, 1.0f, center.x(), center.y());
            SkGradient gradient {
                SkGradient::Colors { { sk_colors.data(), sk_colors.size() }, { positions.data(), positions.size() }, command.color_stops.repeating ? SkTileMode::kRepeat : SkTileMode::kClamp, SkColorSpace::MakeSRGB() },
                to_skia_gradient_interpolation(command.interpolation_method)
            };
            SkPaint paint;
            paint.setAntiAlias(true);
            paint.setShader(SkShaders::RadialGradient(Gfx::to_skia_point(center), max(0.0f, radius), gradient, &grad_mat));
            canvas.drawRect(Gfx::to_skia_rect(rect), paint);
        });
        return;
    }

    StringBuilder body;
    body.appendff(" gradientUnits=\"userSpaceOnUse\" cx=\"{}\" cy=\"{}\" r=\"{}\" spreadMethod=\"{}\"",
        svg_num(center.x()), svg_num(center.y()), svg_num(max(0.0f, radius)),
        command.color_stops.repeating ? "repeat"sv : "pad"sv);
    if (fabsf(sx - 1.0f) > 1e-4f)
        body.appendff(" gradientTransform=\"translate({} {}) scale({} 1) translate({} {})\"",
            svg_num(center.x()), svg_num(center.y()), svg_num(sx, 4), svg_num(-center.x()), svg_num(-center.y()));
    body.append('>');
    append_interpolated_gradient_stops(body, colors, positions, command.interpolation_method);
    body.append("</radialGradient>"sv);
    auto id = intern_def("rg"sv, "radialGradient"sv, body.string_view());

    emit_filled_rect_with_url(rect, id, command.compositing_and_blending_operator);
}

void DisplayListPlayerSVG::play_command(PaintConicGradient const& command)
{
    // SVG has no native conic gradient; rasterize just this gradient rect and embed as PNG/JPEG.
    auto color_stop_colors = gradient_colors(command.color_stops);
    auto color_stop_positions = gradient_positions(command.color_stops);
    if (color_stop_colors.is_empty() || command.rect.is_empty())
        return;

    auto rect = command.rect;
    if (static_cast<size_t>(rect.width()) > MAXIMUM_SVG_RASTER_FALLBACK_DIMENSION || static_cast<size_t>(rect.height()) > MAXIMUM_SVG_RASTER_FALLBACK_DIMENSION)
        return;

    auto bitmap_or_error = Gfx::Bitmap::create(Gfx::BitmapFormat::BGRA8888, Gfx::AlphaType::Premultiplied, rect.size());
    if (bitmap_or_error.is_error())
        return;
    auto bitmap = bitmap_or_error.release_value();
    auto surface = Gfx::PaintingSurface::wrap_bitmap(*bitmap);
    auto& canvas = surface->canvas();
    canvas.clear(SK_ColorTRANSPARENT);

    Vector<SkColor4f> colors;
    colors.ensure_capacity(color_stop_colors.size());
    for (auto c : color_stop_colors)
        colors.unchecked_append(Gfx::to_skia_color4f(c));

    auto local_center = command.position.to_type<float>();
    SkMatrix matrix;
    matrix.setRotate(-90 + command.start_angle, local_center.x(), local_center.y());
    SkGradient gradient {
        SkGradient::Colors { { colors.data(), colors.size() }, { color_stop_positions.data(), color_stop_positions.size() }, SkTileMode::kRepeat, SkColorSpace::MakeSRGB() },
        to_skia_gradient_interpolation(command.interpolation_method)
    };
    auto start_degrees = command.first_stop_position * 360.0f;
    auto end_degrees = (command.first_stop_position + command.repeat_length) * 360.0f;
    auto shader = SkShaders::SweepGradient(Gfx::to_skia_point(local_center), start_degrees, end_degrees, gradient, &matrix);

    SkPaint paint;
    paint.setAntiAlias(true);
    paint.setShader(shader);
    canvas.drawRect(SkRect::MakeIWH(rect.width(), rect.height()), paint);

    emit_bitmap_image(*bitmap, rect.to_type<float>(), {}, command.compositing_and_blending_operator);
}

void DisplayListPlayerSVG::play_command(PaintOuterBoxShadow const& command)
{
    if (command.color.alpha() == 0 || command.shadow_rect.is_empty())
        return;

    auto mask_id = define_difference_mask_rect(command.device_content_rect.to_type<float>(), command.content_corner_radii, current_state().ctm);
    auto filter_id = define_blur_filter_for_radius(command.blur_radius);

    StringBuilder path;
    append_rounded_rect_path(path, command.shadow_rect.to_type<float>(), command.shadow_corner_radii);

    auto& out = current_output();
    out.appendff("<g mask=\"url(#{})\"><path d=\"{}\"", mask_id, path.string_view());
    append_color_attrs(out, "fill"sv, command.color);
    if (filter_id.has_value())
        out.appendff(" filter=\"url(#{})\"", *filter_id);
    append_current_transform_attr(out);
    out.append("/></g>"sv);
}

void DisplayListPlayerSVG::play_command(PaintInnerBoxShadow const& command)
{
    if (command.color.alpha() == 0 || command.device_content_rect.is_empty())
        return;

    auto clip_id = define_clip_path_rect(command.device_content_rect.to_type<float>(), command.content_corner_radii, current_state().ctm);
    auto filter_id = define_blur_filter_for_radius(command.blur_radius);

    StringBuilder ring_path;
    append_rounded_rect_path(ring_path, command.outer_shadow_rect.to_type<float>(), command.content_corner_radii);
    append_rounded_rect_path(ring_path, command.inner_shadow_rect.to_type<float>(), command.inner_shadow_corner_radii);

    auto& out = current_output();
    out.appendff("<g clip-path=\"url(#{})\"><path d=\"{}\" fill-rule=\"evenodd\"", clip_id, ring_path.string_view());
    append_color_attrs(out, "fill"sv, command.color);
    if (filter_id.has_value())
        out.appendff(" filter=\"url(#{})\"", *filter_id);
    append_current_transform_attr(out);
    out.append("/></g>"sv);
}

void DisplayListPlayerSVG::play_command(PaintPathBoxShadow const& command)
{
    if (command.color.alpha() == 0)
        return;

    auto shape_d = serialized_path_to_svg_d(inline_data(command.shape_path_data));
    if (shape_d.is_empty())
        return;

    auto filter_id = define_blur_filter_for_radius(command.blur_radius);

    auto& out = current_output();
    if (command.inner) {
        auto clip_id = define_clip_path_data(shape_d, Gfx::WindingRule::Nonzero, current_state().ctm);
        float margin = fabsf(command.spread_distance) + fabsf(command.offset.x()) + fabsf(command.offset.y()) + command.blur_radius * 2.0f + 4.0f;
        auto bounds = command.shape_path_bounding_rect.inflated(margin * 2.0f, margin * 2.0f);
        StringBuilder inverted;
        append_rounded_rect_path(inverted, bounds, {});
        inverted.append(shape_d);

        auto shifted_ctm = current_state().ctm * Gfx::AffineTransform().translate(command.offset.x(), command.offset.y()).to_matrix();
        out.appendff("<g clip-path=\"url(#{})\"><path d=\"{}\" fill-rule=\"evenodd\"", clip_id, inverted.string_view());
        append_color_attrs(out, "fill"sv, command.color);
        if (filter_id.has_value())
            out.appendff(" filter=\"url(#{})\"", *filter_id);
        append_transform_attr(out, shifted_ctm);
        out.append("/></g>"sv);
    } else {
        auto mask_id = define_difference_mask_path(shape_d, Gfx::WindingRule::Nonzero, current_state().ctm);
        auto shifted_ctm = current_state().ctm * Gfx::AffineTransform().translate(command.offset.x(), command.offset.y()).to_matrix();
        out.appendff("<g mask=\"url(#{})\"><path d=\"{}\"", mask_id, shape_d);
        append_color_attrs(out, "fill"sv, command.color);
        if (command.spread_distance > 0) {
            append_color_attrs(out, "stroke"sv, command.color);
            out.appendff(" stroke-width=\"{}\" stroke-linejoin=\"miter\"", svg_num(command.spread_distance * 2.0f));
        }
        if (filter_id.has_value())
            out.appendff(" filter=\"url(#{})\"", *filter_id);
        append_transform_attr(out, shifted_ctm);
        out.append("/></g>"sv);
    }
}

void DisplayListPlayerSVG::play_command(PaintTextShadow const& command)
{
    auto glyphs = inline_objects<DisplayListGlyph>(command.glyphs);
    auto layers = inline_objects<TextShadowLayer>(command.layers);
    if (glyphs.is_empty() || layers.is_empty())
        return;

    auto const* gfx_font_ptr = try_font(command.font_id);
    if (!gfx_font_ptr || gfx_font_ptr->is_invisible())
        return;
    auto const& gfx_font = *gfx_font_ptr;

    auto font_ascent = gfx_font.pixel_metrics().ascent;
    for (auto const& layer : layers) {
        if (layer.color.alpha() == 0)
            continue;

        auto filter_id = define_blur_filter_for_radius(layer.blur_radius);

        auto glyph_rect = command.rect.translated(layer.rounded_offset);
        auto glyph_translation = command.translation + layer.offset;
        auto effective_matrix = current_state().ctm;
        if (command.orientation != Gfx::GlyphRunOrientation::Horizontal)
            effective_matrix = effective_matrix * vertical_glyph_run_rotation_matrix(glyph_rect, command.orientation);

        StringBuilder uses;
        bool has_any = false;
        for (auto const& glyph : glyphs) {
            auto def_id = ensure_glyph_path_def(gfx_font, command.scale, glyph.glyph_id);
            if (!def_id.has_value())
                continue;
            has_any = true;
            float gx = glyph_translation.x() + glyph.position.x() * command.scale;
            float gy = glyph_translation.y() + (glyph.position.y() + font_ascent) * command.scale;
            uses.appendff("<use href=\"#{}\" x=\"{}\" y=\"{}\"/>", *def_id, svg_num(gx), svg_num(gy));
        }
        if (!has_any)
            continue;

        auto& out = current_output();
        out.append("<g"sv);
        append_color_attrs(out, "fill"sv, layer.color);
        if (filter_id.has_value())
            out.appendff(" filter=\"url(#{})\"", *filter_id);
        append_transform_attr(out, effective_matrix);
        out.append('>');
        out.append(uses.string_view());
        out.append("</g>"sv);
    }
}

void DisplayListPlayerSVG::play_command(FillRoundedRectRing const& command)
{
    if (command.color.alpha() == 0 || command.rect.is_empty())
        return;

    auto const& rect = command.rect;
    int top_width = clamp(command.top_width, 0, rect.height());
    int bottom_width = clamp(command.bottom_width, 0, rect.height() - top_width);
    int left_width = clamp(command.left_width, 0, rect.width());
    int right_width = clamp(command.right_width, 0, rect.width() - left_width);
    Gfx::IntRect inner_rect {
        rect.x() + left_width,
        rect.y() + top_width,
        rect.width() - left_width - right_width,
        rect.height() - top_width - bottom_width,
    };

    StringBuilder path;
    append_rounded_rect_path(path, rect.to_type<float>(), command.corner_radii);
    if (!inner_rect.is_empty()) {
        auto inner_corner = [](Gfx::CornerRadius const& outer, int h_edge, int v_edge) {
            return Gfx::CornerRadius {
                max(outer.horizontal_radius - h_edge, 0),
                max(outer.vertical_radius - v_edge, 0),
            };
        };
        Gfx::CornerRadii inner_radii {
            inner_corner(command.corner_radii.top_left, left_width, top_width),
            inner_corner(command.corner_radii.top_right, right_width, top_width),
            inner_corner(command.corner_radii.bottom_right, right_width, bottom_width),
            inner_corner(command.corner_radii.bottom_left, left_width, bottom_width),
        };
        append_rounded_rect_path(path, inner_rect.to_type<float>(), inner_radii);
    }

    auto& out = current_output();
    out.appendff("<path d=\"{}\" fill-rule=\"evenodd\"", path.string_view());
    append_color_attrs(out, "fill"sv, command.color);
    append_current_transform_attr(out);
    out.append("/>"sv);
}

Optional<String> DisplayListPlayerSVG::define_paint_style(DisplayListPaintStyle const& paint_style, Gfx::FloatRect const& bounding_rect)
{
    switch (paint_style.paint_style_type) {
    case DisplayListPaintStyleType::None:
        return {};
    case DisplayListPaintStyleType::LinearGradient: {
        auto colors = gradient_colors(paint_style.gradient.color_stops);
        auto positions = gradient_positions(paint_style.gradient.color_stops);
        if (colors.is_empty())
            return {};

        Gfx::AffineTransform matrix;
        matrix.translate(bounding_rect.x(), bounding_rect.y());
        if (paint_style.gradient.gradient_transform.has_value())
            matrix.multiply(paint_style.gradient.gradient_transform.value());

        StringBuilder body;
        body.appendff(" gradientUnits=\"userSpaceOnUse\" x1=\"{}\" y1=\"{}\" x2=\"{}\" y2=\"{}\" spreadMethod=\"{}\"",
            svg_num(paint_style.linear_gradient_start_point.x()), svg_num(paint_style.linear_gradient_start_point.y()),
            svg_num(paint_style.linear_gradient_end_point.x()), svg_num(paint_style.linear_gradient_end_point.y()),
            spread_method_to_svg(paint_style.gradient.spread_method));
        if (!matrix.is_identity())
            body.appendff(" gradientTransform=\"matrix({} {} {} {} {} {})\"",
                svg_num(matrix.a(), 4), svg_num(matrix.b(), 4), svg_num(matrix.c(), 4), svg_num(matrix.d(), 4),
                svg_num(matrix.e()), svg_num(matrix.f()));
        body.append('>');
        Gfx::GradientInterpolationMethod method {};
        method.type = Gfx::GradientInterpolationMethod::Type::Rectangular;
        method.rectangular_color_space = paint_style.gradient.color_space == Gfx::InterpolationColorSpace::LinearRGB
            ? Gfx::RectangularColorSpace::SrgbLinear
            : Gfx::RectangularColorSpace::Srgb;
        append_interpolated_gradient_stops(body, colors, positions, method);
        body.append("</linearGradient>"sv);
        return intern_def("lg"sv, "linearGradient"sv, body.string_view());
    }
    case DisplayListPaintStyleType::RadialGradient: {
        auto colors = gradient_colors(paint_style.gradient.color_stops);
        auto positions = gradient_positions(paint_style.gradient.color_stops);
        if (colors.is_empty())
            return {};

        Gfx::AffineTransform matrix;
        matrix.translate(bounding_rect.x(), bounding_rect.y());
        if (paint_style.gradient.gradient_transform.has_value())
            matrix.multiply(paint_style.gradient.gradient_transform.value());

        StringBuilder body;
        body.appendff(" gradientUnits=\"userSpaceOnUse\" fx=\"{}\" fy=\"{}\" fr=\"{}\" cx=\"{}\" cy=\"{}\" r=\"{}\" spreadMethod=\"{}\"",
            svg_num(paint_style.radial_gradient_start_center.x()), svg_num(paint_style.radial_gradient_start_center.y()), svg_num(max(0.0f, paint_style.radial_gradient_start_radius)),
            svg_num(paint_style.radial_gradient_end_center.x()), svg_num(paint_style.radial_gradient_end_center.y()), svg_num(max(0.0f, paint_style.radial_gradient_end_radius)),
            spread_method_to_svg(paint_style.gradient.spread_method));
        if (!matrix.is_identity())
            body.appendff(" gradientTransform=\"matrix({} {} {} {} {} {})\"",
                svg_num(matrix.a(), 4), svg_num(matrix.b(), 4), svg_num(matrix.c(), 4), svg_num(matrix.d(), 4),
                svg_num(matrix.e()), svg_num(matrix.f()));
        body.append('>');
        Gfx::GradientInterpolationMethod method {};
        method.type = Gfx::GradientInterpolationMethod::Type::Rectangular;
        method.rectangular_color_space = paint_style.gradient.color_space == Gfx::InterpolationColorSpace::LinearRGB
            ? Gfx::RectangularColorSpace::SrgbLinear
            : Gfx::RectangularColorSpace::Srgb;
        append_interpolated_gradient_stops(body, colors, positions, method);
        body.append("</radialGradient>"sv);
        return intern_def("rg"sv, "radialGradient"sv, body.string_view());
    }
    case DisplayListPaintStyleType::Pattern: {
        auto captured = exchange(m_tile_svg_for_next_command, {});
        if (!captured.has_value() || captured->size.is_empty() || paint_style.pattern_tile_rect.is_empty())
            return {};

        auto const& tile_rect = paint_style.pattern_tile_rect;
        float sx = tile_rect.width() / static_cast<float>(captured->size.width());
        float sy = tile_rect.height() / static_cast<float>(captured->size.height());

        auto id = next_id("pt"sv);
        m_defs.appendff("<pattern id=\"{}\" patternUnits=\"userSpaceOnUse\" x=\"{}\" y=\"{}\" width=\"{}\" height=\"{}\"",
            id, svg_num(tile_rect.x()), svg_num(tile_rect.y()), svg_num(tile_rect.width()), svg_num(tile_rect.height()));
        if (paint_style.pattern_transform.has_value()) {
            auto const& t = paint_style.pattern_transform.value();
            m_defs.appendff(" patternTransform=\"matrix({} {} {} {} {} {})\"",
                svg_num(t.a(), 4), svg_num(t.b(), 4), svg_num(t.c(), 4), svg_num(t.d(), 4),
                svg_num(t.e()), svg_num(t.f()));
        }
        m_defs.appendff("><g transform=\"scale({} {})\">{}</g></pattern>", svg_num(sx, 4), svg_num(sy, 4), captured->markup);
        return id;
    }
    }
    return {};
}

void DisplayListPlayerSVG::play_command(FillPath const& command)
{
    auto path_d = serialized_path_to_svg_d(inline_data(command.path_data));
    if (path_d.is_empty())
        return;

    auto& out = current_output();
    if (command.paint_kind == PathPaintKind::PaintStyle) {
        auto style_id = define_paint_style(command.paint_style, command.path_bounding_rect);
        if (!style_id.has_value())
            return;
        out.appendff("<path d=\"{}\" fill=\"url(#{})\"", path_d, *style_id);
        if (command.opacity < 1.0f)
            out.appendff(" fill-opacity=\"{}\"", svg_num(command.opacity, 4));
    } else {
        if (command.color.alpha() == 0)
            return;
        out.appendff("<path d=\"{}\"", path_d);
        append_color_attrs(out, "fill"sv, command.color);
    }
    if (command.winding_rule == Gfx::WindingRule::EvenOdd)
        out.append(" fill-rule=\"evenodd\""sv);
    if (command.should_anti_alias == Gfx::ShouldAntiAlias::No)
        out.append(" shape-rendering=\"crispEdges\""sv);
    append_current_transform_attr(out);
    append_blend_style_attr(out, command.compositing_and_blending_operator);
    out.append("/>"sv);
}

void DisplayListPlayerSVG::play_command(StrokePath const& command)
{
    auto path_d = serialized_path_to_svg_d(inline_data(command.path_data));
    if (path_d.is_empty() || command.thickness <= 0.0f)
        return;

    auto& out = current_output();
    if (command.paint_kind == PathPaintKind::PaintStyle) {
        auto style_id = define_paint_style(command.paint_style, command.path_bounding_rect);
        if (!style_id.has_value())
            return;
        out.appendff("<path d=\"{}\" fill=\"none\" stroke=\"url(#{})\"", path_d, *style_id);
        if (command.opacity < 1.0f)
            out.appendff(" stroke-opacity=\"{}\"", svg_num(command.opacity, 4));
    } else {
        if (command.color.alpha() == 0)
            return;
        out.appendff("<path d=\"{}\" fill=\"none\"", path_d);
        append_color_attrs(out, "stroke"sv, command.color);
    }
    out.appendff(" stroke-width=\"{}\" stroke-linecap=\"{}\" stroke-linejoin=\"{}\" stroke-miterlimit=\"{}\"",
        svg_num(command.thickness), cap_style_to_svg(command.cap_style), join_style_to_svg(command.join_style), svg_num(command.miter_limit));

    auto dash_array = inline_objects<float>(command.dash_array);
    if (!dash_array.is_empty()) {
        out.append(" stroke-dasharray=\""sv);
        for (size_t i = 0; i < dash_array.size(); ++i) {
            if (i > 0)
                out.append(' ');
            out.appendff("{}", svg_num(dash_array[i]));
        }
        out.append('"');
        if (command.dash_offset != 0.0f)
            out.appendff(" stroke-dashoffset=\"{}\"", svg_num(command.dash_offset));
    }
    if (command.should_anti_alias == Gfx::ShouldAntiAlias::No)
        out.append(" shape-rendering=\"crispEdges\""sv);
    append_current_transform_attr(out);
    out.append("/>"sv);
}

void DisplayListPlayerSVG::play_command(DrawEllipse const& command)
{
    if (command.color.alpha() == 0 || command.rect.is_empty() || command.thickness <= 0)
        return;
    float cx = command.rect.x() + command.rect.width() * 0.5f;
    float cy = command.rect.y() + command.rect.height() * 0.5f;
    float rx = command.rect.width() * 0.5f;
    float ry = command.rect.height() * 0.5f;
    auto& out = current_output();
    out.appendff("<ellipse cx=\"{}\" cy=\"{}\" rx=\"{}\" ry=\"{}\" fill=\"none\" stroke-width=\"{}\"",
        svg_num(cx), svg_num(cy), svg_num(rx), svg_num(ry), command.thickness);
    append_color_attrs(out, "stroke"sv, command.color);
    append_current_transform_attr(out);
    out.append("/>"sv);
}

void DisplayListPlayerSVG::play_command(DrawLine const& command)
{
    if (command.color.alpha() == 0 || command.thickness <= 0)
        return;

    float x1 = static_cast<float>(command.from.x());
    float y1 = static_cast<float>(command.from.y());
    float x2 = static_cast<float>(command.to.x());
    float y2 = static_cast<float>(command.to.y());
    float dx = x2 - x1;
    float dy = y2 - y1;
    float len = hypotf(dx, dy);

    auto& out = current_output();
    StringBuilder dash_attrs;
    switch (command.style) {
    case Gfx::LineStyle::Solid:
        break;
    case Gfx::LineStyle::Dotted: {
        if (len > 0) {
            float dot_count = max(1.0f, floorf(len / (static_cast<float>(command.thickness) * 2.0f)));
            float interval = len / dot_count;
            dash_attrs.appendff(" stroke-dasharray=\"0 {}\" stroke-linecap=\"round\"", svg_num(interval));
        }
        break;
    }
    case Gfx::LineStyle::Dashed: {
        if (len > 0) {
            float total = len + command.thickness;
            float dash_count = floorf(total / static_cast<float>(command.thickness) / 4.0f) * 2.0f + 1.0f;
            float interval = total / max(1.0f, dash_count);
            float ux = dx / len;
            float uy = dy / len;
            x1 -= ux * (command.thickness * 0.5f);
            y1 -= uy * (command.thickness * 0.5f);
            x2 += ux * (command.thickness * 0.5f);
            y2 += uy * (command.thickness * 0.5f);
            dash_attrs.appendff(" stroke-dasharray=\"{} {}\"", svg_num(interval), svg_num(interval));
        }
        break;
    }
    }

    if (matrix_has_perspective(current_state().ctm)) {
        auto p1 = project_point_through_matrix(current_state().ctm, x1, y1);
        auto p2 = project_point_through_matrix(current_state().ctm, x2, y2);
        if (!p1.has_value() || !p2.has_value())
            return;
        out.appendff("<line x1=\"{}\" y1=\"{}\" x2=\"{}\" y2=\"{}\" stroke-width=\"{}\"{}",
            svg_num(p1->x()), svg_num(p1->y()), svg_num(p2->x()), svg_num(p2->y()), command.thickness, dash_attrs.string_view());
        append_color_attrs(out, "stroke"sv, command.color);
        out.append("/>"sv);
        return;
    }

    out.appendff("<line x1=\"{}\" y1=\"{}\" x2=\"{}\" y2=\"{}\" stroke-width=\"{}\"{}",
        svg_num(x1), svg_num(y1), svg_num(x2), svg_num(y2), command.thickness, dash_attrs.string_view());
    append_color_attrs(out, "stroke"sv, command.color);
    append_current_transform_attr(out);
    out.append("/>"sv);
}

void DisplayListPlayerSVG::play_command(BackdropFilterRegion const&)
{
}

void DisplayListPlayerSVG::play_command(DrawRect const& command)
{
    if (command.color.alpha() == 0 || command.rect.is_empty())
        return;
    auto& out = current_output();
    out.appendff("<rect x=\"{}\" y=\"{}\" width=\"{}\" height=\"{}\" fill=\"none\" stroke-width=\"1\"",
        command.rect.x(), command.rect.y(), command.rect.width(), command.rect.height());
    append_color_attrs(out, "stroke"sv, command.color);
    append_current_transform_attr(out);
    out.append("/>"sv);
}

void DisplayListPlayerSVG::begin_isolated_group(RustFFI::IsolatedGroup const& group)
{
    BufferedGroup buffered;
    buffered.kind = BufferedGroup::Kind::IsolatedGroup;
    buffered.clip_rect = group.clip_rect;
    buffered.entry_ctm = current_state().ctm;
    buffered.opacity = group.opacity;
    buffered.blend_mode = group.compositing_and_blending_operator;
    if (group.filter_bytes_size > 0)
        buffered.filter_id = define_filter_from_bytes({ group.filter_bytes, group.filter_bytes_size });
    m_buffered_groups.append(move(buffered));
}

void DisplayListPlayerSVG::begin_isolated_group_mask(Gfx::MaskKind mask_kind)
{
    VERIFY(!m_buffered_groups.is_empty());
    auto& group = m_buffered_groups.last();
    group.has_mask = true;
    group.mask_kind = mask_kind;
    group.writing_mask = true;
}

void DisplayListPlayerSVG::end_isolated_group_mask()
{
    VERIFY(!m_buffered_groups.is_empty());
    m_buffered_groups.last().writing_mask = false;
}

void DisplayListPlayerSVG::end_isolated_group()
{
    auto group = m_buffered_groups.take_last();
    VERIFY(group.kind == BufferedGroup::Kind::IsolatedGroup);
    emit_buffered_group(move(group));
}

RustFFI::VectorImageReplay DisplayListPlayerSVG::begin_vector_image(RustFFI::VectorImagePlacement const& command, bool)
{
    if (command.rect.is_empty() || command.recorded_size.is_empty())
        return RustFFI::VectorImageReplay::Skipped;

    push_state_copy();
    auto clip_id = define_clip_path_rect(command.rect, {}, current_state().ctm);
    open_tracked_group([&](StringBuilder& out) {
        out.appendff("<g clip-path=\"url(#{})\">", clip_id);
    });

    auto mapped_rect = map_rect_through_matrix(current_state().ctm, command.rect);
    current_state().device_clip_bounds.intersect(mapped_rect);

    Gfx::AffineTransform placement;
    placement.translate(command.rect.x(), command.rect.y());
    placement.scale(command.rect.width() / static_cast<float>(command.recorded_size.width()),
        command.rect.height() / static_cast<float>(command.recorded_size.height()));
    current_state().ctm = current_state().ctm * placement.to_matrix();
    return RustFFI::VectorImageReplay::Directly;
}

void DisplayListPlayerSVG::end_vector_image()
{
    pop_state_and_close_groups();
}

void DisplayListPlayerSVG::push_clip(ReplayClip const& clip)
{
    push_state_copy();
    if (clip.mode == ClipMode::Difference) {
        auto mask_id = define_difference_mask_rect(clip.rect, clip.corner_radii, current_state().ctm);
        open_tracked_group([&](StringBuilder& out) {
            out.appendff("<g mask=\"url(#{})\">", mask_id);
        });
        return;
    }

    auto mapped = map_rect_through_matrix(current_state().ctm, clip.rect);
    // Elide redundant axis-aligned rectangular clips that already enclose the active clip bounds (e.g. root viewport clip).
    if (!clip.corner_radii.has_any_radius()
        && matrix_is_axis_aligned_2d(current_state().ctm)
        && mapped.contains(current_state().device_clip_bounds)) {
        return;
    }

    auto clip_id = define_clip_path_rect(clip.rect, clip.corner_radii, current_state().ctm);
    open_tracked_group([&](StringBuilder& out) {
        out.appendff("<g clip-path=\"url(#{})\">", clip_id);
    });
    current_state().device_clip_bounds.intersect(mapped);
}

void DisplayListPlayerSVG::push_clip_path(Gfx::PathData const& path, u64, Gfx::WindingRule winding_rule)
{
    push_state_copy();
    auto path_d = path_data_to_svg_d(path);
    if (path_d.is_empty())
        return;
    auto clip_id = define_clip_path_data(path_d, winding_rule, current_state().ctm);
    open_tracked_group([&](StringBuilder& out) {
        out.appendff("<g clip-path=\"url(#{})\">", clip_id);
    });
}

void DisplayListPlayerSVG::push_clip_path_bytes(ReadonlyBytes path_bytes, Gfx::WindingRule winding_rule, Compositing::ClipMode mode)
{
    push_state_copy();
    auto path_d = serialized_path_to_svg_d(path_bytes);
    if (path_d.is_empty())
        return;
    if (mode == ClipMode::Difference) {
        auto mask_id = define_difference_mask_path(path_d, winding_rule, current_state().ctm);
        open_tracked_group([&](StringBuilder& out) {
            out.appendff("<g mask=\"url(#{})\">", mask_id);
        });
    } else {
        auto clip_id = define_clip_path_data(path_d, winding_rule, current_state().ctm);
        open_tracked_group([&](StringBuilder& out) {
            out.appendff("<g clip-path=\"url(#{})\">", clip_id);
        });
    }
}

void DisplayListPlayerSVG::push_transform(Gfx::AffineTransform const& transform)
{
    push_state_copy();
    current_state().ctm = current_state().ctm * transform.to_matrix();
}

void DisplayListPlayerSVG::push_layer(ReplayLayer const& layer)
{
    push_state_copy();

    Optional<String> filter_id;
    if (layer.filter_bytes_size > 0)
        filter_id = define_filter_from_bytes({ layer.filter_bytes, layer.filter_bytes_size });

    auto blend_css = blend_mode_to_css(layer.blend_mode);
    bool needs_group = layer.opacity < 1.0f || !blend_css.is_empty() || filter_id.has_value();
    if (!needs_group)
        return;

    open_tracked_group([&](StringBuilder& out) {
        out.append("<g"sv);
        if (layer.opacity < 1.0f)
            out.appendff(" opacity=\"{}\"", svg_num(layer.opacity, 4));
        if (!blend_css.is_empty())
            out.appendff(" style=\"mix-blend-mode:{}\"", blend_css);
        if (filter_id.has_value())
            out.appendff(" filter=\"url(#{})\"", *filter_id);
        out.append('>');
    });
}

void DisplayListPlayerSVG::push_mask(ReplayMask const& mask, ReplayLayer const* backdrop)
{
    push_state_copy();

    BufferedGroup buffered;
    buffered.kind = BufferedGroup::Kind::Mask;
    buffered.clip_rect = mask.rect.to_type<float>();
    buffered.entry_ctm = current_state().ctm;
    buffered.mask_kind = mask.kind;
    if (backdrop) {
        buffered.opacity = backdrop->opacity;
        buffered.blend_mode = backdrop->blend_mode;
    }
    m_buffered_groups.append(move(buffered));
}

void DisplayListPlayerSVG::begin_mask_content(ReplayMask const& mask)
{
    VERIFY(!m_buffered_groups.is_empty());
    auto& group = m_buffered_groups.last();
    group.has_mask = true;
    group.mask_kind = mask.kind;
    group.writing_mask = true;
    push_state_copy();
}

void DisplayListPlayerSVG::pop_mask()
{
    pop_state_and_close_groups();
    auto group = m_buffered_groups.take_last();
    VERIFY(group.kind == BufferedGroup::Kind::Mask);
    emit_buffered_group(move(group));
    pop_state_and_close_groups();
}

void DisplayListPlayerSVG::pop()
{
    pop_state_and_close_groups();
}

void DisplayListPlayerSVG::push_device_space_plane_clip(ReadonlySpan<Gfx::FloatVector3> polygon_vertices)
{
    push_state_copy();
    if (polygon_vertices.is_empty() || !check_output_budget())
        return;

    StringBuilder path;
    for (size_t i = 0; i < polygon_vertices.size(); ++i) {
        auto const& v = polygon_vertices[i];
        path.appendff("{}{} {}", i == 0 ? "M"sv : "L"sv, svg_num(v.x()), svg_num(v.y()));
    }
    path.append('Z');

    auto clip_id = define_clip_path_data(path.string_view(), Gfx::WindingRule::Nonzero, Gfx::FloatMatrix4x4::identity());
    open_tracked_group([&](StringBuilder& out) {
        out.appendff("<g clip-path=\"url(#{})\">", clip_id);
    });
}

void DisplayListPlayerSVG::set_matrix(Gfx::FloatMatrix4x4 const& matrix)
{
    current_state().ctm = matrix;
}

Gfx::FloatMatrix4x4 DisplayListPlayerSVG::canvas_matrix() const
{
    return current_state().ctm;
}

bool DisplayListPlayerSVG::would_be_fully_clipped_by_painter(Gfx::IntRect rect) const
{
    if (rect.is_empty())
        return true;
    auto mapped = map_rect_through_matrix(current_state().ctm, rect.to_type<float>());
    return !mapped.intersects(current_state().device_clip_bounds);
}

Gfx::IntRect DisplayListPlayerSVG::device_clip_bounds() const
{
    return Gfx::enclosing_int_rect(current_state().device_clip_bounds);
}

}
