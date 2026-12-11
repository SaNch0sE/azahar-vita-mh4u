// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include "video_core/renderer_sgxd/sgxd_flags.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>
#include "common/common_types.h"
#include "sgxd.h"

namespace Common {
class HostSharedMemory;
}

namespace Memory {
class MemorySystem;
}

namespace SgxdRenderer {

/**
 * The guest pages queued GPU work still reads or writes, held against the guest: a page the work
 * reads is closed to the guest's writes, a page it writes to any guest access, until the work is
 * done. That lets the GPU's interrupts reach the guest at submission while the SGX still runs it.
 *
 * Holds are by ticket (the render thread's points in its queue): a hold for ticket T lasts until
 * the GPU has done the work queued before T's fence. Nothing is let go of when a ticket is
 * reached: a guest fault on a page whose work is done opens it (Reopen). The guest's view changes
 * through azaharHold, by the app's address: every guest alias of the page at once.
 *
 * Guest VRAM is held for reads as a whole and for writes page by page; a write clear of the bytes
 * VRAM's live reads cover (vram_reads) goes past the holds.
 *
 * Page versions, per frame: an FCRAM page the GPU reads gets more physical pages (Slots: its home
 * and slots of a pool). A versioned page is armed (closed to writes) at each vblank; its first
 * write in a frame swaps the guest's mapping onto a slot no queued work reads (azaharFlip), while
 * the GPU's MMU keeps its slot until the next frame's start remaps it (Remaps). A page the GPU has
 * not used for ConvergeFrames frames goes home.
 *
 * Vertex and index pages take slots from a cached pool and are protected by the work, not the
 * frame: their lines are cleaned out of the CPU's cache before the reading work is queued
 * (CleanGeometry; docs/sgxd/memory.md).
 *
 * Emulation side only, under the GPU's lock, while the first emulation thread's guest is stopped
 * (Apply). The second emulation thread's guest runs on: a page whose bytes move has them moved by
 * the module (azaharFlip's copy), the guest's writes refused meanwhile.
 */
class PageHolds {
public:
#ifdef VITA_DIAGNOSTICS
    /// `scanprof`: the scan's stage cell (RenderThread's), or none.
    ScanPhaseCell* phase_cell = nullptr;
#endif
    /// CleanGeometry's runs in one module call (sgxdCacheRanges); false: a call a run.
    bool batch_clean = true;
    /// With batch_clean: runs this near are joined (a run costs little more than its bytes in one
    /// module call). Tools flag cleangap2k: 2 KiB, as a call a run joins them.
    u32 batch_merge_gap = 0;
    /// Tools flag oldcleanloop: CleanGeometry's lines walked one by one, as before.
    bool old_clean_loop = false;
    explicit PageHolds(Memory::MemorySystem& memory);
    ~PageHolds();

    /// The versions' pool at this GPU address, sgxd's page tables at TablesVa (sgxdMapTables):
    /// free in sgxd's map between guest FCRAM and the display buffers.
    static constexpr u32 VersionsVa = 0x30000000;
    static constexpr u32 TablesVa = 0x2c000000;

    enum Access : u8 { Unheld = 0, ReadOnly = 1, NoAccess = 2 };

    enum Kind : u8 {
        Texture,
        Depth,
        Index,
        Vertex,
        Colour,
        FillOut,
        TransferIn,
        TransferOut,
        DisplayOut, ///< a display transfer's output into a screen's framebuffer (an LCD buffer)
        DmaIn,
        DmaOut,
        Present,
        Kinds
    };
    static const char* KindName(Kind kind);

#ifdef VITA_DIAGNOSTICS
    /// `scanprof`: Read's ranges that the per-list memo (Seen) let through, by kind: the reads,
    /// their pages, and of them the ones an earlier list read with every page unchanged since (no
    /// Change, no Flip): what a memo across lists could skip at most. Taken each second.
    struct ReadCensus {
        std::array<u32, Kinds> reads{}, pages{}, repeats{}, repeat_pages{};
    };
    ReadCensus TakeReadCensus();
#endif

