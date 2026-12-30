/*
Copyright (C) 1997-2001 Id Software, Inc.

This program is free software; you can redistribute it and/or
modify it under the terms of the GNU General Public License
as published by the Free Software Foundation; either version 2
of the License, or (at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.

See the GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program; if not, write to the Free Software
Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA  02111-1307, USA.

*/

#include "common/q_common.h"
#include "ps2/debug/engine_profile.h" // [PS2_QUAKE]
#include "ps2/debug/io_log.h"           // [PS2_QUAKE]
#include "ps2/debug/load_trace.h"       // [PS2_QUAKE]
#include "ps2/fs/pkz_pack.h"            // [PS2_QUAKE]
#include "ps2/fs/async_io_c.h"          // [PS2_QUAKE]: PS2_AsyncIoDrain before a pack closes
#include "ps2/fs/readahead_stream.h"    // [PS2_QUAKE]: cinematics and demos stream through the loader
#include <fcntl.h>                       // [PS2_QUAKE]: open, for FS_LocateFile
#include <unistd.h>                      // [PS2_QUAKE]: close
#include "ps2/renderer/loading_screen.h" // [PS2_QUAKE]

//===========================================================================

// define this to disallow any data but the demo pak file
//#define NO_ADDONS

// if a packfile directory differs from this, it is assumed to be hacked

// Full version
#define PAK0_CHECKSUM 0x40E614E0
// Demo
//#define PAK0_CHECKSUM 0xB2C6D7EA
// OEM
//#define PAK0_CHECKSUM 0x78E135C

/*
=============================================================================

QUAKE FILESYSTEM

=============================================================================
*/

typedef struct
{
    char name[MAX_QPATH];
    int filepos;
    int filelen;
} packfile_t;

typedef struct pack_s
{
    char filename[MAX_OSPATH];
    FILE * handle;
    int numfiles;
    packfile_t * files;

    // [PS2_QUAKE]: files by name, open addressed: each slot holds a files[] index + 1, or 0 for
    // empty. See FS_FindInPack.
    unsigned short * hash;
    int hashMask;

    // [PS2_QUAKE]: a compressed pakN.pkz (ps2/fs/pkz_pack.h) in place of a pakN.pak, or NULL.
    // It reads its files itself: handle is NULL, and each packfile_t's filepos is the file's
    // index in the pkz rather than an offset.
    ps2_pkz_t * pkz;

    // [PS2_QUAKE]: the background loader's descriptor on a .pak (FS_LocateFile), opened on first
    // use, -1 until then. Only the loader reads through it; the main thread's reads use 'handle'.
    int asyncFd;
} pack_t;

typedef struct filelink_s
{
    struct filelink_s * next;
    char * from;
    int fromlength;
    char * to;
} filelink_t;

typedef struct searchpath_s
{
    char filename[MAX_OSPATH];
    pack_t * pack; // only one of filename / pack will be used
    struct searchpath_s * next;
} searchpath_t;

// [PS2_QUAKE] 2015-10-27
// Marked these locals as 'static'

static char fs_gamedir[MAX_OSPATH];
static cvar_t * fs_basedir;
static cvar_t * fs_cddir;

static filelink_t * fs_links;
static searchpath_t * fs_searchpaths;
static searchpath_t * fs_base_searchpaths;          // Without gamedirs
static char fs_default_base_path[MAX_OSPATH] = "."; // Added for QPS2

// Externally referenced:
int file_from_pak = 0;
cvar_t * fs_gamedirvar = NULL;

/* ===========================================================================

All of Quake's data access is through a hierarchical file system, but the contents of
the file system can be transparently merged from several sources.

The "base directory" is the path to the directory holding the quake.exe and all game directories.
The sys_* files pass this to host_init in quakeparms_t->basedir.  This can be overridden with
the "-basedir" command line parm to allow code debugging in a different directory.
The base directory is only used during filesystem initialization.

The "game directory" is the first tree on the search path and directory that all generated
files (savegames, screenshots, demos, config files) will be saved to. This can be overridden
with the "-game" command line parameter. The game directory can never be changed while quake
is executing. This is a precaution against having a malicious server instruct clients to
write files over areas they shouldn't.

============================================================================== */

/*
================
FS_filelength
================
*/
int FS_filelength(FILE * fp)
{
    int pos;
    int end;

    pos = ftell(fp);
    fseek(fp, 0, SEEK_END);
    end = ftell(fp);
    fseek(fp, pos, SEEK_SET);

    return end;
}

/*
============
FS_CreatePath

Creates any directories needed to store the given filename
============
*/
void FS_CreatePath(char * path)
{
    char * ofs;
    for (ofs = path + 1; *ofs; ofs++)
    {
        if (*ofs == '/')
        {
            // create the directory
            *ofs = '\0';
            Sys_Mkdir(path);
            *ofs = '/';
        }
    }
}

/*
==============
FS_FCloseFile

For some reason, other dll's can't just cal fclose()
on files returned by FS_FOpenFile...
==============
*/
void FS_FCloseFile(FILE * fp)
{
    PS2_IO_LOG_CALL_BEGIN();               // [PS2_QUAKE]: ps2/debug/io_log.h
    PS2_ProfileBegin(PS2_PROF_FS_IO); // [PS2_QUAKE]: see FS_FOpenFile
    fclose(fp);
    PS2_ProfileEnd(PS2_PROF_FS_IO);
    PS2_IO_LOG_STREAM_CLOSE_END(fp);
}

