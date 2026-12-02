# Performance baseline and history

Measurements of the render pipeline taken with `openshot-bench` (`tests/bench`), repeated after
every optimisation step so the gain of each is visible against the same scenarios, resolutions and
machine. What each GPU path is and which switch turns it on: `doc/GPU-RENDERING.md`.

## How to reproduce

```bash
tests/bench/media/generate.sh                                   # once: large bench media (git-ignored)
cmake --build cmake-build-release --target openshot-bench
cmake-build-release/tests/bench/openshot-bench --label <name> --modes render,x264,nvenc \
    --json tests/bench/results/<name>.json --md /tmp/<name>.md   # ~30 min for the full matrix
cmake-build-release/tests/bench/openshot-bench compare tests/bench/results/baseline-cpu.json tests/bench/results/<name>.json
```

`--quick` (1080p only, 60 frames) takes about a minute and is enough to see whether a change moved
the needle; the full matrix is for the phase-end record. Commit the JSON under `tests/bench/results/`
and paste the Markdown into a new section below; keep the old sections.

What is measured per case (one scenario at one resolution in one mode, in its own process):

| Metric | Meaning |
|---|---|
| fps | frames per second over the whole case (150 frames = 5 s of output at 30 fps) |
| p50 / p95 ms | per-frame `Timeline::GetFrame` latency percentiles (render mode only) |
| cores | average CPU cores busy = (user + system CPU time) / wall time |
| RSS | peak resident memory of the process (GB) |

Modes: **render** = `Timeline::GetFrame` only, the pure compositing cost; **x264** = full export as the
service configures it (libx264, crf 18, preset medium, silent audio, pipeline mode); **nvenc** = same
export with `h264_nvenc` preset p4 (today: CPU frames uploaded to the GPU encoder).

Scenarios (`openshot-bench --list`):

| scenario | what it exercises |
|---|---|
| `single_video` | one 1080p video scaled to the canvas over a background image |
| `grid_2x2`, `grid_3x3` | 4 / 9 simultaneous 1080p decodes composited into a grid |
| `podcast_pip` | main video with light + colour filters + LUT, PiP with rounded crop + shadow, logo, lower-third text |
| `subtitles_words` | video + animated one-word-container subtitles for the whole duration |
| `text_static_4` | four static styled text clips (gradient + stroke + shadow, box, curved, plain) |
| `text_animated_glow_3` | three animated text clips with glow, 3D tilt and style keyframes (per-frame Skia) |
| `transitions_chain` | three videos, two overlapping transitions (zoom + blur + alpha; circle mask + additive overlay) |
| `blend_stack_5` | base video plus four layers with multiply / screen / overlay / soft-light |
| `heavy_effects` | blur, enhancement, colour + light filters, LUT, rounded crop, clip shadow and clip blur on one video |
| `chroma_key_green` | 1080p green-screen clip keyed (YCbCr) over a second video |
| `source_4k` | one 3840x2160 source scaled to the canvas (decode + pre-scale bound) |
| `everything` | two videos, chroma-keyed clip with LUT, animated glow text, subtitles, PiP with shadow |

Threads are the library defaults the service runs with (`FF_THREADS = OMP_THREADS = 16`); pass
`--threads N` to model a CPU-limited pod.

---

## 2026-09-10 · `baseline-cpu` · current state, before any optimisation

**Summary.** Real time (30 fps) is met at 1080p only by the simple scenarios: a single video, a 2x2
grid, static text and subtitles. Everything a real project contains at once (`everything`,
`podcast_pip`, `text_animated_glow_3`) is far below real time at 1080p and collapses at 4K. The
encoder is not the story: at 1080p `render` (no encoder at all) is only 20-40 % faster than the full
x264 export, and nvenc is no faster than x264 on the heavy scenarios because both wait on the same
CPU compositor.

**Where the time goes at 1080p** (render-only fps, so purely compositing):

| bottleneck | evidence |
|---|---|
| animated text (Skia CPU raster, per frame) | `text_animated_glow_3` 1.4 fps, p95 952 ms/frame, and only 1.0 core busy - single-threaded |
| several composited layers | `grid_3x3` 23 fps vs `single_video` 117 fps; `blend_stack_5` 19 fps |
| per-pixel effects | `heavy_effects` 11.5 fps, `chroma_key_green` 12.9 fps |
| everything together | `everything` 1.8 fps, p95 602 ms |

**Scaling with resolution.** From 1080p to 4K, fps drops 4-6x on scenarios dominated by the
compositor and only 2.4x on `source_4k` (decode-bound, where the source resolution does not change).
Memory grows with the square of the canvas: `text_animated_glow_3` peaks at 9.6 GB at 4K and
`everything` at 7.0 GB, both driven by offscreen Skia surfaces plus the per-clip project-size RGBA
buffers.

**CPU usage is low where it matters.** The heavy scenarios use 1.1-1.2 cores because
`Timeline::GetFrame` is serialised behind one mutex and the text engine is single-threaded; the
20-thread machine is idle while a 4K glow-text frame takes 3.5 seconds. Only x264 itself (up to 8
cores on `heavy_effects`) and a few OpenMP effect loops use the machine.

**Caveats.** Laptop with frequency scaling, no pinned governor, single run per case; treat
differences below ~5 % as noise. Scenarios ran in a fixed order over 89 minutes, so late scenarios
saw a warmer CPU. nvenc here still uploads CPU-rendered frames, so it measures the current
(non-GPU-resident) path.

### Render only (Timeline::GetFrame, no encoder)

fps, with the p95 per-frame time in ms for render mode. CPU = average cores busy; RSS = peak resident memory of the process.

