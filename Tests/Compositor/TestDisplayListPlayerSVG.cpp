/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/MemoryStream.h>
#include <AK/StringView.h>
#include <AK/Vector.h>
#include <Compositor/DisplayListPlayerSVG.h>
#include <Compositor/DrawnResources.h>
#include <Compositor/PaintingSurface.h>
#include <LibGfx/Bitmap.h>
#include <LibGfx/Color.h>
#include <LibGfx/ColorFilterType.h>
#include <LibGfx/CompositingAndBlendingOperator.h>
#include <LibGfx/CornerRadii.h>
#include <LibGfx/RustFFI.h>
#include <LibTest/TestCase.h>
#include <math.h>

namespace {

template<typename T>
void append_value(AllocatingMemoryStream& stream, T value)
{
    MUST(stream.write_value(value));
}

ByteBuffer take_bytes(AllocatingMemoryStream& stream)
{
    return MUST(stream.read_until_eof());
}

size_t count_occurrences(StringView haystack, StringView needle)
{
    size_t count = 0;
    size_t offset = 0;
    while (offset < haystack.length()) {
        auto pos = haystack.find(needle, offset);
        if (!pos.has_value())
            break;
        ++count;
        offset = *pos + needle.length();
    }
    return count;
}

Compositing::ReplayLayer make_filter_layer(ReadonlyBytes filter_bytes)
{
    return Compositing::ReplayLayer {
        .opacity = 1.0f,
        .blend_mode = Gfx::CompositingAndBlendingOperator::Normal,
        .can_draw_directly_for_lcd_text = false,
        .filter_bytes = filter_bytes.data(),
        .filter_bytes_size = filter_bytes.size(),
        .backdrop_filter_bytes = nullptr,
        .backdrop_filter_bytes_size = 0,
        .backdrop_region = {},
        .backdrop_corner_radii = {},
        .backdrop_base_color = Gfx::Color::Transparent,
        .backdrop_blur_edge = {},
        .filter_cache_key = 0,
        .content_bounds = {},
    };
}

}

TEST_CASE(basic_shapes_and_capture_rect_transform)
{
    Compositor::DisplayListPlayerSVG player({ 40, 20, 400, 200 }, 2.0);
    Compositor::DrawnFonts fonts;
    Compositor::DrawnImageFrames image_frames;

    auto painter = player.begin_painting(fonts, &image_frames, nullptr, {});
    Compositing::RustFFI::ResolvedFillRect fill_rect {
        .rect = { 50, 30, 100, 60 },
        .color = Gfx::Color(0xef, 0x44, 0x44, 0xff),
        .compositing_and_blending_operator = Gfx::CompositingAndBlendingOperator::Normal,
    };
    painter.fill_rect(painter.context, &fill_rect);

    Compositing::RustFFI::ResolvedFillRectWithRoundedCorners rounded {
        .rect = { 160, 40, 80, 50 },
        .color = Gfx::Color(0x22, 0xc5, 0x5e, 0x80),
        .corner_radii = {
            .top_left = { 8, 8 },
            .top_right = { 8, 8 },
            .bottom_right = { 8, 8 },
            .bottom_left = { 8, 8 },
        },
    };
    painter.fill_rect_with_rounded_corners(painter.context, &rounded);
    player.end_painting();

    auto bytes = MUST(player.finish_svg());
    StringView svg { bytes.bytes() };

    EXPECT(svg.contains("width=\"200\" height=\"100\" viewBox=\"0 0 200 100\""sv));
    EXPECT(svg.contains("transform=\"scale(0.5) translate(-40 -20)\""sv));
    EXPECT(svg.contains("<rect x=\"50\" y=\"30\" width=\"100\" height=\"60\" fill=\"#ef4444\"/>"sv));
    EXPECT(svg.contains("fill=\"#22c55e\""sv));
    EXPECT(svg.contains("fill-opacity="sv));
    EXPECT(svg.ends_with("</svg>\n"sv));
}

