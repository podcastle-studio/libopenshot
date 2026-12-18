// Unit checks that need no rendering. They live in the golden suite because it is this
// project's test suite -- ENABLE_TESTS (Catch2) is off and Catch2 is not installed.
//
// unit.color guards openshot::Color's string parsing, which stopped going through QColor in
// W18 so that Color.h no longer drags Qt into every consumer and the Timeline's background
// clear does not parse a colour through Qt on every frame. Every expectation below was
// RECORDED FROM THE PRE-W18 IMPLEMENTATION (Qt 5.15.13), so the check is a parity test
// against the behaviour that shipped, quirks and all:
//
//   - an unparseable string is opaque black (0,0,0,255), never an error;
//   - "rgbx(1,2,3)" parses as CSS rgb(), because the prefix test is startsWith("rgb");
//   - GetColorHex() is "#rrggbb" and drops alpha, which is why Timeline's GPU background
//     clear forces alpha to 255 rather than reading the alpha curve.
//
// To regenerate after an intentional change, see W18 in `git show 628a53d5:doc/gpu-migration/GPU-WORKLIST.md`: build
// a small program that links Qt, run the recorded inputs through the old parser, and paste
// the results back here.

#include "Recipes.h"
#include <fstream>
#include "gpu/GpuTelemetry.h"
extern "C" {
#include <libswscale/swscale.h>
}
#include "gpu/GpuFrame.h"
#include "text/TextGlowShader.h"
#include "text/TextDrawShared.h"
#include "subtitle/EmojiFont.h"
#include "subtitle/SkiaRenderer.h"
#include "skia/include/core/SkBitmap.h"
#include "skia/include/core/SkCanvas.h"
#include "skia/include/core/SkData.h"
#include "skia/include/effects/SkRuntimeEffect.h"
#include "skia/include/core/SkPixmap.h"

#include "Color.h"
#include "FFmpegReader.h"
#include "GpuEffect.h"
#include "Settings.h"
#include "Timeline.h"
#include "effects/Blur.h"
#include "effects/Brightness.h"
#include "effects/Crop.h"
#include "effects/Enhancement.h"
#include "effects/ColorMap.h"
#include "effects/Mask.h"
#include "effects/Zoom.h"
#include "gpu/CudaInterop.h"
#include "gpu/GpuDevice.h"
#include "gpu/GpuYuv.h"
#include "gpu/GpuOverlay.h"
#include "gpu/GpuSurfacePool.h"

#include "effects/image-processing-lib/src/Effects/effects.h"
#include "effects/image-processing-lib/src/Planner/EffectPlan.h"
#include "Json.h"
#include "QtImageReader.h"
#include "Exceptions.h"
#include "subtitle/Helpers.h"
#include <QImage>
#include <atomic>
#include <filesystem>

#include "Frame.h"

#include <QImage>
#include <QPainter>

#include <memory>
#include <string>
#include <thread>
#include <cmath>
#include <algorithm>
#include <chrono>
#include <thread>
#include <vector>

using namespace golden;

namespace {

struct ColorCase {
    const char* input;
    int r, g, b, a;
};

// The 147 SVG colour keywords plus "transparent", as QColor::colorNames() reported them.
const ColorCase kNamedCases[] = {
    {"aliceblue", 240, 248, 255, 255},
    {"antiquewhite", 250, 235, 215, 255},
    {"aqua", 0, 255, 255, 255},
    {"aquamarine", 127, 255, 212, 255},
    {"azure", 240, 255, 255, 255},
    {"beige", 245, 245, 220, 255},
    {"bisque", 255, 228, 196, 255},
    {"black", 0, 0, 0, 255},
    {"blanchedalmond", 255, 235, 205, 255},
    {"blue", 0, 0, 255, 255},
    {"blueviolet", 138, 43, 226, 255},
    {"brown", 165, 42, 42, 255},
    {"burlywood", 222, 184, 135, 255},
    {"cadetblue", 95, 158, 160, 255},
    {"chartreuse", 127, 255, 0, 255},
    {"chocolate", 210, 105, 30, 255},
    {"coral", 255, 127, 80, 255},
    {"cornflowerblue", 100, 149, 237, 255},
    {"cornsilk", 255, 248, 220, 255},
    {"crimson", 220, 20, 60, 255},
    {"cyan", 0, 255, 255, 255},
    {"darkblue", 0, 0, 139, 255},
    {"darkcyan", 0, 139, 139, 255},
    {"darkgoldenrod", 184, 134, 11, 255},
    {"darkgray", 169, 169, 169, 255},
    {"darkgreen", 0, 100, 0, 255},
    {"darkgrey", 169, 169, 169, 255},
    {"darkkhaki", 189, 183, 107, 255},
    {"darkmagenta", 139, 0, 139, 255},
    {"darkolivegreen", 85, 107, 47, 255},
    {"darkorange", 255, 140, 0, 255},
    {"darkorchid", 153, 50, 204, 255},
    {"darkred", 139, 0, 0, 255},
    {"darksalmon", 233, 150, 122, 255},
    {"darkseagreen", 143, 188, 143, 255},
    {"darkslateblue", 72, 61, 139, 255},
    {"darkslategray", 47, 79, 79, 255},
    {"darkslategrey", 47, 79, 79, 255},
    {"darkturquoise", 0, 206, 209, 255},
    {"darkviolet", 148, 0, 211, 255},
    {"deeppink", 255, 20, 147, 255},
    {"deepskyblue", 0, 191, 255, 255},
    {"dimgray", 105, 105, 105, 255},
    {"dimgrey", 105, 105, 105, 255},
    {"dodgerblue", 30, 144, 255, 255},
    {"firebrick", 178, 34, 34, 255},
    {"floralwhite", 255, 250, 240, 255},
    {"forestgreen", 34, 139, 34, 255},
    {"fuchsia", 255, 0, 255, 255},
    {"gainsboro", 220, 220, 220, 255},
    {"ghostwhite", 248, 248, 255, 255},
    {"gold", 255, 215, 0, 255},
    {"goldenrod", 218, 165, 32, 255},
    {"gray", 128, 128, 128, 255},
    {"green", 0, 128, 0, 255},
    {"greenyellow", 173, 255, 47, 255},
    {"grey", 128, 128, 128, 255},
    {"honeydew", 240, 255, 240, 255},
    {"hotpink", 255, 105, 180, 255},
    {"indianred", 205, 92, 92, 255},
    {"indigo", 75, 0, 130, 255},
    {"ivory", 255, 255, 240, 255},
    {"khaki", 240, 230, 140, 255},
    {"lavender", 230, 230, 250, 255},
    {"lavenderblush", 255, 240, 245, 255},
    {"lawngreen", 124, 252, 0, 255},
    {"lemonchiffon", 255, 250, 205, 255},
    {"lightblue", 173, 216, 230, 255},
    {"lightcoral", 240, 128, 128, 255},
    {"lightcyan", 224, 255, 255, 255},
    {"lightgoldenrodyellow", 250, 250, 210, 255},
    {"lightgray", 211, 211, 211, 255},
    {"lightgreen", 144, 238, 144, 255},
    {"lightgrey", 211, 211, 211, 255},
    {"lightpink", 255, 182, 193, 255},
    {"lightsalmon", 255, 160, 122, 255},
    {"lightseagreen", 32, 178, 170, 255},
    {"lightskyblue", 135, 206, 250, 255},
    {"lightslategray", 119, 136, 153, 255},
    {"lightslategrey", 119, 136, 153, 255},
    {"lightsteelblue", 176, 196, 222, 255},
    {"lightyellow", 255, 255, 224, 255},
    {"lime", 0, 255, 0, 255},
    {"limegreen", 50, 205, 50, 255},
    {"linen", 250, 240, 230, 255},
    {"magenta", 255, 0, 255, 255},
    {"maroon", 128, 0, 0, 255},
    {"mediumaquamarine", 102, 205, 170, 255},
    {"mediumblue", 0, 0, 205, 255},
    {"mediumorchid", 186, 85, 211, 255},
    {"mediumpurple", 147, 112, 219, 255},
    {"mediumseagreen", 60, 179, 113, 255},
    {"mediumslateblue", 123, 104, 238, 255},
    {"mediumspringgreen", 0, 250, 154, 255},
    {"mediumturquoise", 72, 209, 204, 255},
    {"mediumvioletred", 199, 21, 133, 255},
    {"midnightblue", 25, 25, 112, 255},
    {"mintcream", 245, 255, 250, 255},
    {"mistyrose", 255, 228, 225, 255},
    {"moccasin", 255, 228, 181, 255},
    {"navajowhite", 255, 222, 173, 255},
    {"navy", 0, 0, 128, 255},
    {"oldlace", 253, 245, 230, 255},
    {"olive", 128, 128, 0, 255},
    {"olivedrab", 107, 142, 35, 255},
    {"orange", 255, 165, 0, 255},
    {"orangered", 255, 69, 0, 255},
    {"orchid", 218, 112, 214, 255},
    {"palegoldenrod", 238, 232, 170, 255},
    {"palegreen", 152, 251, 152, 255},
    {"paleturquoise", 175, 238, 238, 255},
    {"palevioletred", 219, 112, 147, 255},
    {"papayawhip", 255, 239, 213, 255},
    {"peachpuff", 255, 218, 185, 255},
    {"peru", 205, 133, 63, 255},
    {"pink", 255, 192, 203, 255},
    {"plum", 221, 160, 221, 255},
    {"powderblue", 176, 224, 230, 255},
    {"purple", 128, 0, 128, 255},
    {"red", 255, 0, 0, 255},
    {"rosybrown", 188, 143, 143, 255},
    {"royalblue", 65, 105, 225, 255},
    {"saddlebrown", 139, 69, 19, 255},
    {"salmon", 250, 128, 114, 255},
    {"sandybrown", 244, 164, 96, 255},
    {"seagreen", 46, 139, 87, 255},
    {"seashell", 255, 245, 238, 255},
    {"sienna", 160, 82, 45, 255},
    {"silver", 192, 192, 192, 255},
    {"skyblue", 135, 206, 235, 255},
    {"slateblue", 106, 90, 205, 255},
    {"slategray", 112, 128, 144, 255},
    {"slategrey", 112, 128, 144, 255},
    {"snow", 255, 250, 250, 255},
    {"springgreen", 0, 255, 127, 255},
    {"steelblue", 70, 130, 180, 255},
    {"tan", 210, 180, 140, 255},
    {"teal", 0, 128, 128, 255},
    {"thistle", 216, 191, 216, 255},
    {"tomato", 255, 99, 71, 255},
    {"transparent", 0, 0, 0, 0},
    {"turquoise", 64, 224, 208, 255},
    {"violet", 238, 130, 238, 255},
    {"wheat", 245, 222, 179, 255},
    {"white", 255, 255, 255, 255},
    {"whitesmoke", 245, 245, 245, 255},
    {"yellow", 255, 255, 0, 255},
    {"yellowgreen", 154, 205, 50, 255},
};

// Hex forms, whitespace handling, the CSS rgb()/rgba() branch, and malformed input.
const ColorCase kFormCases[] = {
    {"#fff", 255, 255, 255, 255},
    {"#abc", 170, 187, 204, 255},
    {"#000", 0, 0, 0, 255},
    {"#ffffff", 255, 255, 255, 255},
    {"#ff0000", 255, 0, 0, 255},
    {"#abc123", 171, 193, 35, 255},
    {"#00ff80", 0, 255, 128, 255},
    {"#80ff0000", 255, 0, 0, 128},
    {"#00000000", 0, 0, 0, 0},
    {"#ffffffff", 255, 255, 255, 255},
    {"#aabbccdd", 187, 204, 221, 170},
    {"#123456789", 18, 69, 120, 255},
    {"#fff000000", 255, 0, 0, 255},
    {"#abcdef012345", 171, 238, 35, 255},
    {"#112233445566", 17, 51, 85, 255},
    {"#ffff00000000", 255, 0, 0, 255},
    {"red", 255, 0, 0, 255},
    {"RED", 255, 0, 0, 255},
    {"Red", 255, 0, 0, 255},
    {"transparent", 0, 0, 0, 0},
    {"TRANSPARENT", 0, 0, 0, 0},
    {"cornflowerblue", 100, 149, 237, 255},
    {"darkslategrey", 47, 79, 79, 255},
    {"  #ff0000  ", 255, 0, 0, 255},
    {"\tred\n", 255, 0, 0, 255},
    {" transparent ", 0, 0, 0, 0},
    {"rgb(1,2,3)", 1, 2, 3, 255},
    {"rgb( 10 , 20 , 30 )", 10, 20, 30, 255},
    {"RGB(1,2,3)", 1, 2, 3, 255},
    {"rgb(1.4,2.6,3.5)", 1, 3, 4, 255},
    {"rgba(1,2,3,0.5)", 1, 2, 3, 128},
    {"rgba(1,2,3,1)", 1, 2, 3, 255},
    {"rgba(1,2,3,2)", 1, 2, 3, 2},
    {"rgba(1,2,3,255)", 1, 2, 3, 255},
    {"rgba(1,2,3,0)", 1, 2, 3, 0},
    {"RGBA(1,2,3,0.25)", 1, 2, 3, 64},
    {"rgb(-5,-5,-5)", 0, 0, 0, 255},
    {"rgb(300,300,300)", 255, 255, 255, 255},
    {"rgb(1,2,3,4,5)", 1, 2, 3, 4},
    {"rgba(1,2,3,)", 1, 2, 3, 0},
    {"", 0, 0, 0, 255},
    {" ", 0, 0, 0, 255},
    {"garbage", 0, 0, 0, 255},
    {"#", 0, 0, 0, 255},
    {"#f", 0, 0, 0, 255},
    {"#ff", 0, 0, 0, 255},
    {"#ffff", 0, 0, 0, 255},
    {"#fffff", 0, 0, 0, 255},
    {"#fffffff", 0, 0, 0, 255},
    {"#ffffffff0", 255, 255, 254, 255},
    {"#gggggg", 0, 0, 0, 255},
    {"#12345g", 0, 0, 0, 255},
    {"REDD", 0, 0, 0, 255},
    {"rgb(1,2)", 0, 0, 0, 255},
    {"rgb()", 0, 0, 0, 255},
    {"rgb(", 0, 0, 0, 255},
    {"rgb", 0, 0, 0, 255},
    {"rgbx(1,2,3)", 1, 2, 3, 255},
    {"rgb(a,b,c)", 0, 0, 0, 255},
};

std::string rgbaText(const std::vector<int>& v) {
    return "(" + std::to_string(v[0]) + "," + std::to_string(v[1]) + "," +
           std::to_string(v[2]) + "," + std::to_string(v[3]) + ")";
}

// Run one table, reporting a single check for it and naming the first input that disagrees.
void checkTable(const char* name, const ColorCase* cases, std::size_t count,
                std::vector<Check>& checks) {
    std::size_t failed = 0;
    std::string first_failure;
    for (std::size_t i = 0; i < count; ++i) {
        const ColorCase& c = cases[i];
        const std::vector<int> got = openshot::Color(std::string(c.input)).GetColorRGBA(0);
        if (got[0] == c.r && got[1] == c.g && got[2] == c.b && got[3] == c.a) continue;
        if (failed++ == 0)
            first_failure = std::string("\"") + c.input + "\" expected (" +
                std::to_string(c.r) + "," + std::to_string(c.g) + "," + std::to_string(c.b) +
                "," + std::to_string(c.a) + ") got " + rgbaText(got);
    }
    checks.push_back({name, failed == 0,
                      failed == 0 ? std::to_string(count) + " inputs match"
                                  : std::to_string(failed) + " of " + std::to_string(count) +
                                    " differ, first: " + first_failure});
}

void unitScene(Scene& s) {
    // The harness requires a timeline even when a scenario renders nothing.
    s.makeTimeline().Open();
}


// Runs one planned step directly, for checks that compare two plans of the same effect.
class PlanRunner : public openshot::GpuEffect {
public:
    bool run(std::shared_ptr<openshot::Frame> frame, const Podcastle::Effects::PlanStep& step) {
        return RunPlannedStep(std::move(frame), 1, step);
    }
    std::shared_ptr<openshot::Frame> GetFrame(int64_t) override { return nullptr; }
    std::shared_ptr<openshot::Frame> GetFrame(std::shared_ptr<openshot::Frame> f, int64_t) override { return f; }
    std::string Json() const override { return "{}"; }
    void SetJson(const std::string) override {}
    Json::Value JsonValue() const override { return Json::Value(); }
    void SetJsonValue(const Json::Value) override {}
    std::string PropertiesJSON(int64_t) const override { return "{}"; }
protected:
    const char* GpuShaderSource() const override { return PlannedShaderSource(nullptr); }
    bool SetGpuUniforms(SkRuntimeEffectBuilder& b, int64_t, int, int) const override { return BindPlannedPass(b); }
};
} // namespace

