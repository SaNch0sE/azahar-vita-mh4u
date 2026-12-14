// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <algorithm>
#include <array>
#include <bit>
#include <bitset>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include <fmt/format.h>
#include "common/assert.h"
#include "common/common_types.h"
#include "common/file_util.h"
#include "common/logging/log.h"
#include "core/core.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/kernel/memory.h"
#include "core/hle/kernel/process.h"
#include "core/hle/kernel/svc.h"
#include "core/loader/title_patches.h"
#include "core/memory.h"
#include "video_core/gpu.h"

namespace Loader {

namespace {

const char* (*translator)(const char*) = nullptr;

const char* Tr(const char* english) {
    return translator != nullptr ? translator(english) : english;
}

/// A literal a menu translates where it shows it (the frontend's check of its translations finds
/// these too).
constexpr const char* Translatable(const char* english) {
    return english;
}

struct PatchWord {
    VAddr addr;
    u32 original;
    u32 patched;
};

struct TitlePatch {
    u64 title_id;
    const char* name;
    const char* description;
    std::span<const PatchWord> words;
    /// Brings the game's data along when the patch goes into running code (a state's load
    /// saved without it), or nullptr.
    void (*applied)(Memory::MemorySystem& memory, const Kernel::Process& process) = nullptr;
    /// TitleTuningBit bits the renderer takes while the title runs; a patch of these alone has
    /// no words.
    u32 tuning = 0;
    /// After a state's load with the patch in the code (TitlePatchesLoaded), or nullptr.
    void (*loaded)(Core::System& system, const Kernel::Process& process) = nullptr;
};

// Xenoblade Chronicles 3D (USA). It draws every object of its 3D scene twice, once an eye, into
// one buffer, whatever the 3D slider says; the right eye is never shown here. The engine's eye
// mode byte (0 both eyes, 1 the left, 2 the right) is set to the left where it was set to both.
constexpr std::array xenoblade_left_eye{
    PatchWord{0x00107cfc, 0xe320f000, 0xe3a01001}, // nop -> mov r1, #1
    PatchWord{0x00107d08, 0xe5c08010, 0xe5c01010}, // init: strb r1, [r0, #16]
    PatchWord{0x00300e40, 0xe320f000, 0xe3a05001}, // nop -> mov r5, #1
    PatchWord{0x00300e50, 0xe5c01010, 0xe5c05010}, // stereo on: strb r5, [r0, #16]
    PatchWord{0x001592dc, 0xe3a01000, 0xe3a01001}, // after a one-eye pass: mov r1, #1
};

/// A routine in zero padding at `at` (the code's words there must be 0), entered by `hook`.
template <std::size_t N>
constexpr std::array<PatchWord, N + 1> HookedRoutine(PatchWord hook, VAddr at,
                                                     const std::array<u32, N>& routine) {
    std::array<PatchWord, N + 1> words{};
    words[0] = hook;
    for (std::size_t i = 0; i < N; i++) {
        words[i + 1] = {static_cast<VAddr>(at + i * 4), 0, routine[i]};
    }
    return words;
}

// Xenoblade Chronicles 3D (USA). Its engine keeps the Wii's GX immediate mode: each GXBegin is a
// draw of its own from a per-frame vertex heap, and its text and UI are quads one at a time
// (GX_QUADS of 4 vertices, or fans of 4), most of its draws. Its draw
// emitter (0x00131b74) indexes the vertices through one of three tables: a strip's, a fan's, or
// separate quads' (table C, 1024 quads). The routine at its entry joins a quad to the draw right
// before it in the list when that draw is table C's and its quads end where these start: nothing
// written to the list in between (no state change: every one writes commands first), its count
// takes the new indices and nothing is emitted. A fan of 4 vertices is table C's first quad, so it
// goes through table C. The routine (at the zero padding past the code's end, 0x00478800):
//
//     push {r4-r9}; ldr r4, =0x004c2010; ldr r4, [r4]           @ the vertex heap S
//     add r5, r4, #0x186008 (three adds); sub r6, r5, #0x3000   @ table C, table B
//     cmp r2, r6; cmpeq r3, #6; moveq r2, r5                    @ a fan of 4: a table-C quad
//     cmp r2, r5; bne out
//     ldr r6, [r0]; ldr r7, [r6, #-4]; cmp r7, #0x0008025e; bne out   @ a draw tail's end
//     for r9 in 72, 112, 160:                       @ its header, before a tail of 12, 22, 34 words
//         r7 = r6 - r9; if [r7+4], [r7+12], [r7+20] == 0xf0200, 0xf0227, 0xf0228: found
//     out if not found
//     found: r8 = r5 - ([r7+8] & 0x7fffffff)                    @ its vertices, were it table C's
//         out unless [r7] == (r8 - 0x10000000) >> 3             @ it was
//         out unless (r1 - r8) * 3 == [r7+16] * 2 * [0x004e8044] @ its quads end where these start
//         out if [r7+16] + r3 > 0x1800; [r7+16] += r3; pop {r4-r9}; bx lr
//     out: pop {r4-r9}; push {r4-r8, lr}; b 0x00131b78           @ the emitter as it was
constexpr std::array<u32, 68> xenoblade_quads_routine{
    0xe92d03f0, 0xe59f40ec, 0xe5944000, 0xe2845706, 0xe2855a06, 0xe2855008, 0xe2456a03, 0xe1520006,
    0x03530006, 0x01a02005, 0xe1520005, 0x1a00002e, 0xe5906000, 0xe5167004, 0xe59f80bc, 0xe1570008,
    0x1a000029, 0xe3a09048, 0xe0467009, 0xe5978004, 0xe59fc0a8, 0xe158000c, 0x0597800c, 0x059fc0a0,
    0x0158000c, 0x05978014, 0x059fc098, 0x0158000c, 0x0a000006, 0xe3590048, 0x03a09070, 0x0afffff1,
    0xe3590070, 0x03a090a0, 0x0affffee, 0xea000016, 0xe5978008, 0xe3c88102, 0xe0458008, 0xe248c201,
    0xe1a0c1ac, 0xe5979000, 0xe159000c, 0x1a00000e, 0xe5979010, 0xe59fc050, 0xe59cc000, 0xe00c0c99,
    0xe1a0c08c, 0xe0416008, 0xe0866086, 0xe156000c, 0x1a000005, 0xe0899003, 0xe3590b06, 0x8a000002,
    0xe5879010, 0xe8bd03f0, 0xe12fff1e, 0xe8bd03f0, 0xe92d41f0, 0xeaf2e49f, 0x004c2010, 0x0008025e,
    0x000f0200, 0x000f0227, 0x000f0228, 0x004e8044,
};
constexpr auto xenoblade_quads =
    HookedRoutine(PatchWord{0x00131b74, 0xe92d41f0, 0xea0d1b21}, // push {r4-r8, lr} -> b 0x00478800
                  0x00478800, xenoblade_quads_routine);

// Xenoblade Chronicles 3D (USA). A texture bind (0x0030879c, then 0x00319754) writes the texture
// object's sampler words (+0x1c, +0x20) whether they change or not, and each object sits right
// before its own pixels: stores into pages queued GPU work reads, each a page version taken.
// Stored only when they change: 0x003087f8's
// store follows its compare (cmp r2, r1); 0x00319754's first store moves into the tail, which
// compares each word and keeps the result ("changed"):
//
//     lsr r2, ip, #13; orr r1, r1, r2, lsl #13       @ the new +0x20
//     cmp r1, ip; strne r1, [r0, #32]
//     cmpeq r4, r3; strne r4, [r0, #28]              @ the new +0x1c against the old
//     pop {r4, r5}; movne r0, #1; moveq r0, #0; bx lr
constexpr std::array xenoblade_texture_binds{
    PatchWord{0x003087f8, 0xe585201c, 0x1585201c}, // str r2, [r5, #28] -> strne
    PatchWord{0x003197b0, 0xe580401c, 0xe320f000}, // str r4, [r0, #28] -> nop (into the tail)
    PatchWord{0x00319824, 0xe1a026ac, 0xe1a026ac}, // lsr r2, ip, #13
    PatchWord{0x00319828, 0xe1540003, 0xe1811682}, // cmp r4, r3 -> orr r1, r1, r2, lsl #13
    PatchWord{0x0031982c, 0xe1a02682, 0xe151000c}, // lsl r2, r2, #13 -> cmp r1, ip
    PatchWord{0x00319830, 0xe1811002, 0x15801020}, // orr r1, r1, r2 -> strne r1, [r0, #32]
    PatchWord{0x00319834, 0xe5801020, 0x01540003}, // str r1, [r0, #32] -> cmpeq r4, r3
    PatchWord{0x00319838, 0x0151000c, 0x1580401c}, // cmpeq r1, ip -> strne r4, [r0, #28]
    PatchWord{0x0031983c, 0xe8bd0030, 0xe8bd0030}, // pop {r4, r5}
    PatchWord{0x00319840, 0x13a00001, 0x13a00001}, // movne r0, #1
    PatchWord{0x00319844, 0x03a00000, 0x03a00000}, // moveq r0, #0
    PatchWord{0x00319848, 0xe12fff1e, 0xe12fff1e}, // bx lr
};

// Xenoblade Chronicles 3D (USA). The mesh loop (0x00109b00) stores each mesh object's visibility
// byte (+0x16) every frame, and the object sits next to its vertex data: stores into pages
// queued GPU work reads, each a page version. Stored only when it changes, by a routine past
// the quads routine, entered by a branch (lr is the loop's own base there); ip is free (reloaded
// at the loop's head, its exit makes a call first):
//
//     ldrb ip, [r1, #22]; cmp ip, r2; strbne r2, [r1, #22]
//     cmp r2, #0; b 0x00109c18                       @ the flags the loop reads next
constexpr std::array<u32, 5> xenoblade_mesh_visibility_routine{
    0xe5d1c016, 0xe15c0002, 0x15c12016, 0xe3520000, 0xeaf244b8,
};
constexpr auto xenoblade_mesh_visibility =
    HookedRoutine(PatchWord{0x00109c14, 0xe5c12016, 0xea0dbb41}, // strb r2, [r1, #22] -> b 0x00478920
                  0x00478920, xenoblade_mesh_visibility_routine);

// Xenoblade Chronicles 3D (USA). A watcher: NW4R's ResFile::Init (0x002dd3cc), which every load
// of a resource file calls (its seven callers), names the file to the emulator (svc 0xF0, event 1:
// its base and its size, the u32 at +8), whose lists' scan then holds no page for the textures,
// indices and vertices the GPU reads inside it (VideoCore::GPU::WatchResource). The routine past
// the mesh visibility routine:
//
//     push {r0-r3, ip, lr}; ldr r1, [r0]; ldr r2, [r1, #8]; mov r0, #1; svc 0xf0
//     pop {r0-r3, ip, lr}; push {r4-r7, lr}; b 0x002dd3d0      @ Init as it was
constexpr std::array<u32, 8> xenoblade_resource_watcher_routine{
    0xe92d500f, 0xe5901000, 0xe5912008, 0xe3a00001,
    0xef0000f0, 0xe8bd500f, 0xe92d40f0, 0xeaf9929b,
};
constexpr auto xenoblade_resource_watcher =
    HookedRoutine(PatchWord{0x002dd3cc, 0xe92d40f0, 0xea066d5b}, // push {r4-r7, lr} -> b 0x00478940
                  0x00478940, xenoblade_resource_watcher_routine);

// Xenoblade Chronicles 3D (USA). The engine writes each frame's command lists and immediate-mode
// vertices into one of two 768 KiB buffers at the vertex heap's start (each followed by its bump
// offset word), turn about: the frame's start (0x00119364) flushes the one it filled and turns to
// the other, which the GPU read two frames ago. The emulator's GPU is about that far behind at the
// turn, and the game
// uses at most ~250 KiB of a buffer: three buffers of 512 KiB in the same 0x180000 bytes, each
// with its offset word in its last 4 bytes (base + 0x7fffc), the turn counting 0, 1, 2. Every
// place that reached the word at base + 0xc0000 reaches base + 0x80000 - 4 now; the allocator's
// overflow check (0x0030a130) stops at base + 0x7f000.
constexpr std::array xenoblade_three_frame_buffers{
    PatchWord{0x00109190, 0xe3a00703, 0xe2840702}, // init: add r0, r4, #0x80000
    PatchWord{0x001091a8, 0xe7804004, 0xe5004004}, // str r4, [r0, #-4]
    PatchWord{0x00119380, 0xe3a01703, 0xe594000c}, // turn: ldr r0, [r4, #12]
    PatchWord{0x00119384, 0xe594000c, 0xe2801702}, // add r1, r0, #0x80000
    PatchWord{0x00119388, 0xe7911000, 0xe5111004}, // ldr r1, [r1, #-4]
    PatchWord{0x0011939c, 0xe2800001, 0xe2800001}, // add r0, r0, #1
    PatchWord{0x001193a0, 0xe2000001, 0xe3500003}, // cmp r0, #3
    PatchWord{0x001193a4, 0xe5840008, 0x23a00000}, // movcs r0, #0
    PatchWord{0x001193a8, 0xe0802800, 0xe5840008}, // str r0, [r4, #8]
    PatchWord{0x001193ac, 0xe0820880, 0xe0850980}, // add r0, r5, r0, lsl #19
    PatchWord{0x001193b0, 0xe3a02703, 0xe2802702}, // add r2, r0, #0x80000
    PatchWord{0x001193b4, 0xe0850100, 0xe584000c}, // str r0, [r4, #12]
    PatchWord{0x001193b8, 0xe584000c, 0xe5020004}, // str r0, [r2, #-4]
    PatchWord{0x001193bc, 0xe7820000, 0xe5c41010}, // strb r1, [r4, #16]
    PatchWord{0x0030a110, 0xe2800703, 0xe2800702}, // allocator: add r0, r0, #0x80000
    PatchWord{0x0030a118, 0xe5901000, 0xe5101004}, // ldr r1, [r0, #-4]
    PatchWord{0x0030a124, 0xe5801000, 0xe5001004}, // str r1, [r0, #-4]
    PatchWord{0x0030a130, 0xe2800703, 0xe2800a7f}, // add r0, r0, #0x7f000 (the check's end)
    PatchWord{0x0030a150, 0xe3a01703, 0xe2801702}, // overflow: add r1, r0, #0x80000
    PatchWord{0x0030a154, 0xe7810000, 0xe5010004}, // str r0, [r1, #-4]
    PatchWord{0x0030a1b4, 0xe2800703, 0xe2800702}, // add r0, r0, #0x80000
    PatchWord{0x0030a1bc, 0xe5905000, 0xe5105004}, // ldr r5, [r0, #-4]
    PatchWord{0x0030a5b0, 0xe2811703, 0xe2811702}, // bump: add r1, r1, #0x80000
    PatchWord{0x0030a5b4, 0xe5910000, 0xe5110004}, // ldr r0, [r1, #-4]
    PatchWord{0x0030a5bc, 0xe5812000, 0xe5012004}, // str r2, [r1, #-4]
    PatchWord{0x003101fc, 0xe2822703, 0xe2822702}, // bump: add r2, r2, #0x80000
    PatchWord{0x00310200, 0xe5921000, 0xe5121004}, // ldr r1, [r2, #-4]
    PatchWord{0x00310208, 0xe5823000, 0xe5023004}, // str r3, [r2, #-4]
};

/// A state saved before the patch: the buffer the frame fills goes on to the next turn, its
/// offset word at base + 0x7fffc (inside the buffer: a frame stays far below 512 KiB).
void XenobladeThreeFrameBuffersApplied(Memory::MemorySystem& memory,
                                       const Kernel::Process& process) {
    // The process's own table: at the code's load it is not the current one yet.
    const auto read = [&](VAddr addr) {
        u32 word = 0;
        memory.ReadBlock(process, addr, &word, sizeof(word));
        return word;
    };
    const VAddr heap = read(0x004c2010);
    if (heap == 0) {
        return; // the code's load: the heap comes later, with the patched init
    }
    const VAddr base = read(heap + 0x18900c);
    const u32 offset = read(base + 0xc0000);
    ASSERT_MSG(offset - base < 0x7f000, "the frame buffer {:#x} {:#x} bytes in", base,
               offset - base);
    memory.WriteBlock(process, base + 0x7fffc, &offset, sizeof(offset));
}

// Xenoblade Chronicles 3D (USA). A watcher: at the turn (the three buffers above, each the GPU
// read three frames ago), the routine names the buffer turned to (svc 0xF0, event 2: its base
// and 0x80000 bytes), and the emulator, which holds no page for reads inside such a buffer,
// waits for the work that read it (none left, as a rule):
//
//     push {r0-r3, ip, lr}; mov r1, r0; mov r2, #0x80000; nop; mov r0, #2; svc 0xf0
//     pop {r0-r3, ip, lr}; strb r1, [r4, #16]; b 0x001193c4      @ the turn as it was
constexpr std::array<u32, 9> xenoblade_frame_buffer_watcher_routine{
    0xe92d500f, 0xe1a01000, 0xe3a02702, 0xe320f000, 0xe3a00002,
    0xef0000f0, 0xe8bd500f, 0xe5c41010, 0xeaf2828f,
};
constexpr auto xenoblade_frame_buffer_watcher =
    HookedRoutine(PatchWord{0x001193c0, 0xe5c41010, 0xea0d7d66}, // strb r1, [r4, #16] -> b 0x00478960
                  0x00478960, xenoblade_frame_buffer_watcher_routine);

// Monster Hunter 4 Ultimate (USA; the same words with Heavenfall's code). Watchers: MT
// Framework's vertex, index and texture buffers (byte +0x11 a buffer's type, 0 written in place,
// 1 and 2 copied in at its unlock; +0x18 its memory, +0x14 its size) tell the emulator of each
// unlock (filled), lock (about to be written) and destructor (going away): svc 0xF0, events 3, 4
// and 5, r1 the memory, r2 the size, r3 the class << 8 | the type (VideoCore::GPU::GameBuffer).
// The GPU's reads inside a filled buffer of type 0 hold no page; a lock and a destructor wait for
// the work that read it last. The routines lie in the text segment's tail padding (past
// 0x00dec0c4; Heavenfall's own code starts at 0x00dec784), one each 64 bytes, assembled and
// linked at these addresses:
//
//     push {r0-r3, ip, lr}; ldrb r3, [r0, #17]; orr r3, r3, #CLASS << 8; ldr r1, [r0, #24]
//     ldr r2, [r0, #20]; mov r0, #EVENT; svc 0xf0; pop {r0-r3, ip, lr}
//     ROUTINE'S FIRST INSTRUCTION; b ROUTINE + 4
constexpr std::array mh4u_buffer_watchers{
    // vertex buffer unlock: b 0x00dec100, the routine there
    PatchWord{0x0062d920, 0xe92d4070, 0xea1ef9f6},
    PatchWord{0x00dec100, 0, 0xe92d500f}, PatchWord{0x00dec104, 0, 0xe5d03011},
    PatchWord{0x00dec108, 0, 0xe3833c01}, PatchWord{0x00dec10c, 0, 0xe5901018},
    PatchWord{0x00dec110, 0, 0xe5902014}, PatchWord{0x00dec114, 0, 0xe3a00003},
    PatchWord{0x00dec118, 0, 0xef0000f0}, PatchWord{0x00dec11c, 0, 0xe8bd500f},
    PatchWord{0x00dec120, 0, 0xe92d4070}, PatchWord{0x00dec124, 0, 0xeae105fe},
    // index buffer unlock: b 0x00dec140, the routine there
    PatchWord{0x00628988, 0xe92d4070, 0xea1f0dec},
    PatchWord{0x00dec140, 0, 0xe92d500f}, PatchWord{0x00dec144, 0, 0xe5d03011},
    PatchWord{0x00dec148, 0, 0xe3833c02}, PatchWord{0x00dec14c, 0, 0xe5901018},
    PatchWord{0x00dec150, 0, 0xe5902014}, PatchWord{0x00dec154, 0, 0xe3a00003},
    PatchWord{0x00dec158, 0, 0xef0000f0}, PatchWord{0x00dec15c, 0, 0xe8bd500f},
    PatchWord{0x00dec160, 0, 0xe92d4070}, PatchWord{0x00dec164, 0, 0xeae0f208},
    // texture unlock: b 0x00dec180, the routine there
    PatchWord{0x00634c38, 0xe92d4070, 0xea1edd50},
    PatchWord{0x00dec180, 0, 0xe92d500f}, PatchWord{0x00dec184, 0, 0xe5d03011},
    PatchWord{0x00dec188, 0, 0xe3833c03}, PatchWord{0x00dec18c, 0, 0xe5901018},
    PatchWord{0x00dec190, 0, 0xe5902014}, PatchWord{0x00dec194, 0, 0xe3a00003},
    PatchWord{0x00dec198, 0, 0xef0000f0}, PatchWord{0x00dec19c, 0, 0xe8bd500f},
    PatchWord{0x00dec1a0, 0, 0xe92d4070}, PatchWord{0x00dec1a4, 0, 0xeae122a4},
    // vertex buffer lock: b 0x00dec1c0, the routine there
    PatchWord{0x0062d878, 0xe92d4010, 0xea1efa50},
    PatchWord{0x00dec1c0, 0, 0xe92d500f}, PatchWord{0x00dec1c4, 0, 0xe5d03011},
    PatchWord{0x00dec1c8, 0, 0xe3833c01}, PatchWord{0x00dec1cc, 0, 0xe5901018},
    PatchWord{0x00dec1d0, 0, 0xe5902014}, PatchWord{0x00dec1d4, 0, 0xe3a00004},
    PatchWord{0x00dec1d8, 0, 0xef0000f0}, PatchWord{0x00dec1dc, 0, 0xe8bd500f},
    PatchWord{0x00dec1e0, 0, 0xe92d4010}, PatchWord{0x00dec1e4, 0, 0xeae105a4},
    // index buffer lock: b 0x00dec200, the routine there
    PatchWord{0x006288f4, 0xe92d4010, 0xea1f0e41},
    PatchWord{0x00dec200, 0, 0xe92d500f}, PatchWord{0x00dec204, 0, 0xe5d03011},
    PatchWord{0x00dec208, 0, 0xe3833c02}, PatchWord{0x00dec20c, 0, 0xe5901018},
    PatchWord{0x00dec210, 0, 0xe5902014}, PatchWord{0x00dec214, 0, 0xe3a00004},
    PatchWord{0x00dec218, 0, 0xef0000f0}, PatchWord{0x00dec21c, 0, 0xe8bd500f},
    PatchWord{0x00dec220, 0, 0xe92d4010}, PatchWord{0x00dec224, 0, 0xeae0f1b3},
    // texture lock: b 0x00dec240, the routine there
    PatchWord{0x0063499c, 0xe92d4010, 0xea1ede27},
    PatchWord{0x00dec240, 0, 0xe92d500f}, PatchWord{0x00dec244, 0, 0xe5d03011},
    PatchWord{0x00dec248, 0, 0xe3833c03}, PatchWord{0x00dec24c, 0, 0xe5901018},
    PatchWord{0x00dec250, 0, 0xe5902014}, PatchWord{0x00dec254, 0, 0xe3a00004},
    PatchWord{0x00dec258, 0, 0xef0000f0}, PatchWord{0x00dec25c, 0, 0xe8bd500f},
    PatchWord{0x00dec260, 0, 0xe92d4010}, PatchWord{0x00dec264, 0, 0xeae121cd},
    // vertex buffer destructor: b 0x00dec280, the routine there
    PatchWord{0x0062dac4, 0xe92d4070, 0xea1ef9ed},
    PatchWord{0x00dec280, 0, 0xe92d500f}, PatchWord{0x00dec284, 0, 0xe5d03011},
    PatchWord{0x00dec288, 0, 0xe3833c01}, PatchWord{0x00dec28c, 0, 0xe5901018},
    PatchWord{0x00dec290, 0, 0xe5902014}, PatchWord{0x00dec294, 0, 0xe3a00005},
    PatchWord{0x00dec298, 0, 0xef0000f0}, PatchWord{0x00dec29c, 0, 0xe8bd500f},
    PatchWord{0x00dec2a0, 0, 0xe92d4070}, PatchWord{0x00dec2a4, 0, 0xeae10607},
    // index buffer destructor: b 0x00dec2c0, the routine there
    PatchWord{0x00628b2c, 0xe92d4070, 0xea1f0de3},
    PatchWord{0x00dec2c0, 0, 0xe92d500f}, PatchWord{0x00dec2c4, 0, 0xe5d03011},
    PatchWord{0x00dec2c8, 0, 0xe3833c02}, PatchWord{0x00dec2cc, 0, 0xe5901018},
    PatchWord{0x00dec2d0, 0, 0xe5902014}, PatchWord{0x00dec2d4, 0, 0xe3a00005},
    PatchWord{0x00dec2d8, 0, 0xef0000f0}, PatchWord{0x00dec2dc, 0, 0xe8bd500f},
    PatchWord{0x00dec2e0, 0, 0xe92d4070}, PatchWord{0x00dec2e4, 0, 0xeae0f211},
    // texture destructor: b 0x00dec300, the routine there
    PatchWord{0x00636244, 0xe92d4070, 0xea1ed82d},
    PatchWord{0x00dec300, 0, 0xe92d500f}, PatchWord{0x00dec304, 0, 0xe5d03011},
    PatchWord{0x00dec308, 0, 0xe3833c03}, PatchWord{0x00dec30c, 0, 0xe5901018},
    PatchWord{0x00dec310, 0, 0xe5902014}, PatchWord{0x00dec314, 0, 0xe3a00005},
    PatchWord{0x00dec318, 0, 0xef0000f0}, PatchWord{0x00dec31c, 0, 0xe8bd500f},
    PatchWord{0x00dec320, 0, 0xe92d4070}, PatchWord{0x00dec324, 0, 0xeae127c7},
};

/// A state's load: the GPU buffers its game holds, as the watchers would have named them (a state
/// keeps none, and one saved before the patch went in has never had them named). Each live buffer
/// object of MT Framework (MH4U's, MHXX's) starts with its class's vtable (a destructor stores its
/// base class's there first): the application's memory is searched for the three classes', and a
/// buffer of type 0 with its memory in GPU memory is named filled. `destructors`: each vtable's
/// second entry where this code has it (another version's code is left alone).
void MtBuffersLoaded(Core::System& system, const Kernel::Process& process, const char* game,
                     const std::array<u32, 3>& vtables, const std::array<u32, 3>& destructors) {
    for (std::size_t i = 0; i < vtables.size(); i++) {
        u32 word = 0;
        system.Memory().ReadBlock(process, vtables[i] + 4, &word, sizeof(word));
        if (word != destructors[i]) {
            LOG_WARNING(Loader, "{}: the GPU buffers' vtables are another version's", game);
            return;
        }
    }
    const auto region = system.Kernel().GetMemoryRegion(Kernel::MemoryRegion::APPLICATION);
    auto& memory = system.Memory();
    const auto word_at = [&](PAddr addr) {
        const u8* const p = memory.GetPhysicalPointer(addr);
        u32 word = 0;
        if (p != nullptr) {
            std::memcpy(&word, p, sizeof(word));
        }
        return word;
    };
    u32 named = 0;
    constexpr u32 Page = Memory::CITRA_PAGE_SIZE;
    const PAddr begin = Memory::FCRAM_PADDR + region->base;
    const PAddr end = begin + region->size;
    for (PAddr page = begin; page < end; page += Page) {
        const u8* const host = memory.GetPhysicalPointer(page);
        if (host == nullptr) {
            continue;
        }
        for (u32 at = 0; at < Page; at += 4) {
            u32 word;
            std::memcpy(&word, host + at, sizeof(word));
            if (word != vtables[0] && word != vtables[1] && word != vtables[2]) {
                continue;
            }
            const PAddr object = page + at;
            if (object + 0x1c > end) {
                continue;
            }
            const u32 type = word_at(object + 0x10) >> 8 & 0xff; // the byte at +0x11
            const u32 size = word_at(object + 0x14);
            const VAddr buffer = word_at(object + 0x18);
            if (type != 0 || size == 0 || size > 0x1000000 || buffer == 0 || (buffer & 3) != 0) {
                continue;
            }
            system.GPU().GameBuffer(buffer, size, 0);
            named++;
        }
    }
    LOG_INFO(Loader, "{}: {} GPU buffers named after the state's load", game, named);
}

void Mh4uBuffersLoaded(Core::System& system, const Kernel::Process& process) {
    MtBuffersLoaded(system, process, "MH4U", {0x00e7b070, 0x00e7adfc, 0x00e7ba7c},
                    {0x0062dac4, 0x00628b2c, 0x00636218});
}

// Monster Hunter XX (Japan; its code as the English patch v3.1 update has it, with or without a
// single-screen mod): MH4U's watchers, the same engine's vertex, index and texture buffers (the
// same +0x11 type, +0x14 size, +0x18 memory). Its code's free space at the text's end is a
// single-screen mod's, so no routine goes in: each routine's second instruction, `mov r4, r0`
// after its push, becomes svc 0xF1 (Kernel::WatchHookSvc), and the emulator tells of the buffer
// and does the move (WatchHookAt). Found by MH4U's routines' instructions (branches masked) and the vtables: index,
// vertex and texture buffers' unlocks 0x00875170, 0x0087a260, 0x00881818; locks 0x008750d0,
// 0x0087a1c0, 0x00881568; destructors 0x0087531c, 0x0087a40c, 0x00882da4 (the texture's vtable
// holds its deleting wrapper, 0x00882d78).
struct HookSite {
    VAddr site;
    u32 replaced;
    u32 event;
};
constexpr u32 MovR4R0 = 0xe1a04000;
constexpr std::array mhxx_hook_sites{
    HookSite{0x0087a264, MovR4R0, 3}, // vertex buffer unlock (0x0087a260)
    HookSite{0x00875174, MovR4R0, 3}, // index buffer unlock (0x00875170)
    HookSite{0x0088181c, MovR4R0, 3}, // texture unlock (0x00881818)
    HookSite{0x0087a1c4, MovR4R0, 4}, // vertex buffer lock (0x0087a1c0)
    HookSite{0x008750d4, MovR4R0, 4}, // index buffer lock (0x008750d0)
    HookSite{0x0088156c, MovR4R0, 4}, // texture lock (0x00881568)
    HookSite{0x0087a410, MovR4R0, 5}, // vertex buffer destructor (0x0087a40c)
    HookSite{0x00875320, MovR4R0, 5}, // index buffer destructor (0x0087531c)
    HookSite{0x00882da8, MovR4R0, 5}, // texture destructor (0x00882da4)
};
template <std::size_t N>
constexpr std::array<PatchWord, N> HookWords(const std::array<HookSite, N>& sites) {
    std::array<PatchWord, N> words{};
    for (std::size_t i = 0; i < N; i++) {
        words[i] = PatchWord{sites[i].site, sites[i].replaced, 0xef000000u | Kernel::WatchHookSvc};
    }
    return words;
}
constexpr auto mhxx_buffer_watchers = HookWords(mhxx_hook_sites);

void MhxxBuffersLoaded(Core::System& system, const Kernel::Process& process) {
    MtBuffersLoaded(system, process, "MHXX", {0x00d15450, 0x00d151dc, 0x00d15e5c},
                    {0x0087a40c, 0x0087531c, 0x00882d78});
}

// Monster Hunter 4 Ultimate (Europe): the USA's watchers as MHXX's hooks are made (svc 0xF1 for
// each routine's `mov r4, r0`), so that no routine needs the text's free space (Heavenfall's code
// takes its tail). The European code is the American one moved: the base game's by 0x18, its
// update's (1.1) by 0x5d0, the routines' instructions the same but for branches and pointers.
constexpr std::array mh4u_eur_hook_sites{
    HookSite{0x0062d93c, MovR4R0, 3}, // vertex buffer unlock (0x0062d938)
    HookSite{0x006289a4, MovR4R0, 3}, // index buffer unlock (0x006289a0)
    HookSite{0x00634c54, MovR4R0, 3}, // texture unlock (0x00634c50)
    HookSite{0x0062d894, MovR4R0, 4}, // vertex buffer lock (0x0062d890)
    HookSite{0x00628910, MovR4R0, 4}, // index buffer lock (0x0062890c)
    HookSite{0x006349b8, MovR4R0, 4}, // texture lock (0x006349b4)
    HookSite{0x0062dae0, MovR4R0, 5}, // vertex buffer destructor (0x0062dadc)
    HookSite{0x00628b48, MovR4R0, 5}, // index buffer destructor (0x00628b44)
    HookSite{0x00636260, MovR4R0, 5}, // texture destructor (0x0063625c)
};
constexpr auto mh4u_eur_buffer_watchers = HookWords(mh4u_eur_hook_sites);
constexpr std::array mh4u_eur_update_hook_sites{
    HookSite{0x0062def4, MovR4R0, 3}, // vertex buffer unlock (0x0062def0)
    HookSite{0x00628f5c, MovR4R0, 3}, // index buffer unlock (0x00628f58)
    HookSite{0x0063520c, MovR4R0, 3}, // texture unlock (0x00635208)
    HookSite{0x0062de4c, MovR4R0, 4}, // vertex buffer lock (0x0062de48)
    HookSite{0x00628ec8, MovR4R0, 4}, // index buffer lock (0x00628ec4)
    HookSite{0x00634f70, MovR4R0, 4}, // texture lock (0x00634f6c)
    HookSite{0x0062e098, MovR4R0, 5}, // vertex buffer destructor (0x0062e094)
    HookSite{0x00629100, MovR4R0, 5}, // index buffer destructor (0x006290fc)
    HookSite{0x00636818, MovR4R0, 5}, // texture destructor (0x00636814)
};
constexpr auto mh4u_eur_update_buffer_watchers = HookWords(mh4u_eur_update_hook_sites);

void Mh4uEurBuffersLoaded(Core::System& system, const Kernel::Process& process) {
    MtBuffersLoaded(system, process, "MH4U (Europe)", {0x00e7b070, 0x00e7adfc, 0x00e7ba7c},
                    {0x0062dadc, 0x00628b44, 0x00636230});
}
void Mh4uEurUpdateBuffersLoaded(Core::System& system, const Kernel::Process& process) {
    MtBuffersLoaded(system, process, "MH4U (Europe, 1.1)", {0x00e7b0a0, 0x00e7ae2c, 0x00e7baac},
                    {0x0062e094, 0x006290fc, 0x006367e8});
}

// MH4U with the Heavenfall mod: each update, the mod looks up every live object's hash (its first
// word) in a 107-entry table at 0x0113527c, one entry after another (the loop at 0x0113f888, about
// 5% of the game's time in the forest). Most objects are in no entry and walk all 107. A bitmap of
// the table's hashes, bit (hash & 0x7ff), sends those straight to the next object; a set bit goes
// on to the mod's own search, so the result is the same. The table is checked to be as the bitmap
// was made from. Assembled and linked at these addresses (the filter in the text segment's tail
// padding, after the buffer watchers):
//
//     mov ip, r4, lsl #21; mov ip, ip, lsr #26; adr r5, bitmap; ldr r5, [r5, ip, lsl #2]
//     and ip, r4, #31; mov r5, r5, lsr ip; tst r5, #1; beq 0x0113f810; b 0x0113f894
//     bitmap: 64 words
constexpr std::array mh4u_heavenfall_object_filter{
    // the search's branch: b 0x00dec340, the filter there
    PatchWord{0x0113f80c, 0x1a000020, 0x1af2b2cb},
    // the filter
    PatchWord{0x00dec340, 0, 0xe1a0ca84}, PatchWord{0x00dec344, 0, 0xe1a0cd2c},
    PatchWord{0x00dec348, 0, 0xe28f5014}, PatchWord{0x00dec34c, 0, 0xe795510c},
    PatchWord{0x00dec350, 0, 0xe204c01f}, PatchWord{0x00dec354, 0, 0xe1a05c35},
    PatchWord{0x00dec358, 0, 0xe3150001}, PatchWord{0x00dec35c, 0, 0x0a0d4d2b},
    PatchWord{0x00dec360, 0, 0xea0d4d4b},
    // the bitmap: bit (hash & 0x7ff) set for each hash in the table
    PatchWord{0x00dec368, 0, 0x00008100}, PatchWord{0x00dec370, 0, 0x00000400},
    PatchWord{0x00dec378, 0, 0x00000010}, PatchWord{0x00dec37c, 0, 0x00000020},
    PatchWord{0x00dec384, 0, 0x40410000}, PatchWord{0x00dec388, 0, 0x80100002},
    PatchWord{0x00dec38c, 0, 0x21200400}, PatchWord{0x00dec390, 0, 0x20000000},
    PatchWord{0x00dec394, 0, 0x00802000}, PatchWord{0x00dec398, 0, 0x20000020},
    PatchWord{0x00dec39c, 0, 0x00000808}, PatchWord{0x00dec3a0, 0, 0x00000800},
    PatchWord{0x00dec3a4, 0, 0x44a00000}, PatchWord{0x00dec3ac, 0, 0x00000800},
    PatchWord{0x00dec3b0, 0, 0x00004840}, PatchWord{0x00dec3b4, 0, 0x00000002},
    PatchWord{0x00dec3b8, 0, 0x20000800}, PatchWord{0x00dec3bc, 0, 0x20000000},
    PatchWord{0x00dec3c0, 0, 0x21000000}, PatchWord{0x00dec3c4, 0, 0x04010000},
    PatchWord{0x00dec3c8, 0, 0x88002800}, PatchWord{0x00dec3d0, 0, 0x00000080},
    PatchWord{0x00dec3d8, 0, 0x08008410}, PatchWord{0x00dec3dc, 0, 0x04000320},
    PatchWord{0x00dec3e0, 0, 0x00800000}, PatchWord{0x00dec3e4, 0, 0x80000000},
    PatchWord{0x00dec3ec, 0, 0x00000006}, PatchWord{0x00dec3f0, 0, 0x10040001},
    PatchWord{0x00dec3f8, 0, 0x00080000}, PatchWord{0x00dec3fc, 0, 0x40110000},
    PatchWord{0x00dec400, 0, 0x00400000}, PatchWord{0x00dec404, 0, 0x02000000},
    PatchWord{0x00dec408, 0, 0x02000200}, PatchWord{0x00dec40c, 0, 0x40001800},
    PatchWord{0x00dec410, 0, 0x00000400}, PatchWord{0x00dec418, 0, 0x00008001},
    PatchWord{0x00dec41c, 0, 0x04000100}, PatchWord{0x00dec420, 0, 0x00200000},
    PatchWord{0x00dec424, 0, 0x00000010}, PatchWord{0x00dec428, 0, 0x28000000},
    PatchWord{0x00dec42c, 0, 0x20060000}, PatchWord{0x00dec430, 0, 0x000000c0},
    PatchWord{0x00dec434, 0, 0x80008000}, PatchWord{0x00dec438, 0, 0x00000808},
    PatchWord{0x00dec43c, 0, 0x40c00000}, PatchWord{0x00dec440, 0, 0x08130100},
    PatchWord{0x00dec448, 0, 0x00000004}, PatchWord{0x00dec44c, 0, 0x00000402},
    PatchWord{0x00dec450, 0, 0x00410000}, PatchWord{0x00dec458, 0, 0x00100000},
    PatchWord{0x00dec45c, 0, 0x10028800},
    // the table the bitmap was made from, unchanged
    PatchWord{0x0113527c, 0xcf5f563b, 0xcf5f563b}, PatchWord{0x0113528c, 0x13d9e97d, 0x13d9e97d},
    PatchWord{0x0113529c, 0x64ded9eb, 0x64ded9eb}, PatchWord{0x011352ac, 0x8dbd7cde, 0x8dbd7cde},
    PatchWord{0x011352bc, 0x1ea5f3af, 0x1ea5f3af}, PatchWord{0x011352cc, 0xe6e5fed7, 0xe6e5fed7},
    PatchWord{0x011352dc, 0xde21b86a, 0xde21b86a}, PatchWord{0x011352ec, 0x1fffa3c8, 0x1fffa3c8},
    PatchWord{0x011352fc, 0xcc13b6d6, 0xcc13b6d6}, PatchWord{0x0113530c, 0xfdee9b2b, 0xfdee9b2b},
    PatchWord{0x0113531c, 0x48490e8f, 0x48490e8f}, PatchWord{0x0113532c, 0x877c102f, 0x877c102f},
    PatchWord{0x0113533c, 0xddcef529, 0xddcef529}, PatchWord{0x0113534c, 0x1218bda0, 0x1218bda0},
    PatchWord{0x0113535c, 0x48d756e8, 0x48d756e8}, PatchWord{0x0113536c, 0x27c4e667, 0x27c4e667},
    PatchWord{0x0113537c, 0x50c3d6f1, 0x50c3d6f1}, PatchWord{0x0113538c, 0xde1ac958, 0xde1ac958},
    PatchWord{0x0113539c, 0x683cbe5d, 0x683cbe5d}, PatchWord{0x011353ac, 0x44cf8add, 0x44cf8add},
    PatchWord{0x011353bc, 0xad6d0df5, 0xad6d0df5}, PatchWord{0x011353cc, 0xce2843a4, 0xce2843a4},
    PatchWord{0x011353dc, 0xfae201a5, 0xfae201a5}, PatchWord{0x011353ec, 0xbc399cb3, 0xbc399cb3},
    PatchWord{0x011353fc, 0x4ec197cf, 0x4ec197cf}, PatchWord{0x0113540c, 0x6ee83776, 0x6ee83776},
    PatchWord{0x0113541c, 0x9ef5ebf7, 0x9ef5ebf7}, PatchWord{0x0113542c, 0x8c6123aa, 0x8c6123aa},
    PatchWord{0x0113543c, 0x6502869f, 0x6502869f}, PatchWord{0x0113544c, 0x4bc232ab, 0x4bc232ab},
    PatchWord{0x0113545c, 0x0fb36ede, 0x0fb36ede}, PatchWord{0x0113546c, 0x99c7b94a, 0x99c7b94a},
    PatchWord{0x0113547c, 0x33c8ba4b, 0x33c8ba4b}, PatchWord{0x0113548c, 0xab3d9121, 0xab3d9121},
    PatchWord{0x0113549c, 0x0b9c2934, 0x0b9c2934}, PatchWord{0x011354ac, 0xdf357afd, 0xdf357afd},
    PatchWord{0x011354bc, 0xa8324a6b, 0xa8324a6b}, PatchWord{0x011354cc, 0x1a2833da, 0x1a2833da},
    PatchWord{0x011354dc, 0x68011828, 0x68011828}, PatchWord{0x011354ec, 0xd810c652, 0xd810c652},
    PatchWord{0x011354fc, 0x8620ef41, 0x8620ef41}, PatchWord{0x0113550c, 0x1f29befb, 0x1f29befb},
    PatchWord{0x0113551c, 0xea26a4d0, 0xea26a4d0}, PatchWord{0x0113552c, 0xa5673217, 0xa5673217},
    PatchWord{0x0113553c, 0xbf390197, 0xbf390197}, PatchWord{0x0113554c, 0x0815b31a, 0x0815b31a},
    PatchWord{0x0113555c, 0x55f5cd19, 0x55f5cd19}, PatchWord{0x0113556c, 0x4fb0ea15, 0x4fb0ea15},
    PatchWord{0x0113557c, 0x46c1695d, 0x46c1695d}, PatchWord{0x0113558c, 0x31c659cb, 0x31c659cb},
    PatchWord{0x0113559c, 0x696e6ef4, 0x696e6ef4}, PatchWord{0x011355ac, 0x274f57d1, 0x274f57d1},
    PatchWord{0x011355bc, 0x91f58910, 0x91f58910}, PatchWord{0x011355cc, 0x364a63c9, 0x364a63c9},
    PatchWord{0x011355dc, 0x33a120c5, 0x33a120c5}, PatchWord{0x011355ec, 0x7ccd06a3, 0x7ccd06a3},
    PatchWord{0x011355fc, 0x8a6b69c3, 0x8a6b69c3}, PatchWord{0x0113560c, 0xfd6c5955, 0xfd6c5955},
    PatchWord{0x0113561c, 0xdd0a6367, 0xdd0a6367}, PatchWord{0x0113562c, 0x0bce347c, 0x0bce347c},
    PatchWord{0x0113563c, 0xbd74eabd, 0xbd74eabd}, PatchWord{0x0113564c, 0x4ea87a1a, 0x4ea87a1a},
    PatchWord{0x0113565c, 0xd671518d, 0xd671518d}, PatchWord{0x0113566c, 0x042f1f70, 0x042f1f70},
    PatchWord{0x0113567c, 0xa6ea0a6e, 0xa6ea0a6e}, PatchWord{0x0113568c, 0xd1ed3af8, 0xd1ed3af8},
    PatchWord{0x0113569c, 0x5087254c, 0x5087254c}, PatchWord{0x011356ac, 0x278015da, 0x278015da},
    PatchWord{0x011356bc, 0xbe894460, 0xbe894460}, PatchWord{0x011356cc, 0xc98e74f6, 0xc98e74f6},
    PatchWord{0x011356dc, 0x4940cb10, 0x4940cb10}, PatchWord{0x011356ec, 0xe1ed6c41, 0xe1ed6c41},
    PatchWord{0x011356fc, 0x1930056a, 0x1930056a}, PatchWord{0x0113570c, 0x5aa5be3d, 0x5aa5be3d},
    PatchWord{0x0113571c, 0x2da28eab, 0x2da28eab}, PatchWord{0x0113572c, 0xee1903bb, 0xee1903bb},
    PatchWord{0x0113573c, 0x1e15455e, 0x1e15455e}, PatchWord{0x0113574c, 0x691275c8, 0x691275c8},
    PatchWord{0x0113575c, 0xf01b2472, 0xf01b2472}, PatchWord{0x0113576c, 0x070e741f, 0x070e741f},
    PatchWord{0x0113577c, 0x991e332d, 0x991e332d}, PatchWord{0x0113578c, 0x2c2327dc, 0x2c2327dc},
    PatchWord{0x0113579c, 0x5b24174a, 0x5b24174a}, PatchWord{0x011357ac, 0xc22d46f0, 0xc22d46f0},
    PatchWord{0x011357bc, 0xb52a7666, 0xb52a7666}, PatchWord{0x011357cc, 0x2b4ee3c5, 0x2b4ee3c5},
    PatchWord{0x011357dc, 0x1d91c604, 0x1d91c604}, PatchWord{0x011357ec, 0xc6efb651, 0xc6efb651},
    PatchWord{0x011357fc, 0xc78bc13f, 0xc78bc13f}, PatchWord{0x0113580c, 0xbf6199bd, 0xbf6199bd},
    PatchWord{0x0113581c, 0x3759bfcb, 0x3759bfcb}, PatchWord{0x0113582c, 0xaa4cb539, 0xaa4cb539},
    PatchWord{0x0113583c, 0xdd4b85af, 0xdd4b85af}, PatchWord{0x0113584c, 0xa45bbb3f, 0xa45bbb3f},
    PatchWord{0x0113585c, 0xfac6b54b, 0xfac6b54b}, PatchWord{0x0113586c, 0xd26c8a66, 0xd26c8a66},
    PatchWord{0x0113587c, 0x337fea1e, 0x337fea1e}, PatchWord{0x0113588c, 0xa9aa0b3b, 0xa9aa0b3b},
    PatchWord{0x0113589c, 0x30a35a81, 0x30a35a81}, PatchWord{0x011358ac, 0x47a46a17, 0x47a46a17},
    PatchWord{0x011358bc, 0xd9c0ffb4, 0xd9c0ffb4}, PatchWord{0x011358cc, 0xaec7cf22, 0xaec7cf22},
    PatchWord{0x011358dc, 0x8824a0a4, 0x8824a0a4}, PatchWord{0x011358ec, 0x112df11e, 0x112df11e},
    PatchWord{0x011358fc, 0x5547dcd4, 0x5547dcd4}, PatchWord{0x0113590c, 0x2240ec42, 0x2240ec42},
    PatchWord{0x0113591c, 0x3fdfb116, 0x3fdfb116}, PatchWord{0x0113592c, 0x00000000, 0x00000000},
};

// MH4U with the Heavenfall mod: each update, the mod also looks for the objects of 21 kinds (a table
// at 0x01143cac, 18 distinct hashes), comparing every live object's hash with each entry in turn
// (the loop at 0x01143ad0, about 1.5% of the game's time in the forest). A bitmap of the table's
// hashes, bit (hash & 0x7ff), sends the objects in no entry straight to the next one; a set bit
// goes on to the mod's own comparison, so the result is the same. The loop and the table are
// checked to be as the bitmap was made from. Assembled and linked at these addresses (after the
// object search's filter):
//
//     mov r1, ip, lsl #21; mov r1, r1, lsr #26; adr lr, bitmap; ldr lr, [lr, r1, lsl #2]
//     and r1, ip, #31; mov lr, lr, lsr r1; tst lr, #1; beq 0x01143af4; mov r1, #0; b 0x01143ad0
//     bitmap: 64 words
constexpr std::array mh4u_heavenfall_kind_filter{
    // the search's start: b 0x00dec468, the filter there
    PatchWord{0x01143acc, 0xe3a01000, 0xeaf2a265},
    // the filter
    PatchWord{0x00dec468, 0x00000000, 0xe1a01a8c}, PatchWord{0x00dec46c, 0x00000000, 0xe1a01d21},
    PatchWord{0x00dec470, 0x00000000, 0xe28fe018}, PatchWord{0x00dec474, 0x00000000, 0xe79ee101},
    PatchWord{0x00dec478, 0x00000000, 0xe20c101f}, PatchWord{0x00dec47c, 0x00000000, 0xe1a0e13e},
    PatchWord{0x00dec480, 0x00000000, 0xe31e0001}, PatchWord{0x00dec484, 0x00000000, 0x0a0d5d9a},
    PatchWord{0x00dec488, 0x00000000, 0xe3a01000}, PatchWord{0x00dec48c, 0x00000000, 0xea0d5d8f},
    // the bitmap: bit (hash & 0x7ff) set for each hash in the table
    PatchWord{0x00dec490, 0x00000000, 0x04000001}, PatchWord{0x00dec494, 0x00000000, 0x00002000},
    PatchWord{0x00dec4a0, 0x00000000, 0x00000208}, PatchWord{0x00dec4a8, 0x00000000, 0x08000000},
    PatchWord{0x00dec4b4, 0x00000000, 0x10000000}, PatchWord{0x00dec4d8, 0x00000000, 0x00000400},
    PatchWord{0x00dec4f4, 0x00000000, 0x00000002}, PatchWord{0x00dec4fc, 0x00000000, 0x00000100},
    PatchWord{0x00dec520, 0x00000000, 0x00000100}, PatchWord{0x00dec524, 0x00000000, 0x00200000},
    PatchWord{0x00dec528, 0x00000000, 0x20000000}, PatchWord{0x00dec570, 0x00000000, 0x00000008},
    PatchWord{0x00dec574, 0x00000000, 0x00200000}, PatchWord{0x00dec580, 0x00000000, 0x00010000},
    PatchWord{0x00dec584, 0x00000000, 0x04000000}, PatchWord{0x00dec58c, 0x00000000, 0x00000200},
    // checked, not changed: the loop around the search, its table's address and the table
    PatchWord{0x01143aac, 0xe59f61f0, 0xe59f61f0}, PatchWord{0x01143ab0, 0xe3a02c06, 0xe3a02c06},
    PatchWord{0x01143ab4, 0xe4903004, 0xe4903004}, PatchWord{0x01143ab8, 0xe3530000, 0xe3530000},
    PatchWord{0x01143abc, 0x0a00000c, 0x0a00000c}, PatchWord{0x01143ac0, 0xe593c000, 0xe593c000},
    PatchWord{0x01143ac4, 0xe35c0000, 0xe35c0000}, PatchWord{0x01143ac8, 0x0a000009, 0x0a000009},
    PatchWord{0x01143ad0, 0xe796e001, 0xe796e001}, PatchWord{0x01143ad4, 0xe15e000c, 0xe15e000c},
    PatchWord{0x01143ad8, 0x1a000002, 0x1a000002}, PatchWord{0x01143adc, 0xe79de001, 0xe79de001},
    PatchWord{0x01143ae0, 0xe35e0000, 0xe35e0000}, PatchWord{0x01143ae4, 0x078d3001, 0x078d3001},
    PatchWord{0x01143ae8, 0xe2811004, 0xe2811004}, PatchWord{0x01143aec, 0xe3510054, 0xe3510054},
    PatchWord{0x01143af0, 0x1afffff6, 0x1afffff6}, PatchWord{0x01143af4, 0xe2522001, 0xe2522001},
    PatchWord{0x01143af8, 0x1affffed, 0x1affffed}, PatchWord{0x01143ca4, 0x01143cac, 0x01143cac},
    PatchWord{0x01143cac, 0xa091c4dd, 0xa091c4dd}, PatchWord{0x01143cb0, 0x2c0a3cb5, 0x2c0a3cb5},
    PatchWord{0x01143cb4, 0x3a5c5fba, 0x3a5c5fba}, PatchWord{0x01143cb8, 0xa78b6703, 0xa78b6703},
    PatchWord{0x01143cbc, 0x04b8c790, 0x04b8c790}, PatchWord{0x01143cc0, 0x2c0a3cb5, 0x2c0a3cb5},
    PatchWord{0x01143cc4, 0xb3d718db, 0xb3d718db}, PatchWord{0x01143cc8, 0xd948101a, 0xd948101a},
    PatchWord{0x01143ccc, 0xdaf7ff35, 0xdaf7ff35}, PatchWord{0x01143cd0, 0x13e0b488, 0x13e0b488},
    PatchWord{0x01143cd4, 0xe8d8f368, 0xe8d8f368}, PatchWord{0x01143cd8, 0xe538313c, 0xe538313c},
    PatchWord{0x01143cdc, 0x04b8c790, 0x04b8c790}, PatchWord{0x01143ce0, 0x51ea3fe9, 0x51ea3fe9},
    PatchWord{0x01143ce4, 0xac009883, 0xac009883}, PatchWord{0x01143ce8, 0x32382b21, 0x32382b21},
    PatchWord{0x01143cec, 0xe5100089, 0xe5100089}, PatchWord{0x01143cf0, 0xe6f7224a, 0xe6f7224a},
    PatchWord{0x01143cf4, 0xbaeb902d, 0xbaeb902d}, PatchWord{0x01143cf8, 0x00000000, 0x00000000},
    PatchWord{0x01143cfc, 0x00000000, 0x00000000},
};

constexpr u64 XenobladeUsa = 0x000400000F700100;
constexpr u64 MonsterHunter4UltimateUsa = 0x0004000000126300;
constexpr u64 MonsterHunter4UltimateEur = 0x0004000000126100;
constexpr u64 MonsterHunterXxJpn = 0x0004000000197100;

constexpr std::array title_patches{
    // Monster Hunter 4 Ultimate (USA): no code words, the renderer's work alone.
    TitlePatch{MonsterHunter4UltimateUsa, Translatable("SaNch0sE optimizations"),
               Translatable("Speed-ups made for this game on the Vita, with the same picture. Its "
                            "sprite, grass and particle batches get the room they need, and stay "
                            "short where their sprites lie far apart in the game's data. A screen "
                            "the layout does not show is not drawn."),
               std::span<const PatchWord>{}, nullptr, TuningGeometryBatches | TuningHiddenScreen | TuningHudScale |
                   TuningEvenPacing | TuningKeepMovedPages | TuningFastShadows |
                   TuningPvEffectLighting},
    TitlePatch{MonsterHunter4UltimateUsa, Translatable("GPU buffers reported"),
               Translatable("The game tells Azahar where its models and textures are and "
                            "when it rewrites them, so Azahar has less to keep track of."),
               mh4u_buffer_watchers, nullptr, 0, Mh4uBuffersLoaded},
    TitlePatch{MonsterHunter4UltimateUsa, Translatable("Heavenfall object search"),
               Translatable("With the Heavenfall mod, its search of a table for each object skips "
                            "the objects the table cannot hold, with the same result."),
               mh4u_heavenfall_object_filter},
    TitlePatch{MonsterHunter4UltimateUsa, Translatable("Heavenfall object kinds"),
               Translatable("With the Heavenfall mod, its search for objects of certain kinds "
                            "skips the objects of other kinds, with the same result."),
               mh4u_heavenfall_kind_filter},
    // Monster Hunter 4 Ultimate (Europe): the USA's, its code's own watchers (the base game's or
    // its update's: one goes in), and Heavenfall's searches where its European code has the
    // American's words there (it puts its own code at the same addresses for both).
    TitlePatch{MonsterHunter4UltimateEur, Translatable("SaNch0sE optimizations"),
               Translatable("Speed-ups made for this game on the Vita, with the same picture. Its "
                            "sprite, grass and particle batches get the room they need, and stay "
                            "short where their sprites lie far apart in the game's data. A screen "
                            "the layout does not show is not drawn."),
               std::span<const PatchWord>{}, nullptr, TuningGeometryBatches | TuningHiddenScreen | TuningHudScale |
                   TuningEvenPacing | TuningKeepMovedPages | TuningFastShadows |
                   TuningPvEffectLighting},
    TitlePatch{MonsterHunter4UltimateEur, Translatable("GPU buffers reported"),
               Translatable("The game tells Azahar where its models and textures are and "
                            "when it rewrites them, so Azahar has less to keep track of."),
               mh4u_eur_buffer_watchers, nullptr, TuningDemoteWaitedBuffers,
               Mh4uEurBuffersLoaded},
    TitlePatch{MonsterHunter4UltimateEur, Translatable("GPU buffers reported (update)"),
               Translatable("The game tells Azahar where its models and textures are and "
                            "when it rewrites them, so Azahar has less to keep track of."),
               mh4u_eur_update_buffer_watchers, nullptr, TuningDemoteWaitedBuffers,
               Mh4uEurUpdateBuffersLoaded},
    TitlePatch{MonsterHunter4UltimateEur, Translatable("Heavenfall object search"),
               Translatable("With the Heavenfall mod, its search of a table for each object skips "
                            "the objects the table cannot hold, with the same result."),
               mh4u_heavenfall_object_filter},
    TitlePatch{MonsterHunter4UltimateEur, Translatable("Heavenfall object kinds"),
               Translatable("With the Heavenfall mod, its search for objects of certain kinds "
                            "skips the objects of other kinds, with the same result."),
               mh4u_heavenfall_kind_filter},
    // Monster Hunter XX (Japan): the Fast shadows, Per-vertex effect lighting, Parallel geometry,
    // HUD resolution and Even frame pacing options and the geometry shader draws' room; the rest runs as in beta-1.
    // Its frame is drawn as MH4U's (the 3D picture with depth, then the HUD without), so the HUD
    // scale applies.
    TitlePatch{MonsterHunterXxJpn, Translatable("Speed options"),
               Translatable("Offers Per-vertex effect lighting and HUD resolution for this game "
                            "and starts it with Fast shadows and Parallel geometry on."),
               std::span<const PatchWord>{}, nullptr,
               TuningFastShadows | TuningGeometryBatches | TuningPvEffectLighting |
                   TuningKeepMovedPages | TuningParallelGeometry | TuningHudScale |
                   TuningEvenPacing | TuningTexSBias},
    TitlePatch{MonsterHunterXxJpn, Translatable("GPU buffers reported"),
               Translatable("The game tells Azahar where its models and textures are and "
                            "when it rewrites them, so Azahar has less to keep track of."),
               mhxx_buffer_watchers, nullptr, TuningDemoteWaitedBuffers, MhxxBuffersLoaded},
    TitlePatch{XenobladeUsa, Translatable("Left eye only"),
               Translatable("The game draws its 3D scene twice, once per eye, even with 3D off. "
                            "Only one picture is shown, so only the left eye's is drawn."),
               xenoblade_left_eye},
    TitlePatch{XenobladeUsa, Translatable("Joined 2D quads"),
               Translatable("The game draws its text and menus one small square at a time. Squares "
                            "drawn one after another are joined into one draw."),
               xenoblade_quads},
    TitlePatch{XenobladeUsa, Translatable("Fewer texture writes"),
               Translatable("The game rewrites a texture's settings every time it uses one. Now "
                            "they are written only when they change, which saves work."),
               xenoblade_texture_binds},
    TitlePatch{XenobladeUsa, Translatable("Fewer model writes"),
               Translatable("The game rewrites each model's visibility every frame. Now it is "
                            "written only when it changes, which saves work."),
               xenoblade_mesh_visibility},
    TitlePatch{XenobladeUsa, Translatable("Model files reported"),
               Translatable("The game tells Azahar where the model and texture files it loads are, "
                            "so Azahar has less to keep track of."),
               xenoblade_resource_watcher},
    TitlePatch{XenobladeUsa, Translatable("Three command buffers"),
               Translatable("The game takes turns between two buffers for each frame's GPU "
                            "commands. With three, it waits less for the GPU."),
               xenoblade_three_frame_buffers, XenobladeThreeFrameBuffersApplied},
    TitlePatch{XenobladeUsa, Translatable("Command buffer reported"),
               Translatable("The game tells Azahar which command buffer each frame fills, so "
                            "Azahar has less to keep track of."),
               xenoblade_frame_buffer_watcher},
};

/// A game the patches above are made for, as a player tells a copy of it: its product code (on
/// the cartridge's label; the last letter is the region) and the code's revision (the exheader's
/// remaster version).
struct PatchedTitle {
    u64 title_id;
    const char* name;
    const char* product_code;
    const char* region;
    u16 remaster_version;
};

constexpr std::array patched_titles{
    PatchedTitle{XenobladeUsa, "Xenoblade Chronicles 3D", "KTR-P-CAFE", Translatable("USA"), 2},
};

/// The region a product code's last letter names.
const char* RegionOf(std::string_view product_code) {
    if (product_code.empty()) {
        return Translatable("another region");
    }
    switch (product_code.back()) {
    case 'E':
        return Translatable("USA");
    case 'P':
        return Translatable("Europe");
    case 'J':
        return Translatable("Japan");
    case 'K':
        return Translatable("Korea");
    case 'C':
        return Translatable("China");
    case 'T':
        return Translatable("Taiwan");
    case 'U':
        return Translatable("Australia");
    default:
        return Translatable("another region");
    }
}

} // namespace

std::optional<WatchHook> WatchHookAt(u64 title_id, VAddr site) {
    const auto find = [site](std::span<const HookSite> sites) -> std::optional<WatchHook> {
        for (const HookSite& h : sites) {
            if (h.site == site) {
                return WatchHook{h.event, h.replaced};
            }
        }
        return std::nullopt;
    };
    if (title_id == MonsterHunterXxJpn) {
        return find(mhxx_hook_sites);
    }
    if (title_id == MonsterHunter4UltimateEur) {
        if (auto hook = find(mh4u_eur_hook_sites)) {
            return hook;
        }
        return find(mh4u_eur_update_hook_sites);
    }
    return std::nullopt;
}

std::string TitlePatchesWarning(u64 title_id, std::string_view product_code, u16 remaster_version,
                                const std::vector<bool>& in) {
    for (const PatchedTitle& t : patched_titles) {
        const std::string_view wanted{t.product_code};
        const std::string_view stem = wanted.substr(0, wanted.size() - 1);
        if (title_id == t.title_id) {
            const auto left_out = std::count(in.begin(), in.end(), false);
            if (left_out == 0) {
                return {};
            }
            return fmt::format(
                fmt::runtime(Tr("For full speed, play {} from the {} copy ({}), revision {}, "
                                "without an update. This copy is revision {} or has an update "
                                "installed, so {} of its {} speed patches are left out.")),
                t.name, Tr(t.region), t.product_code, t.remaster_version, remaster_version,
                left_out, in.size());
        }
        if (product_code.size() == wanted.size() && product_code.starts_with(stem)) {
            return fmt::format(
                fmt::runtime(Tr("For full speed, play {} from the {} copy ({}), revision {}, "
                                "without an update. This copy is from {} ({}), so it runs without "
                                "Azahar's speed patches.")),
                t.name, Tr(t.region), t.product_code, t.remaster_version,
                Tr(RegionOf(product_code)), product_code);
        }
    }
    return {};
}

namespace {

/// Code as its words: a process's from the host memory behind it, copied 32 KiB at a time into a
/// window (word by word, the reads through the guest memory's mapping cost ~50-80 ns each), or a
/// code image's.
class CodeReader {
public:
    CodeReader(Kernel::Process& process, VAddr base_, u32 bytes) : base{base_}, words{bytes / 4} {
        auto blocks = process.vm_manager.GetBackingBlocksForRange(base, bytes);
        if (blocks.Succeeded()) {
            u32 at = 0;
            for (auto& [backing, size] : blocks.Unwrap()) {
                pieces.push_back({at, size / 4, reinterpret_cast<const u32*>(backing.GetPtr())});
                at += size / 4;
            }
        }
        words = pieces.empty() ? 0 : std::min(words, pieces.back().first + pieces.back().words);
        window.resize(WindowWords);
    }

