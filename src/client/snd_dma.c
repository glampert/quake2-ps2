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
// snd_dma.c -- main control for any streaming sound output device

#include "client.h"
#include "ps2/audio/sound_load.h" // [PS2_QUAKE]: mid-level loads through the background loader
#include "snd_loc.h"

void S_Play(void);
void S_SoundList(void);
void S_Update_();
void S_StopAllSounds(void);

// =======================================================================
// Internal sound data & structures
// =======================================================================

// only begin attenuating sound volumes when outside the FULLVOLUME range
#define SOUND_FULLVOLUME 80
#define SOUND_LOOPATTENUATE 0.003

int s_registration_sequence;
channel_t channels[MAX_CHANNELS];

qboolean snd_initialized = false;
int sound_started = 0;

dma_t dma;

vec3_t listener_origin;
vec3_t listener_forward;
vec3_t listener_right;
vec3_t listener_up;

// The local cooperative listener comes from the authoritative second client,
// not from the primary client's prediction or an unrelated sound stream.
static vec3_t listener_second_origin;
static vec3_t listener_second_right;
static qboolean listener_second_active;

static qboolean S_IsLocalListenerEntity(int entnum)
{
    return entnum == cl.playernum + 1 ||
           (listener_second_active && entnum == 2);
}

qboolean s_registering;

int soundtime;   // sample PAIRS
int paintedtime; // sample PAIRS

// during registration it is possible to have more sounds
// than could actually be referenced during gameplay,
// because we don't want to free anything until we are
// sure we won't need it.
#define MAX_SFX (MAX_SOUNDS * 2)
sfx_t known_sfx[MAX_SFX];
int num_sfx;

// Only caches we deliberately evicted are eligible for audible loop reload.
// Missing/corrupt samples keep the stock behavior (no repeated synchronous
// request for every frame), and no sfx_t layout or decoded sample changes.
static byte s_coopEvicted[MAX_SFX];
static unsigned s_coopLoopRetryAt[MAX_SFX];

static void S_ResetCoopEviction(sfx_t *sfx)
{
    int slot = (int)(sfx - known_sfx);
    s_coopEvicted[slot] = 0;
    s_coopLoopRetryAt[slot] = 0;
}

// A valid WAV whose optional cache could not fit is also reloadable. In
// particular, an ambient sample may have hit pressure on its first load
// during precache rather than being evicted after a successful decode.
void S_MarkCoopSoundDeferred(sfx_t *sfx)
{
    int slot = (int)(sfx - known_sfx);
    s_coopEvicted[slot] = 1;
    s_coopLoopRetryAt[slot] = 0;
}


#define MAX_PLAYSOUNDS 128
playsound_t s_playsounds[MAX_PLAYSOUNDS];
playsound_t s_freeplays;
playsound_t s_pendingplays;

int s_beginofs;

cvar_t * s_volume;
cvar_t * s_testsound;
cvar_t * s_loadas8bit;
cvar_t * s_khz;
cvar_t * s_show;
cvar_t * s_mixahead;
cvar_t * s_primary;

int s_rawend;
portable_samplepair_t s_rawsamples[MAX_RAW_SAMPLES];

// ====================================================================
// User-setable variables
// ====================================================================

void S_SoundInfo_f(void)
{
    if (!sound_started)
    {
        Com_Printf("sound system not started\n");
        return;
    }

    Com_Printf("%5d stereo\n", dma.channels - 1);
    Com_Printf("%5d samples\n", dma.samples);
    Com_Printf("%5d samplepos\n", dma.samplepos);
    Com_Printf("%5d samplebits\n", dma.samplebits);
    Com_Printf("%5d submission_chunk\n", dma.submission_chunk);
    Com_Printf("%5d speed\n", dma.speed);
    Com_Printf("%p dma buffer\n", dma.buffer);
}

