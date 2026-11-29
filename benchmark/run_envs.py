from contextlib import contextmanager
from datetime import datetime
import gc
from importlib.metadata import version
import json
import os
from pathlib import Path
import platform
import shutil
import statistics
import subprocess
import sys
from time import perf_counter
from typing import Callable

from nes_py import NESEnv
from nes_py._rom import ROM
import nes_py.nes_env as nes_env
import numpy as np
from PIL import Image
import stable_retro as retro

from smb_native import SMBEnv

# change these paths according to your setup
# NOTE: there currently isn't any checksum to verify whether the ROM or FM2 is valid!
ROM_PATH = Path("assets/smb.nes")
TAS_FM2_PATH = Path("benchmark/warpless.fm2")
TAS_LAG_PATH = Path("benchmark/warpless_lag.txt") # for smb_native, which doesn't simulate lag frames!
OUTPUT = Path("benchmark/results") # output for logging and graphs
PINNED_CORE = 1 # logical cpu the benchmark is locked to, so the OS can't move it between cores

def set_governor(core: int, governor: str) -> bool:
    if shutil.which("cpupower") is None:
        return False

    # using -n so it fails if no root
    command = ["sudo", "-n", "cpupower", "-c", str(core), "frequency-set", "-g", governor]

    result = subprocess.run(command, capture_output=True, text=True)
    return result.returncode == 0

def read_sysfs(path: str) -> str | None:
    try:
        return Path(path).read_text().strip()
    except OSError:
        return None

@contextmanager
def performance_governor(core: int):
    path = f"/sys/devices/system/cpu/cpu{core}/cpufreq/scaling_governor"
    previous = read_sysfs(path) # None on non-linux or no cpufreq

    changed = False
    if sys.platform == "linux" and previous not in (None, "performance"):
        changed = set_governor(core, "performance")
        if not changed:
            print(f"Warning: Could not set governor (still '{previous}'), continuing anyway")
    try:
        yield
    finally:
        if changed:
            assert previous is not None
            set_governor(core, previous) # restore

def pin_to_core(core: int) -> None:
    # linux only: restricts this process to a single core
    if not hasattr(os, "sched_setaffinity"):
        return

    os.sched_setaffinity(0, {core})

def timed_call(func: Callable[..., tuple[float, np.ndarray, int]], **kwargs):
    gc.collect()
    gc.disable()
    try:
        return func(**kwargs)
    finally:
        gc.enable()

def get_tas_actions(path: Path) -> tuple[list[int], list[int], np.ndarray]:
    with open(path, "r", encoding="utf-8") as f:
        data = f.readlines()

    # here the string "romChecksum base64:" could be checked to verify the checksum

    idx = -1 # index of the first action
    actions: list[int] = []

    # find first action
    for i, line in enumerate(data):
        line = line.strip()

        if line.startswith("|0"): # ignore "|1|..." (console reset)
            idx = i
            break

    assert idx != -1, f"Could not find the first action in the TAS file: {path}"

    for line in data[idx + 1:]:
        # parse action
        fields = line.strip().split("|")
        if len(fields) < 3:
            raise ValueError(f"Invalid line {line} in: {path}")

        mask = 0
        for i, char in enumerate(fields[2]): # get player 1 input
            if char != ".":
                mask |= 1 << i
        
        actions.append(mask)

    # inverts bits order
    inverted = [int(f"{act:08b}"[::-1], 2) for act in actions]

    # to numpy array (for stable_retro)
    bits = np.unpackbits(
        # using "inverted" as base
        np.array(inverted, dtype=np.uint8)[:, None], # shape 8 to 9
        axis=1,
        bitorder="little"
    )
    
    # stable retro has different input order:
    # ['B', None, 'SELECT', 'START', 'UP', 'DOWN', 'LEFT', 'RIGHT', 'A']
    retro_arr = bits[:, [1, 2, 3, 4, 5, 6, 7, 0]]
    retro_arr = np.insert(retro_arr, 1, 0, axis=1)
    retro_arr = retro_arr[1:] # ignore first action - NOTE: I'm not sure why, but this makes it sync

    return actions, inverted, retro_arr

# for smb-native, as it doesn't simulate lag frames
def get_lag_frames(path: Path) -> set[int]:
    with open(path, "r", encoding="utf-8") as f:
        data = f.readlines()

    lags = set()
    for line in data:
        line = line.strip()
        if line == "":
            continue
        
        try:
            frame = int(line)
        except ValueError:
            raise ValueError(f"Invalid line {line} in: {path} (int cast failed)")
        
        lags.add(frame)

    return lags

def cpu_name() -> str:
    try:
        with open("/proc/cpuinfo", encoding="utf-8") as f:
            for line in f:
                if line.startswith("model name"):
                    return line.split(":", 1)[1].strip()
    except OSError:
        pass
    return platform.processor()