TEST_CASE(defs_deduplication_and_user_space_filter_bounds)
{
    Compositor::DisplayListPlayerSVG player({ 0, 0, 300, 200 }, 1.0);
    Compositor::DrawnFonts fonts;
    Compositor::DrawnImageFrames image_frames;

    // Serialize a single Gaussian blur filter node.
    AllocatingMemoryStream blur_stream;
    append_value(blur_stream, Gfx::FFI::FilterOperationType::Blur);
    append_value(blur_stream, 4.0f);
    append_value(blur_stream, 4.0f);
    append_value(blur_stream, false);
    append_value(blur_stream, false); // no nested input
    auto blur_bytes = take_bytes(blur_stream);

    Compositing::ReplayClip clip {
        .rect = { 10.0f, 10.0f, 120.0f, 80.0f },
        .corner_radii = {},
        .mode = Compositing::ClipMode::Intersect,
    };
    auto filter_layer = make_filter_layer(blur_bytes.bytes());
    Compositing::RustFFI::ResolvedFillRect rect {
        .rect = { 10, 10, 100, 2 }, // thin element that would clip under objectBoundingBox
        .color = Gfx::Color(0x3b, 0x82, 0xf6, 0xff),
        .compositing_and_blending_operator = Gfx::CompositingAndBlendingOperator::Normal,
    };

    auto painter = player.begin_painting(fonts, &image_frames, nullptr, {});
    for (int i = 0; i < 2; ++i) {
        painter.push_clip(painter.context, &clip);
        painter.push_layer(painter.context, &filter_layer);
        painter.fill_rect(painter.context, &rect);
        painter.pop(painter.context);
        painter.pop(painter.context);
    }
    player.end_painting();

    auto bytes = MUST(player.finish_svg());
    StringView svg { bytes.bytes() };

    EXPECT_EQ(count_occurrences(svg, "<clipPath "sv), 1u);
    EXPECT_EQ(count_occurrences(svg, "<filter "sv), 1u);
    EXPECT_EQ(count_occurrences(svg, "clip-path=\"url(#"sv), 2u);
    EXPECT_EQ(count_occurrences(svg, "filter=\"url(#"sv), 2u);
    EXPECT(svg.contains("filterUnits=\"userSpaceOnUse\""sv));
    EXPECT(svg.contains("<feGaussianBlur in=\"SourceGraphic\" stdDeviation=\"4 4\""sv));
}

TEST_CASE(filter_writer_compose_and_porter_duff_composite)
{
    Compositor::DisplayListPlayerSVG player({ 0, 0, 200, 200 }, 1.0);
    Compositor::DrawnFonts fonts;
    Compositor::DrawnImageFrames image_frames;

    // Compose(outer = Blend(SourceIn, bg = default, fg = Flood), inner = Blur(2, 2))
    AllocatingMemoryStream stream;
    append_value(stream, Gfx::FFI::FilterOperationType::Compose);
    // outer: Blend
    append_value(stream, Gfx::FFI::FilterOperationType::Blend);
    append_value(stream, false); // bg = default_in (the inner result via sentinel)
    append_value(stream, true);  // fg = Flood
    append_value(stream, Gfx::FFI::FilterOperationType::Flood);
    append_value(stream, Gfx::Color(0xff, 0x00, 0x00, 0xff).value());
    append_value(stream, 1.0f);
    append_value(stream, Gfx::CompositingAndBlendingOperator::SourceIn);
    // inner: Blur
    append_value(stream, Gfx::FFI::FilterOperationType::Blur);
    append_value(stream, 2.0f);
    append_value(stream, 2.0f);
    append_value(stream, false);
    append_value(stream, false); // input = SourceGraphic
    auto filter_bytes = take_bytes(stream);

    // Also test DestinationOut (swaps in/in2) and Xor.
    AllocatingMemoryStream xor_stream;
    append_value(xor_stream, Gfx::FFI::FilterOperationType::Blend);
    append_value(xor_stream, false);
    append_value(xor_stream, false);
    append_value(xor_stream, Gfx::CompositingAndBlendingOperator::Xor);
    auto xor_bytes = take_bytes(xor_stream);

    auto painter = player.begin_painting(fonts, &image_frames, nullptr, {});
    auto layer1 = make_filter_layer(filter_bytes.bytes());
    auto layer2 = make_filter_layer(xor_bytes.bytes());
    Compositing::RustFFI::ResolvedFillRect rect {
        .rect = { 0, 0, 50, 50 },
        .color = Gfx::Color::NamedColor::Blue,
        .compositing_and_blending_operator = Gfx::CompositingAndBlendingOperator::Normal,
    };

    painter.push_layer(painter.context, &layer1);
    painter.fill_rect(painter.context, &rect);
    painter.pop(painter.context);

    painter.push_layer(painter.context, &layer2);
    painter.fill_rect(painter.context, &rect);
    painter.pop(painter.context);
    player.end_painting();

    auto bytes = MUST(player.finish_svg());
    StringView svg { bytes.bytes() };

    EXPECT(!svg.contains("__INNER_"sv));
    EXPECT(svg.contains("<feGaussianBlur in=\"SourceGraphic\" stdDeviation=\"2 2\""sv));
    EXPECT(svg.contains("<feFlood flood-color=\"#ff0000\""sv));
    EXPECT(svg.contains("<feComposite "sv));
    EXPECT(svg.contains("operator=\"in\""sv));
    EXPECT(svg.contains("operator=\"xor\""sv));

    // Inner Blur must appear before outer Composite in the emitted <filter>.
    auto blur_pos = svg.find("<feGaussianBlur"sv);
    auto comp_pos = svg.find("operator=\"in\""sv);
    EXPECT(blur_pos.has_value());
    EXPECT(comp_pos.has_value());
    EXPECT(*blur_pos < *comp_pos);
}

