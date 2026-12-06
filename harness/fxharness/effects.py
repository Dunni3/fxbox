"""Profile every effect on its own: worst-case block time at each buffer size.

`fx-profile` answers "what buffer can this preset run at". This answers "what
does each effect cost", which is what you need when composing a preset. For
every effect in `fxrender --list-effects` it writes a one-effect preset, then
renders every test signal through it at each block size, twice:

    still    settings never change (how a preset normally runs)
    moving   every setting jumps somewhere new 30 times a second, as sliders
             would (`fxrender --modulate`): the blocks in which settings glide
             and filters are redesigned on the audio thread

Two worst cases are recorded per cell:

    worst             the slowest block seen, including blocks the OS interrupted
    repeatable worst  each block's fastest of the timed passes, then the worst
                      block: the cost of the computation itself

    uv run fx-effects                          # or: PYTHONPATH=harness python3 -m fxharness.effects
    uv run fx-effects --only peak,svf --blocks 64,128

Only the standard library is needed, so it runs on the Pi without the venv.
Profile on the Pi: laptop numbers only prove the plumbing.
"""

import argparse
import json
import platform
import subprocess
import sys
from datetime import datetime
from pathlib import Path

# The most expensive setting of an effect, where cost depends on a setting.
# Everything else is profiled at its defaults (its cost does not depend on
# them). The label is shown in the table.
HEAVY_CASES: dict[str, tuple[str, dict[str, float]]] = {
    "butter_lowpass": ("order 8", {"order": 8}),
    "butter_highpass": ("order 8", {"order": 8}),
    "delay": ("2 s, 90 % feedback", {"time_ms": 2000, "feedback": 90, "mix": 50}),
    "comb_ff": ("50 ms", {"delay_ms": 50}),
    "comb_fb": ("50 ms, 98 %", {"delay_ms": 50, "feedback": 98}),
}


def catalog(fxrender: Path) -> list[dict]:
    out = subprocess.run([str(fxrender), "--list-effects"], capture_output=True, text=True,
                         check=True).stdout
    return json.loads(out)["effects"]


def write_effect_preset(effect: dict, out_dir: Path) -> tuple[Path, str]:
    label, params = HEAVY_CASES.get(effect["id"], ("", {}))
    preset = {
        "format": 1,
        "name": effect["id"],
        "description": f"One {effect['id']} for profiling" + (f" ({label})" if label else ""),
        "buffer_size": 128,
        "chain": [{"effect": effect["id"], "params": params}],
    }
    path = out_dir / f"{effect['id']}.json"
    path.write_text(json.dumps(preset, indent=2) + "\n")
    return path, label


def run_fxrender(fxrender: Path, preset: Path, signal: Path, block: int, repeat: int,
                 modulate: int, stats_path: Path) -> dict:
    cmd = [str(fxrender), "--preset", str(preset), "--in", str(signal), "--block", str(block),
           "--repeat", str(repeat), "--stats-json", str(stats_path), "--quiet"]
    if modulate:
        cmd += ["--modulate", str(modulate)]
    proc = subprocess.run(cmd, capture_output=True, text=True)
    if not stats_path.exists():
        raise RuntimeError(f"fxrender failed: {' '.join(cmd)}\n{proc.stderr}")
    return json.loads(stats_path.read_text())


