#pragma once

#include "../ReaderBase.h"
#include "../subtitle/SubtitleTypes.h"
#include "TextAnimationEngine.h"
#include "TextClipRenderer.h"
#include "TextClipTypes.h"
#include "TextGlowRenderer.h"
#include "TextStyleKeyframes.h"
#include "TextCounterRenderer.h"
#include "counter/CounterEngine.h"

#include <memory>
#include <optional>
#include <string>

class SkCanvas;

namespace openshot { class GpuFrame; }

class QImage;

namespace openshot {

class CacheBase;
class Frame;

/**
 * @brief Reader that renders a single text clip to a frame using Skia.
 *
 * The reader sizes the output frame to fit the rendered content (text + background +
 * shadow/stroke padding + rotation AABB), NOT the project canvas. The resulting frame's
 * CENTER lands at `transformation.positionX / positionY` on the project canvas — so the
 * caller positions the clip with `GRAVITY_CENTER` and
 *   `location_x = positionX / projectWidth  - 0.5`
 *   `location_y = positionY / projectHeight - 0.5`
 * (`scale = SCALE_NONE`).
 *
 * `projectWidth` is required because font sizing is derived from it:
 *   `fontSize = projectWidth × (1/240) × transformation.size`.
 *
 * Rendering pipeline mirrors the frontend CanvasKit reference (`text-rendering.ts`):
 *   1. Apply textTransform (uppercase / lowercase / capitalize).
 *   2. Compute pixel-space paint properties from style + transformation.size + projectWidth.
 *   3. Lay text out into wrapped lines and measure the bounding rect.
 *   4. Allocate a tight RGBA frame including padding for shadow extent, stroke width, and the
 *      rotated AABB.
 *   5. Draw background → shadow → stroke → fill, centred in the frame, rotated in place.
 */
class TextClipReader : public ReaderBase {
public:
    /// Default constructor — 1920 project width, empty text.
    TextClipReader();

    /// @param project_width Project (timeline) canvas width in pixels — drives font sizing.
    /// @param project_height Project canvas height in pixels — only used (with width) to pick the
    ///        aspect-ratio-correct wrap reference width. 0 = unknown -> treated as landscape.
    /// @param data Text clip data (value, style, transformation).
    TextClipReader(int project_width, int project_height, const text::TextClipData& data);

    ~TextClipReader() override;

    void Open() override;
    void Close() override;
    bool IsOpen() override { return is_open; }

    CacheBase* GetCache() override { return nullptr; }

    std::shared_ptr<openshot::Frame> GetFrame(int64_t requested_frame) override;

    std::string Name() override { return "TextClipReader"; }

    std::string Json() const override;
    void SetJson(const std::string value) override;
    Json::Value JsonValue() const override;
    void SetJsonValue(const Json::Value root) override;

    // ---- Configuration setters ------------------------------------------------
    void SetText(const std::string& value);
    void SetStyle(const text::TextClipStyle& style);
    void SetTransformation(const text::TextTransformation& transformation);
    void SetProjectWidth(int width);

    /// Enable per-frame text animation. The reader becomes a frame sequence (not a single
    /// image): each `GetFrame` renders the in/loop/out timeline at that frame's clip-relative
    /// time. `presets` supplies the keyframe data for the ids in `animations` (delivered in the
    /// render payload). `fps` is the timeline frame rate; `durationSec` is the clip's visible
    /// duration. With no active animations this is a no-op and the reader stays a single image.
    void SetAnimations(const text::TextAnimations& animations,
                       const text::AnimationPresetMap& presets,
                       double fps,
                       double durationSec);

    bool HasAnimation() const { return has_animation; }

    /// Enable per-frame keyframed text STYLE / TILT (glow, blur, curve, colours, tiltX/tiltY).
    /// Each populated channel varies its property over the clip's local time; absent channels use
    /// the static style value. The reader becomes a per-frame sequence (like animations): the output
    /// frame buffer is sized to the worst case across the timeline, and each GetFrame samples the
    /// overlay to a resolved style and renders fresh. Empty overlay clears it (back to static).
    /// `fps` is the timeline frame rate: numeric channels are frame-indexed (openshot::Keyframe),
    /// while colour channels are time-indexed (seconds), so fps maps between them.
    void SetStyleKeyframes(const text::TextStyleKeyframes& keyframes, double fps);

    bool HasStyleKeyframes() const { return has_style_keyframes; }

