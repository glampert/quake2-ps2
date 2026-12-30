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
// cl_view.c -- player rendering positioning

#include "client.h"
#include "ps2/debug/engine_profile.h" // [PS2_QUAKE]
#include "ps2/debug/load_trace.h" // [PS2_QUAKE]

//=============
//
// development tools for weapons
//
int gun_frame;
struct model_s * gun_model;

//=============

cvar_t * crosshair;
cvar_t * crosshair_scale; // [PS2_QUAKE]
cvar_t * cl_testparticles;
cvar_t * cl_testentities;
cvar_t * cl_testlights;
cvar_t * cl_testblend;
cvar_t * cl_stats;

int r_numdlights;
dlight_t r_dlights[MAX_DLIGHTS];

int r_numentities;
entity_t r_entities[MAX_ENTITIES];
static qboolean r_splitScene;
static player_state_t r_second_current, r_second_previous;
static int r_second_frame;
static qboolean r_second_valid;

void V_LocalCoopClear(void)
{
    r_second_valid = false;
    r_splitScene = false;
}

int r_numparticles;
particle_t r_particles[MAX_PARTICLES];

lightstyle_t r_lightstyles[MAX_LIGHTSTYLES];

char cl_weaponmodels[MAX_CLIENTWEAPONMODELS][MAX_QPATH];
int num_cl_weaponmodels;

/*
====================
V_ClearScene

Specifies the model that will be used as the world
====================
*/
void V_ClearScene(void)
{
    r_numdlights = 0;
    r_numentities = 0;
    r_numparticles = 0;
    r_splitScene = SV_LocalCoopActive();
}

/*
=====================
V_AddEntity
=====================
*/
void V_AddEntity(entity_t * ent)
{
    // Reserve room for the second player's first-person model.
    if (r_numentities >= MAX_ENTITIES - (r_splitScene ? 1 : 0))
    {
        return;
    }

    r_entities[r_numentities++] = *ent;
}

/*
=====================
V_AddLight
=====================
*/
void V_AddLight(vec3_t org, float intensity, float r, float g, float b)
{
    dlight_t * dl;

    if (r_numdlights >= MAX_DLIGHTS)
    {
        return;
    }

    dl = &r_dlights[r_numdlights++];
    VectorCopy(org, dl->origin);
    dl->intensity = intensity;
    dl->color[0] = r;
    dl->color[1] = g;
    dl->color[2] = b;
}

/*
=====================
V_AddLightStyle
=====================
*/
void V_AddLightStyle(int style, float r, float g, float b)
{
    lightstyle_t * ls;

    if (style < 0 || style > MAX_LIGHTSTYLES)
    {
        Com_Error(ERR_DROP, "Bad light style %i", style);
    }

    ls = &r_lightstyles[style];

    ls->white = r + g + b;
    ls->rgb[0] = r;
    ls->rgb[1] = g;
    ls->rgb[2] = b;
}

/*
================
V_TestParticles

If cl_testparticles is set, create 4096 particles in the view
================
*/
void V_TestParticles(void)
{
    particle_t * p;
    int i, j;
    float d, r, u;

    r_numparticles = MAX_PARTICLES;
    for (i = 0; i < r_numparticles; i++)
    {
        d = i * 0.25;
        r = 4 * ((i & 7) - 3.5);
        u = 4 * (((i >> 3) & 7) - 3.5);
        p = &r_particles[i];

        for (j = 0; j < 3; j++)
        {
            p->origin[j] = cl.refdef.vieworg[j] + cl.v_forward[j] * d + cl.v_right[j] * r + cl.v_up[j] * u;
        }

        p->color = 8;
        p->alpha = cl_testparticles->value;
    }
}

/*
================
V_TestEntities

If cl_testentities is set, create 32 player models
================
*/
void V_TestEntities(void)
{
    int i, j;
    float f, r;
    entity_t * ent;

    r_numentities = 32;
    memset(r_entities, 0, sizeof(r_entities));

    for (i = 0; i < r_numentities; i++)
    {
        ent = &r_entities[i];

        r = 64 * ((i % 4) - 1.5);
        f = 64 * (i / 4) + 128;

        for (j = 0; j < 3; j++)
        {
            ent->origin[j] = cl.refdef.vieworg[j] + cl.v_forward[j] * f + cl.v_right[j] * r;
        }

        ent->model = cl.baseclientinfo.model;
        ent->skin = cl.baseclientinfo.skin;
    }
}