/*
================
S_Init
================
*/
void S_Init(void)
{
    cvar_t * cv;
    Com_Printf("---- Sound initialization ----\n");

    cv = Cvar_Get("s_initsound", "1", 0);
    if (!cv->value)
    {
        Com_Printf("not initializing.\n");
    }
    else
    {
        s_volume = Cvar_Get("s_volume", "0.7", CVAR_ARCHIVE);
        // [PS2_QUAKE]: 22 rather than id's 11 - the PS2 backend upsamples to the SPU2's
        // native 48kHz regardless, and 22050 also matches the audio in the .cin videos,
        // which spares us a snd_restart every time one plays. See ps2/audio/snd.cpp.
        s_khz = Cvar_Get("s_khz", "22", CVAR_ARCHIVE);
        s_loadas8bit = Cvar_Get("s_loadas8bit", "1", CVAR_ARCHIVE);
        s_mixahead = Cvar_Get("s_mixahead", "0.2", CVAR_ARCHIVE);
        s_show = Cvar_Get("s_show", "0", 0);
        s_testsound = Cvar_Get("s_testsound", "0", 0);
        s_primary = Cvar_Get("s_primary", "0", CVAR_ARCHIVE); // win32 specific

        Cmd_AddCommand("play", S_Play);
        Cmd_AddCommand("stopsound", S_StopAllSounds);
        Cmd_AddCommand("soundlist", S_SoundList);
        Cmd_AddCommand("soundinfo", S_SoundInfo_f);

        if (!SNDDMA_Init())
        {
            return;
        }

        S_InitScaletable();

        sound_started = 1;
        num_sfx = 0;

        soundtime = 0;
        paintedtime = 0;

        Com_Printf("sound sampling rate: %i\n", dma.speed);

        S_StopAllSounds();
    }

    Com_Printf("------------------------------------\n");
}

// =======================================================================
// Shutdown sound engine
// =======================================================================

void S_Shutdown(void)
{
    int i;
    sfx_t * sfx;

    if (!sound_started)
        return;

    PS2_SoundLoadsDrain(); // [PS2_QUAKE]: the caches freed below may still be arriving

    SNDDMA_Shutdown();

    sound_started = 0;

    Cmd_RemoveCommand("play");
    Cmd_RemoveCommand("stopsound");
    Cmd_RemoveCommand("soundlist");
    Cmd_RemoveCommand("soundinfo");

    // free all sounds
    for (i = 0, sfx = known_sfx; i < num_sfx; i++, sfx++)
    {
        if (!sfx->name[0])
            continue;
        S_FreeSoundCache(sfx->cache);
        memset(sfx, 0, sizeof(*sfx));
    }

    num_sfx = 0;
}

// =======================================================================
// Load a sound
// =======================================================================

/*
==================
S_FindName
==================
*/
sfx_t * S_FindName(const char * name, qboolean create)
{
    int i;
    sfx_t * sfx;

    if (!name)
        Com_Error(ERR_FATAL, "S_FindName: NULL\n");
    if (!name[0])
        Com_Error(ERR_FATAL, "S_FindName: empty name\n");

    if (strlen(name) >= MAX_QPATH)
        Com_Error(ERR_FATAL, "Sound name too long: %s", name);

    // see if already loaded
    for (i = 0; i < num_sfx; i++)
        if (!strcmp(known_sfx[i].name, name))
        {
            return &known_sfx[i];
        }

    if (!create)
        return NULL;

    // find a free sfx
    for (i = 0; i < num_sfx; i++)
        if (!known_sfx[i].name[0])
            // registration_sequence < s_registration_sequence)
            break;

    if (i == num_sfx)
    {
        if (num_sfx == MAX_SFX)
            Com_Error(ERR_FATAL, "S_FindName: out of sfx_t");
        num_sfx++;
    }

    sfx = &known_sfx[i];
    memset(sfx, 0, sizeof(*sfx));
    S_ResetCoopEviction(sfx);
    strcpy(sfx->name, name);
    sfx->registration_sequence = s_registration_sequence;

    return sfx;
}

/*
==================
S_AliasName

==================
*/
sfx_t * S_AliasName(char * aliasname, char * truename)
{
    sfx_t * sfx;
    char * s;
    int i;

    s = Z_Malloc(MAX_QPATH);
    strcpy(s, truename);

    // find a free sfx
    for (i = 0; i < num_sfx; i++)
        if (!known_sfx[i].name[0])
            break;

    if (i == num_sfx)
    {
        if (num_sfx == MAX_SFX)
            Com_Error(ERR_FATAL, "S_FindName: out of sfx_t");
        num_sfx++;
    }

    sfx = &known_sfx[i];
    memset(sfx, 0, sizeof(*sfx));
    S_ResetCoopEviction(sfx);
    strcpy(sfx->name, aliasname);
    sfx->registration_sequence = s_registration_sequence;
    sfx->truename = s;

    return sfx;
}

/*
=====================
S_BeginRegistration

=====================
*/
void S_BeginRegistration(void)
{
    PS2_SoundLoadsDrain(); // [PS2_QUAKE]: S_EndRegistration clears sfx slots a background read may still be for
    s_registration_sequence++;
    s_registering = true;
}

/*
==================
S_RegisterSound

==================
*/
sfx_t * S_RegisterSound(const char * name)
{
    sfx_t * sfx;

    if (!sound_started)
        return NULL;

    sfx = S_FindName(name, true);
    sfx->registration_sequence = s_registration_sequence;

    if (!s_registering)
        S_LoadSound(sfx);

    return sfx;
}