    /// Queued GPU work up to `ticket`, the ticket the next fence takes, reads (writes) the
    /// guest's [addr, addr + bytes). Addresses outside guest FCRAM and VRAM hold nothing.
    void Read(PAddr addr, u32 bytes, u32 ticket, Kind kind);
    void Write(PAddr addr, u32 bytes, u32 ticket, Kind kind);
    /// Queued work up to `ticket` has the render thread read [addr, addr + bytes) on the CPU as it
    /// runs the work, and the GPU never: an 8-bit index list it widens into its own pass data.
    /// Closed to the guest's writes until the render thread has run that work (Processed), or until
    /// a write takes a copy of the bytes for it (TakeCopy): held to the GPU's fence, a page
    /// refilled each frame would never open. A versioned page is closed too and takes no version
    /// while the bytes are not copied: the render thread reads the guest's view, which a version
    /// moves. A VRAM range holds as Read.
    void CopyRead(PAddr addr, u32 bytes, u32 ticket, Kind kind);
    /// A write onto an FCRAM page a live CopyRead holds (CopyHeld): the render thread reads a
    /// copy of the held bytes instead (RenderThread::CopyFault), the CopyRead lets go of the
    /// page and it opens as its other holds allow. The copy serves the work after `from` up to
    /// `ticket`, the page's bytes [lo, hi) (up to two ranges, hi 0: none). The render thread may
    /// run that work between CopyHeld and here: the copy is then never read.
    struct CopyTaken {
        u32 from, ticket;
        std::array<u16, 2> lo, hi;
    };
    CopyTaken TakeCopy(u32 page, u32 reached);
    [[nodiscard]] bool CopyHeld(u32 page) const {
        return CopyLive(page);
    }
    /// The render thread's progress for CopyRead: the last ticket whose records it has run.
    /// Set before the first hold.
    void SetProcessed(const std::atomic<u32>* counter) {
        processed = counter;
    }
    [[nodiscard]] u32 CopyTicket(u32 page) const {
        return CopyLive(page) ? copy_ticket[page] : 0;
    }
    /// Queued work up to `ticket` has the render thread move [addr, addr + bytes)'s FCRAM pages
    /// still cached to CDRAM: a tiled display transfer's output here, a draw's textures and colour
    /// buffer at their holds. The move copies a page through the app's view while the work's holds
    /// keep the guest's writes off it; a store past the holds meanwhile would land on the page the
    /// copy has left, so while such work is live no store goes past a cached page's holds
    /// (RenderThread::StoreMissesHolds).
    void Moves(PAddr addr, u32 bytes, u32 ticket);
    /// Whether queued work may still move the FCRAM page (Moves), and the ticket it is moved
    /// by, which a write onto the page while it may be in the copy waits for.
    [[nodiscard]] bool MayMove(u32 page, u32 reached) const {
        return page < fcram_pages && Live(move_ticket[page], reached);
    }
    [[nodiscard]] u32 MoveTicket(u32 page) const {
        return move_ticket[page];
    }
    /// A fence took `ticket`: the holds made for it are complete.
    void Close(u32 ticket);
    /// The guest's view gets the holds made since the last call. Before the guest runs again.
    void Apply();
    /// Until EndBatch, nothing goes to the module: the guest view's changes and flips made
    /// meanwhile go in one azaharHold (and one azaharFlip) at its end. For a range of the HLE's
    /// pages (RenderThread::HostAccess), which it reads and writes through the app's view after the
    /// guard: not a syscall a page. The guest runs again after the batch; an abort of the second
    /// emulation thread's waits for host 0 to serve it, after the batch too.
    void BeginBatch();
    void EndBatch();
    /// The tickets up to `reached` are done (their pages are let go of at the guest's next
    /// fault on one, Reopen), and the guest's view gets the changes made since (azaharHold).
    /// Rewritten cached pages whose reads are done open at once (OpenRewriters), but those in
    /// `keep_closed` (the HLE's writes still due to them come first).
    void Release(u32 reached, const std::vector<u32>& keep_closed);
    /// Off: a rewritten cached page waits for the guest's write fault to open, as before.
    bool open_rewriters = true;
    /// Off: CleanGeometry cleans a written page whole, as before, not the lines its reads cover.
    bool full_clean = false;

