#pragma once
/* ================================================================================================
 * File: appender.h
 * Brief: Buffered output written by a background thread. The main thread copies bytes into one
 *        half of a double buffer, and the BackgroundWriter (background_writer.h) hands the other
 *        half to an AppendTarget (a file, file_target.h), so a debug stream that has to reach a
 *        drive (the frame log) never holds a frame on the device.
 *
 *          ps2::sys::FileTarget target;  target.SetFileName("frame_log.qflg");
 *          ps2::sys::Appender out{ target };
 *          out.Start(ps2::sys::AppenderConfig{});
 *          out.Append(bytes, count);       // a copy: the main thread never waits for the drive
 *          ps2::sys::UpdateAppenders();    // once a frame: the interval policy
 *          out.Stop();                     // everything written, the halves freed
 *
 *        - Main thread only.
 *        - A flush starts when a half is half full, or holds data older than the interval, and
 *          the background loader (fs/async_io.h) has no request queued: both go through the
 *          IOP's file server, which serves one call at a time, and a chunk of a cinematic's ring
 *          should not wait behind a log. At 7/8 full a flush starts anyway. When both halves
 *          are taken, bytes are dropped and counted, never waited for.
 *        - Nothing is allocated before Start(): no halves, no thread.
 *
 *        No lock: the handoff is the one the port's other threads use (audio/submit_thread.cpp).
 *        Each side writes the fields it owns, then the pending flag last, behind a compiler
 *        barrier. The EE kernel runs one thread at a time and never time-slices, so that is
 *        enough, and the writer can be terminated wherever it stands once it is idle.
 *
 *        Built where something appends: the frame log, so profiling builds. Elsewhere the calls
 *        are empty inlines and none of it reaches the ELF (the link keeps unreferenced code).
 *
 * This source code is released under the GNU GPL v2 license.
 * ================================================================================================ */

#include "ps2/system/heap.h"

#include <tamtypes.h>

#ifndef PS2_QUAKE_BACKGROUND_WRITER
#define PS2_QUAKE_BACKGROUND_WRITER PS2_QUAKE_PROFILE
#endif

namespace ps2::sys {

class BackgroundWriter;

// ------------------------------------------------------------------------------------------------
// Targets
// ------------------------------------------------------------------------------------------------

// Where an Appender's bytes go.
class AppendTarget
{
public:
    // Main thread, in Appender::Start: create or truncate the file. False: the appender doesn't
    // start.
    virtual bool Begin() = 0;

    // The BackgroundWriter's thread: one flush, the bytes in order. It may not print, allocate or
    // touch the engine. False turns the appender off.
    virtual bool Write(const u8 * bytes, u32 count) = 0;

    // Main thread, in Appender::Stop, after the last write.
    virtual void End() {}

    // True: flushes wait while the background loader has a request queued (see the brief).
    virtual bool YieldsToLoader() const { return true; }

protected:
    ~AppendTarget() = default;
};

struct AppenderConfig
{
    u32 bufferBytes = 64u * 1024u; // per half; rounded up to 64 bytes
    heap::MemTag tag = heap::MemTag::Debug;
    u32 flushIntervalMs = 2000u; // data older than this is flushed when the loader is idle
};

struct AppenderStats
{
    u32 flushes = 0;
    u32 forcedFlushes = 0; // started at 7/8 full while the loader was busy, or by a full half
    u64 bytesWritten = 0;
    u64 bytesDropped = 0;
    u32 slowestFlushCycles = 0; // the target's Write, measured on the writer's thread (ReadCycles)
};

// ------------------------------------------------------------------------------------------------
// Flush policy
// ------------------------------------------------------------------------------------------------

namespace detail {

struct FlushInputs
{
    u32 filled = 0;   // bytes in the half the main thread is filling
    u32 capacity = 0; // bytes in a half
    bool intervalElapsed = false;
    bool inFlight = false; // the other half is still being written
    bool loaderBusy = false;
    bool yieldsToLoader = true;
};

enum class FlushDecision : u8
{
    Wait,
    Start,
    Force, // started although the loader is busy
};

// Pure, so a host harness can walk its table.
FlushDecision DecideFlush(const FlushInputs & in);

} // namespace detail

// ------------------------------------------------------------------------------------------------
// Appender
// ------------------------------------------------------------------------------------------------

#if PS2_QUAKE_BACKGROUND_WRITER

// Pinned: the BackgroundWriter keeps a pointer to it. The destructor stops it.
class Appender final
{
public:
    explicit Appender(AppendTarget & target)
        : m_target{ target }
    {
    }

