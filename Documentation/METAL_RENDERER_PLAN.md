# Metal renderer plan (second version of the port)

Started 2026-12-02 on branch `claude/metal-renderer-ae3cc0`. Nothing here changes `main` or the
shell versions built from it (0.1.37 is the current test build, 0.1.26 stays the rollback).

## 1. Why

Today the game's CPU code already runs natively on the iPad (translated to ARM64). The graphics
do not. The game writes Xbox 360 GPU commands, and ReXGlue copies how the Xbox 360 GPU (Xenos)
works, step by step:

    game → Xbox Direct3D (inside the game) → GPU command packets (PM4)
         → ReXGlue's emulated GPU → shaders to SPIR-V → Vulkan → MoltenVK → Metal → screen

The copy is faithful but slow on the iPad:

- cutscenes 58 fps, but driving only 7–10 fps;
- about 6,500 draws in each driving frame, 65–115 ms of iPad GPU time per frame;
- the emulated 10 MB EDRAM: render targets are moved in and out of it ("resolves",
  "transfers");
- GPU memory exports are copied back about once a frame, each with a full wait for the GPU.

Patches 0024–0032 trimmed these costs, but the shape stays: every frame pays for copying a
different GPU.

## 2. The idea

The game does not talk to the GPU directly. It calls the Xbox 360 Direct3D library, which is
built into the game's code (statically linked). If we replace those Direct3D functions with
our own code that draws with Metal, the whole emulated chain goes away:

    game → [our Direct3D replacement] → Metal → screen

- no EDRAM, no resolves, no render target transfers (a render target is a normal Metal texture);
- no PM4 packets for the main drawing, so no GPU command parsing;
- no memory export waits (when the game wants GPU results, we know exactly which ones);
- no MoltenVK and no SPIR-V at run time.

This is how the Sonic Unleashed Recompiled PC port works: it hooks the game's Direct3D calls
and implements them on a modern graphics API.

ReXGlue already has the tool for hooking: every translated function `sub_XXXXXXXX` is a weak
symbol, and a strong definition of the same name in our code replaces it (`REX_HOOK`,
`REX_HOOK_RAW`, `REX_DETOUR` in `rex/ppc/hook.h`). A detour can still call the original. So we
can replace one Direct3D function at a time, and keep the old path for everything else while
we work.

What stays the same: the CPU code, the kernel, audio, input, files, saves. Only the graphics
path changes.

## 3. The hard parts (risks)

1. **Finding the Direct3D functions without names.** The game has no symbols: every function
   is `sub_` plus an address. We must find which ones are `CreateTexture`, `SetRenderTarget`,
   `DrawIndexedVertices`, `Resolve`, `Swap` and so on. Tool 1 (below) is the first step: it finds
   the functions that build GPU packets, call the kernel's video functions, or touch GPU
   registers, and the callers above them.
2. **Inlined Direct3D code.** Many Xbox Direct3D calls are small inline functions. They are not
   separate functions in the game: they write straight into the Direct3D device structure (state
   values plus "dirty" flags), and the real work happens later at the draw. We cannot hook
   inlined code. Instead we must learn the layout of that device structure and read it at each
   draw. Sonic Unleashed Recompiled did the same (it mirrors the device structure).
3. **The engine may bypass Direct3D.** Criterion's engine is low-level. Some parts may build GPU
   packets themselves (for example the vertex shader memory export that writes the GPU
   progress flag, found in shell 0.1.22–0.1.26). Tool 1 shows whether packet headers appear
   outside the Direct3D code.
4. **Shaders.** The shaders are Xbox GPU microcode. They live in the game's data files
   (`.BNDL`), which may never go to CI. So shader translation must run **on the iPad**, at
   first use, and be cached there (as ReXGlue already does for its pipelines). The plan: reuse
   ReXGlue's Xenos shader translator (microcode → SPIR-V) plus SPIRV-Cross (SPIR-V → Metal
   Shading Language), then compile the MSL with Metal on the device and cache the result.
   Shader constants, vertex fetch (big-endian vertex data, Xbox vertex formats) and texture
   fetch must be mapped to Metal buffers and textures.
5. **Xbox formats.** Textures are tiled and big-endian; some formats (for example 7e3 floating
   point colour, 2-10-10-10, DXN, CTX1) do not exist in Metal and need conversion or shader
   tricks. The game's colour problems seen in 0.1.26 (UINT blending) come from such formats.
