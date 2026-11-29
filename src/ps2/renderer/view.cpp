/* ================================================================================================
 * File: view.cpp
 * Brief: View/3D frame rendering: the world geometry pass behind PS2_RenderFrame.
 *
 *  RenderFrame walks the world BSP for the refdef's camera: MarkLeaves stamps the nodes reachable
 *  from the current PVS cluster, RecursiveWorldNode descends the tree front-to-back culling
 *  against the view frustum and threads every visible opaque surface onto its texture's draw
 *  chain, and DrawTextureChains gathers each chain through an rs::TriangleStream - one batch per
 *  texture. Translucent surfaces are routed aside and drawn back-to-front at the end of the frame
 *  by RenderAlphaSurfaces, and sky surfaces aside to sky.cpp.
 *
 *  Camera mapping: Quake is Z-up with AngleVectors giving forward/right/up; those
 *  feed math::LookAt directly (its right = cross(up, -forward) lands on Quake's
 *  own right vector) and PerspectiveProjection's Y-flip puts +up up on screen, so
 *  no axis juggling is needed between the engine and the GS.
 *
 * This source code is released under the GNU GPL v2 license.
 * ================================================================================================ */

#include "ps2/renderer/view.h"
#include "ps2/qwords.h"
#include "ps2/renderer/profile.h"
#include "ps2/renderer/md2.h"
#include "ps2/renderer/sky.h"
#include "ps2/renderer/texture.h"
#include "ps2/renderer/model.h"
#include "ps2/renderer/lightmap.h"
#include "ps2/renderer/render_system.h"
#include "ps2/renderer/cmd_buffer.h"
#include "ps2/renderer/vu1.h"
#include "ps2/renderer/gs.h"
#include "ps2/renderer/gamma.h" // the palette as it shows (beam and particle colours)

#include <cmath>
#include <cstring>