TEST_CASE(security_filter_recursion_depth_and_invalid_merge_count)
{
    Compositor::DisplayListPlayerSVG player({ 0, 0, 100, 100 }, 1.0);
    Compositor::DrawnFonts fonts;
    Compositor::DrawnImageFrames image_frames;

    // 1. Filter graph nested 100 levels deep (exceeds MAXIMUM_FILTER_RECURSION_DEPTH = 64).
    AllocatingMemoryStream deep_stream;
    for (int i = 0; i < 100; ++i) {
        append_value(deep_stream, Gfx::FFI::FilterOperationType::Blur);
        append_value(deep_stream, 1.0f);
        append_value(deep_stream, 1.0f);
        append_value(deep_stream, false);
        append_value(deep_stream, i < 99);
    }
    auto deep_bytes = take_bytes(deep_stream);

    // 2. Malicious Merge count claiming 0xFFFFFFFF inputs in a 5-byte payload.
    AllocatingMemoryStream merge_stream;
    append_value(merge_stream, Gfx::FFI::FilterOperationType::Merge);
    append_value(merge_stream, 0xFFFFFFFFu);
    auto merge_bytes = take_bytes(merge_stream);

    auto painter = player.begin_painting(fonts, &image_frames, nullptr, {});
    auto deep_layer = make_filter_layer(deep_bytes.bytes());
    auto merge_layer = make_filter_layer(merge_bytes.bytes());
    Compositing::RustFFI::ResolvedFillRect rect {
        .rect = { 0, 0, 20, 20 },
        .color = Gfx::Color::NamedColor::Green,
        .compositing_and_blending_operator = Gfx::CompositingAndBlendingOperator::Normal,
    };

    painter.push_layer(painter.context, &deep_layer);
    painter.fill_rect(painter.context, &rect);
    painter.pop(painter.context);

    painter.push_layer(painter.context, &merge_layer);
    painter.fill_rect(painter.context, &rect);
    painter.pop(painter.context);
    player.end_painting();

    auto bytes = MUST(player.finish_svg());
    StringView svg { bytes.bytes() };

    // Both invalid filters must be rejected cleanly with no <filter> emitted and no crash/OOM.
    EXPECT(!svg.contains("<filter"sv));
    EXPECT_EQ(count_occurrences(svg, "<rect "sv), 2u);
}

