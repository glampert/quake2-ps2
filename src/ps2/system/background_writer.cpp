/* ================================================================================================
 * File: background_writer.cpp
 * Brief: The BackgroundWriter's thread and its handoff with the main thread (background_writer.h).
 *
 *  The handoff is the background loader's and the audio submit thread's: the main thread writes an
 *  appender's job and then its m_pending flag, behind a compiler barrier, and signals the work
 *  semaphore; the thread writes the results and then clears the flag. The two threads share one
 *  in-order CPU and the kernel switches between them, never runs them at once, so nothing here
 *  locks. The main thread owns an appender's halves and job fields while m_pending is false, the
 *  thread the job's half while it is true.
 *
 * This source code is released under the GNU GPL v2 license.
 * ================================================================================================ */

#include "ps2/system/background_writer.h"
#include "ps2/debug/profile.h" // ReadCycles
#include "ps2/common.h"

#include <kernel.h>
#include <delaythread.h>

#if PS2_QUAKE_BACKGROUND_WRITER

namespace ps2::sys {
namespace {

Q_ALWAYS_INLINE void CompilerBarrier()
{
    asm volatile("" ::: "memory");
}

constexpr s32 kWaitStepUs = 1000;

} // namespace

// ------------------------------------------------------------------------------------------------
// Writer thread
// ------------------------------------------------------------------------------------------------

void BackgroundWriter::ThreadMain(void * const arg)
{
    BackgroundWriter * const self = static_cast<BackgroundWriter *>(arg);
    for (;;)
    {
        Appender * job = nullptr;
        for (int i = 0; i < kMaxAppenders; ++i)
        {
            Appender * const slot = self->m_slots[i];
            if (slot != nullptr && slot->m_pending)
            {
                job = slot;
                break;
            }
        }

        if (job == nullptr)
        {
            WaitSema(self->m_workSema);
            continue;
        }
        CompilerBarrier(); // the job was written before the flag

        // The device call: the main thread keeps appending to its other half meanwhile, and gets
        // the CPU back the moment an interrupt readies it.
        const CpuCycles started = ReadCycles();
        const bool written      = job->m_target.Write(job->m_job, job->m_jobBytes);
        const CpuCycles took    = ReadCycles() - started;

        if (written)
        {
            job->m_bytesWritten += job->m_jobBytes;
            if (took > job->m_slowestFlushCycles)
            {
                job->m_slowestFlushCycles = took;
            }
        }
        else
        {
            job->m_failed = true;
        }

        CompilerBarrier();
        job->m_pending = false;
    }
}

bool BackgroundWriter::CreateWriterThread(const heap::MemTag tag)
{
    // Two priorities below the main thread (a higher number): behind the background loader too,
    // which runs at one below. Neither is ever preempted by a log write.
    ee_thread_status_t mainStatus = {};
    if (ReferThreadStatus(GetThreadId(), &mainStatus) < 0) [[unlikely]]
    {
        return false;
    }

    m_stack = static_cast<u8 *>(heap::TryAllocAligned(heap::MemAlign(16), kStackBytes, tag));
    if (m_stack == nullptr)
    {
        return false;
    }
    m_stackTag = tag;

    ee_sema_t sema  = {};
    sema.init_count = 0;
    sema.max_count  = 255;
    m_workSema      = CreateSema(&sema);

    ee_thread_t thread      = {};
    thread.func             = reinterpret_cast<void *>(&ThreadMain);
    thread.stack            = m_stack;
    thread.stack_size       = static_cast<int>(kStackBytes);
    thread.gp_reg           = &_gp;
    thread.initial_priority = mainStatus.current_priority + 2;

    if (m_workSema >= 0)
    {
        m_threadId = CreateThread(&thread);
    }

    if (m_threadId < 0 || ::StartThread(m_threadId, this) < 0) [[unlikely]]
    {
        DestroyWriterThread();
        return false;
    }

    Com_DPrintf("Background writer started at priority %d.\n", thread.initial_priority);
    return true;
}

void BackgroundWriter::DestroyWriterThread()
{
    // Every appender is idle (Detach waited), so the thread is asleep on its semaphore or about
    // to be, holding nothing: it can stop wherever it stands.
    if (m_threadId >= 0)
    {
        TerminateThread(m_threadId);
        DeleteThread(m_threadId);
        m_threadId = -1;
    }
    if (m_workSema >= 0)
    {
        DeleteSema(m_workSema);
        m_workSema = -1;
    }
    if (m_stack != nullptr)
    {
        heap::Free(m_stack, kStackBytes, m_stackTag);
        m_stack = nullptr;
    }
}

// ------------------------------------------------------------------------------------------------
// Main-thread side
// ------------------------------------------------------------------------------------------------

bool BackgroundWriter::Attach(Appender & appender, const heap::MemTag tag)
{
    if (m_attached == kMaxAppenders)
    {
        return false;
    }

    if (m_threadId < 0 && !CreateWriterThread(tag))
    {
        return false;
    }

    for (int i = 0; i < kMaxAppenders; ++i)
    {
        if (m_slots[i] == nullptr)
        {
            m_slots[i] = &appender;
            ++m_attached;
            return true;
        }
    }
    return false; // unreachable: m_attached counts the taken slots
}

void BackgroundWriter::Detach(Appender & appender)
{
    // A job still out reads the appender's half, which its owner frees next: wait it out,
    // however long the device takes.
    while (!WaitIdle(appender, 10'000))
    {
    }

    for (int i = 0; i < kMaxAppenders; ++i)
    {
        if (m_slots[i] == &appender)
        {
            m_slots[i] = nullptr;
            --m_attached;
        }
    }

    if (m_attached == 0)
    {
        DestroyWriterThread();
    }
}

void BackgroundWriter::Submit(Appender & appender)
{
    PS2_AssertMsg(!appender.m_pending, "BackgroundWriter: a job submitted over one still out!");

    CompilerBarrier(); // the job before the flag
    appender.m_pending = true;

    // The thread is lower priority: this returns at once, and it runs at the main thread's next
    // sleep (the vsync wait at the latest).
    SignalSema(m_workSema);
}

bool BackgroundWriter::WaitIdle(const Appender & appender, const u32 timeoutMs) const
{
    u32 waitedUs = 0;
    while (appender.m_pending)
    {
        if (waitedUs >= timeoutMs * 1000u)
        {
            return false;
        }
        DelayThread(kWaitStepUs);
        waitedUs += static_cast<u32>(kWaitStepUs);
    }
    CompilerBarrier(); // the results were written before the flag
    return true;
}

bool BackgroundWriter::Busy() const
{
    for (int i = 0; i < kMaxAppenders; ++i)
    {
        const Appender * const slot = m_slots[i];
        if (slot != nullptr && slot->m_pending)
        {
            return true;
        }
    }
    return false;
}

} // namespace ps2::sys

#endif // PS2_QUAKE_BACKGROUND_WRITER
