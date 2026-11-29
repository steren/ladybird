/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/ByteBuffer.h>
#include <AK/Function.h>
#include <AK/HashMap.h>
#include <AK/Optional.h>
#include <AK/RefPtr.h>
#include <AK/String.h>
#include <AK/StringBuilder.h>
#include <AK/Vector.h>
#include <AK/kmalloc.h>
#include <Compositor/DrawnResources.h>
#include <Compositor/Forward.h>
#include <LibCompositing/DisplayList/DisplayListCommand.h>
#include <LibCompositing/DisplayList/DisplayListResources.h>
#include <LibCompositing/RustFFI.h>
#include <LibCore/AnonymousBuffer.h>
#include <LibGfx/Color.h>
#include <LibGfx/Forward.h>
#include <LibGfx/Matrix4x4.h>
#include <LibGfx/Rect.h>
#include <LibMedia/VideoSinkHandle.h>
#include <LibMediaCodecs/VideoFrame.h>

class SkCanvas;

namespace Compositor {

using PresentedScrollbar = Compositing::RustFFI::PresentedScrollbar;

// Serializes a Rust DisplayList replay directly into a self-contained vector SVG document.
// Like DisplayListPlayerSkia, every value it receives is already resolved for the frame.
// Painting sessions may nest when replaying nested/out-of-process iframe contexts directly into the same SVG.
class DisplayListPlayerSVG final {
public:
    AK_ALLOC_WITH_KMALLOC;

    using CurrentVideoFrame = Function<RefPtr<Media::VideoFrame>(Media::VideoSinkHandle)>;

    DisplayListPlayerSVG(Gfx::IntRect capture_rect, double device_pixel_ratio);
    ~DisplayListPlayerSVG();

    // Binds the resources of a context for the duration of a replay (or nested child-context replay).
    Compositing::RustFFI::FfiRasterPainter begin_painting(DrawnFonts const&, DrawnImageFrames const*, OwnedCanvasSurfaces const*, CurrentVideoFrame);
    void end_painting();

    // Finalizes and returns the UTF-8 SVG document bytes.
    ErrorOr<ByteBuffer> finish_svg();
    ErrorOr<Core::AnonymousBuffer> finish_svg_buffer();

private:
    struct PainterCallbacks;

    struct ResourceScope {
        DrawnFonts const* fonts { nullptr };
        DrawnImageFrames const* image_frames { nullptr };
        OwnedCanvasSurfaces const* canvas_surfaces { nullptr };
        CurrentVideoFrame current_video_frame;
    };

    struct StateFrame {
        Gfx::FloatMatrix4x4 ctm { Gfx::FloatMatrix4x4::identity() };
        Gfx::FloatRect device_clip_bounds;
        size_t open_groups { 0 };
        Optional<size_t> opened_group_start_offset;
        size_t opened_group_end_offset { 0 };
        size_t opened_group_buffer_depth { 0 };
    };

    struct BufferedGroup {
        enum class Kind {
            Mask,
            IsolatedGroup,
            Tile,
        };
        Kind kind { Kind::IsolatedGroup };
        StringBuilder content_buffer;
        StringBuilder mask_buffer;
        bool writing_mask { false };

        // For Mask / IsolatedGroup:
        Gfx::FloatRect clip_rect {};
        Gfx::FloatMatrix4x4 entry_ctm { Gfx::FloatMatrix4x4::identity() };
        Gfx::MaskKind mask_kind { Gfx::MaskKind::Alpha };
        float opacity { 1.0f };
        Gfx::CompositingAndBlendingOperator blend_mode { Gfx::CompositingAndBlendingOperator::Normal };
        Optional<String> filter_id;
        bool has_mask { false };

        // For Tile:
        Gfx::IntSize tile_size {};
        size_t saved_state_depth { 0 };
    };

    struct GlyphDefKey {
        u64 font_id { 0 };
        u32 scale_bits { 0 };
        u32 glyph_id { 0 };

        bool operator==(GlyphDefKey const&) const = default;
    };

    struct GlyphDefKeyTraits : public Traits<GlyphDefKey> {
        static unsigned hash(GlyphDefKey const& key)
        {
            return pair_int_hash(u64_hash(key.font_id), pair_int_hash(u32_hash(key.scale_bits), u32_hash(key.glyph_id)));
        }
    };