TEST_CASE(security_invalid_resource_ids_do_not_crash)
{
    Compositor::DisplayListPlayerSVG player({ 0, 0, 100, 100 }, 1.0);
    Compositor::DrawnFonts empty_fonts;
    Compositor::DrawnImageFrames empty_image_frames;

    // 1. Filter referencing an unknown image_id.
    AllocatingMemoryStream img_filter_stream;
    append_value(img_filter_stream, Gfx::FFI::FilterOperationType::Image);
    append_value(img_filter_stream, static_cast<u64>(999999));
    append_value(img_filter_stream, static_cast<i32>(0));
    append_value(img_filter_stream, static_cast<i32>(0));
    append_value(img_filter_stream, static_cast<i32>(10));
    append_value(img_filter_stream, static_cast<i32>(10));
    append_value(img_filter_stream, 0.0f);
    append_value(img_filter_stream, 0.0f);
    append_value(img_filter_stream, 10.0f);
    append_value(img_filter_stream, 10.0f);
    append_value(img_filter_stream, Gfx::ScalingMode::Bilinear);
    auto img_filter_bytes = take_bytes(img_filter_stream);

    // 2. DrawGlyphRun referencing an unknown font_id.
    Compositing::DisplayListGlyph glyph {
        .position = { 5.0f, 15.0f },
        .glyph_id = 42,
    };
    Compositing::DrawGlyphRun glyph_run {
        .stroke_width = 0.0f,
        .font_id = Compositing::FontResourceId { 999999 },
        .glyphs = { .offset = 0, .size = sizeof(glyph) },
        .rect = { 0, 0, 50, 20 },
        .glyph_bounding_rect = { 0, 0, 50, 20 },
        .translation = { 0.0f, 0.0f },
        .scale = 1.0f,
        .color = Gfx::Color::NamedColor::Black,
        .orientation = Gfx::GlyphRunOrientation::Horizontal,
        .font_smoothing = 0,
    };

    auto painter = player.begin_painting(empty_fonts, &empty_image_frames, nullptr, {});
    auto img_layer = make_filter_layer(img_filter_bytes.bytes());
    painter.push_layer(painter.context, &img_layer);
    painter.play_command(
        painter.context,
        Compositing::DisplayListCommandType::DrawGlyphRun,
        reinterpret_cast<u8 const*>(&glyph_run),
        reinterpret_cast<u8 const*>(&glyph),
        sizeof(glyph));
    painter.pop(painter.context);
    player.end_painting();

    auto bytes = MUST(player.finish_svg());
    StringView svg { bytes.bytes() };
    EXPECT(svg.starts_with("<svg "sv));
    EXPECT(svg.ends_with("</svg>\n"sv));
}

TEST_CASE(security_non_finite_dpr_is_sanitized)
{
    double bad_dprs[] = { NAN, INFINITY, -INFINITY, 0.0, -2.0, 100.0 };
    Compositor::DrawnFonts fonts;
    for (double dpr : bad_dprs) {
        Compositor::DisplayListPlayerSVG player({ 0, 0, 200, 100 }, dpr);
        (void)player.begin_painting(fonts, nullptr, nullptr, {});
        player.end_painting();

        auto bytes = MUST(player.finish_svg());
        StringView svg { bytes.bytes() };
        EXPECT(svg.contains("width=\"200\" height=\"100\" viewBox=\"0 0 200 100\""sv));
        EXPECT(!svg.contains("nan"sv));
        EXPECT(!svg.contains("inf"sv));
    }
}

TEST_CASE(security_output_size_budget_fails_cleanly)
{
    Compositor::DisplayListPlayerSVG player({ 0, 0, 1000, 1000 }, 1.0);
    Compositor::DrawnFonts fonts;

    // Build a 100,000-vertex clip polygon (~1.4 MiB per unique clipPath) and push it 60 times
    // (> 64 MiB total) so the output budget triggers and finish_svg() fails cleanly.
    Vector<Gfx::FloatVector3> vertices;
    vertices.ensure_capacity(100000);
    for (size_t i = 0; i < 100000; ++i)
        vertices.unchecked_append({ 100.25f + static_cast<float>(i % 800), 100.75f + static_cast<float>((i / 800) % 800), 0.0f });

    auto painter = player.begin_painting(fonts, nullptr, nullptr, {});
    for (int i = 0; i < 60; ++i) {
        vertices[0].set_x(0.25f + static_cast<float>(i));
        painter.push_device_space_plane_clip(painter.context, vertices.data(), vertices.size());
        painter.pop(painter.context);
    }
    player.end_painting();

    auto result = player.finish_svg();
    EXPECT(result.is_error());
}

