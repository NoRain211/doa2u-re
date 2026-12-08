# SPDX-License-Identifier: GPL-3.0-or-later
"""Parallel driver for the pinned xboxrecomp lifter.

Runs the expensive per-function Capstone decode, static-indirect scan, and
x86 -> C translation across worker processes while keeping BatchTranslator's
discovery, ownership, jump-table recovery and output writers verbatim.
"""
import argparse
from concurrent.futures import ProcessPoolExecutor
import json
import os
from pathlib import Path
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
LIFTER = ROOT / "tools/xboxrecomp"

# Per-worker state initialized once when a pool worker starts.
_WORKER_FT = None
_WORKER_FUNCS = None


def _ensure_lifter_path():
    lifter = str(LIFTER)
    if lifter not in sys.path:
        sys.path.insert(0, lifter)


def load_manual_functions(path):
    """Load a --manual-functions JSON file as (set[int], dict[int, str]).

    Accepts the same shapes as tools/xboxrecomp/tools/recomp/__main__.py:
    a bare list of hex/int addresses, a list of objects with 'start' or
    'address', or an {address: name} map pinning hand-written symbol names.
    """
    if not path:
        return set(), {}
    with open(path, "r", encoding="utf-8") as fh:
        entries = json.load(fh)
    manual = set()
    pinned = {}
    if isinstance(entries, dict):
        for key, name in entries.items():
            addr = int(key, 16) if isinstance(key, str) else int(key)
            manual.add(addr)
            if name:
                pinned[addr] = name
        return manual, pinned
    for item in entries:
        if isinstance(item, dict):
            item = item.get("start") or item.get("address")
        manual.add(int(item, 16) if isinstance(item, str) else int(item))
    return manual, pinned


def _apply_pinned_names(func_db, pinned):
    for addr, name in pinned.items():
        entry = func_db.get(addr)
        if entry is None:
            print(f"  warning: manual function 0x{addr:08X} is not in "
                  f"the function database", file=sys.stderr)
            continue
        entry["name"] = name


def _load_func_db(func_json_path):
    with open(func_json_path, "r", encoding="utf-8") as fh:
        func_list = json.load(fh)
    func_db = {}
    for func in func_list:
        addr = int(func["start"], 16)
        func["_addr"] = addr
        if "end" in func:
            func["end"] = int(func["end"], 16)
        func_db[addr] = func
    return func_db


def _init_worker(xbe_path, func_json_path):
    global _WORKER_FT, _WORKER_FUNCS
    _ensure_lifter_path()
    from tools.recomp import config
    from tools.recomp.translator import FunctionTranslator

    config.configure_from_xbe(xbe_path)
    xbe_data = Path(xbe_path).read_bytes()
    func_db = _load_func_db(func_json_path)
    _WORKER_FUNCS = func_db
    _WORKER_FT = FunctionTranslator(
        xbe_data, func_db, {}, {}, {}, seh_prolog=0, seh_epilog=0
    )


def _scan_slice(addrs):
    """Run the read-only pass-1 scan and indexed-jump check on a slice of functions."""
    ft = _WORKER_FT
    func_db = _WORKER_FUNCS
    results = {}
    for caller in addrs:
        info = func_db[caller]
        end = info.get("end", caller)
        raw_bytes = ft._read_func_bytes(caller, end)
        if not raw_bytes:
            continue
        instructions = ft.disasm.disassemble_function(raw_bytes, caller, end)
        reachable = (ft._recover_cfg(caller, end, set(), set(), coalescing=True) or [[]])[0]
        ranges = ft._find_static_indirect_ranges(instructions)
        imms = []
        seen_imms = set()
        for insn in reachable:
            operands = insn.operands
            if insn.mnemonic == "push" and operands:
                source = operands[0]
            elif (insn.mnemonic == "mov" and len(operands) >= 2
                  and operands[0].type == "mem"):
                source = operands[1]
            else:
                continue
            if source.type == "imm" and source.imm not in func_db and source.imm not in seen_imms:
                seen_imms.add(source.imm)
                imms.append(source.imm)
        has_indexed_jmp = any(
            insn.mnemonic == "jmp" and insn.jump_target is None
            and insn.operands and insn.operands[0].type == "mem"
            and insn.operands[0].mem_index and not insn.operands[0].mem_base
            for insn in instructions
        )
        results[(caller, end)] = (ranges, imms, has_indexed_jmp)
    return results


