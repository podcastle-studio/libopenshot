// Text clips (Skia engine): static styles, gradients, stroke, shadow, background box, blur, glow,
// 3D tilt, curved text, wrapping/alignment, animations (in/out/loop) and keyframed styles.
#include "Recipes.h"

#include "Timeline.h"

using namespace golden;
using namespace golden::recipes;
using namespace openshot::text;

namespace {

void withBackground(Scene& s) {
    auto& tl = s.makeTimeline();
    tl.AddClip(backgroundClip(s, s.media("background_960x540.png")));
}

TextSpec spec(Scene& s, const std::string& value, double size = 14.0) {
    TextSpec t;
    t.value = value;
    t.style = baseStyle(s.font("NotoSans-Regular.ttf"));
    t.transformation.size = size;
    return t;
}

void one(Scene& s, const TextSpec& t) {
    withBackground(s);
    s.timeline->AddClip(textClip(s, t, s.fps.ToDouble()));
    s.timeline->Open();
}

} // namespace

void golden::registerTextScenarios() {
    const Tolerance text = Tolerance::Loose();   // glyph anti-aliasing differs across Skia/FreeType builds
    const std::vector<int64_t> S = {15};
    const std::vector<int64_t> A = {1, 15, 30, 45, 60};

    add("text.static_solid", {"text"}, S, [](Scene& s) { one(s, spec(s, "Golden frames")); }, text);

    add("text.bold_uppercase_letterspacing", {"text"}, S, [](Scene& s) {
        auto t = spec(s, "render pipeline", 12.0);
        t.style.fontFamily = s.font("NotoSans-Bold.ttf");
        t.style.fontWeight = 700;
        t.style.textTransform = TextTransform::UPPERCASE;
        t.style.letterSpacing = 0.25;
        one(s, t);
    }, text);

    add("text.wrap_maxwidth_align_left", {"text", "layout"}, S, [](Scene& s) {
        auto t = spec(s, "The quick brown fox jumps over the lazy dog and keeps running", 8.0);
        t.style.textAlign = TextAlignment::LEFT;
        t.style.lineHeight = 1.35;
        t.transformation.maxWidth = 12.0;
        t.posX = 0.15f; t.posY = 0.5f;
        one(s, t);
    }, text);

    add("text.wrap_maxwidth_align_right", {"text", "layout"}, S, [](Scene& s) {
        auto t = spec(s, "The quick brown fox jumps over the lazy dog and keeps running", 8.0);
        t.style.textAlign = TextAlignment::RIGHT;
        t.transformation.maxWidth = 12.0;
        t.posX = 0.85f; t.posY = 0.5f;
        one(s, t);
    }, text);

    add("text.gradient_fill_stroke_shadow", {"text", "style"}, S, [](Scene& s) {
        auto t = spec(s, "THIS\nCONVERTS", 22.0);
        t.style.fontFamily = s.font("NotoSans-Bold.ttf");
        t.style.fontWeight = 700;
        t.style.color = "linear-gradient(180deg, #FAC40A 0%, #C8271B 100%)";
        t.style.strokeColor = "linear-gradient(90deg, #DAF2E1 0%, #98C7C5 50%, #72888B 100%)";
        t.style.strokeWidthRatio = 0.18;
        t.style.shadowColor = "#FDE047";
        t.style.shadowBlurRatio = 0.5;
        t.style.shadowDistanceRatio = 0.2;
        t.style.shadowAngle = 40.0;
        t.style.lineHeight = 0.9;
        one(s, t);
    }, text);

    add("text.background_box", {"text", "style"}, S, [](Scene& s) {
        auto t = spec(s, "caption box", 12.0);
        t.style.backgroundColor = "#2050FFCC";
        t.style.backgroundPaddingXRatio = 0.4;
        t.style.backgroundPaddingYRatio = 0.25;
        t.style.backgroundRadiusRatio = 0.3;
        one(s, t);
    }, text);

    add("text.blur", {"text", "style"}, S, [](Scene& s) {
        auto t = spec(s, "soft focus", 18.0);
        t.style.blurRatio = 0.08;
        one(s, t);
    }, text);

    add("text.glow", {"text", "glow"}, S, [](Scene& s) {
        auto t = spec(s, "GLOW", 26.0);
        t.style.fontFamily = s.font("NotoSans-Bold.ttf");
        t.style.fontWeight = 700;
        t.style.color = "#FFFFFF";
        t.style.glowColor = "#40C0FF";
        t.style.glowIntensityRatio = 0.9;
        t.style.glowRangeRatio = 0.6;
        t.style.glowDirectionX = 10;
        t.style.glowDirectionY = -15;
        one(s, t);
    }, text);

    add("text.tilt_3d", {"text", "tilt"}, S, [](Scene& s) {
        auto t = spec(s, "TILTED", 24.0);
        t.style.fontFamily = s.font("NotoSans-Bold.ttf");
        t.style.fontWeight = 700;
        t.style.shadowColor = "#000000";
        t.style.shadowBlurRatio = 0.3;
        t.style.shadowDistanceRatio = 0.15;
        t.transformation.tiltX = 35;
        t.transformation.tiltY = 40;
        one(s, t);
    }, text);

    add("text.curved", {"text", "curved"}, S, [](Scene& s) {
        auto t = spec(s, "curved along an arc", 12.0);
        t.style.curveAngle = 120.0;
        t.style.strokeColor = "#000000";
        t.style.strokeWidthRatio = 0.08;
        one(s, t);
    }, text);

    add("text.rotated_clip_positioned", {"text", "transform"}, S, [](Scene& s) {
        auto t = spec(s, "corner label", 10.0);
        t.posX = 0.25f; t.posY = 0.3f; t.rotation = -20.f;
        one(s, t);
    }, text);

    // Colour emoji (noto-emoji COLRv1, pinned by main.cpp): one of each sequence kind -- plain,
    // VS16, skin tone, ZWJ family, flag, keycap -- among Latin and Arabic. Each sequence must be ONE
    // colour glyph, never tofu or its codepoints side by side; the styled variant checks that the
    // stroke pass skips emoji and the shadow pass flattens them to the shadow colour.
    static const char* kEmojiText = "Hi \U0001F600 \u2764\uFE0F \U0001F44D\U0001F3FD "
                                    "\U0001F468\u200D\U0001F469\u200D\U0001F467 \U0001F1FA\U0001F1F8 "
                                    "1\uFE0F\u20E3 \u0645\u0631\u062D\u0628\u0627";
    add("text.emoji_static", {"text", "emoji"}, S, [](Scene& s) { one(s, spec(s, kEmojiText, 12.0)); }, text);

    add("text.emoji_stroke_shadow", {"text", "emoji", "style"}, S, [](Scene& s) {
        auto t = spec(s, kEmojiText, 12.0);
        t.style.strokeColor = "#C8271B";
        t.style.strokeWidthRatio = 0.12;
        t.style.shadowColor = "#1D4ED8";
        t.style.shadowBlurRatio = 0.3;
        t.style.shadowDistanceRatio = 0.15;
        t.style.shadowAngle = 40.0;
        one(s, t);
    }, text);

    add("text.emoji_anim_rise_chars", {"text", "emoji", "animation"}, A, [](Scene& s) {
        auto t = spec(s, kEmojiText, 12.0);
        TextAnimations a; a.inAnimationId = "rise-chars"; a.inAnimationDuration = 1.5;
        t.animations = a;
        one(s, t);
    }, text);

    add("text.anim_in_rise_chars", {"text", "animation"}, A, [](Scene& s) {
        auto t = spec(s, "Rise and shine", 16.0);
        TextAnimations a; a.inAnimationId = "rise-chars"; a.inAnimationDuration = 1.5;
        t.animations = a;
        one(s, t);
    }, text);

    // A box zoom whose reach is far beyond the canvas (10x on a large word, off-centre): the
    // frame buffer is capped to what can be seen, and the visible part must not change.
    add("text.anim_in_box_zoom_blur", {"text", "animation"}, {1, 4, 8, 13, 20, 30}, [](Scene& s) {
        auto t = spec(s, "Life", 30.0);
        t.style.fontFamily = s.font("NotoSans-Bold.ttf");
        t.style.fontWeight = 700;
        t.style.color = "#F5C66B";
        t.style.strokeColor = "#000000";
        t.style.strokeWidthRatio = 0.04;
        t.style.shadowColor = "#000000";
        t.style.shadowBlurRatio = 0.05;
        t.style.shadowDistanceRatio = 0.1;
        t.style.shadowAngle = 40.0;
        t.transformation.maxWidth = 8.0;
        t.posX = 0.71f; t.posY = 0.55f;
        TextAnimations a; a.inAnimationId = "hyper-zoom"; a.inAnimationDuration = 1.5;
        t.animations = a;
        one(s, t);
    }, text);

    // Motion blur (doc/TEXT-MOTION-BLUR.md): fast presets, so the shutter has something to smear.
    // Box slide with stroke, shadow and a background box; the same with a glow, which is drawn once
    // at the frame's moment between the averaged bands; per-character spins, flat, tilted and curved.
    const std::vector<int64_t> MB = {3, 5, 8, 12, 20};
    add("text.motion_blur_slide_box", {"text", "animation", "motion-blur"}, MB, [](Scene& s) {
        auto t = spec(s, "Swift", 24.0);
        t.style.fontFamily = s.font("NotoSans-Bold.ttf");
        t.style.fontWeight = 700;
        t.style.strokeColor = "#000000";
        t.style.strokeWidthRatio = 0.04;
        t.style.shadowColor = "#000000";
        t.style.shadowBlurRatio = 0.05;
        t.style.shadowDistanceRatio = 0.1;
        t.style.shadowAngle = 40.0;
        t.style.backgroundColor = "#2050FFCC";
        t.style.backgroundPaddingXRatio = 0.4;
        t.style.backgroundPaddingYRatio = 0.25;
        t.style.backgroundRadiusRatio = 0.3;
        TextAnimations a; a.inAnimationId = "slide-in-box"; a.inAnimationDuration = 0.8;
        t.animations = a;
        one(s, t);
    }, text);

    add("text.motion_blur_slide_glow", {"text", "animation", "motion-blur", "glow"}, MB, [](Scene& s) {
        auto t = spec(s, "Swift", 24.0);
        t.style.fontFamily = s.font("NotoSans-Bold.ttf");
        t.style.fontWeight = 700;
        t.style.glowColor = "#FF8040";
        t.style.glowIntensityRatio = 0.8;
        t.style.glowRangeRatio = 0.5;
        TextAnimations a; a.inAnimationId = "slide-in-box"; a.inAnimationDuration = 0.8;
        t.animations = a;
        one(s, t);
    }, text);

    add("text.motion_blur_spin_chars", {"text", "animation", "motion-blur"}, MB, [](Scene& s) {
        auto t = spec(s, "Spin cycle", 20.0);
        t.style.fontFamily = s.font("NotoSans-Bold.ttf");
        t.style.fontWeight = 700;
        TextAnimations a; a.inAnimationId = "spin-chars"; a.inAnimationDuration = 1.0;
        t.animations = a;
        one(s, t);
    }, text);

    add("text.motion_blur_spin_chars_tilt", {"text", "animation", "motion-blur", "tilt"}, MB, [](Scene& s) {
        auto t = spec(s, "Spin cycle", 20.0);
        t.style.fontFamily = s.font("NotoSans-Bold.ttf");
        t.style.fontWeight = 700;
        t.transformation.tiltX = 20; t.transformation.tiltY = 25;
        TextAnimations a; a.inAnimationId = "spin-chars"; a.inAnimationDuration = 1.0;
        t.animations = a;
        one(s, t);
    }, text);

    add("text.motion_blur_spin_curved", {"text", "animation", "motion-blur", "curved"}, MB, [](Scene& s) {
        auto t = spec(s, "curved spin", 14.0);
        t.style.curveAngle = 120.0;
        TextAnimations a; a.inAnimationId = "spin-chars"; a.inAnimationDuration = 1.0;
        t.animations = a;
        one(s, t);
    }, text);

    add("text.anim_out_drop_words", {"text", "animation"}, {30, 60, 70, 80, 89}, [](Scene& s) {
        auto t = spec(s, "Words drop away", 16.0);
        TextAnimations a; a.outAnimationId = "drop-words"; a.outAnimationDuration = 1.0;
        t.animations = a;
        one(s, t);
    }, text);

    add("text.anim_loop_pulse_with_glow", {"text", "animation", "glow"}, A, [](Scene& s) {
        auto t = spec(s, "PULSE", 24.0);
        t.style.fontFamily = s.font("NotoSans-Bold.ttf");
        t.style.fontWeight = 700;
        t.style.glowColor = "#FF8040";
        t.style.glowIntensityRatio = 0.8;
        t.style.glowRangeRatio = 0.5;
        TextAnimations a; a.loopAnimationId = "pulse"; a.loopAnimationDuration = 1.0;
        t.animations = a;
        one(s, t);
    }, text);

    add("text.anim_in_out_fade_tilt", {"text", "animation", "tilt"}, A, [](Scene& s) {
        auto t = spec(s, "Fade & tilt", 20.0);
        t.transformation.tiltX = 20; t.transformation.tiltY = 25;
        TextAnimations a;
        a.inAnimationId = "fade-in"; a.inAnimationDuration = 1.0;
        a.outAnimationId = "fade-in"; a.outAnimationDuration = 1.0;   // reused preset, played out
        t.animations = a;
        one(s, t);
    }, text);

    add("text.style_keyframes_glow_tilt_color", {"text", "style-keyframes", "glow"}, A, [](Scene& s) {
        auto t = spec(s, "KEYFRAMED", 22.0);
        t.style.fontFamily = s.font("NotoSans-Bold.ttf");
        t.style.fontWeight = 700;
        t.style.glowColor = "#40FF80";
        t.style.glowIntensityRatio = 0.0;
        t.style.glowRangeRatio = 0.5;
        TextStyleKeyframes kf;
        openshot::Keyframe tilt; tilt.AddPoint(1, 0, openshot::LINEAR); tilt.AddPoint(90, 50, openshot::LINEAR);
        kf.tiltX = tilt;
        openshot::Keyframe glow; glow.AddPoint(1, 0, openshot::LINEAR); glow.AddPoint(60, 1, openshot::LINEAR);
        kf.glowIntensityRatio = glow;
        openshot::Keyframe blur; blur.AddPoint(1, 0.1, openshot::LINEAR); blur.AddPoint(90, 0, openshot::LINEAR);
        kf.blurRatio = blur;
        kf.color.points = {{0.0, "#FFFFFF", openshot::LINEAR}, {3.0, "#FF4040", openshot::LINEAR}};
        t.styleKeyframes = kf;
        one(s, t);
    }, text);

    // The glow's geometry and colour keyframed together over 60 frames: range (the beam length,
    // so the ray-march's step count and its working surface change every frame), light direction
    // and colour. The 2026-10-01 flicker (export 6abe06b829f1ddf8a4e5f9a7) was beams vanishing on
    // single frames for some step counts; unit.glow_steps_finite gates the shader, this gates the
    // per-frame path that feeds it (review F2 coverage).
    add("text.style_keyframes_glow_range_direction_color", {"text", "style-keyframes", "glow"}, A, [](Scene& s) {
        auto t = spec(s, "GLOW", 26.0);
        t.style.fontFamily = s.font("NotoSans-Bold.ttf");
        t.style.fontWeight = 700;
        t.style.glowColor = "#40C0FF";
        t.style.glowIntensityRatio = 0.9;
        t.style.glowRangeRatio = 0.2;
        TextStyleKeyframes kf;
        openshot::Keyframe range; range.AddPoint(1, 0.2, openshot::LINEAR); range.AddPoint(60, 0.9, openshot::LINEAR);
        kf.glowRangeRatio = range;
        openshot::Keyframe dirX; dirX.AddPoint(1, -30, openshot::LINEAR); dirX.AddPoint(60, 30, openshot::LINEAR);
        kf.glowDirectionX = dirX;
        openshot::Keyframe dirY; dirY.AddPoint(1, 20, openshot::LINEAR); dirY.AddPoint(60, -25, openshot::LINEAR);
        kf.glowDirectionY = dirY;
        kf.glowColor.points = {{0.0, "#40C0FF", openshot::LINEAR}, {2.0, "#FF6030", openshot::LINEAR}};
        t.styleKeyframes = kf;
        one(s, t);
    }, text);

    // A solid fill keyframed to a multi-stop gradient, with glow on: the "Create" clip of the
    // 2026-09-30 report. The sampler blends into the gradient; each glyph must then show its own
    // part of the ramp -- a canvas translate per glyph once restarted the shader at every letter,
    // so the whole word came out as the ramp's x=0 colour.
    add("text.style_keyframes_color_to_gradient", {"text", "style-keyframes", "glow"}, A, [](Scene& s) {
        auto t = spec(s, "Create", 22.0);
        t.style.fontFamily = s.font("NotoSans-Bold.ttf");
        t.style.fontWeight = 700;
        t.style.textAlign = TextAlignment::LEFT;
        t.style.color = "#7F77DD";
        t.style.glowColor = "#7F77DD";
        t.style.glowIntensityRatio = 0.6;
        t.style.glowRangeRatio = 0.7;
        TextStyleKeyframes kf;
        kf.color.points = {
            {0.0, "#7F77DD", openshot::LINEAR},
            {2.0, "linear-gradient(270deg, #FFC6EB 0%, #F9FCDA 28%, #BEFF9E 50.2%, #70D4FF 75.1%, #5479FF 100%)",
             openshot::LINEAR}};
        t.styleKeyframes = kf;
        one(s, t);
    }, text);

    add("text.over_video_with_fade", {"text", "compositing"}, {1, 10, 45, 80, 89}, [](Scene& s) {
        auto& tl = s.makeTimeline();
        tl.AddClip(backgroundClip(s, s.media("background_960x540.png")));
        MediaSpec m; m.path = s.media("clip_a_640x360_30.mp4"); m.end = 3.0; m.transform = Transform{};
        tl.AddClip(mediaClip(s, m));
        auto t = spec(s, "Lower third", 12.0);
        t.style.backgroundColor = "#000000AA";
        t.style.backgroundPaddingXRatio = 0.5;
        t.style.backgroundPaddingYRatio = 0.3;
        t.posX = 0.5f; t.posY = 0.85f;
        t.fade = Fade{0.4, 0.4, kEaseInOut};
        tl.AddClip(textClip(s, t, s.fps.ToDouble()));
        tl.Open();
    }, text);
}
