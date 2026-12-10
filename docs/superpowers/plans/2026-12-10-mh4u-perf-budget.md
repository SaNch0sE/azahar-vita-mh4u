# MH4U Perf Budget (phase 1) Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Produce a measured per-scene budget, covering where each Vita core's time goes and
where MH4U's own CPU cycles go, plus a ranked list of structural projects. It comes from two short
console sessions.

**Architecture:**
- **Kernel module (version 106):** `azaharRun` optionally counts up to six A9 PMU events around
  the slice, and returns them in `AzaharRunRequest`.
- **App (diagnostics builds only):** accumulates the counts into the native census and logs one
  `perf: guest pmu:` line per second, next to the existing `perf: guest` and `perf: slice time`
  lines.
- **PC side:** one script drives a whole pass in one Azahar session (slots and scales switched
  by the command file). A second script turns the log into the table.

**Tech Stack:** C (vita_native kernel module), C++20 (citra_vita / core), bash (vita-tests),
Python 3 (analysis, `unittest`).

**Spec:** `docs/superpowers/specs/2026-12-10-mh4u-perf-budget-design.md`

## Global Constraints

- No behaviour or speed change in release or tools builds. Every new count is behind
  `ENABLE_VITA_DIAGNOSTICS` or a diag flag. With no events selected, the kernel path does no PMU
  work.
- `AZAHAR_NATIVE_VERSION` goes 105 -> 106. Installing it needs a Vita reboot (ask the user).
- Mergeable, one change per commit, with its measurement in the message. Commit messages end with
  the session's Co-Authored-By/Claude-Session lines.
- Console rules:
  - one run per command, and check the console between runs
  - never `app close` Azahar; quit through the command file
  - the user's settings file `ux0:data/azahar/settings-AZAHMH4UB.txt` must cmp equal to
    `vita-tests/out/own_before_rath1209.txt` after each pass
  - 444 MHz clocks
  - only tools/diagnostics builds read `launch.txt`
- Scene set: slots 1, 5, 2, 4, 7, 8 (title 0004000000126300), each at `scale 1` and `scale 1.25`.
- Run shape, per slot: `load N`, `scale S`, 3 s settle, 5 s still, 10 s holding LEFT. Both scales
  per slot, all slots in ONE session per pass. Slot 1 twice per pass. Two passes in total.