    CodeReader(VAddr base_, std::span<const u8> bytes)
        : base{base_}, words{static_cast<u32>(bytes.size() / 4)} {
        DEBUG_ASSERT(reinterpret_cast<uintptr_t>(bytes.data()) % 4 == 0);
        if (words != 0) {
            pieces.push_back({0, words, reinterpret_cast<const u32*>(bytes.data())});
        }
        window.resize(WindowWords);
    }

    [[nodiscard]] u32 Words() const {
        return words;
    }
    [[nodiscard]] VAddr Base() const {
        return base;
    }
    [[nodiscard]] u32 operator[](u32 i) {
        if (i - window_first >= window_words) {
            Fill(i);
        }
        return window[i - window_first];
    }

private:
    static constexpr u32 WindowWords = 8192;
    struct Piece {
        u32 first;
        u32 words;
        const u32* data;
    };

    /// The window from word `i` on (a scan's next words), from 4 KiB before it: a literal an
    /// instruction loads from behind it (ldr rd, [pc, #-imm]) is inside too.
    void Fill(u32 i) {
        DEBUG_ASSERT_MSG(i < words, "code reader: word {} of {}", i, words);
        window_first = i >= 1026 ? i - 1026 : 0;
        window_words = std::min(WindowWords, words - window_first);
        u32 done = 0;
        auto piece = std::upper_bound(pieces.begin(), pieces.end(), window_first,
                                      [](u32 v, const Piece& p) { return v < p.first; }) -
                     1;
        while (done < window_words) {
            const u32 from = window_first + done - piece->first;
            const u32 n = std::min(window_words - done, piece->words - from);
            std::memcpy(window.data() + done, piece->data + from, n * 4);
            done += n;
            ++piece;
        }
    }

