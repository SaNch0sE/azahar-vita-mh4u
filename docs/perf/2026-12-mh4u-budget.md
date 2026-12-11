# MH4U on the Vita: performance budget (phase 1)

Measured on 2026-12-11. Build `mh4u-beta1` at f0fd9dd8c, diagnostics with PGO USE. The kernel
module is version 106, and its PMU counters are on. Emulated CPU clock 100%, shader cache warm.

**ARM clock: 500 MHz.** The app sets 444 MHz, and the console's clock plugin raised it to 500 for
this title; the log says `clocks: ARM 500 MHz`. That is the clock the game is played at. At 444
MHz, core 0's times would be up to about 12% higher.

**PMU counts are an upper bound.** These passes counted from just before the slice's install to
just after its uninstall: the install itself, and what ran after the mask lifted. 9380fd773
narrows the window to the slice. The next pass will give the exact figures. The time figures
do not depend on this.

Spec: `docs/superpowers/specs/2026-12-10-mh4u-perf-budget-design.md`. Plan:
`docs/superpowers/plans/2026-12-10-mh4u-perf-budget.md`.

## Method

Each pass is one Azahar session, driven by the command file. For each slot it loads the slot,
sets the top screen scale, waits 3 s, measures 5 s standing still, then measures 10 s holding
LEFT. It does this at 1x and at 1.25x.

- **Scenes:** savestate slots 1, 5, 2, 4, 7 and 8. Slot 1 is measured twice per pass.
- **Passes:** two, run back to back. Tables show the mean of both; the spread is in the CSV.
- **Data:** the per-second `perflog` lines (`ux0:data/azahar/perflog.txt`), cut by console time.
- **PMU events:** counted over each slice of game code, in the kernel, with the core's interrupts
  masked. Nothing else runs on that core meanwhile, so the counts are the game's.
- **Counter overhead** (slot 2, three loads each way): speed 99.8% without the counters and 99.6%
  with them; core 0 busy 739.6 and 756.8 ms/s. That is within the plan's 2-point limit.
- **Repeatability:** core 0 busy in the forest differs between passes by less than 4 ms/s, and
  game fps by 0.25. Core 1 varies more in the light scenes (up to ±60 ms/s), but it limits none of
  them.

## Result

**Only the forest misses 30 fps** (slot 1 with Rathian, slot 5 after her). Everywhere else game fps
is 29.4-29.6 at 1x and at 1.25x.

Core 0 and core 1 are ms busy per second. The limit is the resource with the least room left.

| Scene | Scale | Game fps | Speed % | Core 0 | Core 1 | GPU % | Limit |
|---|---|---|---|---|---|---|---|
| 1 Rathian | 1 | **26.7** | 97.0 | **983** | 832 | 77 | core 0 |
| 1 Rathian | 1.25 | **25.7** | 94.8 | **981** | 878 | 80 | core 0 |
| 5 after Rathian | 1 | **27.9** | 98.2 | **988** | 808 | 68 | core 0 |
| 5 after Rathian | 1.25 | **26.4** | 95.4 | **984** | 869 | 75 | core 0 |
| 4 | 1 | 29.5 | 99.6 | 912 | 678 | 78 | core 0 |
| 4 | 1.25 | 29.5 | 99.7 | 918 | 699 | 84 | core 0 |
| 7 | 1 | 29.5 | 99.6 | 815 | 740 | 64 | core 0 |
| 7 | 1.25 | 29.4 | 99.4 | 807 | 630 | 82 | GPU |
| 8 | 1 | 29.6 | 100.0 | 772 | 718 | 56 | core 0 |
| 8 | 1.25 | 29.5 | 99.7 | 806 | 819 | 66 | core 0 |
| 2 | 1 | 29.5 | 99.7 | 726 | 604 | 62 | core 0 |
| 2 | 1.25 | 29.5 | 99.9 | 737 | 675 | 76 | GPU |

### Where core 0 goes in the forest (slot 1, 1x, ms per second, both phases)

| Part | ms/s | Without the coherence protocol | What it is |
|---|---|---|---|
| Game code (azaharRun) | 526 | 526 | The game's ARM code, run natively, with its stalls |
| Upcalls: svc 0x32 (IPC) | 196 | 196 | HLE services. Includes the GPU command list scan, **137** |
| Other upcalls | 18 | 18 | svc 0x18, 0x24, 0x22, 0x19 and the rest |
| svc exits | 34 | 34 | svcs that leave the slice |
| Held-page faults | 56 | **0** | The memory sync with the render thread |
| Other faults | 12 | 12 | |
| Timer exits | 4 | 4 | |
| Other (unaccounted) | 138 | 99 | Core 0 work outside the counted parts. Includes cache cleans (17) and page holds (22), which come out in the next column |
| **Total busy** | **983** | **890** | |