/*
================
V_TestLights

If cl_testlights is set, create 32 lights models
================
*/
void V_TestLights(void)
{
    int i, j;
    float f, r;
    dlight_t * dl;

    r_numdlights = 32;
    memset(r_dlights, 0, sizeof(r_dlights));

    for (i = 0; i < r_numdlights; i++)
    {
        dl = &r_dlights[i];

        r = 64 * ((i % 4) - 1.5);
        f = 64 * (i / 4) + 128;

        for (j = 0; j < 3; j++)
        {
            dl->origin[j] = cl.refdef.vieworg[j] + cl.v_forward[j] * f + cl.v_right[j] * r;
        }

        dl->color[0] = ((i % 6) + 1) & 1;
        dl->color[1] = (((i % 6) + 1) & 2) >> 1;
        dl->color[2] = (((i % 6) + 1) & 4) >> 2;
        dl->intensity = 200;
    }
}

//===================================================================

/*
=================
CL_ReleaseWorldModel

[PS2_QUAKE] 2026-08-29
Hands the resident world model back to the allocator ahead of time. The refresh
frees the old map anyway, but not until CL_PrepRefresh below - and on a 32MB
console the several megabytes it holds until then are precisely what the *next*
map's CM_LoadMap needs, so SV_SpawnServer calls this first.

'bsp_name' is the map about to be loaded ("maps/<level>.bsp"); the refresh keeps
the world if it is already that one, so restarting a level or loading a savegame
does not pay for a needless reload. Pass "" to release unconditionally.

Taking the client out of ca_active is the other half, and it is not optional. Two
things key off that state and both are wrong once the world is gone:

  - V_RenderView would draw a freed world model.
  - CL_Frame re-preps by itself: "if (!cl.refresh_prepped && cls.state ==
    ca_active) CL_PrepRefresh();". Clearing refresh_prepped on its own therefore
    does not guard anything, it *triggers* an immediate reload - of the OLD map,
    since cl.configstrings still describes it, against a collision model
    SV_SpawnServer is in the middle of replacing. That fired the cluster-count
    assert in the refresh's LoadLeafs when the demo loop rolled from base2 into
    idlog.cin.

ca_connected is the state CL_Changing_f puts the client in for exactly this
transition - not active any more, but not disconnected. The server broadcasts
"changing" around here anyway; doing it directly means the release does not depend
on when the loopback packet is parsed, which matters because only SV_Map's ss_game
branch flushes it (via SV_SendClientMessages) before spawning. Reconnecting brings
ca_active back through the normal path.
=================
*/
void CL_ReleaseWorldModel(const char * bsp_name)
{
    if (!re.ReleaseWorldModel)
        return; // no refresh yet (very early startup)

    if (cls.state == ca_active)
        cls.state = ca_connected;

    cl.refresh_prepped = false;
    re.ReleaseWorldModel(bsp_name ? bsp_name : "");
}

