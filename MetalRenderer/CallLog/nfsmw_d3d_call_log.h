// Metal renderer, Tool 2: Direct3D call logger (runtime part, no game code).
//
// Tools/d3d_hook_gen.py writes one pass-through hook per Direct3D candidate function found by the
// GPU function finder. Each hook calls nfsmw_d3dlog_enter() and then the original function, so
// the game behaves exactly as before. Logging is OFF unless the environment variable
// NFSMW_D3D_LOG=1 is set before the first hooked call (the shell's "D3D log" Play sets it); the
// choice is made once, at that first call. Off, a hook costs one load and one branch.
//
// On: calls are counted per function and per frame (a frame ends at each call of the function
// marked "present", the one that calls VdSwap). Every NFSMW_D3D_LOG_FRAMES frames (default 300,
// about 10 s at 30 fps) a report is appended to NFSMW_D3D_LOG_PATH (default
// $HOME/Documents/rexglue/logs/d3d-calls.log): per function calls per frame (average and
// maximum) and the r3-r6 arguments of its first calls in that window.
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct NfsmwD3DFunc {
  uint32_t address;    // guest address of the function
  uint32_t depth;      // 0 = touches the GPU itself, 1 = calls such a function, ...
  uint32_t call_sites; // static call sites found by the scan
  const char* role;    // "draw", "present", "wait", "init", "packets", "api"
} NfsmwD3DFunc;

// -1 until the first hooked call decides, then 1 (logging on) or 0 (off) for the rest of the run.
extern volatile int nfsmw_d3dlog_enabled;

// Registers the hook table (called once by the generated file's static initializer).
// present_index is the table index of the present function, or -1.
int nfsmw_d3dlog_register(const NfsmwD3DFunc* table, uint32_t count, int32_t present_index);

// Called by every hook while logging is on.
void nfsmw_d3dlog_enter(uint32_t index, uint32_t r3, uint32_t r4, uint32_t r5, uint32_t r6);

// Writes a report now (also called automatically every NFSMW_D3D_LOG_FRAMES frames).
void nfsmw_d3dlog_flush(void);

#ifdef __cplusplus
}
#endif