    ~Appender() { Stop(); }

    Appender(const Appender &) = delete;
    Appender & operator=(const Appender &) = delete;

    // target.Begin(), the two halves, a slot with the BackgroundWriter (started by the first
    // appender). False when any of them fails; nothing is left allocated.
    bool Start(const AppenderConfig & config);
    bool Started() const { return m_started; }

    // Copies the bytes. False when they were dropped: both halves taken, more than a half, the
    // appender failed or isn't started.
    bool Append(const void * bytes, u32 count);

    // In-place encoding: room for `count` bytes in the filling half, or nullptr (counted as
    // dropped). Commit(n) takes the first n of them; nothing else may append in between.
    // Reserve(n) for n a multiple of 4 returns 4-aligned room when every reservation before it
    // in the half was a multiple of 4 too (the halves are 64-byte aligned).
    u8 * Reserve(u32 count);
    void Commit(u32 count);

    // Once a frame: starts a flush the interval made due. UpdateAppenders() calls it for all.
    void Update();

    // Writes everything appended so far, waiting up to timeoutMs. False on a timeout or when a
    // write failed.
    bool Drain(u32 timeoutMs);

    // Drain() with a generous timeout, then End(), the halves freed and the slot released. The
    // last appender to stop takes the thread down.
    void Stop();

    bool Failed() const { return m_failed; }
    AppenderStats GetStats() const;

    // Bytes dropped since the last call: the owner writes a note ahead of its next bytes.
    u64 TakeDropped();
    u64 DroppedSinceTaken() const { return m_droppedUntaken; }

private:
    friend class BackgroundWriter;

    bool StartFlush(bool forced);
    void Drop(u32 count);
    u8 * Half(u32 index) const { return m_halves + (index * m_capacity); }

    AppendTarget & m_target;
    u8 * m_halves = nullptr; // two halves, back to back
    heap::MemTag m_tag = heap::MemTag::Debug;
    u32 m_capacity = 0;   // bytes per half
    u32 m_fillIndex = 0;  // the half the main thread fills
    u32 m_filled = 0;
    u32 m_reserved = 0;
    int m_oldestMs = 0;   // Sys_Milliseconds() when the filling half got its first byte
    int m_intervalMs = 0;
    u64 m_droppedUntaken = 0;
    bool m_started = false;

    // Main-thread-owned stats.
    u32 m_flushes = 0;
    u32 m_forcedFlushes = 0;
    u64 m_bytesDropped = 0;

    // The handoff. The main thread writes m_job and m_jobBytes, then m_pending = true; the
    // writer writes its results, then m_pending = false. Each side reads the other's fields only
    // after it has seen the flag change.
    const u8 * m_job = nullptr;
    u32 m_jobBytes = 0;
    volatile bool m_pending = false;

    // Writer-owned.
    volatile bool m_failed = false;
    u64 m_bytesWritten = 0;
    u32 m_slowestFlushCycles = 0;
};

// Calls Update() on every started appender: the main loop, once a frame.
void UpdateAppenders();

// A flush is being written right now (the frame log flags its rows with it).
bool BackgroundWriterBusy();

#else // PS2_QUAKE_BACKGROUND_WRITER

inline void UpdateAppenders() {}
inline bool BackgroundWriterBusy() { return false; }

#endif // PS2_QUAKE_BACKGROUND_WRITER

} // namespace ps2::sys