The second column takes out only the coherence protocol with the render thread: held-page
faults, cleans and page holds. A real 3DS pays none of these, nor the list scan or the HLE work,
which stay in. Without the protocol, the forest would still be at 890 ms/s, about 89% of core 0.
That alone would reach 30 fps, but with little margin for a busier fight.

### The game code itself

Its PMU counts, per 1,000 cycles, are the same in every scene:

| Event | Forest (slot 1) | Slot 2 |
|---|---|---|
| Instructions (0x68) | 331 | 366 |
| D-cache stall cycles (0x61) | **323** | 302 |
| I-cache stall cycles (0x60) | 107 | 105 |
| Main TLB stall cycles (0x62) | 41 | 36 |
| L1 I refills (0x01) | 11.9 | 12.1 |
| L1 D refills (0x03) | 7.6 | 7.6 |

- **The game runs at about 0.33 instructions per cycle.** Almost half its cycles are stalls: a
  third on the data cache, a tenth on the instruction cache, 4% on TLB misses.
- **The game sees its stalls as CPU time.** In the forest the guest's slices use 805 ms of
  emulated time per second, because the guest clock charges one tick per host cycle of guest code
  (by design, `GuestTickHz`), stalls included. The game therefore believes its CPU is about 80%
  busy. This is a property of the emulated clock. It does not compare the A9 with a real ARM11.
- **L1 refills are low,** 7.6 data refills per 1,000 cycles, against 323 D-cache stall cycles:
  up to about 40 cycles a refill. That is an upper bound, since stall events also count
  store-buffer stalls, and causes overlap. It still points at misses going far, to L2 and beyond
  or to slow memory. That is why the mapping comes first below.

## Ranked structural projects

Ranked by the spec's rule: the worst scene's gap to 30 fps at 1x, on the resource that limits
it. That's core 0 in the forest for every project here. 1.25x is ranked separately at the end.
Gains are upper bounds from the budget, not promises.

1. **Guest memory mapping and attributes (investigate first; small, low risk).**
   - **Why:** the game's D-cache stalls cost about 170 ms/s in the forest (32% of 526 ms), and
     its TLB stalls about 21 ms/s. A long wait per L1 refill suggests misses go to slow memory,
     or that FCRAM is mapped with weaker cache attributes than it could be (outer cacheability,
     write-allocate, L2 use, CDRAM against LPDDR). The kernel module can already report a
     guest address's mapping (`azaharVaReport`).
   - **Plan:** read the attributes for FCRAM, VRAM and the game's stack and heap. Then try the
     best mapping that stays coherent with the GPU paths.
   - **Gain:** 0 to about 150 ms/s, unknown until the attributes are read.
   - **Size:** a day to measure; the change is small if the attributes are the cause.
2. **The GPU command list scan off core 0 (about 137 ms/s; medium risk, medium-large).**
   - **Why:** the scan runs inside the GSP request on the emulation thread. Core 2 (parse thread
     236 ms/s, DSP 146 ms/s) has room for it, and core 1 has some at 1x.
   - **Plan:** hand the scan to the parse thread, with the ordering the kick needs.
   - **Gain:** up to about 137 ms/s, which would bring the forest from 983 to about 850 ms/s.
     That is 30 fps with margin.
   - **Risk:** the scan's results (pages, addresses) must be ready before the render thread
     needs them.
3. **What "other" holds (138 ms/s; needs a sampling profile before it can be ranked).**
   - **Why:** this is core 0 work outside slices, upcalls and exits: the RunLoop, timing and
     scheduling, and the frontend's per-frame work.
   - **Plan:** a coresample profile of the forest. It is a measurement, not a project yet.
4. **Held-page faults, holds and cleans (about 95 ms/s that a 3DS never pays; medium-high
   risk).**
   - **Why:** the coherence protocol with the render thread.
   - **Gain:** fewer faults per frame. For example, keep hot pages held across a frame, or
     batch the holds and cleans per kick. Past attempts in this area are in the GPU findings
     notes; check them before starting.
5. **The rest of IPC (svc 0x32 without the scan, about 59 ms/s; small each).** A per-service
   breakdown is in the `perf: ipc` lines, now that they no longer crash after a load.

