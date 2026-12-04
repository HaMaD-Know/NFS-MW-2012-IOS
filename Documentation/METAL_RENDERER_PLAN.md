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
- **Tool 2: hook generator and call logger** (section 8). Generated pass-through hooks that count calls per
  frame and log arguments on the iPad, to name the functions (phase B).
- **Tool 3: shader batch translator** (section 8). Runs ReXGlue's Xenos translator and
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

## 8. Tools 2 and 3 (2026-12-03)

### Tool 2: Direct3D hook generator and call logger

- `Tools/d3d_hook_gen.py` turns the scan's list into one C++ file of ReXGlue overrides
  (`REX_HOOK_RAW`). There is one hook per function: the 188 in the Direct3D block plus the 15
  outside it that build packets, so **203 hooks**. Each hook has a role: 18 draw, 1 present,
  15 wait, 2 init, 70 packets, 97 api.
- Every hook calls the original function, so the game runs exactly as before. This file is the
  skeleton of the new renderer: a Metal implementation later replaces one hook body at a time.
- `MetalRenderer/CallLog/` is the logger. It is off unless the app starts with
  `NFSMW_D3D_LOG=1`; when off, a hook only checks one flag.
  - When on, it counts calls per function and per frame. A frame ends at the present call.
  - It keeps the first arguments (r3–r6) of each function.
  - Every 300 frames it writes a report to `Documents/rexglue/logs/d3d-calls.txt`.
- Tested:
  - Locally, with stand-in ReXGlue types: all 203 hooks compile with `-Werror`, every call
    reaches the original, and per-frame counts and maximums are right.
  - On the private CI (run 47121921893): the hook file **compiles against the real translated
    game headers** with the SDK's own compiler flags, and the logger compiles with `-Werror`.
  - It has **not run on the iPad yet**.
- Still to do: compile the hooks and the logger into the game module in the private build, and
  let the app set `NFSMW_D3D_LOG`. Then one iPad test gives the real per-frame call counts.

### Tool 3: ahead-of-time shader translator

- `Tools/shader_batch/` is a C++ tool built inside the pinned ReXGlue SDK.
  - It finds Xbox 360 compiled shader containers in a file. Game code files are decoded first
    with ReXGlue's XEX loader.
  - For each shader it runs ReXGlue's own Xenos → SPIR-V translator (the one the iPad uses
    today), then SPIRV-Cross → Metal Shading Language (iOS, MSL 3.0).
  - Each shader runs in its own child process, so one crash cannot stop the batch.
  - It prints counts only.
- **Limit:** the private CI may only hold the two code files. Most game shaders are in the data
  files (`.BNDL`), which never leave the iPad. So this run covers only the shaders built into
  the game's code.

**Result** (private run 47091953284):

| | Vertex | Pixel | All |
|---|---:|---:|---:|
| Shader containers found in hawaii.xex.dll (none in default.xex) | | | 78 |
| Unique shaders | 22 | 40 | 62 |
| Analysed, translated to SPIR-V, marked valid | 22 | 40 | 62 |
| Translator warnings or errors | 0 | 0 | 0 |
| **Converted to MSL cleanly** | 22 | 40 | **62** |
| Crashes | 0 | 0 | 0 |
| Use memory export | 1 | 1 | 2 |

- Average size: SPIR-V 23.9 KB, MSL 38.3 KB per shader.
- The 2 memory-export shaders are likely the ones behind the GPU progress flag (shells
  0.1.22–0.1.26).
- **Not yet checked:** compiling the MSL with Apple's Metal compiler (needs a Mac or the iPad),
  and the data-file shaders.