- Repo-relative paths only in committed files; run the local privacy check (its pattern lives outside
  the repo, in the maintainer's notes) before each commit.

## Review Focus

- **A `load N` that fails or stalls** (seen once on slot 4): the pass script must notice within
  its wait and skip that slot with a marker, not measure the previous scene under the new label.
  Covered in Task 3 step 2.
- **The Multicore "seems to be stuck" dialog** blocking the command file (MH4U slot 5 history): the
  pass must detect "no new frame for 20 s" in the log, tap (480,314) once, and record that it did.
  Covered in Task 3 step 2.
- **A second with zero frames or a zero-cycle slice total** (load seconds) must not divide by zero
  or enter averages. Covered in Task 4's tests.
- **Event counter overflow:** 32-bit counters over one second of a 444 MHz core can wrap for the
  cycle-like events. The kernel must return per-call deltas (a call is far below 2^32 events) and
  the app must accumulate in 64-bit. Covered in Task 1 step 3 and Task 2.
- **A crash or error mid-pass while the Vita stays up:** the pass recovers by itself (step 2b),
  logs it, and continues. It stops only when the Vita is unreachable or after 3 restarts. Covered
  in Task 3 steps 2b and 4a.
- **Settings left pinned:** `scale` is a runtime pin. After a pass the settings file must be
  unchanged (cmp). Covered in Task 3 step 3.

---

### Task 1: Kernel: optional PMU event counts per `azaharRun` (module 106)

**Files:**
- Modify: `vita_native/src/azahar_native.h` (`AzaharRunRequest`, `AZAHAR_NATIVE_VERSION`)
- Modify: `vita_native/src/native.c` (`azaharRun`, around the fold_run/resident run)

**Interfaces:**
- Produces, as new fields at the end of `AzaharRunRequest` (version 106):
  - `uint8_t pmu_event[6];` in: the A9 event numbers for counters 0-5; 0 = counter unused. All
    zero = no PMU work at all.
  - `uint32_t pmu_count[6];` out: each counter's delta over this call.
- `AZAHAR_NATIVE_VERSION 106`.

- [ ] **Step 1:** In `azaharRun`, if any `pmu_event[i]` is non-zero: program PMSELR/PMXEVTYPER for
  those counters, zero them (PMXEVCNTR), and enable them (PMCNTENSET bits 0-5). Do this right
  before the slice runs, using the same core `n` it runs on. Read them right after it returns, and
  write the deltas to `pmu_count`. Disable only the event counters you enabled; leave C (bit 31)
  alone. Copy the new fields with the rest of the request (user copy in and out), as the existing
  fields do.
- [ ] **Step 2:** Bump `AZAHAR_NATIVE_VERSION` to 106, with a comment line in the header's version
  notes: "106: pmu_event/pmu_count".
- [ ] **Step 3:** Build the module and the app:
  `cmake --build cmake-build-release-diagnostics --target src/citra_vita/citra_vita.vpk-vpk`
  (with `VITASDK=$HOME/vitasdk`). Expected: success, and `-Werror` clean.
- [ ] **Step 4:** Commit: "vita_native: azaharRun counts up to six PMU events per call (106)".

### Task 2: App: accumulate and log the counts (diagnostics only)

**Files:**
- Modify: `src/core/arm/vita/arm_vita_native.h` (census struct: `std::array<u64, 6> pmu{}`,
  `std::array<u8, 6> pmu_event{}`)
- Modify: `src/core/arm/vita/arm_vita_native.cpp` (fill `pmu_event` into each run request from the
  diag flag; add `run.pmu_count[i]` into `census.pmu[i]`, next to `census.kernel_cycles`)
- Modify: `src/citra_vita/citra_vita_main.cpp:2486-2535` (one more line after `perf: slice time`)

**Interfaces:**
- Consumes: Task 1's fields.
- Produces: diag flag `pmu=E0,E1,E2,E3,E4,E5` (hex A9 event numbers). With the flag present but
  empty (`pmu`), use the default set `03,05,01,02,09,60`: L1D refill, DTLB refill, L1I refill,
  ITLB refill, exception taken, and the A9's first implementation-defined event as a placeholder.
  The builder replaces the last one with the best external-memory event from the Cortex-A9 TRM and
  records the choice in the commit.
- Produces: log line, once per second, after `perf: slice time`:
  `perf: guest pmu: ev XX=N ev XX=N ... cycles C` where C is `kernel_cycles` for the same second.
  Task 4 parses exactly this.

- [ ] **Step 1:** Implement under `#ifdef VITA_DIAGNOSTICS`. Without the flag, `pmu_event` stays all
  zero, so the kernel does nothing.
- [ ] **Step 2:** Build the diagnostics vpk (Task 1 step 3's command). Expected: success.
- [ ] **Step 3:** Commit: "citra_vita: diag flag pmu logs the slices' PMU event counts per second".

### Task 3: One-session pass script

**Files:**
- Create: `vita-tests/b1budget.sh` (outside the repo, like the other test scripts)

**Interfaces:**
- Consumes: `vita-tests/lib.sh`, `b1lib.sh` (`up`, `cmd`, `shot`, `btn`, `b1tap`, `b1quit`,
  `b1running`), `evlog.sh`.
- Produces: `out/bud_<tag>.txt` (the decoded log of the whole pass) and `out/bud_<tag>.idx`. The
  index has one line per phase: `slot scale phase first_line last_line`, with `phase` one of
  `still` or `move`, and line numbers into the decoded log. Task 4 reads both.
- Usage: `b1budget.sh <tag> [abs vpk] ["sgxd flags"]`, with env `SLOTS` (default `1 5 2 4 7 8 1`)
  and `SCALES` (default `1 1.25`).

- [ ] **Step 1:** Arm a launch with `commands` and `statslog=1` and no `load=`. Write the flags
  (default `perflog pmu`) to `ux0:data/azahar/sgxd_flags.txt`. `b1tap`, then wait for the first
  `stats: speed` line.
- [ ] **Step 2:** For each slot, for each scale:
  - `cmd "load N"` and wait up to 40 s for `slot N restored`. On timeout, write `N S skipped` to
    the index and go to the next slot.
  - `cmd "scale S"`, sleep 3, record the still phase's start line, sleep 5, record its end.
  - Hold LEFT 10 s (`btn LEFT 10000000`) and record the move phase's lines.
  - Stuck-dialog handling: if `no new frame for 20 s` appears after the load, tap (480,314) once
    and write `N S dialog` to the index.
- [ ] **Step 2b: Unattended recovery (the user's request: handle crashes and errors without them, unless
  the Vita is off or frozen).** Before each slot, and on any wait timeout, classify the state:
  - **Vita unreachable** (no reply to `fs stat ux0:data/azahar` for 60 s, ping fails): stop the
    pass, write `ABORT vita-unreachable` to the index, and report. This is the only stop that
    needs the user.
  - **Azahar not running** (`b1running` false) — a crash or exit:
    - save `ux0:data/azahar/crash-last.txt` and the newest file in `ux0:data/azahar/crashes/` to
      `out/bud_<tag>_crash<k>.txt`
    - take a screenshot; if a system dialog shows (OK button region), press CROSS once and
      screenshot again
    - if not on Azahar's LiveArea page, open it from the home screen (`b1open mh4u`, with its
      bubble position checked on the screenshot)
    - re-arm, `b1tap`, write `N S crash k` to the index, and continue with the NEXT slot
    - at most 3 restarts per pass, then stop with `ABORT too-many-crashes`
  - **Azahar on its game list** (running, but no `stats: speed` for 30 s after a launch): exit
    through its Exit button (898,521), re-arm, and `b1tap` once.
  - **Stuck-frame dialog** (`no new frame for 20 s`): handled as in step 2.
  - **Commands ignored** (no `slot N restored` and no log activity for 40 s while running):
    screenshot, then one `cmd "load N"` retry. Then skip the slot as in step 2.
  
  Every recovery action goes into the index with the time and is listed in the pass summary.
  Never `app close` Azahar. Never reboot without the user.
- [ ] **Step 3:** At the end: `cmd "scale 1"`, decode the log, `b1quit`, check the user's settings
  file with `cmp`, and print `SETTINGS SAME` or `SETTINGS DIFFER`.
- [ ] **Step 4a: Recovery self-test (no real crash needed):**
  - Simulate "Azahar not running" by starting the pass with Azahar NOT tapped, after making
    `b1tap` fail once through an env hook `B1BUDGET_FAKE_NOTRUNNING=1`. Expected: the script
    classifies it, opens or taps, and continues; the index shows `crash 1`.
  - Simulate "unreachable" with `VITA_AGENT_CONFIG_DIR` pointing to an empty dir. Expected:
    `ABORT vita-unreachable` within ~60 s, with no further actions.
- [ ] **Step 4:** Smoke run with the installed tools build and `SLOTS="2" SCALES="1"`. Expected:
  - the index has `2 1 still a b` and `2 1 move c d`, with b > a and d > c
  - `SETTINGS SAME`
  - Azahar closed
- [ ] **Step 5:** Keep it outside the repo. No commit; note it in the ledger.

### Task 4: Budget table script, test first

**Files:**
- Create: `vita-tests/budget.py`
- Create: `vita-tests/test_budget.py`, with fixture `vita-tests/fixtures/bud_fixture.txt` +
  `.idx` (two phases of three seconds each, made by hand from real lines in
  `out/b1p_1_t0410.txt`, plus a `perf: guest pmu:` line in the Task 2 format)

**Interfaces:**
- Consumes: Task 3's `.txt`/`.idx`, and the existing perf lines (`perf: speed`, `perf: guest`,
  `perf: slice time`, `perf: held faults by outcome`, the render-side counters, `perf: guest pmu`).