def run_tas(OUTPUT: Path, envname: str, shortname: str, runs: int, warmup: int, func: Callable[..., tuple[float, np.ndarray, int]], **kwargs) -> dict:
    for _ in range(warmup):
        timed_call(func, **kwargs)
    
    results = [timed_call(func, **kwargs) for _ in range(runs)] # stores (time, rendered frame, frame count)
    times = [r[0] for r in results]

    median = statistics.median(times)

    rendered_frame, framecount = results[-1][1:3] # -1 is arbitrary
    fps = framecount / median
    
    result = {
        "env": shortname,
        "framecount": framecount,
        "runs": runs,
        "times": times,
        "median": median,
        "min": min(times),
        "max": max(times),
        "fps": fps,
        "cpu": cpu_name(),
        "python": platform.python_version(),
        "pinned_core": PINNED_CORE,
        "governor": read_sysfs(f"/sys/devices/system/cpu/cpu{PINNED_CORE}/cpufreq/scaling_governor"),
        "libs": {lib: version(lib) for lib in ("nes_py", "stable-retro", "numpy")},
        "timestamp": datetime.now().isoformat(timespec="seconds"),
    }

    # append in results file
    with open(OUTPUT / "results.jsonl", "a", encoding="utf-8") as f:
        f.write(json.dumps(result) + "\n")

    # print results
    png = OUTPUT / f"{shortname}_end.png"
    Image.fromarray(rendered_frame).save(png)

    print(f"{envname} is done:")
    print(f"  Took: {median:.3f}s")
    print(f"  FPS: {fps:.1f}")
    print(f"  Last rendered frame was saved as: {png}")

    return result

def bench_nes_py(rom_path: Path, actions: list[int]) -> tuple[float, np.ndarray, int]:
    class DummyROM(ROM):
        def __init__(self, rom_path):
            super().__init__(rom_path)

            # with numpy 2.x: uint8 * 1024 overflows, so a wider dtype is used:
            self.raw_data = self.raw_data.astype(np.int64)

        # nes 2.0 headers use bytes 11-15, which nes_py fail to read
        @property
        def _zero_fill(self):
            return 0

    nes_env.ROM = DummyROM # type: ignore
    
    env = NESEnv(str(rom_path))
    env.reset()

    t = perf_counter()

    # loop
    s = None
    for action in actions:
        s = env.step(action)[0]

    env.step(0) # for unknown reasons, nes_py is 1 frame behind stable-retro and the recomp, this fixes it

    t = perf_counter() - t
    assert s is not None

    s = np.array(s) # copy
    env.close()

    return t, s, len(actions)

def bench_smb_native(actions: list[int], lag_frames: set[int]) -> tuple[float, np.ndarray, int]:
    env = SMBEnv()
    env.reset(preset="ColdBoot")

    t = perf_counter()

    # loop
    s = None
    for i, action in enumerate(actions):
        if i in lag_frames:
            continue
        
        env.step(action)

        s = env.get_frame(render_mode="rgb")

    t = perf_counter() - t
    assert s is not None

    return t, s, len(actions)

def bench_stable_retro(actions: np.ndarray) -> tuple[float, np.ndarray, int]:
    env = retro.make(
        game="SuperMarioBros-Nes-v0",
        state=retro.State.NONE,
        render_mode="rgb_array",
        use_restricted_actions=retro.Actions.ALL
    )
    
    env.reset()

    t = perf_counter()

    # loop
    s = None
    for action in actions:
        s = env.step(action)[0]

    t = perf_counter() - t
    assert s is not None

    env.close()

    # +1 to account for the first action removed
    return t, s, len(actions) + 1

def main():
    OUTPUT.mkdir(parents=True, exist_ok=True)

    ACTIONS, ACTIONS_INV, ACTIONS_NP = get_tas_actions(TAS_FM2_PATH)
    LAG_FRAMES = get_lag_frames(TAS_LAG_PATH)

    NES_PY_RUNS = 5
    NES_PY_WARMUP = 1

    STABLE_RETRO_RUNS = 10
    STABLE_RETRO_WARMUP = 1

    SMB_NATIVE_RUNS = 50
    SMB_NATIVE_WARMUP = 3

    # quick test for stable-retro, as it is executed last, if it fails
    # to run all the time is wasted and results.jsonl will be partially filled
    try:
        retro.make("SuperMarioBros-Nes-v0").close()
    except FileNotFoundError:
        raise ValueError("'SuperMarioBros-Nes-v0' not found, try running: python -m stable_retro.import {FOLDER WHERE YOUR ROM IS, e.g: 'assets/'}")

    print("Benchmarking each backend multiple times (with warmups)...")
    pin_to_core(PINNED_CORE)

    t = perf_counter()

    run_tas(
        OUTPUT,
        envname="\"nes-py\"/\"gym-super-mario-bros\"",
        shortname="nes_py",
        runs=NES_PY_RUNS,
        warmup=NES_PY_WARMUP,

        func=bench_nes_py,
        rom_path=ROM_PATH,
        actions=ACTIONS_INV
    )

    run_tas(
        OUTPUT,
        envname="\"smb-native\"",
        shortname="smb_native",
        runs=SMB_NATIVE_RUNS,
        warmup=SMB_NATIVE_WARMUP,

        func=bench_smb_native,
        actions=ACTIONS,
        lag_frames=LAG_FRAMES
    )

    run_tas(
        OUTPUT,
        envname="\"stable-retro\"",
        shortname="stable_retro",
        runs=STABLE_RETRO_RUNS,
        warmup=STABLE_RETRO_WARMUP,

        func=bench_stable_retro,
        actions=ACTIONS_NP
    )

    print(f"\nTotal time elapsed: {perf_counter() - t:.2f}s")

if __name__ == "__main__":
    if "--set-governor" in sys.argv: # optional arg
        with performance_governor(PINNED_CORE):
            main()
    else:
        main()