    /// Enable an animated number counter (src/text/counter): the numbers of `value` count up from
    /// `counter.from` to the value as typed, over `counter.range` (fractions of `durationSec`, the
    /// clip's visible duration). `fps` is the timeline frame rate; clip-local time is
    /// (frame - 1) / fps, as for SetAnimations. `currency` is the ISO 4217 code of the money in the
    /// text -- metadata only, nothing is converted. nullopt clears it (plain text, byte-identical
    /// to a clip that never had one). The reader becomes a frame sequence while the count runs.
    void SetCounter(const std::optional<text::counter::CounterFx>& counter, const std::string& currency,
                    double fps, double durationSec);

    /// True once Open() found the counter applicable (a number to animate, flat text).
    bool HasCounter() const { return counter_plan.has_value(); }
    /// Why the last plan rendered a counter as static text, or partly static ("" = nothing).
    const std::vector<std::string>& CounterWarnings() const { return counter_warnings; }

    const text::TextClipData& Data() const { return data; }
    int ProjectWidth() const { return project_width; }

    /// Frame size (matches `info.width / info.height`). Becomes valid after Open().
    int FrameWidth() const { return frame_width; }
    int FrameHeight() const { return frame_height; }

    /// Bounding rect of the rendered text including background padding, but EXCLUDING the
    /// shadow / stroke / rotation padding that the frame buffer adds around it. The bbox is
    /// centred inside the (frame_width × frame_height) buffer. Becomes valid after Open().
    /// Use these to compute alignment-offset corrections when animating size via Clip-level
    /// `scale_x` keyframes — `boundingWidth × scale` is the visible text width at that scale.
    double BoundingWidth()  const { return bounding_width; }
    double BoundingHeight() const { return bounding_height; }

    /// Position on the project canvas (in pixels) where the rendered frame's CENTRE lands.
    /// This already accounts for alignment anchoring: for `LEFT` alignment, `positionX`
    /// is treated as the left edge of the text bbox (so the centre is shifted right by
    /// boundingWidth/2); for `RIGHT`, the opposite; for `CENTER`, no shift. `positionY`
    /// is always the vertical centre.
    double FrameCenterOnProjectX() const { return frame_center_project_x; }
    double FrameCenterOnProjectY() const { return frame_center_project_y; }

private:
    void initInfo();
    void buildPlan();      ///< (Re)compute paint/layout/background/frame-size from data.
    void renderToImage();  ///< Render the static (non-animated) frame into rendered_image.
    /// The animation frame the resting render is drawn with: the static 3D tilt, and the confined
    /// block-texture path for a clip that ever animates (see renderToImage). nullopt = flat.
    std::optional<text::TextClipAnimationFrame> restingFrame() const;

    /// The per-frame render inputs: cached plan for static/animation, or resolved from the style
    /// keyframe overlay. Layout is always the cached plan_layout (only curveAngle varies geometry,
    /// captured by content_w/h + origin here); paint/background/colours may vary per frame.
    struct ResolvedPlan {
        text::TextClipPaintStyle paint;
        std::optional<text::TextClipBackgroundStyle> background;
        double content_w = 0.0;
        double content_h = 0.0;
        double origin_x = 0.0;
        double origin_y = 0.0;
        double tiltX = 0.0;
        double tiltY = 0.0;
    };
    /// Package the cached buildPlan output as a ResolvedPlan (static / animation path).
    ResolvedPlan cachedPlan() const;
    /// Sample the style keyframe overlay at `frame` into a ResolvedPlan (keyframed path).
    ResolvedPlan resolvePlanAtFrame(int64_t frame) const;

    /// Draw one frame's content onto @a canvas. Everything below this — the glow
    /// silhouettes, the baked 3D block textures, the large-sigma shadow — matches its
    /// offscreens to that canvas (GpuOffscreen), so this one call decides where the whole
    /// text engine renders. @a convention must suit where the canvas's pixels end up.
    /// The text at each shutter sample of one frame's exposure (doc/TEXT-MOTION-BLUR.md); empty
    /// when nothing moves within it, which draws the frame's own moment alone.
    using Exposure = std::vector<std::optional<text::TextClipAnimationFrame>>;

    void drawFrame(SkCanvas* canvas, subtitle::ColorConvention convention,
                   const ResolvedPlan& plan,
                   const std::optional<text::TextClipAnimationFrame>& animation,
                   double counterTime, const Exposure& exposure = {});

    /// drawFrame's motion-blurred form: the bands around the glow averaged over the exposure in a
    /// float buffer, the glow drawn once at the frame's moment between them. False (nothing drawn)
    /// when the buffers are not available; the caller then draws the frame's moment alone.
    bool drawExposure(SkCanvas* canvas, subtitle::ColorConvention convention, const ResolvedPlan& plan,
                      const std::optional<text::TextClipAnimationFrame>& animation, const Exposure& exposure);

