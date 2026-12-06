# Decompilation architecture and long-term transition from lifted C

Status: accepted

## Context

`CONTEXT.md` defines the whole-program static recompilation as a temporary
scaffold: the end goal is readable, hand-written game-owned source backed by
native host services, with statically linked Xbox libraries replaced at their
API boundaries.

Today, the port runs 15,285 lifted functions (~4.04 MB of x86 code) while
hand-decompiled game replacements live flat inside `recomp-runtime/` as 8
`RECOMP_DECOMP` groups (`game_*.c`, 59 bound functions). As decompilation scales
from hot leaf routines to whole subsystems, three maintainability risks appear:

1. **ABI/logic coupling:** Mixing game logic with x86 register/stack marshaling
   and leftover stack-frame emulation makes decompiled functions harder to read,
   prevents decompiled callers from calling decompiled callees directly in C,
   and keeps tests tied to guest stack layouts.
2. **Untested replacements & registry drift:** Four of the eight existing
   `game_*.c` groups lacked unit tests, and bound functions drifted out of
   `tools/doa2u/function_status.json` because nothing checked the reverse
   direction (`game_decomp.c` -> registry).
3. **Misleading progress metrics:** The README table counts only Ghidra-tracked
   entries (1,216) and counts Ghidra-commented functions (`decompiled`) toward
   progress, obscuring the true C replacement ratio across game-owned `.text`.

## Decision

1. **Four-layer boundary:**
   - **Host shell** (`recomp-runtime/`): OS kernel, memory/snapshot engine,
     input, audio output, D3D11/SDL_GPU presenters, rollback netplay.
   - **Library API replacements** (`d3d8_*`, `dsound_*`, `live_xapi*`,
     `fiber_adapter`, `input_adapter`, `mwply_adapter`, CRT shims): statically
     linked SDK, XAPI, CRT and CRI middleware (`0x002B7D8E`–`0x00340F6F` in
     `.text` plus `D3D`, `D3DX`, `DSOUND`, `XGRPH`, `XNET`, `XONLINE`, `XPP`,
     `PSFD*`) are replaced wholesale at their public API boundaries and are
     **never** decompiled function-by-function.
   - **Decompiled game modules** (`game_*.c` registered in `game_decomp.c`):
     hand-written C replacing game-owned `.text` (`0x00011000`–`0x002B7D8D` and
     game C++ initializers `0x00340F70`+). Once a subsystem outgrows flat files,
     graduate it into a dedicated library without coupling it to presenter or
     OS internals.
   - **Lifted scaffold** (`private/generated/`): shrinks as whole modules are
     decompiled and eventually excluded at lift time via `xboxrecomp`'s
     `--manual-functions`.

2. **Separate C core from x86 ABI thunks:**
   New and refactored decompiled functions should put readable logic in typed C
   helpers (taking C values or explicit guest pointers/structs) and keep a thin
   `static void` guest-ABI thunk solely for `recomp_lookup_manual` callers.
   When both caller and callee are decompiled, call the C core directly instead
   of marshaling arguments through `recomp_runtime.registers.esp`.

3. **Explicit stack-scrap and determinism contract:**
   While lifted callers or rollback peers can observe leftover stack bytes or
   x87 rounding, the ABI thunk must preserve exact guest RAM writes, register
   outputs, x87 control-word rounding (`game_x87_round`), and `RCPSS`/`RSQRTSS`
   estimates. Stack-scrap writes belong in the ABI thunk—never inside the C
   core—so they can be deleted cleanly once every caller in a call-graph island
   is decompiled. Every group must stay toggleable via `RECOMP_DECOMP` so
   SyncTest and differential runs can compare `RECOMP_DECOMP=none` against
   enabled groups.

4. **Mandatory unit tests and automated drift checks:**
   - Every group registered in `recomp-runtime/game_decomp.c` must be linked
     into a `ctest` target in `recomp-runtime/CMakeLists.txt`.
   - `tools/decomp_audit.py` is the canonical whole-binary progress and hygiene
     reporter (function counts and x86 bytes across game-owned `.text` vs
     SDK/middleware, duplicate-binding checks, test-linkage checks, and
     `game_decomp.c` <-> `function_status.json` drift checks).

## Consequences

- Short-term hot-path decomp (`RECOMP_DECOMP`) stays fast and SyncTest-safe,
  while each new module accumulates clean, composable C instead of permanent
  register-machine boilerplate.
- Progress against the real game-owned code surface (`0x00011000`–`0x002B7D8D`)
  is measurable in both functions and bytes via `python tools/decomp_audit.py`.
- Whole-subsystem graduation to `--manual-functions` has a clear path once a
  module's entire call graph is decompiled and parity-verified.