    VAddr base;
    u32 words;
    std::vector<Piece> pieces;
    std::vector<u32> window;
    u32 window_first = 0;
    u32 window_words = 0;
};

u32 RotImm(u32 imm12) {
    const u32 r = (imm12 >> 8) * 2;
    const u32 v = imm12 & 0xff;
    return r != 0 ? (v >> r) | (v << (32 - r)) : v;
}

VAddr BlTarget(u32 x, VAddr at) {
    if ((x & 0xFF000000) != 0xEB000000) {
        return 0;
    }
    const s32 off = static_cast<s32>(x << 8) >> 8;
    return static_cast<VAddr>(at + 8 + off * 4);
}

/// What a register or a stack slot holds in FsaaSlotLiteral's simulation.
struct Held {
    enum Kind : u8 { None, Literal, SpOffset } kind = None;
    u32 a = 0; ///< the literal's address, or the offset from sp
    u32 v = 0; ///< the literal's value
};

/// The literal that the stack argument `slot` holds at the call at word `call`: the caller run
/// forward from 512 words before it, its registers, VFP registers and stack slots holding a
/// literal (an `ldr rd, [pc, #imm]`'s), an sp offset (`add rd, sp, #imm`) or nothing.
Held FsaaSlotLiteral(CodeReader& code, u32 call, u32 slot) {
    std::array<Held, 16> r{};
    std::array<Held, 32> s{};
    std::array<Held, 1024> m{}; // sp + 0 .. 4092
    const auto base_of = [&](u32 rn) -> std::optional<u32> {
        if (rn == 13) {
            return 0u;
        }
        if (r[rn].kind == Held::SpOffset) {
            return r[rn].a;
        }
        return std::nullopt;
    };
    const auto slot_of = [&](std::optional<u32> off) -> Held* {
        return off && *off % 4 == 0 && *off < 4096 ? &m[*off / 4] : nullptr;
    };
    const auto load = [&](Held& to, std::optional<u32> off) {
        Held* from = slot_of(off);
        to = from != nullptr ? *from : Held{};
    };
    const auto store = [&](const Held& from, std::optional<u32> off) {
        if (Held* to = slot_of(off)) {
            *to = from.kind == Held::Literal ? from : Held{};
        }
    };
    const VAddr end = code.Base() + code.Words() * 4;
    for (u32 i = call > 512 ? call - 512 : 0; i < call; i++) {
        const u32 x = code[i];
        const VAddr at = code.Base() + i * 4;
        const u32 cond = x >> 28;
        const u32 rd = (x >> 12) & 15;
        const u32 rn = (x >> 16) & 15;
        if (cond != 0xE) {
            // A conditional instruction: what it writes is no longer known.
            if (cond == 0xF) {
                continue;
            }
            if ((x & 0x0C000000) == 0x04000000) {
                if (x & 0x00100000) {
                    r[rd] = {};
                } else if (rn == 13) {
                    store({}, x & 0xfff);
                }
            } else if ((x & 0x0C000000) == 0 && (x & 0x01900000) != 0x01000000) {
                r[rd] = {};
            } else if ((x & 0x0E000000) == 0x08000000) {
                if (x & 0x00100000) {
                    for (u32 k = 0; k < 16; k++) {
                        if (x >> k & 1) {
                            r[k] = {};
                        }
                    }
                } else {
                    m.fill({});
                }
            } else if ((x & 0x0E000E00) == 0x0C000A00 || (x & 0x0F000E10) == 0x0E000A00) {
                s.fill({});
                m.fill({});
            }
            continue;
        }
        if ((x & 0xFF7F0000) == 0xE51F0000) { // ldr rd, [pc, #+-imm]
            const u32 imm = x & 0xfff;
            const VAddr a = (x & 0x00800000) ? at + 8 + imm : at + 8 - imm;
            if (a >= code.Base() && a < end && a % 4 == 0) {
                r[rd] = {Held::Literal, a, code[(a - code.Base()) / 4]};
            } else {
                r[rd] = {};
            }
            continue;
        }
        if ((x & 0xFFF00000) == 0xE5900000 || (x & 0xFFF00000) == 0xE5800000) {
            // ldr / str rd, [rn, #imm]
            const auto b = base_of(rn);
            const std::optional<u32> off = b ? std::optional<u32>{*b + (x & 0xfff)} : std::nullopt;
            if (x & 0x00100000) {
                load(r[rd], off);
            } else {
                store(r[rd], off);
            }
            continue;
        }
        if ((x & 0xFFFF0000) == 0xE28D0000) { // add rd, sp, #imm
            r[rd] = {Held::SpOffset, RotImm(x & 0xfff), 0};
            continue;
        }
        if ((x & 0xFFFF0FF0) == 0xE1A00000) { // mov rd, rm
            const u32 rm = x & 15;
            r[rd] = rm == 13 ? Held{Held::SpOffset, 0, 0} : r[rm];
            continue;
        }
        if ((x & 0xFFC00000) == 0xE8800000) { // ldmia / stmia rn{!}, {list}
            const auto b = base_of(rn);
            u32 index = 0;
            for (u32 k = 0; k < 16; k++) {
                if (!(x >> k & 1)) {
                    continue;
                }
                const std::optional<u32> off =
                    b ? std::optional<u32>{*b + 4 * index} : std::nullopt;
                if (x & 0x00100000) {
                    load(r[k], off);
                } else {
                    store(r[k], off);
                }
                index++;
            }
            if ((x & 0x00200000) && rn != 13) {
                r[rn] = b ? Held{Held::SpOffset, *b + 4 * index, 0} : Held{};
            }
            continue;
        }
        if ((x & 0xFF300F00) == 0xED100A00 || (x & 0xFF300F00) == 0xED000A00) {
            // vldr / vstr sd, [rn, #+-imm * 4]
            const u32 sd = ((x >> 12) & 15) << 1 | ((x >> 22) & 1);
            const auto b = base_of(rn);
            const u32 imm = (x & 0xff) * 4;
            const std::optional<u32> off =
                b ? std::optional<u32>{(x & 0x00800000) ? *b + imm : *b - imm} : std::nullopt;
            if (x & 0x00100000) {
                load(s[sd], off);
            } else {
                store(s[sd], off);
            }
            continue;
        }
        if ((x & 0xFFB00F00) == 0xEC900A00 || (x & 0xFFB00F00) == 0xEC800A00) {
            // vldmia / vstmia rn, {sd ...}
            const u32 sd = ((x >> 12) & 15) << 1 | ((x >> 22) & 1);
            const auto b = base_of(rn);
            for (u32 k = 0; k < (x & 0xff) && sd + k < 32; k++) {
                const std::optional<u32> off = b ? std::optional<u32>{*b + 4 * k} : std::nullopt;
                if (x & 0x00100000) {
                    load(s[sd + k], off);
                } else {
                    store(s[sd + k], off);
                }
            }
            continue;
        }
        if ((x & 0xFF000000) == 0xEB000000) { // bl: the caller-saved registers go
            for (const u32 k : {0u, 1u, 2u, 3u, 12u, 14u}) {
                r[k] = {};
            }
            for (u32 k = 0; k < 16; k++) {
                s[k] = {};
            }
            continue;
        }
        // Anything else that writes a core register leaves it unknown.
        if (((x & 0x0C000000) == 0 && (x & 0x01900000) != 0x01000000) ||
            ((x & 0x0C000000) == 0x04000000 && (x & 0x00100000))) {
            r[rd] = {};
        }
    }
    return m[slot];
}

std::vector<u32> CallsTo(CodeReader& code, VAddr target) {
    std::vector<u32> calls;
    for (u32 i = 0; i < code.Words(); i++) {
        if (BlTarget(code[i], code.Base() + i * 4) == target) {
            calls.push_back(i);
        }
    }
    return calls;
}

} // namespace

namespace {

/// MT Framework's build stamp in the read-only data ("MasterRelease CTR Oct 15 2014 14:02:51": its
/// configuration, platform and build time), or empty.
std::string BuildStamp(CodeReader& data) {
    constexpr std::string_view Prefix = "MasterRelease CTR ";
    const auto byte = [&](u32 at) { return static_cast<char>(data[at / 4] >> (at % 4 * 8)); };
    for (u32 i = 0; i + 1 < data.Words(); i++) {
        const u64 pair = data[i] | u64{data[i + 1]} << 32;
        for (u32 shift = 0; shift < 4; shift++) {
            if (static_cast<u32>(pair >> (shift * 8)) != 0x7473614D) { // "Mast"
                continue;
            }
            const u32 at = i * 4 + shift;
            std::string stamp;
            for (u32 k = 0; at + k < data.Words() * 4 && k < 64; k++) {
                const char c = byte(at + k);
                if (c == 0) {
                    break;
                }
                stamp += c;
            }
            if (stamp.starts_with(Prefix)) {
                return stamp;
            }
        }
    }
    return {};
}

} // namespace

namespace {

constexpr std::array<EngineSetting, EngineSettingCount> engine_settings{{
    {{"mFSAA_2D"},
     10,
     EngineDefault::Off,
     Translatable("Anti-aliasing"),
     Translatable("Draws the 3D scene twice a frame and blends the two for smoother edges. It "
                  "costs a lot of speed.")},
    {{"mULCDEnableEdit", "mULCDEnable"},
     6,
     EngineDefault::Off,
     Translatable("Right eye render"),
     Translatable("Draws the scene a second time for the right eye of the 3D effect. Off, the "
                  "scene is drawn once, which is faster.")},
    {{"FSAA2X"},
     -1,
     EngineDefault::Off,
     Translatable("Top screen 2x anti-aliasing"),
     Translatable("Draws the top screen at twice its resolution and scales it down for smoother "
                  "edges. Slower.")},
    {{"FSAA4X"},
     -1,
     EngineDefault::Off,
     Translatable("Top screen 4x anti-aliasing"),
     Translatable("Draws the top screen at four times its resolution and scales it down for "
                  "smoother edges. Much slower.")},
    {{"NoAADisplay1"},
     -1,
     EngineDefault::On,
     Translatable("Skip bottom screen anti-aliasing"),
     Translatable("Leaves out the bottom screen's anti-aliasing, which is faster.")},
    {{"FSAA2XDisplay1"},
     -1,
     EngineDefault::Off,
     Translatable("Bottom screen 2x anti-aliasing"),
     Translatable("Draws the bottom screen at twice its resolution and scales it down for "
                  "smoother edges. Slower.")},
    {{"FSAA4XDisplay1"},
     -1,
     EngineDefault::Off,
     Translatable("Bottom screen 4x anti-aliasing"),
     Translatable("Draws the bottom screen at four times its resolution and scales it down for "
                  "smoother edges. Much slower.")},
    {{"mVSyncEdit", "mVsyncEdit", "mVSync"},
     0,
     EngineDefault::Game,
     Translatable("Vertical sync"),
     Translatable("The game waits for the screen to refresh before it shows a new frame.")},
    {{"mTripleBufferRenderWaitEdit", "mTripleBufferRenderWait"},
     2,
     EngineDefault::Game,
     Translatable("Triple buffer wait"),
     Translatable("The game waits for a frame to finish when it draws with three frame buffers.")},
    {{"mRenderSkipEdit", "mRenderSkip"},
     -1,
     EngineDefault::Game,
     Translatable("Skip frames when slow"),
     Translatable("The game leaves frames undrawn when it falls behind, to keep up its speed.")},
}};

constexpr std::array<EngineValue, EngineValueCount> engine_values{{
    {"mMaxFps",
     12,
     {0, 0x41F00000, 0x42700000},
     {Translatable("Game default"), "30", "60"},
     Translatable("Frame rate limit"),
     Translatable("The most frames a second the game runs. At 60, a game made for 30 runs at 60 "
                  "when the emulator keeps up, and slower when it can't.")},
    {"mGlobalSpeed",
     12,
     {0, 0x3F000000, 0x3FC00000, 0x40000000},
     {Translatable("Game default"), "0.5x", "1.5x", "2x"},
     Translatable("Game speed"),
     Translatable("How fast the game's time runs: 1.5x and 2x make everything move faster, 0.5x "
                  "slower.")},
    {"mDisplaySkip",
     6,
     {0, 1, 2, 3},
     {Translatable("Game default"), Translatable("1 in 2"), Translatable("1 in 3"),
      Translatable("1 in 4")},
     Translatable("Show fewer frames"),
     Translatable("The game shows only one of every two, three or four frames it makes, which can "
                  "let it run faster.")},
}};

constexpr std::array<EngineFilter, EngineFilterCount> engine_filters{{
    {"uBloomFilter", Translatable("Bloom"),
     Translatable("The glow around bright lights and surfaces.")},
    {"uDOFFilter", Translatable("Depth of field"),
     Translatable("The blur on what is far from where the camera focuses.")},
    {"uBokehFilter", Translatable("Bokeh"),
     Translatable("The shapes of out-of-focus lights in the depth of field blur.")},
    {"uColorCorrectFilter", Translatable("Colour correction"),
     Translatable("The game's colour grading: its tones, brightness and contrast.")},
    {"uRadialBlurFilter", Translatable("Radial blur"),
     Translatable("The blur streaking out from a point, for impacts and roars.")},
    {"uMotionBlurFilter", Translatable("Motion blur"),
     Translatable("The blur of the scene when the camera moves fast.")},
    {"uOutlineFilter", Translatable("Outlines"),
     Translatable("The outlines drawn around characters and objects.")},
    {"uHazeFilter", Translatable("Heat haze"), Translatable("The shimmer over heat and fire.")},
    {"uTVNoiseFilter", Translatable("Screen noise"),
     Translatable("The noise and lines laid over the screen in some scenes.")},
}};

/// Whether the code holds `name` at word `i`, ended by a NUL: where the compiler puts the engine's
/// property names, word-aligned beside the code that registers them.
bool NameAt(CodeReader& code, u32 i, std::string_view name) {
    for (u32 k = 0; k <= name.size(); k++) {
        const u32 at = i * 4 + k;
        if (at / 4 >= code.Words()) {
            return false;
        }
        const char c = static_cast<char>(code[at / 4] >> (at % 4 * 8));
        if (c != (k < name.size() ? name[k] : '\0')) {
            return false;
        }
    }
    return true;
}

struct Image {
    CodeReader& code;
    CodeReader& ro;
    CodeReader& data;

