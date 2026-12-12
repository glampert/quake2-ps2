#pragma once
/* ================================================================================================
 * File: background_writer.h
 * Brief: The one thread that writes every Appender's flushes (appender.h), two priorities below
 *        the main thread: behind the main thread and the background loader (fs/async_io.h), so
 *        it only runs while both sleep. With the sleeping vsync wait that is most of every
 *        frame's idle time, and a write that waits on the IOP sleeps there too.
 *
 *        - Started by the first Appender::Start and taken down by the last Appender::Stop: a run
 *          that appends nothing has no thread and no stack. The EE kernel has no join, but the
 *          thread holds no lock, so once every appender is idle it is terminated wherever it
 *          stands (in practice asleep on its semaphore).
 *        - Jobs from different appenders run one after another, the first slot first; each is
 *          one AppendTarget::Write of a whole half.
 *        - The thread never prints or allocates: a failed write marks its appender, which the
 *          main thread reports.
 *
 * This source code is released under the GNU GPL v2 license.
 * ================================================================================================ */

#include "ps2/system/appender.h"

#if PS2_QUAKE_BACKGROUND_WRITER

namespace ps2::sys {

class BackgroundWriter final
{
public:
    static constexpr int kMaxAppenders = 4;
    static constexpr u32 kStackBytes = 16u * 1024u; // libcglue's open builds paths on the stack

    // Main thread. Attach takes a slot, starting the thread for the first; false when the table
    // is full or the thread didn't start. Detach waits for the appender's job, frees the slot and
    // takes the thread down after the last.
    bool Attach(Appender & appender, heap::MemTag tag);
    void Detach(Appender & appender);

    // Hands the thread the appender's job (m_job, m_jobBytes, already written). The appender
    // must not be pending.
    void Submit(Appender & appender);

    // Until the appender has no job (true), or timeoutMs passes (false). Sleeps a millisecond at
    // a time, which is when the writer gets the CPU.
    bool WaitIdle(const Appender & appender, u32 timeoutMs) const;

    bool Busy() const;
    Appender * Slot(const int index) const { return m_slots[index]; }

private:
    static void ThreadMain(void * arg);

    bool CreateWriterThread(heap::MemTag tag);
    void DestroyWriterThread();

    Appender * volatile m_slots[kMaxAppenders] = {};
    int m_attached = 0;

    s32 m_threadId = -1;
    s32 m_workSema = -1; // one signal per job; the thread re-scans its slots on each
    u8 * m_stack = nullptr;
    heap::MemTag m_stackTag = heap::MemTag::Debug;
};

// The one instance (appender.cpp).
BackgroundWriter & GetBackgroundWriter();

} // namespace ps2::sys

#endif // PS2_QUAKE_BACKGROUND_WRITER