// RAFAEL
/*
    Developer_searchpath
*/
int Developer_searchpath(int who)
{
    int ch;
    // PMM - warning removal
    //  char    *start;
    searchpath_t * search;

    if (who == 1) // xatrix
        ch = 'x';
    else if (who == 2)
        ch = 'r';

    for (search = fs_searchpaths; search; search = search->next)
    {
        if (strstr(search->filename, "xatrix"))
            return 1;

        if (strstr(search->filename, "rogue"))
            return 2;
        /*
        start = strchr (search->filename, ch);

        if (start == NULL)
            continue;

        if (strcmp (start ,"xatrix") == 0)
            return (1);
        */
    }
    return 0;
}

/*
===========
FS_FOpenFile

Finds the file in the search path.
returns filesize and an open FILE *
Used for streaming data out of either a pak file or
a separate file.
===========
*/

// [PS2_QUAKE]: pak directory lookup by hash. id scanned the whole directory with Q_strcasecmp
// for every open - 3307 entries in pak0.pak, and every one of them for a file that is not
// there. The hash lowercases as Q_strcasecmp compares, so the two agree on what a match is.
static unsigned FS_HashName(const char * name)
{
    unsigned hash = 2166136261u; // FNV-1a

    for (; *name; name++)
    {
        unsigned c = (unsigned char)*name;
        if (c >= 'A' && c <= 'Z')
        {
            c += 'a' - 'A';
        }
        hash = (hash ^ c) * 16777619u;
    }
    return hash;
}

static void FS_HashPack(pack_t * pack)
{
    int size = 1;
    int i;

    while (size < pack->numfiles * 2)
    {
        size <<= 1;
    }

    pack->hash = Z_Malloc(size * sizeof(unsigned short)); // zeroed: every slot empty
    pack->hashMask = size - 1;

    // Inserted in directory order, so a name the pak holds twice resolves to its first entry,
    // as the linear scan did.
    for (i = 0; i < pack->numfiles; i++)
    {
        unsigned slot = FS_HashName(pack->files[i].name) & pack->hashMask;
        while (pack->hash[slot])
        {
            slot = (slot + 1) & pack->hashMask;
        }
        pack->hash[slot] = (unsigned short)(i + 1);
    }
}

static packfile_t * FS_FindInPack(pack_t * pack, const char * filename)
{
    unsigned slot = FS_HashName(filename) & pack->hashMask;
    int index;

    while ((index = pack->hash[slot]) != 0)
    {
        if (!Q_strcasecmp(pack->files[index - 1].name, filename))
        {
            return &pack->files[index - 1];
        }
        slot = (slot + 1) & pack->hashMask;
    }
    return NULL;
}

// [PS2_QUAKE]: the stdio buffer a stream reads through. newlib's default is 1 KB, and each
// refill is a host round trip, so a 60 KB model read in 60 of them. Sized to the file, up to
// 64 KB: a model or a sound is then one read, and the loaders' seeks between its sections land
// inside the buffer rather than going back to the host.
static void FS_SetStreamBuffer(FILE * file, int len)
{
    setvbuf(file, NULL, _IOFBF, (len > 0 && len < 0x10000) ? (size_t)len : 0x10000);
}

/*
===========
FS_FindFile

[PS2_QUAKE]: FS_FOpenFile's search, split from its open, so FS_LoadFile can read a pak file
without opening one. A file on disk comes back opened in *file; one in a pak comes back as its
pak and directory entry, with *file NULL. Returns the length, or -1 with all three NULL.
===========
*/
#ifndef NO_ADDONS

static int FS_FindFile(const char * filename, FILE ** file, pack_t ** pak, packfile_t ** entry)
{
    searchpath_t * search;
    char netpath[MAX_OSPATH];
    filelink_t * link;

    *file = NULL;
    *pak = NULL;
    *entry = NULL;

    // check for links first
    for (link = fs_links; link; link = link->next)
    {
        if (!strncmp(filename, link->from, link->fromlength))
        {
            Com_sprintf(netpath, sizeof(netpath), "%s%s", link->to, filename + link->fromlength);
            *file = fopen(netpath, "rb");
            if (*file)
            {
                Com_DPrintf("Link file: %s\n", netpath);
                return FS_filelength(*file);
            }
            return -1;
        }
    }

    //
    // search through the path, one element at a time
    //
    for (search = fs_searchpaths; search; search = search->next)
    {
        // is the element a pak file?
        if (search->pack)
        {
            *entry = FS_FindInPack(search->pack, filename);
            if (*entry)
            {
                // found it!
                *pak = search->pack;
                Com_DPrintf("PackFile: %s : %s\n", (*pak)->filename, filename);
                return (*entry)->filelen;
            }
        }
        else // check a file in the directory tree:
        {
            Com_sprintf(netpath, sizeof(netpath), "%s/%s", search->filename, filename);

            *file = fopen(netpath, "rb");
            if (!*file)
            {
                continue;
            }

            Com_DPrintf("FS_FOpenFile: %s\n", netpath);

            return FS_filelength(*file);
        }
    }

    Com_DPrintf("FS_FOpenFile: can't find %s\n", filename);
    return -1;
}