    [[nodiscard]] std::optional<u32> Word(VAddr a) {
        for (CodeReader* r : {&code, &ro, &data}) {
            if (a % 4 == 0 && a >= r->Base() && (a - r->Base()) / 4 < r->Words()) {
                return (*r)[(a - r->Base()) / 4];
            }
        }
        return std::nullopt;
    }
};

/// The bit a property's accessor at `a` sets (a setter's orrne/biceq or bicne/orreq of one bit),
/// else the bit it reads (a getter's tst or and of one bit, or lsl #s then lsr #31, the byte an
/// ldrb loads counted in), and whether it sets it; nothing for any other function.
struct AccessorBit {
    u32 bit;
    bool sets;
};
std::optional<AccessorBit> DecodeAccessor(CodeReader& code, VAddr a) {
    if (a % 4 != 0 || a < code.Base() || (a - code.Base()) / 4 >= code.Words()) {
        return std::nullopt;
    }
    const u32 first = (a - code.Base()) / 4;
    u32 byte = 0;
    std::optional<u32> reads;
    for (u32 i = first; i < first + 24 && i + 1 < code.Words(); i++) {
        const u32 x = code[i];
        if (x == 0xE12FFF1E) { // bx lr
            break;
        }
        const u32 cond = x >> 28;
        const u32 imm = RotImm(x & 0xfff);
        if ((x & 0x0E500000) == 0x04500000 && (x & 0x00100000) && !reads) { // ldrb
            byte = (x & 0xfff) & 3;
        }
        const bool orr_bic = (x & 0x0FE00000) == 0x03800000 || (x & 0x0FE00000) == 0x03C00000;
        if (orr_bic && cond <= 1 && std::has_single_bit(imm)) {
            return AccessorBit{static_cast<u32>(std::countr_zero(imm)), true};
        }
        if (reads || cond != 0xE) {
            continue;
        }
        if (((x & 0x0FE00000) == 0x02000000 || (x & 0x0FF0F000) == 0x03100000) &&
            std::has_single_bit(imm)) {
            reads = static_cast<u32>(std::countr_zero(imm)) + 8 * byte;
        } else if ((x & 0x0FFF0070) == 0x01A00000 && ((x >> 7) & 31) != 0) { // lsl #s
            const u32 y = code[i + 1];
            if ((y & 0x0FFF0FF0) == 0x01A00FA0 || (y & 0x0FF00FF0) == 0x01500FA0) {
                reads = 31 - ((x >> 7) & 31) + 8 * byte; // lsr #31, or cmp rN, rM, lsr #31
            }
        }
    }
    if (reads && *reads < 32) {
        return AccessorBit{*reads, false};
    }
    return std::nullopt;
}

/// The bit of the property whose name the `add rd, pc, #imm` at word `ref` points at: its
/// registering function (back to its push {..., lr}) run forward, over its literal pools, with the
/// words its registers hold from literals and tables, to the next call of the function that
/// inserts a property (the one it calls most); the words that step loads, read as accessors. A
/// setter's bit, else a getter's; nothing where they disagree.
std::optional<u32> RegisteredBit(Image& image, u32 ref, u32& function) {
    CodeReader& code = image.code;
    constexpr u32 FunctionWords = 0x2000;
    constexpr u32 StepWords = 64;
    u32 f = ref;
    while (f > 0 && ref - f < FunctionWords && (code[f] & 0xFFFF4000) != 0xE92D4000) {
        f--;
    }
    if ((code[f] & 0xFFFF4000) != 0xE92D4000) {
        return std::nullopt;
    }
    function = f;
    const u32 last = std::min(code.Words(), ref + StepWords);
    std::vector<std::pair<VAddr, u32>> called;
    for (u32 i = f; i < last; i++) {
        const VAddr to = BlTarget(code[i], code.Base() + i * 4);
        if (to == 0) {
            continue;
        }
        const auto it = std::find_if(called.begin(), called.end(),
                                     [&](const auto& c) { return c.first == to; });
        if (it != called.end()) {
            it->second++;
        } else {
            called.emplace_back(to, 1);
        }
    }
    if (called.empty()) {
        return std::nullopt;
    }
    const VAddr insert =
        std::max_element(called.begin(), called.end(), [](const auto& a, const auto& b) {
            return a.second < b.second;
        })->first;
    u32 start = f;
    std::optional<u32> end;
    for (u32 i = f; i < last && !end; i++) {
        if (BlTarget(code[i], code.Base() + i * 4) == insert) {
            if (i < ref) {
                start = i;
            } else {
                end = i;
            }
        }
    }
    if (!end) {
        return std::nullopt;
    }
    std::array<std::optional<u32>, 16> r{};
    std::vector<u32> loaded;
    const auto load = [&](u32 i, std::optional<VAddr> a) -> std::optional<u32> {
        const std::optional<u32> v = a ? image.Word(*a) : std::nullopt;
        if (v && i > start) {
            loaded.push_back(*v);
        }
        return v;
    };
    for (u32 i = f; i < *end; i++) {
        const u32 x = code[i];
        const u32 rd = (x >> 12) & 15;
        const u32 rn = (x >> 16) & 15;
        const VAddr pc = code.Base() + i * 4 + 8;
        const bool writes_rd = ((x & 0x0C000000) == 0 && (x & 0x01900000) != 0x01000000) ||
                               (x & 0x0C100000) == 0x04100000;
        if ((x >> 28) != 0xE) {
            if (writes_rd) {
                r[rd].reset();
            }
            continue;
        }
        const u32 imm = x & 0xfff;
        const bool up = (x & 0x00800000) != 0;
        if ((x & 0xFF000000) == 0xEA000000) {
            // b: over a literal pool (the function runs straight on); one back ends it.
            const VAddr to = pc + static_cast<u32>(static_cast<s32>(x << 8) >> 6);
            if (to <= pc - 8) {
                break;
            }
            i = (to - code.Base()) / 4 - 1;
        } else if (BlTarget(x, pc - 8) != 0) {
            for (const u32 k : {0u, 1u, 2u, 3u, 12u, 14u}) {
                r[k].reset();
            }
        } else if ((x & 0x0FE00000) == 0x02800000 || (x & 0x0FE00000) == 0x02400000) {
            // add / sub rd, rn, #imm
            const std::optional<u32> b = rn == 15 ? std::optional<u32>{pc} : r[rn];
            const bool add = (x & 0x0FE00000) == 0x02800000;
            r[rd] =
                b ? std::optional<u32>{add ? *b + RotImm(imm) : *b - RotImm(imm)} : std::nullopt;
        } else if ((x & 0x0FFF0FF0) == 0x01A00000) { // mov rd, rm
            r[rd] = r[x & 15];
        } else if ((x & 0x0E500000) == 0x04100000) { // ldr rd, [rn, #imm]{!} / [rn], #imm
            const std::optional<u32> b = rn == 15 ? std::optional<u32>{pc} : r[rn];
            const bool pre = (x & 0x01000000) != 0;
            const std::optional<u32> moved =
                b ? std::optional<u32>{up ? *b + imm : *b - imm} : std::nullopt;
            const std::optional<u32> v = load(i, pre ? moved : b);
            if ((!pre || (x & 0x00200000)) && rn != 15) {
                r[rn] = moved;
            }
            r[rd] = v;
        } else if ((x & 0x0E5000F0) == 0x004000D0 && (x & 0x01000000)) { // ldrd rd, [rn, #imm]
            const u32 off = ((x >> 4) & 0xF0) | (x & 0xF);
            const std::optional<u32> b = r[rn];
            const std::optional<VAddr> a =
                b ? std::optional<VAddr>{up ? *b + off : *b - off} : std::nullopt;
            r[rd] = load(i, a);
            r[(rd + 1) & 15] = load(i, a ? std::optional<VAddr>{*a + 4} : std::nullopt);
            if (x & 0x00200000) {
                r[rn] = a;
            }
        } else if ((x & 0x0E100000) == 0x08100000) { // ldm rn{!}, {list}
            const u32 n = static_cast<u32>(std::popcount(x & 0xffff));
            const bool pre = (x & 0x01000000) != 0;
            const std::optional<u32> b = r[rn];
            std::optional<VAddr> a;
            if (b) {
                a = up ? *b + (pre ? 4 : 0) : *b - 4 * n + (pre ? 0 : 4);
            }
            for (u32 k = 0, at = 0; k < 16; k++) {
                if (x >> k & 1) {
                    r[k] = load(i, a ? std::optional<VAddr>{*a + 4 * at} : std::nullopt);
                    at++;
                }
            }
            if ((x & 0x00200000) && !(x >> rn & 1)) {
                r[rn] = b ? std::optional<u32>{up ? *b + 4 * n : *b - 4 * n} : std::nullopt;
            }
        } else if ((x & 0x0F300E00) == 0x0D100A00) { // vldr sd / dd, [rn, #+-imm * 4]
            const std::optional<u32> b = rn == 15 ? std::optional<u32>{pc} : r[rn];
            const u32 off = (x & 0xff) * 4;
            const std::optional<VAddr> a =
                b ? std::optional<VAddr>{up ? *b + off : *b - off} : std::nullopt;
            for (u32 k = 0; k < ((x & 0x100) ? 2u : 1u); k++) {
                load(i, a ? std::optional<VAddr>{*a + 4 * k} : std::nullopt);
            }
        } else if ((x & 0x0F900E00) == 0x0C900A00) { // vldmia rn{!}, {...}
            const std::optional<u32> b = r[rn];
            for (u32 k = 0; k < (x & 0xff); k++) {
                load(i, b ? std::optional<VAddr>{*b + 4 * k} : std::nullopt);
            }
            if (x & 0x00200000) {
                r[rn] = b ? std::optional<u32>{*b + 4 * (x & 0xff)} : std::nullopt;
            }
        } else if (writes_rd) {
            r[rd].reset();
        } else if (((x & 0x0E100000) == 0x08000000 || (x & 0x0C100000) == 0x04000000) &&
                   (x & 0x00200000)) {
            r[rn].reset(); // a store's write-back
        }
    }
    std::optional<u32> set, get;
    bool agree = true;
    for (const u32 v : loaded) {
        const std::optional<AccessorBit> a = DecodeAccessor(code, v);
        if (!a) {
            continue;
        }
        std::optional<u32>& kind = a->sets ? set : get;
        agree &= !kind || *kind == a->bit;
        kind = a->bit;
    }
    if (!agree) {
        return std::nullopt;
    }
    return set ? set : get;
}

/// The bit of the property named at word `name`: the first of its registrations, the `add rd, pc,
/// #imm` pointing at it within 64 KiB before it, that gives one; `function` its registering
/// function's first word.
std::optional<u32> NamedBit(Image& image, u32 name, u32& function) {
    CodeReader& code = image.code;
    constexpr u32 ReachWords = 0x4000;
    const VAddr at = code.Base() + name * 4;
    for (u32 i = name > ReachWords ? name - ReachWords : 0; i < name; i++) {
        const u32 x = code[i];
        if ((x & 0xFFFF0000) == 0xE28F0000 && code.Base() + i * 4 + 8 + RotImm(x & 0xfff) == at) {
            if (const std::optional<u32> bit = RegisteredBit(image, i, function)) {
                return bit;
            }
        }
    }
    return std::nullopt;
}

/// A register's or a word's value in a simulation: a number, or an address relative to the stack
/// pointer at the function's entry or to `this`.
struct Sym {
    enum Kind : u8 { None, Const, Sp, This } kind = None;
    u32 v = 0;
    bool operator==(const Sym&) const = default;
};

/// Whether the ARM instruction writes its rd: a data-processing one other than a test, or a load.
bool WritesRd(u32 x) {
    return ((x & 0x0C000000) == 0 && (x & 0x01900000) != 0x01000000) ||
           (x & 0x0C100000) == 0x04100000;
}

/// A property registration run forward from its function's entry (r0 `this`), over its registers
/// and the words it stores at stack and `this` offsets, into the functions it calls (one level:
/// the typed helpers that fill a property's record), to the call whose r1 is the record naming
/// the property: +0 its name, +4 its type, +12 its field's address.
class FieldSim {
public:
    explicit FieldSim(Image& image_) : image{image_}, code{image_.code} {}