def markdown_table(rows: list[dict], blocks: list[int], key: str) -> str:
    head = "| effect | " + " | ".join(f"{b} still | {b} moving" for b in blocks) + " |"
    rule = "|---|" + "---:|---:|" * len(blocks)
    lines = [head, rule]
    for r in rows:
        name = r["effect"] + (f" ({r['label']})" if r["label"] else "")
        cells = []
        for b in blocks:
            c = r["blocks"][str(b)]
            cells += [f"{c['still'][key]:.1f}", f"{c['moving'][key]:.1f}"]
        lines.append(f"| {name} | " + " | ".join(cells) + " |")
    return "\n".join(lines)


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--signals", type=Path, default=Path("test_audio"),
                    help="directory of WAVs, searched recursively (default: test_audio)")
    ap.add_argument("--blocks", default="32,64,128,256")
    ap.add_argument("--repeat", type=int, default=5, help="timed passes per render")
    ap.add_argument("--moves-per-second", type=float, default=30.0,
                    help="how often the 'moving' runs change every setting (default 30)")
    ap.add_argument("--only", default="", help="comma-separated effect ids (default: all)")
    ap.add_argument("--fxrender", type=Path, default=Path("build/fxrender"))
    ap.add_argument("--out-dir", type=Path, default=None,
                    help="default: profiles/effects_<host>_<timestamp>/")
    args = ap.parse_args()

    if not args.fxrender.exists():
        sys.exit(f"{args.fxrender} not found; build first (make build)")
    signals = sorted(args.signals.rglob("*.wav"))
    if not signals:
        sys.exit(f"no WAVs under {args.signals}; run `uv run fx-signals` first")
    blocks = [int(b) for b in args.blocks.split(",")]
    only = {s for s in args.only.split(",") if s}

    arch = subprocess.run([str(args.fxrender), "--host"], capture_output=True, text=True,
                          check=True).stdout.strip()
    host = f"{platform.node().split('.')[0]}_{arch}"
    out_dir = args.out_dir or Path("profiles") / f"effects_{host}_{datetime.now():%Y-%m-%d_%H%M%S}"
    (out_dir / "presets").mkdir(parents=True, exist_ok=True)
    (out_dir / "stats").mkdir(exist_ok=True)

    rows = []
    for effect in catalog(args.fxrender):
        if only and effect["id"] not in only:
            continue
        preset, label = write_effect_preset(effect, out_dir / "presets")
        row = {"effect": effect["id"], "label": label, "blocks": {}}
        print(f"{effect['id']}" + (f" ({label})" if label else ""))
        for block in blocks:
            modulate = max(1, round(48000 / block / args.moves_per_second))
            cell = {}
            for mode, mod in (("still", 0), ("moving", modulate)):
                worst = {"max_us": 0.0, "repeatable_max_us": 0.0, "mean_us": 0.0,
                         "worst_signal": "", "repeatable_worst_signal": "", "nonfinite": 0}
                for signal in signals:
                    tag = f"{effect['id']}__{signal.stem}__b{block}__{mode}"
                    s = run_fxrender(args.fxrender, preset, signal, block, args.repeat, mod,
                                     out_dir / "stats" / f"{tag}.json")
                    if s["max_us"] > worst["max_us"]:
                        worst["max_us"], worst["worst_signal"] = s["max_us"], signal.stem
                    if s["repeatable_max_us"] > worst["repeatable_max_us"]:
                        worst["repeatable_max_us"] = s["repeatable_max_us"]
                        worst["repeatable_worst_signal"] = signal.stem
                    worst["mean_us"] = max(worst["mean_us"], s["mean_us"])
                cell[mode] = worst
            cell["budget_us"] = block / 48000 * 1e6
            cell["modulate_every_blocks"] = modulate
            row["blocks"][str(block)] = cell
            print(f"  {block:>4}: still {cell['still']['repeatable_max_us']:7.1f} us "
                  f"(seen {cell['still']['max_us']:7.1f}, on {cell['still']['repeatable_worst_signal']})"
                  f"   moving {cell['moving']['repeatable_max_us']:7.1f} us "
                  f"(seen {cell['moving']['max_us']:7.1f})   budget {cell['budget_us']:.0f} us")
        rows.append(row)

    report = {
        "host": host,
        "platform": platform.platform(),
        "created": datetime.now().astimezone().isoformat(timespec="seconds"),
        "blocks": blocks,
        "repeat": args.repeat,
        "moves_per_second": args.moves_per_second,
        "channels": 2,
        "signals": [str(s) for s in signals],
        "effects": rows,
    }
    (out_dir / "report.json").write_text(json.dumps(report, indent=2) + "\n")
    table = ("Worst-case block time per effect, microseconds, 2 channels. "
             "Repeatable worst (each block's fastest of "
             f"{args.repeat} passes, then the worst block):\n\n"
             + markdown_table(rows, blocks, "repeatable_max_us")
             + "\n\nSlowest block seen in any pass (includes blocks the OS interrupted):\n\n"
             + markdown_table(rows, blocks, "max_us") + "\n")
    (out_dir / "table.md").write_text(table)
    print("\n" + table)
    print(f"report: {out_dir / 'report.json'}")


if __name__ == "__main__":
    main()