TEST_CASE(redundant_clip_and_empty_group_elision)
{
    Compositor::DisplayListPlayerSVG player({ 0, 0, 400, 300 }, 1.0);
    Compositor::DrawnFonts fonts;

    auto painter = player.begin_painting(fonts, nullptr, nullptr, {});

    // Full-capture-rect clip should be elided completely (no <clipPath>, no <g>).
    Compositing::ReplayClip full_clip {
        .rect = { 0.0f, 0.0f, 400.0f, 300.0f },
        .corner_radii = {},
        .mode = Compositing::ClipMode::Intersect,
    };
    painter.push_clip(painter.context, &full_clip);

    Compositing::RustFFI::ResolvedFillRect rect {
        .rect = { 10, 20, 50, 40 },
        .color = Gfx::Color(0x11, 0x22, 0x33, 0xff),
        .compositing_and_blending_operator = Gfx::CompositingAndBlendingOperator::Normal,
    };
    painter.fill_rect(painter.context, &rect);

    // Sub-clip with nothing drawn inside should have its empty <g> trimmed.
    Compositing::ReplayClip empty_sub_clip {
        .rect = { 50.0f, 50.0f, 20.0f, 20.0f },
        .corner_radii = {},
        .mode = Compositing::ClipMode::Intersect,
    };
    painter.push_clip(painter.context, &empty_sub_clip);
    painter.pop(painter.context);

    painter.pop(painter.context);
    player.end_painting();

    auto bytes = MUST(player.finish_svg());
    StringView svg { bytes.bytes() };

    EXPECT(!svg.contains("clip-path="sv));
    EXPECT(!svg.contains("<g"sv));
    EXPECT(svg.contains("<rect x=\"10\" y=\"20\" width=\"50\" height=\"40\" fill=\"#112233\"/>"sv));
}

TEST_CASE(opaque_large_bitmap_uses_jpeg_and_transparent_or_small_uses_png)
{
    auto render_bitmap_to_svg = [](Gfx::Bitmap& bitmap) -> ByteBuffer {
        Compositor::DisplayListPlayerSVG player({ 0, 0, 400, 400 }, 1.0);
        Compositor::DrawnFonts fonts;
        auto surface = Gfx::PaintingSurface::wrap_bitmap(bitmap);
        auto painter = player.begin_painting(fonts, nullptr, nullptr, {});
        Compositing::RustFFI::SurfaceDraw draw {
            .surface = surface.ptr(),
            .source_rect = bitmap.rect(),
            .target_rect = bitmap.rect(),
            .filtered = false,
        };
        painter.draw_surface(painter.context, &draw);
        player.end_painting();
        return MUST(player.finish_svg());
    };

    // 1. Large opaque photo-like bitmap (300x300) -> JPEG.
    auto opaque_large = MUST(Gfx::Bitmap::create(Gfx::BitmapFormat::BGRA8888, Gfx::AlphaType::Premultiplied, { 300, 300 }));
    for (int y = 0; y < 300; ++y) {
        for (int x = 0; x < 300; ++x)
            opaque_large->set_pixel(x, y, Gfx::Color(static_cast<u8>((x * 7 + y * 3) & 0xff), static_cast<u8>((y * 5) & 0xff), static_cast<u8>((x ^ y) & 0xff), 255));
    }
    auto jpeg_svg = render_bitmap_to_svg(*opaque_large);
    EXPECT(StringView { jpeg_svg.bytes() }.contains("href=\"data:image/jpeg;base64,"sv));

    // 2. Large bitmap with transparency (300x300) -> PNG.
    auto transparent_large = MUST(Gfx::Bitmap::create(Gfx::BitmapFormat::BGRA8888, Gfx::AlphaType::Premultiplied, { 300, 300 }));
    for (int y = 0; y < 300; ++y) {
        for (int x = 0; x < 300; ++x)
            transparent_large->set_pixel(x, y, Gfx::Color(255, 0, 0, 128));
    }
    auto png_svg = render_bitmap_to_svg(*transparent_large);
    EXPECT(StringView { png_svg.bytes() }.contains("href=\"data:image/png;base64,"sv));

    // 3. Small opaque icon (32x32) -> lossless PNG.
    auto opaque_small = MUST(Gfx::Bitmap::create(Gfx::BitmapFormat::BGRA8888, Gfx::AlphaType::Premultiplied, { 32, 32 }));
    for (int y = 0; y < 32; ++y) {
        for (int x = 0; x < 32; ++x)
            opaque_small->set_pixel(x, y, Gfx::Color::NamedColor::Blue);
    }
    auto small_svg = render_bitmap_to_svg(*opaque_small);
    EXPECT(StringView { small_svg.bytes() }.contains("href=\"data:image/png;base64,"sv));
}