namespace ps2::view {
namespace {

// ------------------------------------------------------------------------------------------------
// Cvars / common constants
// ------------------------------------------------------------------------------------------------

// Depth range for the world projection (ref_gl's values).
constexpr float kZNear = 4.0f;
constexpr float kZFar  = 4096.0f;

// The view weapon gets its own, much closer near plane. Its models sit at the
// view origin with the stock and hands reaching back past it, so at kZNear a
// good part of the gun straddles the near plane - and the VU rejects straddling
// triangles whole rather than cutting them, which would punch holes in it. The
// weapon's depth is remapped into a fixed slice of the z-buffer regardless of
// the projection (rs::DrawFlags::DepthHack), so a near plane this close costs
// it no precision it can use: the gun still spans thousands of z values inside
// its slice.
constexpr float kZNearWeapon = 0.25f;

// Vertex colour for the not-yet-lit world: GS modulate 128 = texels unchanged.
// The loader bakes this same value into the vertices of every surface it cannot
// give a luxel chroma to, so the two must not drift apart.
constexpr u32 kFullBright = mod::kFullBrightColor;

// Render view cvars:
static const cvar_t * s_skipWorld         = nullptr;
static const cvar_t * s_skipAlphaSurfaces = nullptr;
static const cvar_t * s_skipBrushModels   = nullptr;
static const cvar_t * s_skipSprites       = nullptr;
static const cvar_t * s_skipEntities      = nullptr;
static const cvar_t * s_skipParticles     = nullptr;
static const cvar_t * s_particles         = nullptr;
static const cvar_t * s_forceNullModels   = nullptr;
static const cvar_t * s_skipWeaponModel   = nullptr;
static const cvar_t * s_dynamicLightmaps  = nullptr;
static const cvar_t * s_dlightScale       = nullptr;
static const cvar_t * s_lightmaps         = nullptr;
static const cvar_t * s_lightmapOnly      = nullptr;
static const cvar_t * s_lightmapColor     = nullptr;
static const cvar_t * s_lightmapModulate  = nullptr;
static const cvar_t * s_polyblend         = nullptr;

// Not ours to read: SetLightLevel writes the sampled light level back into it
// every frame for the game code (hence non-const). Registered by the client
// (cl_main.c), which forwards it to the server in each usercmd.
static cvar_t * s_lightLevel = nullptr;

// ps2_mip_filter picks the filtering of the walls and model skins by name, as ref_gl's
// gl_texturemode did: nearest, bilinear or trilinear. Non-const to clear its 'modified' flag,
// which is what gets a new name parsed - once, not every frame. ps2_mip_bias shifts the mip
// levels the walls sample, in levels; positive is blurrier. See SetUpTextureSampling.
static cvar_t *       s_mipFilter     = nullptr;
static const cvar_t * s_mipBias       = nullptr;
static gs::MipFilter  s_mipFilterMode = gs::MipFilter::Bilinear;

// ------------------------------------------------------------------------------------------------
// Frame state
// ------------------------------------------------------------------------------------------------

// Game time of the frame, in seconds; drives the water warp animation.
static float s_frameTime = 0.0f;

// Frame counters used to mark drawable surfaces:
static int s_frameCount    = 0; // Bumped per RenderFrame; stamps surfaces marked for draw.
static int s_visFrameCount = 0; // Bumped when the PVS changes; stamps reachable nodes.

// Quake 2 view clusters; BeginRegistration() resets them for a new map.
constexpr int kInvalidCluster = -1;
static int s_viewCluster      = kInvalidCluster;
static int s_viewCluster2     = kInvalidCluster;
static int s_oldViewCluster   = kInvalidCluster;
static int s_oldViewCluster2  = kInvalidCluster;

// Scene camera basis for the frame (Quake coordinates, from AngleVectors).
static vec3_t s_forwardVec = {};
static vec3_t s_rightVec   = {};
static vec3_t s_upVec      = {};

// World-to-clip transform for the frame (world geometry draws in world space).
static math::Mat4 s_viewProjMatrix = {};

// The same transform with the view weapon's closer near plane (kZNearWeapon).
static math::Mat4 s_weaponViewProjMatrix = {};

// View frustum side planes (left, right, bottom, top) for bounding-box culling.
static cplane_t s_frustum[4] = {};

// For each frustum plane, which of a bounding box's six minmaxs values (mins xyz, then maxs xyz)
// make the corner farthest along the plane normal, and which the nearest - the pair of corners
// BoxOnPlaneSide picks by the plane's sign bits, picked once a frame here instead. The far corner
// behind the plane puts the whole box behind it; the near one in front puts the whole box in front.
struct FrustumPlaneCorners
{
    u8 farCorner[3];
    u8 nearCorner[3];
};
static FrustumPlaneCorners s_frustumCorners[4] = {};

// All four frustum planes still to be tested, which is where the world walk starts.
constexpr int kAllFrustumPlanes = 0xF;

// The same four planes packed for VU0; rebuilt with them by SetUpFrustum.
static math::Mat4 s_frustumMatrix = {};

// Wall texture animation frame (viewDef.time * 2, as in ref_gl).
static int s_textureAnimFrame = 0;

// Textures that received surfaces this frame; DrawTextureChains draws and
// resets exactly these. One entry per live texture is the true ceiling, so it
// tracks the cache's own capacity.
constexpr int kMaxChainTextures = static_cast<int>(tex::kMaxTextures);
static const tex::Texture * s_chainTextures[kMaxChainTextures];
static int s_chainTextureCount = 0;

// Strip mode's per-strip culling for the world (rs::StripClassifier): set up for the frame's
// view-projection by RenderWorldModel, used by RecursiveWorldNode to tag each opaque surface with
// the strips it reaches (ModelSurface::strips), and by the two chain passes to draw each texture's
// and atlas's surfaces in one batch per set of strips, each skipped by the passes of the others.
// Disabled outside strip mode, which leaves the chains as one batch each.
static rs::StripClassifier s_worldStrips;

// The strips a surface reaches, from its polygons' corners: exact for the convex polygon, so a wall
// wholly inside one strip draws in that strip's pass only.
Q_ALWAYS_INLINE u8 SurfaceStrips(const mod::ModelSurface & surf)
{
    s_worldStrips.Begin();
    for (const mod::ModelPoly * poly = surf.polys; poly != nullptr; poly = poly->next)
    {
        const mod::PolyVertex * const verts = poly->vertexes;
        const int numVerts = poly->numVerts;
        for (int v = 0; v < numVerts; ++v)
        {
            s_worldStrips.Add(verts[v].position.x, verts[v].position.y, verts[v].position.z);
        }
    }
    return static_cast<u8>(s_worldStrips.Strips());
}

// Surfaces with transparency (glass, water, lava, slime), collected while
// walking the BSP and while drawing brush model entities, then drawn last by
// RenderAlphaSurfaces over the finished opaque scene.
//
// Recorded here rather than threaded through ModelSurface::textureChain like
// the opaque chains because a brush model's surfaces have to remember the
// entity transform they were collected under. ref_gl loses it - its
// R_DrawAlphaSurfaces reloads the world matrix, so a moving submodel's water
// draws back at the map's rest position - and the records cost little.
struct AlphaSurface
{
    const mod::ModelSurface * surf;
    const tex::Texture *      texture; // Resolved on collection: the animation frame is the entity's.
    const math::Mat4 *        mvp;     // &s_viewProjMatrix, or into s_alphaEntityMatrices below.
};

constexpr int kMaxAlphaSurfaces = 1024;
static AlphaSurface s_alphaSurfaces[kMaxAlphaSurfaces];
static int s_alphaSurfaceCount = 0;

// One transform per brush model entity that contributed a translucent surface;
// DrawBrushModelEntity's own is a local, long gone by the time the alpha pass
// runs. MAX_ENTITIES is the hard ceiling on contributors, so it cannot overflow.
static math::Mat4 s_alphaEntityMatrices[MAX_ENTITIES];
static int s_alphaEntityMatrixCount = 0;

// Triangle gather buffer: texture chains append here and flush through
// rs::DrawTriangles when full (see rs::TriangleStream). The vertices live in the frame
// chain, so an instance is 8 bytes and rides in the draw state rather than
// sitting in .bss - which also means a pass cannot gather under one state and
// flush under another by forgetting which static it shared.
constexpr int kBatchMaxVerts = 3 * 768; // 768 whole triangles per batch
// One rs::TriangleStream per pass, at kBatchMaxVerts.

// Performance counters for the frame, reset by RenderFrame and read through
// GetStats() by the ps2_show_drawstats overlay.
#if PS2_QUAKE_PROFILE
static DrawStats s_drawStats = {};
#endif // PS2_QUAKE_PROFILE

// ------------------------------------------------------------------------------------------------
// Translucent surface collection
// ------------------------------------------------------------------------------------------------

// Defers one translucent surface to the RenderAlphaSurfaces pass at the end of
// the frame, remembering the texture (the animation frame is the caller's) and
// the transform it draws under.
void PushAlphaSurface(const mod::ModelSurface & surf, const tex::Texture & texture, const math::Mat4 & mvp)
{
    PS2_AssertMsg(s_alphaSurfaceCount < kMaxAlphaSurfaces, "Out of alpha surface slots!");
    if (s_alphaSurfaceCount == kMaxAlphaSurfaces)
    {
        Com_DPrintf("Out of alpha surface slots!\n");
        return; // Fail and drop the overflow surface on no-asserts build.
    }

    AlphaSurface & entry = s_alphaSurfaces[s_alphaSurfaceCount++];
    entry.surf    = &surf;
    entry.texture = &texture;
    entry.mvp     = &mvp;

    PS2_PROFILE_ONLY(++s_drawStats.surfacesAlpha);
}

// Parks a brush model entity's transform where the deferred pass can still
// reach it. One slot per contributing entity - callers hold on to the returned
// pointer for the rest of their surfaces. Null only if the table is full.
const math::Mat4 * StoreAlphaEntityMatrix(const math::Mat4 & mvp)
{
    PS2_AssertMsg(s_alphaEntityMatrixCount < MAX_ENTITIES, "Out of alpha entity matrix slots!");
    if (s_alphaEntityMatrixCount == MAX_ENTITIES)
    {
        Com_DPrintf("Out of alpha entity matrix slots!\n");
        return nullptr;
    }

    math::Mat4 & slot = s_alphaEntityMatrices[s_alphaEntityMatrixCount++];
    slot = mvp;
    return &slot;
}

// ------------------------------------------------------------------------------------------------
// Frame setup: camera matrices and frustum
// ------------------------------------------------------------------------------------------------

Q_ALWAYS_INLINE int SignBitsForPlane(const cplane_t & plane)
{
    // Sign bits are used for fast box-on-plane-side tests.
    int bits = 0;
    for (int i = 0; i < 3; ++i)
    {
        if (plane.normal[i] < 0.0f)
        {
            bits |= (1 << i);
        }
    }
    return bits;
}

// The frame's texture filtering and the constant that picks the walls' mip levels.
//
// A wall texel spans one world unit - 2085 of the 2118 walls are powers of two, and nearly every
// texinfo is unscaled - and at view depth w a world unit covers f / w pixels, where
// f = (screen height / 2) * cot(fovY / 2) is the projection's focal length in pixels (see
// PerspectiveProjection; 320 at 640x448 and fov 90). So texels shrink to a pixel at w = f, and
// the level that keeps them about a pixel wide is log2(w / f): with the GS measuring log2(1/Q)
// and Q = 1/w, that makes K = -log2(f). The GS goes by depth alone, not by how slanted the
// surface is, so a floor seen at a grazing angle gets a sharper level than its texel density on
// screen calls for; ps2_mip_bias is the knob for that.
void SetUpTextureSampling(const refdef_t & viewDef)
{
    if (s_mipFilter->modified)
    {
        s_mipFilter->modified = false;

        static const char * const kFilterNames[] = { "nearest", "bilinear", "trilinear" };
        int filter = -1;
        for (int i = 0; i < ArrayLength(kFilterNames); ++i)
        {
            if (Q_stricmp(s_mipFilter->string, kFilterNames[i]) == 0)
            {
                filter = i;
            }
        }

        if (filter >= 0)
        {
            s_mipFilterMode = static_cast<gs::MipFilter>(filter);
        }
        else
        {
            const char * const current = kFilterNames[static_cast<int>(s_mipFilterMode)];
            Com_Printf("ps2_mip_filter: '%s' is not nearest, bilinear or trilinear; keeping %s.\n",
                       s_mipFilter->string, current);
            Cvar_Set(s_mipFilter->name, current);
            s_mipFilter->modified = false;
        }
    }

    const float halfFovY    = math::DegToRad(viewDef.fov_y) * 0.5f;
    const float focalPixels = 0.5f * static_cast<float>(gs::Height()) * math::Cosf(halfFovY) / math::Sinf(halfFovY);
    const float lodK        = s_mipBias->value - std::log2(focalPixels);

    // TEX1.K is signed fixed point with four fraction bits, in 12 bits.
    int lodK16 = static_cast<int>((lodK * 16.0f) + ((lodK < 0.0f) ? -0.5f : 0.5f));
    lodK16 = (lodK16 < -2048) ? -2048 : ((lodK16 > 2047) ? 2047 : lodK16);

    rs::SetTextureSampling({ s_mipFilterMode, lodK16 });
}

// Builds the four frustum side planes by rotating the view direction around
// the up/right axes by half the FOV (ref_gl's R_SetFrustum construction).
void SetUpFrustum(const refdef_t & viewDef)
{
    RotatePointAroundVector(s_frustum[0].normal, s_upVec,    s_forwardVec, -(90.0f - viewDef.fov_x * 0.5f));
    RotatePointAroundVector(s_frustum[1].normal, s_upVec,    s_forwardVec,  (90.0f - viewDef.fov_x * 0.5f));
    RotatePointAroundVector(s_frustum[2].normal, s_rightVec, s_forwardVec,  (90.0f - viewDef.fov_y * 0.5f));
    RotatePointAroundVector(s_frustum[3].normal, s_rightVec, s_forwardVec, -(90.0f - viewDef.fov_y * 0.5f));

    for (int p = 0; p < 4; ++p)
    {
        cplane_t & plane = s_frustum[p];
        plane.type     = PLANE_ANYZ;
        plane.dist     = DotProduct(viewDef.vieworg, plane.normal);
        plane.signbits = static_cast<byte>(SignBitsForPlane(plane));

        // A negative normal component takes the far corner from mins, as BoxOnPlaneSide's
        // sign bits do.
        for (int axis = 0; axis < 3; ++axis)
        {
            const bool negative = (plane.normal[axis] < 0.0f);
            s_frustumCorners[p].farCorner[axis]  = static_cast<u8>(negative ? axis : axis + 3);
            s_frustumCorners[p].nearCorner[axis] = static_cast<u8>(negative ? axis + 3 : axis);
        }
    }

    // The same four planes as a transform, so a point's distance to all of them
    // comes out of one VU0 pass instead of four scalar dot products: column p
    // holds plane p's normal with -dist in the translation row, which makes
    // component p of (point * this) exactly dot(point, n[p]) - dist[p].
    s_frustumMatrix = {{
        { s_frustum[0].normal[0], s_frustum[1].normal[0], s_frustum[2].normal[0], s_frustum[3].normal[0] },
        { s_frustum[0].normal[1], s_frustum[1].normal[1], s_frustum[2].normal[1], s_frustum[3].normal[1] },
        { s_frustum[0].normal[2], s_frustum[1].normal[2], s_frustum[2].normal[2], s_frustum[3].normal[2] },
        { -s_frustum[0].dist,     -s_frustum[1].dist,     -s_frustum[2].dist,     -s_frustum[3].dist     },
    }};
}

// True when dynamic lights are drawn as per-vertex point lights on VU1.
Q_ALWAYS_INLINE bool VuDynamicLightsEnabled()
{
    return s_dynamicLightmaps->value == 2.0f;
}

// Hands the frame's dynamic lights to VU1 (mode 2 only).
//
// The microprogram evaluates four at once and attenuates per vertex, so lights
// need no assignment to batches - one far from a surface simply contributes
// nothing through the same max(). That means the only choice to make here is
// which four matter most when the client sends more, which it rarely does:
// MAX_DLIGHTS is 32 but a busy firefight runs two or three.
//
// Selection is by intensity, largest first. Quake 2's dlight intensity is the
// radius in world units, so the brightest light is also the one reaching
// furthest, which makes it the right one to keep.
void SetUpDynamicLights(const refdef_t & viewDef)
{
    if (!VuDynamicLightsEnabled())
    {
        rs::SetDynamicLights(nullptr, 0);
        return;
    }

    vu1::DynamicLight chosen[vu1::kMaxDynamicLights];
    int count = 0;

    const float scale = s_dlightScale->value;
    const int numDlights = viewDef.num_dlights;

    for (int i = 0; i < numDlights; ++i)
    {
        const dlight_t & dl = viewDef.dlights[i];
        if (dl.intensity <= 0.0f)
        {
            continue; // The client emits "dark lights" this path cannot express.
        }

        // Insertion sort into a four-deep list, weakest dropped off the end.
        int slot = count;
        while (slot > 0 && chosen[slot - 1].radius < dl.intensity)
        {
            if (slot < vu1::kMaxDynamicLights)
            {
                chosen[slot] = chosen[slot - 1];
            }
            --slot;
        }
        if (slot < vu1::kMaxDynamicLights)
        {
            chosen[slot] = {
                { dl.origin[0], dl.origin[1], dl.origin[2] },
                { dl.color[0] * scale, dl.color[1] * scale, dl.color[2] * scale },
                dl.intensity
            };
            if (count < vu1::kMaxDynamicLights)
            {
                ++count;
            }
        }
    }

    rs::SetDynamicLights(chosen, count);
}

// Extracts the six planes bounding the VU1 clip volume from a view-projection.
//
// Tests a box ('minmaxs': mins xyz, then maxs xyz) against the frustum planes still set in
// 'clipFlags'. Returns -1 when it is entirely behind one of them, and otherwise the planes its
// contents still have to be tested against: a plane the box is entirely in front of is cleared,
// since nothing inside the box can be behind it either. That is what makes the world walk cheap -
// once a node is fully inside a plane, nothing beneath it tests that plane again, which is the
// software renderer's R_RecursiveWorldNode clipflags.
//
// The same corners, sums and comparisons as BOX_ON_PLANE_SIDE, so the same boxes go: the frustum
// planes are never axial, which sent every one of those to an out-of-line BoxOnPlaneSide.
Q_ALWAYS_INLINE int CullBoxToFrustum(const float * const minmaxs, int clipFlags)
{
    for (int p = 0; p < 4; ++p)
    {
        if ((clipFlags & (1 << p)) == 0)
        {
            continue;
        }

        const cplane_t & plane = s_frustum[p];
        const FrustumPlaneCorners & corners = s_frustumCorners[p];

        const float farDist = plane.normal[0] * minmaxs[corners.farCorner[0]]
                            + plane.normal[1] * minmaxs[corners.farCorner[1]]
                            + plane.normal[2] * minmaxs[corners.farCorner[2]];
        if (farDist < plane.dist)
        {
            PS2_PROFILE_ONLY(++s_drawStats.boxesCulled);
            return -1;
        }

        const float nearDist = plane.normal[0] * minmaxs[corners.nearCorner[0]]
                             + plane.normal[1] * minmaxs[corners.nearCorner[1]]
                             + plane.normal[2] * minmaxs[corners.nearCorner[2]];
        if (nearDist >= plane.dist)
        {
            clipFlags &= ~(1 << p);
        }
    }
    return clipFlags;
}

// True when the box is completely outside the frustum and must not draw.
Q_ALWAYS_INLINE bool ShouldCullBBox(const float * const mins, const float * const maxs)
{
    const float minmaxs[6] = { mins[0], mins[1], mins[2], maxs[0], maxs[1], maxs[2] };
    return CullBoxToFrustum(minmaxs, kAllFrustumPlanes) < 0;
}

void SetupFrame(const refdef_t & viewDef)
{
    PS2_Assert(viewDef.width > 0 && viewDef.height > 0);

    lm::BeginFrame();

    PS2_PROFILE_ONLY(s_drawStats = {});
    s_alphaSurfaceCount = 0;
    s_alphaEntityMatrixCount = 0;

    ++s_frameCount;

    // Animated walls flip frames at 2 Hz of game time (as in ref_gl).
    s_frameTime        = viewDef.time;
    s_textureAnimFrame = static_cast<int>(viewDef.time * 2.0f);

    // Turbulent surfaces animate on the VU (the warp block of textured_triangles.vusl), so the frame's two animation
    // terms go over once here rather than being folded into every vertex.
    //
    // The phase travels in turns and pre-wrapped, which keeps it precise however long the session
    // has run - ref_gl hands its table a raw, ever-growing 'time' and leans on the integer mask to
    // bring it back. SURF_FLOWING's drift is a whole 64-texel tile every two seconds; the batches
    // that take it are the ones flagged rs::DrawFlags::WarpFlowing.
    const float warpTurns = s_frameTime * (1.0f / (2.0f * math::kPI));
    const float halfTime  = s_frameTime * 0.5f;
    rs::SetWarpAnimation(warpTurns - std::floor(warpTurns), -64.0f * (halfTime - std::floor(halfTime)));

    SetUpTextureSampling(viewDef);

    // Camera basis vectors from the view angles.
    math::AngleVectors(viewDef.viewangles, s_forwardVec, s_rightVec, s_upVec);

    const math::Vec3 eye    = { viewDef.vieworg[0], viewDef.vieworg[1], viewDef.vieworg[2] };
    const math::Vec3 target = { eye.x + s_forwardVec[0], eye.y + s_forwardVec[1], eye.z + s_forwardVec[2] };
    const math::Vec3 up     = { s_upVec[0], s_upVec[1], s_upVec[2] };

    const float fovY    = math::DegToRad(viewDef.fov_y);
    const float aspect  = static_cast<float>(viewDef.width) / static_cast<float>(viewDef.height);
    const float screenW = static_cast<float>(gs::Width());
    const float screenH = static_cast<float>(gs::Height());

    const math::Mat4 view = math::LookAt(eye, target, up);
    const math::Mat4 proj = math::PerspectiveProjection(fovY, aspect, screenW, screenH, kZNear, kZFar);
    s_viewProjMatrix = view * proj;

    // The view weapon's variant differs only in the near plane, so it shares
    // the camera and every screen mapping; nothing else may use it.
    const math::Mat4 weaponProj = math::PerspectiveProjection(fovY, aspect, screenW, screenH, kZNearWeapon, kZFar);
    s_weaponViewProjMatrix = view * weaponProj;

    SetUpFrustum(viewDef);
    SetUpDynamicLights(viewDef);
}

// ------------------------------------------------------------------------------------------------
// PVS / visibility
// ------------------------------------------------------------------------------------------------

const mod::ModelLeaf * FindLeafNodeForPoint(const float * point, const mod::ModelInstance & model)
{
    PS2_AssertMsg(model.Brush().nodes != nullptr, "World model has no nodes!");

    const mod::ModelNode * node = model.Brush().nodes;
    for (;;)
    {
        if (node->contents != -1)
        {
            return reinterpret_cast<const mod::ModelLeaf *>(node);
        }

        const cplane_t * const plane = node->plane;
        const float d = DotProduct(point, plane->normal) - plane->dist;
        node = (d > 0.0f) ? node->children[0] : node->children[1];
    }
}

// Returns the decompressed PVS row for 'cluster'.
//
// Defers to CM_ClusterPVS rather than keeping a copy of the VISIBILITY lump in the world hunk -
// the collision model already holds it, and its decoder clamps a zero-run to the row length
// instead of running off the end.
//
// The row lives in a shared buffer that the next call overwrites, so don't hold
// on to it (MarkLeaves copies it into a temp before asking for the second one).
Q_ALWAYS_INLINE const u8 * GetClusterPVS(const int cluster)
{
    PS2_Assert(cluster != kInvalidCluster); // MarkLeaves handles that case itself.
    return CM_ClusterPVS(cluster);
}

// Finds the clusters the camera sees from this frame. Two clusters when near a
// solid water surface, so crossing it doesn't draw wrong (checked by sampling a
// second leaf 16 units above/below the eye).
void SetUpViewClusters(const refdef_t & viewDef, const mod::ModelInstance & world)
{
    const mod::ModelLeaf * leaf = FindLeafNodeForPoint(viewDef.vieworg, world);

    s_oldViewCluster  = s_viewCluster;
    s_oldViewCluster2 = s_viewCluster2;
    s_viewCluster = s_viewCluster2 = leaf->cluster;

    vec3_t temp;
    VectorCopy(viewDef.vieworg, temp);
    temp[2] += (leaf->contents == 0) ? -16.0f : 16.0f;

    leaf = FindLeafNodeForPoint(temp, world);
    if (!(leaf->contents & CONTENTS_SOLID) && (leaf->cluster != s_viewCluster2))
    {
        s_viewCluster2 = leaf->cluster;
    }
}

// Stamps the leafs in the current clusters' PVS - and the node chains above
// them - with the new vis frame count. Skipped entirely while the camera stays
// in the same cluster(s), which is the common case.
void MarkLeaves(const mod::ModelInstance & world)
{
    PS2_PROFILE_SCOPED_EVENT(prof_evt::MarkLeaves);

    if (s_oldViewCluster  == s_viewCluster  &&
        s_oldViewCluster2 == s_viewCluster2 &&
        s_viewCluster != kInvalidCluster)
    {
        return; // Same clusters as the previous frame; marks still valid.
    }

    ++s_visFrameCount;
    s_oldViewCluster  = s_viewCluster;
    s_oldViewCluster2 = s_viewCluster2;

    if (s_viewCluster == kInvalidCluster || !CM_HasVisibility())
    {
        // Outside the map or no PVS data: mark everything visible.
        for (int i = 0; i < world.Brush().numLeafs; ++i)
        {
            world.Brush().leafs[i].visFrame = s_visFrameCount;
        }
        for (int i = 0; i < world.Brush().numNodes; ++i)
        {
            world.Brush().nodes[i].visFrame = s_visFrameCount;
        }
        return;
    }

    const u8 * vis = GetClusterPVS(s_viewCluster);

    // Scratch for the two-cluster PVS union used when the camera straddles a solid
    // water boundary. The single-cluster row comes from CM_ClusterPVS, which owns its
    // own buffer - this only exists because combining two clusters needs the first row
    // kept while the second is decompressed over it.
    alignas(16) u8 fatPvs[MAX_MAP_LEAFS / 8];

    // May have to combine two clusters because of solid water boundaries:
    if (s_viewCluster2 != s_viewCluster)
    {
        // Copy the first row out before asking for the second: CM_ClusterPVS
        // decompresses both into the same buffer.
        std::memcpy(fatPvs, vis, static_cast<size_t>((world.Brush().numLeafs + 7) / 8));
        vis = GetClusterPVS(s_viewCluster2);

        // Both buffers are 16-byte aligned, so OR them a word at a time.
        u32 * fat = static_cast<u32 *>(static_cast<void *>(fatPvs));
        const u32 * add = static_cast<const u32 *>(static_cast<const void *>(vis));

        const int words = (world.Brush().numLeafs + 31) / 32;
        for (int i = 0; i < words; ++i)
        {
            fat[i] |= add[i];
        }
        vis = fatPvs;
    }

    mod::ModelLeaf * leaf = world.Brush().leafs;
    for (int i = 0; i < world.Brush().numLeafs; ++i, ++leaf)
    {
        const int cluster = leaf->cluster;
        if (cluster == kInvalidCluster)
        {
            continue;
        }

        if (vis[cluster >> 3] & (1 << (cluster & 7)))
        {
            auto * node = reinterpret_cast<mod::ModelNode *>(leaf);
            do
            {
                if (node->visFrame == s_visFrameCount)
                {
                    break; // This branch is already marked up to the root.
                }
                node->visFrame = s_visFrameCount;
                node = node->parent;
            } while (node != nullptr);
        }
    }
}

// ------------------------------------------------------------------------------------------------
// World BSP walk and texture chains
// ------------------------------------------------------------------------------------------------

// Returns the texture a surface draws with, following the animation chain for
// animated walls (torches, screens). Never null: the model loader substitutes
// the debug checkerboard for missing wall textures. World surfaces step the
// chain on game time; brush model entities step it on entity.frame instead,
// which is how the game scripts a door or button changing its own texture.
const tex::Texture * TextureAnimation(const mod::ModelTexInfo * texInfo, int animFrame)
{
    PS2_Assert(texInfo != nullptr && texInfo->texture != nullptr);

    if (texInfo->next == nullptr)
    {
        return texInfo->texture; // Not animated.
    }

    int c = animFrame % texInfo->numFrames;
    while (c-- > 0)
    {
        texInfo = texInfo->next;
    }
    return texInfo->texture;
}

// Recursively marks and chains the visible world surfaces: walks the BSP
// front-to-back, culling nodes against the PVS marks and the view frustum,
// and threads each drawable surface onto its texture's chain so the next
// DrawTextureChains() call renders what was collected here.
void RecursiveWorldNode(const refdef_t & viewDef, const mod::ModelInstance & world, mod::ModelNode * node,
                        int clipFlags)
{
    if (node->contents == CONTENTS_SOLID)
    {
        return;
    }
    if (node->visFrame != s_visFrameCount)
    {
        return; // Not reachable from the current PVS cluster.
    }
    // Only the planes the parent was not already entirely inside.
    if (clipFlags != 0)
    {
        clipFlags = CullBoxToFrustum(node->minmaxs, clipFlags);
        if (clipFlags < 0)
        {
            return; // Entirely outside the view frustum.
        }
    }

    PS2_PROFILE_ONLY(++s_drawStats.nodesWalked);

    // Leaf: stamp its surfaces as drawable this frame.
    if (node->contents != -1)
    {
        auto * leaf = reinterpret_cast<mod::ModelLeaf *>(node);

        // Check for door-connected areas:
        if (viewDef.areabits != nullptr)
        {
            if (!(viewDef.areabits[leaf->area >> 3] & (1 << (leaf->area & 7))))
            {
                return; // Not visible.
            }
        }

        mod::ModelSurface ** mark = leaf->firstMarkSurface;
        for (int i = 0; i < leaf->numMarkSurfaces; ++i, ++mark)
        {
            (*mark)->visFrame = s_frameCount;
        }
        return;
    }

    // Decision node: find which side of its plane the camera is on.
    float dot;
    const cplane_t * const plane = node->plane;
    switch (plane->type)
    {
    case PLANE_X:
        dot = viewDef.vieworg[0] - plane->dist;
        break;
    case PLANE_Y:
        dot = viewDef.vieworg[1] - plane->dist;
        break;
    case PLANE_Z:
        dot = viewDef.vieworg[2] - plane->dist;
        break;
    default:
        dot = DotProduct(viewDef.vieworg, plane->normal) - plane->dist;
        break;
    }

    const int  side         = (dot >= 0.0f) ? 0 : 1;
    const bool cameraOnBack = (side == 1);

    // Recurse down the camera side first (front-to-back order)...
    RecursiveWorldNode(viewDef, world, node->children[side], clipFlags);

    // ...then chain this node's surfaces that face the camera...
    mod::ModelSurface * surf = world.Brush().surfaces + node->firstSurface;
    for (int i = 0; i < node->numSurfaces; ++i, ++surf)
    {
        if (surf->visFrame != s_frameCount)
        {
            continue; // Not in a visible leaf.
        }
        if (HasFlag(surf->flags, mod::SurfaceFlags::PlaneBack) != cameraOnBack)
        {
            continue; // Facing away from the camera.
        }

        const int texFlags = surf->texInfo->flags;
        if (texFlags & SURF_SKY)
        {
            // Never drawn: a sky surface is a hole, and all it contributes is
            // which part of the skybox the player can see through it.
            sky::AddSurface(*surf, viewDef.vieworg);
            continue;
        }

        if (texFlags & (SURF_TRANS33 | SURF_TRANS66 | SURF_WARP))
        {
            // Translucent or turbulent: deferred to the back-to-front pass at
            // the end of the frame. World geometry draws in world space, so
            // the plain view-projection is transform enough.
            PushAlphaSurface(*surf, *TextureAnimation(surf->texInfo, s_textureAnimFrame), s_viewProjMatrix);
            continue;
        }

        // Opaque: thread onto its texture's draw chain.
        PS2_PROFILE_ONLY(++s_drawStats.surfaces);
        const tex::Texture * texture = TextureAnimation(surf->texInfo, s_textureAnimFrame);
        if (texture->textureChain == nullptr)
        {
            // First surface for this texture this frame; remember the chain.
            PS2_AssertMsg(s_chainTextureCount < kMaxChainTextures, "Out of texture chain slots!");
            s_chainTextures[s_chainTextureCount++] = texture;
        }
        surf->textureChain    = texture->textureChain;
        texture->textureChain = surf;

        if (s_worldStrips.Enabled())
        {
            surf->strips = SurfaceStrips(*surf);
        }

        // Rebuild the surface's luxels if its lighting moved since they were
        // baked, and thread it onto its atlas's chain for the lightmap pass.
        // Here rather than at draw time because this walk reaches each visible
        // surface exactly once, so the rebuild cannot be done twice over.
        if (surf->lightmapTextureNum != mod::kNotLightmapped)
        {
            lm::ChainSurface(*surf, viewDef, s_frameCount);
        }
    }

    // ...and finally recurse down the far side.
    RecursiveWorldNode(viewDef, world, node->children[side ^ 1], clipFlags);
}

// ------------------------------------------------------------------------------------------------
// Triangle gathering and submission
// ------------------------------------------------------------------------------------------------

// Everything the gather path needs beyond the geometry itself. The world pass
// draws untransformed, fullbright and opaque; a brush model entity carries its
// own model-view-projection and may blend, so the same clipper and scratch
// buffer serve both.
struct SurfaceDrawState
{
    // What the gather appends to. Scoped to the pass that built this state: two
    // streams holding claimed command buffer spans at once is not a thing the
    // buffer can represent (see rs::TriangleStream).
    rs::TriangleStream * stream = nullptr;