| scenario | 540p | 720p | 1080p | 1440p | 2160p |
|---|---:|---:|---:|---:|---:|
| `single_video` | **232.3** (p95 6.3) | **159.4** (p95 8.1) | **116.7** (p95 10.9) | **47.7** (p95 22.6) | **23.9** (p95 47.6) |
| `grid_2x2` | **70.6** (p95 21.3) | **48.6** (p95 30.2) | **40.8** (p95 28.8) | **20.6** (p95 58.7) | **12.8** (p95 87.0) |
| `grid_3x3` | **39.1** (p95 41.8) | **24.7** (p95 67.1) | **23.3** (p95 53.8) | **14.7** (p95 87.8) | **7.5** (p95 152.9) |
| `podcast_pip` | **56.1** (p95 22.6) | **39.1** (p95 30.8) | **22.9** (p95 48.4) | **17.3** (p95 65.3) | **10.3** (p95 109.0) |
| `subtitles_words` | **214.4** (p95 6.3) | **146.3** (p95 9.0) | **56.3** (p95 25.0) | **34.6** (p95 34.1) | **23.7** (p95 49.9) |
| `text_static_4` | **172.8** (p95 7.5) | **110.5** (p95 11.1) | **59.2** (p95 20.0) | **27.4** (p95 39.7) | **11.8** (p95 100.1) |
| `text_animated_glow_3` | **5.1** (p95 262.3) | **2.9** (p95 486.4) | **1.4** (p95 952.2) | **0.8** (p95 1749.1) | **0.4** (p95 3504.4) |
| `transitions_chain` | **52.8** (p95 85.3) | **41.3** (p95 97.9) | **27.4** (p95 112.1) | **21.2** (p95 121.7) | **13.3** (p95 159.5) |
| `blend_stack_5` | **26.9** (p95 59.8) | **27.7** (p95 52.0) | **19.1** (p95 61.2) | **10.8** (p95 102.4) | **3.9** (p95 442.5) |
| `heavy_effects` | **16.9** (p95 73.5) | **23.3** (p95 48.9) | **11.5** (p95 97.1) | **5.8** (p95 251.9) | **6.5** (p95 170.9) |
| `chroma_key_green` | **27.6** (p95 47.5) | **18.4** (p95 70.8) | **12.9** (p95 81.2) | **10.2** (p95 101.4) | **7.3** (p95 142.0) |
| `source_4k` | **110.9** (p95 13.5) | **93.5** (p95 14.8) | **60.9** (p95 22.3) | **38.0** (p95 35.7) | **25.6** (p95 48.7) |
| `everything` | **7.3** (p95 150.6) | **3.9** (p95 272.9) | **1.8** (p95 601.9) | **1.2** (p95 950.2) | **0.7** (p95 1536.5) |

CPU cores busy / peak RSS (GB):

| scenario | 540p | 720p | 1080p | 1440p | 2160p |
|---|---:|---:|---:|---:|---:|
| `single_video` | 2.3 / 0.49 | 1.9 / 0.49 | 1.6 / 0.51 | 1.3 / 0.53 | 1.1 / 0.55 |
| `grid_2x2` | 2.0 / 0.92 | 1.7 / 0.92 | 1.5 / 0.96 | 1.3 / 1.00 | 1.2 / 1.00 |
| `grid_3x3` | 2.1 / 1.66 | 1.7 / 1.64 | 1.6 / 1.70 | 1.4 / 1.75 | 1.2 / 1.76 |
| `podcast_pip` | 3.7 / 0.66 | 4.0 / 0.64 | 4.5 / 0.68 | 3.6 / 0.72 | 2.5 / 0.71 |
| `subtitles_words` | 2.1 / 0.49 | 1.8 / 0.49 | 1.4 / 0.52 | 1.2 / 0.55 | 1.1 / 0.57 |
| `text_static_4` | 1.6 / 0.50 | 1.4 / 0.50 | 1.2 / 0.53 | 1.1 / 0.59 | 1.0 / 0.62 |
| `text_animated_glow_3` | 1.0 / 0.56 | 1.0 / 0.92 | 1.0 / 1.95 | 1.0 / 3.40 | 1.0 / 7.43 |
| `transitions_chain` | 2.4 / 1.09 | 2.4 / 1.10 | 2.2 / 1.11 | 1.9 / 1.06 | 1.6 / 1.03 |
| `blend_stack_5` | 3.0 / 1.07 | 3.4 / 1.06 | 4.2 / 1.10 | 4.1 / 1.17 | 4.0 / 1.14 |
| `heavy_effects` | 6.3 / 0.57 | 7.7 / 0.58 | 8.2 / 0.63 | 6.1 / 0.61 | 5.0 / 0.60 |
| `chroma_key_green` | 1.2 / 0.64 | 1.2 / 0.62 | 1.1 / 0.67 | 1.1 / 0.68 | 1.0 / 0.68 |
| `source_4k` | 3.0 / 0.90 | 2.6 / 0.90 | 2.1 / 1.00 | 1.7 / 1.13 | 1.5 / 1.43 |
| `everything` | 1.2 / 1.03 | 1.1 / 1.16 | 1.1 / 1.78 | 1.0 / 2.75 | 1.0 / 4.91 |

### Export with libx264 (service configuration)

fps, with the p95 per-frame time in ms for render mode. CPU = average cores busy; RSS = peak resident memory of the process.

| scenario | 540p | 720p | 1080p | 1440p | 2160p |
|---|---:|---:|---:|---:|---:|
| `single_video` | **178.1** | **118.9** | **81.0** | **33.5** | **17.7** |
| `grid_2x2` | **66.4** | **45.4** | **32.2** | **19.6** | **8.3** |
| `grid_3x3` | **35.6** | **23.2** | **20.5** | **13.5** | **6.9** |
| `podcast_pip` | **53.7** | **32.9** | **19.9** | **15.2** | **9.2** |
| `subtitles_words` | **164.6** | **103.9** | **31.2** | **24.7** | **18.4** |
| `text_static_4` | **131.4** | **82.2** | **48.4** | **22.5** | **10.8** |
| `text_animated_glow_3` | **5.1** | **2.9** | **1.4** | **0.8** | **0.3** |
| `transitions_chain` | **38.3** | **36.5** | **23.5** | **18.3** | **10.6** |
| `blend_stack_5` | **17.6** | **24.5** | **16.2** | **9.7** | **4.8** |
| `heavy_effects` | **16.5** | **21.9** | **10.7** | **9.0** | **5.9** |
| `chroma_key_green` | **25.3** | **23.0** | **11.9** | **9.2** | **6.8** |
| `source_4k` | **97.1** | **72.2** | **47.5** | **30.1** | **19.3** |
| `everything` | **7.3** | **3.9** | **1.8** | **1.1** | **0.7** |

CPU cores busy / peak RSS (GB):