    [[nodiscard]] u32 PageOf(const u8* host) const;
    static constexpr u32 NoPage = ~0u;
    /// The ticket a guest access to the page must wait for, 0 for none: a read waits for the
    /// page's last GPU writer, a write for its last reader too. Tickets past `reached` only.
    /// With the readback holds off, no GPU writer.
    [[nodiscard]] u32 WaitFor(u32 page, bool write, u32 reached) const;
    /// The frontend's "wait for GPU results" (any thread). Off: a queued GPU write closes no page
    /// to the guest, and no access of the guest's or the HLE's waits for one: they read what
    /// is there before the GPU's work lands. Queued reads still hold their pages against
    /// writes, and the GPU's own reads of guest memory still wait (GpuReadWaitFor): a stale
    /// command list or index buffer could stop the GPU.
    static void SetReadbackHolds(bool on);
    /// The ticket a read by the GPU's own side of [host, host + bytes), inside one page, waits
    /// for (a list's parse, an index scan: MemorySystem::GuardPhysicalRead): the page's live GPU
    /// write when it covers those bytes, else 0. Whatever the guest's view.
    [[nodiscard]] u32 GpuReadWaitFor(const u8* host, u32 bytes, u32 reached) const;
    /// Whether [host, host + bytes), inside one page, touches the bytes the page's live GPU writes
    /// cover: a read clear of them needs no wait for those writes. A hold takes whole pages, and a
    /// buffer's first and last pages are shared with what lies beside it (command buffers past a
    /// colour buffer, in its last page).
    [[nodiscard]] bool TouchesWrite(const u8* host, u32 bytes) const;
    /// Whether a store of [host, host + bytes) (the guest's, or the HLE's through the app's view),
    /// inside one page held or watched, misses the page's queued GPU work and its watched textures:
    /// clear of the bytes its live reads and its textures cover, and by whole cache lines of those
    /// its live writes cover. It can then be made through the app's view with the page still held
    /// and watched (a flag beside a queued DMA buffer). A display page's holds are plain ones,
    /// judged by their bytes as any (NoteDisplay marks them for OpenPastDisplay, which opens the
    /// page first where it can). A VRAM page by its live writes' bytes and the bytes VRAM's live
    /// reads cover (vram_reads). A versioned page has its own path (Version), unless a GPU write is
    /// queued to it or the page is `closed`: a picture's rows on it, or rows a read copied back
    /// watched there, which take no version (RenderThread::TakeHeldWrite); such a page is judged by
    /// its holds' bytes on the guest's slot, and with nothing live the store misses all.
    [[nodiscard]] bool StoreMisses(const u8* host, u32 bytes, u32 reached, bool closed) const;
    [[nodiscard]] u32 WriteTicket(u32 page) const {
        return write_ticket[page];
    }
    /// Whether an FCRAM page's live holds are reads of vertices or indices alone, no GPU write
    /// queued: a guest write to it, cached, takes a version of the cached pool.
    [[nodiscard]] bool GeometryReadOnly(u32 page, u32 reached) const {
        return page < fcram_pages && Live(read_ticket[page], reached) &&
               !Live(other_read[page], reached) && !Live(write_ticket[page], reached);
    }
    [[nodiscard]] bool CachedVersions(u32 page) const {
        return page < fcram_pages && versions[page].on && versions[page].cached;
    }
    [[nodiscard]] bool HasCachedVersions(PAddr addr, u32 bytes) const;
    /// The cached-pool versions of [addr, addr + bytes)'s pages given up before a move of the
    /// range that no hold announces, the GPU's MMU home from `ticket`'s work on.
    void LeaveVersions(PAddr addr, u32 bytes, u32 ticket);
    /// Waits for the GPU's work up to a closed ticket and returns the last ticket reached: a page
    /// that leaves its versions takes the guest's bytes home, after the queued work that reads
    /// the home's.
    std::function<u32(u32 ticket)> wait_ticket;
    /// The pages vertex and index reads have found written since the last call: closed in the
    /// module first (the second emulation thread's guest writes them until then), then their
    /// lines cleaned, of those `cached` names (FCRAM not moved to CDRAM). Before the reads' work
    /// is queued: it reads them as they are (the page the GPU's MMU names then may no longer be
    /// the one the app's view shows).
    void CleanGeometry(const std::function<bool(PAddr)>& cached);
    void WrittenPast(u32 page, const u8* host, u32 bytes) {
        if (page < fcram_pages) {
            written[page] = 1;
            // Only its lines are no longer clean (a store past the holds misses the live reads').
            const u32 at = static_cast<u32>(host - fcram_host) - (page << 12);
            if (bytes == 0 || at + bytes > 0x1000) {
                clean_lines[page] = {};
            } else {
                for (u32 line = at / CleanLine; line <= (at + bytes - 1) / CleanLine; line++) {
                    clean_lines[page][line / 64] &= ~(u64{1} << (line % 64));
                }
            }
#ifdef VITA_DIAGNOSTICS
            NotePast(page, host, bytes);
#endif
        }
    }
    /// Guest memory was written past the holds as a whole (a loaded state).
    void AllWritten();
    /// A guest access at host on an FCRAM page whose live holds are all the display's (a display
    /// transfer's output, the present's reads), the `reach` bytes its instruction may touch from
    /// host on clear of their bytes: the page opens until its next hold. A screen's framebuffer is
    /// never read or written by the guest's CPU while its transfer or present is queued, and the
    /// data sharing its first and last pages is the guest's own. Whether it opened the page.
    bool OpenPastDisplay(const u8* host, u32 reached, u32 reach);
    /// Whether the FCRAM page's live holds are all the display's, and nothing else keeps it
    /// closed (a watch, a list's parse, a version the GPU is not on): OpenPastDisplay's page,
    /// before the bytes.
    [[nodiscard]] bool DisplayOnly(u32 page, u32 reached) const;
    /// Whether a picture of the rasterizer's owns guest rows of [addr, addr + bytes) (its passes'
    /// colour newer than guest memory; RasterizerSgxd::PictureOwns): such a page stays closed to
    /// the guest; an access onto the rows asks for the copy first, one beside them goes past
    /// (RenderThread::StoreMissesHolds, ReadMissesWrites).
    std::function<bool(PAddr, u32)> picture_owned;
    /// A page a picture's rows were copied into for a read (the guest's or the HLE's): open to
    /// reads, closed to writes, so that the guest's first write into those rows marks the picture's
    /// rows there outdated. The rows' bytes on the page, [lo, hi) (offsets): a write beside them
    /// leaves them as they are (RenderThread::StoreMissesHolds).
    [[nodiscard]] bool PictureWatched(u32 page) const {
        return picture_watch[page] != 0;
    }
    [[nodiscard]] bool PictureWatchMeets(u32 page, u32 lo, u32 hi) const {
        return picture_watch[page] != 0 && lo < picture_watch_hi[page] &&
               picture_watch_lo[page] < hi;
    }
    [[nodiscard]] std::pair<u32, u32> PictureWatchRange(u32 page) const {
        return {picture_watch_lo[page], picture_watch_hi[page]};
    }
    /// Rows [lo, hi) (offsets) copied for a read: watched, with the page's rows watched already.
    void WatchPictureRows(u32 page, u32 lo, u32 hi) {
        if (picture_watch[page] == 0) {
            picture_watch_lo[page] = static_cast<u16>(lo);
            picture_watch_hi[page] = static_cast<u16>(hi);
        } else {
            picture_watch_lo[page] = static_cast<u16>(std::min<u32>(picture_watch_lo[page], lo));
            picture_watch_hi[page] = static_cast<u16>(std::max<u32>(picture_watch_hi[page], hi));
        }
        picture_watch[page] = 1;
    }
    void ClearPictureWatch(u32 page) {
        picture_watch[page] = 0;
    }
    [[nodiscard]] PAddr AddressOf(u32 page) const;
    [[nodiscard]] Access Applied(u32 page) const {
        return static_cast<Access>(applied[page]);
    }
    /// The page's view opened at once, its work done (WaitFor): an abort on it can resume. The
    /// rest of its last write hold's pages are let go of with it (LetGo).
    void Reopen(u32 page, u32 reached);
    /// A guest window now shows [host, host + size), mapped open: the held pages of it are
    /// sent to the module again, which holds every window of them.
    void Resend(const u8* host, u32 size);