/*
=====================
S_ReclaimInactiveSounds

Mandatory level/render allocation retry on the main EE thread, only in local
co-op. Release decoded PCM cache memory, never names/aliases/registrations,
active channel data, queued events or background I/O. The heap is not locked
by the caller. The same sound will load again through S_LoadSound when needed.
Returns the exact allocated byte count reclaimed (no I/O or allocation here).
=====================
*/
size_t S_ReclaimInactiveSounds(void)
{
    byte pinned[MAX_SFX];
    playsound_t *ps;
    sfx_t *sfx;
    size_t reclaimed = 0;
    int i, slot;

    if (!sound_started || !SV_LocalCoopEnabled())
        return 0;

    memset(pinned, 0, sizeof(pinned));
    for (i = 0; i < MAX_CHANNELS; i++)
    {
        if (channels[i].sfx)
            pinned[channels[i].sfx - known_sfx] = 1;
    }
    // A queued sound holds an sfx, even before its playback channel exists.
    // Avoid evicting it between S_StartSound and S_IssuePlaysound.
    if (s_pendingplays.next)
    {
        for (ps = s_pendingplays.next; ps != &s_pendingplays; ps = ps->next)
        {
            if (ps->sfx)
            {
                slot = (int)(ps->sfx - known_sfx);
                pinned[slot] = 1;
            }
        }
    }

    for (i = 0, sfx = known_sfx; i < num_sfx; i++, sfx++)
    {
        sfxcache_t *sc = sfx->cache;
        if (!sc || pinned[i] || PS2_SoundLoadPending(sfx))
            continue;

        reclaimed += (size_t)sc->length * (size_t)sc->width + sizeof(*sc);
        sfx->cache = NULL;
        S_FreeSoundCache(sc);
        S_MarkCoopSoundDeferred(sfx);
    }
    return reclaimed;
}

// A cold co-op world/model registration needs contiguous blocks, not just
// a large total of free bytes. Retire the outgoing level's decoded PCM
// before new world textures and alias hunks divide those blocks. The modern
// registration then loads sound after render assets and remains reloadable.
void S_PrepareCoopLevelAssets(void)
{
    if (!SV_LocalCoopEnabled()) return;
    PS2_SoundLoadsDrain();
    S_StopAllSounds();
    S_ReclaimInactiveSounds();
}

/*
=====================
S_EndRegistration

=====================
*/
void S_EndRegistration(void)
{
    int i;
    sfx_t * sfx;
    int size;

    // free any sounds not from this registration sequence
    for (i = 0, sfx = known_sfx; i < num_sfx; i++, sfx++)
    {
        if (!sfx->name[0])
            continue;
        if (sfx->registration_sequence != s_registration_sequence)
        {                                      // don't need this sound
            S_FreeSoundCache(sfx->cache);      // may be a leftover from a server
            S_ResetCoopEviction(sfx);
            memset(sfx, 0, sizeof(*sfx));      // that didn't finish loading
        }
        else
        { // make sure it is paged in
            if (sfx->cache)
            {
                size = sfx->cache->length * sfx->cache->width;
                Com_PageInMemory((byte *)sfx->cache, size);
            }
        }
    }

    // load everything in
    for (i = 0, sfx = known_sfx; i < num_sfx; i++, sfx++)
    {
        if (!sfx->name[0])
            continue;
        S_LoadSound(sfx);
    }

    s_registering = false;
}

//=============================================================================

/*
=================
S_PickChannel
=================
*/
channel_t * S_PickChannel(int entnum, int entchannel)
{
    int ch_idx;
    int first_to_die;
    int life_left;
    channel_t * ch;

    if (entchannel < 0)
        Com_Error(ERR_DROP, "S_PickChannel: entchannel<0");

    // Check for replacement sound, or find the best one to replace
    first_to_die = -1;
    life_left = 0x7fffffff;
    for (ch_idx = 0; ch_idx < MAX_CHANNELS; ch_idx++)
    {
        if (entchannel != 0 // channel 0 never overrides
            && channels[ch_idx].entnum == entnum && channels[ch_idx].entchannel == entchannel)
        { // always override sound from same entity
            first_to_die = ch_idx;
            break;
        }

        // don't let monster sounds override player sounds
        if (S_IsLocalListenerEntity(channels[ch_idx].entnum) && !S_IsLocalListenerEntity(entnum) && channels[ch_idx].sfx)
            continue;

        if (channels[ch_idx].end - paintedtime < life_left)
        {
            life_left = channels[ch_idx].end - paintedtime;
            first_to_die = ch_idx;
        }
    }

    if (first_to_die == -1)
        return NULL;

    ch = &channels[first_to_die];
    memset(ch, 0, sizeof(*ch));

    return ch;
}