| scenario | 540p | 720p | 1080p | 1440p | 2160p |
|---|---:|---:|---:|---:|---:|
| `single_video` | 4.5 / 0.65 | 4.4 / 0.77 | 5.6 / 1.12 | 3.8 / 1.58 | 4.0 / 2.72 |
| `grid_2x2` | 2.7 / 1.08 | 2.5 / 1.21 | 2.8 / 1.59 | 2.6 / 2.04 | 2.6 / 3.17 |
| `grid_3x3` | 2.5 / 1.81 | 2.2 / 1.93 | 2.5 / 2.34 | 2.3 / 2.77 | 2.2 / 3.89 |
| `podcast_pip` | 4.2 / 0.83 | 4.2 / 0.97 | 4.6 / 1.31 | 4.0 / 1.78 | 3.3 / 2.89 |
| `subtitles_words` | 4.2 / 0.67 | 4.0 / 0.77 | 4.5 / 1.13 | 3.4 / 1.60 | 3.8 / 2.76 |
| `text_static_4` | 3.1 / 0.67 | 3.0 / 0.78 | 3.1 / 1.14 | 2.6 / 1.65 | 2.5 / 2.83 |
| `text_animated_glow_3` | 1.1 / 0.73 | 1.1 / 1.28 | 1.1 / 2.60 | 1.1 / 4.57 | 1.1 / 9.57 |
| `transitions_chain` | 3.1 / 1.29 | 3.3 / 1.38 | 3.5 / 1.72 | 3.6 / 2.15 | 3.7 / 3.23 |
| `blend_stack_5` | 3.5 / 1.24 | 3.8 / 1.35 | 4.8 / 1.72 | 4.8 / 2.20 | 5.1 / 3.34 |
| `heavy_effects` | 6.4 / 0.74 | 7.6 / 0.88 | 8.1 / 1.26 | 7.0 / 1.68 | 5.2 / 2.80 |
| `chroma_key_green` | 1.7 / 0.82 | 1.6 / 0.90 | 1.5 / 1.26 | 1.7 / 1.77 | 1.9 / 2.86 |
| `source_4k` | 4.2 / 1.05 | 4.0 / 1.17 | 4.0 / 1.54 | 3.9 / 2.00 | 4.7 / 3.29 |
| `everything` | 1.3 / 1.20 | 1.2 / 1.47 | 1.2 / 2.40 | 1.1 / 3.76 | 1.1 / 6.97 |

### Export with h264_nvenc

fps, with the p95 per-frame time in ms for render mode. CPU = average cores busy; RSS = peak resident memory of the process.

| scenario | 540p | 720p | 1080p | 1440p | 2160p |
|---|---:|---:|---:|---:|---:|
| `single_video` | **117.7** | **98.9** | **75.0** | **37.4** | **19.3** |
| `grid_2x2` | **58.5** | **42.6** | **31.4** | **19.3** | **10.9** |
| `grid_3x3` | **34.8** | **23.0** | **20.7** | **13.3** | **6.9** |
| `podcast_pip` | **48.9** | **33.2** | **20.6** | **15.4** | **9.2** |
| `subtitles_words` | **118.9** | **99.1** | **34.7** | **37.4** | **19.3** |
| `text_static_4` | **119.6** | **74.2** | **46.0** | **21.4** | **11.1** |
| `text_animated_glow_3` | **5.1** | **2.9** | **1.3** | **0.7** | **0.3** |
| `transitions_chain` | **39.3** | **35.1** | **24.0** | **18.7** | **11.7** |
| `blend_stack_5` | **29.3** | **24.9** | **17.1** | **10.2** | **4.5** |
| `heavy_effects` | **23.7** | **20.6** | **10.5** | **8.9** | **5.0** |
| `chroma_key_green` | **25.7** | **22.2** | **12.0** | **9.5** | **6.8** |
| `source_4k` | **72.7** | **66.1** | **46.0** | **29.9** | **20.6** |
| `everything` | **7.2** | **3.8** | **1.8** | **1.1** | **0.7** |

CPU cores busy / peak RSS (GB):

| scenario | 540p | 720p | 1080p | 1440p | 2160p |
|---|---:|---:|---:|---:|---:|
| `single_video` | 1.6 / 0.66 | 1.7 / 0.69 | 1.7 / 0.83 | 1.4 / 1.02 | 1.4 / 1.52 |
| `grid_2x2` | 1.8 / 1.08 | 1.6 / 1.13 | 1.6 / 1.29 | 1.4 / 1.49 | 1.3 / 1.96 |
| `grid_3x3` | 2.0 / 1.81 | 1.7 / 1.85 | 1.6 / 2.04 | 1.4 / 2.25 | 1.3 / 2.72 |
| `podcast_pip` | 3.4 / 0.83 | 3.5 / 0.86 | 4.2 / 1.02 | 3.4 / 1.21 | 2.5 / 1.68 |
| `subtitles_words` | 1.6 / 0.66 | 1.7 / 0.70 | 1.5 / 0.87 | 1.4 / 1.06 | 1.4 / 1.53 |
| `text_static_4` | 1.5 / 0.67 | 1.4 / 0.71 | 1.3 / 0.85 | 1.2 / 1.07 | 1.2 / 1.60 |
| `text_animated_glow_3` | 1.0 / 0.73 | 1.0 / 1.13 | 1.0 / 2.28 | 1.0 / 3.88 | 1.0 / 8.39 |
| `transitions_chain` | 2.2 / 1.26 | 2.2 / 1.29 | 2.1 / 1.44 | 1.9 / 1.54 | 1.7 / 1.99 |
| `blend_stack_5` | 3.0 / 1.23 | 3.2 / 1.28 | 3.9 / 1.44 | 4.0 / 1.66 | 4.1 / 2.10 |
| `heavy_effects` | 6.1 / 0.74 | 7.0 / 0.79 | 7.8 / 0.95 | 6.7 / 1.10 | 4.6 / 1.56 |
| `chroma_key_green` | 1.3 / 0.80 | 1.2 / 0.85 | 1.1 / 0.99 | 1.1 / 1.19 | 1.1 / 1.65 |
| `source_4k` | 2.3 / 1.06 | 2.3 / 1.10 | 2.0 / 1.25 | 1.8 / 1.43 | 1.7 / 2.02 |
| `everything` | 1.2 / 1.20 | 1.1 / 1.36 | 1.1 / 2.11 | 1.1 / 3.22 | 1.0 / 5.91 |
### Concurrency: what N simultaneous exports cost

Measured with `--parallel N` (N identical processes started together; fps is per process, agg is all
processes together; cores and RSS are summed across processes). 1080p, same machine, 20 hardware threads.

| scenario | mode | N=1 fps | N=2 fps/proc (agg) | N=4 fps/proc (agg) | N=4 cores | N=4 RSS |
|---|---|---:|---:|---:|---:|---:|
| `single_video` | render | 100.4 | 83.6 (165) | 60.0 (236) | 5.5 | 2.0 GB |
| `single_video` | x264 | 69.9 | 48.9 (96) | 32.1 (127) | 13.8 | 4.5 GB |
| `single_video` | nvenc | 49.7 | 41.8 (83) | 24.2 (95) | 3.8 | 3.3 GB |
| `podcast_pip` | render | 20.1 | 15.8 (32) | 11.4 (45) | 10.4 | 2.7 GB |
| `podcast_pip` | x264 | 18.2 | 14.2 (28) | 9.8 (39) | 11.4 | 5.2 GB |
| `everything` | x264 | 1.6 | 1.5 (3.1) | – | – | – |

