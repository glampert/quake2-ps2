/* ================================================================================================
 * File: model.cpp
 * Brief: Quake 2 3D model format caching. Loading itself lives in model_load.cpp;
 *        this file owns the pool of loaded models, the name lookup, and the
 *        level registration lifecycle (mirrors the TextureCache in texture.cpp).
 *
 * This source code is released under the GNU GPL v2 license.
 * ================================================================================================ */

#include "ps2/hash_map.h"
#include "ps2/renderer/model.h"
#include "ps2/renderer/model_load.h"
#include "ps2/renderer/texture.h"
#include "ps2/small_pool.h"
#include "ps2/hash.h"
#include "ps2/common.h"
#include "ps2/fs/async_io.h"      // the background loader
#include "ps2/system/heap.h"
#include "ps2/debug/profile.h"    // ReadCycles
#include "ps2/renderer/profile.h" // FrameLogNoteReady

#include <cstdio>
#include <cstdlib>
#include <cstring>

extern "C" {
    #include "common/q_files.h" // IDBSPHEADER / IDALIASHEADER / IDSPRITEHEADER
}

namespace ps2::mod {
namespace {

// Extra debug printing for cache hits / evictions.
constexpr bool kVerboseModelCache = false;

ps2::heap::MemTag MemTagForType(const ModelType type)
{
    switch (type)
    {
    case ModelType::Brush    : return ps2::heap::MemTag::WorldMdl;
    case ModelType::Sprite   : return ps2::heap::MemTag::SpriteMdl;
    case ModelType::AliasMD2 : return ps2::heap::MemTag::AliasMdl;
    }
    return ps2::heap::MemTag::WorldMdl; // Unreachable; keeps GCC's -Wreturn-type happy.
}

// Owns the model pool and the name lookup. Internal singleton (s_cache);
// the module API at the bottom of the file is the public face.
class ModelCache final
{
public:
    void Init();

    void BeginRegistration(const char * mapName);
    void EndRegistration();
    bool ReleaseWorldModel(const char * fullName);

    const ModelInstance * Find(const char * name);
    const ModelInstance * WorldModel() { return m_worldModel; }
    bool IsRegistering() const { return m_registering; }
    void SetTouchOnly(const bool enable) { m_touchOnly = enable; }

    // Frees the models this cycle has not stamped. 'early' when run before the loads rather than
    // at EndRegistration (see mod::FreeUnregistered). Returns how many.
    int FreeUnregistered(bool early);

    // Background loads: see mod::PumpLoads. DrainLoads finishes every one, waiting for the loader.
    int  PumpLoads(u32 budgetCycles);
    void DrainLoads();

private:
    const ModelInstance * LoadModel(const char * name);
    void LoadWorldModel(const char * mapName);

    // A model file in flight for a Loading slot: read (or inflated) whole into a staging buffer,
    // converted into its hunk by FinishPending on the main thread.
    struct PendingLoad
    {
        bool          active;
        u16           slot;
        aio::Ticket   ticket;
        fs_location_t loc;
        u8 *          staging;
        u32           stagingBytes;
        int           length;
    };
    enum class AsyncStart { Missing, Queued, Declined };

    AsyncStart StartAsyncLoad(const char * name, ModelType type, const ModelInstance ** out);
    void FinishPending(PendingLoad & pending);

    static constexpr int kMaxPendingLoads = 16;

    // The largest file loaded in the background: the staging copy and the hunk are both live at
    // the finish, which for pak0's biggest MD2 would be 2 MB on top of the hunk; a model that
    // size is a level's, loaded under the plaque anyway.
    static constexpr int kMaxAsyncModelBytes = 768 * 1024;

    PendingLoad m_pending[kMaxPendingLoads];
    int         m_numPending = 0;

    const ModelInstance * FindInlineModel(const char * name);
    void SetUpInlineModels(ModelInstance & world, const SubModelTable & subModels);