    // Draws with this; the world's is the plain view-projection. Kept here as
    // well as on the stream because ApplyDrawState is what hands it over.
    const math::Mat4 * mvp = nullptr;

    // Packed vertex colour (GS modulate: 128 = unchanged, alpha 0x80 = 1.0).
    u32 rgba = 0;

    // Batch flags, i.e. whether the submission blends.
    rs::DrawFlags flags = rs::DrawFlags::None;

    // Gouraud alpha: take each vertex's alpha from its own corner's st.z
    // (0..1) instead of from 'rgba', whose RGB is still used for all three
    // corners. The gather path is otherwise flat-shaded - one colour per
    // batch - and this is the cheapest way out of that, since st is already
    // a whole quadword the clipper interpolates and .z was spare.
    bool vertexAlpha = false;

    // Feed the gather the vertices' lightmap UVs instead of their diffuse
    // ones - the second pass over the same geometry that modulates in the
    // lightmap. Defaulted because only that one pass wants it; every other
    // draw leaves it alone.
    bool lightmapUVs = false;

    // Tint the surface being gathered by the luxel chroma its vertices carry
    // (PolyVertex::rgba), rather than leaving the vertex colour flat.
    // Set per surface by the diffuse passes: the lightmap pass can only deliver
    // a luxel's intensity, so its colour rides the vertex colour the GS
    // modulates the wall texture by instead. Mutually exclusive with
    // vertexAlpha, which owns that colour's alpha byte.
    bool lightmapTint = false;