Reading this:

- **Aggregate throughput keeps rising but sub-linearly.** Four `single_video` x264 exports deliver
  1.8x the frames of one, not 4x; each individual export runs at 46 % of its solo speed. For
  `podcast_pip` the aggregate gain from N=1 to N=4 is 2.1x.
- **Per-export latency degrades immediately.** Even N=2 costs 17-30 % of per-process fps. If a
  customer-visible deadline matters, fewer concurrent exports with more threads each is better;
  if total throughput matters, more processes win.
- **`everything` barely contends** (1.6 to 1.5 fps at N=2) because it is single-threaded and
  latency-bound, not resource-bound. Those exports scale almost linearly in aggregate, and they are
  exactly the ones the GPU work will speed up.
- **Memory is the hard limit.** Four 1080p x264 exports need 4.5 GB, four 4K `everything` exports
  would need ~28 GB. Size pods by the heaviest payload, not the average.
- **nvenc uses a quarter of the CPU** of x264 at N=4 (3.8 vs 13.8 cores) for similar aggregate fps,
  so it is the better choice under contention even before the frames stay GPU-resident.


## 2026-09-15 · end of phase 2 · CPU vs GPU text rendering, on the discrete card

The first measurement of the finished phase-2 work on the **NVIDIA RTX A2000 8GB** rather than the
Intel Iris Xe iGPU every earlier phase-2 number was taken on. Same machine, same binary, interleaved
runs, `render` mode (no encoder). **"CPU" here is the GPU-capable build with `OPENSHOT_GPU=off`**,
not the CPU-Skia build — so the only variable is the switch. 150 frames is the window the text
scenarios are actually animated over, and the one the baseline above uses.

Raw results: `tests/bench/results/phase2-gpu-vs-cpu/`. (Dated run files at the top level of
`results/` are gitignored; this set is committed because the table above is read against it.)

| scenario | res | frames | CPU (`off`) | GPU (`vulkan`) | speed-up |
|---|---|---:|---:|---:|---:|
| `text_animated_glow_3` | 1080p | 150 | 4.3 / 4.2 fps | **51.7 / 52.9 fps** | **12.3×** |
| `text_animated_glow_3` | 2160p | 150 | 1.3 fps | **11.4 fps** | **9.1×** |
| `everything` | 1080p | 150 | 5.4 fps | **8.8 fps** | 1.6× |
| `subtitles_words` | 1080p | 150 | 109.2 fps | 112.9 fps | 1.03× |
| `text_static_4` | 1080p | 150 | 64.5 / 61.8 fps | 61.1 / 60.8 fps | 0.96× |
| `text_static_4` | 2160p | 150 | 13.1 fps | 12.5 fps | 0.96× |
| `text_static_4` | 1080p | 600 | 148.4 / 142.5 / 146.3 fps | 139.1 / 139.4 / 138.6 fps | 0.95× |

Per frame, the scenario the GPU exists for: **234.6 ms → 19.3 ms** at 1080p, **795.2 ms → 87.5 ms**
at 2160p. RSS rises modestly with the GPU on (0.41 → 0.56 GB at 1080p, 1.04 → 1.20 GB for
`everything`).

Reading this:

- **Animated glow text is the whole story**, as the profile said it would be: 12.3× at 1080p and
  9.1× at 4K. `everything` gains 1.6× because only part of its frame is text.
- **The A2000 is roughly twice the iGPU** on this work — 52 fps against the 26.7 recorded on
  2026-09-14 — so the earlier phase-2 numbers understate the production case.
- **Static text is ~5 % *slower* on the GPU**, consistently: three interleaved 600-frame pairs gave
  145.7 fps mean off against 139.0 on Vulkan, with non-overlapping ranges. This is not noise and it
  is not a regression to fix — static text is served from the resting-frame cache, so there is
  almost no per-frame Skia work for the GPU to take over, and what is left is the fixed cost of
  going through a GPU surface. It is a reason `OPENSHOT_GPU` is a per-deployment switch rather than
  a default.
- **Subtitles are unchanged**, by design — the Timeline still hands them a raster canvas (step 2.7).
- **lavapipe is 3× faster than raster for glow text**, not slower: 12.96 fps against 4.39 at 1080p.
  Skia's raster backend runs the glow SkSL through its CPU interpreter, while lavapipe JIT-compiles
  it with LLVM across all cores. The practical consequence is that a GPU deployment that loses the
  `graphics` driver capability — and so silently gets llvmpipe instead of the NVIDIA ICD — degrades
  to something still well ahead of raster. It uses many cores to do it, so it is not a good choice
  under parallel exports.

## 2026-09-18 — W17's `subtitles_words` gate, on mains power