#ifdef PS2_QUAKE
/*
=================
CL_TouchLevelAssets

[PS2_QUAKE]: Free before load. Registration used to leave everything the previous level
loaded resident until EndRegistration, while every new model, skin and sky face of this
level loaded on top of it: ~3 MB of textures and models at the worst map changes, and the
biggest single term of the peak. This runs the same registration calls CL_PrepRefresh is
about to make, in touch-only mode - the renderer marks what it already holds as used by
this level and loads nothing - and then has it free everything left unmarked, so the
loads that follow land in the room that made.

Anything missed here is only freed and loaded again (asserts builds log each one), so it
reuses the real pass's own calls rather than a list of its own. The pointers they write
into cl are overwritten by that pass straight after, and nothing draws 3D in between:
V_RenderView returns until refresh_prepped. Walls are the renderer's business - they come
from the BSP and are dealt with as the world loads.
=================
*/
static void CL_TouchLevelAssets(void)
{
    int i;
    float rotate;
    vec3_t axis;

    re.SetRegistrationTouchOnly(true);

    CL_RegisterTEntModels();

    // The '#' entries are the player weapon models the client infos below look up, so the list
    // they read has to exist first - built exactly as the model loop in CL_PrepRefresh does.
    num_cl_weaponmodels = 1;
    strcpy(cl_weaponmodels[0], "weapon.md2");

    for (i = 1; i < MAX_MODELS && cl.configstrings[CS_MODELS + i][0]; i++)
    {
        if (cl.configstrings[CS_MODELS + i][0] == '#')
        {
            if (num_cl_weaponmodels < MAX_CLIENTWEAPONMODELS)
            {
                strncpy(cl_weaponmodels[num_cl_weaponmodels], cl.configstrings[CS_MODELS + i] + 1,
                        sizeof(cl_weaponmodels[num_cl_weaponmodels]) - 1);
                num_cl_weaponmodels++;
            }
        }
        else
        {
            re.RegisterModel(cl.configstrings[CS_MODELS + i]);
        }
    }

    for (i = 0; i < MAX_CLIENTS; i++)
    {
        if (cl.configstrings[CS_PLAYERSKINS + i][0])
            CL_ParseClientinfo(i);
    }
    CL_LoadClientinfo(&cl.baseclientinfo, "unnamed\\male/grunt");

    rotate = atof(cl.configstrings[CS_SKYROTATE]);
    sscanf(cl.configstrings[CS_SKYAXIS], "%f %f %f", &axis[0], &axis[1], &axis[2]);
    re.SetSky(cl.configstrings[CS_SKY], rotate, axis);

    re.SetRegistrationTouchOnly(false);
    re.FreeUnregistered();
}
#endif // PS2_QUAKE

#if PS2_QUAKE_LOAD_TRACE
// [PS2_QUAKE]: set by CL_PrepRefresh, so the first V_RenderView after it is traced.
static qboolean cl_trace_first_view;
#endif

/*
=================
CL_PrepRefresh

Call before entering a new level, or after changing dlls
=================
*/
// Local co-op cold registration: large alias hunks must find a single
// contiguous heap run. Register the largest MD2 assets before smaller
// models and their skins split that run. Get the raw file size from the
// pack directory without opening/reading the file data. The ordinary pass
// still populates model_draw[] and touches the same complete assets.
static void CL_CoopReserveLargeModels(void)
{
    struct { int index; int bytes; } large[MAX_MODELS];
    int count = 0, i, j, bytes;
    for (i = 1; i < MAX_MODELS && cl.configstrings[CS_MODELS+i][0]; ++i)
    {
        const char *path = cl.configstrings[CS_MODELS+i];
        const char *extension = strrchr(path, '.');
        if (!extension || strcmp(extension, ".md2") || path[0] == '#') continue;
        bytes = FS_LoadFile(path, NULL);
        if (bytes < 128 * 1024) continue;
        for (j = count; j > 0 && large[j-1].bytes < bytes; --j)
            large[j] = large[j-1];
        large[j].index = i;
        large[j].bytes = bytes;
        ++count;
    }
    for (i = 0; i < count; ++i)
    {
        re.RegisterModel(cl.configstrings[CS_MODELS+large[i].index]);
        SCR_UpdateScreen();
        Sys_SendKeyEvents();
    }
}