- Produces: `budget.py <bud.txt>... --csv out.csv` prints one block per (slot, scale) with
  columns still / move / both, and rows:
  - speed %, game fps, frames delivered
  - core 0: guest code ms, upcall ms by kind, exits ms by kind (svc, fault, held pages, timer),
    other
  - core 1: render busy ms, GPU waits ms
  - GPU busy %
  - guest PMU: events per second and per 1,000 guest cycles
  - "3DS pays": the 3DS-equivalent column (0 for held-page faults, cleans and page holds;
    otherwise the same as the Vita)
  - limiting resource: the one with the least slack
  
  With several files, values are the mean, plus the spread (max - min) in the CSV.

- [ ] **Step 1: Write the failing tests** in `test_budget.py`:
  - `test_phase_averages`: the fixture's still phase gives speed equal to the mean of its three
    `perf: speed` values, rounded to 0.1.
  - `test_zero_frame_second_skipped`: a second with `game 0.0 fps` (load) is excluded from every
    average.
  - `test_pmu_per_kilocycle`: `ev 03=4440 ... cycles 444000` gives L1D refills per 1,000 cycles =
    10.0.
  - `test_limiting_resource`: core 0 at 980 ms/s, core 1 at 808, GPU 66% gives `core 0`.
  - `test_spread_two_files`: the same fixture with speed shifted by +2 gives mean +1, spread 2.
