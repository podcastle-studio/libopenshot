# Text motion blur — render contract

Status: implemented in libopenshot on `feature/text-motion-blur` (2026-12-02), based on
`feature/text-counters` (not yet merged to `develop`). The editor must implement the same rules
so the preview matches the export. Everything a renderer needs is in this file. The C++ code it
describes is named after each rule, for anyone who wants to check the details.

## What changed

Text animations used to have no motion blur. Presets faked it with the `blur` keyframe track: an
isotropic Gaussian that blurs in every direction, follows the keyframes and ignores the actual
motion. Now **every text animation is exposed through a virtual shutter**: a frame is the average
of the text drawn at several moments around the frame's own moment. Motion blur therefore follows
the real motion: a slide streaks along its path, a spinning letter blurs along its arc, a zoom
blurs radially, and anything that is not moving stays sharp.

- Always on. There is no switch in the payload, and the shutter angle is fixed (180°).
- The **`blur` track is unchanged**. It is a deliberate defocus (a soft-focus reveal such as
  "Ledger Focus") and is applied to every sample exactly as before. Presets that used `blur`
  only to fake motion (e.g. Hyper Zoom's opening blur) should be re-tuned by whoever owns them:
  with real motion blur on top, that blur now doubles up.
- Animation presets, timing, easing, staggering and every other property are unchanged.

## The rules

All times are clip-local seconds. `fps` is the timeline frame rate. Frame `f` (1-based) is at
`t = (f - 1) / fps`, the same clock the animation engine already uses.

### 1. Shutter

```
shutterAngle = 180                    // degrees, fixed
s            = shutterAngle / 360 / fps   // exposure length in seconds (half a frame)
open  = t - s/2
close = t + s/2
```

Every time below is clamped to `[0, textDuration]` (the clip's visible duration, as given to the
animation timeline). The exposure is **centred on the frame's moment**.

### 2. Does this frame move? How many samples?

Evaluate the animation (exactly as for an ordinary frame) at `open`, `t` and `close`. A moment
with no active preset is the resting text, with every property at its identity value.

`travel(a, b)` is the largest distance, in pixels of the surface the text is rendered into, that
anything moves between two of those moments:

- **The block** (box-level presets): the four corners of the block box under the block's
  animation matrix at `a` and at `b`. The block box is the content box plus the background
  padding on each side. The animation matrix is the one the renderer already draws with: pivot,
  `tx`/`ty`, rotation, skew, scale, 3D rotation and perspective
  (`animationMatrix` in `src/text/TextAnimationRenderer.cpp`). Take the largest corner
  displacement. A unit-level frame has no block transform, so its block term is 0.
- **Block edges**: `|Δclip{T,B,GT,GB}| × boxHeight`, `|Δclip{L,R}| × boxWidth`, and
  `|ΔletterSpacing| × fontSize × (clusters in the longest line)`.
- **Units** (char, word or line presets): for every unit, the four corners of its own box under
  that unit's animation matrix at `a` and at `b`. Iterate over all units, including those whose
  opacity is 0. A unit's box is the advance sum of its glyphs wide (a line unit counts its
  interior spaces) and `ascent + descent` of its line tall, centred on its pivot. Units are
  grouped and indexed exactly as the renderer groups them: slot index plus drawn ordinal.

```
travel = max(travel(open, t), travel(t, close), travel(open, close))
n      = motionBlurSamples(travel, 48)
```

`motionBlurSamples` is the counters' function from `draw.ts`, unchanged:

- 1 when `travel ≤ 0.4`;
- otherwise `wanted = clamp(ceil(travel / 2), 4, 48)`, rounded up to the next count the 4×4×4
  cascade can split (1, 2, 3, 4, 6, 8, 9, 12, 16, 18, 24, 27, 32, 36, 48, 64).

**`n == 1` means no motion blur**: draw the frame at `t` exactly as before. This holds for
resting text, fades, colour changes and blur-only changes. So a frame whose text does not move
is unchanged, pixel for pixel.

