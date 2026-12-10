# MH4U on the Vita: a whole-frame budget, then structural work toward native-class performance

## Intent

The goal is a steady 30 fps for Monster Hunter 4 Ultimate in every area, at native settings (1x),
with room for 1.25x internal resolution or a HUD-only 1.5x. Later, it should also run at the game's
own unlocked frame rate once the mod's 30 fps cap is lifted.

The Vita's CPU is faster than the 3DS's ARM11, and MH4U's ARM code already runs natively on it
(`src/core/arm/vita`). So performance near a real 3DS's, or better, should be reachable. We get
there by finding where the Vita does work the 3DS doesn't, or does the same work more expensively,
and changing that structurally. Shaving percentages off the current code paths is not the method.

This document covers the first phase: a complete, measured budget. It also covers how that budget
turns into a ranked list of structural projects. Each project then gets its own design.

## What we know (2026-12-10)

- **Scene:** heavy scenes (Rathian plus wind-blown leaves, slots 1 and 5) run at speed ~97-99% but
  only 27-28 fps. The game misses frames inside emulated time (frames delivered 0.91-0.95).
  - `clock=125` brings frames delivered to 0.99 and gains ~1 fps; 150% adds nothing more.
  - The remaining gap is real time: speed ~96.7%.
  - Light scenes (slot 2) are unaffected by the clock.
- **No regression:** 0.4.8, 0.4.9 and 0.4.10 run alike. The slowdown is not caused by savestates
  either: it appears in normal play once Rathian has been in the area, and it persists after she
  leaves.
- **Emulated time:** `GuestTickHz` charges one 3DS tick per A9 cycle spent in game code, and the
  clock is paused during the emulator's own upcalls. Anything that stalls the A9 inside game code
  is therefore charged to the game:
  - faults on held pages (~2,200/s, ~15 us each, measured 2026-12-09)
  - cache and TLB misses
  - accesses to slow memory types, such as the CDRAM pool that GPU-written FCRAM moves to
    (`guest_gpu_memory.cpp`)
  
  The A9 should do more per cycle than an ARM11, so missed frames at 100% mean those stalls are
  large.
- **Core 0 (emulation thread)** is busy 936-980 ms per second in slot 1. The game's code and the
  emulator's GPU-command preparation share it:
  - list scan ~105 ms/s
  - cleans ~15 ms/s after 0.4.10
  - page holds and faults
  - PICA register writes
- **Core 1 (render thread):** ~808 ms/s.
- **Vita GPU:** ~66% busy in slot 1.
- **GPU fragment cost** (2026-11-24 notes) scales with pixels times instructions per pixel. It is
  the limit at 1.5x, not at 1x.
- **PMU access:** the kernel module (`vita_native/src/cycles.c`) gives user code the per-thread
  cycle counter. ThreadMgr saves only PMCR, PMCCNTR and PMUSERENR per thread; the six event
  counters are not saved.

## Goals

1. **A budget table per scene.** For each scene in a fixed set, a table of where every millisecond
   of each Vita core goes in one second of play, and where every emulated-CPU cycle goes. Every
   number is measured, not estimated. The table is reproducible from one script run per scene.
2. **A ranked list of structural projects,** each with its measured share of the budget, its
   expected gain toward the goal, its risk, and a rough size.
3. **Repeatability:** the same tooling re-measures after each project, so progress shows in the
   same table.

## Non-goals

- Code changes to the hot path in this phase. Measurement may add counters behind diagnostics
  flags, but nothing that changes behaviour or speed in release or tools builds.
- The 3DS keyboard and the quest counter (known slow, documented; checked last).
- MHXX. The same tooling should work for it later, but it is not measured now.

## Anti-goals (a failure even if it "works")

- Any measurement that perturbs what it measures by more than ~2% of speed in the diagnostics
  build, without saying how much.
- Lowering the main render resolution (standing rule).
- Changes that hurt other games, or that can't be merged (standing rule: mergeable, one fix per
  commit, with its measurement).
- Picking a project before the table exists.

## Constraints

- Vita OLED at 444 MHz (default clocks), retail firmware, kernel module 105, which can't unload
  (reboot to change it). New kernel-side counters mean a module version bump and a reboot.
- Console runs go one at a time, through the existing scripts (`vita-tests/b1pace.sh`,
  `b1lib.sh`). Never force-close Azahar. User settings are backed up and restored per run. Only
  tools and diagnostics builds read `launch.txt`.
- Diagnostics builds already carry `perflog`, `scanprof` and the slice timers; build on those.
- **Scene set** (savestates, MH4U title 0004000000126300):
  - slot 1: Rathian on screen in the open field
  - slot 5: the same field after Rathian has been there (saved 2026-12-10)
  - slot 2: heaviest open field, no monster
  - slot 4: Val Habar village (render-thread bound)
  - slot 7: Primal Forest at night (GPU-heavy)
  - slot 8: Primal Forest area 1
  
  Each scene is measured at 1x and 1.25x in the same session (see Run shape).
- Savestate runs reproduce what normal play shows (checked 2026-12-10), so they are valid for this
  phase. One normal-load session confirms the final table for slot 1's area.

## Approaches considered

- **A. Measure the whole budget first, then pick structural projects by measured share.**
  Picked by the user. Costs ~1-2 days before code gains. It avoids weeks spent on a restructure
  that doesn't address the real limit; today's savestate suspicion showed how easily a plausible
  cause is wrong.
- **B. Start moving GPU command preparation off core 0 now.** Rejected for now: it is weeks of
  synchronisation work chosen on a day-old breakdown of one scene. It does nothing if stalls inside
  game code are the limit, which the `clock=125` result hints at. It stays a likely candidate
  for phase 2.