/*
=================
S_SpatializeOrigin

Used for spatializing channels and autosounds
=================
*/
static void S_SpatializeListener(vec3_t origin, const vec3_t listener, const vec3_t right, float master_vol, float dist_mult, int * left_vol, int * right_vol)
{
    vec_t dot;
    vec_t dist;
    vec_t lscale, rscale, scale;
    vec3_t source_vec;

    if (cls.state != ca_active)
    {
        *left_vol = *right_vol = 255;
        return;
    }

    // calculate stereo seperation and distance attenuation
    VectorSubtract(origin, listener, source_vec);

    dist = VectorNormalize(source_vec);
    dist -= SOUND_FULLVOLUME;
    if (dist < 0)
        dist = 0;      // close enough to be at full volume
    dist *= dist_mult; // different attenuation levels

    dot = DotProduct(right, source_vec);

    if (dma.channels == 1 || !dist_mult)
    { // no attenuation = no spatialization
        rscale = 1.0;
        lscale = 1.0;
    }
    else
    {
        rscale = 0.5 * (1.0 + dot);
        lscale = 0.5 * (1.0 - dot);
    }

    // add in distance effect
    scale = (1.0 - dist) * rscale;
    *right_vol = (int)(master_vol * scale);
    if (*right_vol < 0)
        *right_vol = 0;

    scale = (1.0 - dist) * lscale;
    *left_vol = (int)(master_vol * scale);
    if (*left_vol < 0)
        *left_vol = 0;
}

// One shared stereo output: choose the stronger contribution per channel
// from the two viewpoints, rather than adding duplicate copies of a sound.
// The single-player branch retains exactly the old attenuation/panning.
void S_SpatializeOrigin(vec3_t origin, float master_vol, float dist_mult, int * left_vol, int * right_vol)
{
    int left, right;
    S_SpatializeListener(origin, listener_origin, listener_right, master_vol, dist_mult, left_vol, right_vol);
    if (listener_second_active)
    {
        S_SpatializeListener(origin, listener_second_origin, listener_second_right, master_vol, dist_mult, &left, &right);
        if (left > *left_vol) *left_vol = left;
        if (right > *right_vol) *right_vol = right;
    }
}

/*
=================
S_Spatialize
=================
*/
void S_Spatialize(channel_t * ch)
{
    vec3_t origin;

    // anything coming from the view entity will always be full volume
    if (S_IsLocalListenerEntity(ch->entnum))
    {
        ch->leftvol = ch->master_vol;
        ch->rightvol = ch->master_vol;
        return;
    }

    if (ch->fixed_origin)
    {
        VectorCopy(ch->origin, origin);
    }
    else
        CL_GetEntitySoundOrigin(ch->entnum, origin);

    S_SpatializeOrigin(origin, ch->master_vol, ch->dist_mult, &ch->leftvol, &ch->rightvol);
}

/*
=================
S_AllocPlaysound
=================
*/
playsound_t * S_AllocPlaysound(void)
{
    playsound_t * ps;

    ps = s_freeplays.next;
    if (ps == &s_freeplays)
        return NULL; // no free playsounds

    // unlink from freelist
    ps->prev->next = ps->next;
    ps->next->prev = ps->prev;

    return ps;
}

/*
=================
S_FreePlaysound
=================
*/
void S_FreePlaysound(playsound_t * ps)
{
    // unlink from channel
    ps->prev->next = ps->next;
    ps->next->prev = ps->prev;

    // add to free list
    ps->next = s_freeplays.next;
    s_freeplays.next->prev = ps;
    ps->prev = &s_freeplays;
    s_freeplays.next = ps;
}

/*
===============
S_IssuePlaysound

Take the next playsound and begin it on the channel
This is never called directly by S_Play*, but only
by the update loop.
===============
*/
void S_IssuePlaysound(playsound_t * ps)
{
    channel_t * ch;
    sfxcache_t * sc;

    if (s_show->value)
        Com_Printf("Issue %i\n", ps->begin);

    // [PS2_QUAKE]: the load comes first, before a channel is taken. id's code loaded after and
    // dereferenced the result unchecked, a crash for any sound that failed to load. A sound still
    // in the background loader's hands is tried again 10 ms on, until its deadline; past it, or
    // for a sound that failed, the playsound is dropped. The requeue lands strictly after
    // paintedtime, so S_PaintChannels' issue loop always moves on.
    sc = S_LoadSound(ps->sfx);
    if (!sc)
    {
        if (PS2_SoundLoadPending(ps->sfx) && paintedtime < ps->deadline)
        {
            ps->prev->next = ps->next;
            ps->next->prev = ps->prev;
            ps->begin = paintedtime + dma.speed / 100;
            S_LinkPlaysound(ps);
        }
        else
        {
            S_FreePlaysound(ps);
        }
        return;
    }

    // pick a channel to play on
    ch = S_PickChannel(ps->entnum, ps->entchannel);
    if (!ch)
    {
        S_FreePlaysound(ps);
        return;
    }

    // spatialize
    if (ps->attenuation == ATTN_STATIC)
        ch->dist_mult = ps->attenuation * 0.001;
    else
        ch->dist_mult = ps->attenuation * 0.0005;
    ch->master_vol = ps->volume;
    ch->entnum = ps->entnum;
    ch->entchannel = ps->entchannel;
    ch->sfx = ps->sfx;
    VectorCopy(ps->origin, ch->origin);
    ch->fixed_origin = ps->fixed_origin;

    S_Spatialize(ch);

    ch->pos = 0;
    ch->end = paintedtime + sc->length; // [PS2_QUAKE]: loaded above

    // free the playsound
    S_FreePlaysound(ps);
}