void CL_PrepRefresh(void)
{
    char mapname[32];
    int i;
    char name[MAX_QPATH];
    float rotate;
    vec3_t axis;

    if (!cl.configstrings[CS_MODELS + 1][0])
        return; // no map loaded

    SCR_AddDirtyPoint(0, 0);
    SCR_AddDirtyPoint(viddef.width - 1, viddef.height - 1);

    // let the render dll load the map
    strcpy(mapname, cl.configstrings[CS_MODELS + 1] + 5); // skip "maps/"
    mapname[strlen(mapname) - 4] = 0;                     // cut off ".bsp"
    PS2_LOAD_TRACE("CL_PrepRefresh: %s", mapname); // [PS2_QUAKE]

    // register models, pics, and skins
    Com_Printf("Map: %s\r", mapname);
    SCR_UpdateScreen();
    if (SV_LocalCoopEnabled()) S_PrepareCoopLevelAssets();
    re.BeginRegistration(mapname);
    if (SV_LocalCoopEnabled()) CL_CoopReserveLargeModels();
    Com_Printf("                                     \r");

#ifdef PS2_QUAKE
    CL_TouchLevelAssets(); // [PS2_QUAKE]: free the previous level's leftovers before loading
    PS2_LOAD_TRACE("CL_PrepRefresh: touch pass done, the previous level's leftovers freed");
#endif

    // precache status bar pics
    Com_Printf("pics\r");
    SCR_UpdateScreen();
    SCR_TouchPics();
    Com_Printf("                                     \r");

    CL_RegisterTEntModels();
    PS2_LOAD_TRACE("CL_PrepRefresh: status bar pics and temp entity models registered"); // [PS2_QUAKE]

    num_cl_weaponmodels = 1;
    strcpy(cl_weaponmodels[0], "weapon.md2");

    for (i = 1; i < MAX_MODELS && cl.configstrings[CS_MODELS + i][0]; i++)
    {
        strcpy(name, cl.configstrings[CS_MODELS + i]);
        name[37] = 0; // never go beyond one line
        if (name[0] != '*')
            Com_Printf("%s\r", name);

        SCR_UpdateScreen();
        Sys_SendKeyEvents(); // pump message loop

        if (name[0] == '#')
        {
            // special player weapon model
            if (num_cl_weaponmodels < MAX_CLIENTWEAPONMODELS)
            {
                strncpy(cl_weaponmodels[num_cl_weaponmodels], cl.configstrings[CS_MODELS + i] + 1,
                        sizeof(cl_weaponmodels[num_cl_weaponmodels]) - 1);
                num_cl_weaponmodels++;
            }
        }
        else
        {
            cl.model_draw[i] = re.RegisterModel(cl.configstrings[CS_MODELS + i]);
            if (name[0] == '*')
                cl.model_clip[i] = CM_InlineModel(cl.configstrings[CS_MODELS + i]);
            else
                cl.model_clip[i] = NULL;
        }
        if (name[0] != '*')
            Com_Printf("                                     \r");
    }

    PS2_LOAD_TRACE("CL_PrepRefresh: %d models registered", i - 1); // [PS2_QUAKE]
    Com_Printf("images %i\r", i);
    SCR_UpdateScreen();
    for (i = 1; i < MAX_IMAGES && cl.configstrings[CS_IMAGES + i][0]; i++)
    {
        cl.image_precache[i] = re.RegisterPic(cl.configstrings[CS_IMAGES + i]);
        Sys_SendKeyEvents(); // pump message loop
    }

    PS2_LOAD_TRACE("CL_PrepRefresh: %d images registered", i - 1); // [PS2_QUAKE]
    Com_Printf("                                     \r");
    for (i = 0; i < MAX_CLIENTS; i++)
    {
        if (!cl.configstrings[CS_PLAYERSKINS + i][0])
            continue;

        Com_Printf("client %i\r", i);
        SCR_UpdateScreen();
        Sys_SendKeyEvents(); // pump message loop
        CL_ParseClientinfo(i);
        Com_Printf("                                     \r");
    }

    CL_LoadClientinfo(&cl.baseclientinfo, "unnamed\\male/grunt");
    PS2_LOAD_TRACE("CL_PrepRefresh: client infos loaded"); // [PS2_QUAKE]

    // set sky textures and speed
    Com_Printf("sky %i\r", i);
    SCR_UpdateScreen();
    rotate = atof(cl.configstrings[CS_SKYROTATE]);
    sscanf(cl.configstrings[CS_SKYAXIS], "%f %f %f",
           &axis[0], &axis[1], &axis[2]);

    re.SetSky(cl.configstrings[CS_SKY], rotate, axis);
    Com_Printf("                                     \r");
    PS2_LOAD_TRACE("CL_PrepRefresh: sky %s set", cl.configstrings[CS_SKY]); // [PS2_QUAKE]

    // the renderer can now free unneeded stuff
    re.EndRegistration();

    // clear any lines of console text
    Con_ClearNotify();

    SCR_UpdateScreen();
    cl.refresh_prepped = true;
    cl.force_refdef = true; // make sure we have a valid refdef

    // start the cd track
    CDAudio_Play(atoi(cl.configstrings[CS_CDTRACK]), true);
    PS2_LOAD_TRACE("CL_PrepRefresh: done, cd track %s started", cl.configstrings[CS_CDTRACK]); // [PS2_QUAKE]

#if PS2_QUAKE_LOAD_TRACE
    cl_trace_first_view = true;
#endif
}

/*
====================
CalcFov
====================
*/
float CalcFov(float fov_x, float width, float height)
{
    float a;
    float x;

    if (fov_x < 1 || fov_x > 179)
    {
        Com_Error(ERR_DROP, "Bad fov: %f", fov_x);
    }

    x = width / tanf(fov_x / 360 * M_PI);
    a = atanf(height / x);
    a = a * 360 / M_PI;

    return a;
}

