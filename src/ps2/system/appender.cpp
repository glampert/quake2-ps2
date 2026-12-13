/* ================================================================================================
 * File: appender.cpp
 * Brief: The Appender's double buffer and flush policy (appender.h), and the one BackgroundWriter
 *        every appender shares.
 *
 * This source code is released under the GNU GPL v2 license.
 * ================================================================================================ */

#include "ps2/system/appender.h"
#include "ps2/system/background_writer.h"
#include "ps2/common.h"
#include "ps2/fs/async_io.h" // Pending: the loader's requests

#include <cstring>

#if PS2_QUAKE_BACKGROUND_WRITER

namespace ps2::sys {

// ------------------------------------------------------------------------------------------------
// Flush policy
// ------------------------------------------------------------------------------------------------

namespace detail {

FlushDecision DecideFlush(const FlushInputs & in)
{
    if (in.inFlight || in.filled == 0 || in.capacity == 0)
    {
        return FlushDecision::Wait;
    }

    // 7/8 full: the next rows would be dropped if this waited any longer.
    if (static_cast<u64>(in.filled) * 8u >= static_cast<u64>(in.capacity) * 7u)
    {
        return (in.yieldsToLoader && in.loaderBusy) ? FlushDecision::Force : FlushDecision::Start;
    }

    const bool due = (static_cast<u64>(in.filled) * 2u >= in.capacity) || in.intervalElapsed;
    if (!due || (in.yieldsToLoader && in.loaderBusy))
    {
        return FlushDecision::Wait;
    }
    return FlushDecision::Start;
}

} // namespace detail

namespace {

constexpr u32 kHalfAlignment = 64; // fileXio DMAs out of the halves
constexpr u32 kMinHalfBytes  = 256;
constexpr u32 kStopTimeoutMs = 10'000;

static BackgroundWriter s_writer;

u32 RoundUpHalf(const u32 bytes)
{
    const u32 atLeast = (bytes < kMinHalfBytes) ? kMinHalfBytes : bytes;
    return (atLeast + kHalfAlignment - 1u) & ~(kHalfAlignment - 1u);
}

} // namespace

BackgroundWriter & GetBackgroundWriter()
{
    return s_writer;
}

// ------------------------------------------------------------------------------------------------
// Appender
// ------------------------------------------------------------------------------------------------

bool Appender::Start(const AppenderConfig & config)
{
    PS2_AssertMsg(!m_started, "Appender started twice!");

    if (!m_target.Begin())
    {
        return false;
    }

    m_tag      = config.tag;
    m_capacity = RoundUpHalf(config.bufferBytes);
    m_halves   = static_cast<u8 *>(heap::TryAllocAligned(heap::MemAlign(kHalfAlignment),
                                                         static_cast<size_t>(m_capacity) * 2u, m_tag));
    if (m_halves == nullptr)
    {
        m_target.End();
        return false;
    }

    m_fillIndex          = 0;
    m_filled             = 0;
    m_reserved           = 0;
    m_oldestMs           = 0;
    m_intervalMs         = static_cast<int>(config.flushIntervalMs);
    m_droppedUntaken     = 0;
    m_flushes            = 0;
    m_forcedFlushes      = 0;
    m_bytesDropped       = 0;
    m_job                = nullptr;
    m_jobBytes           = 0;
    m_pending            = false;
    m_failed             = false;
    m_bytesWritten       = 0;
    m_slowestFlushCycles = 0;

    if (!s_writer.Attach(*this, m_tag))
    {
        heap::Free(m_halves, static_cast<size_t>(m_capacity) * 2u, m_tag);
        m_halves = nullptr;
        m_target.End();
        return false;
    }

    m_started = true;
    return true;
}

bool Appender::Append(const void * const bytes, const u32 count)
{
    if (count == 0)
    {
        return m_started;
    }

    u8 * const room = Reserve(count);
    if (room == nullptr)
    {
        Commit(0);
        return false;
    }

    std::memcpy(room, bytes, count);
    Commit(count);
    return true;
}

u8 * Appender::Reserve(const u32 count)
{
    PS2_AssertMsg(m_reserved == 0, "Appender: Reserve without a Commit!");

    if (!m_started || count > m_capacity)
    {
        Drop(count);
        return nullptr;
    }

    // No room left in this half: hand it over now, or drop when the other is still in flight.
    if ((m_filled + count > m_capacity) && !StartFlush(true))
    {
        Drop(count);
        return nullptr;
    }

    m_reserved = count;
    return Half(m_fillIndex) + m_filled;
}

void Appender::Commit(const u32 count)
{
    PS2_AssertMsg(count <= m_reserved || (count == 0), "Appender: committed more than was reserved!");
    m_reserved = 0;

    if (count == 0)
    {
        return;
    }

    if (m_filled == 0)
    {
        m_oldestMs = Sys_Milliseconds();
    }
    m_filled += count;
    Update();
}

void Appender::Update()
{
    if (!m_started || m_filled == 0)
    {
        return;
    }

    // The cheap inputs first: the clock and the loader only when a flush could start.
    detail::FlushInputs in;
    in.filled         = m_filled;
    in.capacity       = m_capacity;
    in.inFlight       = m_pending;
    in.yieldsToLoader = m_target.YieldsToLoader();
    if (static_cast<u64>(in.filled) * 2u < in.capacity && !in.inFlight)
    {
        in.intervalElapsed = (Sys_Milliseconds() - m_oldestMs) >= m_intervalMs;
    }
    if (detail::DecideFlush(in) == detail::FlushDecision::Wait)
    {
        return;
    }

    in.loaderBusy = in.yieldsToLoader && aio::Pending();
    const detail::FlushDecision decision = detail::DecideFlush(in);
    if (decision != detail::FlushDecision::Wait)
    {
        StartFlush(decision == detail::FlushDecision::Force);
    }
}

bool Appender::Drain(const u32 timeoutMs)
{
    if (!m_started)
    {
        return true;
    }

    const int deadline = Sys_Milliseconds() + static_cast<int>(timeoutMs);
    for (;;)
    {
        const int left = deadline - Sys_Milliseconds();
        if (left <= 0 || !s_writer.WaitIdle(*this, static_cast<u32>(left)))
        {
            return false;
        }

        if (m_filled == 0 || m_failed)
        {
            break;
        }

        StartFlush(false);
    }

    return !m_failed;
}

void Appender::Stop()
{
    if (!m_started)
    {
        return;
    }

    Drain(kStopTimeoutMs);
    s_writer.Detach(*this); // waits out a job the drain timed out on: its half is about to go
    m_target.End();
    heap::Free(m_halves, static_cast<size_t>(m_capacity) * 2u, m_tag);
    m_halves  = nullptr;
    m_filled  = 0;
    m_started = false;
}

AppenderStats Appender::GetStats() const
{
    AppenderStats stats;
    stats.flushes       = m_flushes;
    stats.forcedFlushes = m_forcedFlushes;
    stats.bytesDropped  = m_bytesDropped;

    // The writer's own numbers are only settled while it has no job of ours.
    if (!m_pending)
    {
        stats.bytesWritten       = m_bytesWritten;
        stats.slowestFlushCycles = m_slowestFlushCycles;
    }
    return stats;
}

u64 Appender::TakeDropped()
{
    const u64 dropped = m_droppedUntaken;
    m_droppedUntaken  = 0;
    return dropped;
}

bool Appender::StartFlush(const bool forced)
{
    if (m_pending)
    {
        return false;
    }

    // A failed appender writes nothing more: what it holds is discarded.
    if (m_failed)
    {
        m_filled = 0;
        return false;
    }

    m_job      = Half(m_fillIndex);
    m_jobBytes = m_filled;
    ++m_flushes;
    if (forced)
    {
        ++m_forcedFlushes;
    }
    s_writer.Submit(*this);

    m_fillIndex ^= 1u;
    m_filled = 0;
    return true;
}

void Appender::Drop(const u32 count)
{
    m_droppedUntaken += count;
    m_bytesDropped += count;
}

// ------------------------------------------------------------------------------------------------
// All appenders
// ------------------------------------------------------------------------------------------------

void UpdateAppenders()
{
    for (int i = 0; i < BackgroundWriter::kMaxAppenders; ++i)
    {
        Appender * const appender = s_writer.Slot(i);
        if (appender != nullptr)
        {
            appender->Update();
        }
    }
}

bool BackgroundWriterBusy()
{
    return s_writer.Busy();
}

} // namespace ps2::sys

#endif // PS2_QUAKE_BACKGROUND_WRITER