The sample count only controls quality. The *result* is defined by the shutter interval. A
smaller preview canvas measures less travel in its own pixels and may take fewer samples. It
converges to the same image: the average over the same half-frame of motion.

### 3. Sample times

```
t_i = clamp(t + ((i + 0.5) / n - 0.5) * s, 0, textDuration),   i = 0 … n-1
```

The samples are evenly spaced, centred in their slots, and equally weighted. This is
`shutterSampleTimes` in the counter engine.

### 4. Compositing

Each sample is the ordinary text frame at `t_i`, with every per-sample property evaluated at
`t_i`, `blur` included. Each sample is drawn **alone onto a transparent surface**. The average is
the arithmetic mean of the samples' **premultiplied** RGBA.

The text is split into the bands the renderer already uses for the glow's z-order:

| band | contains |
|---|---|
| `BelowGlow` | background box + drop shadow |
| `Glow` | the glow |
| `AboveGlow` | stroke + fill |
| `All` | everything, in z-order |

- **No glow:** `frame = mean_i( All(t_i) )`.
- **With a glow:** composite `mean_i( BelowGlow(t_i) )`, then `Glow(t)` drawn **once at the
  frame's own moment** (not averaged), then `mean_i( AboveGlow(t_i) )`, each over the last
  (source-over).

The glow is not sampled because it is already a soft light. Marching it N times would multiply
the cost of the most expensive pass in the text engine (the counters do the same).

The averaged frame then goes into the timeline exactly as an un-blurred text frame did, with the
same clip transform, opacity and blend mode.

### 5. What is not motion-blurred

- Style keyframes (keyframed tilt, glow parameters, colours, curve). They are evaluated at the
  frame's moment. A fast keyframed tilt therefore does not streak.
- Counter clips. Their digits already have their own shutter (`fx.shutter`). A text animation
  on a counter clip is drawn at the frame's moment.
- Subtitles.

## Implementation notes for the editor

- CanvasKit: one offscreen surface per band. Draw each sample into it cleared, add it into an
  accumulator, then draw the accumulator onto the frame. Accumulate in float (an F16 surface with
  `kPlus` at alpha `1/n`) or in integer sums (8-bit samples into 16-bit sums, divided with
  rounding once). Do not accumulate 8-bit at `1/n`: each term is quantised and the result bands.
- Box-level presets: the baked block texture is the same for every sample. Only the transform it
  is drawn under changes. Bake once per band and draw it n times.
- Evaluate everything in clip-local seconds. Do not round sample times to frames.

## Test material

The golden suite renders these scenarios, at 960×540 and 30 fps, with the presets defined in
`tests/golden/Recipes.cpp`:

| scenario | preset | what it shows |
|---|---|---|
| `text.motion_blur_slide_box` | `slide-in-box` (box, `tx` −2 → 0, ease-out, 0.8 s) + stroke, shadow, background | a straight horizontal streak, shadow and box included |
| `text.motion_blur_slide_glow` | same, with a glow | averaged bands, the glow drawn once |
| `text.motion_blur_spin_chars` | `spin-chars` (char, `rotate` −150 → 0, `ty` −0.5 → 0, 1.0 s) | per-letter arcs; settled letters stay sharp |
| `text.motion_blur_spin_chars_tilt` | same, with a static 3D tilt | the units are averaged flat, then tilted |
| `text.motion_blur_spin_curved` | same, on curved text | per-letter arcs on the curve |

Frames 3, 5, 8, 12 and 20 are committed under `tests/golden/expected/`. To render the
unblurred reference for a side-by-side comparison, run the suite with `OPENSHOT_TEXT_SHUTTER=0`
(see below).

## Library notes

- `OPENSHOT_TEXT_SHUTTER=<degrees>` overrides the angle, and `0` turns motion blur off. It exists
  for measurement and A/B renders only. The contract is 180°.
- Cost: see `doc/PERFORMANCE-BASELINE.md` ("Text motion blur"). Frames that do not move cost
  nothing extra.
- The accumulation covers the text clip's frame buffer. A buffer over 4096×4096 px (only an
  extreme zoom at 4K, such as Hyper Zoom's opening 10×) is drawn without motion blur.