//============================================================================

// gun frame debugging functions
void V_Gun_Next_f(void)
{
    gun_frame++;
    Com_Printf("frame %i\n", gun_frame);
}

void V_Gun_Prev_f(void)
{
    gun_frame--;
    if (gun_frame < 0)
        gun_frame = 0;
    Com_Printf("frame %i\n", gun_frame);
}

void V_Gun_Model_f(void)
{
    char name[MAX_QPATH];

    if (Cmd_Argc() != 2)
    {
        gun_model = NULL;
        return;
    }
    Com_sprintf(name, sizeof(name), "models/%s/tris.md2", Cmd_Argv(1));
    gun_model = re.RegisterModel(name);
}

//============================================================================

/*
=================
SCR_DrawCrosshair
=================
*/
void SCR_DrawCrosshair(void)
{
    if (!crosshair->value)
    {
        return;
    }

    if (crosshair->modified)
    {
        crosshair->modified = false;
        SCR_TouchPics();
    }

    if (!crosshair_pic[0])
    {
        return;
    }

    // [PS2_QUAKE] 2026-11-15
    // crosshair_scale sizes it, for a TV across the room. Clamped to 0.5-4, and still centred.
    // Pics are point-sampled, so a whole-number scale keeps every line the same width.
    {
        float scale = crosshair_scale->value;
        int w, h;

        if (scale < 0.5f)
            scale = 0.5f;
        else if (scale > 4.0f)
            scale = 4.0f;

        w = (int)(crosshair_width * scale + 0.5f);
        h = (int)(crosshair_height * scale + 0.5f);

        re.DrawStretchPic(scr_vrect.x + ((scr_vrect.width - w) >> 1), scr_vrect.y + ((scr_vrect.height - h) >> 1), w, h, crosshair_pic);
    }
}

