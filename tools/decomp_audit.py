# SPDX-License-Identifier: GPL-3.0-or-later
"""Whole-binary decompilation progress, coverage and hygiene auditor.

Reads the committed lifter function list (tools/doa2u/functions/*.json),
the Ghidra status registry (tools/doa2u/function_status.json), the registered
RECOMP_DECOMP modules (recomp-runtime/game_decomp.c and game_*.c), CMake test
targets (recomp-runtime/CMakeLists.txt) and README.md.
"""
import argparse
import json
import re
import sys
from collections import defaultdict
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]

# Boundary inside .text between game-owned code and statically linked XAPI /
# CRI Middleware / MSVC CRT (XcSHAUpdate at 0x002B7D8E through RtlUnwind at
# 0x0033F3BC; 0x00340F70+ are game C++ static initializers).
LIB_TEXT_START = 0x002B7D8E
LIB_TEXT_END = 0x00340F70

GRID_START = "<!-- function-status-grid:start -->"
GRID_END = "<!-- function-status-grid:end -->"
AREA_LABELS = {
    "GAME": "Game",
    "CRI_MIDDLEWARE": "CRI middleware",
    "SDK_XAPI_CRT": "SDK / CRT",
    "UNTAGGED": "Untagged",
}
AREA_ORDER = ("GAME", "CRI_MIDDLEWARE", "SDK_XAPI_CRT")


def classify_function(entry):
    """Classify a lifted function entry into game_text, lib_text or sdk."""
    section = entry.get("section", "")
    if section != ".text":
        return "sdk"
    addr = int(entry["start"], 16)
    if LIB_TEXT_START <= addr < LIB_TEXT_END:
        return "lib_text"
    return "game_text"


def load_lifted_functions(root=ROOT):
    """Return dict[int, dict] of all committed lifted functions."""
    folder = root / "tools/doa2u/functions"
    lifted = {}
    for shard in sorted(folder.glob("*.json")):
        for entry in json.loads(shard.read_text(encoding="utf-8")):
            addr = int(entry["start"], 16)
            lifted[addr] = entry
    return lifted


def load_registry(root=ROOT):
    """Return list[dict] from tools/doa2u/function_status.json."""
    path = root / "tools/doa2u/function_status.json"
    if not path.is_file():
        return []
    return json.loads(path.read_text(encoding="utf-8"))


def parse_decomp_groups(root=ROOT):
    """Parse registered (group_name, lookup_fn) pairs from game_decomp.c."""
    path = root / "recomp-runtime/game_decomp.c"
    text = path.read_text(encoding="utf-8")
    m = re.search(r"groups\s*\[\s*\]\s*=\s*\{(.*?)\};", text, re.S)
    if not m:
        return []
    return re.findall(r'\{\s*"([^"]+)"\s*,\s*([A-Za-z_][A-Za-z0-9_]*)\s*\}', m.group(1))


def _extract_brace_body(text, open_brace_index):
    depth = 1
    i = open_brace_index + 1
    while i < len(text) and depth > 0:
        ch = text[i]
        if ch == "{":
            depth += 1
        elif ch == "}":
            depth -= 1
        i += 1
    return text[open_brace_index + 1 : i - 1]


def parse_group_bindings(root=ROOT):
    """Discover all bound guest addresses for each RECOMP_DECOMP group.

    Returns list of dicts:
      {"group": str, "lookup": str, "source": str, "bindings": [(addr, symbol), ...]}
    """
    groups = parse_decomp_groups(root)
    runtime_dir = root / "recomp-runtime"
    c_sources = {
        p: p.read_text(encoding="utf-8")
        for p in sorted(runtime_dir.glob("game_*.c"))
        if not p.name.endswith("_test.c")
    }

    results = []
    for group_name, lookup_fn in groups:
        found_source = None
        bindings = []
        pattern = re.compile(
            rf"RecompFunction\s+{re.escape(lookup_fn)}\s*\([^)]*\)\s*\{{"
        )
        for path, text in c_sources.items():
            m = pattern.search(text)
            if not m:
                continue
            found_source = path.relative_to(root).as_posix()
            body = _extract_brace_body(text, m.end() - 1)
            for cm in re.finditer(
                r"case\s+(0x[0-9a-fA-F]+)[uU]?\s*:\s*return\s+([A-Za-z_][A-Za-z0-9_]*)\s*;",
                body,
            ):
                bindings.append((int(cm.group(1), 16), cm.group(2)))
            for im in re.finditer(
                r"if\s*\([^)]*==\s*(0x[0-9a-fA-F]+)[uU]?\s*\)\s*return\s+([A-Za-z_][A-Za-z0-9_]*)\s*;",
                body,
            ):
                bindings.append((int(im.group(1), 16), im.group(2)))
            break
        results.append(
            {
                "group": group_name,
                "lookup": lookup_fn,
                "source": found_source,
                "bindings": bindings,
            }
        )
    return results