6. **Predicated tiling.** Xbox games often draw a frame in several screen tiles because EDRAM
   is only 10 MB. On Metal there is no such limit, so the replacement draws each frame once and
   skips the tile replays. This must be found in the game's code and switched off cleanly.
7. **GPU results the game reads back.** Occlusion queries, memory exports, the GPU progress
   flag and fences: each must return correct values from Metal, or the game waits forever
   (the hang seen in 0.1.15–0.1.25).
8. **Linking hooks into the game module.** A hook must be a strong symbol inside the same
   library as the translated game code (on iOS the weak symbol is a separate function in the
   game's dylib). So the hook objects are compiled together with the game code in the private
   build. The Metal renderer itself has no game code and can stay public.
9. **Testing cost.** Every step needs an iPad test round, and the graphics are the part where a
   mistake shows only on the device.

## 4. Phases

Each phase ends with something visible on the iPad, and each test build keeps the current
emulated path as a fallback (a setting chooses the renderer), so the game stays playable.

| Phase | What | Done when |
|---|---|---|
| A. Find the Direct3D layer | Tool 1 (GPU function finder) on the private CI; then name the main functions by what they do (packets they write, how often they are called, arguments) | A list of named candidate functions with addresses |
| B. Hook and log | Detours on the candidates that only log (function, arguments, call counts per frame) and then call the original; learn the device structure layout | A per-frame log on the iPad matches the expected draw/state calls, game unchanged |
| C. First frame in Metal | Device, swap chain, render targets, textures, vertex/index buffers, shader translation (on the iPad, cached), one simple pass (for example the menu or a cutscene) drawn by Metal | A menu or cutscene frame drawn by Metal |
| D. Each effect | Driving scene, shadows, lighting, HDR and post-processing, particles, reflections, the GPU flag / memory exports, queries, tiling switched off, resolves as texture copies | Driving looks the same as the emulated path |
| E. Speed | State caching, fewer pipeline changes, buffer reuse, batching, frame pacing, shader cache warm-up | Driving at the game's 30 fps target |

## 5. Tools

- **Tool 1: GPU function finder** (`Tools/gpu_function_finder.py`, this step). Runs only on
  the private CI (`gpu-scan.yml` on the private `tools` branch, started by editing
  `GPU_SCAN.md`). It reads the game's translated code from the private translation cache, so it
  needs no translator build. It lists:
  - functions that build PM4 type-3 packet headers in registers (for example `0xC0022200` =
    `DRAW_INDX` with 3 data words), including headers whose length is set at run time;
  - functions that call the kernel's video functions (`VdSwap`, `VdInitializeRingBuffer`,
    `VdGetSystemCommandBuffer`, …) or access GPU registers;
  - their callers up to 4 levels, with how often each is called, and which packet types each
    one leads to.

  Output: only addresses, counts, opcode names, kernel import names and call depths: a private
  artifact (`gpu-function-finder`) and a summary in the private run.
- **Tool 2 (next): call logger.** Generated detours (from Tool 1's list) that count calls per
  frame and log arguments on the iPad, to name the functions (phase B).
- **Tool 3 (later): shader translator test bench.** Runs ReXGlue's Xenos translator and
  SPIRV-Cross on shaders captured on the iPad, and reports which ones fail, without game data
  leaving the device.

## 6. Effort (first estimate, before the scan)

Honest estimate, for one developer with Claude at this project's pace (about one build and one
iPad test round a day):

| Phase | Work | iPad test rounds |
|---|---|---|
| A | 1–2 weeks | 0–1 |
| B | 2–3 weeks | 3–5 |
| C | 4–8 weeks | 8–15 |
| D | 2–4 months | 20–40 |
| E | 1–2 months | 5–10 |
| **Total** | **about 5–9 months** | **about 40–70** |

This is the largest single piece of the port. It may be cut short: if phase A/B shows that the
game uses only a small set of Direct3D functions, phases C–D shrink. If it shows that the engine
writes many packets itself (risk 3), a full replacement may not be possible, and the fall-back
is a **Metal backend for the emulated GPU** (keep ReXGlue's command processor, replace
Vulkan/MoltenVK/SPIR-V with direct Metal). That saves less (EDRAM and resolves stay) but is
safer.

## 7. Results of the first scan

(Filled in after the first private run.)