struct sfx_s * S_RegisterSexedSound(entity_state_t * ent, char * base)
{
    int n;
    char * p;
    struct sfx_s * sfx;
    FILE * f;
    char model[MAX_QPATH];
    char sexedFilename[MAX_QPATH];
    char maleFilename[MAX_QPATH];

    // determine what model the client is using
    model[0] = 0;
    n = CS_PLAYERSKINS + ent->number - 1;
    if (cl.configstrings[n][0])
    {
        p = strchr(cl.configstrings[n], '\\');
        if (p)
        {
            p += 1;
            strcpy(model, p);
            p = strchr(model, '/');
            if (p)
                *p = 0;
        }
    }
    // if we can't figure it out, they're male
    if (!model[0])
        strcpy(model, "male");

    // see if we already know of the model specific sound
    Com_sprintf(sexedFilename, sizeof(sexedFilename), "#players/%s/%s", model, base + 1);
    sfx = S_FindName(sexedFilename, false);

    if (!sfx)
    {
        // no, so see if it exists
        FS_FOpenFile(&sexedFilename[1], &f);
        if (f)
        {
            // yes, close the file and register it
            FS_FCloseFile(f);
            sfx = S_RegisterSound(sexedFilename);
        }
        else
        {
            // no, revert to the male sound in the pak0.pak
            Com_sprintf(maleFilename, sizeof(maleFilename), "player/%s/%s", "male", base + 1);
            sfx = S_AliasName(sexedFilename, maleFilename);
        }
    }

    return sfx;
}

// =======================================================================
// Start a sound effect
// =======================================================================

/*
====================
S_StartSound

Validates the parms and ques the sound up
if pos is NULL, the sound will be dynamically sourced from the entity
Entchannel 0 will never override a playing sound
====================
*/
void S_StartSound(vec3_t origin, int entnum, int entchannel, sfx_t * sfx, float fvol, float attenuation, float timeofs)
{
    sfxcache_t * sc;
    int vol;
    playsound_t * ps;
    int start;

    if (!sound_started)
        return;

    if (!sfx)
        return;

    if (sfx->name[0] == '*')
        sfx = S_RegisterSexedSound(&cl_entities[entnum].current, sfx->name);

    // make sure the sound is loaded
    sc = S_LoadSound(sfx);
    if (!sc && !PS2_SoundLoadPending(sfx)) // [PS2_QUAKE]: a sound still loading is queued below and plays when it lands
        return; // couldn't load the sound's data

    vol = fvol * 255;

    // make the playsound_t
    ps = S_AllocPlaysound();
    if (!ps)
        return;

    if (origin)
    {
        VectorCopy(origin, ps->origin);
        ps->fixed_origin = true;
    }
    else
        ps->fixed_origin = false;

    ps->entnum = entnum;
    ps->entchannel = entchannel;
    ps->attenuation = attenuation;
    ps->volume = vol;
    ps->sfx = sfx;

    // drift s_beginofs
    start = cl.frame.servertime * 0.001 * dma.speed + s_beginofs;
    if (start < paintedtime)
    {
        start = paintedtime;
        s_beginofs = start - (cl.frame.servertime * 0.001 * dma.speed);
    }
    else if (start > paintedtime + 0.3 * dma.speed)
    {
        start = paintedtime + 0.1 * dma.speed;
        s_beginofs = start - (cl.frame.servertime * 0.001 * dma.speed);
    }
    else
    {
        s_beginofs -= 10;
    }

    if (!timeofs)
        ps->begin = paintedtime;
    else
        ps->begin = start + timeofs * dma.speed;

    // [PS2_QUAKE]: how long S_IssuePlaysound keeps retrying a sound still loading: half a second.
    ps->deadline = ps->begin + dma.speed / 2;

    S_LinkPlaysound(ps); // [PS2_QUAKE]: the sort, shared with S_IssuePlaysound's retry
}