    void ReferenceAllTextures(ModelInstance & mdl);
    void Unload(u16 slot);

    // A level references the world plus a few hundred entity/sprite models.
    // The protocol caps model configstrings at MAX_MODELS (256); the slack on
    // top covers view-weapon and per-client player models, which are resolved
    // by name outside that table. Fixed-size pool: running out is a Sys_Error
    // telling you to bump this.
    static constexpr u32 kMaxModels = 320;
    using ModelPool = SmallPool<ModelInstance, kMaxModels>;

    ModelPool m_modelPool;

    // Inline (*N) brush submodels of the current map. They alias the world
    // model's geometry and are set up on each world load, so they live outside
    // the pool and are never looked up by name. Bounds submodels per map, so it
    // mirrors cmodel.c's own cap rather than standing on its own.
    static constexpr u32 kMaxInlineModels = MAX_MAP_MODELS;
    ModelInstance m_inlineModels[kMaxInlineModels] = {};

    // Lookup: FNV-1a hash of the model path -> pool slot.
    HashMap<kMaxModels> m_lookup;

    // Level load/change cycle counter; models stamped with an older value are
    // the ones EndRegistration() frees.
    // Starts at 1, not 0, so a freshly zeroed ModelInstance (regSequence 0) never
    // looks like it was registered this cycle. Init() applies that, rather than a
    // default member initializer here: this cache is a file-level static, and one
    // non-zero word in it is enough to move the whole ~200 KB object out of .bss
    // and into .data, where the zeros cost ELF file size for nothing.
    u32 m_regSequence = 0;

    // Currently loaded world map (a pointer into m_modelPool).
    const ModelInstance * m_worldModel = nullptr;

    // Between BeginRegistration and EndRegistration.
    bool m_registering = false;