def parse_tested_runtime_sources(root=ROOT):
    """Return set of recomp-runtime/*.c filenames linked into CTest executables."""
    cmake_path = root / "recomp-runtime/CMakeLists.txt"
    text = cmake_path.read_text(encoding="utf-8")

    # Collect set(VAR ...) lists so ${VAR} expands in targets and OBJECT libs.
    variables = {}
    for m in re.finditer(r"\bset\s*\(([^)]+)\)", text, re.S):
        tokens = re.findall(r"[^\s\"']+", m.group(1))
        if len(tokens) >= 2:
            variables[tokens[0]] = tokens[1:]

    def expand_tokens(raw_tokens, seen=frozenset()):
        expanded = []
        for tok in raw_tokens:
            var = re.fullmatch(r"\$\{([A-Za-z0-9_]+)\}", tok)
            if var and var.group(1) in variables and var.group(1) not in seen:
                name = var.group(1)
                expanded.extend(expand_tokens(variables[name], seen | {name}))
            else:
                expanded.append(tok)
        return expanded

    # Expand simple foreach(var IN ITEMS a b ...) ... endforeach() blocks.
    def expand_foreach(m):
        var_name = m.group(1)
        items = re.findall(r"[^\s\"']+", m.group(2))
        body = m.group(3)
        parts = []
        for item in items:
            sub = body.replace(f"${{{var_name}}}", item)
            # Support string(REPLACE "_" "-" out_var "${item}") inside loops.
            for rm in re.finditer(
                r'string\s*\(\s*REPLACE\s+"([^"]*)"\s+"([^"]*)"\s+([A-Za-z0-9_]+)\s+"([^"]*)"\s*\)',
                sub,
            ):
                sub = sub.replace(f"${{{rm.group(3)}}}", rm.group(4).replace(rm.group(1), rm.group(2)))
            parts.append(sub)
        return "\n".join(parts)

    expanded_text = re.sub(
        r"\bforeach\s*\(\s*([A-Za-z0-9_]+)\s+IN\s+ITEMS\s+([^)]+)\)(.*?)\bendforeach\s*\([^)]*\)",
        expand_foreach,
        text,
        flags=re.S,
    )

    # Map OBJECT / static library names -> set of source filenames.
    libraries = {}
    for m in re.finditer(r"\badd_library\s*\(([^)]+)\)", expanded_text, re.S):
        tokens = expand_tokens(re.findall(r"[^\s\"']+", m.group(1)))
        if tokens:
            libraries[tokens[0]] = {
                tok for tok in tokens[1:] if tok.endswith((".c", ".cpp"))
            }

    # Map CMake executable target name -> set of source filenames.
    targets = {}
    for m in re.finditer(r"\badd_executable\s*\(([^)]+)\)", expanded_text, re.S):
        tokens = expand_tokens(re.findall(r"[^\s\"']+", m.group(1)))
        if not tokens:
            continue
        target = tokens[0]
        sources = set()
        for tok in tokens[1:]:
            obj = re.fullmatch(r"\$<TARGET_OBJECTS:([A-Za-z0-9_]+)>", tok)
            if obj and obj.group(1) in libraries:
                sources |= libraries[obj.group(1)]
            elif tok.endswith((".c", ".cpp")):
                sources.add(tok)
        targets[target] = sources

    # Find targets registered via add_test(... COMMAND <target> ...).
    tested_sources = set()
    for m in re.finditer(r"\badd_test\s*\(([^)]+)\)", expanded_text, re.S):
        tokens = re.findall(r"[^\s\"']+", m.group(1))
        if "COMMAND" in tokens:
            cmd_idx = tokens.index("COMMAND") + 1
            if cmd_idx < len(tokens) and tokens[cmd_idx] in targets:
                tested_sources |= targets[tokens[cmd_idx]]
    return tested_sources


