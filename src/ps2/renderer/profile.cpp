/* ================================================================================================
 * File: profile.cpp
 * Brief: Profile events shared by more than one renderer source file.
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
#include "ps2/renderer/hi_res.h"
#include "ps2/renderer/view.h"
#include "ps2/audio/sound_hold.h" // SubmitFreeBytes, DeviceRingBytes
#include "ps2/fs/async_io.h"       // TakeFrameStats

#include <cstdio>

#include <cstdarg>

#if PS2_QUAKE_FRAME_LOG_FILE
#include "ps2/system/iop_boot.h" // SyncGameDataDevice, DebugOutputGamedir
#include <fcntl.h>
#include <unistd.h>
#endif // PS2_QUAKE_FRAME_LOG_FILE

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

// Frames per dump. At 30-60fps this is a batch every one to two seconds, which
// keeps the hitch the dump causes rare while still bounding the buffer. Sized
// against the cost of the dump itself: one printf per row, each a round trip to
// the IOP, so a batch is tens of milliseconds no matter how it is arranged.
constexpr int kBatchFrames = 64;

// Columns taken from the profile registry, in header order.
constexpr int kNumEvents = 35;

// One frame's sample. Timings are held as raw cycles and converted at dump time,
// so capture stays a load and a store per field.
struct FrameSample
{
    u32 frameIndex;
    u32 cycles[kNumEvents];

    // view::DrawStats/rs::DrawStats
    int nodes, surfs, surfsAlpha, surfsTurb, skyFaces;
    int tris, trisClipped, trisCulled, boxesCulled;
    int trisClipNearOnly, trisClipNoNear, trisClipMixed, trisClipFar, clipMaxVerts;
    int batches, entities, particles, dlights;

    // lm::Stats
    int lmAtlases, lmStyle, lmDynamic, lmRestore;

    // vram::Stats. Uploads are bursty around map transitions and each one that
    // followed an eviction also forced a GS drain, so these are the first thing
    // to check against a frame-time spike.
    int vramUploads, vramOomSyncs, vramResident;

    // chain counters. The chain is built front to back across a whole frame and
    // only moves to the other half when it runs out, so chainKB against
    // cmdbuf::kHalfBytes is what says whether the capacity is right - and
    // chainDrains is what says it was not: every one of those is a mid-frame kick
    // the frame did not ask for (it was a full pipeline stall until the overflow
    // stopped waiting for the GS). chainKicks is the number this refactor exists
    // to bring down.
    int chainKB, chainKicks, chainDrains;

    // Free bytes in audsrv's IOP ring (~106 ms, DeviceRingBytes) as the frame's SNDDMA_Submit found
    // it, before it topped the ring up; -1 while the output is held, -2 when the frame sent nothing:
    // the send before still out on the IOP (snd.cpp's submit thread), or, with ps2_sound_async 0,
    // held back behind a background read (DeferSubmit). On the submit thread the reading is the
    // last finished send's, one frame behind. In steady state it is what the
    // IOP played since the previous submit, so a frame that blocked shows how close the ring came to
    // running dry, which is when audsrv starts replaying its last tenth of a second (sound_hold.h).
    // Once it has run dry the reading is no longer monotonic (the read cursor laps the write cursor),
    // so a Frame longer than the ring is the certain sign; this column shows the near misses.
    int sndFree;

    // The background loader (fs/async_io.h): bytes it landed during the frame, and how many
    // requests were queued or running at the capture.
    int aioBytes, aioQ;

    // How long the sends committed since the last row waited in each of their two audsrv RPCs
    // (the slowest of each): the free-space query, whose reply sndFree is, and the play that
    // follows it. Either waits on the IOP while a file read is out there; the ring can run lower
    // than sndFree shows by as long as the play waits.
    u32 sndQueryCycles, sndPlayCycles;

    // Strip mode's passes since the last row (hires::TakeStats; zeros in the other modes): fields
    // started, passes sent, passes that found the one before still drawing (that strip tore),
    // passes skipped (held, or no frame yet), their kick-to-FINISH time summed and the longest,
    // and frames that took over the replay.
    u32 hrFields, hrPasses, hrLate, hrSkipped, hrBusyCycles, hrWorstCycles, hrAdoptions;
    u32 hrVsyncs, hrLines; // VSINTs, and the HSINTs between the last two
    u32 hrRescues;         // GS events the timer took because their interrupt never came
    u32 hrCulled;          // triangles the passes skipped (per-strip culling), over all passes

#if PS2_QUAKE_GPU_SAMPLER
    // cmdbuf::TakeGpuStats: the frame's GsWait split by what held the chain up (cmd_buffer.h),
    // the waits that found a chain in flight, and the triangle program's counts.
    u32 gpuCycles[cmdbuf::kNumGpuStates];
    u32 gpuWaits;
    u32 vuSlow, vuRejected, vuFanned, vuCulled;
#endif // PS2_QUAKE_GPU_SAMPLER
};

static FrameSample s_samples[kBatchFrames];
static int  s_count      = 0;
static u32  s_frameIndex = 0;
static bool s_skipNext   = false; // the frame a dump landed in is not representative
static bool s_headerDone = false;

static const cvar_t * s_frameLog = nullptr;

// Files opened since the last dump, written out with it. A file opened while a level runs is a
// synchronous read inside whatever frame asked for it, and without a name the log can only show
// the spike. Loading a map opens hundreds; past the buffer only the count is kept.
constexpr int kMaxOpenNotes = 16;

struct OpenNote
{
    u32          frameIndex;
    const char * kind; // "open" or "ready"
    char         name[MAX_QPATH];
};

static OpenNote s_openNotes[kMaxOpenNotes];
static int s_openCount = 0; // including the ones past the buffer

// Cycles to microseconds. Cold - only runs at dump time, so the 64-bit divide
// (a libgcc call on the R5900) is fine; it is what the capture path exists to avoid.
u32 ToMicrosec(u32 cycles)
{
    const u32 perMillisec = ps2::debug::ProfileCyclesPerMillisec();
    if (perMillisec == 0)
    {
        return 0;
    }
    return static_cast<u32>((static_cast<u64>(cycles) * 1000u) / perMillisec);
}

// Everything the frame log writes goes through Emit, and each dump ends with Commit. Emit prints
// straight to stdout - the PCSX2 emulog's path - one call per row, as ever. With
// PS2_QUAKE_FRAME_LOG_FILE (profile.h) a dump is built here instead and goes out at Commit: to
// stdout as one write, and appended to <gamedir>/frame_log.txt with one open, write and close.
// That is how a capture gets off a console, which has no stdout anyone reads; ps2_logfile can't
// carry it, since every console print it copies is a USB write inside the frames being measured.
void Emit(const char * format, ...) Q_PRINTF_FUNC(1, 2);

#if PS2_QUAKE_FRAME_LOG_FILE

// A dump: a 64-frame batch at a few hundred characters a row, its open notes and the header.
constexpr int kOutBytes = 64 * 1024;
static char s_out[kOutBytes];
static int  s_outUsed    = 0;
static bool s_outStarted = false; // the first dump of a run truncates the file
static bool s_outFailed  = false; // and one that fails to write turns it off for the run

void Emit(const char * format, ...)
{
    const int room = kOutBytes - s_outUsed;
    if (room <= 1)
    {
        return;
    }

    va_list args;
    va_start(args, format);
    const int n = std::vsnprintf(s_out + s_outUsed, static_cast<size_t>(room), format, args);
    va_end(args);

    if (n > 0)
    {
        s_outUsed += (n < room) ? n : (room - 1);
    }
}

void Commit()
{
    if (s_outUsed == 0)
    {
        return;
    }

    std::fputs(s_out, stdout);

    // A disc build has nowhere to write it on a console (ps2::sys::DebugOutputGamedir).
    const char * const dir = ps2::sys::DebugOutputGamedir();
    if (dir == nullptr)
    {
        s_outFailed = true;
    }

    if (!s_outFailed)
    {
        char path[MAX_OSPATH];
        std::snprintf(path, sizeof(path), "%s/frame_log.txt", dir);

        const int flags = s_outStarted ? O_WRONLY : (O_WRONLY | O_CREAT | O_TRUNC);
        const int fd    = open(path, flags, 0666);
        bool written    = (fd >= 0);
        if (fd >= 0)
        {
            written = (lseek(fd, 0, SEEK_END) >= 0) && (write(fd, s_out, static_cast<size_t>(s_outUsed)) == s_outUsed);
            // A successful close on USB/HDD returns the iomanX slot, not 0 (see ps2-platform.md).
            written = (close(fd) >= 0) && written;
            written = (ps2::sys::SyncGameDataDevice() == 0) && written;
        }
        s_outStarted = true;

        if (!written)
        {
            s_outFailed = true;
            std::printf("FLOG#note,writing %s failed; stdout only from here\n", path);
        }
    }

    s_outUsed = 0;
    s_out[0]  = '\0';
}

#else // !PS2_QUAKE_FRAME_LOG_FILE

void Emit(const char * format, ...)
{
    va_list args;
    va_start(args, format);
    std::vprintf(format, args);
    va_end(args);
}

void Commit()
{
}

#endif // PS2_QUAKE_FRAME_LOG_FILE

bool Enabled()
{
    if (s_frameLog == nullptr)
    {
        s_frameLog = Cvar_Get("ps2_frame_log", "0", 0); // <-- ENABLE FRAME LOG HERE
    }
    return s_frameLog->value != 0.0f;
}

// Writes every sample the batch holds and empties it. Callers decide whether a
// partial batch is worth writing; see FrameLogFlush and FrameLogFinish.
void WriteBatch()
{
    if (!s_headerDone)
    {
        s_headerDone = true;
        Emit("FLOG#hdr,frame,"
                    "Frame,VSync,GsWait,DmaSend,DmaFlush,View,World,Vis,MarkLeaves,BspWalk,LmChain,"
                    "TexChains,LmChains,Entities,EntCull,EntShade,EntColorLUT,EntGeom,EntShadow,EntBrush,"
                    "Particles,AlphaSurfs,TurbSurfs,Sky,Ui,Overlay,Sound,Server,ClParse,ClScene,SndMix,FsIo,Music,Input,Cinematic,"
                    "nodes,surfs,surfsAlpha,surfsTurb,skyFaces,tris,trisClipped,trisCulled,"
                    "clipNear,clipNoNear,clipMixed,clipFar,clipMaxV,"
                    "boxesCulled,batches,entities,particles,dlights,"
                    "lmAtlases,lmStyle,lmDynamic,lmRestore,"
                    "vramUploads,vramOomSyncs,vramResident,"
                    "chainKB,chainKicks,chainDrains,sndFree,aioBytes,aioQ,sndQuery,sndPlay,"
                    "hrFields,hrPasses,hrLate,hrSkipped,hrBusy,hrWorst,hrAdopt,hrVsyncs,hrLines,hrRescue,hrCulled"
#if PS2_QUAKE_GPU_SAMPLER
                    ",gpuVu,gpuGs,gpuDirect,gpuVif,gpuTail,gpuWaits,vuSlow,vuRejected,vuFanned,vuCulled"
#endif // PS2_QUAKE_GPU_SAMPLER
                    "\n");
        Emit("FLOG#note,timings are microseconds\n");
        Emit("FLOG#note,sndFree is the free bytes of audsrv's %d-byte ring at the frame's submit; -1 held, -2 sent nothing (the last send still out, or held back behind a read)\n",
             ps2::audio::DeviceRingBytes());
        Emit("FLOG#note,aioBytes is what the background loader landed during the frame; aioQ its requests in flight at the capture\n");
        Emit("FLOG#note,sndQuery and sndPlay are the slowest free-space and play RPCs of the sends finished since the last row, in microseconds\n");
        Emit("FLOG#note,hrFields..hrAdopt are strip mode's passes (hi_res.h); hrBusy and hrWorst in microseconds, against a strip budget of %u us\n",
             ps2::hires::Running() ? ToMicrosec(ps2::hires::StripBudgetCycles()) : 0u);
        Emit("FLOG#note,hrCulled is the triangles per-strip culling kept out of the passes since the last row (ps2_hires_cull), against tris times the passes a frame\n");
#if PS2_QUAKE_GPU_SAMPLER
        Emit("FLOG#note,gpuVu..gpuTail split GsWait by what held the chain up (cmd_buffer.h); on a console only, PCSX2 charges nearly all of it to gpuVif\n");
        Emit("FLOG#note,vuSlow vuRejected vuFanned vuCulled are the triangle program's counts: slow-path triangles, those of them dropped whole (corners sharing an outside plane), fan triangles sent, back faces culled\n");
        Emit("FLOG#note,FLOG#seg rows name the GPU measuring mode from that frame on (ps2_gs_serial, ps2_gs_nofill; in strip mode ps2_hires_cull for the second)\n");
#endif // PS2_QUAKE_GPU_SAMPLER
    }

    // Built into one buffer and written with a single printf: every call is a
    // round trip to the IOP, so a per-column printf would turn the dump from
    // one stretched frame into several. The timings go through a loop rather
    // than a fixed argument list so adding an event needs no changes here.
    for (int i = 0; i < s_count; ++i)
    {
        const FrameSample & s = s_samples[i];

        char line[768];
        int at = std::snprintf(line, sizeof(line), "FLOG,%u", s.frameIndex);

        for (int e = 0; e < kNumEvents && at > 0 && at < static_cast<int>(sizeof(line)); ++e)
        {
            at += std::snprintf(line + at, sizeof(line) - static_cast<size_t>(at),
                                ",%u", ToMicrosec(s.cycles[e]));
        }

        if (at > 0 && at < static_cast<int>(sizeof(line)))
        {
            at += std::snprintf(line + at, sizeof(line) - static_cast<size_t>(at),
                          ",%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,"
                          "%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%u,%u",
                          s.nodes, s.surfs, s.surfsAlpha, s.surfsTurb, s.skyFaces,
                          s.tris, s.trisClipped, s.trisCulled,
                          s.trisClipNearOnly, s.trisClipNoNear, s.trisClipMixed,
                          s.trisClipFar, s.clipMaxVerts, s.boxesCulled,
                          s.batches, s.entities, s.particles, s.dlights,
                          s.lmAtlases, s.lmStyle, s.lmDynamic, s.lmRestore,
                          s.vramUploads, s.vramOomSyncs, s.vramResident,
                          s.chainKB, s.chainKicks, s.chainDrains, s.sndFree, s.aioBytes, s.aioQ,
                          ToMicrosec(s.sndQueryCycles), ToMicrosec(s.sndPlayCycles));
        }

        if (at > 0 && at < static_cast<int>(sizeof(line)))
        {
            at += std::snprintf(line + at, sizeof(line) - static_cast<size_t>(at), ",%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u",
                                s.hrFields, s.hrPasses, s.hrLate, s.hrSkipped,
                                ToMicrosec(s.hrBusyCycles), ToMicrosec(s.hrWorstCycles), s.hrAdoptions,
                                s.hrVsyncs, s.hrLines, s.hrRescues, s.hrCulled);
        }

#if PS2_QUAKE_GPU_SAMPLER
        if (at > 0 && at < static_cast<int>(sizeof(line)))
        {
            at += std::snprintf(line + at, sizeof(line) - static_cast<size_t>(at),
                                ",%u,%u,%u,%u,%u,%u,%u,%u,%u,%u",
                                ToMicrosec(s.gpuCycles[0]), ToMicrosec(s.gpuCycles[1]), ToMicrosec(s.gpuCycles[2]),
                                ToMicrosec(s.gpuCycles[3]), ToMicrosec(s.gpuCycles[4]), s.gpuWaits,
                                s.vuSlow, s.vuRejected, s.vuFanned, s.vuCulled);
        }
#endif // PS2_QUAKE_GPU_SAMPLER

        if (at > 0 && at < static_cast<int>(sizeof(line)) - 1)
        {
            line[at++] = '\n';
            line[at]   = '\0';
        }

        Emit("%s", line);
    }

    for (int i = 0; i < s_openCount && i < kMaxOpenNotes; ++i)
    {
        Emit("FLOG#%s,%u,%s\n", s_openNotes[i].kind, s_openNotes[i].frameIndex, s_openNotes[i].name);
    }
    if (s_openCount > kMaxOpenNotes)
    {
        Emit("FLOG#open,%u,+%d more\n", s_frameIndex, s_openCount - kMaxOpenNotes);
    }
    s_openCount = 0;

    s_count    = 0;
    s_skipNext = true; // this frame just absorbed the whole dump
}

} // namespace

void FrameLogCapture()
{
    if (!Enabled())
    {
        return;
    }

    ++s_frameIndex;

    // The previous dump stretched this frame; logging it would read as a spike
    // in the renderer rather than in the logging.
    if (s_skipNext)
    {
        s_skipNext = false;
        return;
    }

    if (s_count >= kBatchFrames)
    {
        return; // Batch already full and waiting on FrameLogFlush.
    }

    FrameSample & s = s_samples[s_count++];
    s.frameIndex = s_frameIndex;

    static const ps2::debug::ProfileEvent * const s_events[kNumEvents] = {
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
    for (int i = 0; i < kNumEvents; ++i)
    {
        s.cycles[i] = s_events[i]->lastFrameCycles;
    }

    // All of these still hold the finished frame's values here: the view counters are cleared at
    // the top of view::RenderFrame, the submission counters by rs::BeginFrame and the lightmap
    // ones by lm::BeginFrame, none of which has run yet for the new frame.
    const view::DrawStats & d = view::GetStats();
    s.nodes          = d.nodesWalked;
    s.surfs          = d.surfaces;
    s.surfsAlpha     = d.surfacesAlpha;
    s.surfsTurb      = d.surfacesTurb;
    s.skyFaces       = d.skyFaces;
    s.boxesCulled    = d.boxesCulled;
    s.entities       = d.entities;
    s.dlights        = d.dlights;

    const rs::DrawStats & r = rs::GetStats();
    s.tris             = r.trisDrawn;
    s.trisClipped      = r.trisClipped;
    s.trisCulled       = r.trisCulled;
    s.trisClipNearOnly = r.trisClipNearOnly;
    s.trisClipNoNear   = r.trisClipNoNear;
    s.trisClipMixed    = r.trisClipMixed;
    s.trisClipFar      = r.trisClipFar;
    s.clipMaxVerts     = r.clipMaxVerts;
    s.batches          = r.drawBatches;
    s.particles        = r.particles;

    const lm::Stats & l = lm::GetStats();
    s.lmAtlases = l.atlases;
    s.lmStyle   = l.styleUpdates;
    s.lmDynamic = l.dynamicUpdates;
    s.lmRestore = l.restoreUpdates;

    const vram::Stats v = vram::GetStats();
    s.vramUploads  = v.uploadsThisFrame;
    s.vramOomSyncs = v.oomSyncsThisFrame;
    s.vramResident = v.residentTextures;

    // cmdbuf::EndFrame has not run for the new frame either, so these are still the finished
    // frame's. Rounded to KB because the interesting comparison is against a half, which is
    // cmdbuf::kHalfBytes.
    s.chainKB     = static_cast<int>(cmdbuf::BytesLastFrame() / 1024u);
    s.chainKicks  = cmdbuf::KicksLastFrame();
    s.chainDrains = cmdbuf::EmergencyDrainsLastFrame();

    // The finished frame's SNDDMA_Submit (S_Update runs after SCR_UpdateScreen's rollover, so its
    // reading belongs to the row being captured here).
    s.sndFree = ps2::audio::SubmitFreeBytes();

    const ps2::aio::Stats aio = ps2::aio::TakeFrameStats();
    s.aioBytes = static_cast<int>(aio.bytesLanded);
    s.aioQ     = static_cast<int>(aio.queueDepth);

    ps2::audio::TakeSubmitTimes(s.sndQueryCycles, s.sndPlayCycles);

    const ps2::hires::Stats strips = ps2::hires::TakeStats();
    s.hrFields      = strips.fields;
    s.hrPasses      = strips.passes;
    s.hrLate        = strips.late;
    s.hrSkipped     = strips.skipped;
    s.hrBusyCycles  = strips.busyCycles;
    s.hrWorstCycles = strips.worstCycles;
    s.hrAdoptions   = strips.adoptions;
    s.hrVsyncs      = strips.vsyncs;
    s.hrLines       = strips.fieldLines;
    s.hrRescues     = strips.rescues;
    s.hrCulled      = strips.culledTris;

#if PS2_QUAKE_GPU_SAMPLER
    // Every wait since the last row: the frame's own (a texture fence, an overflow, the world's
    // kick) and the one that retired the frame before, at this frame's BeginFrame - the same
    // waits the GsWait column above was charged with.
    const cmdbuf::GpuStats gpu = cmdbuf::TakeGpuStats();
    for (int i = 0; i < cmdbuf::kNumGpuStates; ++i)
    {
        s.gpuCycles[i] = static_cast<u32>(gpu.cycles[i]);
    }
    s.gpuWaits = gpu.waits;
    s.vuSlow     = gpu.vuSlow;
    s.vuRejected = gpu.vuRejected;
    s.vuFanned   = gpu.vuFanned;
    s.vuCulled   = gpu.vuCulled;
#endif // PS2_QUAKE_GPU_SAMPLER
}

void FrameLogFlush()
{
    if (s_count < kBatchFrames || !Enabled())
    {
        return;
    }
    WriteBatch();
    Commit();
}

void FrameLogFinish()
{
    if (!Enabled())
    {
        return;
    }

    // Whatever is left has nowhere else to go - this is the end of the run.
    if (s_count > 0)
    {
        WriteBatch();
    }

    // The vsync wait's worst wake latency over the run (gs.h): the DISPFB write has to land inside
    // the blanking interval, about 1500 us.
    const ps2::gs::PresentClock & clock = ps2::gs::GetPresentClock();
    Emit("FLOG#note,present: worst stamp-to-DISPFB %u us over %u presents\n",
         static_cast<unsigned>((static_cast<u64>(clock.worstWriteTicks) * 1000000u) / ps2::gs::kPresentTicksPerSec),
         static_cast<unsigned>(clock.frames));

    // Lets the reader tell a completed capture from one the emulator cut short.
    Emit("FLOG#end,%u\n", s_frameIndex);
    Commit();
    std::fflush(stdout);
}

static void NoteFile(const char * const kind, const char * const fileName)
{
    if (!Enabled())
    {
        return;
    }
    if (s_openCount < kMaxOpenNotes)
    {
        // The row the note is charged to: the frame being measured now, which FrameLogCapture
        // will number one past the last row it wrote.
        OpenNote & note = s_openNotes[s_openCount];
        note.frameIndex = s_frameIndex + 1;
        note.kind       = kind;
        std::snprintf(note.name, sizeof(note.name), "%s", (fileName != nullptr) ? fileName : "?");
    }
    ++s_openCount;
}

void FrameLogNoteOpen(const char * fileName)
{
    NoteFile("open", fileName);
}

void FrameLogNoteReady(const char * fileName)
{
    NoteFile("ready", fileName);
}

void FrameLogMarkMap(const char * mapName)
{
    if (!Enabled())
    {
        return;
    }
    Emit("FLOG#map,%u,%s\n", s_frameIndex, (mapName != nullptr) ? mapName : "?");
    Commit();
}

void FrameLogMarkSegment(const char * label)
{
    if (!Enabled())
    {
        return;
    }
    Emit("FLOG#seg,%u,%s\n", s_frameIndex, (label != nullptr) ? label : "?");
    Commit();
}

} // namespace ps2::debug
#endif // PS2_QUAKE_PROFILE