- **C. Raise the emulated clock to 125% and keep optimising piece by piece.** Rejected by the
  user as the strategy. A 125% default for MH4U may still ship as a separate, measured change.

## Design (phase 1)

### 1. Where the game's cycles go: PMU event counters around game-code slices

- Count, per guest slice (entry to exit of native game code on the emulation thread):
  - cycles
  - data-cache misses (L1D refill)
  - TLB misses (data and instruction micro-TLB / main TLB refills, as the A9 offers)
  - exceptions taken
  - instruction-cache misses
  - external memory requests (if the A9's event set allows a usable proxy for uncached/CDRAM
    traffic)
- The six counters are not saved per thread. In the default folded mode, a guest slice runs
  through the module's own vectors with Sony's interrupts masked (GIC PMR) from install to
  uninstall (`vita_native/src/native.c`), so nothing preempts it. Read the counters in the
  kernel at the slice's entry and exit; no user-mode access is needed. *(Builder-check call:
  preemption detection is only needed for the old resident mode, which is out of scope.)*
- Faults and exits that happen inside a slice are counted separately, with their total cycles, so
  the table shows what fraction of the game's charged time is the emulator's coherence machinery.
- Where kernel-side setup is needed (enabling event counters, selecting events), it goes in the
  kernel module, behind a versioned call. A module bump is acceptable; it needs a reboot.

### 2. Where each core's time goes

- **Emulation thread (core 0).** Split into:
  - game code (from 1)
  - upcalls by kind (HLE services, GSP command handling, list scan, cleans, page holds and faults,
    PICA writes)
  - waits
  
  Reuse the slice timers and `scanprof` stages.
- **Render thread (core 1):** its existing counters, plus waits on the GPU.
- **Other threads** (audio, background, workers): busy time per thread.
- **Vita GPU:** busy share, and per-pass time (`perflog syncpasses`).
- Report per second, steady state (skip the first ~30 lines of perf output, which are from before
  the state loads).

### 3. The 3DS-equivalent column

For each emulated-CPU line, also report the cost a real 3DS would pay, where it can be known:
zero for faults, page holds and cleans, which the 3DS doesn't have. The gap between the columns
is what structural work can win. This is an annotation in the analysis script, not a measurement.

### 4. The table and the ranking

- One analysis script (extending `vita-tests/b1split.py` or a sibling) turns the perf output of a
  run into the table, as text and CSV under `vita-tests/out/`.
- A short report (`docs/perf/2026-12-mh4u-budget.md` in this repo, repo-relative paths only) holds:
  - the tables for all scenes at 1x and 1.25x
  - the ranked project list (share of budget, expected gain, risk, size)
  - the recommendation for phase 2

### 5. Validation

- Overhead of the counters: the same diagnostics build with counters on and off, slot 2, three runs
  each. Report the difference.
- Sanity: per-core totals add up to within ~3% of wall time per second. Game-code cycles at 100%
  clock match the emulated tick count within the known pause rules.

## Measurement rules (settled after the builder check; the author's calls)

- **Run shape (minimise console time; the user's request):** start-up costs ~55-70 s a run, so
  every pass is ONE Azahar session (tools/diagnostics build, launched once) driven through the
  command file:
  - for each slot in order: `load N`, `scale 1`, ~3 s settle, 5 s still, 10 s holding LEFT;
  - then `load N` again, `scale 1.25`, the same 3 + 5 + 10 s;
  - then the next slot.
  
  About 45 s per slot, ~5 min per pass for six slots, plus one start-up. `scale` is a runtime pin
  (`Config::Pin`); confirm the user's settings file is unchanged after each pass (standing rule).
- **Phases:** the table reports the still phase, the moving phase and both together, as separate
  columns. Past figures (27-28 fps, 936-980 ms/s) were whole-run averages without the first
  seconds; the "both" column compares with them, with the caveat that the phases are now shorter.
- **Ranking rule (follows from the goal "30 fps in every area at 1x first"):** first by the
  worst scene's gap to 30 fps at 1x. For each scene, the limiting resource is the one with the
  least slack: core 0, core 1 or the GPU. A project's expected gain is its share of the limiting
  resource in the scenes where that resource limits. 1.25x is a second, separate ranking that
  matters only after the 1x floor is met.
- **Repeats:** two passes (two sessions, so start-up variance is included too); slot 1 is
  measured twice within each pass, because Rathian's movement changes run-to-run by ~1-2%. The
  CSV carries the spread. A line that differs by less than the spread is not used to rank.
- **Mergeability (standing rule):** counters live in-tree behind diagnostics flags, one change per
  commit, with no effect on release or tools builds. A kernel module version bump is acceptable.
- **Shader cache:** warm (`programs.bin` present, as in normal play after the first visit), the
  same for every run. Cold-cache cost is a separate, later measurement.
- **Normal-load check:** the user plays one session to the slot 1/5 field with stats on, as on
  2026-12-10. The check passes if the steady state there is within the savestate runs' spread per
  table line (speed, fps, frames delivered, core-0 busy).

## Left to the builder

- Which A9 PMU events best stand for "slow memory type" traffic, and whether one is usable at all
  (verify on console: a synthetic test that reads CDRAM against cached FCRAM is welcome).
- How preemption inside a slice is detected.
- Exact upcall categories: follow the existing timers and keep them consistent with past notes.
- Whether the analysis extends `b1split.py` or is a new script.
- The run order, within the one-run-at-a-time rule.
