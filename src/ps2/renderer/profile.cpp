/* ================================================================================================
 * File: profile.cpp
 * Brief: Profile events shared by more than one renderer source file, and the frame log's rows:
 *        which columns a row has and where each value comes from (the file itself is
 *        debug/frame_log.cpp's).
 *
 * This source code is released under the GNU GPL v2 license.
 * ================================================================================================ */

#include "ps2/common.h"
#include "ps2/renderer/profile.h"
#include "ps2/debug/engine_profile.h"
#include "ps2/renderer/render_system.h"
#include "ps2/renderer/cmd_buffer.h"
#include "ps2/renderer/lightmap.h"
#include "ps2/renderer/vu1.h"
#include "ps2/renderer/vram.h"
#include "ps2/renderer/gs.h" // GetPresentClock
#include "ps2/renderer/view.h"
#include "ps2/renderer/hi_res.h"
#include "ps2/audio/sound_hold.h" // SubmitFreeBytes, DeviceRingBytes
#include "ps2/fs/async_io.h"       // TakeFrameStats
#include "ps2/debug/frame_log.h"

#include <cstdio>

namespace ps2::prof_evt {

PS2_PROFILE_DEFINE_EVENT(Frame,      "Frame",       kScreenOverlay, 0);
PS2_PROFILE_DEFINE_EVENT(VSync,      "VSync",       kScreenOverlay, 1);
PS2_PROFILE_DEFINE_EVENT(GsWait,     "GsWait",      kScreenOverlay, 2);
PS2_PROFILE_DEFINE_EVENT(DmaSend,    "DmaSend",     kScreenOverlay, 3);
PS2_PROFILE_DEFINE_EVENT(DmaFlush,   " CacheFlsh",  kScreenOverlay, 4);
PS2_PROFILE_DEFINE_EVENT(View,       "View",        kScreenOverlay, 5);
PS2_PROFILE_DEFINE_EVENT(World,      "World",       kScreenOverlay, 6);
PS2_PROFILE_DEFINE_EVENT(Vis,        "Vis",         kScreenOverlay, 7);
PS2_PROFILE_DEFINE_EVENT(MarkLeaves, " Leaves",     kScreenOverlay, 8);
PS2_PROFILE_DEFINE_EVENT(BspWalk,    " BspWalk",    kScreenOverlay, 9);
PS2_PROFILE_DEFINE_EVENT(LmChain,    "  LmChain",   kScreenOverlay, 10);
PS2_PROFILE_DEFINE_EVENT(TexChains,  "TexChains",   kScreenOverlay, 11);
PS2_PROFILE_DEFINE_EVENT(LmChains,   "LmChains",    kScreenOverlay, 12);
PS2_PROFILE_DEFINE_EVENT(Entities,   "Entities",    kScreenOverlay, 13);
PS2_PROFILE_DEFINE_EVENT(EntCull,    " Cull",       kScreenOverlay, 14);
PS2_PROFILE_DEFINE_EVENT(EntShade,   " Shade",      kScreenOverlay, 15);
PS2_PROFILE_DEFINE_EVENT(EntColorLUT," ColorLUT",   kScreenOverlay, 16);
PS2_PROFILE_DEFINE_EVENT(EntGeom,    " Geom",       kScreenOverlay, 17);
PS2_PROFILE_DEFINE_EVENT(EntShadow,  " Shadow",     kScreenOverlay, 18);
PS2_PROFILE_DEFINE_EVENT(EntBrush,   " Brush",      kScreenOverlay, 19);
PS2_PROFILE_DEFINE_EVENT(Particles,  "Particles",   kScreenOverlay, 20);
PS2_PROFILE_DEFINE_EVENT(AlphaSurfs, "AlphaSurfs",  kScreenOverlay, 21);
PS2_PROFILE_DEFINE_EVENT(TurbSurfs,  " TurbSurfs",  kScreenOverlay, 22);
PS2_PROFILE_DEFINE_EVENT(Sky,        "Sky",         kScreenOverlay, 23);
PS2_PROFILE_DEFINE_EVENT(Ui,         "Ui",          kScreenOverlay, 24);
PS2_PROFILE_DEFINE_EVENT(Overlay,    "Overlay",     kScreenOverlay, 25);
PS2_PROFILE_DEFINE_EVENT(Sound,      "Sound",       kScreenOverlay, 26);
PS2_PROFILE_DEFINE_EVENT(Server,     "Server",      kScreenOverlay, 27);
PS2_PROFILE_DEFINE_EVENT(ClParse,    "ClParse",     kScreenOverlay, 28);
PS2_PROFILE_DEFINE_EVENT(ClScene,    "ClScene",     kScreenOverlay, 29);
PS2_PROFILE_DEFINE_EVENT(SndMix,     "SndMix",      kScreenOverlay, 30);
PS2_PROFILE_DEFINE_EVENT(FsIo,       "FsIo",        kScreenOverlay, 31);
PS2_PROFILE_DEFINE_EVENT(Music,      "Music",       kScreenOverlay, 32);
PS2_PROFILE_DEFINE_EVENT(Input,      "Input",       kScreenOverlay, 33);
PS2_PROFILE_DEFINE_EVENT(Cinematic,  "Cinematic",   kScreenOverlay, 34);

} // namespace ps2::prof_evt