- [ ] **Step 2:** Run `python3 -I -m unittest vita-tests/test_budget.py`. Expected: FAIL
  (ImportError / missing functions).
- [ ] **Step 3:** Implement `budget.py` with the functions the tests import:
  - `parse(path, idx_path) -> dict[(slot, scale, phase), list[dict]]`
  - `summarise(rows) -> dict`
  - `limiting(summary) -> str`
  - `merge(summaries) -> dict` (mean and spread)
- [ ] **Step 4:** Run the tests. Expected: 5 passed.
- [ ] **Step 5:** No repo commit (test scripts live outside the repo); note it in the ledger.

### Task 5: Overhead check, then the two passes

- [ ] **Step 1:** Ask the user to reboot after installing the diagnostics vpk with module 106 (install
  via `up` + `app install`, title AZAHMH4UB checked in param.sfo).
- [ ] **Step 2: Overhead.** `SLOTS="2 2 2" SCALES="1"` with flags `perflog`, then the same with
  `perflog pmu`. Expected: slot 2 speed difference < 2 points. Otherwise report it and choose
  fewer events.
- [ ] **Step 3: Pass 1:** `b1budget.sh p1`, default slots and scales. Expected: ~12 min, the index
  complete or with marked skips, `SETTINGS SAME`.
- [ ] **Step 4: Pass 2:** `b1budget.sh p2`. Same expectations.
- [ ] **Step 5:** `budget.py out/bud_p1.txt out/bud_p2.txt --csv out/budget_1210.csv`. Check
  sanity: per-core totals within 3% of 1,000 ms per second, and guest cycles consistent with
  `perf: guest` ms at 444 MHz.

### Task 6: Report and ranking

**Files:**
- Create: `docs/perf/2026-12-mh4u-budget.md`

- [ ] **Step 1:** Write:
  - the tables (1x, 1.25x)
  - for each scene, its limiting resource
  - the ranked structural projects, each with share of budget, expected gain, risk and size, by the
    spec's ranking rule (worst 1x gap first; 1.25x separate)
  - the recommendation for phase 2
- [ ] **Step 2:** Ask the user for one normal-load session to the slot 1/5 field with stats on, and
  `perflog pmu` in `sgxd_flags.txt`. Check each table line against the pass spread. Note the
  result in the report.
- [ ] **Step 3:** Privacy grep, then commit: "docs: MH4U performance budget on the Vita (phase 1)".