/*
==================
S_LinkPlaysound

[PS2_QUAKE]: S_StartSound's sort into the pending list, so S_IssuePlaysound can requeue a
playsound whose sound is still loading. 'ps' must be unlinked.
==================
*/
void S_LinkPlaysound(playsound_t * ps)
{
    playsound_t * sort;

    // sort into the pending sound list
    for (sort = s_pendingplays.next;
         sort != &s_pendingplays && sort->begin < ps->begin;
         sort = sort->next)
        ;

    ps->next = sort;
    ps->prev = sort->prev;

    ps->next->prev = ps;
    ps->prev->next = ps;
}

/*
==================
S_StartLocalSound
==================
*/
void S_StartLocalSound(const char * sound)
{
    sfx_t * sfx;

    if (!sound_started)
        return;

    sfx = S_RegisterSound(sound);
    if (!sfx)
    {
        Com_Printf("S_StartLocalSound: can't cache %s\n", sound);
        return;
    }
    S_StartSound(NULL, cl.playernum + 1, 0, sfx, 1, 1, 0);
}

/*
==================
S_ClearBuffer
==================
*/
void S_ClearBuffer(void)
{
    int clear;

    if (!sound_started)
        return;

    s_rawend = 0;

    if (dma.samplebits == 8)
        clear = 0x80;
    else
        clear = 0;

    SNDDMA_BeginPainting();
    if (dma.buffer)
        memset(dma.buffer, clear, dma.samples * dma.samplebits / 8);
    SNDDMA_Submit();
}

/*
==================
S_StopAllSounds
==================
*/
void S_StopAllSounds(void)
{
    listener_second_active = false;
    int i;

    if (!sound_started)
        return;

    // clear all the playsounds
    memset(s_playsounds, 0, sizeof(s_playsounds));
    s_freeplays.next = s_freeplays.prev = &s_freeplays;
    s_pendingplays.next = s_pendingplays.prev = &s_pendingplays;

    for (i = 0; i < MAX_PLAYSOUNDS; i++)
    {
        s_playsounds[i].prev = &s_freeplays;
        s_playsounds[i].next = s_freeplays.next;
        s_playsounds[i].prev->next = &s_playsounds[i];
        s_playsounds[i].next->prev = &s_playsounds[i];
    }

    // clear all the channels
    memset(channels, 0, sizeof(channels));

    S_ClearBuffer();
}

/*
==================
S_AddLoopSounds

Entities with a ->sound field will generated looped sounds
that are automatically started, stopped, and merged together
as the entities are sent to the client
==================
*/
void S_AddLoopSounds(void)
{
    int i, j;
    int sounds[MAX_EDICTS];
    int left, right, left_total, right_total;
    channel_t * ch;
    sfx_t * sfx;
    sfxcache_t * sc;
    int num;
    entity_state_t * ent;

    if (cl_paused->value)
        return;

    if (cls.state != ca_active)
        return;

    if (!cl.sound_prepped)
        return;

    for (i = 0; i < cl.frame.num_entities; i++)
    {
        num = (cl.frame.parse_entities + i) & (MAX_PARSE_ENTITIES - 1);
        ent = &cl_parse_entities[num];
        sounds[i] = ent->sound;
    }

    for (i = 0; i < cl.frame.num_entities; i++)
    {
        if (!sounds[i])
            continue;

        sfx = cl.sound_precache[sounds[i]];
        if (!sfx)
            continue; // bad sound effect
        sc = sfx->cache;
        // A sample absent for unrelated reasons still follows stock behavior.
        // Our evicted loops compute audibility first, then reload on demand.
        if (!sc && (!SV_LocalCoopEnabled() || !s_coopEvicted[sfx - known_sfx]))
            continue;

        num = (cl.frame.parse_entities + i) & (MAX_PARSE_ENTITIES - 1);
        ent = &cl_parse_entities[num];

        // find the total contribution of all sounds of this type
        S_SpatializeOrigin(ent->origin, 255.0, SOUND_LOOPATTENUATE,
                           &left_total, &right_total);
        for (j = i + 1; j < cl.frame.num_entities; j++)
        {
            if (sounds[j] != sounds[i])
                continue;
            sounds[j] = 0; // don't check this again later

            num = (cl.frame.parse_entities + j) & (MAX_PARSE_ENTITIES - 1);
            ent = &cl_parse_entities[num];

            S_SpatializeOrigin(ent->origin, 255.0, SOUND_LOOPATTENUATE,
                               &left, &right);
            left_total += left;
            right_total += right;
        }

        if (left_total == 0 && right_total == 0)
            continue; // not audible

        if (!sc)
        {
            const int slot = (int)(sfx - known_sfx);
            const unsigned now = (unsigned)Sys_Milliseconds();
            if (PS2_SoundLoadPending(sfx))
                continue;
            // Under pressure the optional reload may fail: no retry storm,
            // but ask again if the loop is still audible and room frees up.
            if (s_coopLoopRetryAt[slot] != 0 &&
                (int)(now - s_coopLoopRetryAt[slot]) < 0)
                continue;
            sc = S_LoadSound(sfx);
            if (!sc)
            {
                s_coopLoopRetryAt[slot] = now + 250;
                continue;
            }
            s_coopEvicted[slot] = 0;
            s_coopLoopRetryAt[slot] = 0;
        }

        // allocate a channel
        ch = S_PickChannel(0, 0);
        if (!ch)
            return;

        if (left_total > 255)
            left_total = 255;
        if (right_total > 255)
            right_total = 255;
        ch->leftvol = left_total;
        ch->rightvol = right_total;
        ch->autosound = true; // remove next frame
        ch->sfx = sfx;
        ch->pos = paintedtime % sc->length;
        ch->end = paintedtime + sc->length - ch->pos;
    }
}