    struct ImageDefKey {
        FlatPtr image_frames { 0 };
        u64 frame_id { 0 };

        bool operator==(ImageDefKey const&) const = default;
    };

    struct ImageDefKeyTraits : public Traits<ImageDefKey> {
        static unsigned hash(ImageDefKey const& key)
        {
            return pair_int_hash(ptr_hash(key.image_frames), u64_hash(key.frame_id));
        }
    };

    struct ImageDef {
        String id;
        int width { 0 };
        int height { 0 };
    };

    ResourceScope const& resources() const { return m_resource_stack.last(); }
    // Security: Always check resource membership before dereferencing DrawnFonts / DrawnImageFrames so an invalid
    // ID from an untrusted display list or serialized filter graph cannot trigger a VERIFY crash in Compositor.
    Gfx::Font const* try_font(Compositing::FontResourceId id) const
    {
        auto const* fonts = resources().fonts;
        if (!fonts || !fonts->contains(id))
            return nullptr;
        return &fonts->font(id);
    }
    Compositing::RegisteredImageFrame const* try_image_frame(Compositing::ImageFrameResourceId id) const
    {
        auto const* frames = resources().image_frames;
        if (!frames || !frames->contains(id))
            return nullptr;
        return &frames->image_frame(id);
    }
    bool check_output_budget(size_t additional_bytes = 0);

    StringBuilder& current_output();
    StateFrame& current_state() { return m_state_stack.last(); }
    StateFrame const& current_state() const { return m_state_stack.last(); }

    ReadonlyBytes inline_data(Compositing::DisplayListDataSpan span) const
    {
        VERIFY(static_cast<size_t>(span.offset) + span.size <= m_current_command_payload.size());
        return m_current_command_payload.slice(span.offset, span.size);
    }

    template<typename T>
    ReadonlySpan<T> inline_objects(Compositing::DisplayListDataSpan span) const
    {
        static_assert(alignof(T) <= Compositing::display_list_payload_alignment);
        auto bytes = inline_data(span);
        VERIFY(bytes.size() % sizeof(T) == 0);
        VERIFY(reinterpret_cast<FlatPtr>(bytes.data()) % alignof(T) == 0);
        return { reinterpret_cast<T const*>(bytes.data()), bytes.size() / sizeof(T) };
    }

    ReadonlySpan<Color> gradient_colors(Compositing::DisplayListGradientColorStops) const;
    ReadonlySpan<float> gradient_positions(Compositing::DisplayListGradientColorStops) const;

    String next_id(StringView prefix);
    String intern_def(StringView prefix, StringView tag, StringView body_after_id);
    void append_transform_attr(StringBuilder&, Gfx::FloatMatrix4x4 const& matrix) const;
    void append_current_transform_attr(StringBuilder&) const;
    void append_blend_style_attr(StringBuilder&, Gfx::CompositingAndBlendingOperator) const;
    void append_color_attrs(StringBuilder&, StringView prop, Color) const;

    String define_clip_path_rect(Gfx::FloatRect const&, Gfx::CornerRadii const&, Gfx::FloatMatrix4x4 const&);
    String define_clip_path_data(StringView path_d, Gfx::WindingRule, Gfx::FloatMatrix4x4 const&);
    String define_difference_mask(Function<void(StringBuilder&)> const& emit_cutout);
    String define_difference_mask_rect(Gfx::FloatRect const&, Gfx::CornerRadii const&, Gfx::FloatMatrix4x4 const&);
    String define_difference_mask_path(StringView path_d, Gfx::WindingRule, Gfx::FloatMatrix4x4 const&);
    Optional<String> define_blur_filter_for_radius(float blur_radius);
    Optional<String> define_filter_from_bytes(ReadonlyBytes filter_bytes);
    Optional<String> define_paint_style(Compositing::DisplayListPaintStyle const&, Gfx::FloatRect const& bounding_rect);
    Optional<ImageDef> ensure_image_def(Compositing::ImageFrameResourceId);
    Optional<String> encode_bitmap_data_uri(Gfx::Bitmap const&);
    Optional<String> ensure_glyph_path_def(Gfx::Font const&, float scale, u32 glyph_id);
    void emit_rasterized_glyph_run(Gfx::Font const&, float scale, ReadonlySpan<Compositing::DisplayListGlyph>, Gfx::IntRect const& rect, Gfx::FloatPoint translation, Gfx::GlyphRunOrientation, Color, float stroke_width);
    void emit_bitmap_image(Gfx::Bitmap const&, Gfx::FloatRect const& dst_rect, Optional<Gfx::FloatRect> const& src_rect, Gfx::CompositingAndBlendingOperator);
    void emit_perspective_rasterized(Gfx::FloatRect const& local_bounds, Gfx::CompositingAndBlendingOperator, Function<void(SkCanvas&)> const& draw);
    void emit_painting_surface(Gfx::PaintingSurface const&, Gfx::IntRect const& src_rect, Gfx::FloatRect const& dst_rect);
    void emit_filled_rect_with_url(Gfx::FloatRect const&, StringView url_id, Gfx::CompositingAndBlendingOperator);
    void emit_buffered_group(BufferedGroup&&);