def expected_readme_table(entries):
    """Generate the README status table matching ExportFunctionStatus.py."""
    counts = {}
    for entry in entries:
        tag = entry.get("tag", "UNTAGGED")
        status = entry.get("status", "named")
        if status not in ("named", "decompiled", "bound", "tested"):
            status = "named"
        row = counts.setdefault(tag, {})
        row[status] = row.get(status, 0) + 1

    tags = list(AREA_ORDER)
    for tag in sorted(counts):
        if tag not in tags and tag != "UNTAGGED":
            tags.append(tag)
    tags.append("UNTAGGED")

    def pct(val, tot):
        return 0 if not tot else (val * 100 + tot // 2) // tot

    lines = [
        "| Area | Named | Decompiled | Bound / tested | Total | Progress |",
        "| --- | ---: | ---: | ---: | ---: | ---: |",
    ]
    total_named = total_decompiled = total_ported = total_all = 0
    for tag in tags:
        row = counts.get(tag, {})
        named = row.get("named", 0)
        decompiled = row.get("decompiled", 0)
        ported = row.get("bound", 0) + row.get("tested", 0)
        total = named + decompiled + ported
        total_named += named
        total_decompiled += decompiled
        total_ported += ported
        total_all += total
        label = AREA_LABELS.get(tag, tag.replace("_", " ").title())
        lines.append(
            f"| {label} | {named} | {decompiled} | {ported} | {total:,} | {pct(decompiled + ported, total)}% |"
        )
    lines.append(
        f"| **Total** | **{total_named}** | **{total_decompiled}** | **{total_ported}** | **{total_all:,}** | **{pct(total_decompiled + total_ported, total_all)}%** |"
    )
    return "\n".join(lines)


def check_readme_grid(root, registry):
    """Return True if README.md's function-status grid matches registry."""
    readme_path = root / "README.md"
    if not readme_path.is_file():
        return True
    text = readme_path.read_text(encoding="utf-8")
    if GRID_START not in text or GRID_END not in text:
        return True
    start = text.index(GRID_START) + len(GRID_START)
    end = text.index(GRID_END, start)
    actual = text[start:end].strip()
    expected = expected_readme_table(registry).strip()
    return actual == expected


def audit(root=ROOT):
    """Run full decompilation audit and return structured report dict."""
    lifted = load_lifted_functions(root)
    registry = load_registry(root)
    registry_by_addr = {int(e["start"], 16): e for e in registry}
    groups = parse_group_bindings(root)
    tested_sources = parse_tested_runtime_sources(root)

    # Region totals across the whole binary
    regions = {
        "game_text": {"funcs": 0, "bytes": 0, "bound_funcs": 0, "bound_bytes": 0, "tracked_funcs": 0, "decompiled_funcs": 0},
        "lib_text": {"funcs": 0, "bytes": 0, "bound_funcs": 0, "bound_bytes": 0, "tracked_funcs": 0, "decompiled_funcs": 0},
        "sdk": {"funcs": 0, "bytes": 0, "bound_funcs": 0, "bound_bytes": 0, "tracked_funcs": 0, "decompiled_funcs": 0},
    }

    # Analyze group bindings & duplicates
    bound_by_addr = {}
    duplicates = []
    unknown_bound = []
    untested_groups = []
    unregistered_bound = []
    group_summaries = []

    for g in groups:
        source_file = Path(g["source"]).name if g["source"] else None
        is_tested = bool(source_file and source_file in tested_sources)
        if not is_tested:
            untested_groups.append(g["group"])
        g_bytes = 0
        g_registered = 0
        for addr, sym in g["bindings"]:
            if addr in bound_by_addr:
                duplicates.append(
                    {
                        "address": f"0x{addr:08X}",
                        "first_group": bound_by_addr[addr]["group"],
                        "second_group": g["group"],
                    }
                )
            else:
                bound_by_addr[addr] = {
                    "group": g["group"],
                    "source": g["source"],
                    "symbol": sym,
                }
            if addr not in lifted:
                unknown_bound.append(
                    {"address": f"0x{addr:08X}", "group": g["group"], "symbol": sym}
                )
            else:
                g_bytes += lifted[addr].get("size", 0)
            reg = registry_by_addr.get(addr)
            if reg and reg.get("status") in ("bound", "tested"):
                g_registered += 1
            else:
                unregistered_bound.append(
                    {
                        "address": f"0x{addr:08X}",
                        "group": g["group"],
                        "source": g["source"],
                        "symbol": sym,
                        "registry_status": reg.get("status", "named") if reg else "missing",
                    }
                )
        group_summaries.append(
            {
                "group": g["group"],
                "source": g["source"],
                "funcs": len(g["bindings"]),
                "bytes": g_bytes,
                "tested": is_tested,
                "registered": g_registered,
            }
        )

    for addr, entry in lifted.items():
        region = classify_function(entry)
        size = entry.get("size", 0)
        r = regions[region]
        r["funcs"] += 1
        r["bytes"] += size
        if addr in bound_by_addr:
            r["bound_funcs"] += 1
            r["bound_bytes"] += size
        if addr in registry_by_addr:
            r["tracked_funcs"] += 1
            if registry_by_addr[addr].get("status") == "decompiled":
                r["decompiled_funcs"] += 1

    # 256 KB .text cluster map
    cluster_map = defaultdict(
        lambda: {"funcs": 0, "bytes": 0, "bound": 0, "tracked": 0, "region": "game_text"}
    )
    for addr, entry in lifted.items():
        if entry.get("section") != ".text":
            continue
        base = (addr // 0x40000) * 0x40000
        c = cluster_map[base]
        c["funcs"] += 1
        c["bytes"] += entry.get("size", 0)
        if addr in bound_by_addr:
            c["bound"] += 1
        if addr in registry_by_addr:
            c["tracked"] += 1
        if base >= 0x340000:
            c["region"] = "game_init"
        elif base >= 0x2C0000:
            c["region"] = "lib_text"

    clusters = [
        {"start": f"0x{base:06X}", "end": f"0x{base + 0x3FFFF:06X}", **cluster_map[base]}
        for base in sorted(cluster_map)
    ]

    readme_in_sync = check_readme_grid(root, registry)

    return {
        "totals": {
            "funcs": sum(r["funcs"] for r in regions.values()),
            "bytes": sum(r["bytes"] for r in regions.values()),
            "bound_funcs": len(bound_by_addr),
            "bound_bytes": sum(lifted[a].get("size", 0) for a in bound_by_addr if a in lifted),
            "registry_entries": len(registry),
        },
        "regions": regions,
        "groups": group_summaries,
        "clusters": clusters,
        "issues": {
            "duplicates": duplicates,
            "unknown_bound": unknown_bound,
            "untested_groups": untested_groups,
            "readme_out_of_sync": not readme_in_sync,
            "unregistered_bound": unregistered_bound,
        },
    }


def _pct(part, whole):
    return 0.0 if not whole else (part * 100.0) / whole


def format_report(report, show_clusters=False):
    lines = []
    totals = report["totals"]
    regions = report["regions"]
    gt = regions["game_text"]
    lt = regions["lib_text"]
    sdk = regions["sdk"]

    lines.append("DOA2U Whole-Binary Decompilation Audit")
    lines.append("======================================")
    lines.append(
        f"Whole binary : {totals['funcs']:,} funcs ({totals['bytes']:,} B) | "
        f"game_decomp bound: {totals['bound_funcs']} ({_pct(totals['bound_funcs'], totals['funcs']):.2f}% funcs, "
        f"{_pct(totals['bound_bytes'], totals['bytes']):.2f}% bytes)"
    )
    lines.append(
        f"Game .text   : {gt['funcs']:,} funcs ({gt['bytes']:,} B) | "
        f"bound: {gt['bound_funcs']} ({_pct(gt['bound_funcs'], gt['funcs']):.2f}% funcs, "
        f"{_pct(gt['bound_bytes'], gt['bytes']):.2f}% bytes) | "
        f"Ghidra tracked: {gt['tracked_funcs']} ({_pct(gt['tracked_funcs'], gt['funcs']):.2f}%)"
    )
    lines.append(
        f"Lib .text    : {lt['funcs']:,} funcs ({lt['bytes']:,} B) — XAPI/CRI/CRT (replaced at API boundary)"
    )
    lines.append(
        f"SDK sections : {sdk['funcs']:,} funcs ({sdk['bytes']:,} B) — D3D/DSOUND/XNET/XONLINE/XPP/etc. (replaced at API boundary)"
    )
    lines.append("")
    lines.append("RECOMP_DECOMP Groups")
    lines.append("--------------------")
    lines.append(
        f"{'Group':16s} {'Funcs':>5s} {'Bytes':>7s} {'Reg':>5s} {'CTest':>6s}  Source"
    )
    for g in report["groups"]:
        tested = "yes" if g["tested"] else "NO"
        lines.append(
            f"{g['group']:16s} {g['funcs']:5d} {g['bytes']:7,d} {g['registered']:5d} {tested:>6s}  {g['source'] or '(missing)'}"
        )

    if show_clusters:
        lines.append("")
        lines.append(".text Subsystem Clusters (256 KB buckets)")
        lines.append("-----------------------------------------")
        lines.append(
            f"{'Range':19s} {'Region':10s} {'Funcs':>5s} {'Bytes':>8s} {'Bound':>5s} {'Tracked':>7s}"
        )
        for c in report["clusters"]:
            lines.append(
                f"{c['start']}-{c['end']} {c['region']:10s} {c['funcs']:5d} {c['bytes']:8,d} {c['bound']:5d} {c['tracked']:7d}"
            )

    issues = report["issues"]
    lines.append("")
    lines.append("Hygiene Checks")
    lines.append("--------------")
    lines.append(f"Duplicate group bindings : {len(issues['duplicates'])}")
    lines.append(f"Unknown bound addresses  : {len(issues['unknown_bound'])}")
    lines.append(
        f"Untested decomp groups   : {len(issues['untested_groups'])}"
        + (f" ({', '.join(issues['untested_groups'])})" if issues["untested_groups"] else "")
    )
    lines.append(
        f"README grid in sync      : {'no' if issues['readme_out_of_sync'] else 'yes'}"
    )
    lines.append(
        f"Registry drift (unbound) : {len(issues['unregistered_bound'])} bound functions not yet marked bound/tested in function_status.json"
    )
    return "\n".join(lines)


def export_manual_functions(root=ROOT, group_names=None):
    """Return sorted hex addresses for the selected RECOMP_DECOMP groups."""
    groups = parse_group_bindings(root)
    available = {g["group"]: g for g in groups}
    if group_names is not None:
        if not group_names:
            raise ValueError("--groups selected no RECOMP_DECOMP group names")
        unknown = [name for name in group_names if name not in available]
        if unknown:
            raise ValueError(
                f"unknown RECOMP_DECOMP group(s): {', '.join(unknown)} "
                f"(known: {', '.join(sorted(available))})"
            )
        selected = [available[name] for name in group_names]
    else:
        selected = groups
    addrs = sorted({addr for g in selected for addr, _ in g["bindings"]})
    return [f"0x{addr:08X}" for addr in addrs]


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--clusters", action="store_true", help="Show 256 KB .text cluster breakdown")
    parser.add_argument("--json", action="store_true", help="Output JSON report")
    parser.add_argument(
        "--export-manual",
        metavar="FILE",
        help="Write a --manual-functions JSON address list for graduated RECOMP_DECOMP groups",
    )
    parser.add_argument(
        "--groups",
        default=None,
        help="Comma-separated RECOMP_DECOMP group names to include with --export-manual (default: all)",
    )
    parser.add_argument(
        "--check",
        action="store_true",
        help="Exit non-zero on duplicate/unknown bindings, untested groups, or README grid drift",
    )
    parser.add_argument(
        "--strict-registry",
        action="store_true",
        help="With --check, also fail if any game_decomp.c binding is not marked bound/tested in function_status.json",
    )
    args = parser.parse_args(argv)

    if args.export_manual:
        selected = (
            [g.strip() for g in args.groups.split(",") if g.strip()]
            if args.groups is not None
            else None
        )
        try:
            addrs = export_manual_functions(ROOT, selected)
        except ValueError as err:
            print(f"error: {err}", file=sys.stderr)
            return 2
        out = Path(args.export_manual)
        out.parent.mkdir(parents=True, exist_ok=True)
        out.write_text(json.dumps(addrs, indent=2) + "\n", encoding="utf-8")
        print(f"wrote {len(addrs)} manual function addresses to {out}")
        return 0

    report = audit(ROOT)
    if args.json:
        print(json.dumps(report, indent=2))
    else:
        print(format_report(report, show_clusters=args.clusters))

    if args.check:
        issues = report["issues"]
        failed = (
            bool(issues["duplicates"])
            or bool(issues["unknown_bound"])
            or bool(issues["untested_groups"])
            or bool(issues["readme_out_of_sync"])
            or (args.strict_registry and bool(issues["unregistered_bound"]))
        )
        return 1 if failed else 0
    return 0


if __name__ == "__main__":
    sys.exit(main())