W17 (subtitles and text compositing on the Timeline's own GPU canvas) landed on 2026-09-17 with its
correctness gate met but its fps number owed: the measurement window was on battery, which caps this
laptop to roughly a third of its AC speed. Re-measured on AC, at HEAD, GPU Skia, 1080p `render`, the
standard 150-frame window. Gate: `subtitles_words` ≥ 120 fps.

| arm | runs (fps, 150 frames) | median |
|---|---|---:|
| `OPENSHOT_GPU=vulkan` | 98.2, 102.8, 112.5, 114.7, 115.1, 117.5, 120.1, 120.8, 120.9, 120.9, 122.5, 123.2 | **118.8** |
| `OPENSHOT_GPU=off` | 77.9, 93.2, 96.5, 97.6, 98.6, 98.8, 99.5, 99.7 | 98.0 |

Six of the Vulkan runs were interleaved pair-wise against the `off` arm, so drift is controlled for.
**The gate is cleared in the better half of the runs and misses by ~1 % at the median.** The spread
is the machine: the host was running a browser and two IDEs (load average 1.2–2.7), and the `off`
arm — where nothing changed — is just as noisy. A clean single number wants an idle machine.

**The 150-frame window charges a fixed warm-up, and it is not GPU-specific.** Repeating at 300
frames gives 147.3–164.4 fps on Vulkan and 128.9–131.1 with the GPU off. Solving the two windows for
a fixed cost plus a steady rate:

| arm | fixed cost | steady-state rate |
|---|---:|---:|
| `vulkan` | ~0.60 s | **~227 fps** |
| `off` | ~0.77 s | ~195 fps |

That is first-frame decode, font loading and cache fill, present on both paths. A real export runs
thousands of frames and sees the steady-state rate, so **the 150-frame fps understates every
scenario in this document** — by about 90 % for `subtitles_words`. The steady-state GPU win is 16 %,
against the 22 % the 150-frame window suggests.

Worth remembering when reading any gate: the numbers are a 150-frame window on
a laptop, and they are conservative for throughput and noisy on a loaded host.

## 2026-09-18 — W09: the NVENC rate-control comparison, on mains power

The VMAF comparison W09 asks for, and which had never been run. Machine on AC, RTX A2000, local
FFmpeg 6.1 with `libvmaf` (default model, luma only).

**Method.** `openshot-bench` gained a `lossless` mode: the same scenario written through
`FFmpegWriter` with `preset ultrafast` and `x264-params qp=0`, which is mathematically lossless in
the 4:2:0 YUV the writer converts to. Every encode is scored against that one reference, so x264 and
NVENC are measured against the same pixels rather than against each other. 1080p, 300 frames.

```bash
cmake-build-release/tests/bench/openshot-bench --case podcast_pip:1920x1080:lossless --frames 300 --out REF
cmake-build-release/tests/bench/openshot-bench --case podcast_pip:1920x1080:x264     --frames 300 --out X
cmake-build-release/tests/bench/openshot-bench --case podcast_pip:1920x1080:nvenc    --frames 300 --out N
ffmpeg -i N/....mp4 -i REF/....mp4 -lavfi "[0:v]setpts=PTS-STARTPTS,setparams=range=tv:color_primaries=bt709:color_trc=bt709:colorspace=bt709[m];[1:v]setpts=PTS-STARTPTS,setparams=range=tv:color_primaries=bt709:color_trc=bt709:colorspace=bt709[r];[m][r]libvmaf=n_threads=8" -f null -
```

Both inputs need the `setparams` normalisation or libvmaf warns about mismatched colour range and
compares two differently-scaled signals.

### The gate, on `podcast_pip`

| configuration | file size | vs x264 | VMAF | vs x264 |
|---|---:|---:|---:|---:|
| `libx264 crf 18 preset medium` (the software path) | 2 829 858 | — | 98.230 | — |
| `h264_nvenc` **before W09** (`rc vbr, cq 19, p5, hq`) | 6 009 275 | **+112 %** | 98.391 | +0.16 |
| `h264_nvenc` **after W09** (`crf 18` → `cq 28`) | 2 877 320 | **+1.7 %** | 98.018 | **−0.21** |

Gate: VMAF ≥ x264 − 2 points, size within ±20 %, `single_video` nvenc fps not regressed. **Met**
(−0.21 points, +1.7 %, 122.4 → 122.3 fps — the same number twice, within noise).

The starting `cq 19` was not a small miss. It was spending **2.1× the bits for 0.16 VMAF points**,
which is off the useful end of the rate-distortion curve entirely.

### The crf → cq calibration, and why +10

Size-matched sweeps against the lossless reference, `preset p5, tune hq, spatial-aq 1`, no B-frames
(which is what the writer produces unless a caller asks for `allow_b_frames`):

| x264 `crf` | x264 size / VMAF | NVENC `cq` at the same size | NVENC size / VMAF | offset |
|---:|---|---:|---|---:|
| 18 | 2 821 479 / 98.227 | 27 | 3 091 732 / 98.169 | +9 |
| 23 | 1 887 640 / 97.607 | 33 | 1 824 575 / 97.269 | +10 |
| 28 | 1 203 742 / 96.163 | 37 | 1 266 903 / 95.732 | +9 |

The offset is +9 to +10 over a ten-point crf range, so it is a real property of the two encoders and
not a fit to one scenario. **+10 is the better-centred choice**, checked on three scenarios at
`crf 18`:

| scenario | `cq = crf + 9` | `cq = crf + 10` |
|---|---|---|
| `podcast_pip` | +9.6 % size, −0.06 VMAF | **+0.9 % size, −0.09 VMAF** |
| `transitions_chain` | +21.5 % size, +0.19 VMAF | **+10.3 % size, +0.11 VMAF** |
| `subtitles_words` | −6.3 % size, −0.21 VMAF | **−14.1 % size, −0.46 VMAF** |

`+9` puts `transitions_chain` outside the ±20 % size band; `+10` keeps all three inside it and
inside half a VMAF point.

### What else the measurement settled

- **Spatial AQ is free quality.** `podcast_pip` at `cq 27`: 3 091 732 bytes at VMAF 98.169 with it,
  3 493 501 at 97.686 without. Smaller *and* better, so it is now a writer default for NVENC.
- **`b_ref_mode middle` changed nothing measurable** — byte-identical output on the CLI at these
  settings, because the `p5`/`hq` preset already picks it. It is set anyway, guarded, since it is
  free and the preset is not a contract.
- **The bitrate NVENC was given never mattered.** `-b:v 10M` and `-b:v 0` produce byte-identical
  files once `rc vbr` and `cq` are set. Zeroing `bit_rate` in the writer is correctness, not a
  measured win — the size change above is entirely the `cq` value.
- **B-frames are not the lever they look like.** With `allow_b_frames 1` (230 B-frames of 300),
  `podcast_pip` is 2 809 947 bytes at VMAF 97.941 — 2.3 % smaller than without, for 0.08 VMAF less.
  A wash at matched `cq`, so they stay off by default.
- **`allow_b_frames` was unusable on NVENC**, which is how the B-frame numbers came to be measured
  at all: `add_video_stream` sets `max_b_frames = 10`, NVENC's H.264 limit is 4, and `avcodec_open2`
  failed with `Max B-frames 10 exceed 4` → `InvalidCodec`. The writer now clamps.

## 2026-09-22 — W20: the box blur as a shader unsplits `{Zoom, Blur, Alpha}`

Measured on mains power on a settled machine, **interleaved with both libraries built up front and
swapped in place** — the method adopted after a sequential A/B on this laptop
once read +55 % where the truth was 0 %. Three repeats of each of the four arms, medians below.
1080p, `render`, 150 frames, `transitions_chain`.

| library | GPU off | Vulkan | Vulkan vs off |
|---|---:|---:|---:|
| before (Blur on the CPU) | 27.3 fps | 20.2 fps | **−26 %** |
| after (Blur, diagonal and rotational as fragments) | 27.3 fps | 25.1 fps | **−8 %** |

**The Vulkan arm gains 24 %**, 20.2 → 25.1 fps, and the GPU regression narrows from −26 % to −8 %.
The CPU arm does not move at all — 27.3 fps in both, which is the standing constraint holding.
CPU occupancy on the GPU arm is 1.0 cores against the CPU arm's 2.1; peak RSS 0.92 GB against
1.13 GB.

**What the gain is.** `transitions_chain`'s first transition applies `{Zoom, Blur, Alpha}` to both
clips. With `Blur` on the CPU that read `GPU → readback → CPU → upload → GPU` once per clip per
frame; it is now one unbroken GPU chain.

**Why it is still a regression, and what would end it.** Every clip's frame still arrives from the
decoder on the CPU and is read back for Qt to composite, so the chain pays an upload and a readback
per clip per frame — about 5 ms each way at 1080p, three clips. That crossing is W22–W25's, not
W20's, and it is the same thing standing between `chroma_key_green`'s 43.6 fps and its 70 fps gate.

**What a fragment costs against an O(1) CPU kernel.** `cv::blur` is a moving average: three passes
cost three sweeps whatever the radius. The fragment cannot be O(1), so at 1080p with a radius-40
parameter it is six draws of up to 35 taps — 206 fetches a pixel. That is why this is +24 % and not
a multiple: the blur is the one effect in the vocabulary whose CPU twin is already asymptotically
better, and the win here is the crossing it stops forcing, not the arithmetic.

## 2026-09-23 — End of the migration: where each GPU path landed

The headline results of W22–W31, each measured when it landed (RTX A2000 laptop GPU, mains power,
interleaved arms). What each switch does is in `doc/GPU-RENDERING.md`. None of these has been
re-run as one matrix — that full-GPU baseline is still owed (`GPU-RENDERING.md`, "What is left", 9).

| step | scenario (1080p unless stated) | before → after |
|---|---|---|
| NVDEC frames stay on the device (W23) | `source_4k` render, 4K → 1080p | 78–82 → **126–133 fps**, 1.9 → 0.6 cores |
| | `source_4k` x264 | 58–59 → **87–96 fps** |
| decode read-ahead, CPU (W24) | `source_4k` x264 · `grid_3x3` · `source_4k` render on the Vulkan compositor | 52–56 → **61–66** · 22 → **25–26** · 72 → **100–106 fps** |
| NVENC from the GPU (W25), `single_video`, pipeline mode, NVDEC + GPU decode | 1080p p5 · p3 | 165–178 → **193–195** · 156 → **349 fps** |
| | 2160p p5 · p3 | 48 → **54** · 46 → **123 fps**; CPU 5.3 → 2.0 s per 180 frames |
| GPU `Crop` (W29), every GPU path on | `everything` nvenc | 67–70 → **133–137 fps**, GPU busy 76–85 %, VRAM flat over 10,080 frames |

Earlier headline results, for the whole picture: `text_animated_glow_3` 4.3 → **52 fps** and
`everything` 5.4 → 8.8 with the text engine on the GPU (2026-09-15); `subtitles_words` 56 → **113**
(W17); `chroma_key_green` 6.9 → **43.6** and `blend_stack_5` 16.6 → **41.3** (W19, W13).

### Density on the laptop (W30 — indicative only; the gate is on an L4)

1080p nvenc, every GPU path on, p4, 900 frames per process:

| scenario | ×1 fps/export | ×2 fps/export (aggregate) | ×4 fps/export (aggregate) | cores/export at ×4 | RSS/export |
|---|---:|---:|---:|---:|---:|
| `podcast_pip` | 190 | 82 (163) | 47 (179) | 1.3 | 0.6 GB |
| `everything` | 97 | 50 (99) | 27 (104) | 1.2 | 0.9 GB |
| `transitions_chain` | 32 | 27 (53) | 20 (78) | 2.7 | 0.9 GB |

A GPU-bound export does not densify — one already keeps the GPU ~85 % busy, so the unit of density
on a GPU node is the GPU. `transitions_chain` scales only because its overlay clip keeps 135 of 180
frames on the CPU path. Raw results: `tests/bench/results/parallel-*.json`.

## 2026-09-24 — The production payload, CPU vs every GPU path

`tests/payloads/prod-2026-09-16-pip-lut-whoosh.json` (720p, 25 s: PiP, LUT, stacked colour/light/
enhancement filters, crop with rounded corners, WHOOSH transition, `.mov` alpha watermark) through
the service's `render-payload`, media from the archive. RTX A2000, mains power.

| configuration | export wall (`ExportTelemetry`) | fps | readbacks | GPU busy |
|---|---:|---:|---:|---:|
| CPU, libx264 (production default) | 23.2 s | 32 | — | — |
| CPU, NVENC | 20.6 s | 36 | — | — |
| every GPU path on — grain still on the CPU | 13.5–16.0 s | 47–56 | 251 | 11 % |
| every GPU path on — **grain on the GPU** | **8.1 s** | **93** | **11** | 20 % |

"Every GPU path" is `OPENSHOT_GPU=vulkan`, NVENC, `GPU_DECODE` + NVDEC, `GPU_ENCODE`, `GPU_CROP`.
The CPU render is **identical to the corpus's recorded hash**. Times are the export's own
(`ExportTelemetry wall=`): `render-payload`'s wall clock (~8.5 min) is mostly its Pub/Sub publishes
blocking during preparation and a Redis timeout just before rendering, both artefacts of the offline
tool — reading render time off its log timestamps once gave "31 → 26 s, 15 %", which was wrong.

**Why the GPU first bought only ~1.5×.** The first 8 s carry one clip with the service's ADJUSTMENT
filter at `noise 0.67`. Grain was the one pass not on the GPU, and the effect does not split, so
for 240 frames that clip was read back and clarity, sharpen and grain ran in OpenMP at the source's
1080p — `top -H` showed ~10 cores busy on 20 threads for ~8 s of a GPU export, and 240 of the 251
readbacks. Measured by removal: the same payload with `noise 0` renders in 7.1 s full-GPU against
20.2 s on the CPU (2.85×, 11 readbacks). Porting grain (same grain, different random phase; see
`doc/GPU-RENDERING.md`, "Parity") took the real payload to **8.1 s, 2.9×**.

**CPU vs full-GPU, encoder-matched** (the CPU path re-rendered with NVENC, so both sides share an
encoder; against x264 the figure mostly measures the encoders): Y PSNR **~42 dB on frames
250–750**, and **~33 dB on frames 1–230**. The low stretch is one clip: its `ADJUSTMENT` filter asks
for film grain (`noise 0.67`), which seeds its hash from the pixel's colour, so the 1 LSB that
`GPU_DECODE` changes by design re-rolls the grain (23 dB on that clip alone, the rest of the frame
at 37–42). Not a defect — see `doc/GPU-RENDERING.md`, "Known issues". The figures are the same after grain moved to the GPU: the grain was already a different random phase.

## 2026-09-24 — The audit's CPU work moved to the GPU (A1–A9)

What still ran on the CPU with every GPU path on, per `doc/GPU-RENDERING.md` "What is left", 5,
before (`fa626a41`) and after (`5646ee9e`). RTX A2000 laptop GPU, mains power, GPU Skia,
`OPENSHOT_GPU=vulkan`; JSON: `tests/bench/results/20260924-cpu-work-audit-ab.json`.

**Per feature.** A scratch A/B times `Timeline::GetFrame` over 120 frames (after 10 warm-up) for one
1080p H.264 clip — NVDEC + GPU decode, `GPU_CROP` — plus one feature; three interleaved rounds,
median. Each arm includes one final readback that a `GPU_ENCODE` export does not pay. Base arm:
2.22 / 1.77 ms before, 2.28 / 1.74 ms after (1080p / 720p). Added cost in ms a frame:

| feature | 1080p before → after | 720p before → after | readbacks a frame before → after |
|---|---:|---:|---:|
| background still (QtImageReader) | +1.65 → +0.02 | +0.28 → 0 | 1 → 1 |
| ProRes 4444 watermark | +0.35 → ~0 | ~0 → ~0 | 1 → 1 |
| SplitShift at shift 0 | +6.33 → 0 | +2.88 → 0 | 2 → 1 |
| Alpha at 0 | +3.17 → 0 | +0.73 → 0 | 2 → 1 |
| rotational blur 10° | +52.4 → +2.03 | +1.15 → +1.24 | 2 → 1 |
| diagonal blur 20 | +14.7 → +0.75 | +0.05 → +0.14 | 2 → 1 |
| CircleMask animating | +7.38 → +0.04 | +0.47 → 0 | 1 → 1 |
| video mask matte | +6.26 → +0.60 | +3.78 → +0.38 | 2 → 1 |
| box blur 20 (unchanged, on the GPU already) | +6.55 → +6.47 | +1.75 → +1.72 | 1 → 1 |

**Through the service.** `tests/payloads/prod-2026-09-16-pip-lut-whoosh.json` through
`render-payload`, every GPU path on, and variants with its transition swapped for a production
preset (`firebase-configs`) and/or rendered at 1920x1080. 750 frames each; one run each, starts
staggered 75 s. Time is the export file's birth → last write, i.e. render + encode:
`render-payload` printed no `ExportTelemetry` line on any run (see "Known issues" in
`GPU-RENDERING.md`), so these are single-run wall figures, not interleaved.

| payload | before | after |
|---|---:|---:|
| corpus payload, 720p (WHOOSH) | 10.6 s | 9.9 s |
| WHOOSH, 1080p | 10.4 s | 9.1 s |
| SPLIT_HORIZONTAL, 720p | 8.1 s | 7.6 s |
| SPLIT_HORIZONTAL, 1080p | 10.8 s | 7.7 s |
| ROTATE_LEFT, 1080p | 11.8 s | 7.6 s |
| PAN_DIAGONAL, 1080p | 9.6 s | 8.2 s |

Before, traced (gdb, counts only) through the service: the split variant made 482 readbacks + 482
CPU fallbacks in 750 frames, rotate@1080 25 readbacks in `Blur::GetFrame`, the corpus payload 11
readbacks (Alpha at 0) and 1,511 uploads. The payloads were not re-traced after; the A/B above shows
each of those readbacks gone, and the golden gates (`unit.host_texture_cache`,
`unit.gpu_blur_large`, `unit.gpu_mask_matte`) hold the counts.
The CPU path is unchanged by construction (every change is behind `GpuDevice::available()`) and
bit-identical in the golden suite; the full CPU benchmark (`GPU-RENDERING.md`, 8) was not re-run.

## 2026-09-24 — Every production feature on the GPU

The remaining CPU paths moved (`doc/GPU-RENDERING.md`, "What is left", 6). Same scratch A/B as the
section above (RTX A2000, mains power, `Timeline::GetFrame`, 120 frames, three interleaved rounds,
median, added ms a frame over one NVDEC 1080p clip); JSON `tests/bench/results/20260924-gpu-resident.json`.

| feature | 1080p before → after | 720p before → after |
|---|---:|---:|
| zoom-out 66 % (ZOOM_OUT) | +11.0 → +0.2 | +4.3 → 0 |
| zoom-out 34 % (ZOOM_IN) | +11.0 → +0.1 | +4.3 → 0 |
| box blur, vertical radius 360 (BLUR_VERTICAL): CPU before | +26.2 → +16.7 | (GPU) +13.3 → +5.0 |
| box blur, horizontal radius 230 (PAN_*): one fetch a tap before | +27.6 → +10.4 | +8.7 → +2.9 |
| box blur, radius 20 | +6.4 → +2.7 | +1.7 → +0.9 |

The blur figures are byte-identical outputs (`blur_pairs`, `unit.gpu_blur_pairs`).

**Through the service**, the corpus payload with its transition swapped for each of 15 production
presets at 1080p, the service's defaults (nothing set), counted with gdb: 750 frames each, 0
readbacks (1 — the filter probe — where a wide blur runs), 0 QPainter draws, 0 CPU effect
fallbacks; 144 swscale conversions and ~149 uploads, all of them the ProRes watermark's frames plus
the background and two tables once. Wall times were not recorded: `render-payload` prints no
`ExportTelemetry` line (see `GPU-RENDERING.md`, "Known issues").

## 2026-09-25 — The blurs and the glow rebuilt for quality (owner: both paths, slower CPU accepted)

What changed is in `doc/GPU-RENDERING.md` ("Decisions": the blurs; CLAUDE.md: the glow). RTX A2000
laptop, mains power, nothing building, arms interleaved, two rounds.

**Blurs, 1080p, one effect on one frame** (`openshot-gpu-effect-parity`'s cost tables: the GPU
shader passes alone, and the C++ path with the device off), the committed code (`d3711d74`, built in
a scratch worktree) against the new chains. Range over the tool's cases:

| blur | GPU before → after | CPU before → after |
|---|---:|---:|
| Gaussian (40/40, 100/0, 0/60; new: 200/120, 200/0) | 3.0–11.1 → 0.33–0.55 ms | 15–19 → 13–15 ms |
| diagonal (15, 40, 100) | 0.74–1.9 → 0.37–0.91 ms | 17–18 → 17–37 ms |
| rotational (5°, 12°, 25°, 45°) | 1.4–3.7 → 2.4–3.7 ms | 64–181 → 61–98 ms |
| zoom (20, 40, 100) | 2.2–11.0 → 2.2–3.0 ms | 23–52 → 61–79 ms |

A standalone CPU microbenchmark of the effect functions at the presets' own values (1920x1080
BGRA, best of 5): Gaussian 14.2 → 5.7 ms (40/40), 17.4 → 8.5–11 (0/360), 12.8 → 10.5 (230/0);
diagonal 3.7–4.4 → 13.7–14.6 (57, 115: the old one ran at half size); rotational 50–56 → 53 (10°),
75–77 → 71 (28°); zoom 20–21 → 45–46 (45, 55). The CPU twins are scalar; SIMD would recover zoom
and diagonal without changing a byte.