    /// A command list handed over to the render thread (RenderThread::SubmitCmdList), or a buffer
    /// it jumps to, [addr, addr + bytes): closed to the guest's writes on top of the holds until
    /// the render thread has parsed it (ReleaseParse), or until a write takes a copy of a page
    /// for that parse (ReleaseParsePage). Counted by page: lists share pages.
    void HoldParse(PAddr addr, u32 bytes);
    void ReleaseParse(PAddr addr, u32 bytes, const std::vector<u32>& released);
    /// `count` of the page's parse holds let go: a write took a copy for their parses.
    void ReleaseParsePage(u32 page, u32 count);
    [[nodiscard]] bool ParseHeld(u32 page) const {
        return parse_held[page] != 0;
    }
    [[nodiscard]] bool PageRange(PAddr addr, u32 bytes, u32& first, u32& count) const {
        return PagesOf(addr, bytes, first, count);
    }
    [[nodiscard]] const u8* HostOf(u32 page) const;

    /// Texture write tracking: the FCRAM pages a texture is taken from are watched, closed to
    /// the guest's writes on top of the holds, until the guest or the HLE writes one (the caller
    /// marks the textures over it written, then Unwatch opens it as its holds allow). A texture's
    /// next use watches its pages again. The whole pages of a pass's depth buffer in FCRAM are
    /// watched the same way (RenderThread::HoldDraw): its depth is in a store of the rasterizer's,
    /// which a write of the guest's to the buffer's bytes makes the older.
    void Watch(PAddr addr, u32 bytes);
    [[nodiscard]] bool Watched(u32 page) const {
        return page < fcram_pages && watched[page] != 0;
    }
    void Unwatch(u32 page, u32 reached);
    /// Whether [host, host + bytes), inside one watched page, reaches the bytes of its textures: a
    /// write beside them leaves them as they are.
    [[nodiscard]] bool TouchesWatch(const u8* host, u32 bytes) const;

