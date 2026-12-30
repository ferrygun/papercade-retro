#!/usr/bin/env python3
"""Summarise Sticky Boy frame-rate from a serial log."""
import re, sys, statistics as st
log = open(sys.argv[1], errors='replace').read().splitlines()
upd, clock = [], []
for l in log:
    m = re.search(r'PLAYER_DISPLAY_UPDATE,mode,(\d+),n,(\d+),driven,(\d+),gap_us,(-?\d+),busy_us,(-?\d+),total_us,(-?\d+)', l)
    if m: upd.append(tuple(map(int, m.groups())))
    m = re.search(r'PLAYER_CLOCK,frames,(\d+),elapsed_us,(\d+),cpu_us,(\d+)', l)
    if m: clock.append(tuple(map(int, m.groups())))
print(f"Lines: {len(log)}  display updates: {len(upd)}  clock samples: {len(clock)}\n")
if clock:
    fps = [f*1e6/e for f, e, _ in clock]; cpu = [c/e*100 for _, e, c in clock]
    print(f"Emulator speed : {st.mean(fps):5.1f} fps avg (target 59.7)  min {min(fps):.1f}")
    print(f"Emulator CPU   : {st.mean(cpu):5.0f}% of real time\n")
gaps = [g/1000 for *_, g, b, t in upd if g > 0]
busy = [b/1000 for *_, b, t in upd if b > 0]
if gaps:
    gaps.sort(); n = len(gaps)
    print(f"Screen updates : {1000/st.median(gaps):5.1f} fps median  ({1000/st.mean(gaps):.1f} avg)")
    print(f"Gap between    : median {st.median(gaps):.0f} ms, p90 {gaps[min(n-1,int(n*.9))]:.0f} ms, worst {gaps[-1]:.0f} ms")
if busy:
    print(f"Panel busy     : median {st.median(busy):.0f} ms per refresh")
if not upd and not clock:
    print("No game timing found. Was a game running during the capture?")