#else // NO_ADDONS

// this is just for demos to prevent add on hacking
static int FS_FindFile(const char * filename, FILE ** file, pack_t ** pak, packfile_t ** entry)
{
    searchpath_t * search;
    char netpath[MAX_OSPATH];

    *file = NULL;
    *pak = NULL;
    *entry = NULL;

    // get config from directory, everything else from pak
    if (!strcmp(filename, "config.cfg") || !strncmp(filename, "players/", 8))
    {
        Com_sprintf(netpath, sizeof(netpath), "%s/%s", FS_Gamedir(), filename);

        *file = fopen(netpath, "rb");
        if (!*file)
        {
            return -1;
        }

        Com_DPrintf("FS_FOpenFile (NO_ADDONS): %s\n", netpath);

        return FS_filelength(*file);
    }

    for (search = fs_searchpaths; search; search = search->next)
    {
        if (search->pack)
        {
            break;
        }
    }

    if (!search)
    {
        return -1;
    }

    *entry = FS_FindInPack(search->pack, filename);
    if (*entry)
    {
        // found it!
        *pak = search->pack;
        Com_DPrintf("PackFile: %s : %s\n", (*pak)->filename, filename);
        return (*entry)->filelen;
    }

    Com_DPrintf("FS_FOpenFile (NO_ADDONS): can't find %s\n", filename);
    return -1;
}

#endif // NO_ADDONS

// [PS2_QUAKE]: where a file came from, for the I/O log.
static const char * FS_SourceName(const pack_t * pak)
{
    return pak ? (pak->pkz ? "pkz" : "pak") : "file";
}

static void FS_MakeLocation(const char * filename, int len, FILE * h, pack_t * pak, packfile_t * entry, fs_location_t * out);

static int FS_FOpenFileImpl(const char * filename, FILE ** file, const char ** source)
{
    pack_t * pak;
    packfile_t * entry;
    const int len = FS_FindFile(filename, file, &pak, &entry);

    file_from_pak = 0;
    *source = FS_SourceName(pak); // [PS2_QUAKE]

    // [PS2_QUAKE]: a cinematic or demo streams through the background loader's read-ahead ring
    // when its source can be read by range (not a deflated pkz entry) and the ring can be had;
    // otherwise it gets the plain stream below, as before. A loose file's stream is the ring's
    // then, closed with it.
    if (len >= 0 && PS2_WantsReadAheadStream(filename))
    {
        fs_location_t loc;
        FS_MakeLocation(filename, len, *file, pak, entry, &loc);
        if (loc.fd >= 0 && loc.kind != FS_LOC_PKZ_DEFLATED)
        {
            FILE * const stream = PS2_OpenReadAheadStream(filename, &loc);
            if (stream)
            {
                file_from_pak = (pak != NULL);
                *source = "aio";
                *file = stream;
                return len;
            }
        }
    }

    if (pak)
    {
        file_from_pak = 1;

        // [PS2_QUAKE]: a compressed pack opens the stream itself.
        if (pak->pkz)
        {
            *file = PS2_PkzOpenStream(pak->pkz, entry->filepos, filename);
            if (!*file)
            {
                Com_Error(ERR_FATAL, "Couldn't open %s in %s", filename, pak->filename);
            }
            return len;
        }

        // open a new file on the pakfile
        *file = fopen(pak->filename, "rb");
        if (!*file)
        {
            Com_Error(ERR_FATAL, "Couldn't reopen %s", pak->filename);
        }

        FS_SetStreamBuffer(*file, len);
        fseek(*file, entry->filepos, SEEK_SET);
    }
    else if (*file)
    {
        FS_SetStreamBuffer(*file, len);
    }

    return len;
}

// [PS2_QUAKE]: every open, read and close is timed as the frame log's FsIo, and every open
// named in it - a file touched while a level runs is a synchronous host round trip inside
// whatever frame asked for it.
int FS_FOpenFile(const char * filename, FILE ** file)
{
    int len;
    const char * source;
#if PS2_QUAKE_LOAD_TRACE
    const int open_start_ms = Sys_Milliseconds();
#endif
    PS2_IO_LOG_CALL_BEGIN();
    PS2_FrameLogNoteOpen(filename);
    PS2_ProfileBegin(PS2_PROF_FS_IO);
    len = FS_FOpenFileImpl(filename, file, &source);
    PS2_ProfileEnd(PS2_PROF_FS_IO);
    PS2_IO_LOG_STREAM_OPEN_END(filename, *file, len, source);

    // [PS2_QUAKE]: the caller streams it from here, so the loading screen names it now.
    PS2_LOAD_TRACE("FS_FOpenFile %s: %d bytes, opened in %d ms", filename, len, Sys_Milliseconds() - open_start_ms);
    if (len >= 0)
    {
        PS2_LoadingScreenNoteFile(filename, len);
    }
    return len;
}