    /// The lists' scan keeps a copy of the words it read on these VRAM pages
    /// (RenderThread::ScanList): each is closed to the guest's writes on top of the holds, as a
    /// watched page is, until the guest or the HLE writes it (the caller drops the words kept of
    /// it, then UnkeepList opens it as its holds allow). A GPU write hold over a kept page is
    /// noted with its bytes there (ListWrites), for the scan to drop the words under them.
    void KeepList(PAddr addr, u32 bytes);
    [[nodiscard]] bool ListKept(u32 page) const {
        return list_kept[page] != 0;
    }
    void UnkeepList(u32 page, u32 reached);
    [[nodiscard]] std::vector<std::array<PAddr, 2>>& ListWrites() {
        return list_writes;
    }

    /// Index lists' write tracking, for the scan's memo of their ranges
    /// (RenderThread::HoldVertices): the FCRAM pages of a list scanned once are watched, closed to
    /// the guest's writes on top of the holds, until a write (the guest's, a store past the holds,
    /// the HLE's, a GPU write hold, a version) moves their stamp on and opens them. A page written
    /// in the last IndexQuietFrames frames, or versioned, is not watched: a buffer the game fills
    /// each frame would trap at every draw.
    [[nodiscard]] bool IndexMemoable(u32 first, u32 count) const;
    /// The sum of the pages' stamps: a write to any of them changes it.
    [[nodiscard]] u32 IndexStamp(u32 first, u32 count) const;
    void WatchIndices(u32 first, u32 count);
    [[nodiscard]] bool IndexWatched(u32 page) const {
        return page < fcram_pages && index_watch[page] != 0;
    }
    /// A write to the page (or one may have been made): its stamp moves on, the watch goes.
    void IndexWritten(u32 page, u32 reached);
    static constexpr u32 IndexQuietFrames = 30;