void golden::registerUnitScenarios() {
    // Colour emoji: segmentation, routing and HarfBuzz shaping. The pixel scenarios
    // (text.emoji_*) show what an emoji looks like; this pins the two things a picture hides --
    // that every sequence is ONE letter (the char-stagger animations index letters, and the
    // editor counts them the same way), and that the build really shapes (without HarfBuzz each
    // sequence quietly degrades to its base codepoint and still looks plausible).
    addCustom("unit.emoji_clusters", {"unit", "text", "emoji"},
        [](Scene& s) { s.makeTimeline().Open(); },
        [](Scene&, std::vector<Captured>&, std::vector<Check>& checks) {
            using namespace openshot;
            struct Case { const char* name; std::string text; size_t letters; bool emoji; };
            const std::vector<Case> cases = {
                {"simple",   "\U0001F600", 1, true},
                {"vs16",     "\u2764\uFE0F", 1, true},
                {"vs15",     "\u2764\uFE0E", 1, false},
                {"bare_text_presentation", "\u2764", 1, false},
                {"skin_tone", "\U0001F44D\U0001F3FD", 1, true},
                {"zwj_family", "\U0001F468\u200D\U0001F469\u200D\U0001F467", 1, true},
                {"flag",     "\U0001F1FA\U0001F1F8", 1, true},
                {"two_flags", "\U0001F1FA\U0001F1F8\U0001F1E9\U0001F1EA", 2, true},
                {"keycap",   "1\uFE0F\u20E3", 1, true},
                {"latin",    "Hi", 2, false},
                {"arabic",   "\u0645\u0631\u062D\u0628\u0627", 5, false},
                {"mixed",    "a\U0001F600b", 3, false},
            };
            for (const Case& c : cases) {
                const size_t n = text::clusterCount(c.text);
                bool emoji = false;   // is the FIRST letter drawn from the emoji face
                text::forEachCluster(c.text, [&, first = true](const std::string& letter, SkUnichar) mutable {
                    if (first) emoji = subtitle::isEmojiCluster(letter);
                    first = false;
                });
                checks.push_back({"segment_" + std::string(c.name), n == c.letters && emoji == c.emoji,
                                  "letters=" + std::to_string(n) + " (want " + std::to_string(c.letters) +
                                  ") emoji=" + std::to_string(emoji)});
            }

            subtitle::EmojiFont& font = subtitle::SkiaRenderer::emojiFont();
            checks.push_back({"face", font.available() && font.shapes(),
                              "source=" + font.source() + " shapes=" + std::to_string(font.shapes())});
            // Each sequence must shape to exactly one glyph (Noto Color Emoji advances are ~1.245
            // em; anything near 2+ em means the codepoints came out separately).
            for (const Case& c : cases) {
                if (!c.emoji || c.letters != 1) continue;   // whole-string sequences only
                const std::optional<subtitle::ShapedEmoji> shaped = font.shape(c.text, 100.0f);
                const bool ok = shaped && shaped->glyphs.size() == 1 &&
                                shaped->advance > 100.0f && shaped->advance < 150.0f;
                checks.push_back({"shape_" + std::string(c.name), ok,
                                  shaped ? "glyphs=" + std::to_string(shaped->glyphs.size()) +
                                           " advance=" + std::to_string(shaped->advance)
                                         : std::string("not shaped")});
            }
        });

    // Does a GPU effect actually run as a shader in the real render path?
    //
    // This is not a pixel check and cannot be one. GpuEffect::ApplyOnGpu declining is a normal
    // answer -- no GPU, OPENSHOT_GPU=off, a fragment that will not compile -- and the CPU twin
    // then produces the correct frame. So a comparison of pixels passes identically whether the
    // shader ran or never existed, which is how the first openshot-gpu-effect-parity reported 32
    // bit-exact results for a fragment that had failed to compile (GPU-DECISIONS.md, W19).
    //
    // GpuEffect's counters are the only way to tell the two apart, so this asserts on them: with
    // a GPU up, at least one frame must have gone through a shader; with the GPU off, none may.
    // Does an overlay composite actually run as a shader? Same reasoning as unit.gpu_effect_path
    // below: GpuOverlay declines silently and OpenCV then produces the correct frame, so comparing
    // pixels cannot tell the two apart. The overlay scenarios in Transitions.cpp are bit-exact on
    // Vulkan, which is only meaningful if the shader is what produced them.
    addCustom("unit.gpu_overlay_path", {"unit", "gpu"},
        [](Scene& s) {
            using namespace golden::recipes;
            auto& tl = s.makeTimeline();
            tl.AddClip(backgroundClip(s, s.media("background_960x540.png")));
            MediaSpec a; a.path = s.media("clip_a_640x360_30.mp4"); a.start = 0.0; a.end = 2.0;
            a.track = 1; a.transform = Transform{BBox{0.5f, 0.5f, 0.9f, 0.9f}};
            MediaSpec b; b.path = s.media("clip_b_854x480_24.mp4"); b.start = 1.5; b.end = 3.5;
            b.track = 1; b.priority = 1; b.transform = Transform{BBox{0.5f, 0.5f, 0.9f, 0.9f}};
            auto* out_clip = mediaClip(s, a);
            auto* in_clip = mediaClip(s, b);
            applyOverlappingTransition(*out_clip, *in_clip, 1.0, s.fps.ToDouble(), {});
            addOverlayClip(s, s.media("overlay_gradients_640x360_30.mp4"), 1.0,
                           openshot::Clip::ADDITIVE_BLEND, out_clip, in_clip);
            tl.AddClip(out_clip);
            tl.AddClip(in_clip);
            tl.Open();
        },
        [](Scene& s, std::vector<Captured>&, std::vector<Check>& checks) {
            const bool gpu = openshot::GpuDevice::Instance().available();
            openshot::GpuOverlay::ResetCounters();
            s.timeline->GetFrame(42);   // inside the transition's ramp, where the overlay applies
            const long long passes = openshot::GpuOverlay::GpuPasses();
            const long long fallbacks = openshot::GpuOverlay::CpuFallbacks();
            const std::string counts = "gpu_passes=" + std::to_string(passes) +
                                       " cpu_fallbacks=" + std::to_string(fallbacks);
            if (gpu)
                checks.push_back({"overlay_ran_as_shader", passes > 0,
                                  passes > 0 ? counts
                                             : "a GPU is available but no overlay composite ran as "
                                               "a shader: " + counts});
            else
                checks.push_back({"overlay_ran_on_cpu", passes == 0,
                                  passes == 0 ? counts
                                              : "no GPU, so nothing should have run as a shader: "
                                                + counts});
        });

    // A thread that drew must not leave its recorder behind. The device kept one per thread for
    // good, and an export's pipeline threads are new every time, so a service process gained the
    // recorder and every GPU resource cached in it with each export until the card was full
    // (2026-09-30). The thread-exit release and ReleaseThreadResources() are what prevent that.
    addCustom("unit.gpu_recorder_release", {"unit", "gpu"},
        [](Scene& s) {
            s.makeTimeline().Open();
        },
        [](Scene&, std::vector<Captured>&, std::vector<Check>& checks) {
            openshot::GpuDevice& device = openshot::GpuDevice::Instance();
            if (!device.available()) {
                checks.push_back({"no_gpu_no_recorders", openshot::GpuDevice::RecorderCount() == 0,
                                  "recorders=" + std::to_string(openshot::GpuDevice::RecorderCount())});
                return;
            }
            const std::size_t before = openshot::GpuDevice::RecorderCount();
            std::size_t during = 0;
            std::thread drawer([&during] {
                openshot::GpuSurfacePool& pool = openshot::GpuSurfacePool::Instance();
                sk_sp<SkSurface> surface = pool.acquire(64, 64, kRGBA_8888_SkColorType);
                pool.release(surface);
                during = openshot::GpuDevice::RecorderCount();
            });
            drawer.join();
            const std::size_t after_exit = openshot::GpuDevice::RecorderCount();
            checks.push_back({"thread_exit_releases_recorder", during == before + 1 && after_exit == before,
                              "before=" + std::to_string(before) + " during=" + std::to_string(during) +
                              " after_exit=" + std::to_string(after_exit)});

            // A thread that stays (a service worker) releases explicitly, and can draw again after.
            openshot::GpuSurfacePool::Instance().release(
                openshot::GpuSurfacePool::Instance().acquire(64, 64, kRGBA_8888_SkColorType));
            const std::size_t held = openshot::GpuDevice::RecorderCount();
            openshot::GpuDevice::ReleaseThreadResources();
            const std::size_t released = openshot::GpuDevice::RecorderCount();
            sk_sp<SkSurface> again = openshot::GpuSurfacePool::Instance().acquire(64, 64, kRGBA_8888_SkColorType);
            const bool draws_again = static_cast<bool>(again);
            openshot::GpuSurfacePool::Instance().release(again);
            checks.push_back({"explicit_release", released + 1 == held && draws_again,
                              "held=" + std::to_string(held) + " released=" + std::to_string(released) +
                              " draws_again=" + std::to_string(draws_again)});
        });

    // The text glow's ray-march divided by (steps - 1), and on the GPU, which divides through a
    // reciprocal, the last sample's t came out a hair above 1 for some step counts; pow() of the
    // negative 1 - t is NaN and the whole ray layer went blank. A keyframed glow changes its step
    // count every frame, so the beams vanished on single frames (export 6abe06b829f1ddf8a4e5f9a7,
    // steps 194/210/220 on an RTX A2000; 2026-10-01). Every step count the renderer can ask for.
    addCustom("unit.glow_steps_finite", {"unit", "gpu", "text"},
        [](Scene& s) {
            s.makeTimeline().Open();
        },
        [](Scene&, std::vector<Captured>&, std::vector<Check>& checks) {
            constexpr int kSize = 32;
            std::shared_ptr<openshot::GpuFrame> silhouette = openshot::GpuFrame::Create(kSize, kSize);
            if (!silhouette) {
                checks.push_back({"glow_steps_finite", true, "skipped: no GPU"});
                return;
            }
            silhouette->canvas()->clear(SK_ColorWHITE);
            const sk_sp<SkImage> child_image = silhouette->snapshot();
            SkRuntimeEffect* effect = openshot::text::getGlowEffect();
            std::string blank;
            int tested = 0;
            for (int steps = 2; steps <= 512; ++steps) {
                const float uniforms[6] = {kSize / 2.0f, kSize / 2.0f, 1.8f, float(steps),
                                           float(openshot::text::GLOW_GAIN), float(openshot::text::GLOW_FALLOFF)};
                SkRuntimeEffect::ChildPtr children[1] = {
                    SkRuntimeEffect::ChildPtr(child_image->makeShader(SkSamplingOptions()))};
                sk_sp<SkShader> shader = effect->makeShader(SkData::MakeWithCopy(uniforms, sizeof(uniforms)),
                                                            SkSpan<const SkRuntimeEffect::ChildPtr>(children, 1));
                std::shared_ptr<openshot::GpuFrame> target = openshot::GpuFrame::Create(kSize, kSize);
                if (!shader || !target)
                    continue;
                target->canvas()->clear(SK_ColorTRANSPARENT);
                SkPaint paint;
                paint.setShader(shader);
                target->canvas()->drawRect(SkRect::MakeWH(kSize, kSize), paint);
                SkBitmap pixels;
                pixels.allocN32Pixels(kSize, kSize);
                SkPixmap pm;
                pixels.peekPixels(&pm);
                if (!target->readback(pm, false))
                    continue;
                ++tested;
                if (SkColorGetA(pixels.getColor(kSize / 2, kSize / 2)) == 0)
                    blank += (blank.empty() ? "" : ",") + std::to_string(steps);
            }
            checks.push_back({"glow_steps_finite", tested == 511 && blank.empty(),
                              "tested=" + std::to_string(tested) + (blank.empty() ? "" : " blank at steps " + blank)});
        });

    // GpuCounters are process-wide, and the service failed every concurrent export when one of
    // them ran out of memory. ExportTelemetry now attributes the counting thread's events (and
    // the library threads it starts) to its own export (2026-10-01).
    addCustom("unit.gpu_counter_attribution", {"unit"},
        [](Scene& s) {
            s.makeTimeline().Open();
        },
        [](Scene&, std::vector<Captured>&, std::vector<Check>& checks) {
            using openshot::GpuCounters;
            openshot::ExportTelemetry mine;
            mine.Start();
            GpuCounters::Add(GpuCounters::AllocationFailure, 2);
            std::thread other([] {
                openshot::ExportTelemetry theirs;
                theirs.Start();
                GpuCounters::Add(GpuCounters::AllocationFailure, 5);
                theirs.Stop();
            });
            other.join();
            std::thread inherited([block = GpuCounters::ThreadBlock()] {
                const GpuCounters::Inherit scope(block);
                GpuCounters::Add(GpuCounters::SubmitFailure, 1);
            });
            inherited.join();
            const openshot::ExportTelemetry::Report r = mine.Stop();
            const bool ok = r.counters[GpuCounters::AllocationFailure] == 2 &&
                            r.counters[GpuCounters::SubmitFailure] == 1 &&
                            r.process_counters[GpuCounters::AllocationFailure] == 7 &&
                            !GpuCounters::ThreadBlock();
            checks.push_back({"own_events_only", ok,
                              "own alloc=" + std::to_string(r.counters[GpuCounters::AllocationFailure]) +
                              " own submit=" + std::to_string(r.counters[GpuCounters::SubmitFailure]) +
                              " process alloc=" + std::to_string(r.process_counters[GpuCounters::AllocationFailure])});
        });

    addCustom("unit.gpu_effect_path", {"unit", "gpu"},
        [](Scene& s) {
            auto& tl = s.makeTimeline();
            using namespace golden::recipes;
            tl.AddClip(backgroundClip(s, s.media("background_960x540.png")));
            MediaSpec m; m.path = s.media("image_alpha_320x200.png"); m.isImage = true; m.end = 1.0;
            auto* c = mediaClip(s, m);
            c->AddEffect(new openshot::Brightness(openshot::Keyframe(0.2)));
            tl.AddClip(c);
            tl.Open();
        },
        [](Scene& s, std::vector<Captured>&, std::vector<Check>& checks) {
            const bool gpu = openshot::GpuDevice::Instance().available();
            openshot::GpuEffect::ResetCounters();
            s.timeline->GetFrame(1);
            const long long passes = openshot::GpuEffect::GpuPasses();
            const long long fallbacks = openshot::GpuEffect::CpuFallbacks();

            const std::string counts = "gpu_passes=" + std::to_string(passes) +
                                       " cpu_fallbacks=" + std::to_string(fallbacks);
            if (gpu)
                checks.push_back({"effect_ran_as_shader", passes > 0,
                                  passes > 0 ? counts
                                             : "a GPU is available but no effect ran as a shader: "
                                               + counts});
            else
                checks.push_back({"effect_ran_on_cpu", passes == 0 && fallbacks > 0,
                                  passes == 0 && fallbacks > 0
                                      ? counts
                                      : "no GPU, so every effect should have fallen back: " + counts});
        });

    // A still image hands draw_to_canvas the same QImage every frame, and it is uploaded once
    // (Clip::HostTextureCache). Uploading it every frame was 1.65 ms a frame at 1080p for the
    // background PNG every export carries, and looks exactly the same in the goldens -- so this
    // asserts the count. Two stills over five frames: two uploads, eight reuses.
    addCustom("unit.host_texture_cache", {"unit", "gpu"},
        [](Scene& s) {
            auto& tl = s.makeTimeline();
            using namespace golden::recipes;
            tl.AddClip(backgroundClip(s, s.media("background_960x540.png")));
            MediaSpec m; m.path = s.media("image_alpha_320x200.png"); m.isImage = true; m.end = 1.0;
            tl.AddClip(mediaClip(s, m));
            tl.Open();
        },
        [](Scene& s, std::vector<Captured>&, std::vector<Check>& checks) {
            using openshot::GpuCounters;
            if (!openshot::GpuDevice::Instance().available()) {
                checks.push_back({"no_gpu", true, "nothing is uploaded without a GPU"});
                return;
            }
            s.timeline->GetFrame(1);   // opens the readers and fills the cache
            const auto uploads0 = GpuCounters::Get(GpuCounters::Upload);
            const auto cached0 = GpuCounters::Get(GpuCounters::UploadCached);
            for (int f = 2; f <= 5; ++f)
                s.timeline->GetFrame(f);
            const auto uploads = GpuCounters::Get(GpuCounters::Upload) - uploads0;
            const auto cached = GpuCounters::Get(GpuCounters::UploadCached) - cached0;
            const std::string counts = "uploads=" + std::to_string(uploads) +
                                       " cached=" + std::to_string(cached);
            checks.push_back({"stills_uploaded_once", uploads == 0 && cached == 8, counts});
        });

    // The four blurs at the sizes production renders, with the presets' own extremes: every one is
    // a pass chain the planner builds once and both paths run (EffectPlan.h, boxBlurChain and
    // friends; 2026-09-25). Asserts that every pass of the chain ran on the GPU, and that the GPU's
    // bytes are the CPU's -- exactly, except the zoom blur, whose ray direction takes a square
    // root that two devices may round differently (within 1 LSB).
    addCustom("unit.gpu_blur_large", {"unit", "gpu"}, unitScene,
        [](Scene& s, std::vector<Captured>&, std::vector<Check>& checks) {
            if (!openshot::GpuDevice::Instance().available()) {
                checks.push_back({"no_gpu", true, "the OpenCV blurs run without a GPU"});
                return;
            }
            const QImage background(QString::fromStdString(s.media("background_960x540.png")));
            const QImage pattern(QString::fromStdString(s.media("image_rgb_400x300.jpg")));
            struct Case { const char* label; int w, h; int horizontal, vertical, diagonal; double rotational; int zoom; };
            const Case cases[] = {{"rotational(10) 1080p", 1920, 1080, 0, 0, 0, 10.0, 0},
                                  {"rotational(28) 1080p", 1920, 1080, 0, 0, 0, 28.0, 0},
                                  {"rotational(20) 2160p", 3840, 2160, 0, 0, 0, 20.0, 0},
                                  {"rotational(28) 1283x719", 1283, 719, 0, 0, 0, 28.0, 0},
                                  {"diagonal(100) 1080p", 1920, 1080, 0, 0, 100, 0.0, 0},
                                  {"diagonal(57) 2160p", 3840, 2160, 0, 0, 57, 0.0, 0},
                                  {"diagonal(100) 1921x1081", 1921, 1081, 0, 0, 100, 0.0, 0},
                                  {"diagonal(40) 1083x1923", 1083, 1923, 0, 0, 40, 0.0, 0},
                                  {"blur(0, 360) 1080p", 1920, 1080, 0, 360, 0, 0.0, 0},
                                  {"blur(230, 0) 1080p", 1920, 1080, 230, 0, 0, 0.0, 0},
                                  {"blur(80, 80) 1921x1081", 1921, 1081, 80, 80, 0, 0.0, 0},
                                  {"blur(12, 140) 2160p", 3840, 2160, 12, 140, 0, 0.0, 0},
                                  {"blur(6, 6) 1080p", 1920, 1080, 6, 6, 0, 0.0, 0},
                                  {"zoom(55) 1080p", 1920, 1080, 0, 0, 0, 0.0, 55},
                                  {"zoom(45) 2160p", 3840, 2160, 0, 0, 0, 0.0, 45}};
            for (const Case& c : cases) {
                // Detail to blur: the background with the test pattern over its middle.
                QImage source = background.scaled(c.w, c.h).convertToFormat(QImage::Format_RGBA8888_Premultiplied);
                {
                    QPainter painter(&source);
                    painter.drawImage(QRect(c.w / 4, c.h / 4, c.w / 2, c.h / 2), pattern);
                }
                auto run = [&]() {
                    openshot::Blur blur(openshot::Keyframe(c.horizontal), openshot::Keyframe(c.vertical),
                                        openshot::Keyframe(c.diagonal), openshot::Keyframe(c.rotational),
                                        openshot::Keyframe(c.zoom), openshot::Keyframe(0.5), openshot::Keyframe(0.5),
                                        openshot::Keyframe(0), openshot::Keyframe(1));
                    auto frame = std::make_shared<openshot::Frame>(1, c.w, c.h, "#000000");
                    frame->AddImage(std::make_shared<QImage>(source.copy()));
                    return golden::fromFrame(blur.GetFrame(frame, 1));
                };
                openshot::GpuEffect::ResetCounters();
                const golden::Image gpu = run();
                const long long passes = openshot::GpuEffect::GpuPasses();
                const openshot::GpuDevice::Backend backend = openshot::GpuDevice::RequestedBackend();
                openshot::GpuDevice::SetBackend(openshot::GpuDevice::Backend::Off);
                const golden::Image cpu = run();
                openshot::GpuDevice::SetBackend(backend);
                namespace fx = Podcastle::Effects;
                size_t expected = 0;
                if (c.diagonal > 0) expected += fx::diagonalBlurChain(c.w, c.h, c.diagonal).size();
                if (c.rotational > 0) expected += fx::rotationalBlurChain(c.w, c.h, c.rotational).size();
                if (c.zoom > 0) expected += fx::zoomBlurChain(c.w, c.h, c.zoom, 0.5, 0.5).size();
                if (c.horizontal > 0 || c.vertical > 0)
                    expected += fx::boxBlurChain(c.w, c.h, c.horizontal, c.vertical).size();
                const golden::Metrics m = golden::compare(cpu, gpu);
                const bool same = c.zoom > 0 ? m.maxAbs <= 1 && m.psnr >= 60.0 : m.maxAbs == 0;
                char buf[200];
                std::snprintf(buf, sizeof buf, "%s: gpu_passes=%lld of %zu, psnr vs CPU %.2f max %d",
                              c.label, passes, expected, m.psnr, m.maxAbs);
                checks.push_back({c.label, passes == static_cast<long long>(expected) && same, buf});
            }
        });

    // Zoom below 100 % (ZOOM_IN's in-clip, ZOOM_OUT's out-clip) was a readback and OpenCV every
    // frame; it is resample_linear + zoom_out_pad now, the last one sized as the C++'s result is
    // (which is not always the frame's size -- its four paddings are clamped on their own). Held
    // against the C++ at production zooms and at the anchors that make the paddings clamp.
    addCustom("unit.gpu_zoom_out", {"unit", "gpu"}, unitScene,
        [](Scene& s, std::vector<Captured>&, std::vector<Check>& checks) {
            if (!openshot::GpuDevice::Instance().available()) {
                checks.push_back({"no_gpu", true, "the OpenCV zoom runs without a GPU"});
                return;
            }
            const QImage background(QString::fromStdString(s.media("background_960x540.png")));
            const QImage pattern(QString::fromStdString(s.media("image_rgb_400x300.jpg")));
            struct Case { double zoom, ax, ay; int w, h; };
            const Case cases[] = {{66, 0.5, 0.5, 1920, 1080}, {34, 0.5, 0.5, 1920, 1080},
                                  {80, 0.0, 0.0, 640, 360}, {50, 1.0, 1.0, 640, 360},
                                  {99.9, 0.3, 0.7, 1280, 720}};
            for (const Case& c : cases) {
                QImage source = background.scaled(c.w, c.h).convertToFormat(QImage::Format_RGBA8888_Premultiplied);
                {
                    QPainter painter(&source);
                    painter.drawImage(QRect(c.w / 4, c.h / 4, c.w / 2, c.h / 2), pattern);
                }
                auto run = [&]() {
                    openshot::Zoom zoom(openshot::Keyframe(c.zoom), openshot::Keyframe(c.ax), openshot::Keyframe(c.ay));
                    auto frame = std::make_shared<openshot::Frame>(1, c.w, c.h, "#000000");
                    frame->AddImage(std::make_shared<QImage>(source.copy()));
                    return golden::fromFrame(zoom.GetFrame(frame, 1));
                };
                openshot::GpuEffect::ResetCounters();
                const golden::Image gpu = run();
                const long long passes = openshot::GpuEffect::GpuPasses();
                const openshot::GpuDevice::Backend backend = openshot::GpuDevice::RequestedBackend();
                openshot::GpuDevice::SetBackend(openshot::GpuDevice::Backend::Off);
                const golden::Image cpu = run();
                openshot::GpuDevice::SetBackend(backend);
                const bool same_size = gpu.w == cpu.w && gpu.h == cpu.h;
                const golden::Metrics m = same_size ? golden::compare(cpu, gpu) : golden::Metrics{};
                char label[64], buf[200];
                std::snprintf(label, sizeof label, "zoom(%.1f, %.1f,%.1f) %dx%d", c.zoom, c.ax, c.ay, c.w, c.h);
                std::snprintf(buf, sizeof buf, "%s: gpu_passes=%lld, out %dx%d vs CPU %dx%d, psnr %.2f max %d",
                              label, passes, gpu.w, gpu.h, cpu.w, cpu.h, m.psnr, m.maxAbs);
                checks.push_back({label, passes == 2 && same_size && m.maxAbs <= 1, buf});
            }
        });

    // A GPU-decoded video matte is used on the GPU (Mask::PrepareGpuMask): its own texture when it
    // is the frame's size -- bit-exact -- and a bilinear resample otherwise, where Qt's
    // SmoothTransformation box-averages a shrink (owner's decision, 2026-09-24). Before, the matte
    // was read back, scaled by Qt and uploaded every frame. Asserts no readback happens inside the
    // effect, and the result against the CPU at both sizes.
    addCustom("unit.gpu_mask_matte", {"unit", "gpu"}, unitScene,
        [](Scene& s, std::vector<Captured>&, std::vector<Check>& checks) {
            using openshot::GpuCounters;
            if (!openshot::GpuDevice::Instance().available()) {
                checks.push_back({"no_gpu", true, "the matte is prepared by Qt without a GPU"});
                return;
            }
            openshot::Settings* settings = openshot::Settings::Instance();
            const QImage background(QString::fromStdString(s.media("background_960x540.png")));
            auto run = [&](int w, int h, unsigned long long* readbacks) {
                const bool previous = settings->GPU_DECODE;
                settings->GPU_DECODE = true;
                openshot::FFmpegReader matte(s.media("matte_wipe_640x360_30.mp4"));
                matte.Open();
                openshot::Mask mask(&matte, openshot::Keyframe(0.0), openshot::Keyframe(3.0));
                mask.invert = true;
                auto frame = std::make_shared<openshot::Frame>(1, w, h, "#000000");
                frame->AddImage(std::make_shared<QImage>(
                    background.scaled(w, h).convertToFormat(QImage::Format_RGBA8888_Premultiplied)));
                const auto before = GpuCounters::Get(GpuCounters::Readback);
                auto out = mask.GetFrame(frame, 60);
                if (readbacks) *readbacks = GpuCounters::Get(GpuCounters::Readback) - before;
                const golden::Image result = golden::fromFrame(out);
                matte.Close();
                settings->GPU_DECODE = previous;
                return result;
            };
            for (const auto& [w, h] : std::vector<std::pair<int, int>>{{640, 360}, {480, 270}}) {
                unsigned long long readbacks = 0;
                const golden::Image gpu = run(w, h, &readbacks);
                const openshot::GpuDevice::Backend backend = openshot::GpuDevice::RequestedBackend();
                openshot::GpuDevice::SetBackend(openshot::GpuDevice::Backend::Off);
                const golden::Image cpu = run(w, h, nullptr);
                openshot::GpuDevice::SetBackend(backend);
                const golden::Metrics m = golden::compare(cpu, gpu);
                const bool same_size = w == 640;
                char buf[160];
                std::snprintf(buf, sizeof buf, "%dx%d: readbacks in the effect %llu, psnr vs CPU %.2f, max %d",
                              w, h, readbacks, m.psnr, m.maxAbs);
                // Same size: the only difference left is GPU decode's own rounding, a few LSB.
                const bool ok = readbacks == 0 && (same_size ? m.maxAbs <= 4 : m.psnr >= 40.0);
                checks.push_back({same_size ? "matte_same_size" : "matte_resampled", ok, buf});
            }
        });

    // Blur is four effects in one class and three of them are now shaders, each declining
    // silently -- and a decline produces exactly the golden frame, so transitions.blur passing on
    // Vulkan says nothing about which path drew it. This asserts the path, per mode.
    //
    // Each mode's pass count is checked as well as its being non-zero: every blur is a chain of
    // several draws, so one silently skipped would still look like "the shader ran". The expected
    // counts come from the same chains the effect runs (EffectPlan.h).
    addCustom("unit.gpu_blur_path", {"unit", "gpu"},
        [](Scene& s) {
            auto& tl = s.makeTimeline();
            using namespace golden::recipes;
            tl.AddClip(backgroundClip(s, s.media("background_960x540.png")));
            MediaSpec m; m.path = s.media("image_alpha_320x200.png"); m.isImage = true; m.end = 1.0;
            tl.AddClip(mediaClip(s, m));
            tl.Open();
        },
        [](Scene& s, std::vector<Captured>&, std::vector<Check>& checks) {
            const bool gpu = openshot::GpuDevice::Instance().available();

            // A private copy of a real composited frame for each mode, so the three do not blur
            // each other's output, and applied straight to it so this measures the effect rather
            // than the compositor around it.
            const std::shared_ptr<QImage> source = s.timeline->GetFrame(1)->GetImage();
            auto count = [&](openshot::Blur& blur) {
                auto frame = std::make_shared<openshot::Frame>();
                frame->AddImage(std::make_shared<QImage>(source->copy()));
                openshot::GpuEffect::ResetCounters();
                blur.GetFrame(frame, 1);
                return openshot::GpuEffect::GpuPasses();
            };

            constexpr int kRadius = 40;
            openshot::Blur box{openshot::Keyframe(kRadius), openshot::Keyframe(kRadius)};
            openshot::Blur diagonal{0, 0, openshot::Keyframe(kRadius)};
            openshot::Blur rotational{0, 0, 0, openshot::Keyframe(25.0)};

            const long long box_passes = count(box);
            const long long diagonal_passes = count(diagonal);
            const long long rotational_passes = count(rotational);

            namespace fx = Podcastle::Effects;
            const int w = source->width(), h = source->height();
            const long long expected_box = fx::boxBlurChain(w, h, kRadius, kRadius).size();
            const long long expected_diagonal = fx::diagonalBlurChain(w, h, kRadius).size();
            const long long expected_rotational = fx::rotationalBlurChain(w, h, 25.0).size();
            const long long expected_zoom = fx::zoomBlurChain(w, h, 40, 0.5, 0.5).size();

            auto report = [](const char* name, long long passes, long long expected, bool gpu_on,
                             std::vector<Check>& out) {
                const long long want = gpu_on ? expected : 0;
                const std::string got = "gpu_passes=" + std::to_string(passes);
                out.push_back({name, passes == want,
                               passes == want ? got
                                              : got + ", expected " + std::to_string(want)});
            };
            report("box_blur_pass_count", box_passes, expected_box, gpu, checks);
            report("diagonal_blur_pass_count", diagonal_passes, expected_diagonal, gpu, checks);
            report("rotational_blur_pass_count", rotational_passes, expected_rotational, gpu, checks);

            openshot::Blur zoom{0, 0, 0, 0, openshot::Keyframe(40.0),
                                openshot::Keyframe(0.5), openshot::Keyframe(0.5)};
            report("zoom_blur_pass_count", count(zoom), expected_zoom, gpu, checks);
        });

    // ColorMap's fragment declines silently and a decline produces the golden frame, so
    // effects.colormap_lut passing on Vulkan says nothing about which path drew it.
    addCustom("unit.gpu_colormap_path", {"unit", "gpu"},
        [](Scene& s) {
            auto& tl = s.makeTimeline();
            using namespace golden::recipes;
            tl.AddClip(backgroundClip(s, s.media("background_960x540.png")));
            tl.Open();
        },
        [](Scene& s, std::vector<Captured>&, std::vector<Check>& checks) {
            const bool gpu = openshot::GpuDevice::Instance().available();
            const std::shared_ptr<QImage> source = s.timeline->GetFrame(1)->GetImage();

            auto count = [&](openshot::EffectBase& effect) {
                auto frame = std::make_shared<openshot::Frame>();
                frame->AddImage(std::make_shared<QImage>(source->copy()));
                openshot::GpuEffect::ResetCounters();
                effect.GetFrame(frame, 1);
                return openshot::GpuEffect::GpuPasses();
            };

            openshot::ColorMap lut{s.media("lut_example.cube")};
            const long long lut_passes = count(lut);
            checks.push_back({"colormap_lut_path", lut_passes == (gpu ? 1 : 0),
                              "gpu_passes=" + std::to_string(lut_passes)});

            // Colour-match mode is deliberately not ported: its cube is re-baked from the
            // frame's own statistics, which is the readback this pass exists to avoid. It must
            // decline rather than silently produce something else.
            openshot::ColorMap match{""};
            match.SetRefImagePath(s.media("background_960x540.png"));
            const long long match_passes = count(match);
            checks.push_back({"colormap_match_declines", match_passes == 0,
                              "gpu_passes=" + std::to_string(match_passes)});
        });

    // Is the reader's GPU YUV->RGBA pass the same function as swscale's?
    //
    // This is the sharp gate on that path, and the reason the golden tolerances for a
    // GPU-decoded scenario can afford to be loose: it compares the two conversions directly,
    // on an unscaled clip, with nothing else in the frame. It also asserts the GPU actually
    // ran -- GpuYuv::Convert declining is a normal answer and the swscale result is then
    // correct, so a comparison that cannot tell the two apart would pass on a shader that
    // never compiled.
    addCustom("unit.gpu_decode", {"unit", "gpu"}, unitScene,
        [](Scene& s, std::vector<Captured>&, std::vector<Check>& checks) {
            const int wanted = 4;
            const std::string clip = s.media("clip_a_640x360_30.mp4");
            const auto decode = [&](bool on_gpu) {
                openshot::Settings::Instance()->GPU_DECODE = on_gpu;
                std::vector<std::vector<uint8_t>> frames;
                openshot::FFmpegReader reader(clip);
                reader.Open();
                for (int i = 1; i <= wanted; ++i) {
                    auto image = reader.GetFrame(i)->GetImage();
                    frames.emplace_back(image->bits(), image->bits() + image->sizeInBytes());
                }
                reader.Close();
                return frames;
            };

            openshot::Settings* settings = openshot::Settings::Instance();
            const bool previous = settings->GPU_DECODE;
            // Software decode for both arms, whatever the harness asked for: this compares the
            // two conversions on identical YUV420P planes, and NVDEC's NV12 would put swscale's
            // own 40 dB NV12-vs-YUV420P inconsistency into the CPU arm (unit.nvdec_on_device
            // covers NVDEC).
            const int previous_hw = settings->HARDWARE_DECODER;
            settings->HARDWARE_DECODER = 0;
            const std::vector<std::vector<uint8_t>> cpu = decode(false);
            const unsigned long long before = openshot::GpuYuv::Conversions();
            const std::vector<std::vector<uint8_t>> gpu = decode(true);
            const unsigned long long ran = openshot::GpuYuv::Conversions() - before;
            settings->GPU_DECODE = previous;
            settings->HARDWARE_DECODER = previous_hw;

            const bool have_gpu = openshot::GpuDevice::Instance().available();
            if (!have_gpu) {
                // No GPU is a supported configuration: the pass must decline, and declining
                // must leave the swscale result untouched.
                bool same = true;
                for (int i = 0; i < wanted && same; ++i) same = cpu[i] == gpu[i];
                checks.push_back({"gpu_decode_declines", ran == 0 && same,
                                  ran == 0 && same
                                      ? "no GPU: the pass declined and the frames are identical"
                                      : "the pass ran or changed pixels with no GPU"});
                return;
            }

            double worst = 1e9;
            int worst_delta = 0;
            for (int i = 0; i < wanted; ++i) {
                if (cpu[i].size() != gpu[i].size()) { worst = 0; break; }
                double sum = 0;
                for (std::size_t p = 0; p < cpu[i].size(); ++p) {
                    const int d = int(cpu[i][p]) - int(gpu[i][p]);
                    if (std::abs(d) > worst_delta) worst_delta = std::abs(d);
                    sum += double(d) * d;
                }
                const double mse = sum / cpu[i].size();
                const double psnr = mse == 0 ? 1e9 : 10.0 * std::log10(255.0 * 255.0 / mse);
                worst = std::min(worst, psnr);
            }
            // >=, not ==: the reader decodes ahead, so more frames go through the pass than
            // were asked for. What matters is that it ran at all.
            const bool ok = ran >= static_cast<unsigned long long>(wanted) && worst >= 44.0 &&
                            worst_delta <= 4;
            char detail[192];
            std::snprintf(detail, sizeof(detail),
                          "%llu frames on the GPU (%d asked for), worst PSNR %.2f dB (gate 44), max "
                          "delta %d (gate 4)",
                          ran, wanted, worst, worst_delta);
            checks.push_back({"gpu_decode_matches_swscale", ok, detail});
        });

    // Backwards playback (a reversed clip asks for N, N-1, ...): FFmpegReader decodes blocks
    // forward from one seek and serves the requests from its cache (Settings::REVERSE_DECODE_MB).
    // Every frame read backwards -- by 1, by 2, from a fresh reader and after a jump -- must be the
    // frame the same reader gives reading forward, byte for byte, on each decode path the harness
    // has (software; NVDEC and the GPU conversion when there is a GPU). A small budget forces
    // several blocks over the clip, so block edges are covered.
    addCustom("unit.reverse_decode", {"unit"}, unitScene,
        [](Scene& s, std::vector<Captured>&, std::vector<Check>& checks) {
            const std::string clip = s.media("clip_a_640x360_30.mp4");
            openshot::Settings* settings = openshot::Settings::Instance();
            const int previous_mb = settings->REVERSE_DECODE_MB;
            const bool previous_gpu = settings->GPU_DECODE;
            const int previous_hw = settings->HARDWARE_DECODER;
            settings->REVERSE_DECODE_MB = 8;   // 640x360: 9 frames a block
            using Image = std::vector<uint8_t>;
            const auto read = [&](openshot::FFmpegReader& reader, int64_t n) {
                auto image = reader.GetFrame(n)->GetImage();
                return Image(image->bits(), image->bits() + image->sizeInBytes());
            };
            struct Arm { const char* name; bool gpu; int hw; };
            std::vector<Arm> arms = {{"software", false, 0}};
            if (openshot::GpuDevice::Instance().available())
                arms.push_back({"gpu", true, previous_hw});
            for (const Arm& arm : arms) {
                settings->GPU_DECODE = arm.gpu;
                settings->HARDWARE_DECODER = arm.hw;
                const int64_t last = 90;
                std::vector<Image> forward(last + 1);
                {
                    openshot::FFmpegReader reader(clip);
                    reader.Open();
                    for (int64_t n = 1; n <= last; ++n) forward[n] = read(reader, n);
                    reader.Close();
                }
                int mismatches = 0, reads = 0;
                std::string first_bad;
                const auto walk = [&](openshot::FFmpegReader& reader, int64_t from, int64_t to, int64_t step) {
                    for (int64_t n = from; n >= to; n -= step) {
                        ++reads;
                        if (read(reader, n) != forward[n]) {
                            if (!mismatches) first_bad = std::to_string(n);
                            ++mismatches;
                        }
                    }
                };
                {
                    openshot::FFmpegReader reader(clip);
                    reader.Open();
                    walk(reader, last, 1, 1);        // fresh reader, whole clip backwards
                    walk(reader, 70, 20, 2);         // a jump forward, then backwards at 2x
                    for (int64_t n = 30; n <= 45; ++n) // forward again: block mode must let go
                        if (++reads, read(reader, n) != forward[n]) { if (!mismatches) first_bad = std::to_string(n); ++mismatches; }
                    walk(reader, 60, 50, 1);
                    reader.Close();
                }
                char detail[160];
                std::snprintf(detail, sizeof(detail), "%s: %d of %d reads differ from forward%s%s", arm.name,
                              mismatches, reads, mismatches ? ", first at frame " : "", first_bad.c_str());
                checks.push_back({std::string("reverse_decode_") + arm.name, mismatches == 0, detail});
            }
            settings->REVERSE_DECODE_MB = previous_mb;
            settings->GPU_DECODE = previous_gpu;
            settings->HARDWARE_DECODER = previous_hw;
        });

    // NVDEC's frames converted where they are (W23): the zero-copy path must be the same picture
    // as software decode through the same conversion, and it must actually have run.
    //
    // Exact, not "close". H.264 decoding is normative -- NVDEC and libavcodec agree to the byte
    // in YUV (measured on the suite's and the bench's media, 640x360 to 4K) -- and both arms go
    // through the same GpuYuv shader, so any difference at all is this path's bug: a plane
    // copied at the wrong pitch, chroma sampled at the wrong size, a missed semaphore showing
    // the previous frame. DeviceConversions() is what tells the two arms apart; without it a
    // path that silently downloaded would pass. With no interop (GPU off, lavapipe, no NVIDIA
    // driver) the path must decline and hardware decode must still produce the same frames.
    addCustom("unit.nvdec_on_device", {"unit", "gpu"}, unitScene,
        [](Scene& s, std::vector<Captured>&, std::vector<Check>& checks) {
          // H.264, and the webm codecs and HEVC/AV1 NVDEC has been asked for since 2026-09-24.
          const std::pair<const char*, const char*> clips[] = {
              {"h264", "clip_a_640x360_30.mp4"}, {"vp9", "clip_vp9_640x360_30.webm"},
              {"vp8", "clip_vp8_640x360_30.webm"}, {"hevc", "clip_hevc_640x360_30.mp4"},
              {"av1", "clip_av1_640x360_30.mp4"}};
          for (const auto& [codec, file] : clips) {
            const int wanted = 8;
            const std::string clip = s.media(file);
            openshot::Settings* settings = openshot::Settings::Instance();
            const bool previous_gpu = settings->GPU_DECODE;
            const int previous_hw = settings->HARDWARE_DECODER;
            const auto decode = [&](int hardware) {
                settings->HARDWARE_DECODER = hardware;
                std::vector<std::vector<uint8_t>> frames;
                openshot::FFmpegReader reader(clip);
                reader.Open();
                for (int i = 1; i <= wanted; ++i) {
                    auto image = reader.GetFrame(i)->GetImage();
                    frames.emplace_back(image->bits(), image->bits() + image->sizeInBytes());
                }
                reader.Close();
                return frames;
            };

            std::vector<std::vector<uint8_t>> software, nvdec;
            unsigned long long ran = 0;
            std::string failure;
            try {
                settings->GPU_DECODE = true;
                software = decode(0);
                const unsigned long long before = openshot::GpuYuv::DeviceConversions();
                nvdec = decode(2);
                ran = openshot::GpuYuv::DeviceConversions() - before;
            } catch (const std::exception& e) {
                failure = std::string("threw: ") + e.what();
            }
            // Settings is process-wide: restore before anything else can run.
            settings->GPU_DECODE = previous_gpu;
            settings->HARDWARE_DECODER = previous_hw;
            const std::string label = std::string(codec);
            if (!failure.empty()) {
                checks.push_back({"nvdec_on_device(" + label + ")", false, failure});
                continue;
            }

            int differing = 0, worst = 0;
            for (int i = 0; i < wanted; ++i) {
                if (software[i].size() != nvdec[i].size()) { ++differing; worst = 255; continue; }
                bool frame_differs = false;
                for (std::size_t p = 0; p < software[i].size(); ++p) {
                    const int d = std::abs(int(software[i][p]) - int(nvdec[i][p]));
                    if (d) { frame_differs = true; worst = std::max(worst, d); }
                }
                differing += frame_differs;
            }

            const bool interop = openshot::CudaInterop::Instance().available();
            // With no GPU at all both arms go through swscale, which converts NV12 and YUV420P
            // holding the same samples 40 dB apart (GPU-WORKLIST W23). Nothing to hold exact
            // there; what matters is that the path declined and hardware decode still decoded.
            const bool same_conversion = openshot::GpuDevice::Instance().available();
            char detail[224];
            std::snprintf(detail, sizeof(detail),
                          "%llu frames converted on the device (%d asked for, interop %s); %d of "
                          "%d frames differ from software decode, max delta %d%s",
                          ran, wanted, interop ? "on" : "off", differing, wanted, worst,
                          same_conversion ? "" : " (swscale both arms: not compared)");
            // >=, as in unit.gpu_decode: the reader decodes ahead.
            const bool ok = (differing == 0 || !same_conversion) &&
                            (interop ? ran >= static_cast<unsigned long long>(wanted) : ran == 0);
            checks.push_back({std::string(interop ? "nvdec_on_device_exact(" : "nvdec_on_device_declines(") +
                                  label + ")", ok, detail});
          }
        });

    // A BT.709-tagged chart must decode to the sRGB values it was made from (W23's gate).
    //
    // The GPU conversion honours the stream's declared matrix; swscale as this reader configures
    // it never has, and decodes everything as BT.601. That is why GPU_DECODE changes pixels and
    // why turning it on is the owner's decision -- so the swscale error is measured and reported
    // here, not gated. The GPU arms are gated at 3 code values: an exact BT.709 decode of this file
    // is within 2 of the bars (8-bit YUV), while decoding it as BT.601 is off by ~28.
    addCustom("unit.bt709_chart", {"unit", "gpu"}, unitScene,
        [](Scene& s, std::vector<Captured>&, std::vector<Check>& checks) {
            static const int kBars[8][3] = {{191, 191, 191}, {191, 191, 0}, {0, 191, 191},
                                            {0, 191, 0},     {191, 0, 191}, {191, 0, 0},
                                            {0, 0, 191},     {200, 150, 120}};
            openshot::Settings* settings = openshot::Settings::Instance();
            const bool previous_gpu = settings->GPU_DECODE;
            const int previous_hw = settings->HARDWARE_DECODER;
            // Worst channel error over the bar centres, or -1 if the decode failed.
            const auto worst_error = [&](bool gpu_decode, int hardware,
                                         unsigned long long* device_conversions) {
                settings->GPU_DECODE = gpu_decode;
                settings->HARDWARE_DECODER = hardware;
                int worst = -1;
                try {
                    const unsigned long long before = openshot::GpuYuv::DeviceConversions();
                    openshot::FFmpegReader reader(s.media("chart_bt709_640x360_30.mp4"));
                    reader.Open();
                    auto image = reader.GetFrame(1)->GetImage();
                    reader.Close();
                    if (device_conversions)
                        *device_conversions = openshot::GpuYuv::DeviceConversions() - before;
                    worst = 0;
                    for (int bar = 0; bar < 8; ++bar) {
                        const uint8_t* px = image->constScanLine(180) + (40 + 80 * bar) * 4;
                        for (int c = 0; c < 3; ++c)
                            worst = std::max(worst, std::abs(int(px[c]) - kBars[bar][c]));
                    }
                } catch (const std::exception&) {
                }
                return worst;
            };

            const int cpu = worst_error(false, 0, nullptr);
            const bool have_gpu = openshot::GpuDevice::Instance().available();
            const int gpu = have_gpu ? worst_error(true, 0, nullptr) : -1;
            const bool interop = openshot::CudaInterop::Instance().available();
            unsigned long long device = 0;
            const int nvdec = interop ? worst_error(true, 2, &device) : -1;
            settings->GPU_DECODE = previous_gpu;
            settings->HARDWARE_DECODER = previous_hw;

            const bool ok = cpu >= 0 && (!have_gpu || (gpu >= 0 && gpu <= 3)) &&
                            (!interop || (nvdec >= 0 && nvdec <= 3 && device >= 1));
            char detail[224];
            std::snprintf(detail, sizeof(detail),
                          "worst channel error: GPU %s, NVDEC on device %s (gate 3); swscale %d "
                          "(BT.601 by design, not gated)",
                          have_gpu ? std::to_string(gpu).c_str() : "n/a",
                          interop ? std::to_string(nvdec).c_str() : "n/a", cpu);
            checks.push_back({"bt709_chart_srgb", ok, detail});
        });

    // Read-ahead (W24) is a speed change: the frames must be the ones decoding on the caller's
    // thread gives, through forward walks, seeks back and seeks forward, and the worker must
    // actually have decoded ahead -- a read-ahead that never ran would pass the first half.
    addCustom("unit.read_ahead", {"unit"}, unitScene,
        [](Scene& s, std::vector<Captured>&, std::vector<Check>& checks) {
            openshot::Settings* settings = openshot::Settings::Instance();
            const int previous = settings->READ_AHEAD_FRAMES;
            const std::vector<int> order = {1, 2, 3, 4, 5, 6, 40, 41, 42, 10, 11, 12, 13, 150, 151, 2};
            const auto decode = [&](int depth, bool* went_ahead) {
                settings->READ_AHEAD_FRAMES = depth;
                std::vector<std::vector<uint8_t>> frames;
                openshot::FFmpegReader reader(s.media("clip_a_640x360_30.mp4"));
                reader.Open();
                for (int n : order) {
                    auto image = reader.GetFrame(n)->GetImage();
                    frames.emplace_back(image->bits(), image->bits() + image->sizeInBytes());
                }
                if (went_ahead) {
                    // After frame 20, the worker should put 21 in the cache on its own.
                    reader.GetFrame(20);
                    bool seen = false;
                    for (int i = 0; i < 200 && !seen; ++i) {
                        seen = reader.final_cache.GetFrame(21) != nullptr;
                        if (!seen) std::this_thread::sleep_for(std::chrono::milliseconds(5));
                    }
                    *went_ahead = seen;
                }
                reader.Close();
                return frames;
            };
            bool went_ahead = false;
            const auto plain = decode(0, nullptr);
            const auto ahead = decode(2, &went_ahead);
            settings->READ_AHEAD_FRAMES = previous;

            int differ = 0;
            for (std::size_t i = 0; i < plain.size(); ++i) differ += plain[i] != ahead[i];
            // With GPU decode on and a GPU present, read-ahead is off by design.
            const bool applies = !(settings->GPU_DECODE && openshot::GpuDevice::Instance().available());
            const bool ok = differ == 0 && went_ahead == applies;
            checks.push_back({"read_ahead_same_frames", ok,
                              std::to_string(differ) + " of " + std::to_string(plain.size()) +
                                  " frames differ across walks and seeks; worker decoded ahead: " +
                                  (went_ahead ? "yes" : "no") + (applies ? "" : " (off: GPU decode)")});

            // A stream that can never reach the GPU -- ProRes 4444, which NVDEC is not asked to
            // decode and GpuYuv does not convert, like the service's watermark -- decodes ahead
            // even with GPU decode on, and its frames stay in host memory.
            const bool previous_decode = settings->GPU_DECODE;
            settings->GPU_DECODE = true;
            settings->READ_AHEAD_FRAMES = 2;
            bool host_ahead = false, host_frames = true;
            {
                openshot::FFmpegReader reader(s.media("watermark_prores4444_160x120_30.mov"));
                reader.Open();
                host_frames = !reader.GetFrame(1)->IsGpuBacked() && !reader.GetFrame(5)->IsGpuBacked();
                for (int i = 0; i < 200 && !host_ahead; ++i) {
                    host_ahead = reader.final_cache.GetFrame(6) != nullptr;
                    if (!host_ahead) std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
                reader.Close();
            }
            settings->GPU_DECODE = previous_decode;
            settings->READ_AHEAD_FRAMES = previous;
            checks.push_back({"read_ahead_host_stream_with_gpu_decode", host_ahead && host_frames,
                              std::string("ProRes 4444 with GPU decode on: worker decoded ahead: ") +
                                  (host_ahead ? "yes" : "no") + ", frames in host memory: " +
                                  (host_frames ? "yes" : "no")});
        });

    // The encoder's RGBA -> NV12 pass (W25) against swscale, and back again.
    //
    // Gated against exact BT.601 limited-range maths, within a code value (the GPU's float
    // rounding at ties). swscale is reported, not gated: its FAST_BILINEAR chroma is the same
    // 2x2 box but is itself a code value off exact, and the writer's BICUBIC is a different
    // filter. And the round trip through GpuYuv on flat 2x2 blocks, where subsampling loses
    // nothing: gated at 2, because 8-bit limited range cannot do better -- an exact
    // RGB -> Y'CbCr -> RGB round trip is already 2 off on e.g. (247, 36, 40). W25's "within
    // 1 LSB" is unreachable as written.
    addCustom("unit.gpu_encode_nv12", {"unit", "gpu"}, unitScene,
        [](Scene&, std::vector<Captured>&, std::vector<Check>& checks) {
            if (!openshot::GpuDevice::Instance().available()) {
                checks.push_back({"gpu_encode_nv12", true, "no GPU: nothing to compare (declines)"});
                return;
            }
            const int W = 64, H = 48;
            std::vector<uint8_t> rgba(W * H * 4);
            uint32_t seed = 12345;
            const auto next = [&] { seed = seed * 1664525u + 1013904223u; return uint8_t(seed >> 24); };
            for (int by = 0; by < H; by += 2)
                for (int bx = 0; bx < W; bx += 2) {
                    const uint8_t c[3] = {next(), next(), next()};
                    for (int dy = 0; dy < 2; ++dy)
                        for (int dx = 0; dx < 2; ++dx) {
                            uint8_t* p = &rgba[((by + dy) * W + bx + dx) * 4];
                            p[0] = c[0]; p[1] = c[1]; p[2] = c[2]; p[3] = 255;
                        }
                }

            // GPU: upload, encode into a packed R8 target, read the packed NV12 back.
            const SkImageInfo rgba_info = SkImageInfo::Make(W, H, kRGBA_8888_SkColorType, kPremul_SkAlphaType);
            auto source = openshot::GpuFrame::Create(W, H);
            auto packed = openshot::GpuFrame::Create(W, H + H / 2, kR8_unorm_SkColorType);
            std::vector<uint8_t> nv12(W * (H + H / 2));
            const bool drawn = source && packed &&
                source->upload(SkPixmap(rgba_info, rgba.data(), W * 4)) &&
                openshot::GpuYuv::EncodeNV12(source->snapshot(), packed->canvas(), W, H,
                                             openshot::GpuYuv::Matrix::BT601) &&
                packed->readback(SkPixmap(SkImageInfo::Make(W, H + H / 2, kR8_unorm_SkColorType,
                                                            kOpaque_SkAlphaType), nv12.data(), W));
            if (!drawn) {
                checks.push_back({"gpu_encode_nv12", false, "the GPU pass did not run"});
                return;
            }

            // swscale, both ways the writer can be configured.
            const auto sws = [&](int flags) {
                std::vector<uint8_t> out(W * (H + H / 2));
                SwsContext* ctx = sws_getContext(W, H, AV_PIX_FMT_RGBA, W, H, AV_PIX_FMT_NV12,
                                                 flags, nullptr, nullptr, nullptr);
                const uint8_t* src[1] = {rgba.data()};
                const int src_stride[1] = {W * 4};
                uint8_t* dst[2] = {out.data(), out.data() + W * H};
                const int dst_stride[2] = {W, W};
                sws_scale(ctx, src, src_stride, 0, H, dst, dst_stride);
                sws_freeContext(ctx);
                return out;
            };
            const auto worst = [&](const std::vector<uint8_t>& a, int from, int to) {
                int m = 0;
                for (int i = from; i < to; ++i) m = std::max(m, std::abs(int(a[i]) - int(nv12[i])));
                return m;
            };
            // Exact reference: BT.601 limited, 2x2 box chroma, rounded.
            std::vector<uint8_t> exact(W * (H + H / 2));
            const double kr = 0.299, kb = 0.114, kg = 1.0 - kr - kb;
            const auto px = [&](int x, int y, int c) { return rgba[(y * W + x) * 4 + c] / 255.0; };
            for (int y = 0; y < H; ++y)
                for (int x = 0; x < W; ++x)
                    exact[y * W + x] = uint8_t(std::lround(16 + 219 * (kr * px(x, y, 0) + kg * px(x, y, 1) + kb * px(x, y, 2))));
            for (int cy = 0; cy < H / 2; ++cy)
                for (int cx = 0; cx < W / 2; ++cx) {
                    double r = 0, g = 0, b = 0;
                    for (int d = 0; d < 4; ++d) {
                        r += px(2 * cx + d % 2, 2 * cy + d / 2, 0) / 4;
                        g += px(2 * cx + d % 2, 2 * cy + d / 2, 1) / 4;
                        b += px(2 * cx + d % 2, 2 * cy + d / 2, 2) / 4;
                    }
                    const double yy = kr * r + kg * g + kb * b;
                    exact[W * H + cy * W + 2 * cx] = uint8_t(std::lround(128 + 224 * (b - yy) / (2 * (1 - kb))));
                    exact[W * H + cy * W + 2 * cx + 1] = uint8_t(std::lround(128 + 224 * (r - yy) / (2 * (1 - kr))));
                }
            const auto bicubic = sws(SWS_BICUBIC), fast = sws(SWS_FAST_BILINEAR);
            const int vs_exact = worst(exact, 0, W * (H + H / 2));
            const int luma = worst(bicubic, 0, W * H);
            const int chroma_box = worst(fast, W * H, W * (H + H / 2));
            const int chroma_bicubic = worst(bicubic, W * H, W * (H + H / 2));

            // Round trip through the decoder's conversion.
            openshot::GpuYuvPlane planes[2];
            planes[0] = {nv12.data(), W, W, H};
            planes[1] = {nv12.data() + W * H, W, W / 2, H / 2};
            auto back = openshot::GpuYuv::Convert(openshot::GpuYuv::Layout::NV12,
                                                  openshot::GpuYuv::Matrix::BT601, false, planes, 2, W, H);
            std::vector<uint8_t> again(W * H * 4);
            int round_trip = 255;
            if (back && back->readback(SkPixmap(rgba_info, again.data(), W * 4))) {
                round_trip = 0;
                for (int i = 0; i < W * H * 4; ++i)
                    if (i % 4 != 3) round_trip = std::max(round_trip, std::abs(int(again[i]) - int(rgba[i])));
            }

            char detail[256];
            std::snprintf(detail, sizeof(detail),
                          "vs exact BT.601 %d (gate 1); RGBA->NV12->RGBA %d (gate 2, the 8-bit "
                          "ideal); swscale: luma %d, chroma FAST_BILINEAR %d, BICUBIC %d",
                          vs_exact, round_trip, luma, chroma_box, chroma_bicubic);
            checks.push_back({"gpu_encode_nv12", vs_exact <= 1 && round_trip <= 2, detail});
        });

    // Crop on the GPU (W29, Settings::GPU_CROP) against the QPainter path, on the same frame.
    //
    // The two rasterisers antialias the rounded corners and the fractional edges differently --
    // that is why the flag is off by default -- so the comparison is split: pixels within 2 px
    // of the crop's outline are reported, pixels further inside or outside are gated. There the
    // two must agree: the interior is the same bilinear copy, the outside is transparent.
    // The frame must also stay on the GPU: a crop that read it back would pass on pixels.
    addCustom("unit.gpu_crop", {"unit", "gpu"}, unitScene,
        [](Scene&, std::vector<Captured>&, std::vector<Check>& checks) {
            if (!openshot::GpuDevice::Instance().available()) {
                checks.push_back({"gpu_crop", true, "no GPU: the QPainter path runs (declines)"});
                return;
            }
            const int W = 320, H = 200;
            auto image = std::make_shared<QImage>(W, H, QImage::Format_RGBA8888_Premultiplied);
            for (int y = 0; y < H; ++y)
                for (int x = 0; x < W; ++x) {
                    uint8_t* p = image->scanLine(y) + x * 4;
                    p[0] = uint8_t(x * 255 / W); p[1] = uint8_t(y * 255 / H);
                    p[2] = uint8_t((x ^ y) & 255); p[3] = 255;
                }
            struct Case { double l, t, r, b, radius, sx, sy; const char* name; };
            const Case cases[] = {
                {0.0, 0.0, 0.0, 0.0, 0.3, 0.0, 0.0, "radius only"},
                {0.1, 0.05, 0.2, 0.1, 0.0, 0.0, 0.0, "fractional rect"},
                {0.13, 0.07, 0.11, 0.21, 0.5, 0.0, 0.0, "fractional + radius"},
                {0.1, 0.1, 0.1, 0.1, 0.2, 0.05, -0.03, "shifted"},
            };
            openshot::Settings* settings = openshot::Settings::Instance();
            const bool previous = settings->GPU_CROP;
            int worst_inside = 0, band_worst = 0;
            bool stayed_on_gpu = true, create_failed = false;
            for (const Case& c : cases) {
                const auto run = [&](bool on_gpu) {
                    settings->GPU_CROP = on_gpu;
                    openshot::Crop crop(openshot::Keyframe(c.l), openshot::Keyframe(c.t),
                                        openshot::Keyframe(c.r), openshot::Keyframe(c.b),
                                        openshot::Keyframe(c.radius));
                    crop.resize = false;
                    crop.x = openshot::Keyframe(c.sx);
                    crop.y = openshot::Keyframe(c.sy);
                    auto frame = std::make_shared<openshot::Frame>(1, W, H, "#000000");
                    auto gpu = openshot::GpuFrame::Create(W, H);
                    // A null here is a failed surface allocation, which is a result to report, not
                    // a crash (one full Vulkan run segfaulted on it, 2026-09-30).
                    if (!gpu) {
                        create_failed = true;
                        return std::make_shared<QImage>(*image);
                    }
                    gpu->upload(SkPixmap(SkImageInfo::Make(W, H, kRGBA_8888_SkColorType, kPremul_SkAlphaType),
                                         image->constBits(), image->bytesPerLine()));
                    frame->AttachGpuFrame(gpu);
                    crop.GetFrame(frame, 1);
                    if (on_gpu && !frame->IsGpuBacked()) stayed_on_gpu = false;
                    return std::make_shared<QImage>(frame->GetImage()->copy());
                };
                const auto cpu = run(false), gpu = run(true);
                // The outline, in pixels, as both paths compute it.
                const double pl = c.l * W, pt = c.t * H;
                const double pr = pl + (1 - c.l - c.r) * W, pb = pt + (1 - c.t - c.b) * H;
                const double r = std::clamp(c.radius, 0.0, 1.0) * std::min(pr - pl, pb - pt) * 0.5;
                const auto near_outline = [&](int x, int y) {
                    const double fx = x + 0.5, fy = y + 0.5;
                    const double cx = std::clamp(fx, pl + r, pr - r), cy = std::clamp(fy, pt + r, pb - r);
                    const double d = std::hypot(fx - cx, fy - cy) - r;          // outside the rounded rect
                    const double inside = std::min({fx - pl, pr - fx, fy - pt, pb - fy});
                    return std::abs(d) <= 2.0 || (d <= 0 && inside <= 2.0);
                };
                for (int y = 0; y < H; ++y)
                    for (int x = 0; x < W; ++x) {
                        const uint8_t* a = cpu->constScanLine(y) + x * 4;
                        const uint8_t* b = gpu->constScanLine(y) + x * 4;
                        int d = 0;
                        for (int k = 0; k < 4; ++k) d = std::max(d, std::abs(int(a[k]) - int(b[k])));
                        (near_outline(x, y) ? band_worst : worst_inside) =
                            std::max(near_outline(x, y) ? band_worst : worst_inside, d);
                    }
            }
            settings->GPU_CROP = previous;
            char detail[192];
            std::snprintf(detail, sizeof(detail),
                          "away from the outline: max delta %d (gate 2); within 2 px of it: %d "
                          "(rasteriser, not gated); stayed on the GPU: %s%s",
                          worst_inside, band_worst, stayed_on_gpu ? "yes" : "no",
                          create_failed ? "; GpuFrame::Create returned null" : "");
            checks.push_back({"gpu_crop", worst_inside <= 2 && stayed_on_gpu && !create_failed, detail});
        });

    // Per-export telemetry (W31): the counters move with the work, and the report carries the
    // GPU figures where there is an NVIDIA driver and says so where there is not.
    addCustom("unit.telemetry", {"unit"}, unitScene,
        [](Scene& s, std::vector<Captured>&, std::vector<Check>& checks) {
            openshot::ExportTelemetry telemetry;
            telemetry.Start();
            openshot::FFmpegReader reader(s.media("clip_a_640x360_30.mp4"));
            reader.Open();
            for (int i = 1; i <= 10; ++i) reader.GetFrame(i)->GetImage();
            reader.Close();
            std::this_thread::sleep_for(std::chrono::milliseconds(600));   // a couple of samples
            telemetry.SetFrames(10);
            const openshot::ExportTelemetry::Report r = telemetry.Stop();
            const unsigned long long decoded = r.counters[openshot::GpuCounters::DecodedOnCpu] +
                                               r.counters[openshot::GpuCounters::DecodedOnGpu] +
                                               r.counters[openshot::GpuCounters::DecodedOnDevice];
            const bool driver = openshot::ExportTelemetry::NvmlBuiltIn() &&
                                std::ifstream("/proc/driver/nvidia/version").good();
            const bool ok = decoded >= 10 && r.frames == 10 && r.seconds > 0.5 &&
                            (!driver || (r.nvml && r.samples >= 2));
            checks.push_back({"telemetry_report", ok, r.Summary()});
        });

    // A WebM with alpha keeps its alpha (2026-11-20). The alpha plane rides in Matroska's
    // BlockAdditional and only libvpx decodes it; FFmpeg's native vp8/vp9 decoders and NVDEC
    // return the colour alone, and a VP8 clip with alpha rendered opaque because only VP9 was
    // routed to libvpx. The clips are transparent on the left half and opaque on the right
    // (media/generate.sh); the remuxed one carries the tag as ALPHA_MODE, which is how a file
    // that went through ffmpeg -c copy arrives. Each is read with hardware decode off and on:
    // NVDEC has no alpha plane, so with it on an alpha stream must still go to libvpx. The
    // opaque VP8 clip must still be decoded by NVDEC wherever H.264 is (the override must not
    // catch it); on a machine with no NVDEC both decline and that is the supported answer.
    addCustom("unit.webm_alpha", {"unit"}, unitScene,
        [](Scene& s, std::vector<Captured>&, std::vector<Check>& checks) {
            openshot::Settings* settings = openshot::Settings::Instance();
            struct Restore {
                openshot::Settings* settings;
                int previous;
                ~Restore() { settings->HARDWARE_DECODER = previous; }
            } restore{settings, settings->HARDWARE_DECODER};

            // Reads `wanted` frames; returns whether NVDEC decoded them, and the widest alpha on
            // the left half and the narrowest on the right, 8 px clear of the cut each side.
            struct Result { bool hardware = false; int left_max = -1, right_min = 256; std::string error; };
            const auto read = [&](const std::string& file, int hardware) {
                settings->HARDWARE_DECODER = hardware;
                Result r;
                try {
                    openshot::FFmpegReader reader(s.media(file));
                    reader.DecodeAudio(false);
                    reader.Open();
                    for (int i = 1; i <= 8; ++i) {
                        const auto image = reader.GetFrame(i)->GetImage();
                        const int w = image->width(), h = image->height();
                        for (int y = 0; y < h; ++y) {
                            const uchar* row = image->constScanLine(y);
                            for (int x = 0; x < w; ++x) {
                                const int a = row[4 * x + 3];
                                if (x < w / 2 - 8) r.left_max = std::max(r.left_max, a);
                                else if (x >= w / 2 + 8) r.right_min = std::min(r.right_min, a);
                            }
                        }
                    }
                    r.hardware = reader.HardwareDecodeSuccessful();
                    reader.Close();
                } catch (const std::exception& e) {
                    r.error = std::string("threw: ") + e.what();
                }
                return r;
            };

            const char* alpha_clips[] = {"clip_vp8_alpha_320x180_30.webm",
                                         "clip_vp9_alpha_320x180_30.webm",
                                         "clip_vp8_alpha_remuxed_320x180_30.webm"};
            for (const char* file : alpha_clips) {
                for (int hardware : {0, 2}) {
                    const Result r = read(file, hardware);
                    const bool ok = r.error.empty() && r.left_max <= 8 && r.right_min >= 247 &&
                                    !r.hardware;
                    char detail[256];
                    std::snprintf(detail, sizeof(detail),
                                  "%s HARDWARE_DECODER=%d: left alpha max %d, right alpha min %d, "
                                  "NVDEC %s%s%s", file, hardware, r.left_max, r.right_min,
                                  r.hardware ? "used (alpha lost)" : "not used",
                                  r.error.empty() ? "" : "; ", r.error.c_str());
                    checks.push_back({std::string("webm_alpha(") + file + ", hw=" +
                                          std::to_string(hardware) + ")", ok, detail});
                }
            }

            // The opaque VP8 clip still goes to NVDEC wherever NVDEC decodes at all.
            const Result h264 = read("clip_a_640x360_30.mp4", 2);
            const Result vp8 = read("clip_vp8_640x360_30.webm", 2);
            const bool ok = h264.error.empty() && vp8.error.empty() && vp8.hardware == h264.hardware;
            char detail[192];
            std::snprintf(detail, sizeof(detail),
                          "opaque VP8 NVDEC %s, H.264 NVDEC %s%s%s", vp8.hardware ? "yes" : "no",
                          h264.hardware ? "yes" : "no", vp8.error.empty() ? "" : "; ",
                          vp8.error.c_str());
            checks.push_back({"webm_opaque_vp8_hardware_decode", ok, detail});
        });

    // A clip whose width is not a multiple of 8 must be converted out to its last column.
    //
    // swscale's x86 yuv->rgb converters (yuv420p, yuvj420p, yuva420p unscaled to RGBA) work in
    // 8-pixel blocks and, in a destination stride too tight for the rounded-up row, skip the last
    // width % 8 pixels of every row: widths with width % 16 of 2, 4 or 6 (these clips are 308).
    // The reader converted into a tight stride in a pooled buffer, so those columns kept an
    // earlier frame's pixels: a line of garbage down the right edge of a
    // 1236 px VP9-with-alpha overlay in export 6b119d5eccf31208ba305111 (2026-12-03). Both clips
    // here are opaque at their right edge, so an unwritten column shows as alpha below 255 (a
    // fresh buffer is zero). Software conversion only: that is the path with the converter.
    addCustom("unit.odd_width_edge", {"unit"}, unitScene,
        [](Scene& s, std::vector<Captured>&, std::vector<Check>& checks) {
            openshot::Settings* settings = openshot::Settings::Instance();
            struct Restore {
                openshot::Settings* settings;
                int hardware;
                bool gpu;
                ~Restore() { settings->HARDWARE_DECODER = hardware; settings->GPU_DECODE = gpu; }
            } restore{settings, settings->HARDWARE_DECODER, settings->GPU_DECODE};
            settings->HARDWARE_DECODER = 0;
            settings->GPU_DECODE = false;

            for (const char* file : {"clip_vp9_alpha_308x180_30.webm", "clip_h264_308x180_30.mp4"}) {
                int frames = 0, width = 0, edge_min = 256, bad_pixels = 0;
                std::string error;
                try {
                    openshot::FFmpegReader reader(s.media(file));
                    reader.DecodeAudio(false);
                    reader.Open();
                    for (int i = 1; i <= 8; ++i, ++frames) {
                        const auto image = reader.GetFrame(i)->GetImage();
                        const int w = image->width(), h = image->height();
                        width = w;
                        for (int y = 0; y < h; ++y) {
                            const uchar* row = image->constScanLine(y);
                            for (int x = w - 8; x < w; ++x) {
                                const int a = row[4 * x + 3];
                                edge_min = std::min(edge_min, a);
                                if (a < 247) ++bad_pixels;
                            }
                        }
                    }
                    reader.Close();
                } catch (const std::exception& e) {
                    error = std::string("threw: ") + e.what();
                }
                const bool ok = error.empty() && width == 308 && bad_pixels == 0;
                char detail[256];
                std::snprintf(detail, sizeof(detail),
                              "%d frames, width %d: last 8 columns min alpha %d, %d pixels below 247%s%s",
                              frames, width, edge_min, bad_pixels, error.empty() ? "" : "; ", error.c_str());
                checks.push_back({std::string("odd_width_edge(") + file + ")", ok, detail});
            }
        });

    // Hardware decode must not take the process with it.
    //
    // With HARDWARE_DECODER set, FFmpegReader used to throw on the first frame
    // (OutOfMemory: "Failed to initialize sws context", because swscale was configured from
    // pCodecCtx->pix_fmt, which is AV_PIX_FMT_CUDA once NVDEC is on) -- and then abort the whole
    // process, because Close() drains the decoder through the same call and ~FFmpegReader let the
    // throw escape a destructor. Both are fixed; this is the guard.
    //
    // It passes either way on purpose. On a machine with no NVDEC the reader falls back to
    // software and still decodes, which is the supported answer; what is being asserted is that
    // asking for hardware decode never throws and never aborts.
    addCustom("unit.hardware_decode", {"unit"}, unitScene,
        [](Scene& s, std::vector<Captured>&, std::vector<Check>& checks) {
            openshot::Settings* settings = openshot::Settings::Instance();
            // Restored on every way out, a throw past the catch below included: Settings is
            // process-wide, and a CUDA failure here once left every later scenario decoding with
            // NVDEC asked for -- 43 unrelated failures for one broken GPU (review NEW-8).
            struct Restore {
                openshot::Settings* settings;
                int previous;
                ~Restore() { settings->HARDWARE_DECODER = previous; }
            } restore{settings, settings->HARDWARE_DECODER};
            settings->HARDWARE_DECODER = 2;   // CUDA / NVDEC

            const int wanted = 8;
            int decoded = 0;
            std::string detail;
            bool threw = false;
            try {
                openshot::FFmpegReader reader(s.media("clip_a_640x360_30.mp4"));
                reader.Open();
                for (int i = 1; i <= wanted; ++i)
                    if (reader.GetFrame(i)) ++decoded;
                reader.Close();
            } catch (const std::exception& e) {
                threw = true;
                detail = std::string("threw: ") + e.what();
            } catch (...) {
                threw = true;
                detail = "threw a non-std exception";
            }
            const bool ok = !threw && decoded == wanted;
            if (!threw)
                detail = std::to_string(decoded) + " of " + std::to_string(wanted) +
                         " frames decoded with HARDWARE_DECODER=2";
            checks.push_back({"hardware_decode_no_throw", ok, detail});
        });

    // unit.gpu_grain gates Enhancement's grain on the GPU. It cannot be gated byte for byte: the
    // hash is float in the fragment and double in the C++, so the GPU grain is the same noise at a
    // different random phase (owner decision 2026-09-24; src/shaders/enhancement.sksl). What is
    // held instead is what the grain looks like -- its spread and mean against the CPU twin's on
    // the same frame -- that it has no spatial structure (float sin() at large arguments is where
    // a hash like this goes wrong), that alpha is untouched, and that the service's whole ADJUSTMENT
    // configuration (grain + clarity + blur-mix) ran as three shader passes with no readback.
    addCustom("unit.gpu_grain", {"unit", "gpu"}, unitScene,
        [](Scene&, std::vector<Captured>&, std::vector<Check>& checks) {
            constexpr int kW = 640, kH = 360;
            QImage src(kW, kH, QImage::Format_RGBA8888_Premultiplied);
            for (int y = 0; y < kH; ++y) {
                uchar* row = src.scanLine(y);
                for (int x = 0; x < kW; ++x) {
                    const int a = y < kH / 2 ? 255 : 160;          // an opaque and a translucent band
                    const int v = x * 255 / (kW - 1);               // shadows to highlights
                    row[x * 4 + 0] = static_cast<uchar>(v * a / 255);
                    row[x * 4 + 1] = static_cast<uchar>((255 - v) * a / 255 / 2);
                    row[x * 4 + 2] = static_cast<uchar>(128 * a / 255);
                    row[x * 4 + 3] = static_cast<uchar>(a);
                }
            }
            const auto run = [&](double noise, double clarity, double sharpness) {
                auto frame = std::make_shared<openshot::Frame>();
                frame->AddImage(std::make_shared<QImage>(src.copy()));
                openshot::Enhancement fx{openshot::Keyframe(noise), openshot::Keyframe(clarity),
                                         openshot::Keyframe(sharpness)};
                fx.GetFrame(frame, 1);
                return frame->GetImage()->copy();
            };
            struct Stats { double mean, sd, corr; };
            const auto stats = [&](const QImage& out) {
                std::vector<double> d(static_cast<std::size_t>(kW) * kH);
                double sum = 0, sum2 = 0; long n = 0;
                for (int y = 0; y < kH; ++y)
                    for (int x = 0; x < kW; ++x) {
                        double px = 0;
                        for (int c = 0; c < 3; ++c) {
                            const double v = double(out.scanLine(y)[x * 4 + c]) - double(src.scanLine(y)[x * 4 + c]);
                            sum += v; sum2 += v * v; n++; px += v;
                        }
                        d[static_cast<std::size_t>(y) * kW + x] = px / 3;
                    }
                const double mean = sum / n;
                double pm = 0; for (double v : d) pm += v; pm /= double(d.size());
                double num = 0, den = 0;
                for (int y = 0; y < kH; ++y)
                    for (int x = 0; x + 1 < kW; ++x) {
                        const double a = d[static_cast<std::size_t>(y) * kW + x] - pm;
                        const double b = d[static_cast<std::size_t>(y) * kW + x + 1] - pm;
                        num += a * b; den += a * a;
                    }
                return Stats{mean, std::sqrt(std::max(0.0, sum2 / n - mean * mean)), den > 0 ? num / den : 0};
            };
            const auto alphaKept = [&](const QImage& out) {
                for (int y = 0; y < kH; ++y)
                    for (int x = 0; x < kW; ++x)
                        if (out.scanLine(y)[x * 4 + 3] != src.scanLine(y)[x * 4 + 3]) return false;
                return true;
            };
            char buf[256];

            if (!openshot::GpuDevice::Instance().available()) {
                // The CPU path, which ships: it must still run and still be deterministic.
                openshot::GpuEffect::ResetCounters();
                const QImage a = run(0.67, 0.0, 0.0), b = run(0.67, 0.0, 0.0);
                const bool same = a == b;
                checks.push_back({"grain_on_cpu_deterministic",
                                  same && openshot::GpuEffect::GpuPasses() == 0 && alphaKept(a),
                                  same ? "no GPU: CPU grain, identical across runs" : "CPU grain differs between runs"});
                return;
            }

            // The service's configuration, on the GPU: three passes, no fallback.
            openshot::GpuEffect::ResetCounters();
            const QImage gpu_all = run(0.67, 0.68, -0.58);
            const long long passes = openshot::GpuEffect::GpuPasses();
            const long long fallbacks = openshot::GpuEffect::CpuFallbacks();
            std::snprintf(buf, sizeof buf, "gpu_passes=%lld cpu_fallbacks=%lld", passes, fallbacks);
            checks.push_back({"adjustment_ran_as_shaders", passes == 3 && fallbacks == 0, buf});

            const QImage gpu = run(0.67, 0.0, 0.0);
            const openshot::GpuDevice::Backend backend = openshot::GpuDevice::RequestedBackend();
            openshot::GpuDevice::SetBackend(openshot::GpuDevice::Backend::Off);
            const QImage cpu = run(0.67, 0.0, 0.0);
            openshot::GpuDevice::SetBackend(backend);

            const Stats sg = stats(gpu), sc = stats(cpu);
            const bool spread = std::abs(sg.sd / sc.sd - 1.0) <= 0.05 && std::abs(sg.mean - sc.mean) <= 0.5;
            std::snprintf(buf, sizeof buf, "sd gpu %.2f cpu %.2f, mean gpu %+.2f cpu %+.2f", sg.sd, sc.sd, sg.mean, sc.mean);
            checks.push_back({"grain_matches_cpu_statistically", spread, buf});
            std::snprintf(buf, sizeof buf, "neighbour correlation gpu %+.3f cpu %+.3f", sg.corr, sc.corr);
            checks.push_back({"grain_has_no_structure", std::abs(sg.corr) <= 0.1, buf});
            checks.push_back({"grain_keeps_alpha", alphaKept(gpu) && alphaKept(gpu_all),
                              alphaKept(gpu) && alphaKept(gpu_all) ? "alpha untouched" : "alpha changed"});
        });

    // unit.effect_plan guards the shared effect planner (image-processing-lib/src/Planner), which
    // the editor calls through the WASM (planEffect) and every GPU effect here calls natively. The
    // pixels it leads to are held by the effect goldens and openshot-gpu-effect-parity; this holds
    // what they cannot see: that every name resolves, that the JSON the editor parses is JSON, and
    // that the three short-circuits -- identity, clear, cpu -- are taken where the C++ takes them.
    addCustom("unit.effect_plan", {"unit"}, unitScene,
        [](Scene&, std::vector<Captured>&, std::vector<Check>& checks) {
            namespace fx = Podcastle::Effects;
            // Every parameter the planner reads, at a value that takes most effects off their
            // identity branch, so the JSON below carries uniforms, children and textures.
            const fx::EffectParams busy = {
                {"alpha", 0.5}, {"alphaX", 0.1}, {"alphaY", -0.1}, {"anchorX", 0.3}, {"anchorY", 0.6},
                {"angle", 20}, {"blueX", -0.05}, {"blueY", 0.05}, {"bottom", 0.1}, {"brightness", 0.2},
                {"circleRadius", 0.5}, {"contrast", 4}, {"diagonalRadius", 12}, {"dx", 0.2}, {"dy", -0.1},
                {"enabled", 1}, {"exposure", 1.5}, {"greenX", 0.02}, {"greenY", -0.02},
                {"highPercent", 60}, {"horizontalDisplacement", 0.1}, {"horizontalRadius", 10},
                {"isHorizontal", 1}, {"left", 0.1}, {"lowPercent", 40}, {"redX", 0.05}, {"redY", 0.0},
                {"right", 0.1}, {"rotationalRadius", 8}, {"shiftAmount", 0.3}, {"shiftPoint", 0.5},
                {"top", 0.1}, {"verticalDisplacement", 0.1}, {"verticalRadius", 6},
                {"zoomBlurRadius", 20}, {"zoomPercent", 130}};
            constexpr int kW = 320, kH = 180;

            std::string unresolved, malformed;
            std::size_t plans = 0;
            for (const std::string& name : fx::plannedEffects()) {
                for (const fx::EffectParams* params : {&busy, static_cast<const fx::EffectParams*>(nullptr)}) {
                    const fx::EffectPlan plan =
                        fx::planEffect(name, params ? *params : fx::EffectParams{}, kW, kH, kW, kH);
                    ++plans;
                    if (!plan.known || plan.steps.empty())
                        unresolved += " " + name;
                    // Strict: the editor runs JSON.parse, which forgives nothing jsoncpp's
                    // default reader would.
                    Json::CharReaderBuilder builder;
                    Json::CharReaderBuilder::strictMode(&builder.settings_);
                    std::unique_ptr<Json::CharReader> reader(builder.newCharReader());
                    const std::string text = plan.toJson();
                    Json::Value root;
                    std::string errors;
                    const bool parsed = reader->parse(text.data(), text.data() + text.size(), &root, &errors);
                    if (!parsed || root["effect"].asString() != name ||
                        root["steps"].size() != plan.steps.size() ||
                        root["textures"].size() != plan.textures.size())
                        malformed += " " + name + (params ? "(busy)" : "(defaults)");
                }
            }
            checks.push_back({"every_effect_resolves", unresolved.empty(),
                              unresolved.empty()
                                  ? std::to_string(fx::plannedEffects().size()) + " effects"
                                  : "unresolved:" + unresolved});
            checks.push_back({"json_well_formed", malformed.empty(),
                              malformed.empty() ? std::to_string(plans) + " plans parse strictly"
                                                : "malformed:" + malformed});

            // The short-circuits. Each is where the C++ twin returns early or hands off, and a plan
            // that missed one would draw a pass the export never drew.
            struct Expect { const char* label; const char* effect; fx::EffectParams params;
                            fx::PlanStep::Kind kind; };
            const Expect expects[] = {
                // Zoom-out is two GPU passes since 2026-09-24 (resample_linear + zoom_out_pad).
                {"ZOOM 80 -> gpu", "ZOOM", {{"zoomPercent", 80}, {"anchorX", 0.5}, {"anchorY", 0.5}},
                 fx::PlanStep::Kind::Gpu},
                {"ZOOM 99.9 -> gpu", "ZOOM", {{"zoomPercent", 99.9}}, fx::PlanStep::Kind::Gpu},
                {"ALPHA 0 -> clear", "ALPHA", {{"alpha", 0}}, fx::PlanStep::Kind::Clear},
                {"ALPHA -1 -> clear", "ALPHA", {{"alpha", -1}}, fx::PlanStep::Kind::Clear},
                {"BLUR zero radii -> identity", "BLUR",
                 {{"horizontalRadius", 0}, {"verticalRadius", 0}, {"diagonalRadius", 0},
                  {"zoomBlurRadius", 0}, {"rotationalRadius", 0}},
                 fx::PlanStep::Kind::Identity},
                {"BLUR no params -> identity", "BLUR", {}, fx::PlanStep::Kind::Identity},
                // and the other side of each, so a planner that always short-circuits fails too
                {"ZOOM 130 -> gpu", "ZOOM", {{"zoomPercent", 130}}, fx::PlanStep::Kind::Gpu},
                {"ALPHA 0.5 -> gpu", "ALPHA", {{"alpha", 0.5}}, fx::PlanStep::Kind::Gpu},
                {"BLUR 10 -> gpu", "BLUR", {{"horizontalRadius", 10}}, fx::PlanStep::Kind::Gpu},
            };
            std::string wrong;
            for (const Expect& e : expects) {
                const fx::EffectPlan plan = fx::planEffect(e.effect, e.params, kW, kH);
                if (plan.steps.size() != 1 || plan.steps.front().kind != e.kind)
                    wrong += std::string(wrong.empty() ? "" : "; ") + e.label;
            }
            // A cpu step names the C++ function the host must call. Zoom-out and the full-turn
            // rotation were the examples until they left the CPU (2026-09-24); a Gaussian wider
            // than gaussian.sksl's loop still is one. Authored radii stop at 10000 (image-processing-lib
            // 2026-12-17), which at this frame size fits the loop, so the example is at 4K.
            const fx::EffectPlan cpu = fx::planEffect("BLUR", {{"horizontalRadius", 10000}}, 3840, 2160);
            if (cpu.steps.size() != 1 || cpu.steps.front().kind != fx::PlanStep::Kind::Cpu ||
                cpu.steps.front().cpu.function != "applyBlurEffect")
                wrong += std::string(wrong.empty() ? "" : "; ") + "BLUR 10000 at 4K names '" +
                         (cpu.steps.empty() ? std::string() : cpu.steps.front().cpu.function) + "'";
            const fx::EffectPlan turn = fx::planEffect("BORDER_REFLECTED_ROTATION", {{"angle", 360}}, kW, kH);
            if (turn.steps.size() != 1 || turn.steps.front().kind != fx::PlanStep::Kind::Identity)
                wrong += std::string(wrong.empty() ? "" : "; ") + "BORDER_REFLECTED_ROTATION 360 is not identity";
            checks.push_back({"identity_clear_cpu", wrong.empty(),
                              wrong.empty() ? std::to_string(sizeof(expects) / sizeof(expects[0])) +
                                                  " cases as expected"
                                            : wrong});
        });

    addCustom("unit.color", {"unit"}, unitScene,
        [](Scene&, std::vector<Captured>&, std::vector<Check>& checks) {
            checkTable("named_colors", kNamedCases,
                       sizeof(kNamedCases) / sizeof(kNamedCases[0]), checks);
            checkTable("hex_rgb_and_malformed", kFormCases,
                       sizeof(kFormCases) / sizeof(kFormCases[0]), checks);

            // Named lookup is case-insensitive, as QColor's was.
            std::size_t case_failures = 0;
            for (const ColorCase& c : kNamedCases) {
                std::string upper(c.input);
                for (char& ch : upper) ch = static_cast<char>(toupper(static_cast<unsigned char>(ch)));
                const std::vector<int> got = openshot::Color(upper).GetColorRGBA(0);
                if (got[0] != c.r || got[1] != c.g || got[2] != c.b || got[3] != c.a) ++case_failures;
            }
            checks.push_back({"named_colors_uppercase", case_failures == 0,
                              case_failures == 0 ? "all match"
                                                 : std::to_string(case_failures) + " differ"});

            // GetColorHex is "#rrggbb", lowercase, alpha dropped -- exactly QColor::name().
            std::size_t hex_failures = 0;
            std::string first_hex_failure;
            for (int v = 0; v < 256; ++v) {
                openshot::Color c(static_cast<unsigned char>(v),
                                  static_cast<unsigned char>(255 - v),
                                  static_cast<unsigned char>((v * 7) % 256),
                                  static_cast<unsigned char>((v * 13) % 256));
                char want[8];
                std::snprintf(want, sizeof(want), "#%02x%02x%02x", v, 255 - v, (v * 7) % 256);
                const std::string got = c.GetColorHex(0);
                if (got != want && hex_failures++ == 0)
                    first_hex_failure = std::string("expected ") + want + " got " + got;
            }
            checks.push_back({"hex_round_trip", hex_failures == 0,
                              hex_failures == 0 ? "256 colours match"
                                                : first_hex_failure});

            // Parsing a colour and formatting it back must be a fixed point for "#rrggbb".
            std::size_t round_trip_failures = 0;
            for (const ColorCase& c : kNamedCases) {
                openshot::Color parsed{std::string(c.input)};
                const std::string hex = parsed.GetColorHex(0);
                const std::vector<int> again = openshot::Color(hex).GetColorRGBA(0);
                if (again[0] != c.r || again[1] != c.g || again[2] != c.b) ++round_trip_failures;
            }
            checks.push_back({"name_to_hex_to_rgb", round_trip_failures == 0,
                              round_trip_failures == 0 ? "all match"
                                                       : std::to_string(round_trip_failures) + " differ"});
        });

    // Text motion blur (doc/TEXT-MOTION-BLUR.md). A frame in which nothing moves must come out
    // byte-identical with the shutter on and off (the fast path: no samples at all), and a moving
    // frame must change. The slide is horizontal, so its streak must be wider than it is tall: the
    // blur is the motion's, not an isotropic one.
    addCustom("unit.text_motion_blur", {"unit", "text", "motion-blur"}, unitScene,
        [](Scene& s, std::vector<Captured>&, std::vector<Check>& checks) {
            using namespace openshot::text;
            TextClipData data;
            data.value = "Swift";
            data.style = recipes::baseStyle(s.font("NotoSans-Bold.ttf"));
            data.style.fontWeight = 700;
            data.transformation.size = 24.0;
            TextAnimations animations;
            animations.inAnimationId = "slide-in-box";
            animations.inAnimationDuration = 0.8;

            auto render = [&](const char* shutter, int64_t frame) {
                setenv("OPENSHOT_TEXT_SHUTTER", shutter, 1);
                openshot::TextClipReader reader(960, 540, data);
                reader.SetAnimations(animations, recipes::presets(), 30.0, 3.0);
                reader.Open();
                QImage image = reader.GetFrame(frame)->GetImage()->copy();
                reader.Close();
                return image;
            };
            const QImage stillOn = render("180", 60), stillOff = render("0", 60);
            const QImage movingOn = render("180", 4), movingOff = render("0", 4);
            unsetenv("OPENSHOT_TEXT_SHUTTER");

            checks.push_back({"still_identical", stillOn == stillOff,
                              stillOn == stillOff ? "frame 60 (at rest) byte-identical" : "frame 60 differs"});
            // Any difference at all, and the inked extent of both frames (alpha over 2 of 255; the
            // reader's frame is the text alone on transparent).
            long long diff = 0;
            const bool sameSize = movingOn.size() == movingOff.size();
            struct Box { int x0 = 1 << 30, x1 = -1, y0 = 1 << 30, y1 = -1; };
            auto inked = [](const QImage& im) {
                Box b;
                for (int y = 0; y < im.height(); ++y) {
                    const QRgb* row = reinterpret_cast<const QRgb*>(im.constScanLine(y));
                    for (int x = 0; x < im.width(); ++x) {
                        if (qAlpha(row[x]) > 2) { b.x0 = std::min(b.x0, x); b.x1 = std::max(b.x1, x); b.y0 = std::min(b.y0, y); b.y1 = std::max(b.y1, y); }
                    }
                }
                return b;
            };
            if (sameSize) {
                for (int y = 0; y < movingOn.height(); ++y) {
                    const uchar* a = movingOn.constScanLine(y);
                    const uchar* b = movingOff.constScanLine(y);
                    for (int x = 0; x < movingOn.width() * 4; ++x) diff += std::abs(int(a[x]) - int(b[x]));
                }
            }
            checks.push_back({"moving_blurred", sameSize && diff > 0,
                              "frame 4 (sliding): summed difference " + std::to_string(diff)});
            // A horizontal streak widens the ink, and leaves its height alone (an isotropic blur
            // would grow both).
            const Box on = inked(movingOn), off = inked(movingOff);
            const int grewX = (on.x1 - on.x0) - (off.x1 - off.x0);
            const int grewY = (on.y1 - on.y0) - (off.y1 - off.y0);
            checks.push_back({"streak_horizontal", on.x1 >= 0 && off.x1 >= 0 && grewX >= 8 && grewY <= 2,
                              "ink grew " + std::to_string(grewX) + " px wide, " + std::to_string(grewY) + " px tall"});
        });

    // A box-level in-animation that starts far zoomed in and blurred, at 4K. Hyper Zoom (the
    // editor's preset, verbatim) opens at sx = sy = 10 with blur 2.67 font sizes; on "Life" at
    // size 30 that asked for a blur of ~12,800 device pixels over a ~13,000 x 8,000 block. Each
    // frame then took ~20 s and gigabytes of host memory, and one export OOM-killed every prod
    // pod it reached (2026-10-22). The frames must render in bounded memory and time.
    addCustom("unit.text_box_zoom_blur_4k", {"unit", "text"}, unitScene,
        [](Scene& s, std::vector<Captured>&, std::vector<Check>& checks) {
            using namespace openshot::text;
            TextClipData data;
            data.value = "Life";
            data.style = recipes::baseStyle(s.font("NotoSans-Bold.ttf"));
            data.style.fontWeight = 700;
            data.style.color = "#F5C66B";
            data.style.strokeColor = "#000000";
            data.style.strokeWidthRatio = 0.04;
            data.style.shadowColor = "#000000";
            data.style.shadowBlurRatio = 0.05;
            data.style.shadowDistanceRatio = 0.1;
            data.style.shadowAngle = 40.0;
            data.transformation.size = 30.0;
            data.transformation.maxWidth = 8.0;

            TextAnimations animations;
            animations.inAnimationId = "hyper-zoom";
            animations.inAnimationDuration = 1.5;

            const double fps = 30.0;
            openshot::TextClipReader reader(3840, 2160, data);
            reader.SetAnimations(animations, recipes::presets(), fps, 5.0);
            reader.Open();

            auto rssMiB = [] {
                std::ifstream status("/proc/self/status");
                std::string line;
                while (std::getline(status, line))
                    if (line.rfind("VmRSS:", 0) == 0) return std::stol(line.substr(6)) / 1024;
                return 0L;
            };
            const auto allocFailures0 = openshot::GpuCounters::Get(openshot::GpuCounters::AllocationFailure);
            const long before = rssMiB();
            long peak = before;
            double slowest = 0.0;
            int64_t slowestFrame = 0;
            for (int64_t f = 1; f <= 46; ++f) {   // the whole 1.5 s in-animation at 30 fps
                const auto t0 = std::chrono::steady_clock::now();
                reader.GetFrame(f);
                const double sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
                if (sec > slowest) { slowest = sec; slowestFrame = f; }
                peak = std::max(peak, rssMiB());
            }
            reader.Close();

            const long growth = peak - before;
            // The visible bound at 4K: twice the project diagonal, 8,812 px -- inside a GPU texture.
            const int maxSide = static_cast<int>(std::ceil(2.0 * std::hypot(3840.0, 2160.0)));
            const auto allocFailures =
                openshot::GpuCounters::Get(openshot::GpuCounters::AllocationFailure) - allocFailures0;
            checks.push_back({"frame_size",
                              reader.FrameWidth() <= maxSide && reader.FrameHeight() <= maxSide && allocFailures == 0,
                              std::to_string(reader.FrameWidth()) + " x " + std::to_string(reader.FrameHeight()) +
                              " (limit " + std::to_string(maxSide) + "), GPU allocation failures " +
                              std::to_string(allocFailures)});
            checks.push_back({"host_memory", growth < 1024,
                              "peak RSS +" + std::to_string(growth) + " MiB over the in-animation (limit 1024)"});
            checks.push_back({"frame_time", slowest < 2.0,
                              "slowest frame " + std::to_string(slowest) + " s (frame " +
                              std::to_string(slowestFrame) + ", limit 2 s)"});
        });

    // --- Payload values that took a render worker down -------------------------------------
    // Each of these used to crash or hang the whole process, and with it every export sharing it.

    // A bezier handle of 1e30 or infinity: InterpolateBezierCurve looped for ever once its step
    // underflowed. Run on a detached thread so a regression fails the check instead of hanging.
    addCustom("unit.bezier_handles_bounded", {"unit"}, unitScene,
        [](Scene&, std::vector<Captured>&, std::vector<Check>& checks) {
            for (const double h : {1e30, -1e30, std::numeric_limits<double>::infinity(), 0.5}) {
                struct Result { std::atomic<bool> done{false}; double value = 0; };
                auto result = std::make_shared<Result>();
                std::thread([result, h] {
                    openshot::Keyframe k;
                    openshot::Point a(1, 0, openshot::BEZIER);
                    a.handle_right = openshot::Coordinate(h, 0);
                    openshot::Point b(100, 1, openshot::BEZIER);
                    b.handle_left = openshot::Coordinate(-h, 1);
                    k.AddPoint(a);
                    k.AddPoint(b);
                    result->value = k.GetValue(50);
                    result->done = true;
                }).detach();
                for (int i = 0; i < 200 && !result->done; ++i)
                    std::this_thread::sleep_for(std::chrono::milliseconds(50));
                const bool ok = result->done && std::isfinite(result->value) &&
                                result->value >= 0 && result->value <= 1;
                checks.push_back({"handle_" + std::to_string(h), ok,
                                  result->done ? "value " + std::to_string(result->value)
                                               : "GetValue did not return within 10 s"});
            }
        });

    // A subtitle word of punctuation: std::regex recursed once per character and overflowed the
    // stack. The linear trim has to give what the regex gave ('#' is stripped only at the end).
    addCustom("unit.subtitle_punctuation_trim", {"unit", "text"}, unitScene,
        [](Scene&, std::vector<Captured>&, std::vector<Check>& checks) {
            openshot::subtitle::SubtitleTextStyle style;
            openshot::subtitle::SubtitleContainerStyle container;
            container.punctuation = false;
            const std::vector<std::pair<std::string, std::string>> cases = {
                {"..hello!!", "hello"}, {"#tag.", "#tag"}, {"..#", ""}, {"#..", ""}, {"a.b", "a.b"},
                {"...", ""}, {"-x-", "x"}, {"`~^;:_/,x", "x"}, {"", ""}, {"a" + std::string(200000, '.'), "a"}};
            for (const auto& [in, expected] : cases) {
                const std::string out = openshot::subtitle::transformText(in, style, container);
                checks.push_back({"trim_" + in.substr(0, 12), out == expected,
                                  "\"" + out.substr(0, 20) + "\", expected \"" + expected + "\""});
            }
        });

    // Curved text with a long whitespace run: the newline-collapse regex overflowed the stack
    // in the TextClipReader constructor (and took seconds well before that).
    addCustom("unit.curved_text_long_whitespace", {"unit", "text"}, unitScene,
        [](Scene&, std::vector<Captured>&, std::vector<Check>& checks) {
            openshot::text::TextClipData d;
            d.value = "a" + std::string(200000, '\n') + " \t b";
            d.style.fontFamily = "DejaVu Sans";
            d.style.fontWeight = 400;
            d.style.color = "#FFFFFF";
            d.style.curveAngle = 0.0;
            d.transformation.size = 10;
            const auto started = std::chrono::steady_clock::now();
            bool ok = true;
            std::string message;
            try {
                openshot::TextClipReader r(1280, 720, d);
                r.Open();
                r.GetFrame(1);
            } catch (const std::exception& e) {
                ok = false;
                message = e.what();
            }
            const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
            checks.push_back({"renders", ok && seconds < 10,
                              message.empty() ? std::to_string(seconds) + " s" : message});
        });

    // A .cube LUT with a NaN or infinite domain: every index became INT_MIN and the lookup read
    // gigabytes before the table. Such a domain is ignored, so the LUT grades as with the default.
    addCustom("unit.lut_nonfinite_domain", {"unit"}, unitScene,
        [](Scene&, std::vector<Captured>&, std::vector<Check>& checks) {
            const auto dir = std::filesystem::temp_directory_path() / ("golden-lut-" + std::to_string(::getpid()));
            std::filesystem::create_directories(dir);
            const auto write = [&](const std::string& name, const std::string& header) {
                std::ofstream f(dir / name);
                f << "LUT_3D_SIZE 2\n" << header;
                for (int b = 0; b < 2; ++b)
                    for (int g = 0; g < 2; ++g)
                        for (int r = 0; r < 2; ++r)
                            f << (1 - r) << " " << g << " " << (0.5 * b) << "\n";
                return (dir / name).string();
            };
            const auto grade = [](const std::string& path) {
                auto frame = std::make_shared<openshot::Frame>(1, 64, 64, "#336699");
                frame->AddColor(64, 64, "#3366cc");
                openshot::ColorMap(path).GetFrame(frame, 1);
                return frame->GetImage()->copy();
            };
            const QImage reference = grade(write("plain.cube", ""));
            for (const auto& [name, header] : std::vector<std::pair<std::string, std::string>>{
                     {"nan.cube", "DOMAIN_MIN nan nan nan\nDOMAIN_MAX 1 1 1\n"},
                     {"inf.cube", "DOMAIN_MIN -inf -inf -inf\nDOMAIN_MAX inf inf inf\n"}}) {
                const QImage graded = grade(write(name, header));
                checks.push_back({name, graded == reference, graded == reference ? "" : "differs from the default domain"});
            }
            std::filesystem::remove_all(dir);
        });

    // An image upload whose bytes are SVG: QtSvg loaded the files its <image> elements named,
    // painting other exports' media into this one. SVG content is only opened from a .svg file
    // and only when self-contained; ordinary images and the service's own shapes still open.
    addCustom("unit.svg_uploads", {"unit"}, unitScene,
        [](Scene&, std::vector<Captured>&, std::vector<Check>& checks) {
            const auto dir = std::filesystem::temp_directory_path() / ("golden-svg-" + std::to_string(::getpid()));
            std::filesystem::create_directories(dir);
            QImage secret(8, 8, QImage::Format_RGBA8888);
            secret.fill(Qt::red);
            secret.save(QString::fromStdString((dir / "secret.png").string()));
            const auto write = [&](const std::string& name, const std::string& body) {
                std::ofstream(dir / name) << body;
                return (dir / name).string();
            };
            const std::string head = R"svg(<svg xmlns="http://www.w3.org/2000/svg" xmlns:xlink="http://www.w3.org/1999/xlink" width="8" height="8">)svg";
            const std::string leak = head + R"svg(<image xlink:href=")svg" + (dir / "secret.png").string() + R"svg(" width="8" height="8"/></svg>)svg";
            const auto opens = [](const std::string& path) {
                try {
                    openshot::QtImageReader r(path);
                    r.Open();
                    r.GetFrame(1);
                    return true;
                } catch (const std::exception&) {
                    return false;
                }
            };
            checks.push_back({"svg_bytes_named_png", !opens(write("upload.png", leak)), ""});
            checks.push_back({"svg_with_file_href", !opens(write("upload.svg", leak)), ""});
            checks.push_back({"svg_with_relative_href",
                              !opens(write("rel.svg", head + R"svg(<image href="secret.png" width="8" height="8"/></svg>)svg")), ""});
            checks.push_back({"svg_with_url_href",
                              !opens(write("url.svg", head + R"svg(<rect fill="url( 'other.svg#g' )" width="8" height="8"/></svg>)svg")), ""});
            checks.push_back({"self_contained_svg_opens",
                              opens(write("shape.svg", head + R"svg(<defs><linearGradient id="g"><stop offset="0" stop-color="#f00"/></linearGradient></defs><rect fill="url(#g)" width="8" height="8"/><path d="M0 0 L8 8" stroke="#000"/></svg>)svg")), ""});
            checks.push_back({"png_opens", opens((dir / "secret.png").string()), ""});
            std::filesystem::remove_all(dir);
        });
}
