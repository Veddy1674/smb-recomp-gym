from pathlib import Path
from time import perf_counter

import numpy as np
import stable_retro as retro

from smb_native import SMBEnv
from run_envs import get_tas_actions, get_lag_frames

# change these paths according to your setup
# NOTE: there currently isn't any checksum to verify whether the ROM or FM2 is valid!
ROM_PATH = Path("assets/smb.nes")
TAS_FM2_PATH = Path("benchmark/warpless.fm2")
TAS_LAG_PATH = Path("benchmark/warpless_lag.txt") # for smb_native, which doesn't simulate lag frames!
OUTPUT = Path("benchmark/") # output for logging and graphs

RAM_SIZE = 2048 # NES System RAM

# addresses excluded from the "filtered" comparison, (start, end) both inclusive
EXCLUSION_RANGES = [
    (0x0100, 0x01FF), # stack: JSR return addresses etc
    (0x00F0, 0x00FF), # sound, 16 addresses
    (0x07B0, 0x07BB), # sound, 12 addresses
    (0x07BD, 0x07C1), # sound, 5 addresses
    (0x07C4, 0x07C7), # sound, 4 addresses
    (0x07CA, 0x07CA), # sound, 1 address
]
FILTER_LABEL = "w/o stack & sound"

def build_comparable_mask() -> np.ndarray:
    # shape (RAM_SIZE,), True = address is compared, False = address is ignored
    comparable = np.ones(RAM_SIZE, dtype=bool)

    for start, end in EXCLUSION_RANGES:
        comparable[start:end + 1] = False # +1 because end is inclusive

    return comparable

def find_valid_frame(index: int, valid_indices: np.ndarray) -> int:
    # first non-lag frame at or after index
    position = np.searchsorted(valid_indices, index)

    # went past the last valid frame, backtrace to it
    if position == len(valid_indices):
        return int(valid_indices[-1])

    return int(valid_indices[position])

def run_stable_retro(actions: np.ndarray) -> tuple[float, np.ndarray]:
    try:
        env = retro.make(
            game="SuperMarioBros-Nes-v0",
            state=retro.State.NONE,
            render_mode="headless",
            obs_type=retro.Observations.RAM,
            use_restricted_actions=retro.Actions.ALL
        )
    except FileNotFoundError:
        raise ValueError("'SuperMarioBros-Nes-v0' not found, try running: python -m stable_retro.import {FOLDER WHERE YOUR ROM IS, e.g: 'assets/'}")

    env.reset()

    t = perf_counter()

    # loop
    all_ram = []
    for action in actions:
        # obs is the RAM itself, shape is 10240 (all memory), slice to 2048 (System RAM)
        # copy so the whole 10240 buffer isn't kept alive through the view
        ram = env.step(action)[0][:RAM_SIZE].copy()
        all_ram.append(ram)

    t = perf_counter() - t
    env.close()

    return t, np.array(all_ram)

def run_smb_native(actions: list[int], lag_frames: set[int]) -> tuple[float, np.ndarray]:
    env = SMBEnv()
    env.reset(preset="ColdBoot")

    t = perf_counter()

    # loop
    all_ram = []
    for i, action in enumerate(actions):
        if i in lag_frames:
            # this will copy the last frame's RAM, but not via all_ram[-1] as it
            # might cause an IndexError if lag frames contain "0"
            all_ram.append(env.ram.copy())
            continue
        
        env.step(action)

        all_ram.append(env.ram.copy())

    return perf_counter() - t, np.array(all_ram)

if __name__ == "__main__":
    OUTPUT.mkdir(parents=True, exist_ok=True)

    ACTIONS, _, ACTIONS_NP = get_tas_actions(TAS_FM2_PATH)
    LAG_FRAMES = get_lag_frames(TAS_LAG_PATH)

    print(f"Verifying RAM matching between smb-native and stable-retro...")

    t = perf_counter()

    stable_retro_t, stable_retro_rams = run_stable_retro(actions=ACTIONS_NP)
    print(f"stable-retro done ({stable_retro_t:.2f}s)")

    smb_native_t, smb_native_rams = run_smb_native(actions=ACTIONS, lag_frames=LAG_FRAMES)
    print(f"smb-native done ({smb_native_t:.2f}s)")

    # removing first RAM from smb-native because stable-retro skips the first action, thus shape would mismatch
    smb_native_rams = smb_native_rams[1:]

    print("Shapes:")
    print("  stable-retro:", stable_retro_rams.shape)
    print("  smb-native:", smb_native_rams.shape)

    assert stable_retro_rams.shape == smb_native_rams.shape, (
        "Something went wrong, shapes don't match!\n"
        "The TAS might be corrupted or its lag frames not simulated correctly for smb-native."
    )

    framecount = stable_retro_rams.shape[0]

    # ignore ram compares during lag frames
    # (e.g: frame 2 from coldboot is usually 73.97% match because it compares smb-native's reset()
    # and stable-retro where both reset() and step() were called, the latter 2 times, so it's not fair)
    # (i + 1) because smb_native_rams[1:] shifted the indices by one
    valid_mask = np.array([(i + 1) not in LAG_FRAMES for i in range(framecount)])
    valid_indices = np.where(valid_mask)[0]
    total_valid_frames = len(valid_indices) # excluding lag frames

    comparable_addresses = build_comparable_mask()
    print(f"Filtered comparison uses {comparable_addresses.sum()} / {RAM_SIZE} addresses ({FILTER_LABEL})")

    all_mask = (stable_retro_rams == smb_native_rams) # shape (framecount, RAM_SIZE)
    filtered_mask = all_mask[:, comparable_addresses] # shape (framecount, comparable addresses)

    match_per_frame = all_mask.mean(axis=1) * 100
    filtered_match_per_frame = filtered_mask.mean(axis=1) * 100

    def format_match(i: int) -> str:
        return f"{match_per_frame[i]:.2f}% ({FILTER_LABEL}: {filtered_match_per_frame[i]:.2f}%)"

    def print_single_match(index: int):
        # convert negative index to positive
        if index < 0:
            index = framecount + index

        i = find_valid_frame(index, valid_indices)
        print(f"RAM match at frame {i + 1}: {format_match(i)}")

    print_single_match(99)
    print_single_match(framecount // 2) # halfway
    print_single_match(-999) # 1000 frames before last
    print_single_match(-1) # last frame

    overall_match = all_mask[valid_mask].mean() * 100
    overall_filtered_match = filtered_mask[valid_mask].mean() * 100

    valid_match_per_frame = match_per_frame[valid_mask]
    idx_min = valid_indices[np.argmin(valid_match_per_frame)]
    idx_max = valid_indices[np.argmax(valid_match_per_frame)]

    print(f"Overall RAM match: {overall_match:.2f}% ({FILTER_LABEL}: {overall_filtered_match:.2f}%)")
    print(f"Lowest RAM match: {format_match(idx_min)} at frame {idx_min + 1}")
    print(f"Highest RAM match: {format_match(idx_max)} at frame {idx_max + 1}")

    perfect_matches_count = filtered_mask[valid_mask].all(axis=1).sum()

    print(f"Frames with 100% RAM match ({FILTER_LABEL}): {perfect_matches_count} / {total_valid_frames} ({perfect_matches_count / total_valid_frames * 100:.2f}%)")

    print(f"\nTotal time elapsed: {perf_counter() - t:.2f}s")