    // See mod::SetTouchOnly.
    bool m_touchOnly = false;

#if PS2_QUAKE_ASSERTS
    // What the early sweep dropped this cycle, by name hash, to report any of them loaded again
    // before EndRegistration - a name the touch pass missed. As in the texture cache.
    static constexpr int kMaxEarlyFrees = 256;
    u64 m_earlyFreedKeys[kMaxEarlyFrees] = {};
    int m_earlyFreedCount = 0;
    int m_reloadedCount   = 0;
#endif // PS2_QUAKE_ASSERTS
};

void ModelCache::Init()
{
    m_modelPool.Init(); // One-shot; asserts if called twice.
    m_regSequence = 1;  // See the member declaration for why it starts here.

    // Before any map loads, and early enough that it lands in a heap nothing has
    // fragmented yet - which is the whole point of reserving it.
    ReserveWorldArena();

    Com_Printf("Model cache initialised.\n");
}

const ModelInstance * ModelCache::Find(const char * const name)
{
    PS2_Assert(name != nullptr && *name != '\0');

    // Inline models come from the world's submodels, not the pool.
    if (name[0] == '*')
    {
        return FindInlineModel(name);
    }

    const u64 key  = HashStr64(name);
    const u16 slot = m_lookup.Find(key);

    if (slot != m_lookup.kInvalidValue)
    {
        ModelInstance & mdl = m_modelPool.Slot(slot);

        // 64-bit FNV-1a collisions are vanishingly rare, but verify the name.
        PS2_AssertMsg(std::strcmp(mdl.name, name) == 0, "Model lookup hash collision!");

        if (kVerboseModelCache)
        {
            Com_DPrintf("Model '%s' already in cache.\n", name);
        }

        mdl.regSequence = m_regSequence; // Still referenced this cycle.
        ReferenceAllTextures(mdl);       // Keep its textures alive too.
        return &mdl;
    }

    if (m_touchOnly)
    {
        return nullptr; // Stamping only; the registration proper loads it.
    }

#if PS2_QUAKE_ASSERTS
    for (int i = 0; i < m_earlyFreedCount; ++i)
    {
        if (m_earlyFreedKeys[i] == key)
        {
            Com_Printf("WARNING: model '%s' freed before load and then loaded again.\n", name);
            ++m_reloadedCount;
            break;
        }
    }
#endif // PS2_QUAKE_ASSERTS

    // A model first wanted while a level runs loads in the background: the file read alone was
    // 41 ms from the HDD and 91 from a USB stick, in the frame that asked (a pickup, a weapon
    // switch, a player joining). Its type comes from the extension here and is checked against
    // the file's ident when it lands. Level loads stay synchronous under the plaque.
    if (!m_registering && aio::Enabled())
    {
        const char * const extension = std::strrchr(name, '.');
        const bool md2 = (extension != nullptr && std::strcmp(extension, ".md2") == 0);
        const bool sp2 = (extension != nullptr && std::strcmp(extension, ".sp2") == 0);
        if (md2 || sp2)
        {
            const ModelInstance * pending = nullptr;
            switch (StartAsyncLoad(name, md2 ? ModelType::AliasMD2 : ModelType::Sprite, &pending))
            {
            case AsyncStart::Missing:  return nullptr; // the synchronous answer: CL_LoadClientinfo's fallbacks rely on it
            case AsyncStart::Queued:   return pending;
            case AsyncStart::Declined: break; // too big, or no slot, memory or ticket: synchronously, below
            }
        }
    }

    return LoadModel(name);
}

// ------------------------------------------------------------------------------------------------
// Background loads
// ------------------------------------------------------------------------------------------------

ModelCache::AsyncStart ModelCache::StartAsyncLoad(const char * const name, const ModelType type, const ModelInstance ** const out)
{
    PendingLoad * entry = nullptr;
    for (PendingLoad & p : m_pending)
    {
        if (!p.active)
        {
            entry = &p;
            break;
        }
    }
    if (entry == nullptr)
    {
        return AsyncStart::Declined;
    }

    fs_location_t loc;
    const int length = FS_LocateFile(name, &loc);
    if (length < 0)
    {
        return AsyncStart::Missing;
    }
    if (length == 0 || loc.fd < 0 || length > kMaxAsyncModelBytes)
    {
        FS_ReleaseLocation(&loc);
        return AsyncStart::Declined;
    }

    const u32 stagingBytes = aio::RoundUp64(static_cast<u32>(length));
    u8 * const staging = static_cast<u8 *>(ps2::heap::TryAllocAligned(ps2::heap::MemAlign(64), stagingBytes, ps2::heap::MemTag::Aio));
    if (staging == nullptr)
    {
        FS_ReleaseLocation(&loc);
        return AsyncStart::Declined;
    }

    aio::Request request;
    request.kind      = (loc.kind == FS_LOC_PKZ_DEFLATED) ? aio::Kind::InflateWhole : aio::Kind::Read;
    request.prio      = aio::Priority::Asset;
    request.fd        = loc.fd;
    request.offset    = loc.offset;
    request.bytes     = loc.bytes;
    request.dest      = staging;
    request.destBytes = stagingBytes;
    request.rawBytes  = loc.rawBytes;

    const aio::Ticket ticket = aio::Submit(request);
    if (!ticket.IsValid())
    {
        ps2::heap::Free(staging, stagingBytes, ps2::heap::MemTag::Aio);
        FS_ReleaseLocation(&loc);
        return AsyncStart::Declined;
    }

    const u16 slot = m_modelPool.Alloc();
    if (slot == ModelPool::kInvalidIndex) [[unlikely]]
    {
        Sys_Error("Out of model cache slots for '%s'! Bump ModelCache::kMaxModels (%u).", name, kMaxModels);
    }

    ModelInstance & mdl = m_modelPool.Slot(slot);
    std::snprintf(mdl.name, sizeof(mdl.name), "%s", name);
    mdl.type        = type;
    mdl.state       = LoadState::Loading;
    mdl.regSequence = m_regSequence;

    const bool inserted = m_lookup.Insert(HashStr64(name), slot);
    PS2_AssertMsg(inserted, "Duplicate model name!");

    entry->active       = true;
    entry->slot         = slot;
    entry->ticket       = ticket;
    entry->loc          = loc;
    entry->staging      = staging;
    entry->stagingBytes = stagingBytes;
    entry->length       = length;
    ++m_numPending;

    *out = &mdl;
    return AsyncStart::Queued;
}

void ModelCache::FinishPending(PendingLoad & pending)
{
    ModelInstance & mdl = m_modelPool.Slot(pending.slot);
    PS2_Assert(mdl.state == LoadState::Loading);

    const aio::State state  = aio::Poll(pending.ticket);
    const int        result = aio::Result(pending.ticket);

    bool ok = (state == aio::State::Done && result == pending.length);
    if (ok)
    {
        ok = (mdl.type == ModelType::Sprite) ? LoadSpriteModelFromMemory(mdl, pending.staging, pending.length)
                                             : LoadAliasMD2ModelFromMemory(mdl, pending.staging, pending.length);
    }

    if (ok) [[likely]]
    {
        mdl.state = LoadState::Ready;
    }
    else
    {
        // Never drawn from here on; the slot stays so repeated Finds don't retry. Whatever hunk
        // the conversion got as far as allocating goes.
        if (mdl.hunkBase != nullptr)
        {
            ps2::heap::Free(mdl.hunkBase, mdl.hunkSize, MemTagForType(mdl.type));
            mdl.hunkBase = nullptr;
            mdl.hunkSize = 0;
        }
        mdl.state = LoadState::Failed;
        Com_Printf("WARNING: model '%s': background load failed (%d); not drawn.\n", mdl.name, result);
    }

    aio::Release(pending.ticket);
    ps2::heap::Free(pending.staging, pending.stagingBytes, ps2::heap::MemTag::Aio);
    FS_ReleaseLocation(&pending.loc);
    debug::FrameLogNoteReady(mdl.name);

    pending.active  = false;
    pending.staging = nullptr;

    PS2_Assert(m_numPending > 0);
    --m_numPending;
}

int ModelCache::PumpLoads(const u32 budgetCycles)
{
    if (m_numPending == 0)
    {
        return 0;
    }

    const CpuCycles start = ReadCycles();
    int finished = 0;
    for (PendingLoad & p : m_pending)
    {
        if (!p.active)
        {
            continue;
        }
        const aio::State state = aio::Poll(p.ticket);
        if (state != aio::State::Done && state != aio::State::Failed)
        {
            continue;
        }
        FinishPending(p);
        ++finished;
        if (ReadCycles() - start > budgetCycles)
        {
            break;
        }
    }
    return finished;
}

void ModelCache::DrainLoads()
{
    for (PendingLoad & p : m_pending)
    {
        if (p.active)
        {
            aio::Wait(p.ticket);
            FinishPending(p);
        }
    }
}

// Opens the model file and reads its 4-byte format id, then rewinds so the file is
// positioned at the first byte again. The open handle is handed back rather than
// closed: every loader reads straight into its own destination, so re-opening for
// the real read would just cost a second directory lookup and pak seek.
//
// The caller owns the returned handle and must FS_FCloseFile it. On failure nothing
// is left open.
static bool PeekModelType(const char * const name, ModelType & outType,
                          FILE ** outFile, int * outFileLen)
{
    *outFile    = nullptr;
    *outFileLen = 0;

    FILE * file = nullptr;
    const int fileLen = FS_FOpenFile(name, &file);

    if (fileLen < static_cast<int>(sizeof(u32)) || file == nullptr)
    {
        if (file != nullptr) { FS_FCloseFile(file); }
        return false;
    }

    // Inside a pak the model does not start at offset zero, so remember where it
    // does before reading - that is the position to restore.
    const long base = std::ftell(file);

    u32 id = 0;
    FS_Read(&id, static_cast<int>(sizeof(id)), file);

    if (base < 0 || std::fseek(file, base, SEEK_SET) != 0) [[unlikely]]
    {
        Com_Printf("ERROR: ModelCache: Cannot rewind '%s' after reading its id!\n", name);
        FS_FCloseFile(file);
        return false;
    }

    switch (id)
    {
    case IDBSPHEADER    : outType = ModelType::Brush;    break;
    case IDSPRITEHEADER : outType = ModelType::Sprite;   break;
    case IDALIASHEADER  : outType = ModelType::AliasMD2; break;
    default :
        Com_Printf("ERROR: ModelCache: Unknown file id (0x%X) for '%s'!\n", id, name);
        FS_FCloseFile(file);
        return false;
    }

    *outFile    = file;
    *outFileLen = fileLen;
    return true;
}

const ModelInstance * ModelCache::LoadModel(const char * const name)
{
    ModelType type;
    FILE * file    = nullptr;
    int    fileLen = 0;

    // Opens the file and leaves it positioned at byte zero; every loader below
    // reads straight from it into its own hunk, so it stays open for the whole
    // load and is closed once here.
    if (!PeekModelType(name, type, &file, &fileLen)) [[unlikely]]
    {
        Com_DPrintf("WARNING: Unable to load model '%s'! Failed to open file.\n", name);
        return nullptr;
    }

    const u16 slot = m_modelPool.Alloc();
    if (slot == ModelPool::kInvalidIndex) [[unlikely]]
    {
        FS_FCloseFile(file);
        Sys_Error("Out of model cache slots for '%s'! Bump ModelCache::kMaxModels (%u).", name, kMaxModels);
    }

    ModelInstance & mdl = m_modelPool.Slot(slot);
    std::snprintf(mdl.name, sizeof(mdl.name), "%s", name);
    mdl.type        = type;
    mdl.regSequence = m_regSequence;

    bool ok = false;
    if (type == ModelType::Brush)
    {
        // Every brush model is carved out of the single reserved world arena, so
        // only one may be live at a time. LoadWorldModel guarantees that by
        // releasing the old world before asking for the new one; this is the check
        // that it stays true, because a second tenant would silently hand out the
        // same memory twice.
        PS2_AssertMsg(m_worldModel == nullptr,
                      "Loading a brush model while another still holds the world arena!");

        // Streams the file lump by lump - never holds the whole .bsp.
        SubModelTable subModels{};
        ok = LoadBrushModel(mdl, file, name, subModels);
        if (ok) { SetUpInlineModels(mdl, subModels); }
    }
    else
    {
        // Both read straight into their hunk. Neither format needs decoding on the
        // EE, so there is nothing for an intermediate buffer to do except double
        // the peak - which for the biggest MD2 in pak0 was 2 MB.
        ok = (type == ModelType::Sprite) ? LoadSpriteModel(mdl, file, fileLen)
                                         : LoadAliasMD2Model(mdl, file, fileLen);
    }

    FS_FCloseFile(file);

    if (!ok)
    {
        Unload(slot); // Frees any hunk and returns the slot to the pool.
        return nullptr;
    }

    const bool inserted = m_lookup.Insert(HashStr64(name), slot);
    PS2_AssertMsg(inserted, "Duplicate model name!");

    if (kVerboseModelCache)
    {
        Com_DPrintf("Loaded model '%s'.\n", name);
    }
    return &mdl;
}

const ModelInstance * ModelCache::FindInlineModel(const char * const name)
{
    const int idx = std::atoi(name + 1);
    if (idx < 1 || idx >= static_cast<int>(kMaxInlineModels) ||
        m_worldModel == nullptr || idx >= m_worldModel->Brush().numSubModels) [[unlikely]]
    {
        Com_Printf("ERROR: ModelCache: Bad inline model number (%i) or null world model.\n", idx);
        return nullptr;
    }
    return &m_inlineModels[idx];
}

// Builds the inline (*N) submodels from the map's dmodel_t table.
//
// Reads the BSP lump directly rather than a converted copy: this runs once, on
// the line after the load returns, and the table lives in the loader's scratch
// (see SubModelTable). The conversion is the one ref_gl does - spread the bounds
// by a unit, then take the sphere that covers them.
void ModelCache::SetUpInlineModels(ModelInstance & world, const SubModelTable & subModels)
{
    ModelInstance::BrushData & worldBrush = world.Brush();
    const auto * const sm = static_cast<const dmodel_t *>(subModels.models);
    PS2_Assert(sm != nullptr || subModels.count == 0);

    if (worldBrush.numSubModels > static_cast<int>(kMaxInlineModels)) [[unlikely]]
    {
        Sys_Error("Map '%s' has too many submodels (%i)! Bump ModelCache::kMaxInlineModels (%u).",
                  world.name, worldBrush.numSubModels, kMaxInlineModels);
    }

    for (int i = 0; i < worldBrush.numSubModels; ++i)
    {
        ModelInstance & inl = m_inlineModels[i];

        // Spread the bounds by a unit, matching ref_gl.
        const Vec3 mins = { sm[i].mins[0] - 1.0f, sm[i].mins[1] - 1.0f, sm[i].mins[2] - 1.0f };
        const Vec3 maxs = { sm[i].maxs[0] + 1.0f, sm[i].maxs[1] + 1.0f, sm[i].maxs[2] + 1.0f };

        // Alias the world's geometry, then override the per-submodel bounds and
        // surface/node range. Inline models never own the hunk (the world does),
        // so clear it to avoid a double free.
        inl = world;
        inl.hunkBase = nullptr;
        inl.hunkSize = 0;

        ModelInstance::BrushData & inlBrush = inl.Brush();
        inlBrush.isInline = true;

        inlBrush.firstModelSurface = ToU16(sm[i].firstface);
        inlBrush.numModelSurfaces  = ToU16(sm[i].numfaces);
        inlBrush.firstNode         = ToS16(sm[i].headnode);
        inlBrush.mins              = mins;
        inlBrush.maxs              = maxs;
        inlBrush.radius            = RadiusFromBounds(mins, maxs);

        // Quake 2's on-disk dmodel_t carries no leaf count, and inline models
        // never walk the leaf array; only the world's LoadLeafs count matters.
        inlBrush.numLeafs = 0;

        if (inlBrush.firstNode >= worldBrush.numNodes) [[unlikely]]
        {
            Sys_Error("Inline model %i of '%s' has a bad first node!", i, world.name);
        }

        // Submodel 0 is the world itself; fold its ranges back into the world.
        // numLeafs stays untouched: the world keeps the full count from
        // LoadLeafs, or MarkLeaves would have no leafs to stamp visible.
        if (i == 0)
        {
            worldBrush.firstModelSurface = ToU16(sm[i].firstface);
            worldBrush.numModelSurfaces  = ToU16(sm[i].numfaces);
            worldBrush.firstNode         = ToS16(sm[i].headnode);
            worldBrush.mins              = mins;
            worldBrush.maxs              = maxs;
            worldBrush.radius            = RadiusFromBounds(mins, maxs);
        }
    }
}

// Re-stamps every texture a cached model uses as referenced in the current
// registration cycle, so tex::EndRegistration keeps them.
//
// A touch, never a Find: every type resolved its textures once at load and holds
// the pointers, so there is no name to look up and no reason to. The pointers
// cannot go stale either - this runs from ModelCache::Find on the cache hit, so a
// model that survives a cycle has necessarily stamped its textures before the
// texture sweep, and one that does not survive is freed itself.
void ModelCache::ReferenceAllTextures(ModelInstance & mdl)
{
    switch (mdl.type)
    {
    case ModelType::Brush:
        {
            const ModelInstance::BrushData & brush = mdl.Brush();
            for (int i = 0; i < brush.numTexInfos; ++i)
            {
                if (brush.texInfos[i].texture != nullptr)
                {
                    tex::TouchTexture(*brush.texInfos[i].texture);
                }
            }
            break;
        }

    case ModelType::Sprite:
        {
            const ModelInstance::SpriteData & sprite = mdl.Sprite();
            for (int i = 0; i < mdl.numFrames; ++i)
            {
                if (sprite.frames[i] != nullptr)
                {
                    tex::TouchTexture(*sprite.frames[i]);
                }
            }
            break;
        }

    case ModelType::AliasMD2:
        {
            const ModelInstance::AliasData & alias = mdl.Alias();
            for (int i = 0; i < alias.numSkins; ++i)
            {
                if (alias.skins[i] != nullptr)
                {
                    tex::TouchTexture(*alias.skins[i]);
                }
            }
            break;
        }
    }
}

void ModelCache::Unload(u16 slot)
{
    ModelInstance & mdl = m_modelPool.Slot(slot);
    PS2_AssertMsg(mdl.state != LoadState::Loading, "Unloading a model the background loader still owns!");

    // Brush models are carved out of the permanently reserved world arena, so their
    // hunk is not the allocator's to take back - dropping the slot is the whole of
    // the release. Everything else owns its hunk. (Inline submodels alias the world's
    // and leave hunkBase null, so they fall through both branches.)
    if (IsWorldArenaBlock(mdl.hunkBase))
    {
        PS2_Assert(mdl.type == ModelType::Brush);
    }
    else if (mdl.hunkBase != nullptr)
    {
        ps2::heap::Free(mdl.hunkBase, mdl.hunkSize, MemTagForType(mdl.type));
    }

    m_modelPool.Free(slot); // Zeroes the slot.
}

void ModelCache::BeginRegistration(const char * const mapName)
{
    PS2_Assert(mapName != nullptr && *mapName != '\0');

    // Nothing of the loader's may be in flight while this cycle's sweeps free slots.
    DrainLoads();

    // Bump first, so everything found or loaded this cycle is stamped current
    // and survives EndRegistration().
    ++m_regSequence;
    m_registering = true;
    if (SV_LocalCoopEnabled())
    {
        // Ref has released the old world and completed the last GS frame.
        // All older map models are now cold; free them before the world
        // creates new texture allocations. Preserve the texture cache
        // policy for persistent HUD/menu pics and built-ins. The solo path
        // deliberately retains the modern warm-cache optimization.
        FreeUnregistered(/*early=*/false);
        tex::FreeUnregistered();
    }
    LoadWorldModel(mapName);
}

// Frees the resident world, unless it is already 'fullName' - a null or empty
// name releases whatever is loaded. Splitting this out of LoadWorldModel lets the
// server call it before it builds the next map's collision model: the old world
// hunk is the single largest allocation in the game (7.1 MB on 'power2' map) and
// it was otherwise held for the whole of server init, which is exactly when the next
// map's BSP needs the room.
//
// Returns whether it actually freed anything. Callers need that: the lightmap
// atlases have the same lifetime as the world model and are reachable only
// through ModelSurface::lightmapTextureNum, so they may be released exactly when
// the surfaces indexing them are - never on the keep-it path below.
bool ModelCache::ReleaseWorldModel(const char * const fullName)
{
    if (m_worldModel == nullptr)
    {
        return false;
    }
    if (fullName != nullptr && std::strcmp(m_worldModel->name, fullName) == 0)
    {
        // Same map (a restart or savegame load). Keeping it means Find() will hit
        // the cache in LoadWorldModel, which means no reload - and so no
        // lm::BeginBuildingLightmaps() to rebuild atlases either.
        return false;
    }

    if (kVerboseModelCache)
    {
        Com_DPrintf("Unloading current map '%s'...\n", m_worldModel->name);
    }

    const u64 key  = HashStr64(m_worldModel->name);
    const u16 slot = m_lookup.Find(key);
    if (slot != m_lookup.kInvalidValue)
    {
        Unload(slot);
        m_lookup.Remove(key);
    }
    m_worldModel = nullptr;
    return true;
}

void ModelCache::LoadWorldModel(const char * const mapName)
{
    char fullName[MAX_QPATH];
    std::snprintf(fullName, sizeof(fullName), "maps/%s.bsp", mapName);

    // Free the old map up front if we are switching to a different one. This
    // guarantees the world's inline models are rebuilt against fresh geometry.
    // Normally a no-op by now: the server released it before it loaded the new
    // map's collision data (see ps2::ReleaseWorldModel).
    ReleaseWorldModel(fullName);

    const ModelInstance * const world = Find(fullName);
    if (world == nullptr) [[unlikely]]
    {
        Sys_Error("ModelCache: Unable to load level map '%s'!", fullName);
    }
    m_worldModel = world;
}

int ModelCache::FreeUnregistered(const bool early)
{
    // Free the models this cycle no longer references.
    const int freedCount = static_cast<int>(m_lookup.RemoveIf([this, early](u64 key, u16 slot) {
        ModelInstance & mdl = m_modelPool.Slot(slot);
        if (mdl.regSequence == m_regSequence)
        {
            return false;
        }

#if PS2_QUAKE_ASSERTS
        if (early && m_earlyFreedCount < kMaxEarlyFrees)
        {
            m_earlyFreedKeys[m_earlyFreedCount++] = key;
        }
#else // PS2_QUAKE_ASSERTS
        (void)key;
        (void)early;
#endif // PS2_QUAKE_ASSERTS

        if (kVerboseModelCache)
        {
            Com_DPrintf("Freeing unused model '%s'\n", mdl.name);
        }

        if (&mdl == m_worldModel)
        {
            m_worldModel = nullptr;
        }

        Unload(slot);
        return true;
    }));

    if (freedCount > 0)
    {
        Com_DPrintf("Model cache: freed %d unused models%s.\n", freedCount, early ? " before load" : "");
    }
    return freedCount;
}

void ModelCache::EndRegistration()
{
    PS2_AssertMsg(!m_touchOnly, "Registration ended with touch-only mode still on!");
    m_registering = false;

    FreeUnregistered(/*early=*/false);

#if PS2_QUAKE_ASSERTS
    if (m_reloadedCount > 0)
    {
        Com_Printf("WARNING: %d model(s) freed before load were loaded again.\n", m_reloadedCount);
    }
    m_earlyFreedCount = 0;
    m_reloadedCount   = 0;
#endif // PS2_QUAKE_ASSERTS
}

static ModelCache s_cache;

} // namespace

// ------------------------------------------------------------------------------------------------
// Public API
// ------------------------------------------------------------------------------------------------

void Init()
{
    s_cache.Init();
}

void BeginRegistration(const char * mapName)
{
    s_cache.BeginRegistration(mapName);
}

void EndRegistration()
{
    s_cache.EndRegistration();
}

bool IsRegistering()
{
    return s_cache.IsRegistering();
}

void SetTouchOnly(const bool enable)
{
    s_cache.SetTouchOnly(enable);
}

void FreeUnregistered()
{
    s_cache.FreeUnregistered(/*early=*/true);
}

bool ReleaseWorldModel(const char * fullName)
{
    return s_cache.ReleaseWorldModel(fullName);
}

const ModelInstance * Find(const char * name)
{
    return s_cache.Find(name);
}

void PumpLoads(const u32 budgetCycles)
{
    s_cache.PumpLoads(budgetCycles);
}

const ModelInstance * GetWorldModel()
{
    return s_cache.WorldModel();
}

} // namespace ps2::mod