//=============================================================================

/*
============
S_RawSamples

Cinematic streaming and voice over network
============
*/
void S_RawSamples(int samples, int rate, int width, int channels, byte * data)
{
    int i;
    int src, dst;
    float scale;

    if (!sound_started)
        return;

    if (s_rawend < paintedtime)
        s_rawend = paintedtime;
    scale = (float)rate / dma.speed;

    //Com_Printf ("%i < %i < %i\n", soundtime, paintedtime, s_rawend);
    if (channels == 2 && width == 2)
    {
        if (scale == 1.0)
        { // optimized case
            for (i = 0; i < samples; i++)
            {
                dst = s_rawend & (MAX_RAW_SAMPLES - 1);
                s_rawend++;
                s_rawsamples[dst].left =
                LittleShort(((short *)data)[i * 2]) << 8;
                s_rawsamples[dst].right =
                LittleShort(((short *)data)[i * 2 + 1]) << 8;
            }
        }
        else
        {
            for (i = 0;; i++)
            {
                src = i * scale;
                if (src >= samples)
                    break;
                dst = s_rawend & (MAX_RAW_SAMPLES - 1);
                s_rawend++;
                s_rawsamples[dst].left =
                LittleShort(((short *)data)[src * 2]) << 8;
                s_rawsamples[dst].right =
                LittleShort(((short *)data)[src * 2 + 1]) << 8;
            }
        }
    }
    else if (channels == 1 && width == 2)
    {
        for (i = 0;; i++)
        {
            src = i * scale;
            if (src >= samples)
                break;
            dst = s_rawend & (MAX_RAW_SAMPLES - 1);
            s_rawend++;
            s_rawsamples[dst].left =
            LittleShort(((short *)data)[src]) << 8;
            s_rawsamples[dst].right =
            LittleShort(((short *)data)[src]) << 8;
        }
    }
    else if (channels == 2 && width == 1)
    {
        for (i = 0;; i++)
        {
            src = i * scale;
            if (src >= samples)
                break;
            dst = s_rawend & (MAX_RAW_SAMPLES - 1);
            s_rawend++;
            s_rawsamples[dst].left =
            ((char *)data)[src * 2] << 16;
            s_rawsamples[dst].right =
            ((char *)data)[src * 2 + 1] << 16;
        }
    }
    else if (channels == 1 && width == 1)
    {
        for (i = 0;; i++)
        {
            src = i * scale;
            if (src >= samples)
                break;
            dst = s_rawend & (MAX_RAW_SAMPLES - 1);
            s_rawend++;
            s_rawsamples[dst].left =
            (((byte *)data)[src] - 128) << 16;
            s_rawsamples[dst].right = (((byte *)data)[src] - 128) << 16;
        }
    }
}

//=============================================================================