/*
==================
V_RenderView
==================
*/
// Build the second camera from the local server, not from P1's prediction.
// Hold previous authoritative state for interpolation and snap on teleport
// or a skipped snapshot. Both views share the single world/entity build.
static qboolean V_RenderLocalCoop(void)
{
    player_state_t second;
    byte areas[MAX_MAP_AREAS / 8] = {0};
    refdef_t a, b;
    float lerp;
    int i, half;
    entity_t gun;
    vrect_t previous;

    if (!SV_LocalCoopState(&second, areas))
    {
        r_second_valid = false;
        return false;
    }

    if (!r_second_valid || r_second_frame != cl.frame.serverframe)
    {
        if (r_second_valid && r_second_frame + 1 == cl.frame.serverframe)
            r_second_previous = r_second_current;
        else
            r_second_previous = second;
        r_second_frame = cl.frame.serverframe;
        r_second_valid = true;
    }
    r_second_current = second;
    for (i = 0; i < 3; ++i)
        if (abs(r_second_previous.pmove.origin[i] - second.pmove.origin[i]) > 256 * 8)
            r_second_previous = second;

    lerp = cl.lerpfrac;
    a = cl.refdef;
    b = cl.refdef;
    half = viddef.height / 2;
    a.localPlayer = 1;
    b.localPlayer = 2;
    a.x = b.x = 0;
    a.y = 0;
    b.y = half;
    a.width = b.width = viddef.width;
    a.height = half;
    b.height = viddef.height - half;
    if (a.fov_x < 1 || a.fov_x > 179)
        a.fov_x = 90;
    a.fov_y = CalcFov(a.fov_x, a.width, a.height);
    b.fov_x = r_second_previous.fov + lerp * (second.fov - r_second_previous.fov);
    if (b.fov_x < 1 || b.fov_x > 179)
        b.fov_x = 90;
    b.fov_y = CalcFov(b.fov_x, b.width, b.height);

    for (i = 0; i < 3; ++i)
    {
        const float oldpos = r_second_previous.pmove.origin[i] * 0.125f + r_second_previous.viewoffset[i];
        const float newpos = second.pmove.origin[i] * 0.125f + second.viewoffset[i];
        b.vieworg[i] = oldpos + lerp * (newpos - oldpos) + 1.0f / 16;
        b.viewangles[i] = LerpAngle(r_second_previous.viewangles[i], second.viewangles[i], lerp)
                       + LerpAngle(r_second_previous.kick_angles[i], second.kick_angles[i], lerp);
    }
    for (i = 0; i < 4; ++i)
        b.blend[i] = cl_add_blend->value ? second.blend[i] : 0;
    b.rdflags = second.rdflags;
    b.areabits = areas;

    re.RenderFrame(&a);

    memset(&gun, 0, sizeof(gun));
    if (cl_add_entities->value && cl_gun->value && second.fov <= 90 &&
        second.gunindex > 0 && second.gunindex < MAX_MODELS &&
        cl.model_draw[second.gunindex] && b.num_entities < MAX_ENTITIES)
    {
        gun.model = cl.model_draw[second.gunindex];
        gun.frame = second.gunframe;
        gun.oldframe = (second.gunframe && r_second_previous.gunindex == second.gunindex)
                       ? r_second_previous.gunframe : gun.frame;
        gun.backlerp = 1.0f - lerp;
        gun.flags = RF_MINLIGHT | RF_DEPTHHACK | RF_WEAPONMODEL;
        gun.localOwner = -2;
        for (i = 0; i < 3; ++i)
        {
            gun.origin[i] = b.vieworg[i] + r_second_previous.gunoffset[i]
                            + lerp * (second.gunoffset[i] - r_second_previous.gunoffset[i]);
            gun.oldorigin[i] = gun.origin[i];
            gun.angles[i] = b.viewangles[i] +
                LerpAngle(r_second_previous.gunangles[i], second.gunangles[i], lerp);
        }
        b.entities[b.num_entities++] = gun;
    }
    re.RenderFrame(&b);

    // Like the Quake I split-screen mode, only a living, active local
    // player gets their crosshair. Do not draw one under death/respawn
    // or intermission cues, and do not hide the surviving player's aim.
    previous = scr_vrect;
    scr_vrect.x = a.x; scr_vrect.y = a.y; scr_vrect.width = a.width; scr_vrect.height = a.height;
    if (cl.frame.playerstate.stats[STAT_HEALTH] > 0 && !SV_LocalCoopRespawnHint(0))
    {
        SCR_DrawCrosshair();
    }
    scr_vrect.y = b.y; scr_vrect.height = b.height;
    if (second.stats[STAT_HEALTH] > 0 && !SV_LocalCoopRespawnHint(1))
    {
        SCR_DrawCrosshair();
    }
    scr_vrect = previous;
    SCR_AddDirtyPoint(0, 0);
    SCR_AddDirtyPoint(viddef.width - 1, viddef.height - 1);
    return true;
}

