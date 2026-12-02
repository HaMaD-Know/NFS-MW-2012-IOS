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

## 7. Results of the first scan (2026-12-02)

Private run 46903874799 (`gpu-scan.yml`, tools dda679e), on the translation used for shell
0.1.37. The scan took 10 s. Its self-test passed. Artifact `gpu-function-finder` (private, 14 days).
Only addresses and counts are given here.

**Size.** It read 56,004 translated functions (default.xex 642, hawaii.xex.dll 55,362). All GPU
code is in hawaii.

**Functions that touch the GPU directly (depth 0): 106.**
- 82 build PM4 packet headers, 20 call kernel video functions, 8 write GPU registers.
- 91 of the 106 are in one block of code, **0x89650000–0x8967FFFF** (192 KB): the game's copy
  of the Xbox Direct3D library.
- Including callers up to 4 levels, **188 functions are in that block** (depth 0: 91, 1: 46,
  2: 29, 3: 18, 4: 4), about 22,600 instructions.
- These are the **candidate Direct3D functions**.

**The main ones**, ranked by call sites (places in the code that call them, not calls per frame):

| Address | Depth | Call sites | What it looks like |
|---|---:|---:|---|
| 0x89668568 | 1 | 130 (77 callers) | central helper, most used (likely command-buffer space or state flush) |
| 0x8966FF80 | 3 | 80 | widely used API function |
| 0x89663C98 | 0 | 17 | writes EVENT_WRITE |
| 0x896645A8 | 0 | 16 | **draw**: DRAW_INDX (+ events, tiling mask) |
| 0x8966FBF0 | 0 | 13 | SET_CONSTANT2 + tiling masks (state or constants upload) |
| 0x89664EC8 | 0 | 11 | **draw**: DRAW_INDX |
| 0x89664AB0 | 0 | 8 | **draw**: DRAW_INDX |
| 0x896675B0 | 0 | 7 | INDIRECT_BUFFER + a GPU register write (kicks the ring buffer) |
| 0x89670040, 0x8966A7B0, 0x89667BD0 | 0 | 7, 6, 5 | WAIT_REG_MEM (GPU waits) |
| 0x8967D850, 0x89669C48, 0x89674270 | 0 | 3, 2, 2 | DRAW_INDX_2 (draws with indices in the packet) |
| 0x896688E8 | 0 | 2 | ME_INIT + VdInitializeRingBuffer (device start-up) |
| 0x896662D0 | 0 | 2 | the only VdSwap call (present) |

**Packet headers found (sites):** SET_BIN_MASK_LO/HI and SET_BIN_SELECT_LO/HI 58,
IM_LOAD_IMMEDIATE 18 (shader loads), WAIT_REG_MEM 17, DRAW_INDX_2_BIN 16, EVENT_WRITE 14,
SET_CONSTANT2 11, INVALIDATE_STATE 11, XE_SWAP 10, DRAW_INDX 7, DRAW_INDX_2 6, others ≤ 7.
Video imports: VdSwap is called from **one** place. VdInitializeRingBuffer, VdGetSystemCommandBuffer,
VdInitializeEngines and VdRetrainEDRAM are each called from 1–2 places.

**Outside the Direct3D block: 15 functions with packet headers.** 5 are near 0x89840000–0x89860000
(DRAW_INDX_2_BIN), 1 is at 0x8983FA88 (WAIT_REG_MEM), and 9 are at 0x89A8D000–0x89A8F000
(XE_SWAP, DRAW_INDX_BIN, IM_STORE). Some of these may be false matches: constants that only
look like packet headers. They must be checked (risk 3).

**What this means:**
- Good: the Direct3D library is one compact block, and draws go through only about 6 functions
  (3 DRAW_INDX, 3 DRAW_INDX_2), with about 40 call sites in total. Present goes through one
  VdSwap call. Hooking draws and present is therefore a small, clear set.
- Bad: predicated tiling is used a lot (58 tiling-mask sites, 16 binned draws), so risk 6 is
  real. Some packets are built outside the Direct3D block. Register-state writes (type-0
  packets) and inlined state setters are not in this list, so the device structure layout
  (risk 2) is still unknown.
- Limits of the scan: it counts call sites, not calls per frame. Packet headers loaded from
  data tables are not seen. Calls through function pointers are not followed.

### Revised effort

| Phase | Before | After the scan | iPad test rounds |
|---|---|---|---|
| A. Find the Direct3D layer | 1–2 weeks | about 1 week left: check the 15 outside functions, name the ~30 main ones | 0 |
| B. Hook and log | 2–3 weeks | 2 weeks (small draw/present set) | 2–4 |
| C. First frame in Metal | 4–8 weeks | 4–8 weeks (shaders and formats are unchanged) | 8–15 |
| D. Each effect | 2–4 months | 2–4 months (tiling must be removed) | 20–35 |
| E. Speed | 1–2 months | 1–2 months | 5–10 |
| **Total** | 5–9 months | **about 4.5–8 months** | **about 35–65** |

Next step: Tool 2 (call logger). Detours on the ~30 main candidates count calls per frame and log
their arguments on the iPad, in the next test build that also has a new feature.