def _translate_slice(payload):
    """Apply finalized discovery state and translate a slice of functions."""
    (addrs, extra_funcs, owned, recovered_cfg, coalesced, flag_tags, flag_plan,
     seh_prologs, seh_epilog, setjmp_fn, longjmp_fn, manual_funcs) = payload
    ft = _WORKER_FT
    func_db = _WORKER_FUNCS
    for addr, info in extra_funcs.items():
        func_db[addr] = info
    ft.owned_function_starts = owned
    ft._recovered_cfg = recovered_cfg
    ft.coalesced_function_starts = coalesced
    ft._flag_tag_functions = flag_tags
    ft._flag_plan = flag_plan
    ft.lifter.SEH_PROLOGS = seh_prologs
    ft.lifter.SEH_PROLOG = min(seh_prologs) if seh_prologs else None
    ft.lifter.SEH_EPILOG = seh_epilog
    ft.lifter.SEH_HELPERS = seh_prologs | ({seh_epilog} if seh_epilog is not None else set())
    ft.lifter.SETJMP_FN = setjmp_fn
    ft.lifter.LONGJMP_FN = longjmp_fn
    ft.lifter.manual_functions = set(manual_funcs)
    ft.lifter.referenced_calls = {}
    ft.lifter.unimplemented = {}

    translated = {}
    for addr in addrs:
        if addr in manual_funcs:
            continue
        translated[addr] = ft.translate_function(addr, func_db[addr])
    return translated, ft.lifter.referenced_calls, ft.lifter.unimplemented


class _ImmStub:
    """Minimal Instruction stand-in for pass-1 immediate callback scanning."""
    __slots__ = ("mnemonic", "operands")

    def __init__(self, imm):
        from tools.recomp.disasm import Operand
        self.mnemonic = "push"
        self.operands = [Operand(type="imm", imm=imm)]


def _chunks_of(items, parts):
    parts = max(1, min(parts, len(items)))
    # Interleave (round-robin) so large and small functions spread evenly across workers.
    return [items[i::parts] for i in range(parts)]


