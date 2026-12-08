# Decompilation Guide and Subsystem Map

Long-term workflow for replacing DOA2U's lifted C scaffold (`private/generated/`)
with readable, maintainable C while preserving rollback netcode determinism and
three-platform support. See [ADR 0002](adr/0002-decompilation-architecture.md)
for the architectural decisions behind these rules.

## Binary Layout (`DOA2.xbe`)

The committed lifter function list (`tools/doa2u/functions/*.json`) contains
**15,285 functions (~4.04 MB of x86 code)** split cleanly into game-owned code
and statically linked libraries:

| Region | Address / Section | Role | Decomp policy |
| --- | --- | --- | --- |
| Game-owned `.text` | `0x00011000`–`0x002B7D8D` | Combat, fighters, stages, cameras, UI, renderer, Live menus | **Decompile to readable C** |
| Game C++ initializers | `0x00340F70`–`0x00344150` | Global constructors (e.g. `init_global_mt19937`) | Replace as owning globals move to C |
| XAPI / CRT / CRI in `.text` | `0x002B7D8E`–`0x00340F6F` | XAPI (`Xc*`, `X*`), CRI FileServer/ADX/Sofdec (`0x2FC240`+), MSVC CRT | **Replace at API boundary** (do not decompile internals) |
| SDK sections | `D3D`, `D3DX`, `DSOUND`, `XGRPH`, `XNET`, `XONLINE`, `XPP`, `PSFD*` | Xbox 5849 libraries | **Replace at API boundary** |

### Game-owned `.text` Subsystem Clusters

Run `python tools/decomp_audit.py --clusters` at any time for live counts.
High-level layout of the game-owned range:

| Address Range | Primary Subsystems | Current Decomp Foothold |
| --- | --- | --- |
| `0x00011000`–`0x0003FFFF` | Core math, MT19937 RNG, camera projection/view cone, triangle/segment queries | `game_math.c`, `game_fighter_pose.c` |
| `0x00040000`–`0x0007FFFF` | Fighter pose constraints, cloth/hair strand skinning, node transforms, movie scene tick | `game_fighter_mesh.c`, `game_fighter_pose.c`, `game_math.c` |
| `0x00080000`–`0x000BFFFF` | Combat/fight state, HUD text rendering (`0x0B0600`) | `game_hud_text.c` (hook) |
| `0x000C0000`–`0x000FFFFF` | Boot flow, HDD install, movies, top-level game modes | `program_manual.c` (startup hooks) |
| `0x00100000`–`0x0013FFFF` | Frontend menus, options, character/stage select, profiles | Feature hooks (`pc_settings.c`, `stage_select.c`, etc.) |
| `0x00140000`–`0x0027FFFF` | Stage collision/ground queries, mirrors (`floor_mirror_*`, `water_mirror_*`), effects, fight logic | `game_math.c`, `game_fighter_pose.c`, `game_fighter_mesh.c` |
| `0x00280000`–`0x0028FFFF` | Game renderer: fast math, matrix stack, view-cone cull, material/stage bind, draw queues, XPR loader | `game_render_xform.c`, `game_render_mesh.c`, `game_render_state.c`, `game_render_draw.c` |
| `0x00290000`–`0x002B7D8D` | Xbox Live UI pages, session/lobby state machine | `game_state.c` (state readers), `live_fight.c` |

## Recommended Replacement Order

Decompile bottom-up by subsystem rather than scattering isolated leaf functions:

1. **Math & transform primitives** (`0x00282EF0`–`0x00284800`, `0x00034000`–`0x00064000`):
   pure functions, trivial to unit-test, high call frequency.
2. **Renderer submission & scene graph** (`0x00286000`–`0x0028A000`):
   already has 4 modules bound; completing draw-list queueing/sorting (`0x2871C0`,
   `0x287440`, `0x288900`, `0x289500`, `0x286B70`) turns the renderer into a
   contiguous decompiled island where internal calls bypass `recomp_program_lookup`.
3. **Fighter mesh, cloth/hair & pose update** (`0x0004B000`–`0x00064000`):
   hot in every fight tick and rollback resimulation.