- Next for Tool 3: build the same code into the app, so it runs on the iPad over the game's
  shaders (from the bundles, or from ReXGlue's shader storage that Play already fills), and
  caches the Metal results there.

### What this changes in the estimate

| Phase | After the scan | Now | iPad test rounds |
|---|---|---|---|
| A. Find the Direct3D layer | about 1 week left | done (scan and hook list) | 0 |
| B. Hook and log | 2 weeks | about 1 week (hooks written and compile-checked; build wiring left) | 1–3 |
| C. First frame in Metal | 4–8 weeks | 3–6 weeks (shader chain proven on 62 of this game's shaders) | 6–12 |
| D. Each effect | 2–4 months | 2–4 months (unchanged: tiling, formats, effects) | 20–35 |
| E. Speed | 1–2 months | 1–2 months | 5–10 |
| **Total** | 4.5–8 months | **about 4–7 months** | **about 30–60** |

The biggest unknowns stay the same:
- how many shaders the data files hold, and whether they all translate as cleanly;
- tiling;
- the Xbox-only picture formats.

## 9. Baseline: the emulated GPU path while driving (shells 0.1.39/0.1.40, M2 iPad)

These are the numbers the Metal renderer must beat. They are measured per 10 s of driving in the
open world, at about **6 fps**:

| What | Per 10 s | Per frame (about 60 frames) |
|---|---:|---:|
| GPU busy time (GPU timestamps) | 8.6–9.0 s | about 145 ms: **the GPU is the limit** |
| Draws | about 380,000 | about 6,300 |
| Render passes | about 48,000 | about 800 |
| Uploads to the GPU | about 42,000 (1.1 GB) | about 700 (18 MB) |
| Texture-load dispatches (untiling, format conversion) | about 60,000 (7.2 GB) | about 1,000 (120 MB) |
| Textures thrown away because the GPU wrote them (resolve → render-to-texture) | about 6,000 | about 100 |
| Textures thrown away because the CPU wrote them | about 1,000 | about 17 |

- Texture cache: only about 140 MB in use, and nothing evicted by the size limit. The reloads
  come from invalidation, not from a small cache.
- Earlier speed-test split (patches 0029/0030, each part left out in turn):
  - fragment shading about 45%;
  - everything except the draws about 35% (render passes, copies, texture loads, resolves);
  - vertex work about 20%.
- BC (DXT) texture formats are native on this GPU, so they need no conversion.

**What the Metal renderer removes from this list:**
- **Render passes:** about 800 per frame come from EDRAM emulation (render-target transfers and
  resolves). A direct renderer needs about one pass per real render target change; the game's
  own count is unknown until the D3D log.
- **Texture loads:** 120 MB of texture-load work per frame. A direct renderer creates each
  texture once in a Metal format. Untiling happens once at load, not again after every GPU
  write.
- **GPU-write invalidations:** about 100 per frame. A resolve becomes rendering straight into a
  Metal texture, so nothing is invalidated and nothing reloaded.
- **What stays:** the draws themselves (about 6,300) and the fragment shading the game really
  needs. Each translated shader must also be at least as fast as the emulated one.

So the first Metal frames should be judged on two things:
- GPU time per frame (target under 33 ms for 30 fps);
- render passes and texture loads per frame, which should fall from about 800 and 1,000 to
  roughly the game's own render-target count.

## 10. Phase 2: the D3D call log on the iPad (2026-12-04)

Tool 2 is wired into the private app build. It is off by default.

- **Private build:** the `metal-hooks` branch (9cc9cdd) changes `translate-game.yml`
  (`NFSMW_D3D_HOOKS: "1"`).
  - After the translation cache is saved, the translate job runs the finder and
    `d3d_hook_gen.py --embed-runtime`.
  - It adds ONE file, `generated/hawaii/nfsmw_d3d_hooks.cpp`: 203 pass-through hooks with the
    logger inside.
  - The app build compiles it into the game module. No new header is added, so the other
    compiled game objects are reused and only this file compiles on the Mac.
  - Both steps are continue-on-error: on any failure the app is built without the hooks.
- **Shell (this branch):** a new **📋 D3D log** button starts the normal Play with
  `NFSMW_D3D_LOG=1`. The report goes to `Documents/rexglue/logs/d3d-calls.log`.
  - Every other Play sets `NFSMW_D3D_LOG=0`.
  - The logger decides at the first hooked call, after the shell has set the variable.
  - When off, a hook checks one flag and calls the original.
- **Checked:**
  - Locally (stand-in ReXGlue types): off and on both pass every call to the original, the
    per-frame counts are right, and nothing is written when off.
  - On the private CI (run 47354611355): the one-file hook source compiles against the real translated headers,
    after the module's precompiled header, as the app build compiles it.
  - **Not yet run on the iPad.**
- **What the iPad test should give:** per-frame calls of each hooked function (draw, state,
  wait and present functions) and their first arguments. With these we can name the Direct3D
  functions and start phase C (first frame in Metal).