/*
=================
FS_Read

Properly handles partial reads
=================
*/
static void FS_ReadImpl(void * buffer, int len, FILE * fp)
{
    //
    // [PS2_QUAKE] 2016-01-26:
    // Added the unchunked file reading code to
    // speed up testing on the PS2 from a USB drive.
    //
#ifdef FS_CHUNKED_FILE_READ

    extern void CDAudio_Stop(void);
    enum
    {
        MAX_READ = 0x10000
    }; // read in blocks of 64K

    int block, remaining;
    int read;
    byte * buf;
    int tries;

    buf = (byte *)buffer;

    // read in chunks for progress bar
    remaining = len;
    tries = 0;
    while (remaining)
    {
        block = remaining;
        if (block > MAX_READ)
        {
            block = MAX_READ;
        }

        read = fread(buf, 1, block, fp);
        if (read == 0)
        {
            // we might have been trying to read from a CD
            if (!tries)
            {
                tries = 1;
                CDAudio_Stop();
            }
            else
            {
                Com_Error(ERR_FATAL, "FS_Read: 0 bytes read");
            }
        }

        if (read == -1)
        {
            Com_Error(ERR_FATAL, "FS_Read: -1 bytes read");
        }

        // do some progress bar thing here...
        remaining -= read;
        buf += read;
    }

#else // !FS_CHUNKED_FILE_READ

    const size_t num_read = fread(buffer, 1, len, fp);
    if (num_read != (size_t)len)
    {
        Com_Error(ERR_FATAL, "FS_Read: Unable to read requested size! Asked %u, got %u",
                  (unsigned)len, (unsigned)num_read);
    }

#endif // FS_CHUNKED_FILE_READ
}

void FS_Read(void * buffer, int len, FILE * fp)
{
    PS2_IO_LOG_CALL_BEGIN();               // [PS2_QUAKE]: ps2/debug/io_log.h
    PS2_ProfileBegin(PS2_PROF_FS_IO); // [PS2_QUAKE]: see FS_FOpenFile
    FS_ReadImpl(buffer, len, fp);
    PS2_ProfileEnd(PS2_PROF_FS_IO);
    PS2_IO_LOG_STREAM_READ_END(fp, len);
}

/*
============
FS_LoadFile

Filename are reletive to the quake search path
a null buffer will just return the file length without loading
============
*/
static int FS_LoadFileImpl(const char * path, void ** buffer, void * (*allocator)(size_t))
{
    FILE * h;
    pack_t * pak;
    packfile_t * entry;
    byte * buf;
    int len;
#if PS2_QUAKE_LOAD_TRACE
    int read_start_ms;
#endif

    // [PS2_QUAKE]: a whole-file load does not need a stream of its own. A file in a pak is read
    // through the pak's handle, which stays open (and unbuffered) for the life of the game: one
    // seek and one read, where FS_FOpenFile's reopen made it an open, a seek, a read per KB and
    // a close. A file on disk is read unbuffered for the same reason.
    PS2_IO_LOG_CALL_BEGIN();
    PS2_FrameLogNoteOpen(path);
    PS2_ProfileBegin(PS2_PROF_FS_IO);
    len = FS_FindFile(path, &h, &pak, &entry);
    PS2_ProfileEnd(PS2_PROF_FS_IO);

    file_from_pak = (pak != NULL); // SV_BeginDownload_f reads it after this, as it did after FS_FOpenFile

    if (len < 0 || !buffer)
    {
        if (len < 0 && buffer)
        {
            PS2_LOAD_TRACE("FS_LoadFile %s: not found", path); // [PS2_QUAKE]
        }
        if (h)
        {
            fclose(h);
        }
        if (buffer)
        {
            *buffer = NULL;
        }
        return len;
    }

    PS2_LoadingScreenNoteFile(path, len); // [PS2_QUAKE]: named on the loading screen while it is read
#if PS2_QUAKE_LOAD_TRACE
    read_start_ms = Sys_Milliseconds();
#endif

    buf = allocator ? allocator((size_t)len) : Z_Malloc(len);
    *buffer = buf;
    if (!buf)
    {
        if (h) fclose(h);
        return -1;
    }

    PS2_ProfileBegin(PS2_PROF_FS_IO);
    if (pak && pak->pkz) // [PS2_QUAKE]: a compressed pack reads (and inflates) the file itself.
    {
        if (!PS2_PkzRead(pak->pkz, entry->filepos, buf))
        {
            Com_Error(ERR_FATAL, "FS_LoadFile: %s is damaged in %s", path, pak->filename);
        }
    }
    else if (pak)
    {
        fseek(pak->handle, entry->filepos, SEEK_SET);
        FS_ReadImpl(buf, len, pak->handle);
    }
    else
    {
        setvbuf(h, NULL, _IONBF, 0);
        FS_ReadImpl(buf, len, h);
        fclose(h);
    }
    PS2_ProfileEnd(PS2_PROF_FS_IO);
    PS2_IO_LOG_LOAD_FILE_END(path, len, FS_SourceName(pak)); // [PS2_QUAKE]

    PS2_LOAD_TRACE("FS_LoadFile %s: %d KB from %s in %d ms", path, (len + 1023) / 1024,
                   FS_SourceName(pak), Sys_Milliseconds() - read_start_ms); // [PS2_QUAKE]
    return len;
}

int FS_LoadFile(const char * path, void ** buffer)
{
    return FS_LoadFileImpl(path, buffer, NULL);
}