**Glow** (`openshot-bench --modes render --res 1080p`, 30–60 frames):

| scenario | arm | old (0.40, 24 steps) | new (1.0, smooth steps) |
|---|---|---:|---:|
| `text_animated_glow_3` | GPU | 55.8 / 58.5 fps | 48.9 fps |
| `text_animated_glow_3` | CPU | 2.4 / 2.5 fps | 0.1 fps (p95 11.9 s) |
| `everything` | GPU | 23.9 / 27.4 fps | 20.1 / 21.7 fps |

The intermediate (smooth steps at 0.40) was 50–62 fps GPU and 0.5 fps CPU: most of the CPU cost is
the resolution, and the CPU glow runs on one core (the bench reports 1.0 cores).

## 2026-09-28/29 — Cloud GPUs: RunPod and a GCP L4 (choosing the production GPU)

Every GPU path on (the service's configuration: Vulkan compositing, NVDEC + GPU decode, GPU crop,
NVENC p4 from the GPU, pipeline threading), the bench matrix plus 1/2/4/8 exports at once. One host
per GPU, so the host CPU is part of the result (RunPod: AMD EPYC Zen 2–4; GCP g2-standard-8: Xeon
2.2 GHz, 8 vCPU). Raw results: `tests/bench/results/cloud-2026-09-29/` (`summary.md` per GPU × case:
fps, cores, GPU/NVENC/NVDEC %, VRAM, $ per video-hour). Full report with sizing and the
recommendation: https://claude.ai/artifact/WUpNvt7pb3isZyADpXpWkK. The tooling (bundle, pod and VM
scripts) is local, git-ignored, in `tmp/runpod-bench/` (`RESUME.md`).