    struct Record {
        u32 type;
        Sym field;
    };

    /// The record of the property named at `name`, inserted by the function at word `from` before
    /// the word `end`.
    std::optional<Record> Run(u32 from, u32 end, VAddr name) {
        Regs r{};
        r[0] = {Sym::This, 0};
        r[13] = {Sym::Sp, 0};
        Mem m;
        std::optional<Record> out;
        Walk(from, end, r, m, 0, name, 4000, out);
        return out;
    }

private:
    using Regs = std::array<Sym, 16>;
    using Key = std::pair<Sym::Kind, u32>;
    using Mem = std::map<Key, Sym>;

    static std::optional<Key> Addr(const Regs& r, u32 rn, u32 off) {
        if (r[rn].kind != Sym::Sp && r[rn].kind != Sym::This) {
            return std::nullopt;
        }
        return Key{r[rn].kind, r[rn].v + off};
    }
    static Sym Get(const Mem& m, std::optional<Key> a) {
        if (!a) {
            return {};
        }
        const auto it = m.find(*a);
        return it != m.end() ? it->second : Sym{};
    }
    static void Put(Mem& m, std::optional<Key> a, const Sym& v) {
        if (!a) {
            return;
        }
        if (v.kind != Sym::None) {
            m[*a] = v;
        } else {
            m.erase(*a);
        }
    }