// Optional main-thread whole-file reader: retain the modern shared PKZ/PAK handle
// and I/O path, but allow a cache owner to decline the temporary buffer.
int FS_TryLoadFile(const char * path, void ** buffer, void * (*allocator)(size_t))
{
    return FS_LoadFileImpl(path, buffer, allocator);
}

/*
=============
FS_FreeFile
=============
*/
void FS_FreeFile(void * buffer)
{
    Z_Free(buffer);
}

/*
=================
FS_LocateFile

[PS2_QUAKE]: FS_LoadFile's search without its read, for the background loader (ps2/fs/async_io.h,
declared in q_common.h). The loader only ever sees a descriptor and a byte range: a pak's second
descriptor, opened here the first time a file of it is located; a pkz's reader descriptor and the
entry's (compressed) range; a loose file's own stream, through fileno, held open until
FS_ReleaseLocation. The existence check stays synchronous: a missing file is -1 here, as it is
everywhere else, so the callers' "missing" paths are unchanged.
=================
*/
int FS_LocateFile(const char * filename, fs_location_t * out)
{
    FILE * h;
    pack_t * pak;
    packfile_t * entry;
    int len;

    PS2_FrameLogNoteOpen(filename);
    PS2_ProfileBegin(PS2_PROF_FS_IO);
    len = FS_FindFile(filename, &h, &pak, &entry);
    PS2_ProfileEnd(PS2_PROF_FS_IO);

    file_from_pak = (pak != NULL);

    FS_MakeLocation(filename, len, h, pak, entry, out);
    return len;
}

// The location of what FS_FindFile found: see FS_LocateFile. A missing file (len < 0) gives fd -1.
static void FS_MakeLocation(const char * filename, int len, FILE * h, pack_t * pak, packfile_t * entry, fs_location_t * out)
{
    memset(out, 0, sizeof(*out));
    out->fd = -1;

    if (len < 0)
    {
        return;
    }

    if (pak && pak->pkz)
    {
        int fd, deflated;
        unsigned offset, compBytes, rawBytes;
        const int found = PS2_PkzLocate(pak->pkz, entry->filepos, &fd, &offset, &compBytes, &rawBytes, &deflated);
        if (found == 0)
        {
            Com_Error(ERR_FATAL, "FS_LocateFile: %s is damaged in %s", filename, pak->filename);
        }
        if (found > 0)
        {
            out->kind = deflated ? FS_LOC_PKZ_DEFLATED : FS_LOC_PKZ_STORED;
            out->fd = fd;
            out->offset = offset;
            out->bytes = compBytes;
            out->rawBytes = rawBytes;
        }
    }
    else if (pak)
    {
        if (pak->asyncFd < 0)
        {
            pak->asyncFd = open(pak->filename, O_RDONLY);
        }
        out->kind = FS_LOC_PAK;
        out->fd = pak->asyncFd;
        out->offset = (unsigned)entry->filepos;
        out->bytes = (unsigned)len;
        out->rawBytes = (unsigned)len;
    }
    else
    {
        out->kind = FS_LOC_LOOSE;
        out->fd = fileno(h);
        out->looseFile = h;
        out->offset = 0;
        out->bytes = (unsigned)len;
        out->rawBytes = (unsigned)len;
    }
}

void FS_ReleaseLocation(fs_location_t * loc)
{
    if (loc->looseFile)
    {
        fclose(loc->looseFile);
        loc->looseFile = NULL;
    }
    loc->fd = -1;
}

