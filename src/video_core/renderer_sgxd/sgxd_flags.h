// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include <string>
#include <vector>

namespace SgxdRenderer {

/**
 * Bring-up switches read once from ux0:data/azahar/sgxd_flags.txt (and host0:sgxd_flags.txt):
 * whitespace-separated words, one per switch.
 * Absent file: nothing set. Compiled in only when VITA_DIAGNOSTICS is defined; the release build
 * answers false to every one of them and reads no file.
 *
 * Measuring:
 *   perflog   log a second's `perf:` lines: speed and frame rates, the native core's slices
 *             (guest time, how they ended, the svcs answered in the guest and the ones that
 *             left it), the presents, the command lists, fills and transfers, the cache
 *             operations by site, the FCRAM pages moved to CDRAM, the textures' untiles, sgxd's
 *             microkernel (shapes, flips, jobs, interrupts); each PDS arena flip
 *   holdlog   with perflog, the first 200 page-hold aborts that waited (holdlog=N: from N
 *             seconds of the process's time on), each with the guest's PC and instruction, the
 *             held range and the page's live read and write bytes, parse holds and index watch
 *   screenlog  the late skip's screen map, four frames in every 600: the colour buffers drawn
 *             and dropped and the screen each maps to, the transfers and fills, the LCD buffers
 *             (RenderThread::EndFrame), and each present's buffer for each screen;
 *             screenlog_at=S every frame from S seconds of the process's time on, 600 frames
 *   serial    no overlap between the guest's frames and the GPU's: the vblank waits for the
 *             GPU to finish the frame (no late skip)
 *   latelog   the late skip's late frames: each kept draw reading a colour buffer whose draws
 *             the same frame dropped, the transfers (dropped or not) and the fills (400 lines
 *             each); latelog_at=S from S seconds of the process's time on
 *
 *   threadtimes  with perflog, each placed thread's run time in the second and the cores its
 *             role allows (Common::RoleThreads; core 3's threads, which psp2prof cannot see).
 *             Not for speed: sceKernelGetThreadInfo of another thread debug-suspends the
 *             caller until a debugger resumes it (200-270 ms a second of the emulation thread).
 *
 * The shader emitter:
 *   notier2   vertex and fragment programs stay the first tier's: no worker re-emits them with
 *             the optimising passes after RasterizerSgxd::Tier2Draws draws
 *   dumpusse  write each emitted program to host0 as azahar-vs-KEY.json / azahar-fs-KEY.json
 *             (vs2 / fs2 for the second tier's): its words and interface (Usse::ProgramJson),
 *             which tools/usse2gxp.py puts in a GXP for psp2shaderperf; with the
 *             PICA side of each (.fsconfig, .pica, .glsl) for compiling it with psp2cgc
 *
 * Debugging a pass on the console:
 *   dumptex   write the first eight untiled textures to host0, each level: the guest's bytes
 *             and the host copy, azahar-texN-ADDR-WxH-fFORMAT-sSTRIDE-{guest,host}.bin
 *   texdump=N  every texture the draws sample over a frame of both screens from N s of the
 *             process's time on, once each, as the host copy its unit reads, at its GPU size:
 *             azahar-texf-ADDR-WxH-sSTRIDE-fFORMAT-lLEVELS-uUNIT-KIND.bin
 *   picdump=N  after each of the first two display transfers from N s on, the GPU idle: every
 *             scaled picture with its buffer's guest bytes, every screen picture with its
 *             output's guest bytes (azahar-picN-*.bin; tools/picdump_view.py makes PNGs)
 *   drawkeys  log the first thousand draws' fragment programs by dumpusse's key (words, temps,
 *             PAs, issues): a replay's per-draw costs tied to the dumped programs;
 *             drawkeys_at=S the first thousand from S seconds of the process's time on
 *             (drawkeys_n=N: N draws instead of a thousand)
 *             With fsonly=N also the PICA state behind those programs (lighting, tables,
 *             combiner stages), once each
 *
 *   noload    a pass that would load its colour buffer's picture (BeginPassLoaded) starts from
 *             a clear instead; nozload: a pass's depth is not loaded (still stored): what the
 *             loads cost, in syncpasses' or a replay's pass times (the pictures are wrong)
 *   syncpasses every pass runs whole, TA then 3D, before EndPass returns: exact pass times, in
 *             perflog's per-target lines (async passes take no times)
 *   syncside  with syncpasses or in a replay, the side renders (texture untiles and their
 *             gathers) run whole too, their times summed: perflog's "side renders" line, and
 *             in a replay one more pass after the frame's (a synchronous pass's times start
 *             after what was queued, so a queued side render's time is in no pass's)
 *   passlog=N  every pass ended in the second from N s of the process's time on: its target,
 *             scale, draws, how it opened (clear, covered, load), times (with syncpasses) and
 *             what ended it
 *   gpucycles a probe: each core's 3D, TA and memory stall cycles (the GPU's own counters)
 *             around the 60th to the 180th synchronous render (syncpasses, a replay)
 *   gpuperf=G a probe: the SGX's performance counters (Razor's metric group G: 1 the USSE's
 *             processing and texture read requests, 2 pixels before hidden surface removal
 *             and pixels sent on to be shaded, 3 the ISP's parameter fetch) around the same
 *             renders, each core's eight counters; gpuperfsum=MASK: those counters'
 *             SUM_MUX bits set
 *   fsonly=N  fswhite and fscut on the program whose key's low 32 bits are N alone
 *             (drawkeys logs each draw's fs key; the word repeated names more)
 *   fscut=N   a single-phase fragment program cut to its first N instructions, then the white
 *             write: bisecting which instruction a draw's time goes to
 *   fswhite=1 every fragment white, the program still run (kills included); fswhite=2 the
 *             program replaced by the white write alone: the vertex side and rasterisation;
 *             fswhite=4 as many NOPs as the program's words, then the white write (its time
 *             without its loads and reads)
 *   fsnosched fragment programs without nosched bits (wrong pictures): what keeping instances
 *             scheduled across internal-register chains costs
 *   shadowlite Shadow2D reads replaced by a constant 1 (fully lit): what the four-tap shadow
 *             read costs in lit programs
 *   shadowfast Shadow2D read once with a LINEAR filter and compared once (hard edges), not
 *             four point taps compared and blended
 *   pveffect  per-vertex effect lighting for any title (RasterizerSgxd::PvEffectLighting): a
 *             blended draw whose lighting Usse::PvEffectEligible lets through is lit at its
 *             vertices, its fragment program reading only the Fresnel table
 *   parallelgs  Parallel geometry for any title (RasterizerSgxd::ParallelGeometry): a geometry
 *             program that reads a temporary before it writes it runs its invocations side by
 *             side, the temporaries starting at (0, 0, 0, 1), not in order with them carried
 *   pvnofresnel  per-vertex effect lighting with the alphas 1 (no Fresnel read; wrong pictures):
 *             what that read costs
 *   xferlog   every display transfer, texture copy and fill as it comes (sgxd_rasterizer.cpp)
 *
 * sgxd's frame capture: vprof, vprof_at, vprof_len, vprof_trigger, vprof_vblanks
 *   (docs/debugging.md, "Wrong pictures")
 *
 * Timelines:
 *   tracelog  SgxdTrace's events from 8 s to 9 s after the first one (tracelog_at=S and
 *             tracelog_len=S move and widen the window; 65536 events at most), written to host0 as
 *             azahar-trace.txt when the window closes: a line per event, microseconds from the
 *             first event, the tag, its argument and the kernel's system time (low 32 bits,
 *             microseconds). Synchronous renders (a store into cached memory) are
 *             sync/sync_end, the present sgx_present/sgx_present_end; the async lists, which
 *             sgxd's microkernel runs, carry no GPU stamps. Frame pacing: late (the next frame's
 *             decision: 0 whole, 1 whole with the GPU late, 2 the top's draws dropped, 3 the
 *             bottom's), lead_wait/lead_wait_end,
 *             present (1: the top screen's buffer differs from the last shown), presented (it
 *             is drawn), present_behind, present_pending, flip (1: its 3D was done before the flip),
 *             flip_vcount (the display's vblank count at the set), limit (the frame limiter's
 *             sleep, microseconds), display_wait (with vsync, the present waiting for a
 *             display buffer: one shown, two queued);
 *             emu_ticket, emu_space, emu_sync (the emulation thread's waits for the render
 *             thread, each with an _end), idle (the guest has no thread to run: the ticks to
 *             its next event). The GPU's side: frame_ticket (a vblank's ticket, the late
 *             skip's), reached (a ticket's work done, as the render thread polls it), kick (a
 *             render sent to the GPU: its width), finish (a pending render's 3D sent on its
 *             own), gpu (perflog's sampled stream states when they change: 3D in bits 15:8, TA
 *             in 7:0, busy bit 16), list_run/list_run_end (the render thread on a list's parsed
 *             records), parse/parse_end (the parse thread on a list)
 */
[[nodiscard]] bool SgxdFlag(const char* name);
/// A flag written `name=N`: N, or 0 when the flag is not given (always 0 in the release build).
[[nodiscard]] unsigned SgxdFlagValue(const char* name);
/// Every `name=N` given, in the file's order (none in the release build).
[[nodiscard]] std::vector<unsigned> SgxdFlagValues(const char* name);
/// Every flag given, space-separated in the file's order (empty in the release build): part of
/// the second tier's disk cache version, since some flags change what the emitter emits.
[[nodiscard]] std::string SgxdFlagsText();

/// With sgxd_flags `tracelog`, one timeline event: `tag` a string literal, `arg` its detail (an
/// op kind, an interrupt id). Any thread; nothing in the release build.
#if defined(VITA_DIAGNOSTICS) || defined(VITA_DEBUG_TOOLS)
void SgxdTrace(const char* tag, unsigned arg = 0);
#else
inline void SgxdTrace(const char*, unsigned = 0) {}
#endif

/// With sgxd_flags `scanprof`: the emulation thread's stage in a command list's scan, stored in a
/// cell the sampler reads (a member of the scanning object, `phase_cell`). Nothing in other builds.
#ifdef VITA_DIAGNOSTICS
struct ScanPhaseCell {
    unsigned char phase = 0;
    /// Counts the sampler logs and zeroes each second (ScanCount's slots).
    unsigned counts[12] = {};
};
/// A `scanprof` count: one more in slot `k` of the scanning object's cell.
#define SCAN_COUNT(k, n)                                                                           \
    do {                                                                                           \
        if (phase_cell != nullptr) {                                                               \
            __atomic_fetch_add(&phase_cell->counts[k], static_cast<unsigned>(n), __ATOMIC_RELAXED);\
        }                                                                                          \
    } while (0)
struct ScanPhaseMark {
    ScanPhaseMark(ScanPhaseCell* c, unsigned char p) : cell{c} {
        if (cell != nullptr) {
            prev = __atomic_load_n(&cell->phase, __ATOMIC_RELAXED);
            __atomic_store_n(&cell->phase, p, __ATOMIC_RELAXED);
        }
    }
    ~ScanPhaseMark() {
        if (cell != nullptr) {
            __atomic_store_n(&cell->phase, prev, __ATOMIC_RELAXED);
        }
    }
    ScanPhaseMark(const ScanPhaseMark&) = delete;
    ScanPhaseMark& operator=(const ScanPhaseMark&) = delete;
    ScanPhaseCell* cell;
    unsigned char prev = 0;
};
#define SGXD_PHASE_CAT2(a, b) a##b
#define SGXD_PHASE_CAT(a, b) SGXD_PHASE_CAT2(a, b)
#define SCAN_PHASE(p)                                                                              \
    const ::SgxdRenderer::ScanPhaseMark SGXD_PHASE_CAT(scan_phase_mark_, __LINE__) {               \
        phase_cell, p                                                                              \
    }
/// With sgxd_flags `renderprof`: the render thread's stage, in the cell its sampler reads (null
/// without the flag). RENDER_PHASE marks a scope; RenderPhaseSet moves on inside one.
extern ScanPhaseCell* render_phase_cell;
inline void RenderPhaseSet(unsigned char p) {
    if (render_phase_cell != nullptr) {
        __atomic_store_n(&render_phase_cell->phase, p, __ATOMIC_RELAXED);
    }
}
#define RENDER_PHASE(p)                                                                            \
    const ::SgxdRenderer::ScanPhaseMark SGXD_PHASE_CAT(render_phase_mark_, __LINE__) {             \
        ::SgxdRenderer::render_phase_cell, p                                                       \
    }
#else
#define SCAN_PHASE(p) ((void)0)
#define SCAN_COUNT(k, n) ((void)0)
#define RENDER_PHASE(p) ((void)0)
inline void RenderPhaseSet(unsigned char) {}
#endif
/// The render thread's stages for `renderprof` (RenderThread::SampleRender names them).
enum RenderPhase : unsigned char {
    RpOutside, RpIdle, RpParseWait, RpState, RpDrawUniforms, RpDrawTextureReads,
    RpDrawFragment, RpDrawVertexStage, RpDrawVertexSa, RpDrawFragmentSa, RpDrawPrograms,
    RpTexture, RpPass, RpStrip, RpPresent, RpTransfer, RpFence, RpGuestWrote, RpOtherRecord,
    RpParsed, RpGeometryStage, RpVertexLayout, RpVertexProgram, RpIndexList, RpVertexClean,
    RpVertexRest, RpGsA0, RpGsA1, RpGsB, RpStreamOut, RpGsDataWait, RpVertexSaAll,
    RpVertexProgramsAll, RpGsShapes, RpPhases
};

/// A span's two tracelog events: `begin` now (with `arg`), `end` when it goes.
struct TraceSpan {
    TraceSpan(const char* begin, const char* end_, unsigned arg = 0) : end{end_} {
        SgxdTrace(begin, arg);
    }
    ~TraceSpan() {
        SgxdTrace(end);
    }
    TraceSpan(const TraceSpan&) = delete;
    TraceSpan& operator=(const TraceSpan&) = delete;
    const char* end;
};

} // namespace SgxdRenderer