void V_RenderView(float stereo_separation)
{
    extern int entitycmpfnc(const entity_t *, const entity_t *);

    if (cls.state != ca_active)
    {
        return;
    }

    if (!cl.refresh_prepped)
    {
        return; // still loading
    }

#if PS2_QUAKE_LOAD_TRACE
    // [PS2_QUAKE]: the client's half of the load trace ends here, at the first view it builds.
    if (cl_trace_first_view)
    {
        cl_trace_first_view = false;
        PS2_LOAD_TRACE("V_RenderView: first view since CL_PrepRefresh (frame valid %d)", cl.frame.valid);
    }
#endif

    if (cl_timedemo->value)
    {
        if (!cl.timedemo_start)
        {
            cl.timedemo_start = Sys_Milliseconds();
        }
        cl.timedemo_frames++;
    }

    // an invalid frame will just use the exact previous refdef
    // we can't use the old frame if the video mode has changed, though...
    if (cl.frame.valid && (cl.force_refdef || !cl_paused->value))
    {
        cl.force_refdef = false;

        V_ClearScene();

        // build a refresh entity list and calc cl.sim*
        // this also calls CL_CalcViewValues which loads
        // v_forward, etc.
        PS2_ProfileBegin(PS2_PROF_CL_SCENE); // [PS2_QUAKE]
        CL_AddEntities();
        PS2_ProfileEnd(PS2_PROF_CL_SCENE);

        if (cl_testparticles->value)
        {
            V_TestParticles();
        }
        if (cl_testentities->value)
        {
            V_TestEntities();
        }
        if (cl_testlights->value)
        {
            V_TestLights();
        }

        if (cl_testblend->value)
        {
            cl.refdef.blend[0] = 1;
            cl.refdef.blend[1] = 0.5;
            cl.refdef.blend[2] = 0.25;
            cl.refdef.blend[3] = 0.5;
        }

        // offset vieworg appropriately if we're doing stereo separation
        if (stereo_separation != 0)
        {
            vec3_t tmp;
            VectorScale(cl.v_right, stereo_separation, tmp);
            VectorAdd(cl.refdef.vieworg, tmp, cl.refdef.vieworg);
        }

        // never let it sit exactly on a node line, because a water plane can
        // disappear when viewed with the eye exactly on it.
        // the server protocol only specifies to 1/8 pixel, so add 1/16 in each axis
        cl.refdef.vieworg[0] += 1.0 / 16;
        cl.refdef.vieworg[1] += 1.0 / 16;
        cl.refdef.vieworg[2] += 1.0 / 16;

        cl.refdef.localPlayer = 0;
        cl.refdef.x = scr_vrect.x;
        cl.refdef.y = scr_vrect.y;
        cl.refdef.width = scr_vrect.width;
        cl.refdef.height = scr_vrect.height;
        cl.refdef.fov_y = CalcFov(cl.refdef.fov_x, cl.refdef.width, cl.refdef.height);
        cl.refdef.time = cl.time * 0.001;

        cl.refdef.areabits = cl.frame.areabits;

        if (!cl_add_entities->value)
        {
            r_numentities = 0;
        }
        if (!cl_add_particles->value)
        {
            r_numparticles = 0;
        }
        if (!cl_add_lights->value)
        {
            r_numdlights = 0;
        }
        if (!cl_add_blend->value)
        {
            VectorClear(cl.refdef.blend);
        }

        cl.refdef.num_entities = r_numentities;
        cl.refdef.entities = r_entities;
        cl.refdef.num_particles = r_numparticles;
        cl.refdef.particles = r_particles;
        cl.refdef.num_dlights = r_numdlights;
        cl.refdef.dlights = r_dlights;
        cl.refdef.lightstyles = r_lightstyles;

        cl.refdef.rdflags = cl.frame.playerstate.rdflags;

        // sort entities for better cache locality
        qsort(cl.refdef.entities, cl.refdef.num_entities, sizeof(cl.refdef.entities[0]),
              (int (*)(const void *, const void *))entitycmpfnc);
    }

    if (V_RenderLocalCoop())
        return;
    re.RenderFrame(&cl.refdef);

    if (cl_stats->value)
    {
        Com_Printf("ent:%i  lt:%i  part:%i\n", r_numentities, r_numdlights, r_numparticles);
    }

    if (log_stats->value && (log_stats_file != 0))
    {
        fprintf(log_stats_file, "%i,%i,%i,", r_numentities, r_numdlights, r_numparticles);
    }

    SCR_AddDirtyPoint(scr_vrect.x, scr_vrect.y);
    SCR_AddDirtyPoint(scr_vrect.x + scr_vrect.width - 1,
                      scr_vrect.y + scr_vrect.height - 1);

    SCR_DrawCrosshair();
}

/*
=============
V_Viewpos_f
=============
*/
void V_Viewpos_f(void)
{
    Com_Printf("(%i %i %i) : %i\n", (int)cl.refdef.vieworg[0],
               (int)cl.refdef.vieworg[1], (int)cl.refdef.vieworg[2],
               (int)cl.refdef.viewangles[YAW]);
}

/*
=============
V_Init
=============
*/
void V_Init(void)
{
    Cmd_AddCommand("gun_next", V_Gun_Next_f);
    Cmd_AddCommand("gun_prev", V_Gun_Prev_f);
    Cmd_AddCommand("gun_model", V_Gun_Model_f);
    Cmd_AddCommand("viewpos", V_Viewpos_f);

    crosshair = Cvar_Get("crosshair", "0", CVAR_ARCHIVE);
    crosshair_scale = Cvar_Get("crosshair_scale", "1", CVAR_ARCHIVE); // [PS2_QUAKE]

    cl_testblend = Cvar_Get("cl_testblend", "0", 0);
    cl_testparticles = Cvar_Get("cl_testparticles", "0", 0);
    cl_testentities = Cvar_Get("cl_testentities", "0", 0);
    cl_testlights = Cvar_Get("cl_testlights", "0", 0);
    cl_stats = Cvar_Get("cl_stats", "0", 0);
}