// ------------------------------------------------------------------------------------------------
// Engine probes (debug/engine_profile.h)
// ------------------------------------------------------------------------------------------------

#if PS2_QUAKE_PROFILE
namespace {

static ps2::debug::ProfileEvent * const s_engineEvents[PS2_PROF_SITE_COUNT] = {
    &ps2::prof_evt::Server,  // PS2_PROF_SERVER
    &ps2::prof_evt::ClParse, // PS2_PROF_CL_PARSE
    &ps2::prof_evt::ClScene, // PS2_PROF_CL_SCENE
    &ps2::prof_evt::SndMix,  // PS2_PROF_SND_MIX
    &ps2::prof_evt::FsIo,    // PS2_PROF_FS_IO
    &ps2::prof_evt::Cinematic, // PS2_PROF_CINEMATIC
};

static ps2::CpuCycles s_engineStart[PS2_PROF_SITE_COUNT];

} // namespace

extern "C" void PS2_ProfileBegin(const int site)
{
    s_engineStart[site] = ps2::ReadCycles();
}

extern "C" void PS2_ProfileEnd(const int site)
{
    ps2::debug::ProfileAccumulate(s_engineEvents[site],
                                  ps2::ReadCycles() - s_engineStart[site]);
}

extern "C" void PS2_FrameLogNoteOpen(const char * fileName)
{
    ps2::debug::FrameLogNoteOpen(fileName);
}
#endif // PS2_QUAKE_PROFILE

// ------------------------------------------------------------------------------------------------
// Frame log
// ------------------------------------------------------------------------------------------------