**One export, fps of the whole export** (30 fps = real time):

| scenario | RTX PRO 4000 | L4 (GCP) | RTX 4000 Ada | RTX 3090 | PRO 6000 MIG 24GB |
|---|---:|---:|---:|---:|---:|
| 1080p `single_video` | 316 | 274 | 235 | 235 | 73 |
| 1080p `transitions_chain` | 63 | 72 | 32 | 35 | 3 |
| 1080p `text_animated_glow_3` | 107 | 98 | 74 | 102 | — |
| 1080p `everything` | 118 | 113 | 94 | 100 | 0.1 |
| 2160p `everything` | 88 | 81 | 70 | 73 | — |
| `everything`, best of 1/2/4/8 at once (aggregate) | 165 | 140 | 131 | 149 | — |
| price per hour | $0.57 | $0.854 ($0.512 spot) | $0.28 | $0.50 | $0.59 |
| $ per video-hour, `everything` at best density | 0.104 | 0.183 | 0.064 | 0.101 | — |

- The MIG slice has no Vulkan (graphics are unavailable on MIG), so it composites on the CPU.
- 3 of 4 RunPod RTX 3090 hosts refused NVENC, and one RTX PRO 4000 host was stuck at idle clocks.
  Check the host before trusting its numbers.
- **Sizing** (new bench scenarios `worst_case_4k`, `long_many_clips`): the worst case uses
  8.4 / 9.4 GB of GPU memory per export (1080p / 4K output) on the Ada and 7.5 / 8.6 GB on the L4,
  plus 2.4–3.3 GB of RAM. Two fit on 20–24 GB. At three or four the GPU fills up and every export
  falls to ~0.5 fps (CPU fallback, **no error**). The 10-minute, 380-clip project uses 2.1–2.3 GB,
  and its GPU memory creeps ~1 MB per clip played ("Known issues").