def lift(xbe_path, functions_path, gen_dir, output_dir, split=250,
         game_name="Dead or Alive 2 Ultimate", workers=None,
         manual_functions=None):
    _ensure_lifter_path()
    from tools.recomp import config
    from tools.recomp.output import write_summary
    from tools.recomp.translator import (
        BatchTranslator, FunctionTranslator, detect_seh_helpers,
        detect_setjmp_helpers, xbe_title, _as_addr_set,
    )

    xbe_path = str(xbe_path)
    functions_path = str(functions_path)
    gen_dir = str(gen_dir)
    output_dir = str(output_dir)
    manual_addrs, pinned_names = load_manual_functions(manual_functions)

    config.set_game_name(game_name)
    config.configure_from_xbe(xbe_path)

    workers = workers or min(os.cpu_count() or 1, 16)
    t0 = time.perf_counter()

    xbe_data = Path(xbe_path).read_bytes()
    func_db = _load_func_db(functions_path)
    orig_addrs = sorted(func_db)

    if workers <= 1 or len(orig_addrs) < 64:
        bt = BatchTranslator(
            xbe_path=xbe_path,
            func_json_path=functions_path,
            output_dir=output_dir,
            protected_function_starts=set(manual_addrs),
            icall_sites_json_path=os.path.join(output_dir, "none.json"),
        )
        _apply_pinned_names(bt.func_db, pinned_names)
        funcs = bt.get_functions_by_category()
        stats = bt.translate_batch_split(
            funcs, output_dir=gen_dir, chunk_size=split, manual=manual_addrs
        )
        write_summary(stats, output_dir)
        return stats

    with ProcessPoolExecutor(
        max_workers=workers,
        initializer=_init_worker,
        initargs=(xbe_path, functions_path),
    ) as pool:
        # Phase 1: parallel Capstone decode + pass-1 static-indirect & indexed-jump scan.
        shards = _chunks_of(orig_addrs, workers)
        scan_map = {}
        for part in pool.map(_scan_slice, shards):
            scan_map.update(part)
        t_scan = time.perf_counter()

        # Construct BatchTranslator state without re-running pass-1 Capstone decoding.
        bt = object.__new__(BatchTranslator)
        bt.xbe_path = xbe_path
        bt.icall_sites = {}
        bt.output_dir = output_dir
        bt.xbe_data = xbe_data
        bt.title = xbe_title(xbe_data, xbe_path)
        bt.func_db = func_db
        bt.label_db = {}
        bt.classification_db = {}
        bt.abi_db = {}
        ft = FunctionTranslator(
            xbe_data, func_db, {}, {}, {}, seh_prolog=0, seh_epilog=0,
            icall_sites={},
        )
        bt.translator = ft
        ft.protected_function_starts = set(manual_addrs)
        _apply_pinned_names(func_db, pinned_names)

        helper_func_db = {
            addr: info for addr, info in func_db.items()
            if info.get("detection_method") != "static_indirect_table"
        }
        found_prologs, found_epilog = detect_seh_helpers(helper_func_db, xbe_data, verbose=True)
        seh_prologs = tuple(sorted(_as_addr_set(found_prologs)))
        bt.seh_prolog = (None if not seh_prologs else
                         seh_prologs[0] if len(seh_prologs) == 1 else seh_prologs)
        bt.seh_epilog = found_epilog
        setjmp_fn, longjmp_fn = detect_setjmp_helpers(helper_func_db, xbe_data, verbose=True)
        seh_prologs_fs = frozenset(seh_prologs)
        ft.lifter.SEH_PROLOGS = seh_prologs_fs
        ft.lifter.SEH_PROLOG = min(seh_prologs_fs) if seh_prologs_fs else None
        ft.lifter.SEH_EPILOG = found_epilog
        ft.lifter.SEH_HELPERS = seh_prologs_fs | ({found_epilog} if found_epilog is not None else set())
        ft.lifter.SETJMP_FN = setjmp_fn
        ft.lifter.LONGJMP_FN = longjmp_fn

        # Hook pass-1 read-only scan inside discover_static_indirect_targets using scan_map,
        # and memoize repeated owner CFG recoveries for weak immediate candidates.
        orig_disasm = ft.disasm.disassemble_function
        orig_recover = ft._recover_cfg
        orig_ranges = ft._find_static_indirect_ranges
        sentinel_key = [None]
        pass1_active = [True]
        recover_cache = {}

        def hooked_disasm(raw_bytes, start_va, end_va, resync=None):
            if pass1_active[0] and resync is None and (start_va, end_va) in scan_map:
                sentinel_key[0] = (start_va, end_va)
                return ("__PREDECODED__", start_va, end_va)
            return orig_disasm(raw_bytes, start_va, end_va, resync=resync)

        def hooked_recover(start, upper, bridges, stops, coalescing=False):
            if (pass1_active[0] and coalescing and not bridges and not stops
                    and (start, upper) in scan_map and sentinel_key[0] == (start, upper)):
                sentinel_key[0] = None
                _, imms, _ = scan_map[(start, upper)]
                return ([_ImmStub(imm) for imm in imms], {}, set())
            if coalescing and not bridges and not stops:
                key = (start, upper)
                if key in recover_cache:
                    return recover_cache[key]
                result = orig_recover(start, upper, bridges, stops, coalescing=True)
                recover_cache[key] = result
                return result
            return orig_recover(start, upper, bridges, stops, coalescing=coalescing)

        def hooked_ranges(instructions):
            if (isinstance(instructions, tuple) and len(instructions) == 3
                    and instructions[0] == "__PREDECODED__"):
                return scan_map[(instructions[1], instructions[2])][0]
            return orig_ranges(instructions)

        orig_inner = ft._discover_static_indirect_targets

        def hooked_inner(coalescing, callers):
            pass1_active[0] = (callers is None and not coalescing)
            return orig_inner(coalescing, callers)

        ft.disasm.disassemble_function = hooked_disasm
        ft._recover_cfg = hooked_recover
        ft._find_static_indirect_ranges = hooked_ranges
        ft._discover_static_indirect_targets = hooked_inner
        try:
            ft.discover_static_indirect_targets()
        finally:
            ft.disasm.disassemble_function = orig_disasm
            ft._recover_cfg = orig_recover
            ft._find_static_indirect_ranges = orig_ranges
            ft._discover_static_indirect_targets = orig_inner

        ft.discover_cfg_ownership()

        # Skip Capstone in discover_jump_table_entries for the 99% of functions with no indexed jmp.
        def jtbl_disasm(raw_bytes, start_va, end_va, resync=None):
            entry = scan_map.get((start_va, end_va))
            if resync is None and entry is not None and not entry[2]:
                return []
            return orig_disasm(raw_bytes, start_va, end_va, resync=resync)

        ft.disasm.disassemble_function = jtbl_disasm
        try:
            ft.discover_jump_table_entries()
        finally:
            ft.disasm.disassemble_function = orig_disasm

        if not hasattr(ft, "_flag_boundaries"):
            raise RuntimeError("Pinned lifter lacks _flag_boundaries; "
                               "update tools/xboxrecomp to the documented pin")
        flag_plan = ft._flag_boundaries()

        t_disc = time.perf_counter()
        print(f"Discovery complete in {t_disc - t0:.1f}s (scan {t_scan - t0:.1f}s, "
              f"resolve {t_disc - t_scan:.1f}s), {len(func_db)} functions", file=sys.stderr)

        # Phase 2: parallel translate_function across the same warm worker pool.
        funcs = bt.get_functions_by_category()
        func_addrs = [addr for addr, _ in funcs]
        orig_set = set(orig_addrs)
        # Include any newly discovered, extended, or name-pinned function entries for workers.
        extra_funcs = {
            addr: info for addr, info in func_db.items()
            if addr not in orig_set or addr in ft._recovered_cfg or addr in pinned_names
        }

        # Keep worker assignment aligned with Phase 1 so each worker hits its warm decode cache.
        worker_buckets = [[] for _ in range(workers)]
        owner_worker = {addr: i % workers for i, addr in enumerate(orig_addrs)}
        extra_idx = 0
        for addr in func_addrs:
            w = owner_worker.get(addr)
            if w is None:
                w = extra_idx % workers
                extra_idx += 1
            worker_buckets[w].append(addr)

        manual_fs = frozenset(manual_addrs)
        shared = (
            extra_funcs, ft.owned_function_starts, ft._recovered_cfg,
            ft.coalesced_function_starts, ft._flag_tag_functions, flag_plan,
            seh_prologs_fs, found_epilog, setjmp_fn, longjmp_fn, manual_fs,
        )
        payloads = [(bucket, *shared) for bucket in worker_buckets if bucket]

        translated = {}
        merged_refs = {}
        merged_unimpl = {}
        for part_codes, part_refs, part_unimpl in pool.map(_translate_slice, payloads):
            translated.update(part_codes)
            # referenced_calls maps {addr: C identifier name}, deterministic per address.
            merged_refs.update(part_refs)
            for mnemonic, addrs_list in part_unimpl.items():
                merged_unimpl.setdefault(mnemonic, []).extend(addrs_list)

        t_trans = time.perf_counter()
        print(f"Translated {len(translated)} functions in {t_trans - t_disc:.1f}s", file=sys.stderr)

    # Hand pre-translated results to BatchTranslator.translate_batch_split so every
    # output file (header, chunks, stubs, dispatch table) matches upstream byte-for-byte.
    ft.lifter.referenced_calls = merged_refs
    ft.lifter.unimplemented = {m: sorted(set(v)) for m, v in merged_unimpl.items()}
    ft.translate_function = lambda addr, info: translated[addr]
    stats = bt.translate_batch_split(
        funcs, output_dir=gen_dir, chunk_size=split, manual=manual_addrs
    )
    write_summary(stats, output_dir)
    print(f"=== Parallel Lift Complete ({time.perf_counter() - t0:.1f}s): "
          f"{stats['translated']}/{stats['total']} functions, {stats['num_chunks']} chunks ===",
          file=sys.stderr)
    return stats


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("xbe_path")
    parser.add_argument("--functions", required=True)
    parser.add_argument("--gen-dir", required=True)
    parser.add_argument("--output-dir", required=True)
    parser.add_argument("--split", type=int, default=250)
    parser.add_argument("--game-name", default="Dead or Alive 2 Ultimate")
    parser.add_argument("--workers", type=int, default=None)
    parser.add_argument(
        "--manual-functions",
        default=None,
        help="JSON list (or {addr: name} map) of hand-implemented functions to exclude from generated C",
    )
    args = parser.parse_args()
    lift(args.xbe_path, args.functions, args.gen_dir, args.output_dir,
         split=args.split, game_name=args.game_name, workers=args.workers,
         manual_functions=args.manual_functions)


if __name__ == "__main__":
    main()
