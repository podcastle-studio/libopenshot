#include "TextClipReader.h"

#include "../Exceptions.h"
#include "../Frame.h"
#include "../Json.h"
#include "../gpu/GpuDevice.h"
#include "../gpu/GpuFrame.h"
#include "../gpu/GpuOffscreen.h"
#include "../subtitle/SkiaRenderer.h"
#include "TextAnimationRenderer.h"
#include "TextClipRenderer.h"
#include "TextDrawShared.h"
#include "TextGlowShader.h"
#include "counter/CounterEngine.h"
#include "counter/CounterJson.h"

#include <skia/include/core/SkBitmap.h>
#include <skia/include/core/SkCanvas.h>
#include <skia/include/core/SkColor.h>
#include <skia/include/core/SkImage.h>
#include <skia/include/core/SkImageInfo.h>
#include <skia/include/core/SkPaint.h>
#include <skia/include/core/SkPixmap.h>

#include <QColor>
#include <QImage>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <functional>
#include <iostream>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

namespace openshot {

namespace {

// Blur reach: cover ~3 σ of the gaussian (the rest is visually negligible).
constexpr double SHADOW_BLUR_SIGMA_MULTIPLIER = 3.0;

// Curved text is a single unbroken line bent along the path — collapse hard breaks (and the
// whitespace around them) to single spaces so it lays out as one line. Mirrors the frontend
// `value.replace(/\s*\n+\s*/g, ' ')`.
//
// A linear scan: every whitespace run that contains a newline becomes one space, which is what the
// regex \s*\n+\s* replaced. libstdc++'s regex recursed per character (a long whitespace run
// overflowed the stack and killed the worker) and was super-linear (8,000 spaces took ~8 s).
std::string collapseNewlines(const std::string& value) {
    const auto isSpace = [](char c) { return std::isspace(static_cast<unsigned char>(c)) != 0; };
    std::string out;
    out.reserve(value.size());
    for (size_t i = 0; i < value.size();) {
        if (!isSpace(value[i])) {
            out.push_back(value[i++]);
            continue;
        }
        size_t end = i;
        bool hasNewline = false;
        while (end < value.size() && isSpace(value[end])) hasNewline |= value[end++] == '\n';
        if (hasNewline)
            out.push_back(' ');
        else
            out.append(value, i, end - i);
        i = end;
    }
    return out;
}

// Outward margin (px) the text effects (shadow, stroke, gaussian blur, glow beams) extend beyond
// the bounding box, so the frame buffer reserves room for them and nothing is clipped.
//
// Per axis: the glow's god-rays are a homothety about the light source, so their reach on one axis
// depends only on that axis (see TextGlowRenderer::glowMarginFor). Sizing both axes from the longer
// one padded a 920 x 101 block by 623 px vertically where ~199 px is the bound — 11 MB of frame
// buffer for 0.4 MB of content, allocated, cleared and (with the GPU on) read back every frame.
std::pair<double, double> effectsMargin(const openshot::text::TextClipPaintStyle& paint,
                                        double contentWidth, double contentHeight) {
    const double strokeMargin = paint.stroke.has_value() ? paint.stroke->width : 0.0;
    double shadowMargin = 0.0;
    if (paint.dropShadow.has_value()) {
        shadowMargin = paint.dropShadow->distance + SHADOW_BLUR_SIGMA_MULTIPLIER * paint.dropShadow->blur;
    }
    double glowMarginX = 0.0, glowMarginY = 0.0;
    if (paint.glow.has_value()) {
        const double offX = paint.glow->sourceOffX * paint.fontSize;
        const double offY = paint.glow->sourceOffY * paint.fontSize;
        const double offMax = std::max(std::abs(offX), std::abs(offY));
        const double beamBlur = openshot::text::GLOW_BEAM_BLUR_RATIO * paint.fontSize;
        const double bloomPad = openshot::text::GLOW_BLOOM_BLUR_RATIO * paint.fontSize * 3.0;

        // What both axes got before. The per-axis value is clamped to it so the axis that bound
        // the old margin keeps it to the bit, and a glow that fitted before still fits.
        const double legacy = paint.glow->rayLen * (std::max(contentWidth, contentHeight) / 2.0 + offMax)
                              + offMax + beamBlur * 3.0;

        // Mirrors glowMarginFor: the composited glow spans the content box expanded by the
        // silhouette's own margin plus the beam reach measured from the light to the image corner.
        const double imageMargin = std::ceil(strokeMargin + beamBlur * 3.0 + 4.0);
        auto axis = [&](double extent, double off) {
            const double reach = paint.glow->rayLen * (imageMargin + extent / 2.0 + std::abs(off))
                                 + beamBlur * 3.0;
            return std::min(legacy, imageMargin + std::ceil(std::max(reach, bloomPad)));
        };
        glowMarginX = axis(contentWidth, offX);
        glowMarginY = axis(contentHeight, offY);
    }
    const double blurMargin = SHADOW_BLUR_SIGMA_MULTIPLIER * paint.blur;
    return {std::max({strokeMargin, shadowMargin, glowMarginX}) + blurMargin,
            std::max({strokeMargin, shadowMargin, glowMarginY}) + blurMargin};
}

text::TextAlignment parseAlignment(const std::string& s) {
    if (s == "LEFT") return text::TextAlignment::LEFT;
    if (s == "RIGHT") return text::TextAlignment::RIGHT;
    return text::TextAlignment::CENTER;
}

const char* alignmentToString(text::TextAlignment a) {
    switch (a) {
    case text::TextAlignment::LEFT:  return "LEFT";
    case text::TextAlignment::RIGHT: return "RIGHT";
    default:                          return "CENTER";
    }
}

text::TextTransform parseTransform(const std::string& s) {
    if (s == "UPPERCASE")  return text::TextTransform::UPPERCASE;
    if (s == "LOWERCASE")  return text::TextTransform::LOWERCASE;
    if (s == "CAPITALIZE") return text::TextTransform::CAPITALIZE;
    return text::TextTransform::NONE;
}

const char* transformToString(text::TextTransform t) {
    switch (t) {
    case text::TextTransform::UPPERCASE:  return "UPPERCASE";
    case text::TextTransform::LOWERCASE:  return "LOWERCASE";
    case text::TextTransform::CAPITALIZE: return "CAPITALIZE";
    default:                                return "NONE";
    }
}

void styleFromJson(const Json::Value& j, text::TextClipStyle& style) {
    if (!j["fontFamily"].isNull())            style.fontFamily = j["fontFamily"].asString();
    if (!j["italic"].isNull())                style.italic = j["italic"].asBool();
    if (!j["textAlign"].isNull())             style.textAlign = parseAlignment(j["textAlign"].asString());
    if (!j["textTransform"].isNull())         style.textTransform = parseTransform(j["textTransform"].asString());
    if (!j["color"].isNull())                 style.color = j["color"].asString();
    if (!j["lineHeight"].isNull())            style.lineHeight = j["lineHeight"].asDouble();
    if (!j["letterSpacing"].isNull())         style.letterSpacing = j["letterSpacing"].asDouble();
    if (!j["fontWeight"].isNull())            style.fontWeight = j["fontWeight"].asInt();
    if (!j["strokeColor"].isNull())           style.strokeColor = j["strokeColor"].asString();
    if (!j["strokeWidthRatio"].isNull())      style.strokeWidthRatio = j["strokeWidthRatio"].asDouble();
    if (!j["shadowColor"].isNull())           style.shadowColor = j["shadowColor"].asString();
    if (!j["shadowBlurRatio"].isNull())       style.shadowBlurRatio = j["shadowBlurRatio"].asDouble();
    if (!j["shadowDistanceRatio"].isNull())   style.shadowDistanceRatio = j["shadowDistanceRatio"].asDouble();
    if (!j["shadowAngle"].isNull())           style.shadowAngle = j["shadowAngle"].asDouble();
    if (!j["backgroundColor"].isNull())       style.backgroundColor = j["backgroundColor"].asString();
    if (!j["backgroundRadiusRatio"].isNull()) style.backgroundRadiusRatio = j["backgroundRadiusRatio"].asDouble();
    if (!j["backgroundPaddingXRatio"].isNull())style.backgroundPaddingXRatio = j["backgroundPaddingXRatio"].asDouble();
    if (!j["backgroundPaddingYRatio"].isNull())style.backgroundPaddingYRatio = j["backgroundPaddingYRatio"].asDouble();
    if (!j["blurRatio"].isNull())             style.blurRatio = j["blurRatio"].asDouble();
    if (!j["glowColor"].isNull())             style.glowColor = j["glowColor"].asString();
    if (!j["glowIntensityRatio"].isNull())    style.glowIntensityRatio = j["glowIntensityRatio"].asDouble();
    if (!j["glowRangeRatio"].isNull())        style.glowRangeRatio = j["glowRangeRatio"].asDouble();
    if (!j["glowDirectionX"].isNull())        style.glowDirectionX = j["glowDirectionX"].asDouble();
    if (!j["glowDirectionY"].isNull())        style.glowDirectionY = j["glowDirectionY"].asDouble();
    if (!j["curveAngle"].isNull())            style.curveAngle = j["curveAngle"].asDouble();
}

Json::Value styleToJson(const text::TextClipStyle& style) {
    Json::Value j(Json::objectValue);
    j["fontFamily"] = style.fontFamily;
    j["italic"] = style.italic;
    j["textAlign"] = alignmentToString(style.textAlign);
    j["textTransform"] = transformToString(style.textTransform);
    j["color"] = style.color;
    j["lineHeight"] = style.lineHeight;
    j["letterSpacing"] = style.letterSpacing;
    j["fontWeight"] = style.fontWeight;
    j["strokeWidthRatio"] = style.strokeWidthRatio;
    j["shadowBlurRatio"] = style.shadowBlurRatio;
    j["shadowDistanceRatio"] = style.shadowDistanceRatio;
    j["shadowAngle"] = style.shadowAngle;
    j["backgroundRadiusRatio"] = style.backgroundRadiusRatio;
    j["backgroundPaddingXRatio"] = style.backgroundPaddingXRatio;
    j["backgroundPaddingYRatio"] = style.backgroundPaddingYRatio;
    j["glowIntensityRatio"] = style.glowIntensityRatio;
    j["glowRangeRatio"] = style.glowRangeRatio;
    j["glowDirectionX"] = style.glowDirectionX;
    j["glowDirectionY"] = style.glowDirectionY;
    if (style.strokeColor.has_value())     j["strokeColor"]     = *style.strokeColor;
    if (style.shadowColor.has_value())     j["shadowColor"]     = *style.shadowColor;
    if (style.backgroundColor.has_value()) j["backgroundColor"] = *style.backgroundColor;
    if (style.blurRatio.has_value())       j["blurRatio"]       = *style.blurRatio;
    if (style.glowColor.has_value())       j["glowColor"]       = *style.glowColor;
    if (style.curveAngle.has_value())      j["curveAngle"]      = *style.curveAngle;
    return j;
}

void transformationFromJson(const Json::Value& j, text::TextTransformation& t) {
    if (!j["size"].isNull())     t.size = j["size"].asDouble();
    if (!j["rotation"].isNull()) t.rotation = j["rotation"].asDouble();
    if (!j["maxWidth"].isNull()) t.maxWidth = j["maxWidth"].asDouble();
    if (!j["tiltX"].isNull())    t.tiltX = j["tiltX"].asDouble();
    if (!j["tiltY"].isNull())    t.tiltY = j["tiltY"].asDouble();
    if (j["position"].isObject()) {
        if (!j["position"]["x"].isNull()) t.positionX = j["position"]["x"].asDouble();
        if (!j["position"]["y"].isNull()) t.positionY = j["position"]["y"].asDouble();
    }
}

Json::Value transformationToJson(const text::TextTransformation& t) {
    Json::Value j(Json::objectValue);
    j["size"] = t.size;
    j["rotation"] = t.rotation;
    j["maxWidth"] = t.maxWidth;
    j["tiltX"] = t.tiltX;
    j["tiltY"] = t.tiltY;
    Json::Value pos(Json::objectValue);
    pos["x"] = t.positionX;
    pos["y"] = t.positionY;
    j["position"] = pos;
    return j;
}

} // namespace

// ---------------------------------------------------------------------------
// Construction
// ---------------------------------------------------------------------------

TextClipReader::TextClipReader()
    : project_width(1920), project_height(1080), frame_width(0), frame_height(0), is_open(false), dirty(true)
{
    Open();
    Close();
}

TextClipReader::TextClipReader(int project_width_, int project_height_, const text::TextClipData& data_)
    : project_width(project_width_), project_height(project_height_), frame_width(0), frame_height(0),
      data(data_), is_open(false), dirty(true)
{
    Open();
    Close();
}

TextClipReader::~TextClipReader() = default;

// ---------------------------------------------------------------------------
// Open / Close
// ---------------------------------------------------------------------------

void TextClipReader::Open() {
    if (is_open) return;
    buildPlan();       // computes frame_width / frame_height + cached render plan
    glow_cache.reset();   // the plan the cached glow was built from is gone
    initInfo();
    dirty = false;
    is_open = true;
}

void TextClipReader::Close() {
    if (!is_open) return;
    is_open = false;
    rendered_image.reset();
    // The resting surface goes back to the pool with the clip. The Timeline closes a clip the
    // moment it stops intersecting the frame, so this is what keeps a finished clip's frame --
    // 46 MB for a 4K glow -- from staying in VRAM until the export ends: 45 text clips held 45
    // surfaces that way (2026-09-30). Close() runs on the thread that rendered it; if it did
    // not, the release would miss its pool and be counted, not crash (GpuFrame::~GpuFrame).
    rendered_gpu.reset();
    glow_cache.reset();
    info.vcodec = "";
    info.acodec = "";
}

void TextClipReader::initInfo() {
    // Animated text is a frame SEQUENCE (each frame differs); static text is a single image.
    const bool sequence = has_animation || counter_plan.has_value();
    const double seqFps = has_animation ? anim_fps : counter_fps;
    const int fpsNum = sequence ? std::max(1, static_cast<int>(std::lround(seqFps))) : 30;

    info.has_audio = false;
    info.has_video = true;
    info.has_alpha = true;
    info.has_single_image = !sequence;
    info.file_size = 0;
    info.vcodec = "QImage";
    info.width = std::max(1, frame_width);
    info.height = std::max(1, frame_height);
    info.pixel_ratio.num = 1;
    info.pixel_ratio.den = 1;
    info.duration = 60 * 60 * 1; // 1 hour
    info.fps.num = fpsNum;
    info.fps.den = 1;
    info.video_timebase.num = 1;
    info.video_timebase.den = fpsNum;
    info.video_length = static_cast<int64_t>(std::round(info.duration * info.fps.ToDouble()));

    Fraction dar(info.width * info.pixel_ratio.num, info.height * info.pixel_ratio.den);
    dar.Reduce();
    info.display_ratio.num = dar.num;
    info.display_ratio.den = dar.den;
}

// ---------------------------------------------------------------------------
// Rendering
// ---------------------------------------------------------------------------

void TextClipReader::buildPlan() {
    if (project_width <= 0 || data.value.empty()) {
        // Minimal 1×1 transparent placeholder — keeps Clip/Frame happy.
        plan_empty = true;
        frame_width = 1;
        frame_height = 1;
        bounding_width = 0.0;
        bounding_height = 0.0;
        frame_center_project_x = data.transformation.positionX;
        frame_center_project_y = data.transformation.positionY;
        has_animation = false;
        has_tilt = false;
        timeline.reset();
        return;
    }
    plan_empty = false;
    has_tilt = data.transformation.tiltX != 0.0 || data.transformation.tiltY != 0.0;

    // 1. Compute paint + background + layout (using only a measuring SkiaRenderer).
    const text::TextClipPaintStyle paint =
        text::convertTextStyleToPaintStyle(data.style, data.transformation, project_width);

    // `layoutPaint` drives line breaks at LAYOUT_REFERENCE_SIZE so wrap decisions are stable across
    // `transformation.size`, and at the aspect-ratio-correct reference width (Full HD long side) so
    // they are also stable across export resolution. Using the real project_width here would let the
    // measuring font size (and thus Skia's non-linear metrics) reflow the text at 4K. The sizeScale
    // in layoutTextAtReferenceSize divides it back out, keeping geometry correct.
    // See BACKEND_PATCH_LINE_CALCULATION.md.
    text::TextTransformation refTransformation = data.transformation;
    refTransformation.size = text::LAYOUT_REFERENCE_SIZE;
    const text::TextClipPaintStyle layoutPaint = text::convertTextStyleToPaintStyle(
        data.style, refTransformation, text::layoutReferenceProjectWidth(project_width, project_height));

    const auto background = text::convertBackgroundStyle(data.style, paint);

    // Curving is active if the static style curves OR a curveAngle keyframe does — either way the
    // layout must be newline-collapsed to a single line, so the cached plan_layout is valid for the
    // per-frame curved render (resolvePlanAtFrame reuses it, only recomputing the arc geometry).
    const bool curveKeyframed = has_style_keyframes && style_keyframes.curveAngle.has_value();
    const bool isCurved = paint.curveAngle.has_value() || curveKeyframed;

    // When the base is flat but curveAngle is keyframed, borrow frame 1's angle for the base
    // geometry so curvedGeometryForLayout has an angle to work with.
    text::TextClipPaintStyle curvePaint = paint;
    if (curveKeyframed && !curvePaint.curveAngle.has_value())
        curvePaint.curveAngle = style_keyframes.curveAngle->GetValue(1);

    std::string transformed = text::transformTextValue(data.value, data.style.textTransform);
    if (isCurved) transformed = collapseNewlines(transformed);

    // maxWidth is a dimensionless multiplier of the canvas-and-size scale; convert to pixels.
    // See BACKEND_PATCH_MAX_WIDTH_SIZE_RELATIVE.md. Curved text never wraps (single line).
    const double maxWidthPx = data.transformation.maxWidth > 0.0
        ? project_width * text::SIZE_BASE_COEFFICIENT
              * data.transformation.size * data.transformation.maxWidth
        : 0.0;
    const double wrapWidth    = isCurved ? 1e18 : (maxWidthPx > 0.0 ? maxWidthPx : 1e9);
    const double userMaxWidth = isCurved ? 0.0 : maxWidthPx;

    // Layout needs a canvas-less renderer for font measurement only. Skia requires a canvas,
    // so spin up a tiny dummy bitmap just to satisfy the API. The canvas isn't drawn to.
    SkBitmap measureBitmap;
    measureBitmap.allocPixels(SkImageInfo::MakeN32Premul(1, 1));
    SkCanvas measureCanvas(measureBitmap);
    subtitle::SkiaRenderer measureRenderer(&measureCanvas);

    const text::TextClipLayout layout = text::layoutTextAtReferenceSize(
        transformed, paint, layoutPaint, wrapWidth, userMaxWidth, &measureRenderer);

    // 2. Content box: the flat text block, or the curved arc's bounding box when curving.
    double contentWidth = layout.layoutWidth;
    double contentHeight = layout.textHeight;
    if (isCurved) {
        const text::CurvedTextGeometry geometry = text::curvedGeometryForLayout(layout, curvePaint);
        contentWidth = geometry.width;
        contentHeight = geometry.height;
    }

    const double bgPaddingX = background.has_value() ? background->paddingX : 0.0;
    const double bgPaddingY = background.has_value() ? background->paddingY : 0.0;
    const double boundingWidth  = contentWidth  + 2.0 * bgPaddingX;
    const double boundingHeight = contentHeight + 2.0 * bgPaddingY;
    bounding_width  = boundingWidth;
    bounding_height = boundingHeight;

    // 2a. Apply alignment anchoring to derive the bbox CENTRE on the project canvas.
    //     position.x is interpreted as:
    //       LEFT   -> left edge of bbox    (centre = positionX + boundingWidth/2)
    //       CENTER -> centre of bbox       (centre = positionX)
    //       RIGHT  -> right edge of bbox   (centre = positionX - boundingWidth/2)
    //     position.y is always the vertical centre.
    const double alignmentOffset = text::alignmentOffsetX(data.style.textAlign, boundingWidth);
    frame_center_project_x = data.transformation.positionX + alignmentOffset;
    frame_center_project_y = data.transformation.positionY;

    // 2b. Counter: the layout above is the FINAL text; the plan replaces each animated number's
    //     span by the engine's digit cells. Placement stays that of the final text -- the content
    //     box keeps its centre and the frame grows symmetrically by however far the counting
    //     text reaches past it (counter_plan->over*).
    counter_plan.reset();
    counter_warnings.clear();
    if (counter_fx.has_value()) {
        counter_plan = text::buildCounterPlan(transformed, *counter_fx, layout, curvePaint, layoutPaint,
                                              counter_duration_sec, counter_fps > 0.0 ? counter_fps : anim_fps,
                                              &measureRenderer, counter_warnings);
        for (const std::string& w : counter_warnings) std::cerr << "TextClipReader: " << w << std::endl;
    }
    // Whole pixels: the buffer is ceil()ed and the content centred in it, so a fractional pad
    // would move the text by a fraction of a pixel against the same clip without a counter.
    const double counterOverX = counter_plan ? std::ceil(std::max(counter_plan->overLeft, counter_plan->overRight)) : 0.0;
    const double counterOverY = counter_plan ? std::ceil(std::max(counter_plan->overTop, counter_plan->overBottom)) : 0.0;

    // 3. Resolve the animation timeline. Active only when an animation slot is set, the clip has
    //    a positive duration, and preset keyframe data is available to drive it.
    timeline.reset();
    has_animation = false;
    anim_unit_counts = text::UnitCounts{};
    if (animations.hasActive() && anim_duration_sec > 0.0 && !presets.empty()) {
        timeline = text::buildAnimationTimeline(animations, anim_duration_sec);
        has_animation = timeline.has_value();
        // A counter's number is one stagger unit whatever digits it shows.
        anim_unit_counts = counter_plan ? counter_plan->unitCounts : text::countAnimationUnits(layout);
    }

    // Cache the plan for per-frame rendering. Origin = top-left of the content box; the
    // background extends paddingX/Y beyond it, so centring the content box on (0,0) means
    // top-left = (-contentWidth/2, -contentHeight/2). Set BEFORE frame sizing so the worst-case
    // pass (resolvePlanAtFrame) can read plan_layout / plan_content_* for curved geometry.
    plan_paint = paint;
    plan_layout = layout;
    plan_background = background;
    plan_content_w = contentWidth;
    plan_content_h = contentHeight;
    plan_origin_x = -contentWidth / 2.0;
    plan_origin_y = -contentHeight / 2.0;

    // 4/5. Frame buffer sizing. The buffer must bound EVERY frame, so it is sized to the worst case
    // across the whole timeline: the animation reach (computeAnimatedExtent), the static/keyframed
    // 3D-tilt AABB, and the effect margins (shadow/stroke/blur/glow), all wrapped in the 2D-rotation
    // AABB. Background padding is static; only colours/glow/blur/tilt/curve vary per frame.
    const double bgPadX = background.has_value() ? background->paddingX : 0.0;
    const double bgPadY = background.has_value() ? background->paddingY : 0.0;

    double animHalfW = 0.0, animHalfH = 0.0;
    if (has_animation) {
        const text::AnimatedExtent extent = text::computeAnimatedExtent(
            layout, paint, boundingWidth + 2.0 * counterOverX, boundingHeight + 2.0 * counterOverY,
            *timeline, presets, anim_unit_counts);
        animHalfW = extent.halfWidth;
        animHalfH = extent.halfHeight;
    }

    // Axis-aligned extent of one frame given its (possibly keyframed) paint / content box / tilt.
    const double rotationRad = data.transformation.rotation * M_PI / 180.0;
    const double rotC = std::abs(std::cos(rotationRad));
    const double rotS = std::abs(std::sin(rotationRad));
    auto extentFor = [&](const text::TextClipPaintStyle& p, double cw, double ch,
                         double padX, double padY, double tiltX, double tiltY) -> std::pair<double, double> {
        double halfW = (cw + 2.0 * padX) / 2.0 + counterOverX;
        double halfH = (ch + 2.0 * padY) / 2.0 + counterOverY;
        if (has_animation) { halfW = std::max(halfW, animHalfW); halfH = std::max(halfH, animHalfH); }
        if (tiltX != 0.0 || tiltY != 0.0) {
            const text::TextClipAnimationFrame f = text::buildStatic3DFrame(tiltX, tiltY);
            const SkMatrix m = text::animationMatrix(f.props, p.fontSize, 2.0 * halfW, 2.0 * halfH, f.flags);
            const SkRect box = SkRect::MakeLTRB(static_cast<float>(-halfW), static_cast<float>(-halfH),
                                                static_cast<float>(halfW), static_cast<float>(halfH));
            SkRect mapped;
            m.mapRect(&mapped, box);
            halfW = std::max({std::abs(static_cast<double>(mapped.fLeft)), std::abs(static_cast<double>(mapped.fRight)), halfW});
            halfH = std::max({std::abs(static_cast<double>(mapped.fTop)),  std::abs(static_cast<double>(mapped.fBottom)), halfH});
        }
        const auto [fxPadX, fxPadY] = effectsMargin(p, cw, ch);
        const double preW = 2.0 * halfW + 2.0 * fxPadX;
        const double preH = 2.0 * halfH + 2.0 * fxPadY;
        return {preW * rotC + preH * rotS, preW * rotS + preH * rotC};
    };

    std::pair<double, double> aabb = extentFor(paint, contentWidth, contentHeight,
                                               bgPadX, bgPadY,
                                               data.transformation.tiltX, data.transformation.tiltY);
    double aabbW = aabb.first, aabbH = aabb.second;

    // Keyframed style/tilt: expand to the worst case across the whole animated range. The frame
    // extent is NON-MONOTONIC in several channels (e.g. a curveAngle arc bounding box peaks near
    // 180 deg; a BEZIER ease can overshoot past its endpoints), so sampling only the keyframe
    // control points would miss interior peaks and under-size the buffer (→ mid-animation clipping).
    // Instead sweep every frame across [1, lastFrame], capped to a sane sample budget for long clips.
    if (has_style_keyframes && style_keyframes.affectsFrameSize()) {
        int64_t lastFrame = 1;
        auto trackNum = [&](const std::optional<openshot::Keyframe>& k) {
            if (!k) return;
            for (int64_t i = 0; i < k->GetCount(); ++i)
                lastFrame = std::max(lastFrame, static_cast<int64_t>(std::llround(k->GetPoint(i).co.X)));
        };
        trackNum(style_keyframes.tiltX); trackNum(style_keyframes.tiltY);
        trackNum(style_keyframes.glowIntensityRatio); trackNum(style_keyframes.glowRangeRatio);
        trackNum(style_keyframes.glowDirectionX); trackNum(style_keyframes.glowDirectionY);
        trackNum(style_keyframes.blurRatio); trackNum(style_keyframes.curveAngle);
        trackNum(style_keyframes.strokeWidthRatio);
        trackNum(style_keyframes.shadowBlurRatio); trackNum(style_keyframes.shadowDistanceRatio);
        trackNum(style_keyframes.shadowAngle);
        trackNum(style_keyframes.backgroundPaddingXRatio); trackNum(style_keyframes.backgroundPaddingYRatio);
        trackNum(style_keyframes.backgroundRadiusRatio);
        // Colour channels are time-indexed; convert their last point to a frame.
        auto trackCol = [&](const text::ColorKeyframeChannel& ch) {
            for (const auto& p : ch.points)
                lastFrame = std::max(lastFrame, static_cast<int64_t>(std::llround(p.timeSec * anim_fps)) + 1);
        };
        trackCol(style_keyframes.color); trackCol(style_keyframes.strokeColor);
        trackCol(style_keyframes.shadowColor); trackCol(style_keyframes.backgroundColor);
        trackCol(style_keyframes.glowColor);

        constexpr int64_t kMaxSamples = 400;
        const int64_t step = std::max<int64_t>(1, (lastFrame + kMaxSamples - 1) / kMaxSamples);
        for (int64_t fr = 1; fr <= lastFrame; fr += step) {
            const ResolvedPlan rp = resolvePlanAtFrame(fr);
            const double fPadX = rp.background.has_value() ? rp.background->paddingX : 0.0;
            const double fPadY = rp.background.has_value() ? rp.background->paddingY : 0.0;
            const std::pair<double, double> e =
                extentFor(rp.paint, rp.content_w, rp.content_h, fPadX, fPadY, rp.tiltX, rp.tiltY);
            aabbW = std::max(aabbW, e.first);
            aabbH = std::max(aabbH, e.second);
        }
    }

    // 6. Never larger than can be seen. The Clip draws this buffer centred on the text's project
    // position, at a scale of at most 1 (the service renders at the largest keyframed size and
    // only scales down), so no pixel farther than the project diagonal from the centre can land on
    // the canvas -- whatever the position or rotation. A box zoom can reach far past that: Hyper
    // Zoom (sx 10 + blur) on one word at 4K asked for 46,321 x 11,701, more than any GPU texture,
    // so every frame fell back to a 2 GB raster QImage and OOM-killed the worker. Cropping
    // symmetrically keeps the centre, so placement does not move.
    const double visibleSpan = 2.0 * std::hypot(static_cast<double>(project_width),
                                                static_cast<double>(project_height));
    aabbW = std::min(aabbW, visibleSpan);
    aabbH = std::min(aabbH, visibleSpan);

    frame_width  = std::max(1, static_cast<int>(std::ceil(aabbW)));
    frame_height = std::max(1, static_cast<int>(std::ceil(aabbH)));
}

TextClipReader::ResolvedPlan TextClipReader::cachedPlan() const {
    ResolvedPlan p;
    p.paint = plan_paint;
    p.background = plan_background;
    p.content_w = plan_content_w;
    p.content_h = plan_content_h;
    p.origin_x = plan_origin_x;
    p.origin_y = plan_origin_y;
    p.tiltX = data.transformation.tiltX;
    p.tiltY = data.transformation.tiltY;
    return p;
}

TextClipReader::ResolvedPlan TextClipReader::resolvePlanAtFrame(int64_t frame) const {
    // Overwrite the keyframed fields on a copy of the static style/transformation.
    text::TextClipStyle s = data.style;
    text::TextTransformation tf = data.transformation;
    const text::TextStyleKeyframes& kf = style_keyframes;

    if (kf.tiltX) tf.tiltX = kf.tiltX->GetValue(frame);
    if (kf.tiltY) tf.tiltY = kf.tiltY->GetValue(frame);
    if (kf.glowIntensityRatio) s.glowIntensityRatio = kf.glowIntensityRatio->GetValue(frame);
    if (kf.glowRangeRatio)     s.glowRangeRatio     = kf.glowRangeRatio->GetValue(frame);
    if (kf.glowDirectionX)     s.glowDirectionX     = kf.glowDirectionX->GetValue(frame);
    if (kf.glowDirectionY)     s.glowDirectionY     = kf.glowDirectionY->GetValue(frame);
    if (kf.blurRatio)          s.blurRatio          = kf.blurRatio->GetValue(frame);
    if (kf.curveAngle)         s.curveAngle         = kf.curveAngle->GetValue(frame);
    if (kf.strokeWidthRatio)   s.strokeWidthRatio   = kf.strokeWidthRatio->GetValue(frame);
    if (kf.shadowBlurRatio)    s.shadowBlurRatio    = kf.shadowBlurRatio->GetValue(frame);
    if (kf.shadowDistanceRatio)s.shadowDistanceRatio= kf.shadowDistanceRatio->GetValue(frame);
    if (kf.shadowAngle)        s.shadowAngle        = kf.shadowAngle->GetValue(frame);
    if (kf.backgroundPaddingXRatio) s.backgroundPaddingXRatio = kf.backgroundPaddingXRatio->GetValue(frame);
    if (kf.backgroundPaddingYRatio) s.backgroundPaddingYRatio = kf.backgroundPaddingYRatio->GetValue(frame);
    if (kf.backgroundRadiusRatio)   s.backgroundRadiusRatio   = kf.backgroundRadiusRatio->GetValue(frame);

    // Colour channels are time-indexed (seconds) and resolve to a CSS string the paint path parses.
    const double tSec = std::max(0.0, static_cast<double>(frame - 1) / anim_fps);
    if (!kf.color.empty())
        s.color = text::sampleColorChannel(kf.color, tSec, s.color);
    if (!kf.strokeColor.empty())
        s.strokeColor = text::sampleColorChannel(kf.strokeColor, tSec, s.strokeColor.value_or(""));
    if (!kf.shadowColor.empty())
        s.shadowColor = text::sampleColorChannel(kf.shadowColor, tSec, s.shadowColor.value_or(""));
    if (!kf.backgroundColor.empty())
        s.backgroundColor = text::sampleColorChannel(kf.backgroundColor, tSec, s.backgroundColor.value_or(""));
    if (!kf.glowColor.empty())
        s.glowColor = text::sampleColorChannel(kf.glowColor, tSec, s.glowColor.value_or(""));

    ResolvedPlan p;
    p.paint = text::convertTextStyleToPaintStyle(s, tf, project_width);
    p.background = text::convertBackgroundStyle(s, p.paint);
    // Only a keyframed curveAngle changes glyph geometry (wrapping/layout are stable), so recompute
    // the curved content box per frame; otherwise reuse the cached (flat or static-curve) content.
    if (p.paint.curveAngle.has_value()) {
        const text::CurvedTextGeometry g = text::curvedGeometryForLayout(plan_layout, p.paint);
        p.content_w = g.width;
        p.content_h = g.height;
    } else {
        p.content_w = plan_content_w;
        p.content_h = plan_content_h;
    }
    p.origin_x = -p.content_w / 2.0;
    p.origin_y = -p.content_h / 2.0;
    p.tiltX = tf.tiltX;
    p.tiltY = tf.tiltY;
    return p;
}

void TextClipReader::drawFrame(SkCanvas* canvas, subtitle::ColorConvention convention,
                               const ResolvedPlan& plan,
                               const std::optional<text::TextClipAnimationFrame>& animation,
                               double counterTime, const Exposure& exposure) {
    if (exposure.size() > 1 && !counter_plan && drawExposure(canvas, convention, plan, animation, exposure))
        return;
    subtitle::SkiaRenderer renderer(canvas, convention);

    // Centre the content box at the frame's centre; rotate around that centre.
    canvas->save();
    canvas->translate(static_cast<float>(frame_width)  / 2.0f,
                      static_cast<float>(frame_height) / 2.0f);
    if (data.transformation.rotation != 0.0) {
        canvas->rotate(static_cast<float>(data.transformation.rotation));
    }
    // A style keyframe can move the glow's colour, intensity or geometry between frames, so
    // only a clip without one gets the cache; everything else it depends on is fixed by the
    // plan. renderTextFrame narrows this further — only the BLOCK-mode paths take it.
    if (counter_plan) {
        text::renderCounterFrame(*counter_plan, counterTime, plan_layout, plan.paint, plan.background,
                                 plan.origin_x, plan.origin_y, 1.0, animation, &renderer);
    } else {
        text::renderTextFrame(plan_layout, plan.paint, plan.background,
                              plan.origin_x, plan.origin_y, 1.0, animation, &renderer,
                              has_style_keyframes ? nullptr : &glow_cache);
    }
    canvas->restore();
}

bool TextClipReader::drawExposure(SkCanvas* canvas, subtitle::ColorConvention convention, const ResolvedPlan& plan,
                                  const std::optional<text::TextClipAnimationFrame>& animation,
                                  const Exposure& exposure) {
    // The frame buffer is already sized to the text's reach, so the accumulation covers all of it.
    constexpr long long MAX_ACCUMULATION_PIXELS = 4096LL * 4096LL;
    const long long pixels = static_cast<long long>(frame_width) * frame_height;
    if (pixels <= 0 || pixels > MAX_ACCUMULATION_PIXELS) return false;
    const int n = static_cast<int>(exposure.size());

    text::BlockBakeCache bakes;   // block mode: one bake per band serves every sample
    auto draw = [&](SkCanvas* target, const std::optional<text::TextClipAnimationFrame>& frame,
                    text::TextFramePass pass, text::GlowFrameCache* glowCache,
                    const text::ShutterSample* sample) {
        subtitle::SkiaRenderer renderer(target, convention);
        target->save();
        target->translate(static_cast<float>(frame_width) / 2.0f, static_cast<float>(frame_height) / 2.0f);
        if (data.transformation.rotation != 0.0) target->rotate(static_cast<float>(data.transformation.rotation));
        text::renderTextFrame(plan_layout, plan.paint, plan.background, plan.origin_x, plan.origin_y, 1.0,
                              frame, &renderer, glowCache, pass, sample);
        target->restore();
    };
    auto composite = [&](const sk_sp<SkImage>& image) {
        if (!image) return;
        canvas->save();
        canvas->resetMatrix();
        canvas->drawImage(image.get(), 0.0f, 0.0f);
        canvas->restore();
    };

    // One band averaged over the exposure, then composited over what the canvas already holds.
    std::function<void(text::TextFramePass)> expose;
    GpuOffscreen accum;
    SkBitmap sample, average;
    std::vector<uint16_t> sum;
    if (GpuOffscreen::IsGpuBacked(canvas)) {
        // GPU: every sample drawn into a layer added at 1/N to a float buffer.
        accum = GpuOffscreen::Match(canvas, frame_width, frame_height, kRGBA_F16_SkColorType);
        if (!accum) return false;
        expose = [&](text::TextFramePass pass) {
            SkCanvas* acc = accum.canvas();
            acc->clear(SK_ColorTRANSPARENT);
            const text::ShutterSample sample{1.0 / n, &bakes};
            for (const auto& frame : exposure) draw(acc, frame, pass, nullptr, &sample);
            composite(accum.snapshot());
        };
    } else {
        // Raster: every sample drawn into one premultiplied 8-bit buffer and summed in integers --
        // the exact average, rounded once, and a fraction of what float blending costs on a CPU.
        const SkImageInfo info = SkImageInfo::MakeN32Premul(frame_width, frame_height);
        if (!sample.tryAllocPixels(info) || !average.tryAllocPixels(info)) return false;
        sum.assign(static_cast<size_t>(pixels) * 4, 0);
        expose = [&](text::TextFramePass pass) {
            std::fill(sum.begin(), sum.end(), static_cast<uint16_t>(0));
            for (const auto& frame : exposure) {
                sample.eraseColor(SK_ColorTRANSPARENT);
                SkCanvas target(sample);
                const text::ShutterSample shared{1.0, &bakes, false};   // drawn normally: summed below
                draw(&target, frame, pass, nullptr, &shared);
                for (int y = 0; y < frame_height; ++y) {
                    const uint8_t* src = static_cast<const uint8_t*>(sample.getAddr(0, y));
                    uint16_t* acc = sum.data() + static_cast<size_t>(y) * frame_width * 4;
                    for (int x = 0; x < frame_width * 4; ++x) acc[x] = static_cast<uint16_t>(acc[x] + src[x]);
                }
            }
            const uint32_t half = static_cast<uint32_t>(n) / 2;
            for (int y = 0; y < frame_height; ++y) {
                uint8_t* dst = static_cast<uint8_t*>(average.getAddr(0, y));
                const uint16_t* acc = sum.data() + static_cast<size_t>(y) * frame_width * 4;
                for (int x = 0; x < frame_width * 4; ++x) dst[x] = static_cast<uint8_t>((acc[x] + half) / n);
            }
            average.notifyPixelsChanged();
            composite(average.asImage());
        };
    }

    if (plan.paint.glow.has_value()) {
        expose(text::TextFramePass::BelowGlow);
        // The glow is drawn once, at the frame's own moment: it is soft already, and marching it per
        // sample would multiply the most expensive pass of the text engine by N.
        draw(canvas, animation, text::TextFramePass::Glow, has_style_keyframes ? nullptr : &glow_cache, nullptr);
        expose(text::TextFramePass::AboveGlow);
    } else {
        expose(text::TextFramePass::All);
    }
    return true;
}

std::optional<text::TextClipAnimationFrame> TextClipReader::animationFrameAt(double elapsedSec) const {
    if (!has_animation || !timeline.has_value()) return std::nullopt;
    const text::FramePlan plan = text::planFrame(elapsedSec, *timeline, anim_unit_counts, presets);
    if (!plan.presetId.has_value()) return std::nullopt;
    const auto it = presets.find(*plan.presetId);
    if (it == presets.end()) return std::nullopt;
    return text::buildAnimationFrame(plan, it->second, elapsedSec);
}

std::vector<double> TextClipReader::shutterSampleTimes(double elapsedSec) const {
    // A counter clip's digits have their own shutter (CounterFx::shutter); its text animation is
    // drawn at the frame's moment.
    if (!has_animation || !timeline.has_value() || plan_empty || anim_fps <= 0.0 || counter_plan) return {};
    double shutter = text::TEXT_SHUTTER_ANGLE;
    // Measurement only: OPENSHOT_TEXT_SHUTTER=<degrees> (0 = off). The render contract is 180.
    if (const char* env = std::getenv("OPENSHOT_TEXT_SHUTTER")) shutter = std::max(0.0, std::atof(env));
    if (shutter <= 0.0) return {};

    const double duration = timeline->textDuration;
    const double half = shutter / 720.0 / anim_fps;
    auto at = [&](double t) { return animationFrameAt(std::min(std::max(t, 0.0), duration)); };
    const auto open = at(elapsedSec - half);
    const auto mid = at(elapsedSec);
    const auto close = at(elapsedSec + half);
    const double blockW = plan_content_w + (plan_background ? 2.0 * plan_background->paddingX : 0.0);
    const double blockH = plan_content_h + (plan_background ? 2.0 * plan_background->paddingY : 0.0);
    auto travel = [&](const auto& a, const auto& b) {
        return text::animationTravel(a, b, plan_layout, plan_paint, blockW, blockH);
    };
    const double reach = std::max({travel(open, mid), travel(mid, close), travel(open, close)});
    const int n = text::counter::motionBlurSamples(reach, text::TEXT_MAX_SHUTTER_SAMPLES);
    if (n <= 1) return {};
    return text::counter::shutterSampleTimes(elapsedSec, shutter, anim_fps, n, duration);
}

std::shared_ptr<openshot::GpuFrame> TextClipReader::renderToGpuFrame(
    const ResolvedPlan& plan,
    const std::optional<text::TextClipAnimationFrame>& animation,
    double counterTime, const Exposure& exposure) {
    // An empty plan keeps the 1x1 transparent QImage: not worth a surface, and the caller
    // has a cheaper answer for it.
    if (plan_empty || !GpuDevice::Instance().available())
        return nullptr;

    std::shared_ptr<GpuFrame> gpu =
        GpuFrame::Create(frame_width, frame_height, kRGBA_8888_SkColorType);
    if (!gpu)
        return nullptr;   // pool exhausted; the caller falls back and merely looks slower
    SkCanvas* canvas = gpu->canvas();
    if (!canvas)
        return nullptr;

    // Pooled surfaces are recycled, so this is load-bearing, not tidiness.
    canvas->clear(SK_ColorTRANSPARENT);
    drawFrame(canvas, subtitle::ColorConvention::Logical, plan, animation, counterTime, exposure);
    return gpu;
}

std::shared_ptr<QImage> TextClipReader::renderToQImage(
    const ResolvedPlan& plan,
    const std::optional<text::TextClipAnimationFrame>& animation,
    double counterTime, const Exposure& exposure) {
    if (plan_empty) {
        auto img = std::make_shared<QImage>(1, 1, QImage::Format_RGBA8888_Premultiplied);
        img->fill(QColor(0, 0, 0, 0));
        return img;
    }

    auto img = std::make_shared<QImage>(frame_width, frame_height, QImage::Format_RGBA8888_Premultiplied);
    img->fill(QColor(0, 0, 0, 0));

    // N32 premultiplied over the QImage's own buffer. A GPU frame is kRGBA_8888 and this is
    // BGRA on x86, but that is exactly why the readback below lands the same bytes as drawing
    // straight into it: SkiaRenderer::parseColorString swaps R and B as a LOGICAL colour
    // convention, and converting kRGBA_8888 -> N32 on the way out undoes it once, just as
    // storing a swapped colour into a BGRA surface does. See plan step 2.3.
    const SkImageInfo skiaInfo = SkImageInfo::MakeN32Premul(frame_width, frame_height);

    // One GPU surface for the frame, read back once at the end — instead of a raster canvas
    // that has to upload every offscreen the text engine builds. Falls back silently: with the
    // GPU off, or if anything in the round trip fails, the raster path below runs unchanged.
    if (GpuDevice::Instance().available()) {
        if (std::shared_ptr<GpuFrame> gpu = GpuFrame::Create(frame_width, frame_height, kN32_SkColorType)) {
            SkCanvas* canvas = gpu->canvas();
            if (canvas) {
                // Pooled surfaces are recycled, so this is load-bearing, not tidiness.
                canvas->clear(SK_ColorTRANSPARENT);
                drawFrame(canvas, subtitle::ColorConvention::QImageBytes, plan, animation, counterTime, exposure);
                SkPixmap pixels(skiaInfo, img->bits(), img->bytesPerLine());
                if (gpu->readback(pixels))
                    return img;
                // Readback failed after drawing, so the QImage may hold a partial frame.
                // Start again on the raster path rather than return it.
                img->fill(QColor(0, 0, 0, 0));
            }
        }
    }

    SkBitmap bitmap;
    if (!bitmap.installPixels(skiaInfo, img->bits(), img->bytesPerLine())) {
        return img;
    }
    SkCanvas canvas(bitmap);
    drawFrame(&canvas, subtitle::ColorConvention::QImageBytes, plan, animation, counterTime, exposure);

    return img;
}

void TextClipReader::renderToImage() {
    rendered_image = renderToQImage(cachedPlan(), restingFrame(), counterRestTime());
}

double TextClipReader::counterRestTime() const {
    return counter_plan ? counter_plan->duration : 0.0;
}

bool TextClipReader::counterMovingAt(double elapsedSec) const {
    if (!counter_plan) return false;
    // Half an exposure past the settle time the shutter no longer sees any motion either.
    const double halfShutter = std::max(0.0, counter_plan->fx.shutter) / 720.0 / counter_plan->fps;
    return elapsedSec < counter_plan->settle + halfShutter + 1e-9;
}

std::optional<text::TextClipAnimationFrame> TextClipReader::restingFrame() const {
    // A resting frame carrying only the static 3D tilt (if any) — constant across frames, so the
    // single-image cache still holds. Without tilt this is a plain static render (std::nullopt).
    std::optional<text::TextClipAnimationFrame> frame;
    if (has_tilt) {
        frame = text::buildStatic3DFrame(data.transformation.tiltX, data.transformation.tiltY);
    }
    // Animated clips render their ACTIVE frames through the confined word-texture / char path (which
    // bakes the drop shadow into a bounded offscreen). Bake this cached RESTING frame the same way so
    // the shadow can't pop between the resting render (flat = unbounded full-buffer shadow) and the
    // animated frames when the animation starts — regardless of when in the clip that happens.
    if (has_animation) {
        if (!frame) frame = text::buildStatic3DFrame(0.0, 0.0);
        frame->forceBlockTexture = true;
    }
    return frame;
}

// ---------------------------------------------------------------------------
// GetFrame
// ---------------------------------------------------------------------------

std::shared_ptr<Frame> TextClipReader::GetFrame(int64_t requested_frame) {
    const std::lock_guard<std::recursive_mutex> lock(getFrameMutex);

    if (!is_open) Open();
    if (dirty) {
        buildPlan();
        initInfo();
        rendered_image.reset();
        rendered_gpu.reset();
        glow_cache.reset();
        dirty = false;
    }

    const int sample_count = Frame::GetSamplesPerFrame(requested_frame, info.fps, info.sample_rate, info.channels);

    // Resolve the active animation frame at this frame's clip-relative time (if any), and the
    // moments its shutter samples (empty when nothing moves within the exposure).
    const double elapsedSec = std::max(0.0, static_cast<double>(requested_frame - 1) / anim_fps);
    std::optional<text::TextClipAnimationFrame> animFrame = animationFrameAt(elapsedSec);
    const std::vector<double> shutterTimes = shutterSampleTimes(elapsedSec);

    // A counter is drawn at the frame's clip-local time while it moves; once settled every frame
    // is the clip-end frame, so the resting cache serves it.
    const double clipElapsedSec = std::max(0.0, static_cast<double>(requested_frame - 1) /
                                                    (has_animation ? anim_fps : (counter_fps > 0.0 ? counter_fps : anim_fps)));
    const bool counterMoving = counterMovingAt(clipElapsedSec);

    std::shared_ptr<QImage> image;
    // Whether `image` is the shared resting-frame cache (which must not be handed to a Frame
    // that may draw over it) or a render made for this frame alone (which can be).
    bool image_is_cached = false;
    if (!has_style_keyframes && !animFrame.has_value() && !counterMoving && shutterTimes.empty()) {
        // Static / resting phase: the frame is pixel-identical every frame (incl. any static 3D
        // tilt). Render ONCE and reuse the cache — this skips recomputing the (expensive) glow for
        // every resting frame. For a 5s clip with a 1.5s IN that's ~70% of frames served from cache.
        //
        // With a GPU the cache is a surface, drawn by the compositor as a texture: no readback,
        // no per-frame copy of the image and no upload of it. Rendered as the per-frame branch
        // below renders on the GPU, so a clip's resting and animated frames come from one path.
        if (!plan_empty && GpuDevice::Instance().available()) {
            const unsigned long long generation = GpuDevice::Generation();
            if (!rendered_gpu || rendered_gpu_generation != generation || !rendered_gpu->ownedByThisThread()) {
                rendered_gpu = renderToGpuFrame(cachedPlan(), restingFrame(), counterRestTime());
                rendered_gpu_generation = generation;
            }
            if (rendered_gpu) {
                auto gpu_frame = std::make_shared<Frame>(
                    requested_frame, rendered_gpu->width(), rendered_gpu->height(),
                    "#00000000", sample_count, info.channels);
                gpu_frame->AttachGpuFrame(rendered_gpu);
                return gpu_frame;
            }
        }
        if (!rendered_image) renderToImage();
        image = rendered_image;
        image_is_cached = true;
    } else {
        // Per-frame render. Resolve the style keyframe overlay (if any), else reuse the cached plan.
        // No single-image cache here — the content varies frame to frame.
        const ResolvedPlan rp = has_style_keyframes ? resolvePlanAtFrame(requested_frame) : cachedPlan();
        // A clip that EVER uses the confined block-texture / unit path (any active animation, or any
        // static/keyframed 3D tilt) renders its drop shadow bounded to the block; the flat/live path
        // draws it unbounded into the full frame buffer. If a clip mixes the two — e.g. a resting frame
        // with tilt == 0, then a nonzero-tilt frame, or a flat body then an animation — the shadow
        // visibly pops between frames. So whenever the clip is "dynamic", force EVERY frame onto the
        // confined texture path (a tilt==0 frame renders as an identity 3D transform), giving one
        // consistent shadow across the whole clip no matter when the tilt/animation kicks in.
        const bool tiltKeyframed = has_style_keyframes &&
                                   (style_keyframes.tiltX.has_value() || style_keyframes.tiltY.has_value());
        const bool forceTexture = has_animation || has_tilt || tiltKeyframed;
        const bool tilt = rp.tiltX != 0.0 || rp.tiltY != 0.0 || forceTexture;
        // Fold the (static or keyframed) 3D tilt into an animation frame: block frames add it to
        // their props; unit frames carry it separately (baked flat then tilted as one piece). A
        // moment with no animation is the resting text, tilted the same way.
        auto prepare = [&](std::optional<text::TextClipAnimationFrame> frame) {
            if (frame.has_value()) {
                if (tilt) {
                    if (frame->mode == text::AnimationMode::BLOCK) {
                        text::composeStatic3DIntoBlockFrame(*frame, rp.tiltX, rp.tiltY);
                        if (forceTexture) frame->forceBlockTexture = true;
                    } else if (frame->mode == text::AnimationMode::UNIT) {
                        frame->static3D = std::make_pair(rp.tiltX, rp.tiltY);
                    }
                }
            } else if (tilt) {
                frame = text::buildStatic3DFrame(rp.tiltX, rp.tiltY);
                if (forceTexture) frame->forceBlockTexture = true;
            }
            return frame;
        };
        const std::optional<text::TextClipAnimationFrame> frame = prepare(animFrame);
        Exposure exposure;
        exposure.reserve(shutterTimes.size());
        for (double t : shutterTimes) exposure.push_back(prepare(animationFrameAt(t)));
        // Leave the frame on the GPU when there is one: the compositor draws it as a
        // texture, so nothing here reads back, nothing copies the QImage and nothing
        // uploads it again (W17). Only this per-frame branch can do it -- the resting
        // image below is cached across frames and a pooled surface must not outlive the
        // frame that borrowed it.
        const double counterTime = counterMoving ? clipElapsedSec : counterRestTime();
        if (std::shared_ptr<GpuFrame> gpu = renderToGpuFrame(rp, frame, counterTime, exposure)) {
            auto gpu_frame = std::make_shared<Frame>(
                requested_frame, gpu->width(), gpu->height(),
                "#00000000", sample_count, info.channels);
            gpu_frame->AttachGpuFrame(std::move(gpu));
            return gpu_frame;
        }

        image = renderToQImage(rp, frame, counterTime, exposure);
    }

    if (!image) {
        return std::make_shared<Frame>(requested_frame, std::max(1, frame_width),
                                       std::max(1, frame_height), "#00000000",
                                       sample_count, info.channels);
    }

    auto frame = std::make_shared<Frame>(
        requested_frame, image->width(), image->height(),
        "#00000000", sample_count, info.channels);
    // The cached resting image is shared with every later frame, so the Frame gets a copy of
    // it. A per-frame render has no other owner — copying it would duplicate a full-resolution
    // buffer (~8 MB at 1080p) for nothing, which is most of what an animated text clip costs.
    frame->AddImage(image_is_cached ? std::make_shared<QImage>(image->copy()) : image);
    return frame;
}

// ---------------------------------------------------------------------------
// Setters
// ---------------------------------------------------------------------------

void TextClipReader::SetText(const std::string& value) {
    data.value = value;
    dirty = true;
}

void TextClipReader::SetStyle(const text::TextClipStyle& style) {
    data.style = style;
    dirty = true;
}

void TextClipReader::SetTransformation(const text::TextTransformation& transformation) {
    data.transformation = transformation;
    dirty = true;
}

void TextClipReader::SetProjectWidth(int width) {
    project_width = width;
    dirty = true;
}

void TextClipReader::SetStyleKeyframes(const text::TextStyleKeyframes& keyframes, double fps) {
    style_keyframes = keyframes;
    has_style_keyframes = !keyframes.empty();
    if (fps > 0.0) anim_fps = fps;   // shared frame↔time clock (also set by SetAnimations)
    dirty = true;
}

void TextClipReader::SetCounter(const std::optional<text::counter::CounterFx>& counter, const std::string& currency,
                                double fps, double durationSec) {
    counter_fx = counter;
    counter_currency = currency;
    counter_fps = fps > 0.0 ? fps : 30.0;
    counter_duration_sec = durationSec;
    dirty = true;
}

void TextClipReader::SetAnimations(const text::TextAnimations& animations_,
                                   const text::AnimationPresetMap& presets_,
                                   double fps,
                                   double durationSec) {
    animations = animations_;
    presets = presets_;
    anim_fps = fps > 0.0 ? fps : 30.0;
    anim_duration_sec = durationSec;
    dirty = true;
}

// ---------------------------------------------------------------------------
// JSON
// ---------------------------------------------------------------------------

std::string TextClipReader::Json() const {
    return JsonValue().toStyledString();
}

Json::Value TextClipReader::JsonValue() const {
    Json::Value root = ReaderBase::JsonValue();
    root["type"] = "TextClipReader";
    root["project_width"] = project_width;
    root["value"] = data.value;
    root["style"] = styleToJson(data.style);
    root["transformation"] = transformationToJson(data.transformation);
    if (counter_fx.has_value()) {
        root["counter"] = text::counter::counterFxToJson(*counter_fx);
        root["counter_fps"] = counter_fps;
        root["counter_duration"] = counter_duration_sec;
        if (!counter_currency.empty()) root["currency"] = counter_currency;
    }
    return root;
}

void TextClipReader::SetJson(const std::string value) {
    try {
        const Json::Value root = openshot::stringToJson(value);
        SetJsonValue(root);
    } catch (const std::exception& e) {
        throw InvalidJSON("JSON is invalid (missing keys or invalid data types)");
    }
}

void TextClipReader::SetJsonValue(const Json::Value root) {
    ReaderBase::SetJsonValue(root);

    if (!root["project_width"].isNull())   project_width = root["project_width"].asInt();
    if (!root["value"].isNull())           data.value = root["value"].asString();
    if (root["style"].isObject())          styleFromJson(root["style"], data.style);
    if (root["transformation"].isObject()) transformationFromJson(root["transformation"], data.transformation);
    if (root.isMember("counter")) {
        std::vector<std::string> warnings;
        counter_fx = text::counter::counterFxFromJson(root["counter"], &warnings);
        for (const std::string& w : warnings) std::cerr << "TextClipReader: " << w << std::endl;
        if (!root["counter_fps"].isNull()) counter_fps = root["counter_fps"].asDouble();
        if (!root["counter_duration"].isNull()) counter_duration_sec = root["counter_duration"].asDouble();
        counter_currency = root["currency"].isString() ? root["currency"].asString() : "";
    }

    dirty = true;

    if (is_open) {
        renderToImage();
        initInfo();
    }
}

} // namespace openshot