    /// A write onto FCRAM page `page`, moved to CDRAM or (`cached`) one only vertex and index
    /// reads hold (the caller checks): the guest's that aborted, or the HLE's before it writes
    /// through the app's view (which the swap moves with the guest's windows). Whether the page is
    /// open to the write now, swapped onto a free slot or written in place. Not taken, the ordinary
    /// holds decide (a GPU write queued, or a page no queued work reads).
    bool Version(u32 page, u32 reached, bool cached);
    /// A remap of the GPU's MMU the holds asked for: the GPU address of the page's PTE in
    /// sgxd's mapped tables and the PTE word naming the guest's page (sgxdPte), for the GPU to
    /// store before the work that reads or writes the page; and whether work queued since the
    /// GPU moved onto the slot it leaves read or wrote the page other than as a texture (direct,
    /// 1: the open pass may, and ends first; textures are read by their untiles, sent first).
    struct Remap {
        PAddr page;
        u32 pte_va;
        u32 pte;
        u32 direct;
    };
    [[nodiscard]] std::vector<Remap>& Remaps() {
        return remaps;
    }
    /// A frame starts (the vblank): the changed pages' remaps for `ticket` (the next fence's),
    /// the CDRAM pool's versioned pages armed again, and pages no GPU work has used for
    /// ConvergeFrames frames back home.
    void StartFrame(u32 reached, u32 ticket);
    static constexpr u32 ConvergeFrames = 60;
    /// Whether the FCRAM page has slots besides its home: the guest's view or the GPU's may be
    /// on one (azaharFlip), and the page stays moved (GuestGpuMemory) until it is home again.
    [[nodiscard]] bool Versioned(u32 page) const {
        return page < fcram_pages && versions[page].on;
    }
    /// A byte a page, FCRAM's then VRAM's: nonzero where the guest's view is held (the HLE's
    /// block copies check it, Memory::MemorySystem::SetHostGuard).
    [[nodiscard]] const u8* HeldMap() const {
        return applied.data();
    }

#ifdef VITA_DIAGNOSTICS
    struct Stats {
        u32 calls, runs, descriptors, held_pages, released_pages;
        u32 flip_calls, versions, swaps, in_place_read, in_place, frame_remaps, early_remaps, homes,
            slots_used;
        u32 cached_slots_used, cleaned_pages, left_versions;
        u32 rewriters_opened, rewriters_left;
        u32 cleaned_past, cleaned_past_and, cleaned_flip, cleaned_other, past_lines;
        u32 call_us, flip_us; ///< the module calls' time (azaharHold, azaharFlip)
        u32 cleaned_lines;    ///< 32-byte lines CleanGeometry cleaned
    };
    Stats TakeStats();
    /// The kind of the hold an access to the page waits for (WaitFor's ticket): the last
    /// hold made on the page, or for a VRAM page's readers the last VRAM read's.
    [[nodiscard]] Kind WaitKind(u32 page, bool write, u32 reached) const;
    [[nodiscard]] std::pair<PAddr, u32> RangeOf(u32 page) const {
        return ranges[page];
    }
    [[nodiscard]] Kind KindOf(u32 page) const {
        return static_cast<Kind>(kinds[page]);
    }
    /// Why OpenPastDisplay would leave the page shut (holdlog): the display bytes and the
    /// other accesses, the watch, the version.
    [[nodiscard]] std::string DisplayState(u32 page, u32 reached) const;
    [[nodiscard]] std::pair<Kind, std::pair<PAddr, u32>> WriterOf(u32 page) const {
        return {static_cast<Kind>(write_kinds[page]), write_ranges[page]};
    }
    /// A page whose access went below what the module was last sent (Flush), or NoPage: the
    /// guest's view still closed where the record says open, and a guest abort there taken for
    /// the guest's own fault (PageFault finds no hold).
    [[nodiscard]] u32 LoweredUnsent() const;
    [[nodiscard]] std::string HoldState(u32 page, u32 reached) const;
    [[nodiscard]] std::string VersionList() const;
#endif

private:
    [[nodiscard]] bool Live(u32 ticket, u32 reached) const {
        return ticket != 0 && static_cast<s32>(ticket - reached) > 0;
    }
    /// Lets go of [first, first + count) for Reopen, as a ticket's release would: each page as
    /// far as its own holds allow, an FCRAM page that is not versioned closed to writes still.
    void LetGo(u32 first, u32 count, u32 reached);
    [[nodiscard]] Access Wanted(u32 page, u32 reached) const;
    [[nodiscard]] Access HoldsWant(u32 page, u32 reached) const;
    [[nodiscard]] bool PagesOf(PAddr addr, u32 bytes, u32& first, u32& count) const;
    /// Whether this ticket held the range already (a small cache of the ranges held for it).
    bool Seen(PAddr addr, u32 bytes, u32 kind);
    void Change(u32 page, Access access);
    /// Sends the changed pages to the module, the flips before the holds.
    void Flush();
    /// The page's app view and guest windows on slot `slot`'s page, or home (NoSlot), at the
    /// next Flush; with `copy`, the bytes the page shows go along (the module copies them before
    /// the guest's windows follow, the guest's writes refused meanwhile).
    void Flip(u32 page, u16 slot, bool copy = false);
    [[nodiscard]] u16 AllocSlot(bool cached);
    void FreeSlot(u16 slot);
    /// A cached-pool page's versions given up: the guest home with its bytes, the GPU's MMU home
    /// from `ticket`'s work on, the slots back once the work queued before has read them.
    void LeaveVersions(u32 page, u32 ticket);
    [[nodiscard]] u8* SlotHost(u16 slot) const;
    /// The GPU's MMU onto the guest's slot of `page` before the work of `ticket` (a Remap); the
    /// slot it leaves is read by queued work up to that ticket. Without `cache_clean`, a
    /// cached-pool page written since its last cache clean: its next vertex or index read
    /// cache-cleans it (CleanGeometry), before the work that reads the slot is queued.
    void RemapToGuest(u32 page, u32 ticket, bool cache_clean);
    [[nodiscard]] bool Changed(u32 page) const {
        return versions[page].on && versions[page].guest != versions[page].gpu;
    }

    u8* fcram_host;
    u8* vram_host;
    u32 fcram_pages;
    u32 pages;

    std::vector<u8> list_kept;
    std::vector<std::array<PAddr, 2>> list_writes;