TEST_CASE(non_srgb_gradient_samples_intermediate_stops)
{
    Compositor::DisplayListPlayerSVG player({ 0, 0, 200, 200 }, 1.0);
    Compositor::DrawnFonts fonts;

    struct Payload {
        alignas(8) Gfx::Color colors[2];
        alignas(8) float positions[2];
    } payload {
        .colors = { Gfx::Color(255, 0, 0, 255), Gfx::Color(0, 0, 255, 255) },
        .positions = { 0.0f, 1.0f },
    };

    Compositing::PaintLinearGradient oklch_grad {
        .gradient_rect = { 0, 0, 200, 100 },
        .gradient_angle = 90.0f,
        .color_stops = {
            .colors = { .offset = offsetof(Payload, colors), .size = sizeof(payload.colors) },
            .positions = { .offset = offsetof(Payload, positions), .size = sizeof(payload.positions) },
            .repeating = false,
        },
        .first_stop_position = 0.0f,
        .repeat_length = 1.0f,
        .interpolation_method = {
            .type = Gfx::GradientInterpolationMethod::Type::Polar,
            .rectangular_color_space = Gfx::RectangularColorSpace::Srgb,
            .polar_color_space = Gfx::PolarColorSpace::Oklch,
            .hue_interpolation_method = Gfx::HueInterpolationMethod::Longer,
        },
        .compositing_and_blending_operator = Gfx::CompositingAndBlendingOperator::Normal,
    };

    auto painter = player.begin_painting(fonts, nullptr, nullptr, {});
    painter.play_command(
        painter.context,
        Compositing::DisplayListCommandType::PaintLinearGradient,
        reinterpret_cast<u8 const*>(&oklch_grad),
        reinterpret_cast<u8 const*>(&payload),
        sizeof(payload));
    player.end_painting();

    auto bytes = MUST(player.finish_svg());
    StringView svg { bytes.bytes() };

    EXPECT_EQ(count_occurrences(svg, "<linearGradient "sv), 1u);
    // Polar longer-hue interpolation samples 16 intervals -> 17 <stop> elements.
    EXPECT_EQ(count_occurrences(svg, "<stop "sv), 17u);
}

TEST_CASE(perspective_3d_projects_rect_vector_and_rasterizes_rounded_rect)
{
    Compositor::DisplayListPlayerSVG player({ 0, 0, 400, 300 }, 1.0);
    Compositor::DrawnFonts fonts;

    // Perspective matrix with non-zero m[3, 0].
    auto perspective = Gfx::FloatMatrix4x4::identity();
    perspective[3, 0] = 0.002f;

    auto painter = player.begin_painting(fonts, nullptr, nullptr, {});
    painter.set_matrix(painter.context, &perspective);

    Compositing::RustFFI::ResolvedFillRect plain_rect {
        .rect = { 20, 20, 100, 80 },
        .color = Gfx::Color(0xef, 0x44, 0x44, 0xff),
        .compositing_and_blending_operator = Gfx::CompositingAndBlendingOperator::Normal,
    };
    painter.fill_rect(painter.context, &plain_rect);

    Compositing::RustFFI::ResolvedFillRectWithRoundedCorners rounded_rect {
        .rect = { 150, 20, 100, 80 },
        .color = Gfx::Color(0x22, 0xc5, 0x5e, 0xff),
        .corner_radii = {
            .top_left = { 12, 12 },
            .top_right = { 12, 12 },
            .bottom_right = { 12, 12 },
            .bottom_left = { 12, 12 },
        },
    };
    painter.fill_rect_with_rounded_corners(painter.context, &rounded_rect);
    player.end_painting();

    auto bytes = MUST(player.finish_svg());
    StringView svg { bytes.bytes() };

    // Plain rect under perspective is projected as an exact vector <path> quadrilateral (no <rect>).
    EXPECT(!svg.contains("<rect "sv));
    EXPECT(svg.contains("<path d=\"M"sv));
    EXPECT(svg.contains("fill=\"#ef4444\"/>"sv));
    // Rounded rect under perspective is rasterized cleanly via Skia's projective matrix.
    EXPECT(svg.contains("<image "sv));
    EXPECT(svg.contains("href=\"data:image/"sv));
}