    void Walk(u32 i, std::optional<u32> end, Regs& r, Mem& m, u32 depth, VAddr stop, u32 limit,
              std::optional<Record>& out) {
        for (u32 steps = 0; (!end || i < *end) && steps < limit && i < code.Words(); steps++) {
            const u32 x = code[i];
            const u32 rd = (x >> 12) & 15;
            const bool pop = (x & 0x0FFF8000) == 0x08BD8000;
            if (!end && (x == 0xE12FFF1E || pop)) {
                if (pop) {
                    Step(0xE0000000 | (x & 0x0FFFFFFF), i, r, m);
                }
                return;
            }
            if ((x >> 28) != 0xE) {
                // A conditional instruction: what it writes is no longer known.
                if ((x & 0x0E000090) == 0x00000090 && (x & 0x60) != 0) {
                    if ((x & 0x00100000) || ((x >> 5) & 3) == 2) {
                        r[rd] = {};
                        r[(rd + 1) & 15] = {};
                    }
                } else if (WritesRd(x)) {
                    r[rd] = {};
                }
                i++;
                continue;
            }
            if ((x & 0xFF000000) == 0xEA000000) {
                // b: over a literal pool; one back ends the run.
                const u32 t = i + 2 + static_cast<u32>(static_cast<s32>(x << 8) >> 8);
                if (t <= i) {
                    return;
                }
                i = t;
                continue;
            }
            const VAddr to = BlTarget(x, code.Base() + i * 4);
            if (to != 0 || (x & 0x0FFFFFF0) == 0x012FFF30) {
                const Sym rec = r[1];
                if (stop != 0 && rec.kind == Sym::Sp &&
                    Get(m, Key{Sym::Sp, rec.v}) == Sym{Sym::Const, stop}) {
                    const Sym type = Get(m, Key{Sym::Sp, rec.v + 4});
                    out = Record{type.kind == Sym::Const ? (type.v & 0xffff) : 0u,
                                 Get(m, Key{Sym::Sp, rec.v + 12})};
                    return;
                }
                if (depth == 0 && rec.kind == Sym::Sp &&
                    Get(m, Key{Sym::Sp, rec.v}).kind == Sym::Const) {
                    // Another property's insert: its record is the next one's to fill.
                    m.erase(m.lower_bound(Key{Sym::Sp, rec.v}),
                            m.lower_bound(Key{Sym::Sp, rec.v + 64}));
                }
                Sym r0{};
                if (to != 0 && depth < 1 && to >= code.Base() &&
                    (to - code.Base()) / 4 < code.Words()) {
                    Regs h{};
                    for (const u32 k : {0u, 1u, 2u, 3u, 13u}) {
                        h[k] = r[k];
                    }
                    Walk((to - code.Base()) / 4, std::nullopt, h, m, depth + 1, 0, 200, out);
                    r0 = h[0];
                }
                for (const u32 k : {0u, 1u, 2u, 3u, 12u, 14u}) {
                    r[k] = {};
                }
                r[0] = r0;
                i++;
                continue;
            }
            Step(x, i, r, m);
            i++;
        }
    }

    void Step(u32 x, u32 i, Regs& r, Mem& m) {
        const u32 rd = (x >> 12) & 15;
        const u32 rn = (x >> 16) & 15;
        const u32 imm = x & 0xfff;
        const bool up = (x & 0x00800000) != 0;
        const bool load = (x & 0x00100000) != 0;
        const VAddr pc = code.Base() + i * 4 + 8;
        if ((x & 0x0FE00000) == 0x02800000 || (x & 0x0FE00000) == 0x02400000) {
            // add / sub rd, rn, #imm
            const Sym v = rn == 15 ? Sym{Sym::Const, pc} : r[rn];
            const u32 k = RotImm(imm);
            r[rd] = v.kind == Sym::None
                        ? Sym{}
                        : Sym{v.kind, (x & 0x0FE00000) == 0x02800000 ? v.v + k : v.v - k};
        } else if ((x & 0x0FFF0FF0) == 0x01A00000) { // mov rd, rm
            r[rd] = r[x & 15];
        } else if ((x & 0x0FFF0000) == 0x03A00000) { // mov rd, #imm
            r[rd] = {Sym::Const, RotImm(imm)};
        } else if ((x & 0x0FFF0000) == 0x03E00000) { // mvn rd, #imm
            r[rd] = {Sym::Const, ~RotImm(imm)};
        } else if ((x & 0x0F7F0000) == 0x051F0000) { // ldr rd, [pc, #+-imm]
            const std::optional<u32> v = image.Word(up ? pc + imm : pc - imm);
            r[rd] = v ? Sym{Sym::Const, *v} : Sym{};
        } else if ((x & 0x0E000000) == 0x04000000) { // ldr / str (b) rd, [rn, #+-imm]
            const bool pre = (x & 0x01000000) != 0;
            const u32 off = up ? imm : 0u - imm;
            const std::optional<Key> a = Addr(r, rn, pre ? off : 0);
            if (load) {
                r[rd] = Get(m, a);
            } else {
                Put(m, a, r[rd]);
            }
            if ((x & 0x00200000) || !pre) {
                if (const std::optional<Key> moved = Addr(r, rn, off)) {
                    r[rn] = {moved->first, moved->second};
                }
            }
        } else if ((x & 0x0E000090) == 0x00000090 && (x & 0x60) != 0) {
            // strh / ldrh / ldrsb / ldrsh / ldrd / strd
            const u32 imm8 = ((x >> 4) & 0xF0) | (x & 0xF);
            const u32 off = up ? imm8 : 0u - imm8;
            const bool immediate = (x & 0x00400000) != 0;
            const std::optional<Key> a =
                immediate ? Addr(r, rn, (x & 0x01000000) ? off : 0) : std::nullopt;
            const auto next = [&](u32 k) {
                return a ? std::optional<Key>{Key{a->first, a->second + 4 * k}} : std::nullopt;
            };
            const u32 sh = (x >> 5) & 3;
            if (!load && sh == 2) { // ldrd
                r[rd] = Get(m, next(0));
                r[(rd + 1) & 15] = Get(m, next(1));
            } else if (!load && sh == 3) { // strd
                Put(m, next(0), r[rd]);
                Put(m, next(1), r[(rd + 1) & 15]);
            } else if (load) {
                r[rd] = {};
            } else {
                Put(m, a, r[rd]);
            }
            if ((x & 0x00200000) || !(x & 0x01000000)) {
                const std::optional<Key> moved = immediate ? Addr(r, rn, off) : std::nullopt;
                r[rn] = moved ? Sym{moved->first, moved->second} : Sym{};
            }
        } else if ((x & 0x0E000000) == 0x08000000) { // ldm / stm
            const Sym b = r[rn];
            const u32 n = static_cast<u32>(std::popcount(x & 0xffff));
            if (b.kind == Sym::Sp || b.kind == Sym::This) {
                const bool pre = (x & 0x01000000) != 0;
                u32 at = up ? b.v + (pre ? 4 : 0) : b.v - 4 * n + (pre ? 0 : 4);
                for (u32 k = 0; k < 16; k++) {
                    if (!(x >> k & 1)) {
                        continue;
                    }
                    if (load) {
                        if (k != 15) {
                            r[k] = Get(m, Key{b.kind, at});
                        }
                    } else {
                        Put(m, Key{b.kind, at}, r[k]);
                    }
                    at += 4;
                }
                if (x & 0x00200000) {
                    r[rn] = {b.kind, up ? b.v + 4 * n : b.v - 4 * n};
                }
            } else if (load) {
                for (u32 k = 0; k < 16; k++) {
                    if (x >> k & 1) {
                        r[k] = {};
                    }
                }
            }
        } else if (WritesRd(x)) {
            r[rd] = {};
        }
    }

    Image& image;
    CodeReader& code;
};

/// The first word of the function holding the word `at` (its push {..., lr}), at most `reach`
/// words before it, or nothing.
std::optional<u32> FunctionOf(CodeReader& code, u32 at, u32 reach) {
    u32 f = at;
    while (f > 0 && at - f < reach && (code[f] & 0xFFFF4000) != 0xE92D4000) {
        f--;
    }
    if ((code[f] & 0xFFFF4000) != 0xE92D4000) {
        return std::nullopt;
    }
    return f;
}

/// A property's field as its registration names it: its MT Framework type, its offset in the
/// registering object, and the registering function's first word.
struct FieldRecord {
    u32 type;
    u32 offset;
    u32 function;
};

/// The field of the property named at word `name`: the first of its registrations (an `add rd,
/// pc, #imm` pointing at it within 64 KiB before it) whose record names a field of `this`.
std::optional<FieldRecord> RegisteredField(Image& image, u32 name) {
    CodeReader& code = image.code;
    constexpr u32 ReachWords = 0x4000;
    const VAddr at = code.Base() + name * 4;
    FieldSim sim{image};
    for (u32 i = name > ReachWords ? name - ReachWords : 0; i < name; i++) {
        const u32 x = code[i];
        if ((x & 0xFFFF0000) != 0xE28F0000 || code.Base() + i * 4 + 8 + RotImm(x & 0xfff) != at) {
            continue;
        }
        const std::optional<u32> f = FunctionOf(code, i, 0x2000);
        if (!f) {
            continue;
        }
        const auto record = sim.Run(*f, std::min(code.Words(), i + 256), at);
        if (record && record->field.kind == Sym::This) {
            return FieldRecord{record->type, record->field.v, *f};
        }
    }
    return std::nullopt;
}

/// Calls `visit(address, word)` for each word of the read-only data and the data that is an
/// address in the code (a vtable's entry, say).
template <typename F>
void EachDataWord(Image& image, F&& visit) {
    const VAddr code_begin = image.code.Base();
    const VAddr code_end = code_begin + image.code.Words() * 4;
    for (CodeReader* r : {&image.ro, &image.data}) {
        for (u32 i = 0; i < r->Words(); i++) {
            const u32 w = (*r)[i];
            if (w >= code_begin && w < code_end) {
                visit(r->Base() + i * 4, w);
            }
        }
    }
}

/// The globals a constructor stores its object's address in: the function holding the word `at`
/// run forward from its entry (r0 `this`, which the functions it calls hand back in r0, as
/// constructors and memcpy do), each `str rT, [rG, #imm]` of `this` into a literal's address plus
/// `imm` at or past `data_base`.
std::vector<VAddr> ConstructorGlobals(Image& image, u32 at, VAddr data_base) {
    CodeReader& code = image.code;
    std::vector<VAddr> globals;
    const std::optional<u32> f = FunctionOf(code, at, 0x800);
    if (!f) {
        return globals;
    }
    std::array<Sym, 16> r{};
    r[0] = {Sym::This, 0};
    for (u32 i = *f + 1, steps = 0; i < code.Words() && steps < 1024; steps++) {
        const u32 x = code[i];
        const u32 rd = (x >> 12) & 15;
        const u32 rn = (x >> 16) & 15;
        const VAddr pc = code.Base() + i * 4 + 8;
        if ((x >> 28) == 0xE && ((x & 0x0FFF8000) == 0x08BD8000 || x == 0xE12FFF1E)) {
            break;
        }
        if ((x & 0xFE000000) == 0xFA000000) { // blx #imm
            for (const u32 k : {1u, 2u, 3u, 12u, 14u}) {
                r[k] = {};
            }
        } else if ((x >> 28) != 0xE) {
            if (WritesRd(x)) {
                r[rd] = {};
            }
        } else if ((x & 0xFF000000) == 0xEA000000) {
            const u32 t = i + 2 + static_cast<u32>(static_cast<s32>(x << 8) >> 8);
            if (t <= i) {
                break;
            }
            i = t;
            continue;
        } else if (BlTarget(x, pc - 8) != 0 || (x & 0x0FFFFFF0) == 0x012FFF30) {
            for (const u32 k : {1u, 2u, 3u, 12u, 14u}) {
                r[k] = {};
            }
        } else if ((x & 0x0F7F0000) == 0x051F0000) {
            const u32 imm = x & 0xfff;
            const std::optional<u32> v = image.Word((x & 0x00800000) ? pc + imm : pc - imm);
            r[rd] = v ? Sym{Sym::Const, *v} : Sym{};
        } else if ((x & 0x0FE00000) == 0x02800000 || (x & 0x0FE00000) == 0x02400000) {
            const Sym v = r[rn];
            const u32 k = RotImm(x & 0xfff);
            r[rd] = v.kind == Sym::None || rn == 15
                        ? Sym{}
                        : Sym{v.kind, (x & 0x0FE00000) == 0x02800000 ? v.v + k : v.v - k};
        } else if ((x & 0x0FFF0FF0) == 0x01A00000) {
            r[rd] = r[x & 15];
        } else if ((x & 0x0FF00000) == 0x05800000) { // str rd, [rn, #+imm]
            if (r[rd] == Sym{Sym::This, 0} && r[rn].kind == Sym::Const &&
                r[rn].v + (x & 0xfff) >= data_base) {
                globals.push_back(r[rn].v + (x & 0xfff));
            }
        } else if ((x & 0x0E000000) == 0x04000000 && (x & 0x00200000 || !(x & 0x01000000))) {
            // A load or store with write-back: the base moves.
            const u32 imm = x & 0xfff;
            const Sym b = r[rn];
            if (x & 0x00100000) {
                r[rd] = {};
            }
            r[rn] =
                b.kind == Sym::None ? Sym{} : Sym{b.kind, (x & 0x00800000) ? b.v + imm : b.v - imm};
        } else if ((x & 0x0E100000) == 0x08100000) { // ldm
            for (u32 k = 0; k < 16; k++) {
                if (x >> k & 1) {
                    r[k] = {};
                }
            }
        } else if (WritesRd(x)) {
            r[rd] = {};
        }
        i++;
    }
    return globals;
}

/// A literal a few words before the word `at` loads into `reg` (ldr reg, [pc, #+-imm]), with no
/// call between, or nothing.
std::optional<u32> LiteralBefore(Image& image, u32 at, u32 reg, u32 reach) {
    CodeReader& code = image.code;
    for (u32 i = at; i > 0 && at - i < reach; i--) {
        const u32 x = code[i - 1];
        if (BlTarget(x, code.Base() + (i - 1) * 4) != 0) {
            return std::nullopt;
        }
        if ((x & 0xFF7FF000) == (0xE51F0000 | reg << 12)) {
            const VAddr pc = code.Base() + (i - 1) * 4 + 8;
            const u32 imm = x & 0xfff;
            return image.Word((x & 0x00800000) ? pc + imm : pc - imm);
        }
    }
    return std::nullopt;
}

/// What the value and filter searches need from the code, gathered in the main scan's pass over
/// it: the vtables stored (ldr rV, =vtable; within four words str rV, [rT]: the vtable, the load's
/// word), the calls a few words after an `add r1, pc, #imm` (a name in r1, as the runtime type's
/// constructor takes: the call's word, its target), and the functions returning a literal (ldr r0,
/// =v; bx lr: v, the function; getDTI among them), by v.
struct CodeFacts {
    std::vector<std::pair<u32, u32>> vtable_loads;
    std::vector<std::pair<u32, VAddr>> named_calls;
    std::vector<std::pair<u32, VAddr>> returning;

