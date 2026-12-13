#pragma once
/* ================================================================================================
 * File: frame_log.h
 * Brief: The frame log's file: every frame's profiler timings and counters as binary rows in
 *        <gamedir>/frame_log.qflg, written off the main thread by an Appender
 *        (system/appender.h) and decoded on the host by src/tools/scripts/frame_log/decode_qflg.py
 *        (which summarize_flog.py, compare_flog.py and frame_budget.py all call).
 *
 *        What goes in a row, and when, is renderer/profile.cpp's (FrameLogCapture); this is the
 *        encoding and the log's lifetime.
 *
 *        The main thread does no text formatting: a row is a copy of the frame's 32-bit values,
 *        timings as raw cycles (the host turns them into microseconds with the header's rate,
 *        the 64-bit divide the EE no longer makes), and a note is a copy of its text. The
 *        columns' names go out once, when the log starts.
 *
 *        Format .qflg version 1, little-endian (the EE's own order), written as it goes. No CRC:
 *        the decoder reports a truncated tail, and a file without an End record is a capture
 *        that was cut short.
 *          header, 32 bytes, only when the file is created (a second start in the session
 *          appends): magic "QFLG", version u16, header bytes u16 (32), cycles per millisecond
 *          u32 (ProfileCyclesPerMillisec), reserved (20 bytes, zero)
 *          records: type u8, 0 u8, payload bytes u16, then the payload, then zero padding to the
 *          next multiple of 4 (every record starts 4-aligned):
 *            Columns (1): count u16, 0 u16, then per column: kind u8 (ColumnKind), name length
 *                         u8, the characters. At every start; the frames that follow have them.
 *            Frame   (2): frame u32, flags u32 (kRow*), then one u32 per column (a Count column
 *                         is a two's-complement s32)
 *            Note    (3): frame u32, kind u8 (NoteKind), 0 u8 x3, then the text (no terminator),
 *                         or for OpensSkipped a u32 count
 *            Lost    (4): frame u32, bytes u32: dropped since the record before (both halves
 *                         were taken), saturated
 *            End     (5): frame u32, the last row's
 *
 * This source code is released under the GNU GPL v2 license.
 * ================================================================================================ */

#include <tamtypes.h>

namespace ps2::debug::flog {

constexpr u32 kMagic         = 0x474C4651u; // "QFLG" in file order
constexpr u16 kVersion       = 1;
constexpr u32 kHeaderBytes   = 32;
constexpr u32 kMaxNameLength = 255;

enum class RecordType : u8
{
    Columns = 1,
    Frame   = 2,
    Note    = 3,
    Lost    = 4,
    End     = 5,
};

enum class ColumnKind : u8
{
    Cycles = 0, // ReadCycles() differences, shown as microseconds
    Count  = 1, // a signed integer, shown as it is
};

enum class NoteKind : u8
{
    Text         = 0, // FLOG#note
    Map          = 1, // FLOG#map: a level or cinematic starts
    Open         = 2, // FLOG#open: a file opened in that row
    Ready        = 3, // FLOG#ready: an asset the background loader finished in that row
    OpensSkipped = 4, // FLOG#open,+N more: opens past the per-row limit, counted only
    Segment      = 5, // FLOG#seg: a measuring mode starts (ps2_perftest 2), its label the text
};

// Row flags.
constexpr u32 kRowWriterBusy   = 1u << 0; // a flush was being written when the row was captured
constexpr u32 kRowFlushStarted = 1u << 1; // the log started a flush since the row before

struct Column
{
    const char * name;
    ColumnKind   kind;
};

#if PS2_QUAKE_PROFILE

// Creates <gamedir>/frame_log.qflg (or, after the first start of the program, appends to it),
// starts the appender and writes the header and the columns. False: not logging, and the console
// has one line saying why. `columns` must outlive the log.
bool Start(const Column * columns, u32 columnCount);
bool Active();

// Room for one row's values (columnCount u32s), or nullptr when it was dropped. CommitRow writes
// it; nothing else may be logged in between.
u32 * ReserveRow(u32 frame, u32 flags);
void CommitRow();

// The flags the next row gets (kRow*), from the writer's state.
u32 RowFlags();

void Note(NoteKind kind, u32 frame, const char * text);
void NoteCount(NoteKind kind, u32 frame, u32 count);

// Once a frame: the appender's interval policy.
void Update();

// The End record, then everything written (blocking, up to 10 s) and the memory freed. Prints
// the appender's numbers to the console.
void Stop(u32 lastFrame);

#endif // PS2_QUAKE_PROFILE

} // namespace ps2::debug::flog
