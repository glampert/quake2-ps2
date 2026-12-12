/* ================================================================================================
 * File: file_target.cpp
 * Brief: The AppendTarget over a file in the debug output directory (file_target.h).
 *
 * This source code is released under the GNU GPL v2 license.
 * ================================================================================================ */

#include "ps2/system/file_target.h"
#include "ps2/system/iop_boot.h" // DebugOutputGamedir, SyncGameDataDevice

#include <cstdio>
#include <fcntl.h>
#include <unistd.h>

#if PS2_QUAKE_BACKGROUND_WRITER

namespace ps2::sys {

bool FileTarget::SetFileName(const char * const fileName)
{
    const int n = std::snprintf(m_fileName, sizeof(m_fileName), "%s", fileName);
    return n > 0 && n < static_cast<int>(sizeof(m_fileName));
}

bool FileTarget::Begin()
{
    // Resolved here, on the main thread: the writer only ever sees the finished path. A disc
    // build has nowhere to write it on a console.
    m_path[0] = '\0';
    const char * const dir = DebugOutputGamedir();
    if (dir == nullptr || m_fileName[0] == '\0')
    {
        return false;
    }

    const int n = std::snprintf(m_path, sizeof(m_path), "%s/%s", dir, m_fileName);
    if (n <= 0 || n >= static_cast<int>(sizeof(m_path)))
    {
        m_path[0] = '\0';
        return false;
    }

    // The first Begin of the program truncates, the rest only make sure the file is there.
    m_created = !m_begun;
    const int flags = O_WRONLY | O_CREAT | (m_created ? O_TRUNC : 0);
    const int fd    = open(m_path, flags, 0666);
    if (fd < 0)
    {
        return false;
    }

    // A successful close on USB/HDD returns the iomanX slot, not 0 (see ps2-platform.md).
    const bool closed = close(fd) >= 0;
    if (!closed || SyncGameDataDevice() != 0)
    {
        return false;
    }

    m_begun = true;
    return true;
}

bool FileTarget::Write(const u8 * const bytes, const u32 count)
{
    // The writer's thread: no printing. Open, append and close every flush, since only close()
    // puts the data on a USB drive (file_target.h).
    const int fd = open(m_path, O_WRONLY);
    if (fd < 0)
    {
        return false;
    }

    bool written = (lseek(fd, 0, SEEK_END) >= 0) &&
                   (write(fd, bytes, count) == static_cast<ssize_t>(count));
    written = (close(fd) >= 0) && written;
    written = (SyncGameDataDevice() == 0) && written;
    return written;
}

} // namespace ps2::sys

#endif // PS2_QUAKE_BACKGROUND_WRITER