/*
=================
FS_LoadPackFile

Takes an explicit (not game tree related) path to a pak file.

Loads the header and directory, adding the files at the beginning
of the list so they override previous pack files.
=================
*/
pack_t * FS_LoadPackFile(char * packfile)
{
    dpackheader_t header;
    int i;
    packfile_t * newfiles;
    int numpackfiles;
    pack_t * pack;
    FILE * packhandle;
    dpackfile_t * info;
    unsigned checksum;

    packhandle = fopen(packfile, "rb");
    if (!packhandle)
    {
        return NULL;
    }

    // [PS2_QUAKE]: unbuffered. The handle stays open for the life of the game and FS_LoadFile
    // reads whole files through it, each in one call; a buffer would only split those reads
    // into 1 KB host round trips.
    setvbuf(packhandle, NULL, _IONBF, 0);

    fread(&header, 1, sizeof(header), packhandle);
    if (LittleLong(header.ident) != IDPAKHEADER)
    {
        Com_Error(ERR_FATAL, "%s is not a packfile", packfile);
    }

    header.dirofs = LittleLong(header.dirofs);
    header.dirlen = LittleLong(header.dirlen);
    numpackfiles = header.dirlen / sizeof(dpackfile_t);

    // [PS2_QUAKE]: this is a hard stop, not a Com_Error. Pack loading happens inside
    // Qcommon_Init, before the console, the renderer or the ERR_FATAL longjmp
    // target exist, so Com_Error here would unwind into machinery that is not up
    // yet. Sys_Error paints the message on its own panic screen and halts.
    if (header.dirlen < 0 || numpackfiles < 0 || numpackfiles > MAX_FILES_IN_PACK)
    {
        Sys_Error("Pack file %s has %i entries; this build supports at most %i.",
                  packfile, numpackfiles, MAX_FILES_IN_PACK);
    }

    // [PS2_QUAKE]: the pack directory is staged on the heap, NOT on the stack.
    //
    // id read it into a `dpackfile_t info[MAX_FILES_IN_PACK]` local, which is
    // 4096 * 64 = 256 KB of stack frame - against the 128 KB the EE gets from
    // ps2sdk's linkfile (_stack_size). Entering this function moved $sp clean
    // through the bottom of the stack and into the heap arena on every single
    // call, and the fread below then wrote the whole directory across the two.
    // Nothing complained: the EE has no MMU, so the overflow only corrupted
    // whatever the allocator had already handed out down there - silently, and
    // only once the heap had grown far enough up to meet it.
    //
    // baseq2/pak0.pak alone is 3307 entries, a 211 KB directory, so this was not
    // a large-pack edge case; it happened at every boot. Capping the array to
    // something that fits the stack would reject the game's own pak, so the
    // staging buffer moved to the heap instead, sized to the directory actually
    // being read. Do not put it back on the stack.
    info = Z_Malloc(header.dirlen);

    newfiles = Z_Malloc(numpackfiles * sizeof(packfile_t));

    fseek(packhandle, header.dirofs, SEEK_SET);
    fread(info, 1, header.dirlen, packhandle);

    // crc the directory to check for modifications
    checksum = Com_BlockChecksum((void *)info, header.dirlen);

#ifdef NO_ADDONS
    if (checksum != PAK0_CHECKSUM)
    {
        Z_Free(info); // [PS2_QUAKE] NOTE: id leaks newfiles and packhandle here; left as-is.
        return NULL;
    }
#endif

    // parse the directory
    for (i = 0; i < numpackfiles; i++)
    {
        strcpy(newfiles[i].name, info[i].name);
        newfiles[i].filepos = LittleLong(info[i].filepos);
        newfiles[i].filelen = LittleLong(info[i].filelen);
    }

    Z_Free(info); // [PS2_QUAKE] NOTE: Staging buffer only; newfiles is what the pack_t keeps.

    pack = Z_Malloc(sizeof(pack_t));
    strcpy(pack->filename, packfile);
    pack->handle = packhandle;
    pack->asyncFd = -1; // [PS2_QUAKE]
    pack->numfiles = numpackfiles;
    pack->files = newfiles;
    FS_HashPack(pack); // [PS2_QUAKE]

    Com_Printf("Added packfile %s (%i files)\n", packfile, numpackfiles);
    return pack;
}

/*
=================
FS_LoadPkzFile

[PS2_QUAKE]: FS_LoadPackFile for a compressed pakN.pkz (ps2/fs/pkz_pack.h). The pack reads its
own directory; this builds the packfile_t array and the hash from it, so lookups don't change.
=================
*/
static void FS_AddPkzFile(void * context, int index, const char * name, int length)
{
    packfile_t * file = (packfile_t *)context + index;

    strcpy(file->name, name); // shorter than MAX_QPATH: PS2_PkzOpen skipped longer names
    file->filepos = index;
    file->filelen = length;
}

static pack_t * FS_LoadPkzFile(const char * packfile)
{
    ps2_pkz_t * pkz;
    pack_t * pack;
    int numfiles;

    pkz = PS2_PkzOpen(packfile);
    if (!pkz)
    {
        return NULL;
    }

    numfiles = PS2_PkzNumFiles(pkz);

    pack = Z_Malloc(sizeof(pack_t));
    pack->files = Z_Malloc((numfiles > 0 ? numfiles : 1) * sizeof(packfile_t));
    PS2_PkzListFiles(pkz, FS_AddPkzFile, pack->files);

    strcpy(pack->filename, packfile);
    pack->handle = NULL;
    pack->pkz = pkz;
    pack->asyncFd = -1;
    pack->numfiles = numfiles;
    FS_HashPack(pack);

    Com_Printf("Added packfile %s (%i files, compressed)\n", packfile, numfiles);
    return pack;
}

/*
================
FS_AddGameDirectory

Sets fs_gamedir, adds the directory to the head of the path,
then loads and adds pak1.pak pak2.pak ...
================
*/
void FS_AddGameDirectory(char * dir)
{
    int i;
    searchpath_t * search;
    pack_t * pak;
    char pakfile[MAX_OSPATH];

    strcpy(fs_gamedir, dir);

    //
    // add the directory to the search path
    //
    search = Z_Malloc(sizeof(searchpath_t));
    strcpy(search->filename, dir);
    search->next = fs_searchpaths;
    fs_searchpaths = search;

    //
    // add any pak files in the format pak0.pak pak1.pak, ...
    //
    for (i = 0; i < 10; i++)
    {
        // [PS2_QUAKE]: a compressed pakN.pkz is loaded instead of pakN.pak when there is one.
        // The two hold the same files, so loading both would only cost the memory of a second
        // directory.
        Com_sprintf(pakfile, sizeof(pakfile), "%s/pak%i.pkz", dir, i);
        pak = FS_LoadPkzFile(pakfile);

        if (!pak)
        {
            Com_sprintf(pakfile, sizeof(pakfile), "%s/pak%i.pak", dir, i);
            pak = FS_LoadPackFile(pakfile);
        }

        if (!pak)
        {
            continue;
        }

        Com_DPrintf("FS_AddGameDirectory added pak '%s'\n", pakfile);

        search = Z_Malloc(sizeof(searchpath_t));
        search->pack = pak;
        search->next = fs_searchpaths;
        fs_searchpaths = search;
    }
}