4. **Camera & stage queries** (`0x00034000`–`0x00037000`, `0x00144000`–`0x00150000`,
   `0x0026C000`–`0x00280600`): unlocks cleaner widescreen/mirror/free-cam integration
   without wrapper hacks.
5. **Combat simulation, HUD & frontend modes**: tackle once lower layers and
   shared guest struct definitions stabilize.

## Writing Maintainable Decompiled Code

### 1. Core + Thin Thunk Pattern

Avoid burying readable game logic inside x86 register manipulation. Structure
each function as:

```c
/* 1. Pure C core: typed arguments, readable logic, directly callable by other
      decompiled code and unit tests. No ESP/EAX/leftover-stack logic here. */
static bool sphere_in_view_cone_core(
    const float world[16], const float view[16],
    const ViewCone *cone, const float sphere[4])
{
    ...
}

/* 2. Thin x86 ABI thunk: marshals guest args/registers, calls the C core,
      writes any leftover stack frame bytes still observed by lifted callers,
      and cleans up ESP/EAX. */
static void sphere_in_view_cone(void)
{
    ...
    kernel_return_caller_cleanup(visible ? 1u : 0u);
}
```

### 2. Determinism and Rollback Safety

Rollback netcode and SyncTest hash guest fight RAM every frame. Until an entire
call graph is decompiled and guest-RAM parity is no longer needed:

- **Float rounding:** Use `game_x87_round()` for x87 operations sensitive to
  the 24-bit/64-bit control word (`recomp_runtime.fpu_control_word`) and
  `recomp_rcpss()` / `recomp_rsqrtss()` where the game refines SSE estimates.
- **Evaluation order:** Keep addition/multiplication grouping identical to the
  original where fighters' positions or physics depend on low bits.
- **Leftover stack bytes:** Document *why* any stack-scrap write exists (which
  lifted caller or rollback hash reads it) and keep it strictly inside the ABI
  thunk so it can be deleted once callers are decompiled.
- **Register side effects:** Preserve exact `EAX` return values (even on
  "void" functions whose callers read `AL`), `ESP` cleanup (`kernel_return` vs
  `kernel_return_caller_cleanup`), and callee-saved registers (`EBX`/`ESI`/`EDI`/`EBP`).

### 3. Registration, Testing and Auditing

Every decompiled module must:

1. Register its lookup function in `recomp-runtime/game_decomp.c` under a
   `RECOMP_DECOMP` group name so it can be toggled independently (`RECOMP_DECOMP=none`
   vs `RECOMP_DECOMP=<group>`).
2. Be linked into a `ctest` executable in `recomp-runtime/CMakeLists.txt` with
   tests covering happy paths, edge cases (zero/NaN/singular/aliasing), guest
   ABI (`ESP`/`EAX`/x87 `ST(0)`), and documented stack-frame side effects.
3. Have its functions named in Ghidra (`snake_case`) and recorded in
   `tools/doa2u/function_status.json` with `status: "bound"` (or `"tested"`),
   `source`, and `symbol`.

Use the audit CLI to verify coverage and catch drift before committing:

```powershell
# Full whole-binary progress summary (functions + x86 bytes)
python tools/decomp_audit.py

# Show .text subsystem cluster breakdown
python tools/decomp_audit.py --clusters

# Check for duplicate bindings, untested decomp groups, and registry/README drift
python tools/decomp_audit.py --check
```

## Graduating a Subsystem Out of Lifted C

When every function in a self-contained subsystem is decompiled, unit-tested,
and SyncTest-verified against `RECOMP_DECOMP=none`:

1. Replace internal `kernel_call_guest` / `recomp_program_lookup` hops between
   decompiled functions in that subsystem with direct C calls to their core
   functions.
2. Delete ABI-thunk stack-scrap emulation for functions whose callers are all
   decompiled (verify with SyncTest).
3. Export the subsystem's addresses and pass them to `tools/lift_parallel.py`
   via `--manual-functions` so `tools/xboxrecomp` stops emitting dead generated
   C bodies for them:

```powershell
python tools/decomp_audit.py --export-manual private/manual_functions.json --groups render_state,render_draw
python tools/lift_parallel.py <xbe> --functions <functions.json> --gen-dir <gen> --output-dir <meta> --manual-functions private/manual_functions.json
```
