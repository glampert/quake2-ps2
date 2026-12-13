#pragma once
/* ================================================================================================
 * File: file_target.h
 * Brief: An AppendTarget (appender.h) that appends to a file in the game directory's debug
 *        output (ps2::sys::DebugOutputGamedir: <gamedir> on host:, USB and the HDD; nothing on a
 *        disc build's console).
 *
 *        Every flush is one open, seek to the end, write and close, then the HDD's metadata sync
 *        (SyncGameDataDevice). On USB only close() puts the data on the drive (FatFs keeps the
 *        last sector and the size until f_close; ps2-platform.md), so a file held open would
 *        lose the capture to a crash or a power-off. That is the cost log_file.cpp pays on the
 *        main thread for every line; here the BackgroundWriter pays it, once a flush.
 *
 *        The first Begin of the program truncates the file; later ones append to it, so a test
 *        that runs twice in a session leaves one file (Created() tells the owner which).
 *
 * This source code is released under the GNU GPL v2 license.
 * ================================================================================================ */

#include "ps2/system/appender.h"
#include "ps2/common.h"

#if PS2_QUAKE_BACKGROUND_WRITER

namespace ps2::sys {

class FileTarget final : public AppendTarget
{
public:
    // A bare file name, placed under the debug output directory when Begin runs. False when the
    // name doesn't fit.
    bool SetFileName(const char * fileName);

    // The full path of the last Begin ("" before it).
    const char * Path() const { return m_path; }

    // Whether the last Begin made the file new (truncated it) rather than reopened it to append.
    bool Created() const { return m_created; }

    bool Begin() override;
    bool Write(const u8 * bytes, u32 count) override;

private:
    char m_fileName[MAX_QPATH] = {};
    char m_path[MAX_OSPATH] = {};
    bool m_begun = false; // a Begin of this program made the file
    bool m_created = false;
};

} // namespace ps2::sys

#endif // PS2_QUAKE_BACKGROUND_WRITER