/*
============
FS_Gamedir

Called to find where to write a file (demos, savegames, etc)
============
*/
char * FS_Gamedir(void)
{
    return fs_gamedir;
}

/*
=============
FS_ExecAutoexec
=============
*/
void FS_ExecAutoexec(void)
{
    char * dir;
    char name[MAX_QPATH];

    dir = Cvar_VariableString("gamedir");
    if (*dir)
    {
        Com_sprintf(name, sizeof(name), "%s/%s/autoexec.cfg", fs_basedir->string, dir);
    }
    else
    {
        Com_sprintf(name, sizeof(name), "%s/%s/autoexec.cfg", fs_basedir->string, BASEDIRNAME);
    }

    if (Sys_FindFirst(name, 0, SFF_SUBDIR | SFF_HIDDEN | SFF_SYSTEM))
    {
        Cbuf_AddText("exec autoexec.cfg\n");
    }

    Sys_FindClose();
}

/*
================
FS_SetGamedir

Sets the gamedir and path to a different directory.
================
*/
void FS_SetGamedir(const char * dir)
{
    searchpath_t * next;

    if (strstr(dir, "..") || strstr(dir, "/") || strstr(dir, "\\") || strstr(dir, ":"))
    {
        Com_Printf("Gamedir should be a single filename, not a path\n");
        return;
    }

    //
    // free up any current game dir info
    //
    PS2_AsyncIoDrain(); // [PS2_QUAKE]: a background read may still be going through a pack closed below
    while (fs_searchpaths != fs_base_searchpaths)
    {
        if (fs_searchpaths->pack)
        {
            if (fs_searchpaths->pack->pkz) // [PS2_QUAKE]
            {
                PS2_PkzClose(fs_searchpaths->pack->pkz);
            }
            else
            {
                fclose(fs_searchpaths->pack->handle);
                if (fs_searchpaths->pack->asyncFd >= 0) // [PS2_QUAKE]
                {
                    close(fs_searchpaths->pack->asyncFd);
                }
            }
            Z_Free(fs_searchpaths->pack->files);
            Z_Free(fs_searchpaths->pack->hash); // [PS2_QUAKE]
            Z_Free(fs_searchpaths->pack);
        }
        next = fs_searchpaths->next;
        Z_Free(fs_searchpaths);
        fs_searchpaths = next;
    }

    //
    // flush all data, so it will be forced to reload
    //
    if (dedicated && !dedicated->value)
    {
        Cbuf_AddText("vid_restart\nsnd_restart\n");
    }

    Com_sprintf(fs_gamedir, sizeof(fs_gamedir), "%s/%s", fs_basedir->string, dir);

    if (!strcmp(dir, BASEDIRNAME) || (*dir == '\0'))
    {
        Cvar_FullSet("gamedir", "", CVAR_SERVERINFO | CVAR_NOSET);
        Cvar_FullSet("game", "", CVAR_LATCH | CVAR_SERVERINFO);
    }
    else
    {
        Cvar_FullSet("gamedir", dir, CVAR_SERVERINFO | CVAR_NOSET);
        if (fs_cddir->string[0])
        {
            FS_AddGameDirectory(va("%s/%s", fs_cddir->string, dir));
        }
        FS_AddGameDirectory(va("%s/%s", fs_basedir->string, dir));
    }
}

/*
================
FS_Link_f

Creates a filelink_t
================
*/
void FS_Link_f(void)
{
    filelink_t *l, **prev;

    if (Cmd_Argc() != 3)
    {
        Com_Printf("USAGE: link <from> <to>\n");
        return;
    }

    // see if the link already exists
    prev = &fs_links;
    for (l = fs_links; l; l = l->next)
    {
        if (!strcmp(l->from, Cmd_Argv(1)))
        {
            Z_Free(l->to);
            if (!strlen(Cmd_Argv(2)))
            { // delete it
                *prev = l->next;
                Z_Free(l->from);
                Z_Free(l);
                return;
            }
            l->to = Q_CopyString(Cmd_Argv(2));
            return;
        }
        prev = &l->next;
    }

    // create a new link
    l = Z_Malloc(sizeof(*l));
    l->next = fs_links;
    fs_links = l;
    l->from = Q_CopyString(Cmd_Argv(1));
    l->fromlength = strlen(l->from);
    l->to = Q_CopyString(Cmd_Argv(2));
}

/*
** FS_ListFiles
*/
char ** FS_ListFiles(char * findname, int * numfiles, unsigned musthave, unsigned canthave)
{
    char * s;
    int nfiles = 0;
    char ** list = 0;

    s = Sys_FindFirst(findname, musthave, canthave);
    while (s)
    {
        if (s[strlen(s) - 1] != '.')
        {
            nfiles++;
        }
        s = Sys_FindNext(musthave, canthave);
    }
    Sys_FindClose();

    if (!nfiles)
    {
        return NULL;
    }

    nfiles++; // add space for a guard
    *numfiles = nfiles;

    list = Z_Malloc(sizeof(char *) * nfiles);
    memset(list, 0, sizeof(char *) * nfiles);

    s = Sys_FindFirst(findname, musthave, canthave);
    nfiles = 0;
    while (s)
    {
        if (s[strlen(s) - 1] != '.')
        {
            list[nfiles] = Q_CopyString(s);
            #ifdef _WIN32
            strlwr(list[nfiles]);
            #endif // _WIN32
            nfiles++;
        }
        s = Sys_FindNext(musthave, canthave);
    }
    Sys_FindClose();

    return list;
}