/*
============
S_Update

Called once each time through the main loop
============
*/
void S_Update(vec3_t origin, vec3_t forward, vec3_t right, vec3_t up)
{
    int i;
    int total;
    channel_t * ch;
    channel_t * combine;

    if (!sound_started)
        return;

    // if the laoding plaque is up, clear everything
    // out to make sure we aren't looping a dirty
    // dma buffer while loading
    if (cls.disable_screen)
    {
        listener_second_active = false;
        S_ClearBuffer();
        return;
    }

    // rebuild scale tables if volume is modified
    if (s_volume->modified)
        S_InitScaletable();

    VectorCopy(origin, listener_origin);
    VectorCopy(forward, listener_forward);
    VectorCopy(right, listener_right);
    VectorCopy(up, listener_up);

    listener_second_active = false;
    if (cls.state == ca_active && SV_LocalCoopActive())
    {
        player_state_t second;
        listener_second_active = SV_LocalCoopState(&second, NULL);
        if (listener_second_active)
        {
            for (i = 0; i < 3; i++)
                listener_second_origin[i] = second.pmove.origin[i] * 0.125f + second.viewoffset[i];
            AngleVectors(second.viewangles, NULL, listener_second_right, NULL);
        }
    }

    combine = NULL;

    // update spatialization for dynamic sounds
    ch = channels;
    for (i = 0; i < MAX_CHANNELS; i++, ch++)
    {
        if (!ch->sfx)
            continue;
        if (ch->autosound)
        { // autosounds are regenerated fresh each frame
            memset(ch, 0, sizeof(*ch));
            continue;
        }
        S_Spatialize(ch); // respatialize channel
        if (!ch->leftvol && !ch->rightvol)
        {
            memset(ch, 0, sizeof(*ch));
            continue;
        }
    }

    // add loopsounds
    S_AddLoopSounds();

    //
    // debugging output
    //
    if (s_show->value)
    {
        total = 0;
        ch = channels;
        for (i = 0; i < MAX_CHANNELS; i++, ch++)
            if (ch->sfx && (ch->leftvol || ch->rightvol))
            {
                Com_Printf("%3i %3i %s\n", ch->leftvol, ch->rightvol, ch->sfx->name);
                total++;
            }

        Com_Printf("----(%i)---- painted: %i\n", total, paintedtime);
    }

    // mix some sound
    S_Update_();
}

void GetSoundtime(void)
{
    int samplepos;
    static int buffers;
    static int oldsamplepos;
    int fullsamples;

    fullsamples = dma.samples / dma.channels;

    // it is possible to miscount buffers if it has wrapped twice between
    // calls to S_Update.  Oh well.
    samplepos = SNDDMA_GetDMAPos();

    if (samplepos < oldsamplepos)
    {
        buffers++; // buffer wrapped

        if (paintedtime > 0x40000000)
        { // time to chop things off to avoid 32 bit limits
            buffers = 0;
            paintedtime = fullsamples;
            S_StopAllSounds();
        }
    }
    oldsamplepos = samplepos;

    soundtime = buffers * fullsamples + samplepos / dma.channels;
}

void S_Update_(void)
{
    unsigned endtime;
    int samps;

    if (!sound_started)
        return;

    SNDDMA_BeginPainting();

    if (!dma.buffer)
        return;

    // Updates DMA time
    GetSoundtime();

    // check to make sure that we haven't overshot
    if (paintedtime < soundtime)
    {
        Com_DPrintf("S_Update_ : overflow\n");
        paintedtime = soundtime;
    }

    // mix ahead of current position
    endtime = soundtime + s_mixahead->value * dma.speed;
    //endtime = (soundtime + 4096) & ~4095;

    // mix to an even submission block size
    endtime = (endtime + dma.submission_chunk - 1) & ~(dma.submission_chunk - 1);
    samps = dma.samples >> (dma.channels - 1);
    if (endtime - soundtime > samps)
        endtime = soundtime + samps;

    S_PaintChannels(endtime);

    SNDDMA_Submit();
}

/*
===============================================================================

console functions

===============================================================================
*/

void S_Play(void)
{
    int i;
    char name[256];
    sfx_t * sfx;

    i = 1;
    while (i < Cmd_Argc())
    {
        if (!strrchr(Cmd_Argv(i), '.'))
        {
            strcpy(name, Cmd_Argv(i));
            strcat(name, ".wav");
        }
        else
            strcpy(name, Cmd_Argv(i));
        sfx = S_RegisterSound(name);
        S_StartSound(NULL, cl.playernum + 1, 0, sfx, 1.0, 1.0, 0);
        i++;
    }
}

void S_SoundList(void)
{
    int i;
    sfx_t * sfx;
    sfxcache_t * sc;
    int size, total;

    total = 0;
    for (sfx = known_sfx, i = 0; i < num_sfx; i++, sfx++)
    {
        if (!sfx->registration_sequence)
            continue;
        sc = sfx->cache;
        if (sc)
        {
            size = sc->length * sc->width * (sc->stereo + 1);
            total += size;
            if (sc->loopstart >= 0)
                Com_Printf("L");
            else
                Com_Printf(" ");
            Com_Printf("(%2db) %6i : %s\n", sc->width * 8, size, sfx->name);
        }
        else
        {
            if (sfx->name[0] == '*')
                Com_Printf("  placeholder : %s\n", sfx->name);
            else
                Com_Printf("  not loaded  : %s\n", sfx->name);
        }
    }
    Com_Printf("Total resident: %i\n", total);
}
