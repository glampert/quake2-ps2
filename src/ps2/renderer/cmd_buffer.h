#pragma once
/* ================================================================================================
 * File: cmd_buffer.h
 * Brief: The frame's single DMA source chain: one double-buffered block that holds everything
 *        the GS is told to do this frame - DMA tags, VIF codes, GIF tags, the clear, the 2D
 *        overlay and every vertex - written straight into it by the gather loops.
 *
 *  Layout of one half:
 *
 *      Command buffer half (kHalfBytes)
 *      |-- DIRECT block  -- the frame clear
 *      |-- FLUSH + REF   -- FrameConstants, then the per-draw block: LightConstants, or
 *      |                    LerpConstants for an MD2 draw (once per draw, not per chunk)
 *      |-- CNT unpack    -- batch header + parameters + 7 GIF tag qwords   \  one chunk,
 *      |-- REF unpack    -- <= 90 DrawVertex, gathered into this buffer    |  one VU run
 *      |                    or referenced where the loader baked them      |
 *      |-- FLUSH + MSCAL -- run the microprogram                           /
 *      |-- ... more chunks, then more draws ...
 *      |-- DIRECT block  -- the 2D/HUD overlay
 *      `-- FLUSH + FINISH + END -- the terminator, appended by the one kick at rs::EndFrame
 *
 *  An MD2 chunk carries <= 60 vertices in two REF unpacks rather than one - the keyframe bytes,
 *  gathered here, and the attributes, straight from the model hunk - which the VIF interleaves
 *  as it writes them (rs::AddLerpBatchChunk). A particle chunk is one REF of billboards. A 3D
 *  draw's GS packets are never in this buffer: the microprogram builds them in VU memory.
 *
 *  Both halves live inside the world loader's lump scratch (mod::WorldScratchBlock), which is
 *  claimed only while a .bsp is parsed and is dead for the whole of gameplay: no rendering
 *  during a load, no load during a frame, so the region serves two owners that never overlap
 *  and the renderer allocates nothing of its own. DrainBeforeWorldLoad is the interlock.
 *
 * This source code is released under the GNU GPL v2 license.
 * ================================================================================================ */

#include "ps2/common.h"
#include "ps2/debug/profile.h"

#include <cstdint>
#include <packet2.h>