/*
** FS_Dir_f
*/
void FS_Dir_f(void)
{
    char * path = NULL;
    char findname[1024];
    char wildcard[1024] = "*.*";
    char ** dirnames;
    int ndirs;

    if (Cmd_Argc() != 1)
    {
        strcpy(wildcard, Cmd_Argv(1));
    }

    while ((path = FS_NextPath(path)) != NULL)
    {
        char * tmp = findname;

        Com_sprintf(findname, sizeof(findname), "%s/%s", path, wildcard);

        while (*tmp != 0)
        {
            if (*tmp == '\\')
            {
                *tmp = '/';
            }
            tmp++;
        }
        Com_Printf("Directory of %s\n", findname);
        Com_Printf("----\n");

        if ((dirnames = FS_ListFiles(findname, &ndirs, 0, 0)) != 0)
        {
            int i;
            for (i = 0; i < ndirs - 1; i++)
            {
                if (strrchr(dirnames[i], '/'))
                {
                    Com_Printf("%s\n", strrchr(dirnames[i], '/') + 1);
                }
                else
                {
                    Com_Printf("%s\n", dirnames[i]);
                }
                Z_Free(dirnames[i]);
            }
            Z_Free(dirnames);
        }
        Com_Printf("\n");
    }
}

/*
============
FS_Path_f
============
*/
void FS_Path_f(void)
{
    searchpath_t * s;
    filelink_t * l;

    Com_Printf("Current search path:\n");
    for (s = fs_searchpaths; s; s = s->next)
    {
        if (s == fs_base_searchpaths)
        {
            Com_Printf("----------\n");
        }

        if (s->pack)
        {
            Com_Printf("%s (%i files)\n", s->pack->filename, s->pack->numfiles);
        }
        else
        {
            Com_Printf("%s\n", s->filename);
        }
    }

    Com_Printf("\nLinks:\n");
    for (l = fs_links; l; l = l->next)
    {
        Com_Printf("%s : %s\n", l->from, l->to);
    }
}

/*
================
FS_NextPath

Allows enumerating all of the directories in the search path
================
*/
char * FS_NextPath(char * prevpath)
{
    searchpath_t * s;
    char * prev;

    if (!prevpath)
    {
        return fs_gamedir;
    }

    prev = fs_gamedir;
    for (s = fs_searchpaths; s; s = s->next)
    {
        if (s->pack)
        {
            continue;
        }
        if (prevpath == prev)
        {
            return s->filename;
        }
        prev = s->filename;
    }

    return NULL;
}

/*
================
FS_SetDefaultBasePath

[PS2_QUAKE]:
Added for PS2 Quake so we can change the game path prior to
FS init and look for files in the USB drive or CDFS.
================
*/
void FS_SetDefaultBasePath(const char * path)
{
    if (path != NULL && *path != '\0')
    {
        strncpy(fs_default_base_path, path, sizeof(fs_default_base_path));
        fs_default_base_path[sizeof(fs_default_base_path) - 1] = 0;
    }
}

/*
================
FS_InitFilesystem
================
*/
void FS_InitFilesystem(void)
{
    Com_DPrintf("---- FS_InitFilesystem ----\n");

    Cmd_AddCommand("path", FS_Path_f);
    Cmd_AddCommand("link", FS_Link_f);
    Cmd_AddCommand("dir", FS_Dir_f);

    //
    // basedir <path>
    // allows the game to run from outside the data tree
    //
    fs_basedir = Cvar_Get("basedir", fs_default_base_path, CVAR_NOSET);

    //
    // cddir <path>
    // Logically concatenates the cddir after the basedir for
    // allows the game to run from outside the data tree
    //
    fs_cddir = Cvar_Get("cddir", "", CVAR_NOSET);
    if (fs_cddir->string[0])
    {
        FS_AddGameDirectory(va("%s/" BASEDIRNAME, fs_cddir->string));
    }

    //
    // start up with baseq2 by default
    //
    FS_AddGameDirectory(va("%s/" BASEDIRNAME, fs_basedir->string));

    // any set gamedirs will be freed up to here
    fs_base_searchpaths = fs_searchpaths;

    // check for game override
    fs_gamedirvar = Cvar_Get("game", "", CVAR_LATCH | CVAR_SERVERINFO);
    if (fs_gamedirvar->string[0])
    {
        FS_SetGamedir(fs_gamedirvar->string);
    }

    Com_DPrintf("fs_gamedir: %s\n", fs_gamedir);
    Com_DPrintf("fs_basedir: %s\n", fs_basedir->string);
    Com_DPrintf("fs_cddir:   %s\n", fs_cddir->string);

    Com_DPrintf("---- FS_InitFilesystem completed! ----\n");
}
