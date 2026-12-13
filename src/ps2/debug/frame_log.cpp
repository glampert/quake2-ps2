/* ================================================================================================
 * File: frame_log.cpp
 * Brief: The .qflg encoder and the frame log's file (frame_log.h).
 *
 * This source code is released under the GNU GPL v2 license.
 * ================================================================================================ */

#include "ps2/debug/frame_log.h"
#include "ps2/debug/profile.h" // ProfileCyclesPerMillisec, ReadCycles
#include "ps2/system/appender.h"
#include "ps2/system/file_target.h"
#include "ps2/common.h"

#include <cstring>

#if PS2_QUAKE_PROFILE

static_assert(PS2_QUAKE_BACKGROUND_WRITER, "The frame log writes through the background writer.");
static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__, "The .qflg format is the EE's byte order.");

namespace ps2::debug::flog {
namespace {

// Per half. A row is ~300 bytes, so at 60 fps a half is half full (a flush) about every 2 s, and
// a flush is ~32 KB: one USB command per cluster.
constexpr u32 kHalfBytes      = 64u * 1024u;
constexpr u32 kStopTimeoutMs  = 10'000;
constexpr u32 kRecordHeader   = 4;
constexpr u32 kMaxPayload     = 0xFFFFu;
constexpr u32 kRowFixedBytes  = 8;  // frame, flags
constexpr u32 kNoteFixedBytes = 8;  // frame, kind, padding

static sys::FileTarget s_target;
static sys::Appender   s_appender{ s_target };

static const Column * s_columns     = nullptr;
static u32            s_columnCount = 0;
static u32            s_rowBytes    = 0; // a whole Frame record
static u32            s_lastFlushes = 0;
static u32            s_rows        = 0;
static u32            s_lastFrame   = 0;
static bool           s_active      = false;

constexpr u32 Pad4(const u32 n)
{
    return (n + 3u) & ~3u;
}

// The halves are 64-byte aligned and every record is a multiple of 4, so these never straddle.
Q_ALWAYS_INLINE void PutU32(u8 * const at, const u32 value)
{
    *static_cast<u32 *>(static_cast<void *>(at)) = value;
}

Q_ALWAYS_INLINE void PutU16(u8 * const at, const u16 value)
{
    *static_cast<u16 *>(static_cast<void *>(at)) = value;
}

// The record header, and the padding zeroed; returns the payload. Room holds Pad4 of it all.
u8 * BeginRecord(u8 * const room, const RecordType type, const u32 payload)
{
    room[0] = static_cast<u8>(type);
    room[1] = 0;
    PutU16(room + 2, static_cast<u16>(payload));
    const u32 total = kRecordHeader + payload;
    for (u32 i = total; i < Pad4(total); ++i)
    {
        room[i] = 0;
    }
    return room + kRecordHeader;
}

// A whole record of the given payload: room for it, or nullptr when it was dropped (Commit(0)
// already done).
u8 * ReserveRecord(const RecordType type, const u32 payload)
{
    if (payload > kMaxPayload)
    {
        return nullptr;
    }

    u8 * const room = s_appender.Reserve(Pad4(kRecordHeader + payload));
    if (room == nullptr)
    {
        s_appender.Commit(0);
        return nullptr;
    }
    return BeginRecord(room, type, payload);
}

void CommitRecord(const u32 payload)
{
    s_appender.Commit(Pad4(kRecordHeader + payload));
}

// Bytes the appender dropped since the last record: said ahead of the next one.
void WriteLostIfAny()
{
    if (s_appender.DroppedSinceTaken() == 0)
    {
        return;
    }

    // Taken only once the record has room: a Lost record dropped too leaves the count standing
    // (its own bytes added) for the next one to report.
    u8 * const payload = ReserveRecord(RecordType::Lost, 8);
    if (payload != nullptr)
    {
        const u64 lost = s_appender.TakeDropped();
        PutU32(payload, s_lastFrame);
        PutU32(payload + 4, (lost > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<u32>(lost));
        CommitRecord(8);
    }
}

bool WriteHeader()
{
    u8 * const room = s_appender.Reserve(kHeaderBytes);
    if (room == nullptr)
    {
        s_appender.Commit(0);
        return false;
    }

    std::memset(room, 0, kHeaderBytes);
    PutU32(room, kMagic);
    PutU16(room + 4, kVersion);
    PutU16(room + 6, static_cast<u16>(kHeaderBytes));
    PutU32(room + 8, ProfileCyclesPerMillisec());
    s_appender.Commit(kHeaderBytes);
    return true;
}

bool WriteColumns()
{
    u32 payload = 4;
    for (u32 i = 0; i < s_columnCount; ++i)
    {
        const size_t length = std::strlen(s_columns[i].name);
        payload += 2u + ((length > kMaxNameLength) ? kMaxNameLength : static_cast<u32>(length));
    }

    u8 * const out = ReserveRecord(RecordType::Columns, payload);
    if (out == nullptr)
    {
        return false;
    }

    PutU16(out, static_cast<u16>(s_columnCount));
    PutU16(out + 2, 0);
    u32 at = 4;
    for (u32 i = 0; i < s_columnCount; ++i)
    {
        const size_t full   = std::strlen(s_columns[i].name);
        const u32    length = (full > kMaxNameLength) ? kMaxNameLength : static_cast<u32>(full);
        out[at]      = static_cast<u8>(s_columns[i].kind);
        out[at + 1u] = static_cast<u8>(length);
        std::memcpy(out + at + 2u, s_columns[i].name, length);
        at += 2u + length;
    }
    CommitRecord(payload);
    return true;
}

// A Note's fixed part, frame u32, kind u8, three zeros, and room for `extra` bytes after it.
u8 * ReserveNote(const NoteKind kind, const u32 frame, const u32 extra)
{
    WriteLostIfAny();

    u8 * const out = ReserveRecord(RecordType::Note, kNoteFixedBytes + extra);
    if (out != nullptr)
    {
        PutU32(out, frame);
        PutU32(out + 4, static_cast<u32>(kind));
    }
    return out;
}

} // namespace

// ------------------------------------------------------------------------------------------------
// The log
// ------------------------------------------------------------------------------------------------

bool Start(const Column * const columns, const u32 columnCount)
{
    if (s_active)
    {
        return true;
    }

    s_target.SetFileName("frame_log.qflg");

    sys::AppenderConfig config;
    config.bufferBytes = kHalfBytes;
    config.tag         = heap::MemTag::Debug;
    if (!s_appender.Start(config))
    {
        // A disc build on a console has no output directory: the one case that isn't a failure.
        Com_Printf("WARNING: frame log: can't write %s; not logging.\n",
                   (s_target.Path()[0] != '\0') ? s_target.Path() : "frame_log.qflg (no output directory)");
        return false;
    }

    s_columns     = columns;
    s_columnCount = columnCount;
    s_rowBytes    = kRecordHeader + kRowFixedBytes + (columnCount * 4u);
    s_lastFlushes = 0;
    s_rows        = 0;

    if ((s_target.Created() && !WriteHeader()) || !WriteColumns())
    {
        s_appender.Stop();
        Com_Printf("WARNING: frame log: the header didn't fit its buffer; not logging.\n");
        return false;
    }

    s_active = true;
    Com_Printf("Frame log: %s %s, %u KB halves.\n", s_target.Created() ? "writing" : "appending to",
               s_target.Path(), kHalfBytes / 1024u);
    return true;
}

bool Active()
{
    return s_active;
}

u32 RowFlags()
{
    const u32 flushes = s_appender.GetStats().flushes;
    const u32 flags   = (sys::BackgroundWriterBusy() ? kRowWriterBusy : 0u) |
                        ((flushes != s_lastFlushes) ? kRowFlushStarted : 0u);
    s_lastFlushes = flushes;
    return flags;
}

u32 * ReserveRow(const u32 frame, const u32 flags)
{
    if (!s_active)
    {
        return nullptr;
    }

    WriteLostIfAny();

    u8 * const room = s_appender.Reserve(s_rowBytes);
    if (room == nullptr)
    {
        s_appender.Commit(0);
        return nullptr;
    }

    u8 * const out = BeginRecord(room, RecordType::Frame, s_rowBytes - kRecordHeader);
    PutU32(out, frame);
    PutU32(out + 4, flags);
    s_lastFrame = frame;
    return static_cast<u32 *>(static_cast<void *>(out + kRowFixedBytes));
}

void CommitRow()
{
    s_appender.Commit(s_rowBytes);
    ++s_rows;
}

void Note(const NoteKind kind, const u32 frame, const char * const text)
{
    if (!s_active)
    {
        return;
    }

    const size_t full   = std::strlen((text != nullptr) ? text : "?");
    const u32    length = (full > 1024u) ? 1024u : static_cast<u32>(full);
    u8 * const   out    = ReserveNote(kind, frame, length);
    if (out != nullptr)
    {
        std::memcpy(out + kNoteFixedBytes, (text != nullptr) ? text : "?", length);
        CommitRecord(kNoteFixedBytes + length);
    }
}

void NoteCount(const NoteKind kind, const u32 frame, const u32 count)
{
    if (!s_active)
    {
        return;
    }

    u8 * const out = ReserveNote(kind, frame, 4);
    if (out != nullptr)
    {
        PutU32(out + kNoteFixedBytes, count);
        CommitRecord(kNoteFixedBytes + 4);
    }
}

void Update()
{
    if (s_active)
    {
        s_appender.Update();
    }
}

void Stop(const u32 lastFrame)
{
    if (!s_active)
    {
        return;
    }

    WriteLostIfAny();
    u8 * const out = ReserveRecord(RecordType::End, 4);
    if (out != nullptr)
    {
        PutU32(out, lastFrame);
        CommitRecord(4);
    }

    // Drained first, so the numbers count the last flush too.
    const bool drained = s_appender.Drain(kStopTimeoutMs);
    const sys::AppenderStats stats = s_appender.GetStats();
    const bool failed = s_appender.Failed();
    s_appender.Stop();
    s_active = false;

    char slowest[32];
    Com_Printf("Frame log: %u rows, %u flushes (%u forced), %u KB written, %u bytes dropped, slowest flush %s ms.\n",
               s_rows, stats.flushes, stats.forcedFlushes, static_cast<u32>(stats.bytesWritten / 1024u),
               static_cast<u32>(stats.bytesDropped),
               ProfileFormatMillisec(stats.slowestFlushCycles, slowest, sizeof(slowest)));
    if (failed || !drained)
    {
        Com_Printf("WARNING: frame log: %s %s; the capture is incomplete.\n",
                   failed ? "a write failed on" : "timed out writing", s_target.Path());
    }
}

} // namespace ps2::debug::flog

#endif // PS2_QUAKE_PROFILE