    std::vector<u32> read_ticket;  ///< FCRAM pages only (VRAM's reads: vram_read)
    /// FCRAM pages: the last ticket whose CopyRead holds the page, and the bytes those cover,
    /// merged while it is live, as read_lo and read_hi (StoreMisses). Version refuses a page
    /// with a live one: the caller takes its copy first (TakeCopy).
    std::vector<u32> copy_ticket;
    std::vector<std::array<u16, 2>> copy_lo, copy_hi;
    std::vector<u32> copy_from;
    const std::atomic<u32>* processed{};
    [[nodiscard]] u32 Processed() const {
        return processed->load(std::memory_order_acquire);
    }
    [[nodiscard]] bool CopyLive(u32 page) const {
        return page < fcram_pages && Live(copy_ticket[page], Processed());
    }
    /// FCRAM pages: the bytes its GPU reads cover, as write_lo and write_hi for the writes,
    /// merged while its last read ticket is live (StoreMisses).
    std::vector<std::array<u16, 2>> read_lo, read_hi;
    std::vector<u32> other_read;
    /// FCRAM pages: nonzero while the CPU's cache may hold lines of the page newer than memory:
    /// since the guest's view opened to writes, a store went past the holds or the view moved
    /// to another slot. CleanGeometry clears it.
    std::vector<u8> written;
    /// Every FCRAM page: its 32-byte lines cleaned since its last write (written stays set until
    /// all are: a later read may cover lines this one did not).
    static constexpr u32 CleanLine = 32;
    static constexpr u32 LinesPerPage = 0x1000 / CleanLine;
    static constexpr u32 MergeGap = 2048;
    using Lines = std::array<u64, 2>;
    static void SetLines(Lines& m, u32 a, u32 b);
    [[nodiscard]] static u32 NextLine(const Lines& m, u32 from, bool set);
    std::vector<Lines> clean_lines;
    /// CleanGeometry's runs, for one sgxdCacheRanges call.
    std::vector<SgxdCacheRun> clean_runs;
    u32 clean_run_bytes = 0;
    std::vector<u32> to_clean;
    std::vector<u32> move_ticket;
    void NoteMove(u32 p, u32 ticket) {
        move_ticket[p] = ticket;
    }
    std::array<std::array<u32, 3>, 64> moves_seen{};
    std::vector<u32> write_ticket; ///< every page
    /// Every page: its last write hold's pages, first << 16 | count (0: none), for Reopen.
    std::vector<u32> write_run;
    /// Every page: the bytes its GPU writes cover, as up to two ranges [lo, hi) (hi 0: none),
    /// merged while its last write ticket is live (TouchesWrite).
    std::vector<std::array<u16, 2>> write_lo, write_hi;
    u32 last_reached{};
    /// FCRAM pages: the display holds' last ticket and their bytes while live, as up to two ranges
    /// [lo, hi) (hi 0: none), and the last ticket of any other hold (OpenPastDisplay). Two: a page
    /// with one buffer's end and the next one's start (framebuffers with the game's own bytes
    /// between them) has no bytes past a single extent of both.
    std::vector<u32> display_ticket, other_ticket;
    std::vector<std::array<u16, 2>> display_lo, display_hi;
    void NoteDisplay(u32 p, PAddr addr, u32 bytes, u32 ticket, bool display);
    /// [l, h) into up to two ranges [lo, hi) (hi 0: none): the one it overlaps or touches, else
    /// a free one, else the nearer one; two grown into each other become one.
    static void AddRange(std::array<u16, 2>& lo, std::array<u16, 2>& hi, u16 l, u16 h);
    std::vector<u8> applied;       ///< Access, as the guest's view has it (after Apply)
    std::vector<u8> picture_watch; ///< every page: PictureWatched
    std::vector<u16> picture_watch_lo, picture_watch_hi;
    std::vector<u8> watched;       ///< T12: FCRAM pages of a texture or a depth buffer (Watch)
    std::vector<std::array<u16, 2>> watch_lo, watch_hi;
    /// Watch's ranges watched whole, direct-mapped: a texture's range comes back with every draw
    /// that reads it, and its pages stay watched until Unwatch, which counts `unwatches`;
    /// a slot with the count still current needs no walk of the range's pages.
    std::array<std::array<u32, 3>, 256> watch_seen{};
    u32 unwatches{};
    std::vector<u16> parse_held;   ///< every page: the handed-over lists that read it (HoldParse)
    std::vector<u8> index_watch;
    std::vector<u32> index_stamp, index_write_frame;

    u32 open_ticket{};
    /// Seen's ranges, direct-mapped: 256 slots, as a draw-heavy list's textures and vertex ranges
    /// evicted each other from 64.
    std::array<std::array<u32, 4>, 256> seen{};
#ifdef VITA_DIAGNOSTICS
    /// ReadCensus: the counts, each page's changes (Change, Flip), and the last list's read of a
    /// range: addr, bytes, kind, ticket, the sum of its pages' changes then.
    ReadCensus read_census;
    std::vector<u32> page_epoch;
    std::array<std::array<u32, 5>, 4096> census_memo{};
    void CountRead(PAddr addr, u32 bytes, Kind kind, u32 first, u32 count);
#endif