**At 1.25x:** the forest is still limited by core 0 (981-984 ms/s), with the GPU at 75-80%. So the
core 0 projects above help at 1.25x as well. Once core 0 has room, the GPU becomes the next limit
at 1.25x: slots 2 and 7 already reach 76-82% GPU. A GPU budget pass (per-target 3D time,
`b1split.py`) should come before work on 1.25x itself.

**Native unlocked frame rate:** 60 fps in the forest would need core 0 under about 500 ms/s. That
means roughly halving the game-code time as well as removing the overheads. It depends on what
project 1 finds, and is out of reach without it.

## Recommendation for phase 2

1. **Run project 1's investigation first.** It's cheap, and its answer changes the expected
   value of everything else.
2. **Run the coresample profile of the forest next,** to explain "other".
3. **Then take project 2 (the scan off core 0).** It is the largest known piece and is
   independent of 1 and 3.
4. **Repeat this budget pass after each change,** about 30 minutes for both passes. Use
   `vita-tests/b1budget.sh` and `budget.py`.

## Project 1 result: the mapping is already the best one (2026-12-11)

These come from the `tables` command in the forest (slot 1), on the emulation thread's core view.
They are short-descriptor small pages. `SCTLR.TRE` is 0 on this console, so TEX, C and B are read
directly.

| Guest region | Descriptor | Physical memory | Type |
|---|---|---|---|
| Code 0x00100000, 0x00500000 | `..47E` | Main RAM (0x54xxxxxx) | Normal, inner and outer write-back write-allocate, shareable |
| Heap 0x08000000 | `..47E` | Main RAM | Same |
| Stack 0x0FFFC000 | `..47E` | Main RAM | Same |
| Linear RAM 0x30000000 | `..47E` | Main RAM | Same |
| VRAM 0x1F000000 | `..312` | CDRAM (0x2118xxxx) | Normal, non-cacheable, no user access while the GPU holds it |

- **Guest RAM already has the fastest type the A9 offers.** It is shareable, which SMP coherence
  needs. So the game's D-cache stalls are real misses, not a mapping fault.
- **The one knob left is page size.** Guest RAM is mapped in 4 KiB pages. 64 KiB pages would cut
  main-TLB stalls, which are at most 41 per 1,000 cycles, about 21 ms/s in the forest. That is an
  upper bound and not a priority.
- **The open question is the shared 1 MiB L2,** used by the game, the render thread, the parse
  thread and the DSP. Measuring it needs the PL310's event counters. That is a separate
  measurement and would only matter for a change in where threads run.
- **What this changes in the ranking:** project 1 drops to page size, a small gain. **Project 2,
  the command list scan off core 0, is now first.**

## Project 2 findings: what the list scan repeats (2026-12-11, 444 MHz)

- **Moving the scan off core 0 hides little.** The game goes idle within 0.5 ms of most list
  submits (`perf: scan room`): about 18 ms/s of the scan could overlap the game.
- **The scan path costs 240-275 ms/s in the forest** (`scanprof`: GPU register writes 47-57, page
  checks 52-67, cleans 32-39, late check 17-21, kernel calls 14-20, holds 27-33).
- **Vertex reads are 85% of the page checks** (read census, f9838b809): about 8,000 a second, each
  22-35 pages. Indexed draws hold from the lowest to the highest index they use.
- **A memo inside one list does not help.** It was tried and dropped: it skipped 25-400 of about
  280,000 pages a second. Draws in one list do not overlap. The repeats are between lists: about
  60% of vertex pages are the same range, unchanged, as an earlier list's read.
- **What a memo across lists could save is about 40 ms/s at most.** That is about 60% of the page
  checks and part of the holds. It needs the per-page tickets that the releases and StoreMisses use
  to be kept per range, which is a redesign of PageHolds.
- **At 444 MHz the forest runs 22.5 fps standing and about 26 moving** (with `scanprof` on, speed
  81-90%). 30 fps there needs about 180 ms/s off core 0. Everything left in the scan path
  (the memo across lists about 40, a register-write fast path perhaps 25, batched cleans perhaps
  15) adds up to about 80 ms/s at best.

## Found on the way (fixed, separate commits)

- **04bc144c9:** the `perf: ipc` report read services that a savestate load by command had
  destroyed. In diagnostics builds with `perflog`, every load mid-game crashed (`std::bad_alloc`
  of 1.9 GB). The system's core dump of the app looked like a console freeze.
- **f0fd9dd8c:** the per-frame screen log treated MH4U's triple buffer as a new screen every
  frame. That was a third of the console log, and the bridge dropped 78% of all lines in
  overflow.

## Not yet done

- The check against one normal-load session (no savestate), played by hand, with `perflog pmu`.
  It is the spec's check that savestates don't distort the picture.