    void See(CodeReader& code, u32 i, u32 x) {
        if ((x & 0xFFFFF000) == 0xE28F1000) {
            last_name = i + 1;
        } else if (last_name != 0 && i - (last_name - 1) <= 8) {
            if (const VAddr to = BlTarget(x, code.Base() + i * 4)) {
                named_calls.emplace_back(i, to);
                last_name = 0;
            }
        }
        if ((x & 0xFF7F0000) != 0xE51F0000 || i + 4 >= code.Words()) { // ldr rd, [pc, #+-imm]
            return;
        }
        // The literal read only for the two shapes wanted (the most of these loads are neither).
        const u32 rd = (x >> 12) & 15;
        bool returns = rd == 0 && (x & 0x00800000) && code[i + 1] == 0xE12FFF1E;
        bool stored = false;
        for (u32 k = i + 1; !returns && !stored && k <= i + 4; k++) {
            // str rV, [rT] or str rV, [rT], #imm
            const u32 y = code[k];
            stored = ((y & 0x0FF0F000) == (0x05800000 | rd << 12) && (y & 0xfff) == 0) ||
                     (y & 0x0FF0F000) == (0x04800000 | rd << 12);
        }
        if (!returns && !stored) {
            return;
        }
        const u32 imm = x & 0xfff;
        const VAddr pc = code.Base() + i * 4 + 8;
        const VAddr a = (x & 0x00800000) ? pc + imm : pc - imm;
        if (a % 4 != 0 || a < code.Base() || (a - code.Base()) / 4 >= code.Words()) {
            return;
        }
        const u32 v = code[(a - code.Base()) / 4];
        if (returns) {
            returning.emplace_back(v, code.Base() + i * 4);
        } else {
            vtable_loads.emplace_back(v, i);
        }
    }

private:
    u32 last_name = 0; ///< the last `add r1, pc, #imm`'s word + 1, 0 when a call followed it
};

/// The value settings' search before the pass over the code: each property's registered field;
/// a field registered with the render config's bits (`bit_functions`) is the config object's
/// (`config_global`), any other the object of a class whose createProperty (the vtable's fifth
/// entry) its registering function is: those vtables.
struct ValueSearch {
    std::array<std::optional<FieldRecord>, EngineValueCount> records{};
    std::array<RenderConfig::Field, EngineValueCount> fields{};
    std::vector<VAddr> vtables;
    std::vector<std::size_t> vtable_value;
};

ValueSearch PrepareValues(Image& image, std::span<const std::pair<std::size_t, u32>> named,
                          std::span<const u32> bit_functions, VAddr config_global, u64 program_id) {
    CodeReader& code = image.code;
    ValueSearch s;
    for (const auto& [value, word] : named) {
        if (s.records[value]) {
            continue;
        }
        const std::optional<FieldRecord> record = RegisteredField(image, word);
        if (!record) {
            continue;
        }
        if (record->type != engine_values[value].type) {
            LOG_WARNING(Loader, "title {:016X}: the engine's {} has type {}, not {}: left out",
                        program_id, engine_values[value].property, record->type,
                        engine_values[value].type);
            continue;
        }
        s.records[value] = record;
        s.fields[value].offset = record->offset;
        if (config_global != 0 && std::find(bit_functions.begin(), bit_functions.end(),
                                            record->function) != bit_functions.end()) {
            s.fields[value].globals.push_back(config_global);
        }
    }
    EachDataWord(image, [&](VAddr a, u32 w) {
        for (std::size_t v = 0; v < EngineValueCount; v++) {
            if (s.records[v] && s.fields[v].globals.empty() &&
                w == code.Base() + s.records[v]->function * 4) {
                s.vtables.push_back(a - 16);
                s.vtable_value.push_back(v);
            }
        }
    });
    return s;
}

/// The globals the constructors (the functions loading a class's vtable) store their objects
/// in, and the search's log line.
std::array<RenderConfig::Field, EngineValueCount> FinishValues(Image& image, ValueSearch& s,
                                                               const CodeFacts& facts,
                                                               u64 program_id) {
    for (const auto& [vtable, word] : facts.vtable_loads) {
        for (std::size_t k = 0; k < s.vtables.size(); k++) {
            if (s.vtables[k] != vtable) {
                continue;
            }
            auto& globals = s.fields[s.vtable_value[k]].globals;
            for (const VAddr g : ConstructorGlobals(image, word, image.data.Base())) {
                if (std::find(globals.begin(), globals.end(), g) == globals.end()) {
                    globals.push_back(g);
                }
            }
        }
    }
    std::string found;
    for (std::size_t v = 0; v < EngineValueCount; v++) {
        found += fmt::format(" {}", engine_values[v].property);
        if (!s.records[v]) {
            found += " none;";
            continue;
        }
        found += fmt::format(" +{:#x} of", s.fields[v].offset);
        for (const VAddr g : s.fields[v].globals) {
            found += fmt::format(" [{:#010x}]", g);
        }
        found += s.fields[v].globals.empty() ? " no object;" : ";";
    }
    LOG_INFO(Loader, "title {:016X}: engine values:{}", program_id, found);
    return s.fields;
}

/// The filters' search before the pass over the code: each filter class's runtime type (MtDTI),
/// the one its name's registration constructs (r0; r2 the parent's), and the type's constructor.
struct FilterSearch {
    std::array<VAddr, EngineFilterCount> own{};
    VAddr ctor = 0;
};

FilterSearch PrepareFilters(Image& image, std::span<const std::pair<std::size_t, u32>> named) {
    CodeReader& code = image.code;
    FilterSearch s;
    std::map<VAddr, u32> ctors;
    for (const auto& [filter, word] : named) {
        if (s.own[filter] != 0) {
            continue;
        }
        const VAddr at = code.Base() + word * 4;
        for (u32 i = word > 0x400 ? word - 0x400 : 0; i < word && s.own[filter] == 0; i++) {
            const u32 x = code[i];
            if ((x & 0xFFFFF000) != 0xE28F1000 ||
                code.Base() + i * 4 + 8 + RotImm(x & 0xfff) != at) {
                continue;
            }
            const std::optional<u32> dti = LiteralBefore(image, i, 0, 12);
            for (u32 k = i + 1; dti && k < std::min(code.Words(), i + 12); k++) {
                if (const VAddr to = BlTarget(code[k], code.Base() + k * 4)) {
                    s.own[filter] = *dti;
                    ctors[to]++;
                    break;
                }
            }
        }
    }
    if (!ctors.empty()) {
        s.ctor = std::max_element(ctors.begin(), ctors.end(), [](const auto& a, const auto& b) {
                     return a.second < b.second;
                 })->first;
    }
    return s;
}

/// Each filter's render functions with their first words (RenderConfig::filters): the classes
/// derived from its class are the types whose parent it is, transitively; a class's vtable is
/// the one whose sixth entry returns its type (getDTI); the render is the first entry past
/// MtObject's six that every filter class has its own of. A render a class outside the family
/// shares (a base's) is left out.
std::array<std::vector<RenderConfig::Word>, EngineFilterCount> FinishFilters(Image& image,
                                                                             const FilterSearch& s,
                                                                             const CodeFacts& facts,
                                                                             u64 program_id) {
    CodeReader& code = image.code;
    std::array<std::vector<RenderConfig::Word>, EngineFilterCount> renders{};
    if (s.ctor == 0) {
        return renders;
    }
    std::multimap<VAddr, VAddr> children;
    for (const auto& [call, to] : facts.named_calls) {
        if (to != s.ctor) {
            continue;
        }
        const std::optional<u32> dti = LiteralBefore(image, call, 0, 16);
        const std::optional<u32> parent = LiteralBefore(image, call, 2, 16);
        if (dti && parent) {
            children.emplace(*parent, *dti);
        }
    }
    const auto getters_of = [&](VAddr dti) {
        return std::equal_range(facts.returning.begin(), facts.returning.end(),
                                std::pair<u32, VAddr>{dti, 0},
                                [](const auto& a, const auto& b) { return a.first < b.first; });
    };
    std::array<std::vector<VAddr>, EngineFilterCount> family{};
    std::map<VAddr, std::vector<std::size_t>> getter_of; // getDTI -> the filters it belongs to
    for (std::size_t f = 0; f < EngineFilterCount; f++) {
        if (s.own[f] == 0) {
            continue;
        }
        family[f].push_back(s.own[f]);
        for (std::size_t k = 0; k < family[f].size() && family[f].size() < 64; k++) {
            const auto [lo, hi] = children.equal_range(family[f][k]);
            for (auto it = lo; it != hi; ++it) {
                if (std::find(family[f].begin(), family[f].end(), it->second) == family[f].end()) {
                    family[f].push_back(it->second);
                }
            }
        }
        for (const VAddr dti : family[f]) {
            const auto [lo, hi] = getters_of(dti);
            for (auto it = lo; it != hi; ++it) {
                getter_of[it->second].push_back(f);
            }
        }
    }
    struct Vtable {
        std::size_t filter;
        bool own; ///< the filter's own class's, not a derived one's
        VAddr at;
    };
    std::vector<Vtable> vtables;
    EachDataWord(image, [&](VAddr a, u32 w) {
        const auto it = getter_of.find(w);
        if (it == getter_of.end()) {
            return;
        }
        for (const std::size_t f : it->second) {
            const auto [lo, hi] = getters_of(s.own[f]);
            const bool is_own =
                std::any_of(lo, hi, [&](const std::pair<u32, VAddr>& g) { return g.second == w; });
            vtables.push_back({f, is_own, a - 20});
        }
    });
    std::vector<VAddr> owns;
    for (const Vtable& v : vtables) {
        if (v.own && std::none_of(owns.begin(), owns.end(), [&](VAddr o) {
                return image.Word(o + 20) == image.Word(v.at + 20);
            })) {
            owns.push_back(v.at);
        }
    }
    const auto in_code = [&](u32 w) {
        return w % 4 == 0 && w >= code.Base() && (w - code.Base()) / 4 < code.Words();
    };
    std::optional<u32> entry;
    for (u32 e = 6; owns.size() >= 3 && e < 24 && !entry; e++) {
        std::vector<u32> fns;
        for (const VAddr o : owns) {
            const std::optional<u32> w = image.Word(o + 4 * e);
            if (!w || !in_code(*w) || std::find(fns.begin(), fns.end(), *w) != fns.end()) {
                break;
            }
            fns.push_back(*w);
        }
        if (fns.size() == owns.size()) {
            entry = e;
        }
    }
    if (!entry) {
        LOG_WARNING(Loader, "title {:016X}: no filter render entry ({} filter classes' vtables)",
                    program_id, owns.size());
        return renders;
    }
    std::map<u32, std::vector<VAddr>> in_family; // function -> the vtables holding it
    for (const Vtable& v : vtables) {
        const std::optional<u32> fn = image.Word(v.at + 4 * *entry);
        if (!fn || !in_code(*fn)) {
            continue;
        }
        auto& list = renders[v.filter];
        if (std::none_of(list.begin(), list.end(),
                         [&](const RenderConfig::Word& w) { return w.addr == *fn; })) {
            list.push_back({*fn, code[(*fn - code.Base()) / 4]});
        }
        auto& holders = in_family[*fn];
        if (std::find(holders.begin(), holders.end(), v.at) == holders.end()) {
            holders.push_back(v.at);
        }
    }
    std::map<u32, u32> anywhere;
    EachDataWord(image, [&](VAddr, u32 w) {
        if (in_family.contains(w)) {
            anywhere[w]++;
        }
    });
    for (auto& list : renders) {
        std::erase_if(list, [&](const RenderConfig::Word& w) {
            return w.value == 0xE12FFF1E || anywhere[w.addr] != in_family[w.addr].size();
        });
    }
    std::string found;
    for (std::size_t f = 0; f < EngineFilterCount; f++) {
        if (s.own[f] == 0) {
            continue;
        }
        found += fmt::format(" {} ({} classes):", engine_filters[f].class_name, family[f].size());
        for (const RenderConfig::Word& w : renders[f]) {
            found += fmt::format(" {:#010x}", w.addr);
        }
        found += ";";
    }
    LOG_INFO(Loader, "title {:016X}: filter renders (vtable entry {}):{}", program_id, *entry,
             found);
    return renders;
}

} // namespace

namespace {

RenderConfig FindRenderConfigIn(CodeReader& code, CodeReader& ro, CodeReader& data,
                                u64 program_id) {
    RenderConfig config;
    const auto started = std::chrono::steady_clock::now();
    const auto ms = [](auto from, auto to) {
        return std::chrono::duration_cast<std::chrono::milliseconds>(to - from).count();
    };
    // MT Framework's build stamp first: the code is searched only in a title that has one.
    const std::string stamp = BuildStamp(ro);
    const auto stamped = std::chrono::steady_clock::now();
    if (stamp.empty()) {
        LOG_INFO(Loader, "title {:016X}: no MT Framework build stamp ({} ms)", program_id,
                 ms(started, stamped));
        return config;
    }
    const VAddr base = code.Base();
    // One pass for the constructor and the config word's readers. The constructor: push {r0-r3};
    // push {r4-r11, lr}; [vpush {d8...}]; [sub sp, sp, #n]; then a stack argument loaded (ldr rN,
    // [sp, #S]) and its high bits masked (bic rD, rN, #M).
    struct Ctor {
        VAddr at;
        u32 slot;
        u32 mask;
    };
    std::vector<Ctor> ctors;
    // The candidate readers by the word's offset: (offset, bit, the test's word index).
    struct Read {
        u32 offset;
        u32 bit;
        u32 at;
        u32 global; ///< the pointer it loads the object from (ldr rG, =global; ldr rT, [rG]), or 0
    };
    // The object pointer a reader's base comes from, a few words before its add (0: none seen).
    const auto global_of = [&](u32 add, u32 rt) -> u32 {
        for (u32 i = add; i + 6 > add && i > 0; i--) {
            const u32 y = code[i - 1];
            if ((y & 0xFFF0FFFF) != (0xE5900000 | rt << 12)) {
                continue;
            }
            const u32 rg = (y >> 16) & 15;
            for (u32 k = i - 1; k + 8 > i - 1 && k > 0; k--) {
                const u32 z = code[k - 1];
                if ((z & 0xFF7FF000) != (0xE51F0000 | rg << 12)) {
                    continue;
                }
                const u32 imm = z & 0xfff;
                const VAddr lit = base + (k - 1) * 4 + 8;
                const VAddr a = (z & 0x00800000) ? lit + imm : lit - imm;
                return a >= base && a < base + code.Words() * 4 && a % 4 == 0 ? code[(a - base) / 4]
                                                                              : 0;
            }
            return 0;
        }
        return 0;
    };
    std::vector<Read> reads;
    // The settings' property names (and the filters' class names): their first words, and where
    // the code has them.
    enum class Kind : u8 { Bit, Value, Filter };
    struct Name {
        Kind kind;
        std::size_t setting;
        std::string_view name;
        u32 head;
    };
    std::vector<Name> names;
    std::bitset<256> name_starts;
    const auto add_name = [&](Kind kind, std::size_t s, std::string_view name) {
        DEBUG_ASSERT(name.size() >= 4);
        u32 head = 0;
        for (u32 k = 0; k < 4; k++) {
            head |= static_cast<u32>(static_cast<u8>(name[k])) << (k * 8);
        }
        names.push_back({kind, s, name, head});
        name_starts.set(head & 0xff);
    };
    for (std::size_t s = 0; s < engine_settings.size(); s++) {
        for (const char* property : engine_settings[s].properties) {
            if (property != nullptr) {
                add_name(Kind::Bit, s, property);
            }
        }
    }
    for (std::size_t s = 0; s < engine_values.size(); s++) {
        add_name(Kind::Value, s, engine_values[s].property);
    }
    for (std::size_t s = 0; s < engine_filters.size(); s++) {
        add_name(Kind::Filter, s, engine_filters[s].class_name);
    }
    std::vector<std::pair<std::size_t, u32>> named; // (names' index, word)
    CodeFacts facts;
    for (u32 f = 0; f + 8 <= code.Words(); f++) {
        const u32 w0 = code[f];
        facts.See(code, f, w0);
        for (std::size_t n = 0; name_starts.test(w0 & 0xff) && n < names.size(); n++) {
            if (w0 == names[n].head && NameAt(code, f, names[n].name)) {
                named.emplace_back(n, f);
            }
        }
        // A reader: add rB, rT, #0x6000 or #0x6800; [add rB, rB, #imm;] ldr rV, [rB, #imm]; then
        // within two words a tst or an and of rV with one bit.
        if ((w0 & 0xFFF00000) == 0xE2800000 &&
            (RotImm(w0 & 0xfff) == 0x6000 || RotImm(w0 & 0xfff) == 0x6800)) {
            const u32 rb = (w0 >> 12) & 15;
            u32 offset = RotImm(w0 & 0xfff);
            u32 j = f + 1;
            u32 x = code[j];
            if ((x & 0xFFF00000) == 0xE2800000 && ((x >> 16) & 15) == rb &&
                ((x >> 12) & 15) == rb) {
                offset += RotImm(x & 0xfff);
                x = code[++j];
            }
            if ((x & 0xFFF00000) == 0xE5900000 && ((x >> 16) & 15) == rb) {
                offset += x & 0xfff;
                const u32 rv = (x >> 12) & 15;
                for (u32 k = j + 1; k <= j + 2; k++) {
                    const u32 t = code[k];
                    if (((t & 0x0FF0F000) == 0x03100000 || (t & 0x0FE00000) == 0x02000000) &&
                        ((t >> 16) & 15) == rv) {
                        if (std::popcount(RotImm(t & 0xfff)) == 1) {
                            reads.push_back(
                                {offset, RotImm(t & 0xfff), k, global_of(f, (w0 >> 16) & 15)});
                        }
                        break;
                    }
                }
            }
        }
        if (w0 == 0xE92D000F && code[f + 1] == 0xE92D4FF0) {
            u32 frame = 16 + 36;
            u32 j = f + 2;
            if ((code[j] & 0xFFFFFF00) == 0xED2D8B00) {
                frame += (code[j] & 0xff) * 4;
                j++;
            }
            if ((code[j] & 0xFFFFF000) == 0xE24DD000) {
                frame += RotImm(code[j] & 0xfff);
                j++;
            }
            std::array<s32, 16> loaded;
            loaded.fill(-1);
            for (u32 i = j; i < std::min(code.Words(), j + 256); i++) {
                const u32 x = code[i];
                if ((x & 0xFFFF0000) == 0xE59D0000) {
                    loaded[(x >> 12) & 15] = static_cast<s32>(x & 0xfff);
                    continue;
                }
                const u32 mask = RotImm(x & 0xfff);
                if ((x & 0xFFF00000) == 0xE3C00000 && (mask == 0xFF000000 || mask == 0xF8000000)) {
                    const s32 at = loaded[(x >> 16) & 15];
                    if (at < 0) {
                        continue;
                    }
                    // The argument's offset past the spilled r0-r3 and the frame below them.
                    const s32 off = at - static_cast<s32>(frame - 16) - 16;
                    if (off >= 0 && off % 4 == 0) {
                        ctors.push_back({base + f * 4, static_cast<u32>(off / 4), mask});
                    }
                    break;
                }
                if ((x & 0x0FFF8000) == 0x08BD8000) { // pop {..., pc}
                    break;
                }
            }
            continue;
        }
    }
    // The constructors' calls, and those of wrappers that pass their stack arguments on as they
    // are (push {lr}; sub sp, sp, #n; ... vstmia sp, {...}; bl): a pass for each.
    const auto calls_to = [&](std::span<const VAddr> targets) {
        std::vector<std::pair<u32, u32>> calls; // word, target's index
        for (u32 i = 0; !targets.empty() && i < code.Words(); i++) {
            const VAddr to = BlTarget(code[i], code.Base() + i * 4);
            if (to == 0) {
                continue;
            }
            for (u32 t = 0; t < targets.size(); t++) {
                if (targets[t] == to) {
                    calls.emplace_back(i, t);
                }
            }
        }
        return calls;
    };
    std::vector<VAddr> ctor_at;
    for (const Ctor& c : ctors) {
        ctor_at.push_back(c.at);
    }
    const auto scanned = std::chrono::steady_clock::now();
    std::vector<std::pair<u32, u32>> calls = calls_to(ctor_at);
    std::vector<VAddr> wrapper_at;
    std::vector<u32> wrapper_ctor;
    for (const auto& [c, t] : calls) {
        u32 f = c;
        while (f + 16 > c && f > 0 && code[f] != 0xE52DE004) {
            f--;
        }
        if (code[f] != 0xE52DE004 || (code[f + 1] & 0xFFFFF000) != 0xE24DD000) {
            continue;
        }
        for (u32 i = f + 2; i < c; i++) {
            if ((code[i] & 0xFFFF0F00) == 0xEC8D0A00) {
                wrapper_at.push_back(base + f * 4);
                wrapper_ctor.push_back(t);
                break;
            }
        }
    }
    for (auto& [c, t] : calls_to(wrapper_at)) {
        calls.emplace_back(c, wrapper_ctor[t]);
    }
    const auto called = std::chrono::steady_clock::now();
    for (const auto& [c, t] : calls) {
        const Held lit = FsaaSlotLiteral(code, c, ctors[t].slot);
        if (lit.kind != Held::Literal || (lit.v & ctors[t].mask) != 0) {
            continue;
        }
        if (std::none_of(config.defaults.begin(), config.defaults.end(),
                         [&](const RenderConfig::Word& w) { return w.addr == lit.a; })) {
            config.defaults.push_back({lit.a, lit.v});
        }
    }
    std::sort(
        config.defaults.begin(), config.defaults.end(),
        [](const RenderConfig::Word& a, const RenderConfig::Word& b) { return a.addr < b.addr; });
    config.constructors = static_cast<u32>(ctors.size());
    // The config word: the offset read for the most different bits, at least MinWordBits. With
    // fewer it is some other word, and the defaults are enough.
    constexpr u32 MinWordBits = 8;
    if (!ctors.empty()) {
        std::map<u32, u32> bits_of;
        for (const Read& r : reads) {
            bits_of[r.offset] |= r.bit;
        }
        u32 most = 0;
        for (const auto& [offset, bits] : bits_of) {
            if (std::popcount(bits) > most) {
                most = static_cast<u32>(std::popcount(bits));
                config.word_offset = offset;
            }
        }
        if (most < MinWordBits) {
            config.word_offset = 0;
        }
        std::map<u32, u32> globals;
        for (const Read& r : reads) {
            if (config.word_offset != 0 && r.offset == config.word_offset) {
                config.readers.push_back({base + r.at * 4, code[r.at]});
            }
            if (r.global != 0) {
                globals[r.global]++;
            }
        }
        u32 votes = 0;
        for (const auto& [global, n] : globals) {
            if (n > votes) {
                votes = n;
                config.global = global;
            }
        }
    }
    // Each setting's bit: its first property name whose registration gives one, else its fixed bit;
    // a bit two settings got goes to the first, a resolved one before a fixed one.
    std::string how;
    std::vector<u32> bit_functions;
    auto resolved = std::chrono::steady_clock::now();
    auto prepared = resolved;
    if (!ctors.empty()) {
        Image image{code, ro, data};
        std::array<const char*, EngineSettingCount> by{};
        for (std::size_t n = 0; n < names.size(); n++) {
            const std::size_t s = names[n].setting;
            for (const auto& [index, word] : named) {
                if (index != n || names[n].kind != Kind::Bit || config.bits[s] >= 0) {
                    continue;
                }
                u32 function = 0;
                if (const std::optional<u32> bit = NamedBit(image, word, function)) {
                    config.bits[s] = static_cast<s8>(*bit);
                    by[s] = names[n].name.data();
                    bit_functions.push_back(function);
                }
            }
        }
        u32 taken = 0;
        for (const bool resolved : {true, false}) {
            for (std::size_t s = 0; s < engine_settings.size(); s++) {
                if (resolved != (config.bits[s] >= 0)) {
                    continue;
                }
                s8& bit = config.bits[s];
                if (!resolved) {
                    bit = engine_settings[s].fixed_bit;
                }
                if (bit < 0) {
                    continue;
                }
                if ((taken >> bit) & 1) {
                    LOG_WARNING(Loader,
                                "title {:016X}: the engine setting {} has bit {} too: left out",
                                program_id, engine_settings[s].name, bit);
                    bit = -1;
                    by[s] = nullptr;
                    continue;
                }
                taken |= 1u << bit;
            }
        }
        for (std::size_t s = 0; s < engine_settings.size(); s++) {
            how += fmt::format(" {} {}{};", engine_settings[s].name,
                               config.bits[s] >= 0 ? fmt::format("bit {}", config.bits[s])
                                                   : std::string{"none"},
                               config.bits[s] < 0 ? ""
                               : by[s] != nullptr ? fmt::format(" ({})", by[s])
                                                  : " (fixed)");
        }
        std::vector<std::pair<std::size_t, u32>> value_names, filter_names;
        for (const auto& [index, word] : named) {
            if (names[index].kind == Kind::Value) {
                value_names.emplace_back(names[index].setting, word);
            } else if (names[index].kind == Kind::Filter) {
                filter_names.emplace_back(names[index].setting, word);
            }
        }
        resolved = std::chrono::steady_clock::now();
        ValueSearch values =
            PrepareValues(image, value_names, bit_functions, config.global, program_id);
        const FilterSearch filters = PrepareFilters(image, filter_names);
        prepared = std::chrono::steady_clock::now();
        std::sort(facts.returning.begin(), facts.returning.end());
        config.fields = FinishValues(image, values, facts, program_id);
        config.filters = FinishFilters(image, filters, facts, program_id);
    }
    const auto done = std::chrono::steady_clock::now();
    std::string found;
    for (const auto& w : config.defaults) {
        found += fmt::format(" default {:#010x} = {:#010x};", w.addr, w.value);
    }
    found += fmt::format(" the word +{:#x}, {} readers, the object at [{:#010x}];",
                         config.word_offset, config.readers.size(), config.global);
    if (ctors.empty()) {
        LOG_WARNING(Loader,
                    "title {:016X}: an MT Framework build ({}) with no render config this search "
                    "knows: its engine settings are left as the game has them",
                    program_id, stamp);
    }
    LOG_INFO(Loader,
             "title {:016X}: {}: {} render config constructors ({} ms: the stamp {}, scan {}, "
             "calls {}, literals and bits {}, values and filters {} + {})",
             program_id, stamp, ctors.size(), ms(started, done), ms(started, stamped),
             ms(stamped, scanned), ms(scanned, called), ms(called, resolved),
             ms(resolved, prepared), ms(prepared, done));
    if (!found.empty()) {
        LOG_INFO(Loader, "title {:016X}:{}", program_id, found);
    }
    if (!how.empty()) {
        LOG_INFO(Loader, "title {:016X}: engine settings:{}", program_id, how);
    }
    return config;
}

} // namespace

RenderConfig FindRenderConfig(Kernel::Process& process) {
    if (process.codeset == nullptr) {
        return {};
    }
    const auto& text = process.codeset->CodeSegment();
    const auto& ro_segment = process.codeset->RODataSegment();
    const auto& data_segment = process.codeset->DataSegment();
    CodeReader code{process, text.addr, static_cast<u32>(text.size)};
    CodeReader ro{process, ro_segment.addr, static_cast<u32>(ro_segment.size)};
    CodeReader data{process, data_segment.addr, static_cast<u32>(data_segment.size)};
    return FindRenderConfigIn(code, ro, data, process.codeset->program_id);
}

RenderConfig FindRenderConfig(u64 program_id, VAddr text_addr, std::span<const u8> text,
                              VAddr ro_addr, std::span<const u8> ro, VAddr data_addr,
                              std::span<const u8> data) {
    CodeReader code_reader{text_addr, text};
    CodeReader ro_reader{ro_addr, ro};
    CodeReader data_reader{data_addr, data};
    return FindRenderConfigIn(code_reader, ro_reader, data_reader, program_id);
}

namespace {

/// FindRenderConfig's version: a title it searched before a change of what it finds is searched
/// again (its record keeps the player's choices).
constexpr unsigned FinderVersion = 5;

std::mutex engine_mutex;
bool engine_read = false;
std::map<u64, EngineChoices> engine_titles;

std::string EnginePath() {
    return FileUtil::GetUserPath(FileUtil::UserPath::UserDir) + "engine_settings.txt";
}

void ReadEngineLocked() {
    if (std::exchange(engine_read, true)) {
        return;
    }
    FILE* f = std::fopen(EnginePath().c_str(), "r");
    if (f == nullptr) {
        return;
    }
    char line[256];
    while (std::fgets(line, sizeof(line), f) != nullptr) {
        unsigned long long id = 0;
        unsigned finder = 0, defaults = 0, on = 0, off = 0, found = 0;
        char bits[96] = {};
        // A record of an older search has other bits or none; it is searched again.
        const int fields =
            line[0] == '#'
                ? 0
                : std::sscanf(line, "%llx finder %u found %u defaults %x on %x off %x bits %95s",
                              &id, &finder, &found, &defaults, &on, &off, bits);
        if (fields < 6) {
            continue;
        }
        EngineChoices& c = engine_titles[id];
        c = {finder == FinderVersion, found != 0, defaults, NoEngineBits, on, off};
        std::size_t s = 0;
        for (const char* at = bits; fields == 7 && *at != 0 && s < EngineSettingCount; s++) {
            const long bit = *at == '-' ? -1 : std::strtol(at, nullptr, 10);
            c.bits[s] = static_cast<s8>(bit >= 0 && bit < 32 ? bit : -1);
            at = std::strchr(at, ',');
            at = at != nullptr ? at + 1 : "";
        }
        if (s != EngineSettingCount) {
            c.scanned = false;
            c.bits = NoEngineBits;
        }
        // The value settings and filters the title has, and the player's choices of them.
        const auto field = [&](const char* key) -> const char* {
            const char* at = std::strstr(line, key);
            return at != nullptr ? at + std::strlen(key) : nullptr;
        };
        if (const char* at = field(" values ")) {
            c.values = static_cast<u32>(std::strtoul(at, nullptr, 16));
        }
        if (const char* at = field(" filters ")) {
            c.filters = static_cast<u32>(std::strtoul(at, nullptr, 16));
        }
        if (const char* at = field(" filtersoff ")) {
            c.filters_off = static_cast<u32>(std::strtoul(at, nullptr, 16));
        }
        if (const char* at = field(" tuned ")) {
            c.tuned = static_cast<u32>(std::strtoul(at, nullptr, 16));
        }
        if (const char* at = field(" choices ")) {
            for (std::size_t v = 0; v < EngineValueCount && *at != 0 && *at != '\n'; v++) {
                const unsigned long choice = std::strtoul(at, nullptr, 10);
                c.value[v] = static_cast<u8>(choice < engine_values[v].choices.size() &&
                                                     engine_values[v].labels[choice] != nullptr
                                                 ? choice
                                                 : 0);
                at = std::strchr(at, ',');
                if (at == nullptr) {
                    break;
                }
                at++;
            }
        }
        if (!c.scanned) {
            c.values = c.filters = 0;
        }
    }
    std::fclose(f);
}

void WriteEngineLocked() {
    FILE* f = std::fopen(EnginePath().c_str(), "w");
    if (f == nullptr) {
        LOG_ERROR(Loader, "Could not write {}", EnginePath());
        return;
    }
    std::fprintf(f, "# Azahar's MT Framework render settings by title ID: the search that looked, "
                    "whether its code has\n# the render config, the bits it starts with, the "
                    "player's (bits set, bits cleared), each\n# setting's bit in its engine (-: "
                    "none), the value settings and filters it has (a bit each),\n# the player's "
                    "choice of each value (0: the game's own) and the filters left out.\n");
    for (const auto& [id, c] : engine_titles) {
        std::string bits, choices;
        for (const s8 bit : c.bits) {
            bits += (bits.empty() ? "" : ",") + (bit >= 0 ? std::to_string(bit) : "-");
        }
        for (const u8 choice : c.value) {
            choices += (choices.empty() ? "" : ",") + std::to_string(choice);
        }
        std::fprintf(f,
                     "%016llX finder %u found %u defaults %#010x on %#010x off %#010x bits %s "
                     "values %x filters %x choices %s filtersoff %x tuned %x\n",
                     static_cast<unsigned long long>(id), c.scanned ? FinderVersion : 0u,
                     c.found ? 1u : 0u, c.defaults, c.on, c.off, bits.c_str(), c.values, c.filters,
                     choices.c_str(), c.filters_off, c.tuned);
    }
    std::fclose(f);
}

} // namespace

namespace {
EngineGuardTarget guard_target;
} // namespace

void SetEngineGuardTarget(const EngineGuardTarget& target) {
    guard_target = target;
}

const EngineGuardTarget& EngineGuardTargetNow() {
    return guard_target;
}

std::span<const EngineSetting> EngineSettings() {
    return engine_settings;
}

std::span<const EngineValue> EngineValues() {
    return engine_values;
}

std::span<const EngineFilter> EngineFilters() {
    return engine_filters;
}

EngineGuardTarget EngineGuardTargetOf(const RenderConfig& config, const EngineChoices& choices) {
    EngineGuardTarget target;
    if (!config.defaults.empty()) {
        const EngineGuardBits bits = GuardBitsOf(choices);
        target.global = config.global;
        target.initial = config.defaults.front().value;
        target.on = bits.on;
        target.off = bits.off;
    }
    for (std::size_t v = 0; v < EngineValueCount; v++) {
        const u8 choice = choices.value[v];
        if (choice != 0 && !config.fields[v].globals.empty()) {
            target.values.push_back({config.fields[v].globals, config.fields[v].offset,
                                     engine_values[v].choices[choice]});
        }
    }
    for (std::size_t f = 0; f < EngineFilterCount; f++) {
        if (((choices.filters_off >> f) & 1) == 0) {
            continue;
        }
        for (const RenderConfig::Word& w : config.filters[f]) {
            if (std::none_of(target.returns.begin(), target.returns.end(),
                             [&](const RenderConfig::Word& r) { return r.addr == w.addr; })) {
                target.returns.push_back(w);
            }
        }
    }
    return target;
}

bool EngineSettingOn(const EngineChoices& choices, std::size_t setting) {
    const s8 bit = choices.bits[setting];
    if (bit < 0) {
        return false;
    }
    const u32 mask = 1u << bit;
    if ((choices.on & mask) != 0 || (choices.off & mask) != 0) {
        return (choices.on & mask) != 0;
    }
    switch (engine_settings[setting].azahar) {
    case EngineDefault::Off:
        return false;
    case EngineDefault::On:
        return true;
    case EngineDefault::Game:
        break;
    }
    return (choices.defaults & mask) != 0;
}

EngineGuardBits GuardBitsOf(const EngineChoices& choices) {
    u32 shown = 0;
    u32 on_by_default = 0;
    u32 off_by_default = 0;
    for (std::size_t s = 0; s < engine_settings.size(); s++) {
        if (choices.bits[s] < 0) {
            continue;
        }
        const u32 mask = 1u << choices.bits[s];
        shown |= mask;
        on_by_default |= engine_settings[s].azahar == EngineDefault::On ? mask : 0;
        off_by_default |= engine_settings[s].azahar == EngineDefault::Off ? mask : 0;
    }
    return {(choices.on | (on_by_default & ~choices.off)) & shown,
            (choices.off | (off_by_default & ~choices.on)) & shown};
}

EngineChoices EngineChoicesOf(u64 title_id) {
    std::scoped_lock lock{engine_mutex};
    ReadEngineLocked();
    const auto it = engine_titles.find(title_id);
    return it != engine_titles.end() ? it->second : EngineChoices{};
}

void SetEngineChoice(u64 title_id, u32 bit, bool on) {
    std::scoped_lock lock{engine_mutex};
    ReadEngineLocked();
    EngineChoices& c = engine_titles[title_id];
    c.on = on ? c.on | bit : c.on & ~bit;
    c.off = on ? c.off & ~bit : c.off | bit;
    WriteEngineLocked();
}

void SetEngineValue(u64 title_id, std::size_t value, u8 choice) {
    ASSERT(value < EngineValueCount && choice < engine_values[value].choices.size() &&
           engine_values[value].labels[choice] != nullptr);
    std::scoped_lock lock{engine_mutex};
    ReadEngineLocked();
    engine_titles[title_id].value[value] = choice;
    WriteEngineLocked();
}

void SetEngineFilterOff(u64 title_id, std::size_t filter, bool off) {
    ASSERT(filter < EngineFilterCount);
    std::scoped_lock lock{engine_mutex};
    ReadEngineLocked();
    EngineChoices& c = engine_titles[title_id];
    c.filters_off = off ? c.filters_off | (1u << filter) : c.filters_off & ~(1u << filter);
    WriteEngineLocked();
}

/// A value's choice a title starts with instead of the game's own, given once (EngineChoices::
/// tuned): Monster Hunter 4 Ultimate's frame rate limit at 30. The game asks for 60 until the
/// Heavenfall mod's FPS setting is chosen in its START menu, which a new player reaches only after
/// the prologue: the title menu and the prologue ran at 92-97% speed trying for 60, and at a
/// steady 30 and full speed with the limit.
std::optional<u8> TitleEngineDefault(u64 title_id, std::size_t value) {
    if ((title_id == MonsterHunter4UltimateUsa || title_id == MonsterHunter4UltimateEur) &&
        value == 0) {
        return 1; // engine_values[0] mMaxFps: 30
    }
    return std::nullopt;
}

void NoteEngineFound(u64 title_id, const RenderConfig& config) {
    const u32 defaults = config.defaults.empty() ? 0 : config.defaults.front().value;
    u32 values = 0;
    u32 filters = 0;
    for (std::size_t v = 0; v < EngineValueCount; v++) {
        values |= config.fields[v].globals.empty() ? 0 : 1u << v;
    }
    for (std::size_t f = 0; f < EngineFilterCount; f++) {
        filters |= config.filters[f].empty() ? 0 : 1u << f;
    }
    std::scoped_lock lock{engine_mutex};
    ReadEngineLocked();
    EngineChoices& c = engine_titles[title_id];
    // The title's defaults for the values it has, once each, where the player chose none.
    bool tuned = false;
    for (std::size_t v = 0; v < EngineValueCount; v++) {
        const auto choice = TitleEngineDefault(title_id, v);
        if (choice && (values >> v & 1) != 0 && (c.tuned >> v & 1) == 0) {
            if (c.value[v] == 0) {
                c.value[v] = *choice;
            }
            c.tuned |= 1u << v;
            tuned = true;
        }
    }
    if (!tuned && c.scanned && c.found && c.defaults == defaults && c.bits == config.bits &&
        c.values == values && c.filters == filters) {
        return;
    }
    c.scanned = true;
    c.found = true;
    c.defaults = defaults;
    c.bits = config.bits;
    c.values = values;
    c.filters = filters;
    WriteEngineLocked();
}

void NoteEngineAbsent(u64 title_id) {
    std::scoped_lock lock{engine_mutex};
    ReadEngineLocked();
    EngineChoices& c = engine_titles[title_id];
    c.scanned = true;
    c.found = false;
    WriteEngineLocked();
}

void SetTitlePatchesTranslator(const char* (*translate)(const char* english)) {
    translator = translate;
}

std::vector<TitlePatchInfo> TitlePatchesOf(u64 title_id) {
    std::vector<TitlePatchInfo> patches;
    for (const TitlePatch& patch : title_patches) {
        if (patch.title_id == title_id) {
            patches.push_back({patch.name, patch.description});
        }
    }
    return patches;
}

namespace {
// Monster Hunter 4 Ultimate (USA), as it is played on the Vita: the top screen alone, stretched
// to the display (the game's menus on it with a single-screen mod), no touches on the bottom
// screen it does not show; its 3D picture at 1.25x with the HUD at 1.5x holds 30 frames a second,
// evenly paced.
constexpr std::array mh4u_setting_defaults{
    TitleSettingDefault{"screen_layout", "single"},
    TitleSettingDefault{"widescreen", "stretch"},
    TitleSettingDefault{"hidden_screen_touch", "off"},
    TitleSettingDefault{"top_scale", "1.25x"},
    TitleSettingDefault{"hud_scale", "1.5x"},
    TitleSettingDefault{"even_frame_pacing", "on"},
};
} // Anonymous namespace

std::span<const TitleSettingDefault> TitleSettingDefaultsOf(u64 title_id) {
    if (title_id == MonsterHunter4UltimateUsa || title_id == MonsterHunter4UltimateEur) {
        return mh4u_setting_defaults;
    }
    return {};
}

u32 TitleTuningOf(u64 title_id) {
    u32 tuning = 0;
    for (const TitlePatch& patch : title_patches) {
        if (patch.title_id == title_id) {
            tuning |= patch.tuning;
        }
    }
    return tuning;
}

void TitlePatchesLoaded(Core::System& system, const Kernel::Process& process,
                        const std::vector<bool>& in) {
    if (process.codeset == nullptr) {
        return;
    }
    const u64 title_id = process.codeset->program_id;
    std::size_t i = 0;
    for (const TitlePatch& patch : title_patches) {
        if (patch.title_id != title_id) {
            continue;
        }
        if (i < in.size() && in[i] && patch.loaded != nullptr) {
            patch.loaded(system, process);
        }
        i++;
    }
}

std::vector<bool> ApplyTitlePatches(Core::System& system, const Kernel::Process& process) {
    std::vector<bool> in;
    title_tuning.store(0, std::memory_order_relaxed);
    if (process.codeset == nullptr) {
        return in;
    }
    const u64 title_id = process.codeset->program_id;
    auto& memory = system.Memory();
    for (const TitlePatch& patch : title_patches) {
        if (patch.title_id != title_id) {
            continue;
        }
        title_tuning.fetch_or(patch.tuning, std::memory_order_relaxed);
        // Each word as the title has it, or as the patch has it (a state saved with the patch).
        bool original = true;
        bool patched = true;
        for (const PatchWord& w : patch.words) {
            u32 word = 0;
            memory.ReadBlock(process, w.addr, &word, sizeof(word));
            original &= word == w.original;
            patched &= word == w.patched;
        }
        in.push_back(patched || original);
        if (patched) {
            continue;
        }
        if (!original) {
            LOG_WARNING(Loader,
                        "title {:016X}: patch \"{}\" left out, the code is another version's",
                        title_id, patch.name);
            continue;
        }
        for (const PatchWord& w : patch.words) {
            memory.WriteBlock(process, w.addr, &w.patched, sizeof(w.patched));
        }
        if (patch.applied != nullptr) {
            patch.applied(memory, process);
        }
        LOG_INFO(Loader, "title {:016X}: patch \"{}\" applied", title_id, patch.name);
    }
    return in;
}

} // namespace Loader