    /// VRAM's reads: the last ticket that read VRAM, whether its pages are held, and the pages
    /// a guest write opened since (held again at the next read).
    u32 vram_read{};
    bool vram_held{};
    std::vector<u32> vram_opened;
    /// The ranges VRAM's live reads cover, [lo, hi) with their ticket, in ticket order (Read), a
    /// ring of VramReads (full: the newest grows over the range, as one): a store beside them goes
    /// past VRAM's whole-page holds (StoreMisses). Out of Read's own code (NoteVramRead), which
    /// every draw's textures and vertices take.
    static constexpr u32 VramReads = 512;
    std::array<std::array<u32, 3>, VramReads> vram_reads{};
    u32 vram_reads_head{}, vram_reads_count{};
    void NoteVramRead(PAddr addr, u32 bytes, u32 ticket);
    [[nodiscard]] bool VramReadMeets(PAddr lo, PAddr hi, u32 reached) const;

    std::vector<u32> changed;
    bool batch{};
    std::vector<std::array<u32, 3>> calls_runs;

    /// A page's versions: its slots (0 the home, the rest pages of the CDRAM pool, or of the
    /// cached one: `cached`, slot numbers from CachedSlot on; NoSlot until used),
    /// the ticket up to which queued work reads each slot the GPU has left, which slot the guest
    /// (and the app) is on and which the GPU's MMU names as of the work queued, whether it is armed
    /// (closed to writes: this frame, or by a read since its last write when `cached`), and the
    /// frame of its last GPU use. Five slots: the GPU runs
    /// up to four frames behind the guest (RenderThread::LeadFramesBack), each frame's work reading
    /// the slot of its own frame, so a page the guest rewrites each frame needs a fifth to write.
    static constexpr u16 NoSlot = 0xffff;
    static constexpr u8 Slots = 5;
    static constexpr std::array<u16, Slots - 1> NoPoolSlots() {
        std::array<u16, Slots - 1> pool{};
        pool.fill(NoSlot);
        return pool;
    }
    struct PageVersion {
        std::array<u16, Slots - 1> pool{NoPoolSlots()};
        std::array<u32, Slots> busy{};
        u8 guest{};
        u8 gpu{};
        bool armed{};
        bool on{};
        bool cached{};
        bool direct{}; ///< queued work read or wrote the GPU's slot other than as a texture
        u32 use_frame{};
    };
    std::unique_ptr<Common::HostSharedMemory> version_pool;
    std::unique_ptr<Common::HostSharedMemory> cached_pool;
    std::vector<PageVersion> versions;
    std::vector<u32> versioned;
    /// Cached-pool pages the guest wrote in place once their reads were done (Version), with the
    /// cycles each opens at once still (OpenRewriters): a game's per-frame vertex buffers, which
    /// would otherwise take a write fault each frame. Every RewriteCycles-th cycle the page stays
    /// armed, so that only a page the guest goes on writing (its fault renews it) stays a rewriter:
    /// an open page counts as written and is cleaned at its next read.
    static constexpr u8 RewriteCycles = 8;
    std::vector<u8> rewrite_left;
    std::vector<u32> rewriters;
    void OpenRewriters(u32 reached, const std::vector<u32>& keep_closed);
    std::vector<u16> free_slots;
    std::vector<u16> free_cached_slots;
    std::vector<std::pair<u16, u32>> retired_slots;
    std::vector<Remap> remaps;
    /// azaharFlip's runs for the next Flush: (app address with AZAHAR_FLIP_COPY or not,
    /// version's app address or 0).
    std::vector<std::array<u32, 2>> flips;
    u32 frame{};

#ifdef VITA_DIAGNOSTICS
    Stats stats{};
    std::vector<u8> kinds;
    std::vector<std::pair<PAddr, u32>> ranges;
    std::vector<u8> write_kinds;
    std::vector<std::pair<PAddr, u32>> write_ranges;
    u8 vram_read_kind{};
    std::vector<u8> sent;
    std::vector<uintptr_t> changed_by;
    /// Why each FCRAM page's `written` is set, and the 32-byte lines stores past the holds
    /// touched since its last clean.
    enum WrittenBy : u8 { ByOpen = 1, ByFlip = 2, ByPast = 4, ByAll = 8 };
    std::vector<u8> written_by;
    std::vector<std::array<u32, 4>> past_lines;
    void NotePast(u32 page, const u8* host, u32 bytes);
#endif
};

} // namespace SgxdRenderer