namespace ps2::cmdbuf {

// Bytes in each of the two halves, bounded by kWorldScratchCapacity / 2 (model_load.cpp
// static_asserts the pair, so raising this means raising that).
//
// The perf demos build ~310 KB of chain a frame on average, but the heavy views (~6.8K triangles)
// reach 500-660 KB, and at 512 KB a half 8-11% of frames overflowed on a console (2026-10). So a
// half is 768 KB, which holds every frame those captures had whole - a frame's reservations claim
// their worst case on top of what it ends up using, which is why frames overflowed below 512 KB.
// An overflow is cheap now (see Reserve) but still a mid-frame kick. The numbers to steer by are
// BytesLastFrame(), which counts what came before an overflow and so says whether a frame *fits*,
// and EmergencyDrainsLastFrame().
constexpr u32 kHalfBytes  = 768u * 1024u;
constexpr u32 kHalfQwords = kHalfBytes / 16u;

// Worst case a Kick() appends past what the caller wrote: the trailing FLUSH and the GS fence it
// carries (1 qword of tag and VIFcodes, 2 of DIRECT payload) plus the END tag. Public because a
// caller reserving a sequence that ends in a kick has to count it, or the terminator comes out of
// the next caller's budget.
constexpr int kTerminatorQwords = 4;

// Points the two halves at the loader scratch and opens the first one. Call once at renderer
// init, after mod::Init() - the arena the halves live in is reserved from there.
void Init(void * memory, u32 memorySizeBytes);

// Swaps halves and rewinds the write cursor. Nothing written before this survives.
void BeginFrame();

// Rolls the high-water marks and latches the per-frame counters the overlay reads. Does not
// kick: terminating and submitting the frame's chain is the caller's call (see rs::EndFrame).
void EndFrame();

namespace detail {
// The half being built, swapped by BeginFrame, and the qwords it may take (QwordCapacity). Exposed
// so the accessors below can be inline - they are on the hot path of every emission - and written
// only by cmd_buffer.cpp.
extern packet2_t * g_packet;
extern int         g_capacityQwords;
} // namespace detail

// The half being built. Valid between BeginFrame and EndFrame.
//
// No "Init was called" assert here: this is on the hot path of every emission, where the check
// would expand hundreds of times a frame. Reserve() carries it instead, and every draw goes
// through that before it emits anything.
Q_ALWAYS_INLINE packet2_t * Packet()
{
    return detail::g_packet;
}

// Qwords written into the current half so far.
Q_ALWAYS_INLINE int QwordCount()
{
    return static_cast<int>(packet2_get_qw_count(Packet()));
}

// Qwords a caller may write into a half. Not kHalfQwords: the buffer always holds back room for
// the terminator Kick() appends, because a half with no room left for its own END tag could not
// be drained. Reserve() measures against exactly this, and it is the capacity to hand any helper
// that range-checks its own writes. In strip mode, once a frame has moved on into its half's
// overflow block (see Reserve), the block's.
Q_ALWAYS_INLINE int QwordCapacity()
{
    return detail::g_capacityQwords;
}

// The qwords the current frame's chain holds in its half itself, whatever followed into an
// overflow block (strip mode's Publish, which copies a chain for a world load by this).
int HalfQwordCount();

// Makes room for 'qwords' more, and says whether it had to start a fresh chain to do it.
//
// **This is the only thing that moves the write cursor to a new chain mid-frame, and that is what
// makes it the only thing that can invalidate a span.** Everything else only ever appends: a Kick
// submits what has been built since the last one and leaves the write cursor where it is, so a
// REF tag emitted at the top of the frame still points at live data at the bottom of it.
//
// The overflow path terminates what is built, kicks it and carries on in the other half, which
// the kick has already waited out - it does not wait for the GS to draw this one, so the EE builds
// the rest of the frame while it does. A true return therefore means the caller is writing into a
// different chain: every pointer it held and every piece of per-chain state it set up (the frame
// constants, the current batch's GIF tags) is behind it and must be re-emitted before anything
// else is appended.
//
// Callers that must not be interrupted mid-structure should reserve their whole worst case up
// front rather than reserving piecemeal - and a caller whose data has to outlive its own draw
// (the MD2 shadow redrawing the model's stream) has to reserve that second draw up front too.
bool Reserve(int qwords);

// --------------------------------------------------------------------------------------------
// Payload storage
// --------------------------------------------------------------------------------------------

// Storage inside the chain: payload a REF tag emitted later points at, not part of the tag
// structure, so nothing reads it until something references it and every byte belongs to the
// caller. A gather claims its worst case here, fills what it needs and gives the rest back.
//
// **Alloc can never rewind, and that is why it is separate from Reserve.** A rewind invalidates
// every outstanding pointer, so it may only happen where the caller knows nothing is live -
// Reserve is that point, and it covers the whole upcoming sequence: the payload, the tags that
// will reference it, and the kick that sends them. Hence a caller reserving more than it
// allocates (see CalcAllocCost and rs's chain budget).
//
// Allocating outside a reservation that covers it asserts; overrunning the half Sys_Errors rather
// than corrupting the other one.
//
// **Lifetime: a block is good until the half is rewound**, normally BeginFrame. Not until the next
// kick, and not until the draw that referenced it returns.

// Qwords one allocation costs on top of its payload: the tag that carries the DMAC over the
// storage rather than through it. A source chain is a tag stream - the qword after a tag's
// payload is read as the next tag - so raw bytes cannot simply be left sitting in it.
constexpr int kAllocOverheadQwords = 1;

namespace detail {
// Whole-qword primitives behind the typed forms below, which are what callers should use.
// Public only because the templates are defined in this header. 'committable' is whether the
// block may later be cut back by Commit, which is what tells the two allocation patterns apart.
void * AllocQwords(int qwords, bool committable);
void CommitQwords(void * base, int usedQwords);

template<typename T>
constexpr int QwordsFor(const int count)
{
    const size_t bytes = static_cast<size_t>(count) * sizeof(T);
    return static_cast<int>((bytes + 15u) / 16u);
}

template<typename T>
T * TypedAlloc(const int count, const bool committable)
{
    // The chain hands out qword-aligned blocks and nothing more: the base is 64-byte aligned
    // and every allocation is a whole number of qwords, so a type wanting more alignment than
    // a qword is one the chain cannot place. Caught here rather than as a DMA fault later.
    static_assert(alignof(T) <= 16, "cmdbuf::Alloc cannot align this type");

    PS2_Assert(count > 0);
    void * const mem = AllocQwords(QwordsFor<T>(count), committable);

    PS2_AssertMsg((reinterpret_cast<std::uintptr_t>(mem) & (alignof(T) - 1u)) == 0,
                  "cmdbuf::Alloc handed back a block this type cannot use!");
    return static_cast<T *>(mem);
}
} // namespace detail

// Qwords an allocation of 'count' objects consumes: the payload rounded up to whole qwords,
// plus its tag. This is the figure to hand Reserve, together with whatever the caller will
// append after it.
template<typename T>
constexpr int CalcAllocCost(const int count)
{
    return detail::QwordsFor<T>(count) + kAllocOverheadQwords;
}

// Room for exactly 'count' objects, for a caller that knows the size before it writes anything.
// Nothing to give back, so Commit on one of these asserts.
//
// Rounds up to whole qwords, so a type smaller than a qword may leave a pad element at the end -
// transferred, never read.
template<typename T>
T * Alloc(const int count)
{
    return detail::TypedAlloc<T>(count, /*committable=*/false);
}

// Room for up to 'count' objects, for a gather that only knows its real size when it finishes.
// **Must be followed by Commit**, which cuts the block back to what was written; until then the
// write cursor sits above the whole worst case and nothing else may allocate.
template<typename T>
T * AllocMax(const int count)
{
    return detail::TypedAlloc<T>(count, /*committable=*/true);
}

// Cuts the most recent AllocMax back to 'usedCount', in the units it was made in.
//
// 'base' must still be the top of the chain - this moves the write cursor back down to where the
// data ends, so nothing may have been appended since - and must have come from AllocMax. Both
// are asserted.
template<typename T>
void Commit(T * const base, const int usedCount)
{
    PS2_Assert(usedCount >= 0);
    detail::CommitQwords(base, detail::QwordsFor<T>(usedCount));
}

// --------------------------------------------------------------------------------------------
// Submission
// --------------------------------------------------------------------------------------------

// Submits everything built since the last Kick() as a chain of its own: terminates the segment
// with a trailing FLUSH so a DMA wait covers the VU runs and their XGKICKs, arms the GS fence
// behind it, writes the data cache back and kicks it at VIF1. Does nothing when nothing is new.
//
// **Fire and forget**, which is what lets rs::EndFrame leave a frame drawing while the EE builds
// the next. It does wait for an *earlier* kick nothing has fenced - one chain at a time on the
// channel, one frame at a time at the GS.
//
// Segment-at-a-time rather than whole-buffer because the write cursor never goes back: each kick
// sends the slice the last one did not, with the terminator written at the cursor between them.
void Kick();

// Blocks until the chain the last Kick() sent has been drawn: the DMA transfer complete, the
// microprograms finished and their XGKICKs delivered (the terminator's FLUSH), and the GS done
// rasterising all of it (the FINISH the terminator arms). Returns immediately when nothing is
// outstanding.
//
// The frame fence. The GS raises a single CSR bit and so carries only one at a time, which is all
// one frame of latency needs: Kick waits any earlier chain before submitting and rs retires the
// previous frame before kicking the next, so the bit is armed and consumed in strict alternation.
// (Two frames of latency would need ps2gl's SIGNAL + INTC_GS handler, which can carry a frame id -
// a semaphore and an interrupt where this is a load, plus an IMR re-arm quirk.)
void WaitIdle();

// True while a Kick has gone out that nothing has fenced - the GS is still drawing an earlier
// frame, so anything about to overwrite what it reads (VRAM a draw samples, a CLUT, a texture's
// pixels, the half it was built in) must WaitIdle() first.
bool KickInFlight();

// The half being built, and the one the next BeginFrame swaps to.
int CurrentHalf();
int NextHalf();

// Strip mode's EndFrame in place of Kick (hi_res.h): terminates the frame's chain - one segment,
// nothing kicked before it - and writes it back, without sending it. Returns its first tag, which
// the pass engine replays from.
const void * CloseForReplay();

// Strip mode's EndFrame for a frame it throws away: nothing sends it, and BeginFrame may rewind
// the half.
void AbandonFrame();

#if PS2_QUAKE_DEBUG
// Installed by the renderer, called when a wait gives up, just after the pipeline registers are
// dumped. Those say *that* the pipeline is stuck; only the renderer can say what its
// microprograms were building when it happened, so it adds that here.
using HangReportFn = void (*)();
void SetHangReportHook(HangReportFn hook);
#endif // PS2_QUAKE_DEBUG

// Kick + WaitIdle, for a caller that needs what is built so far to have reached the GS before it
// changes something those draws depend on - an upload into evicted VRAM, a lightmap atlas
// rewrite, a CLUT refresh. Returns false if there was nothing to drain. The wait covers the GS as
// well as the transfer, so on return every side effect the frame asked for has landed.
//
// Does **not** rewind: the pipeline empties, but everything built stays where it is and every
// pointer into it stays good - which is what lets a draw's vertex data outlive its submission.
// The chain is rewound at BeginFrame and by DrainBeforeWorldLoad, and Reserve's overflow moves to
// the other half; nothing else starts a new one.
bool Drain();

// The interlock that lets the halves live in the loader's lump scratch: waits for anything in
// flight - the GS included, since a frame left drawing is still reading out of a half - and
// abandons whatever is half-built, because the memory underneath is about to become the .bsp lump
// staging buffer. Called from LoadBrushModel before it claims the scratch.
//
// The halves stay lent to the loader until EndWorldLoad: no frame may begin in between, and
// BeginFrame asserts it. A frame built then writes its chain over the lumps being parsed. Draws
// that can happen during a load, such as the loading screen, check LentToWorldLoad first.
void DrainBeforeWorldLoad();

// Hands the halves back once the .bsp parse is done with its scratch (BspFileReader::Close).
void EndWorldLoad();

// Whether the halves are lent to the world loader: between DrainBeforeWorldLoad and EndWorldLoad.
bool LentToWorldLoad();

// --------------------------------------------------------------------------------------------
// Debug counters
// --------------------------------------------------------------------------------------------

#if PS2_QUAKE_PROFILE
// Most bytes either half has ever held, against kHalfBytes. The two together are what
// says whether the capacity is right.
u32 PeakBytes();

// Bytes the frame just finished built, counting what came before an overflow. Against
// kHalfBytes this is the number that says whether a frame fits a half - PeakBytes() only
// ever reports what one half held at once, which is the same thing until the day it overflows.
u32 BytesLastFrame();

// Chains kicked, and overflows into the other half, during the frame just finished. One kick and
// no overflow is the good case; one every frame means the capacity is too small. (Still called
// drains, and chainDrains in the frame log, from when an overflow waited for the GS.)
int KicksLastFrame();
int EmergencyDrainsLastFrame();
#endif // PS2_QUAKE_PROFILE

// --------------------------------------------------------------------------------------------
// GPU sampler (PS2_QUAKE_GPU_SAMPLER: debug and profiling builds, never a release)
// --------------------------------------------------------------------------------------------
//
// GsWait says how long the EE waited for the GS and VU1, not what it waited *on*. The sampler
// answers that: on every pass of WaitIdle's two spins it reads what holds the chain up and
// charges the cycles since the last pass to it (doom3-bfg-ps2's, dma.cpp). In priority order:
//
//   Vu      VPU-STAT.VBS1 and not VGW1: a microprogram is running.
//   Gs      VU1 stalled on its XGKICK (VGW1), VIF1 waiting on the GIF for a FLUSH or DIRECT
//           (VIF1_STAT.VGW), or the GIF still taking a PATH1 packet: the GS is what is slow.
//   Direct  the GIF busy on PATH2 or PATH3: the 2D blocks, the clear, a texture upload. The
//           texture uploads' own wait (gs::UploadTexture) is charged here too.
//   Vif     none of those, but VIF1 is not idle or the DMA is still running: unpacks, tags.
//   Tail    all of them idle, the GS finishing its last primitives before FINISH.
//
// Only what the EE waits for is seen. With ps2_gs_latency on and the world kicked early, most of a
// frame's GPU work overlaps the EE's and never reaches a wait, so whole chains need
// ps2_gs_serial 1 (render_system.h). And the split means something on a console only: PCSX2
// finishes VU1 at once and reports no GIF path, so it charges nearly everything to Vif.
//
// The VU counts are the triangle program's (vu1.h kVuCountsAddr), read and zeroed after each
// wait, when VU1 is idle. PCSX2 counts exactly what a console does, which is what lets a fit of
// a console's Vu time against them (vu_fit.py) price each kind of work.
#if PS2_QUAKE_GPU_SAMPLER && !PS2_QUAKE_PROFILE
#error "PS2_QUAKE_GPU_SAMPLER needs PS2_QUAKE_PROFILE: the frame log is where its numbers go."
#endif

#if PS2_QUAKE_GPU_SAMPLER
enum class GpuState : u8
{
    Vu,
    Gs,
    Direct,
    Vif,
    Tail,
    Count
};

constexpr int kNumGpuStates = static_cast<int>(GpuState::Count);

struct GpuStats
{
    u64 cycles[kNumGpuStates]; // EE cycles charged to each state
    u32 waits;                 // WaitIdle calls that found a chain in flight
    u32 samples;               // passes of the spins

    // The triangle program's counts (textured_triangles.vusl's Counts).
    u32 vuSlow;     // triangles that took the slow path: a corner past the guard band, or the warp
    u32 vuRejected; // slow-path triangles dropped whole, their corners sharing an outside plane
    u32 vuFanned;   // triangles the clipper's fans sent in place of the slow ones
    u32 vuCulled;   // keyframe back faces dropped
};

// Everything since the last call, and starts again from zero. The frame log takes it once a
// frame, so each row has its own frame's share.
GpuStats TakeGpuStats();

// Charges a wait the EE timed itself to the Direct state: gs::UploadTexture's PATH3 transfer,
// which no chain carries.
void NoteDirectWait(CpuCycles cycles);

// Zeroes the triangle program's counts in VU1 memory. With VU1 and the DMA idle only: once at
// vu1::Init, since VU memory comes up holding whatever was there.
void ClearVuCounts();
#endif // PS2_QUAKE_GPU_SAMPLER

} // namespace ps2::cmdbuf