    /// The animation's own frame at clip-local time @a elapsedSec (nullopt = resting text).
    std::optional<text::TextClipAnimationFrame> animationFrameAt(double elapsedSec) const;
    /// Shutter sample times of the frame at @a elapsedSec; empty when nothing moves within it.
    std::vector<double> shutterSampleTimes(double elapsedSec) const;

    /// Render one frame using the supplied plan (static when `animation` is empty) into a QImage.
    std::shared_ptr<QImage> renderToQImage(const ResolvedPlan& plan,
                                           const std::optional<text::TextClipAnimationFrame>& animation,
                                           double counterTime, const Exposure& exposure = {});

    /// The same frame, left on the GPU for the compositor to draw as a texture, or null
    /// when there is no GPU (every caller then falls back to renderToQImage).
    ///
    /// The surface is kRGBA_8888 to match the Timeline canvas it will be drawn onto, and
    /// is rendered with ColorConvention::Logical because those pixels are composited and
    /// read back as kRGBA_8888 and so are never reinterpreted — unlike renderToQImage's,
    /// which end up as QImage bytes. Handing this over instead of reading it back is what
    /// W17 removes: a readback of the text frame, the QImage copy Clip::GetOrCreateFrame
    /// makes of it, and the upload back onto the timeline canvas.
    std::shared_ptr<openshot::GpuFrame> renderToGpuFrame(
        const ResolvedPlan& plan,
        const std::optional<text::TextClipAnimationFrame>& animation,
        double counterTime, const Exposure& exposure = {});

    /// Clip-local time of a frame, and whether a counter still moves around it (its exposure
    /// included); a settled counter is served from the resting cache, drawn at the clip's end.
    double counterRestTime() const;
    bool counterMovingAt(double elapsedSec) const;

    int project_width;
    int project_height;
    int frame_width;
    int frame_height;
    double bounding_width{0.0};
    double bounding_height{0.0};
    double frame_center_project_x{0.0};
    double frame_center_project_y{0.0};
    text::TextClipData data;
    std::shared_ptr<QImage> rendered_image;

    /// The resting frame kept on the GPU, for the compositor to draw as a texture every resting
    /// frame -- instead of a readback into rendered_image, a copy of it per frame and an upload of
    /// that copy. Every resting Frame shares this one surface, which nothing draws into once it is
    /// rendered: effects write new frames and draw_to_canvas only snapshots it. Only usable on the
    /// thread that made it, and dropped with the device (rendered_gpu_generation).
    std::shared_ptr<openshot::GpuFrame> rendered_gpu;
    unsigned long long rendered_gpu_generation{0};

    /// One composited glow image reused across frames of a block-mode animation, where the glow is
    /// marched in block-local space and so does not depend on the frame (see text::GlowFrameCache).
    /// Offered to the renderer only when no style keyframe can move the glow; cleared whenever the
    /// plan is rebuilt. A hit is bit-identical to a march — the same image drawn the same way.
    text::GlowFrameCache glow_cache;
    bool is_open;
    bool dirty;            ///< True when data changed and the plan / rendered_image is stale
    bool has_tilt{false};  ///< True when transformation.tiltX/tiltY carry a static 3D tilt

    // ---- Animation state ------------------------------------------------------
    text::TextAnimations animations;
    text::AnimationPresetMap presets;
    double anim_fps{30.0};
    double anim_duration_sec{0.0};
    bool has_animation{false};
    std::optional<text::AnimationTimeline> timeline;
    text::UnitCounts anim_unit_counts;  ///< Stagger-unit tallies over the laid-out lines

    // ---- Counter (animated numbers) --------------------------------------------
    std::optional<text::counter::CounterFx> counter_fx;
    std::string counter_currency;
    double counter_fps{30.0};
    double counter_duration_sec{0.0};
    std::optional<text::CounterRenderPlan> counter_plan;   ///< built by buildPlan when applicable
    std::vector<std::string> counter_warnings;

    // ---- Style keyframe overlay (glow/blur/curve/colours/tilt) ---------------
    text::TextStyleKeyframes style_keyframes;
    bool has_style_keyframes{false};

    // ---- Cached render plan (built once per data change in buildPlan) ---------
    bool plan_empty{true};
    text::TextClipPaintStyle plan_paint;
    text::TextClipLayout plan_layout;
    std::optional<text::TextClipBackgroundStyle> plan_background;
    double plan_content_w{0.0};
    double plan_content_h{0.0};
    double plan_origin_x{0.0};
    double plan_origin_y{0.0};
};

} // namespace openshot