#if PS2_QUAKE_PROFILE
namespace ps2::debug {
namespace {

using flog::ColumnKind;

// The row, in order: the profile events as raw cycles, then the draw and system counters. The
// names are the columns the frame_log scripts read; FrameLogCapture fills them in this order.
constexpr flog::Column kColumns[] = {
    { "Frame",        ColumnKind::Cycles }, { "VSync",        ColumnKind::Cycles },
    { "GsWait",       ColumnKind::Cycles }, { "DmaSend",      ColumnKind::Cycles },
    { "DmaFlush",     ColumnKind::Cycles }, { "View",         ColumnKind::Cycles },
    { "World",        ColumnKind::Cycles }, { "Vis",          ColumnKind::Cycles },
    { "MarkLeaves",   ColumnKind::Cycles }, { "BspWalk",      ColumnKind::Cycles },
    { "LmChain",      ColumnKind::Cycles }, { "TexChains",    ColumnKind::Cycles },
    { "LmChains",     ColumnKind::Cycles }, { "Entities",     ColumnKind::Cycles },
    { "EntCull",      ColumnKind::Cycles }, { "EntShade",     ColumnKind::Cycles },
    { "EntColorLUT",  ColumnKind::Cycles }, { "EntGeom",      ColumnKind::Cycles },
    { "EntShadow",    ColumnKind::Cycles }, { "EntBrush",     ColumnKind::Cycles },
    { "Particles",    ColumnKind::Cycles }, { "AlphaSurfs",   ColumnKind::Cycles },
    { "TurbSurfs",    ColumnKind::Cycles }, { "Sky",          ColumnKind::Cycles },
    { "Ui",           ColumnKind::Cycles }, { "Overlay",      ColumnKind::Cycles },
    { "Sound",        ColumnKind::Cycles }, { "Server",       ColumnKind::Cycles },
    { "ClParse",      ColumnKind::Cycles }, { "ClScene",      ColumnKind::Cycles },
    { "SndMix",       ColumnKind::Cycles }, { "FsIo",         ColumnKind::Cycles },
    { "Music",        ColumnKind::Cycles }, { "Input",        ColumnKind::Cycles },
    { "Cinematic",    ColumnKind::Cycles },

    // view::DrawStats / rs::DrawStats
    { "nodes",        ColumnKind::Count  }, { "surfs",        ColumnKind::Count  },
    { "surfsAlpha",   ColumnKind::Count  }, { "surfsTurb",    ColumnKind::Count  },
    { "skyFaces",     ColumnKind::Count  }, { "tris",         ColumnKind::Count  },
    { "trisClipped",  ColumnKind::Count  }, { "trisCulled",   ColumnKind::Count  },
    { "clipNear",     ColumnKind::Count  }, { "clipNoNear",   ColumnKind::Count  },
    { "clipMixed",    ColumnKind::Count  }, { "clipFar",      ColumnKind::Count  },
    { "clipMaxV",     ColumnKind::Count  }, { "boxesCulled",  ColumnKind::Count  },
    { "batches",      ColumnKind::Count  }, { "entities",     ColumnKind::Count  },
    { "particles",    ColumnKind::Count  }, { "dlights",      ColumnKind::Count  },

    // lm::Stats
    { "lmAtlases",    ColumnKind::Count  }, { "lmStyle",      ColumnKind::Count  },
    { "lmDynamic",    ColumnKind::Count  }, { "lmRestore",    ColumnKind::Count  },

    // vram::Stats. Uploads are bursty around map transitions and each one that followed an
    // eviction also forced a GS drain, so these are the first thing to check against a
    // frame-time spike.
    { "vramUploads",  ColumnKind::Count  }, { "vramOomSyncs", ColumnKind::Count  },
    { "vramResident", ColumnKind::Count  },

    // The chain. It is built front to back across a whole frame and only moves to the other half
    // when it runs out, so chainKB against cmdbuf::kHalfBytes says whether the capacity is right,
    // and chainDrains says it was not: each is a mid-frame kick the frame didn't ask for.
    { "chainKB",      ColumnKind::Count  }, { "chainKicks",   ColumnKind::Count  },
    { "chainDrains",  ColumnKind::Count  },

    // Free bytes in audsrv's IOP ring (~106 ms, DeviceRingBytes) as the frame's SNDDMA_Submit
    // found it, before it topped the ring up; -1 while the output is held, -2 when the frame sent
    // nothing: the send before still out on the IOP (snd.cpp's submit thread), or, with
    // ps2_sound_async 0, held back behind a background read (DeferSubmit). On the submit thread
    // the reading is the last finished send's, one frame behind. In steady state it is what the
    // IOP played since the previous submit, so a frame that blocked shows how close the ring came
    // to running dry, which is when audsrv starts replaying its last tenth of a second
    // (sound_hold.h). Once it has run dry the reading is no longer monotonic (the read cursor
    // laps the write cursor), so a Frame longer than the ring is the certain sign; this column
    // shows the near misses.
    { "sndFree",      ColumnKind::Count  },

    // The background loader (fs/async_io.h): bytes it landed during the frame, and how many
    // requests were queued or running at the capture.
    { "aioBytes",     ColumnKind::Count  }, { "aioQ",         ColumnKind::Count  },

    // How long the sends committed since the last row waited in each of their two audsrv RPCs
    // (the slowest of each): the free-space query, whose reply sndFree is, and the play that
    // follows it. Either waits on the IOP while a file read is out there; the ring can run lower
    // than sndFree shows by as long as the play waits.
    { "sndQuery",     ColumnKind::Cycles }, { "sndPlay",      ColumnKind::Cycles },

    // Strip mode's passes since the last row (hires::TakeStats; zeros in the other modes): fields
    // started, passes sent, passes that found the one before still drawing (that strip tore),
    // passes skipped (held, or no frame yet), their kick-to-FINISH time summed and the longest,
    // and frames that took over the replay; then VSINTs and the HSINTs between the last two, GS
    // events the timer took because their interrupt never came, and the triangles the passes
    // skipped (per-strip culling), over all passes.
    { "hrFields",     ColumnKind::Count  }, { "hrPasses",     ColumnKind::Count  },
    { "hrLate",       ColumnKind::Count  }, { "hrSkipped",    ColumnKind::Count  },
    { "hrBusy",       ColumnKind::Cycles }, { "hrWorst",      ColumnKind::Cycles },
    { "hrAdopt",      ColumnKind::Count  }, { "hrVsyncs",     ColumnKind::Count  },
    { "hrLines",      ColumnKind::Count  }, { "hrRescue",     ColumnKind::Count  },
    { "hrCulled",     ColumnKind::Count  },

#if PS2_QUAKE_GPU_SAMPLER
    // cmdbuf::TakeGpuStats: the frame's GsWait split by what held the chain up (cmd_buffer.h),
    // the waits that found a chain in flight, and the triangle program's counts.
    { "gpuVu",        ColumnKind::Cycles }, { "gpuGs",        ColumnKind::Cycles },
    { "gpuDirect",    ColumnKind::Cycles }, { "gpuVif",       ColumnKind::Cycles },
    { "gpuTail",      ColumnKind::Cycles }, { "gpuWaits",     ColumnKind::Count  },
    { "vuSlow",       ColumnKind::Count  }, { "vuRejected",   ColumnKind::Count  },
    { "vuFanned",     ColumnKind::Count  }, { "vuCulled",     ColumnKind::Count  },
#endif // PS2_QUAKE_GPU_SAMPLER
};

constexpr u32 kNumColumns = static_cast<u32>(ArrayLength(kColumns));

// The Cycles columns at the head of the row, in kColumns' order.
static const ProfileEvent * const s_events[] = {
    &prof_evt::Frame,       &prof_evt::VSync,      &prof_evt::GsWait,    &prof_evt::DmaSend,
    &prof_evt::DmaFlush,    &prof_evt::View,       &prof_evt::World,     &prof_evt::Vis,
    &prof_evt::MarkLeaves,  &prof_evt::BspWalk,    &prof_evt::LmChain,   &prof_evt::TexChains,
    &prof_evt::LmChains,    &prof_evt::Entities,   &prof_evt::EntCull,   &prof_evt::EntShade,
    &prof_evt::EntColorLUT, &prof_evt::EntGeom,    &prof_evt::EntShadow, &prof_evt::EntBrush,
    &prof_evt::Particles,   &prof_evt::AlphaSurfs, &prof_evt::TurbSurfs, &prof_evt::Sky,
    &prof_evt::Ui,          &prof_evt::Overlay,    &prof_evt::Sound,     &prof_evt::Server,
    &prof_evt::ClParse,     &prof_evt::ClScene,    &prof_evt::SndMix,    &prof_evt::FsIo,
    &prof_evt::Music,       &prof_evt::Input,      &prof_evt::Cinematic,
};

constexpr u32 kNumEvents = static_cast<u32>(ArrayLength(s_events));

static u32  s_frameIndex  = 0;
static bool s_startFailed = false; // until the cvar goes back to 0: one warning, not one a frame

static const cvar_t * s_frameLog = nullptr;

// Files opened since the last row, named in the log as they open. A file opened while a level
// runs is a synchronous read inside whatever frame asked for it, and without a name the log can
// only show the spike. Loading a map opens hundreds: past kMaxOpenNotes in a row only the count
// is kept, which bounds what a load appends.
constexpr int kMaxOpenNotes = 16;
static int s_openCount = 0; // including the ones past the limit

void Finish()
{
    // The vsync wait's worst wake latency over the run (gs.h): the DISPFB write has to land inside
    // the blanking interval, about 1500 us. Once a run, so the formatting is fine here.
    const ps2::gs::PresentClock & clock = ps2::gs::GetPresentClock();
    char text[96];
    std::snprintf(text, sizeof(text), "present: worst stamp-to-DISPFB %u us over %u presents",
                  static_cast<unsigned>((static_cast<u64>(clock.worstWriteTicks) * 1000000u) / ps2::gs::kPresentTicksPerSec),
                  static_cast<unsigned>(clock.frames));
    flog::Note(flog::NoteKind::Text, s_frameIndex, text);

    // The End record lets the reader tell a completed capture from one cut short.
    flog::Stop(s_frameIndex);
    s_openCount = 0;
}

// Cycles to microseconds, for a note's text: the rows carry raw cycles, which the decoder converts.
// Cold - once a log - so the 64-bit divide (a libgcc call on the R5900) is fine.
u32 CyclesToMicrosec(const u32 cycles)
{
    const u32 perMillisec = ps2::debug::ProfileCyclesPerMillisec();
    if (perMillisec == 0)
    {
        return 0;
    }
    return static_cast<u32>((static_cast<u64>(cycles) * 1000u) / perMillisec);
}

// Follows ps2_frame_log: starts the log when it goes on, finishes it when it goes off. Returns
// whether the log is running. A float compare when nothing changes.
bool SyncWithCvar()
{
    if (s_frameLog == nullptr)
    {
        s_frameLog = Cvar_Get("ps2_frame_log", "0", 0); // <-- ENABLE FRAME LOG HERE
    }

    if (s_frameLog->value == 0.0f)
    {
        if (flog::Active())
        {
            Finish();
        }
        s_startFailed = false;
        return false;
    }

    if (flog::Active())
    {
        return true;
    }
    if (s_startFailed || !flog::Start(kColumns, kNumColumns))
    {
        s_startFailed = true;
        return false;
    }

    // What the columns mean beyond their names; the decoder adds that timings are microseconds.
    char text[160];
    std::snprintf(text, sizeof(text),
                  "sndFree is the free bytes of audsrv's %d-byte ring at the frame's submit; -1 held, -2 sent nothing (the last send still out, or held back behind a read)",
                  ps2::audio::DeviceRingBytes());
    flog::Note(flog::NoteKind::Text, s_frameIndex, text);
    flog::Note(flog::NoteKind::Text, s_frameIndex,
               "aioBytes is what the background loader landed during the frame; aioQ its requests in flight at the capture");
    flog::Note(flog::NoteKind::Text, s_frameIndex,
               "sndQuery and sndPlay are the slowest free-space and play RPCs of the sends finished since the last row, in microseconds");
    flog::Note(flog::NoteKind::Text, s_frameIndex,
               "logBusy: a frame-log flush was being written at the capture; logFlush: one started since the row before");
    std::snprintf(text, sizeof(text),
                  "hrFields..hrAdopt are strip mode's passes (hi_res.h); hrBusy and hrWorst in microseconds, against a strip budget of %u us",
                  ps2::hires::Running() ? CyclesToMicrosec(ps2::hires::StripBudgetCycles()) : 0u);
    flog::Note(flog::NoteKind::Text, s_frameIndex, text);
    flog::Note(flog::NoteKind::Text, s_frameIndex,
               "hrCulled is the triangles per-strip culling kept out of the passes since the last row (ps2_hires_cull), against tris times the passes a frame");
#if PS2_QUAKE_GPU_SAMPLER
    flog::Note(flog::NoteKind::Text, s_frameIndex,
               "gpuVu..gpuTail split GsWait by what held the chain up (cmd_buffer.h); on a console only, PCSX2 charges nearly all of it to gpuVif");
    flog::Note(flog::NoteKind::Text, s_frameIndex,
               "vuSlow vuRejected vuFanned vuCulled are the triangle program's counts: slow-path triangles, those of them dropped whole (corners sharing an outside plane), fan triangles sent, back faces culled");
    flog::Note(flog::NoteKind::Text, s_frameIndex,
               "FLOG#seg rows name the GPU measuring mode from that frame on (ps2_gs_serial, ps2_gs_nofill; in strip mode ps2_hires_cull for the second)");
#endif // PS2_QUAKE_GPU_SAMPLER
    return true;
}

Q_ALWAYS_INLINE u32 AsU32(const int value)
{
    return static_cast<u32>(value);
}

} // namespace

void FrameLogCapture()
{
    if (!SyncWithCvar())
    {
        return;
    }

    ++s_frameIndex;

    // Opens past the per-row limit, counted only, charged to this row as the named ones were.
    if (s_openCount > kMaxOpenNotes)
    {
        flog::NoteCount(flog::NoteKind::OpensSkipped, s_frameIndex, static_cast<u32>(s_openCount - kMaxOpenNotes));
    }
    s_openCount = 0;

    // Written in place: the row is the appender's bytes, no copy of a sample in between. Dropped
    // (both halves taken) is counted, and the decoder says how much at the next record.
    u32 * const row = flog::ReserveRow(s_frameIndex, flog::RowFlags());
    if (row == nullptr)
    {
        return;
    }

    u32 * v = row;
    for (u32 i = 0; i < kNumEvents; ++i)
    {
        *v++ = s_events[i]->lastFrameCycles;
    }

    // All of these still hold the finished frame's values here: the view counters are cleared at
    // the top of view::RenderFrame, the submission counters by rs::BeginFrame and the lightmap
    // ones by lm::BeginFrame, none of which has run yet for the new frame.
    const view::DrawStats & d = view::GetStats();
    const rs::DrawStats &   r = rs::GetStats();
    *v++ = AsU32(d.nodesWalked);
    *v++ = AsU32(d.surfaces);
    *v++ = AsU32(d.surfacesAlpha);
    *v++ = AsU32(d.surfacesTurb);
    *v++ = AsU32(d.skyFaces);
    *v++ = AsU32(r.trisDrawn);
    *v++ = AsU32(r.trisClipped);
    *v++ = AsU32(r.trisCulled);
    *v++ = AsU32(r.trisClipNearOnly);
    *v++ = AsU32(r.trisClipNoNear);
    *v++ = AsU32(r.trisClipMixed);
    *v++ = AsU32(r.trisClipFar);
    *v++ = AsU32(r.clipMaxVerts);
    *v++ = AsU32(d.boxesCulled);
    *v++ = AsU32(r.drawBatches);
    *v++ = AsU32(d.entities);
    *v++ = AsU32(r.particles);
    *v++ = AsU32(d.dlights);

    const lm::Stats & l = lm::GetStats();
    *v++ = AsU32(l.atlases);
    *v++ = AsU32(l.styleUpdates);
    *v++ = AsU32(l.dynamicUpdates);
    *v++ = AsU32(l.restoreUpdates);

    const vram::Stats vs = vram::GetStats();
    *v++ = AsU32(vs.uploadsThisFrame);
    *v++ = AsU32(vs.oomSyncsThisFrame);
    *v++ = AsU32(vs.residentTextures);

    // cmdbuf::EndFrame has not run for the new frame either, so these are still the finished
    // frame's. Rounded to KB because the interesting comparison is against a half, which is
    // cmdbuf::kHalfBytes.
    *v++ = cmdbuf::BytesLastFrame() / 1024u;
    *v++ = AsU32(cmdbuf::KicksLastFrame());
    *v++ = AsU32(cmdbuf::EmergencyDrainsLastFrame());

    // The finished frame's SNDDMA_Submit (S_Update runs after SCR_UpdateScreen's rollover, so its
    // reading belongs to the row being captured here).
    *v++ = AsU32(ps2::audio::SubmitFreeBytes());

    const ps2::aio::Stats aio = ps2::aio::TakeFrameStats();
    *v++ = aio.bytesLanded;
    *v++ = aio.queueDepth;

    u32 queryCycles = 0;
    u32 playCycles  = 0;
    ps2::audio::TakeSubmitTimes(queryCycles, playCycles);
    *v++ = queryCycles;
    *v++ = playCycles;

    const ps2::hires::Stats strips = ps2::hires::TakeStats();
    *v++ = strips.fields;
    *v++ = strips.passes;
    *v++ = strips.late;
    *v++ = strips.skipped;
    *v++ = strips.busyCycles;
    *v++ = strips.worstCycles;
    *v++ = strips.adoptions;
    *v++ = strips.vsyncs;
    *v++ = strips.fieldLines;
    *v++ = strips.rescues;
    *v++ = strips.culledTris;

#if PS2_QUAKE_GPU_SAMPLER
    // Every wait since the last row: the frame's own (a texture fence, an overflow, the world's
    // kick) and the one that retired the frame before, at this frame's BeginFrame - the same
    // waits the GsWait column above was charged with.
    const cmdbuf::GpuStats gpu = cmdbuf::TakeGpuStats();
    for (int i = 0; i < cmdbuf::kNumGpuStates; ++i)
    {
        *v++ = static_cast<u32>(gpu.cycles[i]);
    }
    *v++ = gpu.waits;
    *v++ = gpu.vuSlow;
    *v++ = gpu.vuRejected;
    *v++ = gpu.vuFanned;
    *v++ = gpu.vuCulled;
#endif // PS2_QUAKE_GPU_SAMPLER

    PS2_AssertMsg(static_cast<u32>(v - row) == kNumColumns, "Frame log row doesn't match its columns!");
    flog::CommitRow();
}

void FrameLogUpdate()
{
    if (SyncWithCvar())
    {
        flog::Update();
    }
}

void FrameLogFinish()
{
    if (flog::Active())
    {
        Finish();
    }
}

static void NoteFile(const flog::NoteKind kind, const char * const fileName)
{
    if (!SyncWithCvar())
    {
        return;
    }

    // The row the note is charged to: the frame being measured now, which FrameLogCapture will
    // number one past the last row it wrote.
    if (s_openCount < kMaxOpenNotes)
    {
        flog::Note(kind, s_frameIndex + 1, (fileName != nullptr) ? fileName : "?");
    }
    ++s_openCount;
}

void FrameLogNoteOpen(const char * fileName)
{
    NoteFile(flog::NoteKind::Open, fileName);
}

void FrameLogNoteReady(const char * fileName)
{
    NoteFile(flog::NoteKind::Ready, fileName);
}

void FrameLogMarkMap(const char * mapName)
{
    if (SyncWithCvar())
    {
        flog::Note(flog::NoteKind::Map, s_frameIndex, (mapName != nullptr) ? mapName : "?");
    }
}

void FrameLogMarkSegment(const char * label)
{
    if (SyncWithCvar())
    {
        flog::Note(flog::NoteKind::Segment, s_frameIndex, (label != nullptr) ? label : "?");
    }
}

} // namespace ps2::debug
#endif // PS2_QUAKE_PROFILE