- 1080p `transitions_chain` is slower than the same scenario at 4K output on every GPU. Unexplained.

## 2026-12-02 — Text motion blur (`feature/text-motion-blur`)

`gpu-server` (RTX 3090, CUDA 12.8), GPU Skia build (`/usr/local/skia-gpu`), `render` mode,
`openshot-bench --case text_motion_blur_3:<WxH>:render`. The arms are interleaved over two rounds,
and the table gives the second round. `OPENSHOT_TEXT_SHUTTER=0` is the unblurred arm. The scenario
is the worst case: all three clips move fast in every frame (a box slide with stroke, shadow and
background; a looping per-character spin; a looping glow slide). A real export blurs only the
frames of an IN/OUT/LOOP that actually move.

| arm | shutter off | 180° | frames |
|---|---:|---:|---:|
| GPU 1080p | 163 fps (p50 4.9 ms) | 131 fps (p50 5.7 ms, p95 10.5 ms) | 240 |
| GPU 2160p | 66 fps (p50 13.7 ms) | 41 fps (p50 23.4 ms, p95 35.2 ms) | 240 |
| CPU (GPU off) 1080p | 19.0 fps | 10.3 fps | 90 |

- What it took on the GPU. The first version drew every sample into a scratch surface and
  re-baked the block text every sample: 69 fps at 1080p. Two changes brought it to 131. (1) A
  box-level band is one texture draw, so it is added straight into the F16 accumulator with
  `kPlus` at 1/N, with no layer. (2) The bake is reused across the samples. That reuse only works
  once additive samples skip the sub-pixel "exact blit", whose bake offset changes every sample,
  so the cache never hit.
- CPU: F16 blending on raster was the cost, not drawing: the spin clip spent 0.24 ms drawing and
  27 ms accumulating. N32 samples summed in `uint16` are exact and took the worst case from 6.7 to
  10.3 fps. The raster samples keep the exact blit: there, a bilinear blit costs more than baking
  again (7.6 fps with it).
