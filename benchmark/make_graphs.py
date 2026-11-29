import json
from pathlib import Path

import matplotlib
matplotlib.use('Agg')

import matplotlib.pyplot as plt

# change this path according to your setup
OUTPUT = Path("benchmark/results/")
RESULTS = OUTPUT / "results.jsonl"

LABELS = {
    "nes_py": "nes-py",
    "stable_retro": "stable-retro",
    "smb_native": "smb-native",
}

def make_single_env_fps_graph(results: dict, output: Path):
    rows = sorted(results.values(), key=lambda r: r["fps"])
    base = results["nes_py"]["fps"]

    envs = []
    for r in rows:
        val = r["env"]
        env = LABELS.get(val, val)

        envs.append(env)

    fps = [r["fps"] for r in rows]
    colors = ["#f4892c" if r["env"] == "smb_native" else "#ceba61" for r in rows]

    # biggest (max - min) relative to the median, across all envs
    spread_percent = max((r["max"] - r["min"]) / r["median"] * 100 for r in rows)

    fig, ax = plt.subplots(figsize=(9, 2.2 + 0.7 * len(rows)))
    bars = ax.barh(envs, fps, color=colors, height=0.55)
    
    ax.set_xlabel("Frames per second\nA frame is step() + rendering")

    ax.bar_label(bars, labels=[f"{v:,.0f} FPS ({v / base:.1f}x)" for v in fps], padding=4)
    ax.grid(axis="x", alpha=0.25)
    ax.set_axisbelow(True)

    for side in ("top", "right"):
        ax.spines[side].set_visible(False)

    r0 = rows[0]
    fig.text(
        x = 0, y = -.1,
        s = f"{r0['cpu']} | RGB Rendering | Median of multiple runs, max spread: {spread_percent:.1f}%",
        fontsize=8, color="#ADADAD",
    )

    fig.savefig(output / "single_env_fps.svg", bbox_inches="tight")

def main():
    results = {}
    for line in RESULTS.read_text(encoding="utf-8").splitlines():
        r = json.loads(line)
        results[r["env"]] = r
    
    make_single_env_fps_graph(results, OUTPUT)

if __name__ == "__main__":
    main()