    void push_state_copy();
    void open_tracked_group(Function<void(StringBuilder&)> const& write_open_tag);
    void pop_state_and_close_groups();

    void play_command_bytes(Compositing::DisplayListCommandType, u8 const* command, ReadonlyBytes payload);
#define DECLARE_PLAY_COMMAND(command_type) \
    void play_command(Compositing::command_type const&);
    ENUMERATE_DISPLAY_LIST_COMMANDS_PLAYED_AS_RECORDED(DECLARE_PLAY_COMMAND)
#undef DECLARE_PLAY_COMMAND

    void set_matrix(Gfx::FloatMatrix4x4 const&);
    Gfx::FloatMatrix4x4 canvas_matrix() const;
    bool would_be_fully_clipped_by_painter(Gfx::IntRect) const;
    Gfx::IntRect device_clip_bounds() const;
    void push_clip(Compositing::ReplayClip const&);
    void push_clip_path(Gfx::PathData const&, u64 path_identity, Gfx::WindingRule);
    void push_clip_path_bytes(ReadonlyBytes, Gfx::WindingRule, Compositing::ClipMode);
    void push_transform(Gfx::AffineTransform const&);
    void push_layer(Compositing::ReplayLayer const&);
    void push_mask(Compositing::ReplayMask const&, Compositing::ReplayLayer const* backdrop);
    void begin_mask_content(Compositing::ReplayMask const&);
    void pop_mask();
    void pop();
    void push_device_space_plane_clip(ReadonlySpan<Gfx::FloatVector3> polygon_vertices);
    void fill_rect(Compositing::RustFFI::ResolvedFillRect const&);
    void fill_rect_with_rounded_corners(Compositing::RustFFI::ResolvedFillRectWithRoundedCorners const&);
    void paint_scrollbar(PresentedScrollbar const&);
    void draw_composited_context(Compositing::RustFFI::CompositedContextDraw const&);
    void begin_isolated_group(Compositing::RustFFI::IsolatedGroup const&);
    void begin_isolated_group_mask(Gfx::MaskKind);
    void end_isolated_group_mask();
    void end_isolated_group();
    bool begin_tile_raster(Compositing::RustFFI::TileRaster const&);
    void end_tile_raster();
    Compositing::RustFFI::VectorImageReplay begin_vector_image(Compositing::RustFFI::VectorImagePlacement const&, bool requires_direct_replay);
    void end_vector_image();
    void draw_surface(Compositing::RustFFI::SurfaceDraw const&);

    Gfx::IntRect m_capture_rect;
    double m_device_pixel_ratio { 1.0 };

    StringBuilder m_defs;
    StringBuilder m_body;
    u64 m_next_def_id { 1 };
    bool m_exceeded_output_limit { false };

    Vector<ResourceScope, 4> m_resource_stack;
    Vector<StateFrame, 16> m_state_stack;
    Vector<BufferedGroup, 4> m_buffered_groups;

    // SVG markup captured by begin_tile_raster/end_tile_raster for the immediately following DrawRepeatedTile / Pattern.
    struct CapturedTileSVG {
        Gfx::IntSize size {};
        String markup;
    };
    Optional<CapturedTileSVG> m_tile_svg_for_next_command;

    HashMap<GlyphDefKey, Optional<String>, GlyphDefKeyTraits> m_glyph_defs;
    HashMap<ImageDefKey, ImageDef, ImageDefKeyTraits> m_image_defs;
    HashMap<String, String> m_dedup_defs;

    ReadonlyBytes m_current_command_payload;
};

}