    // The loader's PolyVertex is exactly what this pass wants in the batch, so
    // GatherPolyTriangles can hand the model's own memory to the DMA instead of
    // rebuilding a vertex per corner. True whenever the pass draws with the colour
    // the bake put there - which is every shipping path; the debug views that
    // override it (ps2_lightmap_only, ps2_lightmap_color 0) and translucent brush
    // models, which carry the entity's alpha rather than the surface's, fall back
    // to BuildPolyVertexCache.
    bool bakedVertices = false;
};

// ------------------------------------------------------------------------------------------------
// Triangle gathering through the clipper
//
// Sprites, beams, null models and the dlight flares build their corners here
// and hand them to GatherTriangle, which turns them into batch vertices. VU1
// cuts whatever straddles; nothing on this path meets the EE clipper any more.
// ------------------------------------------------------------------------------------------------

struct GatherCorner
{
    math::Vec3 position;
    math::Vec3 st;
};

// Scales one 0-255 colour channel by a 0..1 factor, rounded so a factor of 1
// leaves it exactly where it was.
// Applies a vertex's cached luxel chroma (lm::CacheSurfaceVertexColors) to a
// batch colour. The cache holds what a fullbright batch wants, which is the
// overwhelmingly common case and needs nothing further.
//
// The rest - the lightmap-only debug view, and translucent brush models at their
// flat quarter alpha - rescale it with integer maths rather than falling back to
// re-sampling the atlas: the cached channel is the chroma times 128, so
// (base * cached) >> 7 recovers base times chroma, with no float conversions and
// no 128 KB mirror read.
Q_ALWAYS_INLINE u32 ApplyCachedLightmapColor(const u32 base, const u32 cached)
{
    if (base == kFullBright)
    {
        return cached;
    }

    const auto channel = [](const u32 b, const u32 c) -> u32
    {
        const u32 scaled = ((b * c) + 64u) >> 7;
        return (scaled > 255u) ? 255u : scaled;
    };

    return channel( base        & 0xFFu,  cached        & 0xFFu)
        | (channel((base >>  8) & 0xFFu, (cached >>  8) & 0xFFu) <<  8)
        | (channel((base >> 16) & 0xFFu, (cached >> 16) & 0xFFu) << 16)
        | (base & 0xFF000000u); // The batch keeps its own alpha.
}

// Swaps the batch colour's alpha for this vertex's own, clamped onto the GS's
// 0..0x80 = 0..1.0 alpha scale.
Q_ALWAYS_INLINE u32 WithVertexAlpha(u32 rgba, float alpha)
{
    const float scaled = alpha * 128.0f;
    const u32   packed = (scaled >= 128.0f) ? 128u
                       : (scaled <= 0.0f)   ? 0u
                                            : static_cast<u32>(scaled);
    return (rgba & 0x00FFFFFFu) | (packed << 24);
}

// One triangle from the gathers that are not surfaces - sprites, beams, null
// models and the dlight flares - straight into the batch. VU1 cuts it.
//
// The corners arrive carrying a position and UVs, and for the flares an alpha
// per vertex in st.z, which is the one thing the batch colour cannot express;
// it folds into rgba here, which is where the clipper's extra lanes used to go.
// The two free lanes DrawVertex keeps for the world's second UV set are zeroed:
// no microprogram reads them, the translation row being scaled by a hardwired
// 1.0 and Q synthesised from the divide.
Q_ALWAYS_INLINE void GatherTriangle(const GatherCorner (&corners)[3], const SurfaceDrawState & state)
{
    state.stream->BeginVerts(3);

    vu1::DrawVertex * __restrict const dst = state.stream->PushTriangle();
    for (int i = 0; i < 3; ++i)
    {
        const GatherCorner & src = corners[i];

        dst[i].position   = src.position;
        dst[i].rgba       = state.vertexAlpha ? WithVertexAlpha(state.rgba, src.st.z) : state.rgba;
        dst[i].s          = src.st.x;
        dst[i].t          = src.st.y;
        dst[i].lightmap_s = 0.0f;
        dst[i].lightmap_t = 0.0f;
    }
}

// Hands the pass's transform, flags and texture to its stream, which flushes whatever it gathered
// under the outgoing set first. Everything submitted from here draws with these.
Q_ALWAYS_INLINE void ApplyDrawState(const SurfaceDrawState & state, const tex::Texture & texture)
{
    state.stream->SetTransform(*state.mvp);
    state.stream->SetDrawFlags(state.flags);
    state.stream->SetTexture(texture);
}

// Every vertex the polygon being gathered can emit, already in the form the
// batch wants. Filled by GatherPolyTriangles, and bounded by
// mod::kTriangulationMaxVerts as it is. File level rather than a local because
// 128 entries is 4 KB of stack, and gathers never interleave - the same
// single-caller-at-a-time discipline the sky path's clip::Scratch relies on.
static mod::PolyVertex s_polyVertexCache[mod::kTriangulationMaxVerts];

// Fills s_polyVertexCache with the polygon's vertices as the batch wants them.
//
// Every read of the draw state is hoisted into a local first. They look loop
// invariant, but the build stores through a mod::PolyVertex while the state
// arrives by reference, and the renderer builds with -fno-strict-aliasing - so
// left in place the compiler must assume each store could have changed them and
// reload all four every single time round.
Q_ALWAYS_INLINE void BuildPolyVertexCache(const mod::ModelPoly & poly, const SurfaceDrawState & state)
{
    const mod::PolyVertex * const verts = poly.vertexes;

    const bool tinted      = state.lightmapTint;
    const bool lightmapUVs = state.lightmapUVs;
    const u32  baseRgba    = state.rgba;

    // The untinted colour is the same for every vertex of every polygon: this
    // path leaves the alpha lane zero, so the alpha branch reads a
    // constant 0.0f here. Fold it once rather than per vertex.
    const u32 flatRgba = (!tinted && state.vertexAlpha) ? WithVertexAlpha(baseRgba, 0.0f) : baseRgba;

    const int numVerts = poly.numVerts;
    for (int v = 0; v < numVerts; ++v)
    {
        const mod::PolyVertex & src = verts[v];
        mod::PolyVertex & dst = s_polyVertexCache[v];

        dst.position = src.position;
        // The chroma comes off the vertex rather than out of the atlas: it was
        // sampled once when the luxels were baked. See PolyVertex::rgba.
        dst.rgba = tinted ? ApplyCachedLightmapColor(baseRgba, src.rgba) : flatRgba;
        dst.s    = lightmapUVs ? src.lightmap_s : src.s;
        dst.t    = lightmapUVs ? src.lightmap_t : src.t;
        // The lightmap lanes are left as they fall: nothing downstream reads them.
    }
}

// Appends a polygon's triangles to the stream, clipping the ones that cross the VU clip volume.
// The gather for a surface SurfaceInsideClipVolume has already cleared: every
// triangle is known to survive the VU's judgement whole, so there is nothing for
// the clipper to decide and the vertices go straight into the batch.
// The colour has to match VertexColor exactly, since a surface can take either
// path depending only on where the camera is standing.
//
// Built in two passes, because a fan emits each of its vertices more than once -
// 12.05 emissions per surface against 6 unique vertices, measured - and every
// emission of one is byte for byte the same. So each vertex is assembled once
// into s_polyVertexCache and the triangle loop only copies, which also lifts the
// draw state's branches out of the inner loop entirely.
void GatherPolyTriangles(const mod::ModelPoly & poly, const SurfaceDrawState & state)
{
    // TriangulatePolygon refuses a polygon wider than the cache and leaves its
    // triangle list degenerate, so one draws nothing by either route; bailing
    // here keeps the cache fill in bounds without a second bound to check.
    if (poly.numVerts > mod::kTriangulationMaxVerts) [[unlikely]]
    {
        return;
    }

    // Where the batch's vertices come from. Cheapest first: the loader's own,
    // handed over untouched; or a rebuilt cache, for the debug views whose colour
    // the bake does not match.
    const mod::PolyVertex * src;
    if (state.bakedVertices)
    {
        src = poly.vertexes;
    }
    else
    {
        BuildPolyVertexCache(poly, state);
        src = s_polyVertexCache;
    }

    // The lightmap pass draws the same geometry through the other UV set. Its
    // colour is flat: the Modulate blend takes the luxel's intensity from the
    // texture and leaves its source-colour term at zero, so the chroma the bake
    // left in the vertex belongs to the diffuse pass, not this one.
    const bool patchLightmapUVs = state.bakedVertices && state.lightmapUVs;

    const mod::ModelTriangle * __restrict const tris = poly.triangles;
    const mod::PolyVertex * const polyVerts = poly.vertexes;
    const int numTriangles = poly.numVerts - 2;
    if (numTriangles <= 0) [[unlikely]]
    {
        return;
    }

    // The whole polygon's room claimed once and written through a cursor of our own, rather than
    // pushed a triangle at a time through the stream - which reloaded the stream and three of its
    // members and stored the count back for every triangle (see ReserveVerts). A degenerate
    // triangle leaves its slot for the next one; CommitVerts takes only what was written.
    //
    // __restrict for the same reason as everywhere in these loops: the stores cannot be proven
    // disjoint from the mesh under -fno-strict-aliasing without it. Declared after the one call
    // that may flush.
    mod::PolyVertex * __restrict dst = state.stream->ReserveVerts(numTriangles * 3);

    for (int t = 0; t < numTriangles; ++t)
    {
        // All three indices read up front: after the first store, the compiler would reload them.
        const mod::ModelTriangle & tri = tris[t];
        const int i0 = tri.vertexes[0];
        const int i1 = tri.vertexes[1];
        const int i2 = tri.vertexes[2];

        if (i0 == i1) [[unlikely]]
        {
            continue; // Degenerate leftover from the triangulation.
        }

        if (patchLightmapUVs)
        {
            const int v[3] = { i0, i1, i2 };
            for (int i = 0; i < 3; ++i)
            {
                vu1::CopyDrawVertex(dst[i], src[v[i]]);
                dst[i].rgba = kFullBright;
                dst[i].s = polyVerts[v[i]].lightmap_s;
                dst[i].t = polyVerts[v[i]].lightmap_t;
            }
        }
        else
        {
            vu1::CopyDrawVertex(dst[0], src[i0]);
            vu1::CopyDrawVertex(dst[1], src[i1]);
            vu1::CopyDrawVertex(dst[2], src[i2]);
        }
        dst += 3;
    }

    state.stream->CommitVerts(dst);
}

// ------------------------------------------------------------------------------------------------
// Turbulent (warped) surfaces: water, lava, slime
// ------------------------------------------------------------------------------------------------

// A subdivided warp polygon is a fan: a centre vertex, the ring, then a
// duplicate of the first to close it. SubdividePolygon splits at 64-unit
// boundaries, so a leaf never exceeds that many ring vertices.
constexpr int kMaxWarpPolyVerts = 64 + 2;

// Gathers a turbulent surface. The warp animation itself - ref_gl's
// EmitWaterPolys, where every vertex's texture coordinates are pushed around by
// a sine of the *other* axis plus time, which is what makes the surface ripple
// while the geometry stays put - happens on the VU, at each triangle's corners
// (see BatchWarp). What is left here is the fan walk.
//
// These polygons are shaped differently from ordinary ones, so this cannot go
// through GatherPolyTriangles: the loader's SubdivideSurface leaves each as a
// fan with no triangle list at all (reading poly.triangles would dereference
// null), and with texture coordinates still in raw texel units. Both follow
// ref_gl, whose GL_SubdivideSurface builds fans for glBegin(GL_TRIANGLE_FAN)
// and leaves the texel-to-image division to EmitWaterPolys - which is now the
// microprogram's last step rather than this function's.
//
// Raw texel units are exactly what the warp wants: the sine takes the texel
// coordinate, not the normalized one. So nothing here has to touch a vertex at
// all, and both paths below hand over the loader's own memory - see
// rs::DrawFlags::Warped for the batch state that goes with it.
void DrawAnimatedWaterPolys(const mod::ModelSurface & surf, const SurfaceDrawState & state)
{
    PS2_PROFILE_SCOPED_EVENT(prof_evt::TurbSurfs);
    PS2_PROFILE_ONLY(++s_drawStats.surfacesTurb);

    for (const mod::ModelPoly * poly = surf.polys; poly != nullptr; poly = poly->next)
    {
        PS2_AssertMsg(poly->numVerts <= kMaxWarpPolyVerts, "Warp polygon larger than a subdivision leaf!");

        // Vertex 0, then each adjacent pair round the ring.
        //
        // The loader's vertices go straight into the batch. The warp reads neither
        // .w nor .q - it scales the MVP's translation row by a hardwired 1.0 and
        // synthesises Q from the divide - so the lightmap coordinates PolyVertex
        // parks in those two lanes ride along unread, and the colour the bake left
        // is already the one this pass draws.
        //
        // The raw texels stay raw all the way to VU1, large as they are: the
        // ripple's phase is a function of them, so the loader cannot rebase them
        // the way it does a wall's (ps2_st_rebase). warpCorners does it after the
        // warp instead, per triangle, and warps the corners before any cut.
        const int numTriangles = poly->numVerts - 2;
        const mod::PolyVertex * const src = poly->vertexes;

        for (int t = 0; t < numTriangles; ++t)
        {
            state.stream->BeginVerts(3);

            mod::PolyVertex * const dst = state.stream->PushTriangle();
            vu1::CopyDrawVertex(dst[0], src[0]);
            vu1::CopyDrawVertex(dst[1], src[t + 1]);
            vu1::CopyDrawVertex(dst[2], src[t + 2]);
        }
    }
}

// ------------------------------------------------------------------------------------------------
// DrawTextureChains
// ------------------------------------------------------------------------------------------------

// The transform and culling the world pass draws with. World geometry sits in
// world space already, so its "model" transform is the plain view-projection
// and the back-face test takes the world camera. Shared by the diffuse and
// lightmap passes, which must agree on all of it or their triangles would not
// land on the same pixels.
Q_ALWAYS_INLINE SurfaceDrawState WorldSurfaceDrawState(rs::TriangleStream & trisStream)
{
    return SurfaceDrawState {
        .stream = &trisStream,
        .mvp    = &s_viewProjMatrix,
        .rgba   = kFullBright,
    };
}

// Whether the diffuse passes should tint their vertices by the luxel chroma.
// Gated on the lightmap pass as well as its own cvar: the chroma is only half a
// luxel, and laying it down without the intensity that goes with it would tint a
// fullbright world rather than light it.
Q_ALWAYS_INLINE bool LightmapColorEnabled()
{
    return (s_lightmaps->value != 0.0f) && (s_lightmapColor->value != 0.0f);
}

// Draws every texture chain built by RecursiveWorldNode and resets them.
void DrawTextureChains(const SurfaceDrawState & base)
{
    SurfaceDrawState state = base;

    // Lightmap-only debug view: drop the diffuse texture and lay down flat
    // white, so what survives the lightmap pass over it is the lighting alone.
    if (s_lightmapOnly->value != 0.0f)
    {
        state.flags = rs::DrawFlags::Untextured;
        state.rgba  = vu1::PackColorRGBA(255, 255, 255, 0x80);
    }

    const bool tinted = LightmapColorEnabled();

    // The bake put the luxel chroma in the vertex, which is what a tinted pass
    // over a fullbright batch draws. Anything else - the lightmap-only view above,
    // or the chroma switched off - wants a colour the vertex does not hold.
    state.bakedVertices = tinted && (state.rgba == kFullBright);

    // Strip mode: the world's surfaces carry the strips they reach (RecursiveWorldNode), and each
    // texture draws one batch per set of strips. A brush model's never had theirs set.
    const bool byStrips = (base.mvp == &s_viewProjMatrix) && s_worldStrips.Enabled();

    for (int i = 0; i < s_chainTextureCount; ++i)
    {
        const tex::Texture * texture = s_chainTextures[i];

        // Flushes what the previous chain gathered, under its own texture.
        ApplyDrawState(state, *texture);

        if (!byStrips)
        {
            for (const mod::ModelSurface * surf = texture->textureChain; surf != nullptr; surf = surf->textureChain)
            {
                // Unlightmapped here means sky: RecursiveWorldNode sends turbulent
                // and translucent faces down the alpha pass instead.
                state.lightmapTint = tinted && (surf->lightmapTextureNum != mod::kNotLightmapped);

                for (const mod::ModelPoly * poly = surf->polys; poly != nullptr; poly = poly->next)
                {
                    GatherPolyTriangles(*poly, state);
                }
            }
        }
        else
        {
            // Which sets of strips the chain holds, then the chain once per set: a pointer walk a
            // set, against a batch's VU work in every pass for the whole chain otherwise.
            u32 sets = 0;
            for (const mod::ModelSurface * surf = texture->textureChain; surf != nullptr; surf = surf->textureChain)
            {
                PS2_AssertMsg(surf->strips != 0, "A world surface the walk never classified!");
                sets |= 1u << surf->strips;
            }
            for (u32 strips = 1; strips <= hires::kAllStrips; ++strips)
            {
                if ((sets & (1u << strips)) == 0)
                {
                    continue;
                }
                state.stream->SetStrips(strips);
                for (const mod::ModelSurface * surf = texture->textureChain; surf != nullptr; surf = surf->textureChain)
                {
                    if (surf->strips != strips)
                    {
                        continue;
                    }
                    state.lightmapTint = tinted && (surf->lightmapTextureNum != mod::kNotLightmapped);
                    for (const mod::ModelPoly * poly = surf->polys; poly != nullptr; poly = poly->next)
                    {
                        GatherPolyTriangles(*poly, state);
                    }
                }
            }
        }

        texture->textureChain = nullptr; // Reset for the next frame.
    }

    // Whatever comes next on this stream draws in every strip.
    state.stream->SetStrips(hires::kAllStrips);
    rs::Submit(*state.stream);
    s_chainTextureCount = 0;
}

// ------------------------------------------------------------------------------------------------
// Lightmap pass
// ------------------------------------------------------------------------------------------------

// Modulates the surfaces the diffuse pass just laid down by their luxel
// intensity, one batch per lightmap atlas. This is the second half of the two
// pass lightmapping: same geometry, same transform, but sampling the atlas
// through the vertices' second UV set and blending with Cd * As, so each pixel
// is scaled by how lit it is. Intensity only - see rs::DrawFlags::Modulate for
// why the GS cannot carry the colour too, and SurfaceDrawState::lightmapTint
// for where it goes instead.
//
// 'base' is the draw state of the pass being lit - the world's or a brush model
// entity's - so the two agree on transform and culling and their triangles land
// on the same pixels. Depth writes are masked and the z-test is GREATER_EQUAL,
// so the pass re-covers exactly what pass one wrote without fighting it.
void DrawLightmapChains(const SurfaceDrawState & base)
{
    if (s_lightmaps->value == 0.0f)
    {
        lm::ClearChains(); // Chained anyway while walking; drop them unlit.
        return;
    }

    SurfaceDrawState state = base;
    state.rgba = kFullBright; // alpha 0x80 keeps the luxel's own alpha
    state.flags = rs::DrawFlags::Modulate;

    // Dynamic lights ride this pass rather than a third one: the Modulate blend
    // leaves its source-colour term at zero, so the vertex colour was going
    // spare, and the lit microprogram fills it with the point-light sum while
    // the blend adds it on top of what the luxels modulate.
    //
    // World transform only - the microprogram lights in world space, and a brush
    // model's vertices are in its own model space (see the same guard below).
    //
    // This pass and the diffuse one now run the same microprogram - the flag picks
    // a colour mode inside it rather than a program of its own - so the two cut
    // identically whether or not VU1 is doing the clipping. That is the property
    // that matters: clipping one pass on the EE and the other on the VU leaves the
    // polygons disagreeing at the seam, and clipping only the diffuse one left the
    // lightmap rejected whole and the surface fullbright.
    if (VuDynamicLightsEnabled() && base.mvp == &s_viewProjMatrix)
    {
        state.flags = state.flags | rs::DrawFlags::DynamicLights;
    }

    state.vertexAlpha  = false;
    state.lightmapUVs  = true;
    state.lightmapTint = false; // The chroma is the diffuse pass's half; this one carries the intensity.

    // Same vertices as the diffuse pass; the emit swaps in the second UV set and
    // flattens the colour as it copies.
    state.bakedVertices = true;

    // As DrawTextureChains: one batch per atlas and set of strips in strip mode.
    const bool byStrips = (base.mvp == &s_viewProjMatrix) && s_worldStrips.Enabled();

    const int numLightmaps = lm::NumAtlases();
    for (int i = 0; i < numLightmaps; ++i)
    {
        const mod::ModelSurface * const chain = lm::AtlasChain(i);
        if (chain == nullptr)
        {
            continue; // Nothing visible packed into this atlas.
        }

        const tex::Texture & atlas = lm::AtlasTexture(i);
        ApplyDrawState(state, atlas);

        if (!byStrips)
        {
            for (const mod::ModelSurface * surf = chain; surf != nullptr; surf = surf->lightmapChain)
            {
                for (const mod::ModelPoly * poly = surf->polys; poly != nullptr; poly = poly->next)
                {
                    GatherPolyTriangles(*poly, state);
                }
            }
            continue;
        }

        u32 sets = 0;
        for (const mod::ModelSurface * surf = chain; surf != nullptr; surf = surf->lightmapChain)
        {
            PS2_AssertMsg(surf->strips != 0, "A world surface the walk never classified!");
            sets |= 1u << surf->strips;
        }
        for (u32 strips = 1; strips <= hires::kAllStrips; ++strips)
        {
            if ((sets & (1u << strips)) == 0)
            {
                continue;
            }
            state.stream->SetStrips(strips);
            for (const mod::ModelSurface * surf = chain; surf != nullptr; surf = surf->lightmapChain)
            {
                if (surf->strips != strips)
                {
                    continue;
                }
                for (const mod::ModelPoly * poly = surf->polys; poly != nullptr; poly = poly->next)
                {
                    GatherPolyTriangles(*poly, state);
                }
            }
        }
    }

    state.stream->SetStrips(hires::kAllStrips);
    rs::Submit(*state.stream);
    lm::ClearChains();
}

// ------------------------------------------------------------------------------------------------
// Light level readback
// ------------------------------------------------------------------------------------------------

// Quake 2's channel for telling the game code how brightly lit the player is:
// the client reads r_lightlevel back out of the cvar system every frame and
// packs it into the usercmd (cl_input.c), where the server uses it to decide
// how visible the player is. Nothing about it is graphics - the renderer just
// happens to be the only thing that can sample the lightmaps.
//
// The value is the largest of the three sampled colour components scaled by
// 150, which is what the software renderer's mono light value worked out to.
// Written straight into cvar_t::value, as ref_gl's R_SetLightLevel does: this
// runs every frame and the cvar's string form is never read.
void SetLightLevel(const refdef_t & viewDef)
{
    if (viewDef.rdflags & RDF_NOWORLDMODEL)
    {
        return; // No world to sample; leave the last value alone (ref_gl does).
    }

    vec3_t shadeLight = { 1.0f, 1.0f, 1.0f };
    vec3_t lightSpot  = {}; // Unused here; the shadow anchor is for entity models.
    CalcPointLightColor(viewDef, viewDef.vieworg, shadeLight, lightSpot);

    float brightest = shadeLight[0];
    if (shadeLight[1] > brightest) { brightest = shadeLight[1]; }
    if (shadeLight[2] > brightest) { brightest = shadeLight[2]; }

    s_lightLevel->value = 150.0f * brightest;
}

// ------------------------------------------------------------------------------------------------
// Full screen colour blend (ref_gl's R_Flash / R_PolyBlend)
// ------------------------------------------------------------------------------------------------

// Scales a 0..1 blend channel onto 0..255, clamped: refdef_t::blend comes
// straight off the wire (cl_ents.c) or out of cl_testblend, and nothing
// upstream promises the range a cast would need.
Q_ALWAYS_INLINE u8 BlendChannelToByte(const float channel)
{
    const float scaled = channel * 255.0f;
    return (scaled >= 255.0f) ? 255u
         : (scaled <= 0.0f)   ? 0u
                              : static_cast<u8>(scaled);
}

// The damage/powerup/underwater tint the game code accumulates in
// refdef_t::blend (SV_CalcBlend in p_view.c), as one blended rectangle over
// the finished 3D scene.
//
// Fills the whole framebuffer rather than the refdef's view rectangle, which
// is where ref_gl's viewport put it: the 3D path here sets no scissor, so at
// scr_viewsize < 100 the scene has already been drawn over the border that
// SCR_TileClear laid down, and tinting only the rectangle would leave that
// overdrawn border untinted.
//
// This opens the deferred 2D batch, which is what puts it under the HUD: every
// 2D primitive the client draws after re.RenderFrame returns appends to the
// same batch, and nothing flushes it until rs::EndFrame.
void RenderBlendedOverlay(const refdef_t & viewDef)
{
    if (s_polyblend->value == 0.0f)
    {
        return;
    }
    if (viewDef.blend[3] <= 0.0f)
    {
        return; // Fully transparent: nothing to tint.
    }

    rs::FillRect(0, 0, gs::Width(), gs::Height(),
                 BlendChannelToByte(viewDef.blend[0]),
                 BlendChannelToByte(viewDef.blend[1]),
                 BlendChannelToByte(viewDef.blend[2]),
                 BlendChannelToByte(viewDef.blend[3]));
}

// ------------------------------------------------------------------------------------------------
// Translucent surface pass
// ------------------------------------------------------------------------------------------------

// Vertex colour for a deferred surface: ref_gl's R_DrawAlphaSurfaces alphas on
// the GS's 0x80 = 1.0 scale. Surfaces that are turbulent but not explicitly
// translucent (lava, slime) still go through the blend at full opacity, as
// they do there.
// The colour a translucent surface draws with. The loader bakes this same value
// into the surface's vertices (see CacheSurfaceVertexColors), so this is now only
// what the deferred pass breaks its batches on - the vertices carry it themselves.
Q_ALWAYS_INLINE u32 AlphaSurfaceColor(const int texFlags)
{
    const u32 alpha = (texFlags & SURF_TRANS33) ? mod::kTrans33Alpha
                    : (texFlags & SURF_TRANS66) ? mod::kTrans66Alpha
                                                : 0x80u;
    return vu1::PackColorRGBA(128, 128, 128, alpha);
}

// Draws everything RecursiveWorldNode and DrawBrushModelEntity set aside -
// glass, water, lava, slime - blended over the finished opaque scene. Called
// last in the frame, where ref_gl calls R_DrawAlphaSurfaces.
//
// Walked in reverse of collection order, which is back to front: the BSP walk
// that collected them ran front to back (ref_gl reaches the same order by
// prepending to a linked list). The entries are depth-ordered rather than
// grouped by texture, so unlike the opaque pass the batch has to break
// whenever the texture, the transform or the alpha changes.
//
// Brush model surfaces were collected after the whole world walk, so reversing
// puts them ahead of even the farthest world surface. That is a real mis-sort
// - and the same one ref_gl has - but it only shows when a translucent
// submodel sits behind translucent world geometry. Sorting the entries by
// view distance would fix it, at the price of the depth order the BSP walk
// hands us for free.
void RenderAlphaSurfaces()
{
    PS2_PROFILE_SCOPED_EVENT(prof_evt::AlphaSurfs);

    if (s_alphaSurfaceCount == 0 || s_skipAlphaSurfaces->value != 0.0f)
    {
        s_alphaSurfaceCount      = 0;
        s_alphaEntityMatrixCount = 0;
        return;
    }

    auto trisStream = rs::Begin<rs::TriangleStream>(kBatchMaxVerts);
    SurfaceDrawState state = {
        .stream = &trisStream,
        .mvp    = nullptr, // Per entry, below; no entry ever carries null, so the first always switches.
        .flags  = rs::DrawFlags::Blended,
        .vertexAlpha = false
    };

    // The loader baked each translucent surface's own blend colour into its
    // vertices, which is exactly what this pass draws them with - so the
    // per-entry 'rgba' below only decides where the batches break.
    state.bakedVertices = true;

    const tex::Texture * batchTexture = nullptr;

    for (int i = s_alphaSurfaceCount - 1; i >= 0; --i)
    {
        const AlphaSurface & entry = s_alphaSurfaces[i];

        const int texFlags = entry.surf->texInfo->flags;
        const u32 rgba     = AlphaSurfaceColor(texFlags);

        // A turbulent surface runs a different microprogram, which wants its UVs in raw texels
        // rather than normalized - so these two cannot share a batch with the flat translucent
        // surfaces this pass interleaves them with, nor with each other across the flowing flag.
        rs::DrawFlags flags = rs::DrawFlags::Blended;
        if (texFlags & SURF_WARP)
        {
            flags = flags | rs::DrawFlags::Warped;
            if (texFlags & SURF_FLOWING)
            {
                flags = flags | rs::DrawFlags::WarpFlowing;
            }
        }

        if (entry.texture != batchTexture || entry.mvp != state.mvp
            || rgba != state.rgba || flags != state.flags)
        {
            // Explicitly, because 'rgba' is gather policy rather than stream state: a run that
            // differs only in colour still has to break here, and the stream setters below would
            // not know to. Free when the texture, transform or flags changed too - they flush first.
            rs::Submit(*state.stream);

            batchTexture = entry.texture;
            state.mvp    = entry.mvp;
            state.rgba   = rgba;
            state.flags  = flags;
            ApplyDrawState(state, *batchTexture);
        }


        if (texFlags & SURF_WARP)
        {
            // Turbulent: its own fan walk; the coordinates animate on the VU.
            DrawAnimatedWaterPolys(*entry.surf, state);
            continue;
        }

        for (const mod::ModelPoly * poly = entry.surf->polys; poly != nullptr; poly = poly->next)
        {
            GatherPolyTriangles(*poly, state);
        }
    }

    rs::Submit(*state.stream);

    s_alphaSurfaceCount      = 0;
    s_alphaEntityMatrixCount = 0;
}

// ------------------------------------------------------------------------------------------------
// Dynamic Lights (dlights)
// ------------------------------------------------------------------------------------------------

constexpr float kDLightCutoff = 64.0f;

// Rim points around a flare. ref_gl walks i = 16 down to 0, whose first and
// last points coincide (a = 2*PI and a = 0) purely to close the fan, so there
// are 16 distinct ones and 16 wedges.
constexpr int kNumFlareSegs = 16;

// ref_gl's 0.2 dimming of the light colour, on the 0-255 scale an untextured
// vertex needs. Not the 128 modulate identity the textured paths use: with
// PRIM's TME bit clear there is no texture function to be the identity of, so
// the vertex byte lands on screen as-is and 128 would halve every flare.
//
// Clamped at both ends because neither is guaranteed: dlight colours are 0..1
// by convention, but nothing bounds the top, and the client hands out negative
// ones for its "dark light" effects (cl_ents.c's V_AddLight(..., -1, -1, -1)),
// which would wrap catastrophically through the unsigned cast. OpenGL clamps
// these for free in glColor3f; we do it by hand.
Q_ALWAYS_INLINE u32 FlareChannel(float colorComponent)
{
    const float scaled = colorComponent * 0.2f * 255.0f;
    return (scaled >= 255.0f) ? 255u : ((scaled <= 0.0f) ? 0u : static_cast<u32>(scaled));
}

// A Quake2 Dynamic Light (dlight) is a point light simulated with a circular billboarded
// sprite that follows the light source. This is used to simulate gunshot flares for example.
// The sprite is rendered with additive blending (e.g. glBlendFunc(GL_ONE, GL_ONE) in ref_gl).
// This is the fallback codepath for when dynamic lightmaps are not enabled.
//
// Geometry is ref_gl's R_RenderDlight: a fan whose rim lies on the camera
// plane and whose centre is pulled one radius *towards* the camera, so it is
// really a shallow cone pointed at the eye rather than a flat disc.
//
// ref_gl fades the flare out by interpolating the vertex colour from the light
// colour at the centre to black at the rim, and adding that. We interpolate
// the vertex *alpha* from 1 to 0 over a flat-coloured fan instead, which the
// additive blend (Cs * As + Cd) makes arithmetically identical - both add
// colour * (1 - r) at radius fraction r - and which the flat-shaded gather
// path can actually express, since only the alpha has to vary per vertex.
// It also lets the batch's alpha test discard the invisible outer rim rather
// than blending zeroes over it.
void RenderDLights(const refdef_t & viewDef)
{
    if (s_dynamicLightmaps->value != 0.0f)
    {
        // Dynamic lights are simulated via the dynamic lightmap texture instead.
        return;
    }

    const int numDlights = viewDef.num_dlights;
    if (numDlights <= 0)
    {
        return;
    }

    // Untextured, but a batch still binds one.
    const tex::Texture & texture = tex::DebugTexture();

    auto trisStream = rs::Begin<rs::TriangleStream>(kBatchMaxVerts);
    SurfaceDrawState state = {
        .stream = &trisStream,
        .mvp    = &s_viewProjMatrix, // Billboards are built in world space.
        .rgba   = 0, // Per light; filled in below.
        .flags  = rs::DrawFlags::Additive | rs::DrawFlags::Untextured,
        .vertexAlpha = true // The centre-to-rim fade rides in st.z.
    };

    ApplyDrawState(state, texture);

    const dlight_t * light = viewDef.dlights;
    for (int l = 0; l < numDlights; ++l, ++light)
    {
        const float radius = light->intensity * 0.35f;

        state.rgba = vu1::PackColorRGBA(FlareChannel(light->color[0]),
                                        FlareChannel(light->color[1]),
                                        FlareChannel(light->color[2]), 0x80);

        // The cone apex, at full alpha.
        GatherCorner centre;
        centre.position = { light->origin[0] - (s_forwardVec[0] * radius),
                            light->origin[1] - (s_forwardVec[1] * radius),
                            light->origin[2] - (s_forwardVec[2] * radius) };
        centre.st = { 0.0f, 0.0f, 1.0f };

        // The rim, at zero alpha. ref_gl's descending loop is the same ring
        // walked the other way round, which is why the sine is negated -
        // keeping that preserves its winding.
        GatherCorner rim[kNumFlareSegs];
        for (int i = 0; i < kNumFlareSegs; ++i)
        {
            const float angle = (static_cast<float>(i) / kNumFlareSegs) * (math::kPI * 2.0f);
            const float c     =  math::Cosf(angle) * radius;
            const float s     = -math::Sinf(angle) * radius;

            rim[i].position = { light->origin[0] + (s_rightVec[0] * c) + (s_upVec[0] * s),
                                light->origin[1] + (s_rightVec[1] * c) + (s_upVec[1] * s),
                                light->origin[2] + (s_rightVec[2] * c) + (s_upVec[2] * s) };
            rim[i].st  = { 0.0f, 0.0f, 0.0f };
        }

        // Fan to triangle list, the only topology the VU path takes.
        for (int i = 0; i < kNumFlareSegs; ++i)
        {
            GatherCorner wedge[3] = { centre, rim[i], rim[(i + 1) % kNumFlareSegs] };
            GatherTriangle(wedge, state);
        }

        PS2_PROFILE_ONLY(++s_drawStats.dlights);
    }

    rs::Submit(*state.stream);
}

void MarkDLights(const dlight_t * light, const int bit, const mod::ModelInstance & world, const mod::ModelNode * node)
{
    PS2_Assert(s_dynamicLightmaps->value == 1.0f); // Only the per-luxel rebuild path marks.

    if (node->contents != -1)
    {
        return;
    }

    const cplane_t * splitPlane = node->plane;
    const float dist = DotProduct(light->origin, splitPlane->normal) - splitPlane->dist;

    if (dist > light->intensity - kDLightCutoff)
    {
        MarkDLights(light, bit, world, node->children[0]);
        return;
    }
    if (dist < -light->intensity + kDLightCutoff)
    {
        MarkDLights(light, bit, world, node->children[1]);
        return;
    }

    mod::ModelSurface * surf = world.Brush().surfaces + node->firstSurface;
    const int numSurfaces = node->numSurfaces;

    // Mark the polygons:
    for (int i = 0; i < numSurfaces; ++i, ++surf)
    {
        if (surf->dlightFrame != s_frameCount)
        {
            surf->dlightBits  = 0;
            surf->dlightFrame = s_frameCount;
        }
        surf->dlightBits |= bit;
    }

    MarkDLights(light, bit, world, node->children[0]);
    MarkDLights(light, bit, world, node->children[1]);
}

void PushDLights(const refdef_t & viewDef, const mod::ModelInstance & world)
{
    if (s_dynamicLightmaps->value != 1.0f)
    {
        // Mode 0 draws flares instead; mode 2 lights per vertex on VU1. Neither
        // wants surfaces marked - not stamping dlightFrame is exactly what stops
        // lm::ChainSurface taking its rebuild branch, so the whole per-luxel
        // path switches itself off from here with no other change.
        return;
    }

    const dlight_t * light = viewDef.dlights;
    const int numDlights = viewDef.num_dlights;

    for (int l = 0; l < numDlights; ++l, ++light)
    {
        MarkDLights(light, 1 << l, world, world.Brush().nodes);
    }
}

// ------------------------------------------------------------------------------------------------
// World model pass
// ------------------------------------------------------------------------------------------------

void RenderWorldModel(const refdef_t & viewDef)
{
    PS2_PROFILE_SCOPED_EVENT(prof_evt::World);

    if (viewDef.rdflags & RDF_NOWORLDMODEL)
    {
        return; // Menu/loading screens render no world.
    }
    if (s_skipWorld->value != 0.0f)
    {
        return; // Debug: skip the world pass entirely.
    }

    const mod::ModelInstance * const world = mod::GetWorldModel();
    PS2_AssertMsg(world != nullptr, "RenderFrame without a world model!");

    // Strip mode: the walk below tags each surface with the strips it reaches.
    s_worldStrips.Init(s_viewProjMatrix);

    // World visibility pass (bsp traversal):
    {
        PS2_PROFILE_SCOPED_EVENT(prof_evt::Vis);
        sky::ClearBounds();
        PushDLights(viewDef, *world);
        SetUpViewClusters(viewDef, *world);
        MarkLeaves(*world);

        // On the call, not inside the function: RecursiveWorldNode recurses, and
        // a scope in its body would nest with itself and count the descent once
        // per level. LmChain nests underneath this one.
        {
            PS2_PROFILE_SCOPED_EVENT(prof_evt::BspWalk);
            RecursiveWorldNode(viewDef, *world, world->Brush().nodes, kAllFrustumPlanes);
        }
    }

    // One batch for both world passes below; each flushes before the next starts.
    auto trisStream = rs::Begin<rs::TriangleStream>(kBatchMaxVerts);
    const SurfaceDrawState state = WorldSurfaceDrawState(trisStream);

    // Diffuse first, then the lightmap over it - ref_gl's DrawTextureChains()
    // followed by R_BlendLightmaps(). Both passes draw the same triangles with
    // the same transform, so they share one draw state.
    {
        PS2_PROFILE_SCOPED_EVENT(prof_evt::TexChains);
        DrawTextureChains(state);
    }

    // Only profile world lightmaps here.
    {
        PS2_PROFILE_SCOPED_EVENT(prof_evt::LmChains);
        DrawLightmapChains(state);
    }

    // Last of the world, where ref_gl's R_DrawWorld puts it: the opaque pass
    // above has filled the depth buffer, so the sky only costs fill where it
    // is actually visible through it.
    {
        PS2_PROFILE_SCOPED_EVENT(prof_evt::Sky);
        sky::DrawSkyBox(viewDef, s_viewProjMatrix);
    }
}

// ------------------------------------------------------------------------------------------------
// Point lighting (world lightmap sampling for entity models)
// ------------------------------------------------------------------------------------------------

enum LightSampleResult : int { NoHit = -1, Hit = 0, HitColorSampled = 1 };

// Descends the BSP along the start->end segment looking for the first lit
// surface it crosses (ref_gl's RecursiveLightPoint): finds the node plane the
// segment straddles, recurses the near side, and on the way back samples the
// lightmap of the node surface containing the crossing point - each style's
// sample scaled by its current lightstyle. Returns -1 for no hit, 0 for a hit
// with no light data, 1 for a sampled hit ('outColor' and 'outLightSpot' set).
LightSampleResult RecursiveLightPoint(const mod::ModelInstance & world, const mod::ModelNode * node,
                                      const lightstyle_t * lightstyles, const vec3_t start, const vec3_t end,
                                      vec3_t outColor, vec3_t outLightSpot)
{
    if (node->contents != -1)
    {
        return NoHit; // Leaf: didn't hit anything on the way down.
    }

    // Which side(s) of this node's plane does the segment touch?
    const cplane_t * const plane = node->plane;
    const float front = DotProduct(start, plane->normal) - plane->dist;
    const float back  = DotProduct(end,   plane->normal) - plane->dist;
    const int   side  = (front < 0.0f);

    if ((back < 0.0f) == side)
    {
        // Whole segment on one side; no surface of this node can be crossed.
        return RecursiveLightPoint(world, node->children[side], lightstyles, start, end, outColor, outLightSpot);
    }

    // The segment crosses the plane at 'mid': trace the near half first.
    const float frac = front / (front - back);

    vec3_t mid;
    mid[0] = start[0] + (end[0] - start[0]) * frac;
    mid[1] = start[1] + (end[1] - start[1]) * frac;
    mid[2] = start[2] + (end[2] - start[2]) * frac;

    const auto r = RecursiveLightPoint(world, node->children[side], lightstyles, start, mid, outColor, outLightSpot);
    if (r >= Hit)
    {
        return r; // Hit something nearer.
    }

    VectorCopy(mid, outLightSpot);

    // Check the crossing point against this node's surfaces.
    const int numSurfaces = node->numSurfaces;
    const mod::ModelSurface * surf = world.Brush().surfaces + node->firstSurface;
    for (int i = 0; i < numSurfaces; ++i, ++surf)
    {
        if (HasFlag(surf->flags, mod::SurfaceFlags::DrawTurb | mod::SurfaceFlags::DrawSky))
        {
            continue; // No lightmaps on water/sky.
        }

        const mod::ModelTexInfo * tex = surf->texInfo;

        const int s = static_cast<int>(DotProduct(mid, tex->vecs[0]) + tex->vecs[0][3]);
        const int t = static_cast<int>(DotProduct(mid, tex->vecs[1]) + tex->vecs[1][3]);

        if (s < surf->textureMins[0] || t < surf->textureMins[1])
        {
            continue;
        }

        int ds = s - surf->textureMins[0];
        int dt = t - surf->textureMins[1];

        if (ds > surf->extents[0] || dt > surf->extents[1])
        {
            continue;
        }

        if (surf->samples == nullptr)
        {
            return Hit; // Hit, but the surface carries no light data.
        }

        // 16-texel lightmap granularity, one RGB triplet per luxel, one
        // whole map per active style.
        ds >>= 4;
        dt >>= 4;

        VectorClear(outColor);

        const u8 * lightmap = surf->samples;
        lightmap += 3 * (dt * ((surf->extents[0] >> 4) + 1) + ds);

        // Scaled by ps2_lightmap_modulate for the same reason the atlases are
        // (ref_gl applies gl_modulate in both places): an entity standing on a
        // surface should take the brightness that surface is drawn at, or
        // turning the knob up would light the world and leave everything in it
        // behind.
        const float modulate = s_lightmapModulate->value * (1.0f / 255.0f);

        for (int map = 0; map < mod::kMaxLightmaps && surf->styles[map] != 255; ++map)
        {
            const float * styleRGB = lightstyles[surf->styles[map]].rgb;

            outColor[0] += lightmap[0] * styleRGB[0] * modulate;
            outColor[1] += lightmap[1] * styleRGB[1] * modulate;
            outColor[2] += lightmap[2] * styleRGB[2] * modulate;

            lightmap += 3 * ((surf->extents[0] >> 4) + 1) * ((surf->extents[1] >> 4) + 1);
        }

        return HitColorSampled;
    }

    // Nothing on this node; carry on down the far half of the segment.
    return RecursiveLightPoint(world, node->children[!side], lightstyles, mid, end, outColor, outLightSpot);
}

// ------------------------------------------------------------------------------------------------
// Brush model entities (inline BSP submodels: doors, plats, trains, buttons)
// ------------------------------------------------------------------------------------------------

// A surface is drawn when the camera is on its front side by more than this,
// in world units (ref_gl's BACKFACE_EPSILON). Surfaces the camera is level
// with are edge-on and contribute nothing.
constexpr float kBackFaceEpsilon = 0.01f;

// An inline submodel's surfaces live in the world model's surface array but
// hang off the submodel's own BSP subtree, so the world walk never reaches
// them - they are drawn here instead, transformed by the entity that carries
// them. There is no PVS or texture chaining involved: the surface count is
// small and the transform is per-entity, so each one is gathered immediately
// and batched only across runs of the same texture.
void DrawBrushModelEntity(const refdef_t & viewDef, const entity_t & entity)
{
    PS2_PROFILE_SCOPED_EVENT(prof_evt::EntBrush);

    if (s_skipBrushModels->value != 0.0f)
    {
        return; // Debug: skip brush model entities.
    }

    const auto * model = reinterpret_cast<const mod::ModelInstance *>(entity.model);
    PS2_Assert(model != nullptr);

    if (model->Brush().numModelSurfaces == 0)
    {
        return; // Submodel with no faces of its own (a pure clip brush).
    }

    // Frustum cull. A rotated submodel has no axis-aligned box that survives
    // the rotation, so it falls back to the model's bounding sphere.
    const bool rotated = (entity.angles[0] != 0.0f ||
                          entity.angles[1] != 0.0f ||
                          entity.angles[2] != 0.0f);
    vec3_t mins, maxs;
    if (rotated)
    {
        for (int i = 0; i < 3; ++i)
        {
            mins[i] = entity.origin[i] - model->Brush().radius;
            maxs[i] = entity.origin[i] + model->Brush().radius;
        }
    }
    else
    {
        const float * const modelMins = &model->Brush().mins.x;
        const float * const modelMaxs = &model->Brush().maxs.x;
        for (int i = 0; i < 3; ++i)
        {
            mins[i] = entity.origin[i] + modelMins[i];
            maxs[i] = entity.origin[i] + modelMaxs[i];
        }
    }
    if (ShouldCullBBox(mins, maxs))
    {
        return;
    }

    PS2_PROFILE_ONLY(++s_drawStats.entities);

    // The per-surface side test runs in model space, so the camera goes there
    // rather than every surface plane coming out - one transform instead of N.
    vec3_t modelOrigin;
    VectorSubtract(viewDef.vieworg, entity.origin, modelOrigin);
    if (rotated)
    {
        vec3_t temp, forward, right, up;
        VectorCopy(modelOrigin, temp);
        math::AngleVectors(entity.angles, forward, right, up);

        modelOrigin[0] =  DotProduct(temp, forward);
        modelOrigin[1] = -DotProduct(temp, right);
        modelOrigin[2] =  DotProduct(temp, up);
    }

    const math::Mat4 mvp = MakeEntityMatrix(entity, /*flipPitchAngle=*/false) * s_viewProjMatrix;

    // Calculate dynamic lighting for bmodel. Mode 1 only, exactly as PushDLights:
    // marking here would put this submodel's surfaces back on the per-luxel
    // rebuild path, and they share atlases with the world, so one lit door would
    // re-dirty a whole 256x256 atlas and bring back the upload and GS drain the
    // VU1 path exists to remove.
    if (s_dynamicLightmaps->value == 1.0f)
    {
        const mod::ModelInstance * const world = mod::GetWorldModel();
        PS2_Assert(world != nullptr);

        const int numDlights = viewDef.num_dlights;
        const dlight_t * light = viewDef.dlights;

        const mod::ModelInstance::BrushData & modelBrush = model->Brush();
        for (int l = 0; l < numDlights; ++l, ++light)
        {
            MarkDLights(light, 1 << l, *world, modelBrush.nodes + modelBrush.firstNode);
        }
    }

    // ref_gl draws translucent brush models at a flat quarter alpha rather
    // than the entity's own (glColor4f(1,1,1,0.25) in R_DrawBrushModel).
    const bool translucent = (entity.flags & RF_TRANSLUCENT) != 0;
    auto trisStream = rs::Begin<rs::TriangleStream>(kBatchMaxVerts);
    SurfaceDrawState state = {
        .stream = &trisStream,
        .mvp    = &mvp,
        .rgba   = translucent ? vu1::PackColorRGBA(128, 128, 128, 0x80 / 4) : kFullBright,
        .flags  = translucent ? rs::DrawFlags::Blended : rs::DrawFlags::None,
        .vertexAlpha = false
    };

    // A translucent submodel draws every surface at the entity's alpha rather
    // than the one the loader baked in, so it rebuilds its vertices.
    state.bakedVertices = LightmapColorEnabled() && !translucent;

    const bool tinted = LightmapColorEnabled();

    // Consecutive surfaces usually share a texture, so the batch only breaks
    // when it actually changes.
    const tex::Texture * batchTexture = nullptr;

    // This entity's transform, parked for the deferred alpha pass on the first
    // translucent surface that needs it (most models have none at all).
    const math::Mat4 * alphaMvp = nullptr;

    const mod::ModelInstance::BrushData & brush = model->Brush();
    mod::ModelSurface * surf = brush.surfaces + brush.firstModelSurface;
    for (int i = 0; i < brush.numModelSurfaces; ++i, ++surf)
    {
        const cplane_t & plane = *surf->plane;
        const float dot = DotProduct(modelOrigin, plane.normal) - plane.dist;

        const bool planeBack = HasFlag(surf->flags, mod::SurfaceFlags::PlaneBack);
        if (!(( planeBack && dot < -kBackFaceEpsilon) ||
              (!planeBack && dot >  kBackFaceEpsilon)))
        {
            continue; // Facing away from the camera.
        }

        if (surf->texInfo->flags & (SURF_TRANS33 | SURF_TRANS66 | SURF_WARP))
        {
            // Deferred to the back-to-front alpha pass, along with this
            // entity's transform: unlike ref_gl's, that pass draws a moving
            // submodel's water/glass where the submodel actually is rather
            // than at the map's rest position. Parked on the first such
            // surface; every later one shares the slot.
            if (alphaMvp == nullptr)
            {
                alphaMvp = StoreAlphaEntityMatrix(mvp);
            }
            if (alphaMvp != nullptr)
            {
                PushAlphaSurface(*surf, *TextureAnimation(surf->texInfo, entity.frame), *alphaMvp);
            }
            continue;
        }

        // Rebuild the surface's luxels if its lighting moved and chain it for
        // this entity's lightmap pass below. Before the gather, not after: the
        // gather samples the chroma those luxels were just rebuilt into, and
        // would otherwise read a frame behind under a moving dynamic light.
        //
        // Skipped entirely for a translucent submodel: its surfaces are blended
        // into the scene at a flat quarter alpha, so modulating the framebuffer
        // afterwards would darken whatever shows through them as well.
        const bool lit = !translucent && (surf->lightmapTextureNum != mod::kNotLightmapped);
        if (lit)
        {
            lm::ChainSurface(*surf, viewDef, s_frameCount);
        }
        state.lightmapTint = lit && tinted;

        const tex::Texture * texture = TextureAnimation(surf->texInfo, entity.frame);
        if (texture != batchTexture)
        {
            batchTexture = texture;
            ApplyDrawState(state, *batchTexture); // flushes what the outgoing texture gathered
        }

        // Brush models have never been able to skip the EE clipper - the clip
        // volume is judged in world space and this is not the world's matrix -
        // so this is false unless the VU clipper is on, which does not care.

        PS2_PROFILE_ONLY(++s_drawStats.surfaces);

        for (const mod::ModelPoly * poly = surf->polys; poly != nullptr; poly = poly->next)
        {
            GatherPolyTriangles(*poly, state);
        }
    }

    rs::Submit(*state.stream);

    // Light the surfaces just drawn, in this entity's own space. The chains are
    // per-atlas and shared with the world pass, but that one has already drawn
    // and cleared them, so what is queued here is only this model's.
    if (!translucent)
    {
        DrawLightmapChains(state);
    }
}

// ------------------------------------------------------------------------------------------------
// Sprite entities (.sp2: explosions, flashes, the power-up glows)
// ------------------------------------------------------------------------------------------------

// A sprite is one camera-facing quad, sized and anchored by its frame: the
// frame's origin_x/origin_y say where in the image the entity's origin sits,
// so the quad hangs off the view's right/up vectors from there. No culling -
// it is two triangles, and the clipper rejects it if it is off screen anyway.
void DrawSpriteEntity(const entity_t & entity)
{
    if (s_skipSprites->value != 0.0f)
    {
        return; // Debug: skip sprite entities.
    }

    const auto * model = reinterpret_cast<const mod::ModelInstance *>(entity.model);
    PS2_Assert(model != nullptr && model->hunkBase != nullptr);

    // The sprite hunk holds the SP2 file image verbatim (see model_load.cpp).
    const auto * sprite = static_cast<const dsprite_t *>(model->hunkBase);
    if (sprite->numframes <= 0)
    {
        return;
    }

    // The engine cycles entity.frame freely and expects the sprite to wrap.
    const int frameNum = (entity.frame >= 0) ? (entity.frame % sprite->numframes) : 0;
    const dsprframe_t & frame = sprite->frames[frameNum];

    const tex::Texture * skin = model->Sprite().frames[frameNum];
    if (skin == nullptr)
    {
        skin = &tex::DebugTexture(); // Frame's .pcx failed to load.
    }
    if (!skin->IsLoaded())
    {
        return; // the frame's image is still loading in the background.
    }

    PS2_PROFILE_ONLY(++s_drawStats.entities);

    // Sprite images are rarely power-of-two (48x48, 144x144), and normalized
    // ST spans the power-of-two TEX0 extent, not the image.
    float stScaleS, stScaleT;
    tex::StScaleFor(*skin, &stScaleS, &stScaleT);

    // Clamped because the alpha is whatever the game code put on the entity;
    // on the GS 0x80 is 1.0 and anything above it reads as overbright.
    float alpha = (entity.flags & RF_TRANSLUCENT) ? entity.alpha : 1.0f;
    alpha = (alpha < 0.0f) ? 0.0f : ((alpha > 1.0f) ? 1.0f : alpha);

    auto trisStream = rs::Begin<rs::TriangleStream>(kBatchMaxVerts);
    const SurfaceDrawState state = {
        .stream = &trisStream,
        .mvp    = &s_viewProjMatrix, // The quad is built in world space already.
        .rgba   = vu1::PackColorRGBA(128, 128, 128, static_cast<u32>(alpha * 128.0f)),
        .flags  = (alpha < 1.0f) ? rs::DrawFlags::Blended : rs::DrawFlags::None,
        .vertexAlpha = false
    };

    // The four corners, in ref_gl's order: bottom-left, top-left, top-right,
    // bottom-right, with T running down the image the way the pixels are
    // stored. 'right' and 'up' are the camera's, which is what makes the quad
    // face it.
    const float leftOffset   = -static_cast<float>(frame.origin_x);
    const float rightOffset  =  static_cast<float>(frame.width - frame.origin_x);
    const float bottomOffset = -static_cast<float>(frame.origin_y);
    const float topOffset    =  static_cast<float>(frame.height - frame.origin_y);

    const struct { float along, up, s, t; } layout[4] = {
        { leftOffset,  bottomOffset, 0.0f, 1.0f },
        { leftOffset,  topOffset,    0.0f, 0.0f },
        { rightOffset, topOffset,    1.0f, 0.0f },
        { rightOffset, bottomOffset, 1.0f, 1.0f },
    };

    GatherCorner quad[4];
    for (int i = 0; i < 4; ++i)
    {
        quad[i].position = {
            entity.origin[0] + (s_rightVec[0] * layout[i].along) + (s_upVec[0] * layout[i].up),
            entity.origin[1] + (s_rightVec[1] * layout[i].along) + (s_upVec[1] * layout[i].up),
            entity.origin[2] + (s_rightVec[2] * layout[i].along) + (s_upVec[2] * layout[i].up)
        };
        quad[i].st = { layout[i].s * stScaleS, layout[i].t * stScaleT, 0.0f };
    }

    ApplyDrawState(state, *skin);

    GatherCorner triangle[3] = { quad[0], quad[1], quad[2] };
    GatherTriangle(triangle, state);

    triangle[0] = quad[0];
    triangle[1] = quad[2];
    triangle[2] = quad[3];
    GatherTriangle(triangle, state);

    rs::Submit(*state.stream);
}

// ------------------------------------------------------------------------------------------------
// Beam entities (RF_BEAM: the lightning/railgun cylinders)
// ------------------------------------------------------------------------------------------------

// A beam is a cylinder spanning entity.origin -> entity.oldorigin, built as a
// ring of segments around that axis. It has no model and no texture: the
// colour is a palette index in skinnum and the diameter is entity.frame
// (ref_gl's R_DrawBeam).
constexpr int kNumBeamSegs = 6;

void DrawBeamEntity(const entity_t & entity)
{
    vec3_t direction, normalizedDirection;
    VectorSubtract(entity.oldorigin, entity.origin, direction);
    VectorCopy(direction, normalizedDirection);

    if (VectorNormalize(normalizedDirection) == 0.0f)
    {
        return; // Zero length. Also how the client's ex_flash explosions - which
                // borrow RF_BEAM purely as a "don't draw me" marker, comment and
                // all - end up drawing nothing.
    }

    vec3_t perpVec;
    PerpendicularVector(perpVec, normalizedDirection);
    VectorScale(perpVec, static_cast<float>(entity.frame) / 2.0f, perpVec);

    PS2_PROFILE_ONLY(++s_drawStats.entities);

    const float alpha = (entity.alpha > 0.0f && entity.alpha <= 1.0f) ? entity.alpha : 1.0f;

    auto trisStream = rs::Begin<rs::TriangleStream>(kBatchMaxVerts);
    const SurfaceDrawState state = {
        .stream = &trisStream,
        .mvp    = &s_viewProjMatrix, // Built in world space.
        .rgba   = (gamma::Palette()[entity.skinnum & 0xFF] & 0x00FFFFFF) | (static_cast<u32>(alpha * 128.0f) << 24),
        .flags  = rs::DrawFlags::Blended | rs::DrawFlags::Untextured,
        .vertexAlpha = false
    };

    math::Vec3 startPoints[kNumBeamSegs];
    math::Vec3 endPoints[kNumBeamSegs];

    for (int i = 0; i < kNumBeamSegs; ++i)
    {
        vec3_t start;
        RotatePointAroundVector(start, normalizedDirection, perpVec,
                                (360.0f / kNumBeamSegs) * static_cast<float>(i));
        VectorAdd(start, entity.origin, start);

        startPoints[i] = { start[0], start[1], start[2] };
        endPoints[i]   = { start[0] + direction[0],
                           start[1] + direction[1],
                           start[2] + direction[2] };
    }

    // Untextured, but a batch still binds one.
    const tex::Texture & texture = tex::DebugTexture();
    ApplyDrawState(state, texture);

    const math::Vec3 zero = { 0.0f, 0.0f, 0.0f };

    // ref_gl walks the ring as one triangle strip of (start[i], end[i],
    // start[i+1], end[i+1]) groups; expanded to the triangle lists the VU
    // path takes, each group is the two triangles closing one wall quad.
    for (int i = 0; i < kNumBeamSegs; ++i)
    {
        const int next = (i + 1) % kNumBeamSegs;

        GatherCorner quad[4];
        quad[0].position = startPoints[i];
        quad[1].position = endPoints[i];
        quad[2].position = startPoints[next];
        quad[3].position = endPoints[next];
        for (GatherCorner & c : quad)
        {
            c.st = zero;
        }

        GatherCorner triangle[3] = { quad[0], quad[1], quad[2] };
        GatherTriangle(triangle, state);

        triangle[0] = quad[2];
        triangle[1] = quad[1];
        triangle[2] = quad[3];
        GatherTriangle(triangle, state);
    }

    rs::Submit(*state.stream);
}

// ------------------------------------------------------------------------------------------------
// Null models (placeholder for an entity whose model is missing)
// ------------------------------------------------------------------------------------------------

// ref_gl's R_DrawNullModel: a small octahedron lit by the world at the
// entity's position, so a model that failed to load is loudly visible instead
// of silently absent.
void DrawNullModelEntity(const refdef_t & viewDef, const entity_t & entity)
{
    vec3_t color = { 1.0f, 1.0f, 1.0f };
    if (!(entity.flags & RF_FULLBRIGHT))
    {
        vec3_t lightSpot = {};
        CalcPointLightColor(viewDef, entity.origin, color, lightSpot);
    }

    PS2_PROFILE_ONLY(++s_drawStats.entities);

    const auto channel = [](float c) -> u32
    {
        const float scaled = c * 128.0f; // 128 = the GS modulate identity.
        return (scaled >= 255.0f) ? 255u : ((scaled <= 0.0f) ? 0u : static_cast<u32>(scaled));
    };

    // Null models take the brush convention: ref_gl calls R_RotateForEntity
    // directly here, without the pitch flip the alias path wraps it in.
    const math::Mat4 mvp = MakeEntityMatrix(entity, /*flipPitchAngle=*/false) * s_viewProjMatrix;

    auto trisStream = rs::Begin<rs::TriangleStream>(kBatchMaxVerts);
    const SurfaceDrawState state = {
        .stream = &trisStream,
        .mvp    = &mvp,
        .rgba   = vu1::PackColorRGBA(channel(color[0]), channel(color[1]), channel(color[2]), 0x80),
        .flags  = rs::DrawFlags::None,
        .vertexAlpha = false
    };

    constexpr float kRadius = 16.0f;
    constexpr float kApex   = 16.0f;

    // The square ring in the entity's XY plane both fans close over.
    math::Vec3 ring[5];
    for (int i = 0; i <= 4; ++i)
    {
        const float angle = static_cast<float>(i) * math::kHalfPI;
        ring[i] = { kRadius * math::Cosf(angle), kRadius * math::Sinf(angle), 0.0f };
    }

    // The pink checkerboard doubles as the "this model is missing" signal;
    // ref_gl draws the octahedron untextured, in flat shadelight.
    const tex::Texture & texture = tex::DebugTexture();
    ApplyDrawState(state, texture);

    for (int half = 0; half < 2; ++half)
    {
        GatherCorner apex;
        apex.position = { 0.0f, 0.0f, (half == 0) ? -kApex : kApex };
        apex.st = { 0.5f, 0.5f, 0.0f };

        for (int i = 0; i < 4; ++i)
        {
            // The top half walks the ring backwards, so both cones wind the
            // same way seen from outside.
            const int a = (half == 0) ? i : (4 - i);
            const int b = (half == 0) ? (i + 1) : (3 - i);

            GatherCorner triangle[3];
            triangle[0] = apex;
            triangle[1].position = ring[a];
            triangle[1].st = { 0.0f, 1.0f, 0.0f };
            triangle[2].position = ring[b];
            triangle[2].st = { 1.0f, 1.0f, 0.0f };

            GatherTriangle(triangle, state);
        }
    }

    rs::Submit(*state.stream);
}

// ------------------------------------------------------------------------------------------------
// Particles
// ------------------------------------------------------------------------------------------------

// The client's particle list as camera-facing billboards, expanded entirely on
// VU1: the EE writes one quadword per particle - packed colour and world origin
// - and transforms nothing.
//
// Each particle is a sprite anchored at its origin and spanning the camera's
// (up + right), scaled. Because up and right are orthogonal to forward, every
// corner shares the anchor's depth, so the quad projects to an axis-aligned
// screen rectangle and draws as a single GS sprite (see particles.vusl). The
// distance blow-up that keeps far particles a pixel wide rides along in the
// microprogram.
//
// Two looks, r_particles: 1 is a soft round sprite, the particle image's
// coverage falling off to the edge of a quad blown up 1.5x as ref_gl's textured
// path does; 2 is ref_gl's classic look, the flat square its GL_POINTS path drew
// on the hardware of the day - the same sprite, untextured, so the whole
// rectangle takes the particle's colour.
//
// Blended, and DrawFlags::Blended masks depth writes, which is what keeps a
// cloud of them from z-fighting itself (ref_gl's glDepthMask(FALSE)).

// The quad's side, in world units, at each look. The round one is ref_gl's 1.5.
// The square is sized to GL_POINTS as ref_gl attenuated them (size 40 with
// a = c = 0.01: 40 / sqrt(0.01 + 0.01 d^2), about 400 / d pixels at 640 wide):
// a 1-unit side at depth d covers 320 / d pixels here, times the microprogram's
// 1 + 0.004 d blow-up, which is 4.5 against 4 at 100 units and 7.7 against 8 at
// 50. The round look's 1.5 would draw the square half again as big as ref_gl's.
constexpr float kRoundParticleSide  = 1.5f;
constexpr float kSquareParticleSide = 1.0f;

void RenderParticles(const refdef_t & viewDef)
{
    PS2_PROFILE_SCOPED_EVENT(prof_evt::Particles);

    const int numParticles = (viewDef.num_particles < MAX_PARTICLES) ? viewDef.num_particles : MAX_PARTICLES;
    if (numParticles <= 0 || s_skipParticles->value != 0.0f)
    {
        return;
    }

    const bool  classic = static_cast<int>(s_particles->value) == 2;
    const float side    = classic ? kSquareParticleSide : kRoundParticleSide;

    // The classic squares sample nothing, but a batch still binds a texture, and this one is
    // resident whenever the round look has drawn.
    const tex::Texture & texture = tex::ParticleTexture();
    const rs::DrawFlags  flags   = classic ? (rs::DrawFlags::Blended | rs::DrawFlags::Untextured)
                                           : rs::DrawFlags::Blended;

    // The billboard's diagonal: the camera basis scaled to the side, and the
    // only direction the microprogram needs, since the sprite is described by
    // its anchor corner and the opposite one.
    const math::Vec3 quadOffset = {
        (s_upVec[0] + s_rightVec[0]) * side,
        (s_upVec[1] + s_rightVec[1]) * side,
        (s_upVec[2] + s_rightVec[2]) * side,
    };

    // One qword per particle, gathered straight into the command buffer and referenced in place
    // by the DMA.
    auto * __restrict particles = rs::Begin<vu1::ParticleVertex *>(numParticles);

    // Through cursors of our own. 'particles' goes to rs::Submit by reference, so its address
    // escapes and gcc kept it in memory, reloading it - and the source array out of viewDef - on
    // every particle.
    vu1::ParticleVertex * __restrict out = particles;
    const particle_t * __restrict in = viewDef.particles;

    // Each in its palette colour as the palette shows it, through the brightness curve (gamma.h).
    const u32 * __restrict palette = gamma::Palette();

    for (int i = 0; i < numParticles; ++i, ++in, ++out)
    {
        const float alpha = (in->alpha < 0.0f) ? 0.0f : ((in->alpha > 1.0f) ? 1.0f : in->alpha);

        // Converted through int: alpha * 128 is at most 128, and a float to u32 conversion costs
        // a compare and a branch per particle for the half of the range it cannot reach.
        const u32 alphaByte = static_cast<u32>(static_cast<int>(alpha * 128.0f));
        const u32 color     = (palette[in->color & 0xFF] & 0x00FFFFFF) | (alphaByte << 24);

        // The billboard is one qword, so it goes out as one: colour, then the position's bits.
        StoreQword(out, color,
                   bits_to_u32(in->origin[0]),
                   bits_to_u32(in->origin[1]),
                   bits_to_u32(in->origin[2]));
    }

    rs::Submit(particles, s_viewProjMatrix, texture, quadOffset, flags);
}

// ------------------------------------------------------------------------------------------------
// Entity pass
// ------------------------------------------------------------------------------------------------

void RenderEntities(const refdef_t & viewDef, const bool isTranslucentPass)
{
    PS2_PROFILE_SCOPED_EVENT(prof_evt::Entities);

    if (s_skipEntities->value != 0.0f)
    {
        return; // Debug: skip all entity models.
    }

    const int numEntities = viewDef.num_entities;
    for (int e = 0; e < numEntities; ++e)
    {
        const entity_t & entity = viewDef.entities[e];

        // Translucents draw after every solid, so they blend over a finished
        // opaque scene rather than whatever happened to be drawn so far.
        const bool translucent = (entity.flags & RF_TRANSLUCENT) != 0;
        if (translucent != isTranslucentPass)
        {
            continue;
        }

        // Debug: Skip drawing the weapon model.
        if ((entity.flags & RF_WEAPONMODEL) && s_skipWeaponModel->value != 0.0f)
        {
            continue;
        }

        // RF_BEAM wins over whatever model the entity carries - the client
        // attaches one to its ex_flash explosions and still expects a beam
        // (a degenerate, invisible one) rather than that model.
        if (entity.flags & RF_BEAM)
        {
            DrawBeamEntity(entity);
            continue;
        }

        // entity_t::model is opaque outside the refresh module, hence the cast.
        const auto * model = reinterpret_cast<const mod::ModelInstance *>(entity.model);
        if (model == nullptr || s_forceNullModels->value != 0.0f)
        {
            DrawNullModelEntity(viewDef, entity);
            continue;
        }
        if (!model->IsLoaded())
        {
            continue; // still loading in the background (or failed): skipped, never a placeholder.
        }

        switch (model->type)
        {
        case mod::ModelType::AliasMD2:
            md2::DrawAliasMD2Entity(viewDef, entity, (entity.flags & RF_WEAPONMODEL)
                                                    ? s_weaponViewProjMatrix
                                                    : s_viewProjMatrix);
            break;

        case mod::ModelType::Brush:
            DrawBrushModelEntity(viewDef, entity);
            break;

        case mod::ModelType::Sprite:
            DrawSpriteEntity(entity);
            break;
        }
    }
}

} // namespace

// ------------------------------------------------------------------------------------------------
// Public API
// ------------------------------------------------------------------------------------------------

void Init()
{
    s_skipWorld         = Cvar_Get("ps2_skip_world",          "0",   0); // Debug: skips drawing all world geometry/walls.
    s_skipAlphaSurfaces = Cvar_Get("ps2_skip_alpha_surfaces", "0",   0); // Debug: skips drawing the translucent glass/water pass.
    s_skipBrushModels   = Cvar_Get("ps2_skip_brushmodels",    "0",   0); // Debug: skips drawing world brush models (props/doors/static objects).
    s_skipSprites       = Cvar_Get("ps2_skip_sprites",        "0",   0); // Debug: skips drawing sprites.
    s_skipEntities      = Cvar_Get("ps2_skip_entities",       "0",   0); // Debug: skips drawing entities.
    s_skipParticles     = Cvar_Get("ps2_skip_particles",      "0",   0); // Debug: skips drawing particles.
    s_particles         = Cvar_Get("r_particles",             "1",   CVAR_ARCHIVE); // 1 = soft round sprites, 2 = ref_gl's classic flat squares.
    s_forceNullModels   = Cvar_Get("ps2_force_null_models",   "0",   0); // Debug: draw every entity as the octahedron placeholder.
    s_skipWeaponModel   = Cvar_Get("ps2_skip_weapon_model",   "0",   0); // Debug: skips drawing the weapon model.
    s_dynamicLightmaps  = Cvar_Get("ps2_dynamic_lightmaps",   "2",   CVAR_ARCHIVE); // 0 = RenderDLights flare fallback, 1 = per-luxel lightmap rebuild, 2 = per-vertex point lights on VU1 (lightmaps stay static).
    s_dlightScale       = Cvar_Get("ps2_dlight_scale",        "0.1", CVAR_ARCHIVE); // Brightness of the VU1 point lights.
    s_lightmaps         = Cvar_Get("ps2_lightmaps",           "1",   0); // Debug: 0 drops the lightmap pass, leaving the world fullbright.
    s_lightmapOnly      = Cvar_Get("ps2_lightmap_only",       "0",   0); // Debug: 1 drops the diffuse textures, showing the lighting alone.
    s_lightmapColor     = Cvar_Get("ps2_lightmap_color",      "1",   CVAR_ARCHIVE); // Debug: 0 drops the per-vertex luxel chroma, leaving lighting monochrome.
    s_polyblend         = Cvar_Get("ps2_polyblend",           "1",   0); // ref_gl's gl_polyblend: the full screen damage/powerup/underwater tint.
    s_mipFilter         = Cvar_Get("ps2_mip_filter",   "bilinear",   CVAR_ARCHIVE); // nearest, bilinear or trilinear: walls and model skins.
    s_mipBias           = Cvar_Get("ps2_mip_bias",            "0",   CVAR_ARCHIVE); // Wall mip level bias, in levels; positive is blurrier.

    // Registered by the lightmap manager, which owns it; this resolves the same
    // object so the entity lighting can scale by it too.
    s_lightmapModulate = Cvar_Get("ps2_lightmap_modulate", "1", CVAR_ARCHIVE);

    // Already registered by the client; this just resolves the same object.
    s_lightLevel = Cvar_Get("r_lightlevel", "0", 0);

    sky::Init();
    md2::Init();
}

void BeginRegistration()
{
    PS2_PROFILE_ONLY(s_drawStats = {});

    // New map: forget the previous map's clusters so the first frame re-marks.
    s_viewCluster     = kInvalidCluster;
    s_viewCluster2    = kInvalidCluster;
    s_oldViewCluster  = kInvalidCluster;
    s_oldViewCluster2 = kInvalidCluster;
}

#if PS2_QUAKE_PROFILE
DrawStats & GetStats()
{
    return s_drawStats;
}
#endif // PS2_QUAKE_PROFILE

math::Mat4 MakeEntityMatrix(const entity_t & entity, const bool flipPitchAngle)
{
    const float pitch = flipPitchAngle ? entity.angles[PITCH] : -entity.angles[PITCH];

    // The translation never needs a matrix multiply of its own. Under the
    // row-vector convention, post-multiplying a pure rotation by a translation
    // leaves rows 0-2 untouched and makes row 3 the offset - so writing it in
    // costs three stores where the multiply cost 16 FMACs.
    const auto withOrigin = [&entity](math::Mat4 m) -> math::Mat4
    {
        m.m[3][0] = entity.origin[0];
        m.m[3][1] = entity.origin[1];
        m.m[3][2] = entity.origin[2];
        m.m[3][3] = 1.0f;
        return m;
    };

    // Most entities only yaw - monsters, items, gibs - and for those the pitch
    // and roll rotations are identity matrices being multiplied in for nothing.
    // Building the yaw rotation directly costs one sine/cosine pair against the
    // three the general path takes, and skips two 4x4 multiplies.
    if (entity.angles[PITCH] == 0.0f && entity.angles[ROLL] == 0.0f)
    {
        const float radians = math::DegToRad(entity.angles[YAW]);
        const float c = math::Cosf(radians);
        const float s = math::Sinf(radians);

        return withOrigin(math::Mat4 {{ {    c,    s, 0.0f, 0.0f },
                                        {   -s,    c, 0.0f, 0.0f },
                                        { 0.0f, 0.0f, 1.0f, 0.0f },
                                        { 0.0f, 0.0f, 0.0f, 1.0f } }});
    }

    return withOrigin(math::RotationX(math::DegToRad(-entity.angles[ROLL])) *
                      math::RotationY(math::DegToRad(pitch))                *
                      math::RotationZ(math::DegToRad(entity.angles[YAW])));
}

void CalcPointLightColor(const refdef_t & viewDef, const vec3_t point,
                         vec3_t outColor, vec3_t outLightSpot)
{
    const mod::ModelInstance * world = mod::GetWorldModel();

    if (world == nullptr || world->Brush().lightData == nullptr)
    {
        // No world or a map compiled without light data: fullbright.
        VectorSet(outColor, 1.0f, 1.0f, 1.0f);
        return;
    }

    // Trace straight down; 2048 units reaches the floor from anywhere sane.
    const vec3_t endPoint = { point[0], point[1], point[2] - 2048.0f };

    vec3_t sampled = {};
    const auto r = RecursiveLightPoint(*world, world->Brush().nodes, viewDef.lightstyles,
                                       point, endPoint, sampled, outLightSpot);
    if (r == NoHit)
    {
        VectorClear(outColor); // Left the world without hitting anything.
    }
    else
    {
        VectorCopy(sampled, outColor);
    }

    // Add the frame's dynamic lights, falling off linearly with distance.
    const dlight_t * dl = viewDef.dlights;
    const int numDlights = viewDef.num_dlights;
    for (int i = 0; i < numDlights; ++i, ++dl)
    {
        vec3_t dist;
        VectorSubtract(point, dl->origin, dist);

        // Out of range lights are the common case - a shot lights the room it
        // is in, not the entities elsewhere in the PVS - and they can be
        // rejected on the squared distance, before paying for the root.
        const float distSqr = DotProduct(dist, dist);
        if (distSqr >= (dl->intensity * dl->intensity))
        {
            continue; // Would contribute zero or less; the test below agrees.
        }

        const float add = (dl->intensity - math::Sqrtf(distSqr)) * (1.0f / 256.0f);
        if (add > 0.0f)
        {
            outColor[0] += add * dl->color[0];
            outColor[1] += add * dl->color[1];
            outColor[2] += add * dl->color[2];
        }
    }
}

bool FrustumCullsPoints(const math::Vec4 * points, int numPoints)
{
    // Each point's mask has one bit per side plane it is outside of; the AND
    // across all points is nonzero exactly when one plane excludes them all.
    // (Conservative: a box crossing a frustum corner passes and draws.)
    u32 aggregate = ~0u;
    for (int i = 0; i < numPoints; ++i)
    {
        // One transform yields all four signed plane distances at once; the
        // point's w must be 1 for the -dist row to land. Callers build these
        // corners with w = 1 already (see ShouldCullEntity).
        const math::Vec4 distances = math::Transform(points[i], s_frustumMatrix);

        u32 mask = 0;
        if (distances.x < 0.0f) { mask |= (1u << 0); }
        if (distances.y < 0.0f) { mask |= (1u << 1); }
        if (distances.z < 0.0f) { mask |= (1u << 2); }
        if (distances.w < 0.0f) { mask |= (1u << 3); }

        aggregate &= mask;
        if (aggregate == 0)
        {
            return false; // No plane excludes every point seen so far.
        }
    }
    return true;
}

SphereCull FrustumCullsSphere(const vec3_t center, const float radius)
{
    // The side planes all pass through the eye and carry unit normals (they are
    // rotations of the view basis - see SetUpFrustum), so the dot product minus
    // 'dist' is a true signed distance and comparing it against a radius is
    // exact rather than an approximation.
    bool allInside = true;

    for (const cplane_t & plane : s_frustum)
    {
        const float distance = DotProduct(center, plane.normal) - plane.dist;

        if (distance < -radius)
        {
            return SphereCull::Outside; // Wholly behind this plane.
        }
        if (distance < radius)
        {
            allInside = false; // Crosses it; some corner could be either side.
        }
    }

    return allInside ? SphereCull::Inside : SphereCull::Straddling;
}

void RenderFrame(const refdef_t & viewDef)
{
    PS2_PROFILE_SCOPED_EVENT(prof_evt::View);

    SetupFrame(viewDef);

    // ps2_gs_nofill: the 3D passes below draw into one pixel, for the GPU sampler. A no-op
    // otherwise, and compiled out with it.
    rs::LimitFill(true);

    // Opaque world surfaces and skybox, followed by opaque and translucent entities.
    RenderWorldModel(viewDef);

    // Hand the world to the GS now, rather than with the rest of the frame at EndFrame: it is the
    // bulk of the frame's GS work, and the GS would otherwise sit idle while the EE builds the
    // entities, particles, translucent surfaces and 2D, then the EE would wait while it drew. A
    // console showed that on the heaviest views (6,000+ triangles): EE and GS back to back, about
    // 18 ms, half of them missing an NTSC field. It doesn't wait: the previous frame was fenced at
    // BeginFrame, and the call is skipped if anything else is still in flight.
    rs::KickBuilt();

    RenderEntities(viewDef, /*isTranslucentPass=*/false);
    RenderEntities(viewDef, /*isTranslucentPass=*/true);

    // Simulated light sources with additive blending. Before the two passes
    // below, where ref_gl's R_RenderView puts R_RenderDlights: all three are
    // depth-write masked, so what the order decides is which of them get to
    // blend *over* a flare. Water and particles in front of one should dim it.
    RenderDLights(viewDef);

    // Particles next, as ref_gl does: they are blended and depth-write
    // masked, so they need the opaque scene already laid down behind them.
    RenderParticles(viewDef);

    // Then the translucent world and brush model surfaces the passes above
    // set aside, blended over the whole finished scene.
    RenderAlphaSurfaces();

    // Last, over the finished scene: ref_gl's R_Flash/R_PolyBlend.
    // (powerups/damange fullscreen blended polygon).
    RenderBlendedOverlay(viewDef);

    rs::LimitFill(false);

    // Nothing to draw: hands the light at the camera back to the game code.
    // Where ref_gl's R_RenderFrame calls R_SetLightLevel.
    SetLightLevel(viewDef);
}

} // namespace ps2::view
