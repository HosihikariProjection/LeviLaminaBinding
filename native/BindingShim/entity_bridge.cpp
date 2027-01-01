// Entity and explosion bridge for the LeviLamina surface.
//
// Hooks Actor::$remove(), both Level explosion overloads (the nine-argument explode(BlockSource&,
// ...) and explode(Explosion&), each through its MCAPI symbol and its virtual slot),
// Mob::knockback, Actor::teleportTo, CampfireBlockActor::_finishCooking, PistonBlockActor::tick
// and LeavesBlock::randomTick with prelinked symbol targets resolved through LeviLamina's
// SymbolView. Hands the single owner callback an event record with a borrowed actor pointer and
// borrowed string views. EntityRemove is observation-only; EntityExplode/BlockExplode cancel by
// returning false without calling the original explosion. Nesting between the MCAPI and virtual
// entry points of the same explosion is suppressed by a thread-local depth guard. Knockback
// cancel restores the position delta captured before the original; teleport cancel skips the
// original and teleport rewrites feed the callback's target position to it; cook cancel skips
// _finishCooking; piston cancel writes the same sentinel states Endstone uses into mNewState;
// leaves decay is decided before the original runs so a cancel keeps both the block and its
// drops. Detach closes the admission gate, restores all ten prologues and waits (bounded) for
// in-flight callbacks to drain before clearing the callback slot.

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>

#include "mc/deps/core/string/HashedString.h"
#include "mc/deps/nbt/ByteTag.h"
#include "mc/deps/nbt/CompoundTag.h"
#include "mc/deps/nbt/CompoundTagVariant.h"
#include "mc/deps/nbt/Int64Tag.h"
#include "mc/deps/nbt/IntTag.h"
#include "mc/deps/nbt/ShortTag.h"
#include "mc/deps/nbt/StringTag.h"
#include "mc/entity/utilities/KnockbackParameters.h"
#include "mc/legacy/ActorUniqueID.h"
#include "mc/world/actor/Actor.h"
#include "mc/world/actor/ActorDefinitionIdentifier.h"
#include "mc/world/item/ItemInstance.h"
#include "mc/world/item/ItemStackBase.h"
#include "mc/world/item/crafting/Recipes.h"
#include "mc/world/level/BlockPos.h"
#include "mc/world/level/BlockSource.h"
#include "mc/world/level/Explosion.h"
#include "mc/world/level/Level.h"
#include "mc/world/level/block/Block.h"
#include "mc/world/level/block/VanillaStates.h"
#include "mc/world/level/block/actor/CampfireBlockActor.h"
#include "mc/world/level/block/actor/PistonBlockActor.h"
#include "mc/world/level/block/actor/PistonState.h"
#include "mc/world/level/block/states/BlockStateVariant.h"
#include "mc/world/level/dimension/Dimension.h"
#include "mc/world/level/block/block_events/BlockRandomTickEvent.h"
#include "mc/world/redstone/circuit/CircuitSceneGraph.h"
#include "mc/world/redstone/circuit/CircuitSystem.h"
#include "mc/world/redstone/circuit/components/BaseCircuitComponent.h"

#include "entity_bridge.h"
#include "inline_hook.h"

using hosihikari::abi::clearLastError;
using hosihikari::abi::lastError;
using hosihikari::abi::setLastError;

namespace {

// Prelinked MCAPI symbols. The linker turns the declarations into import thunks;
// prepare_installation follows the jmp to the real body.
extern "C" void hs_actor_remove_symbol(void* self) __asm__("?$remove@Actor@@QEAAXXZ");

extern "C" bool hs_level_explode_symbol(
    void*             self,
    ::BlockSource&    region,
    ::Actor*          source,
    ::Vec3 const&     pos,
    float             explosionRadius,
    bool              fire,
    bool              breaksBlocks,
    float             maxResistance,
    bool              allowUnderwater
) __asm__("?$explode@Level@@QEAA_NAEAVBlockSource@@PEAVActor@@AEBVVec3@@M_N3M3@Z");

constexpr char hs_removeSymbol[]  = "?$remove@Actor@@QEAAXXZ";
constexpr char hs_explodeSymbol[] = "?$explode@Level@@QEAA_NAEAVBlockSource@@PEAVActor@@AEBVVec3@@M_N3M3@Z";
constexpr char hs_explodeVirtualSymbol[] = "?explode@Level@@UEAA_NAEAVBlockSource@@PEAVActor@@AEBVVec3@@M_N3M3@Z";
constexpr char hs_explodeExplosionSymbol[] = "?$explode@Level@@QEAA_NAEAVExplosion@@@Z";
constexpr char hs_explodeExplosionVirtualSymbol[] = "?explode@Level@@UEAA_NAEAVExplosion@@@Z";
constexpr char hs_uniqueIdSymbol[] = "?getOrCreateUniqueID@Actor@@QEBAAEBUActorUniqueID@@XZ";
constexpr char hs_sourceDimensionSymbol[] = "?$getDimensionId@BlockSource@@QEBA?AUDimensionType@@XZ";
constexpr char hs_knockbackSymbol[] = "?knockback@Mob@@UEAAXPEAVActor@@MMMAEBUKnockbackParameters@@@Z";
constexpr char hs_knockbackAliasSymbol[] = "?$knockback@Mob@@QEAAXPEAVActor@@MMMAEBUKnockbackParameters@@@Z";
constexpr char hs_teleportSymbol[] = "?teleportTo@Actor@@UEAAXAEBVVec3@@_NHH1@Z";
constexpr char hs_teleportAliasSymbol[] = "?$teleportTo@Actor@@QEAAXAEBVVec3@@_NHH1@Z";
constexpr char hs_finishCookingSymbol[] = "?_finishCooking@CampfireBlockActor@@QEAAXAEAVBlockSource@@H@Z";
constexpr char hs_pistonTickSymbol[] = "?tick@PistonBlockActor@@UEAAXAEAVBlockSource@@@Z";
constexpr char hs_leavesRandomTickSymbol[] = "?randomTick@LeavesBlock@@QEBAXAEAVBlockRandomTickEvent@BlockEvents@@@Z";

// LeviLamina's symbol database resolves MCAPI symbols that are delay-imported by the carrier
// shim. Resolve targets before hooking so the patch lands on the real body, not a delay thunk.
extern "C" void* hs_ll_symbol_resolve(void const* symbolView, bool disableErrorOutput)
    __asm__("?resolve@SymbolView@memory@ll@@QEBAPEAX_N@Z");

struct HsSymbolView {
    char const* data;
    std::size_t size;
};

void* hs_resolve(char const* symbol, void* fallback) noexcept
{
    HsSymbolView view{symbol, std::strlen(symbol)};
    if (void* resolved = hs_ll_symbol_resolve(&view, false)) {
        return resolved;
    }
    return fallback;
}

using RemoveFn = void (*)(void*);
using ExplodeFn = bool (*)(
    void*,
    ::BlockSource&,
    ::Actor*,
    ::Vec3 const&,
    float,
    bool,
    bool,
    float,
    bool
);
// These MCAPI symbols live on the carrier's delay-imported bedrock_runtime.dll surface, whose DLL
// is absent from the server root. delay_load.cpp fills the delay-import IAT at load time; entity
// bridge hooks still resolve their targets through SymbolView so they never depend on that patch.
using UniqueIdFn = ::ActorUniqueID const& (*)(void const*);
using SourceDimensionFn = void (*)(void const*, std::int32_t*);
using ExplodeExplosionFn = bool (*)(void*, ::Explosion&);
using KnockbackFn = void (*)(void*, ::Actor*, float, float, float, ::KnockbackParameters const&);
using TeleportFn = void (*)(void*, ::Vec3 const&, bool, int, int, bool);
using FinishCookingFn = void (*)(void*, ::BlockSource&, int);
using PistonTickFn = void (*)(void*, ::BlockSource&);
using LeavesRandomTickFn = void (*)(void const*, ::BlockEvents::BlockRandomTickEvent&);

constexpr int hs_hookCount = 10;

std::mutex                  g_stateMutex;
std::condition_variable     g_stateCv;
HosihikariLeviLaminaEntityCallback g_callback = nullptr;
void*                       g_userData = nullptr;
bool                        g_accepting = false;
std::atomic<std::uint32_t>  g_inflight{0};
RemoveFn                    g_removeOriginal = nullptr;
ExplodeFn                   g_explodeOriginal = nullptr;
ExplodeFn                   g_explodeVirtualOriginal = nullptr;
ExplodeExplosionFn          g_explodeExplosionOriginal = nullptr;
ExplodeExplosionFn          g_explodeExplosionVirtualOriginal = nullptr;
thread_local int            g_explodeDepth = 0;
UniqueIdFn                  g_uniqueId = nullptr;
SourceDimensionFn           g_sourceDimension = nullptr;
KnockbackFn                 g_knockbackOriginal = nullptr;
TeleportFn                  g_teleportOriginal = nullptr;
FinishCookingFn             g_finishCookingOriginal = nullptr;
PistonTickFn                g_pistonTickOriginal = nullptr;
LeavesRandomTickFn          g_leavesRandomTickOriginal = nullptr;

hosihikari::inline_hook::installation g_installations[hs_hookCount]{};
bool                                  g_patched = false;

struct hs_ticket {
    HosihikariLeviLaminaEntityCallback callback = nullptr;
    void*                              user_data = nullptr;
    bool                               admitted = false;

    hs_ticket() noexcept
    {
        std::lock_guard lock{g_stateMutex};
        if (!g_accepting) {
            return;
        }
        callback  = g_callback;
        user_data = g_userData;
        admitted  = callback != nullptr;
        if (admitted) {
            g_inflight.fetch_add(1, std::memory_order_acq_rel);
        }
    }

    ~hs_ticket()
    {
        if (!admitted) {
            return;
        }
        if (g_inflight.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            std::lock_guard lock{g_stateMutex};
            g_stateCv.notify_all();
        }
    }

    hs_ticket(hs_ticket const&)            = delete;
    hs_ticket& operator=(hs_ticket const&) = delete;

    explicit operator bool() const noexcept { return admitted; }
};

HosihikariStringView hs_view(std::string const& text)
{
    return HosihikariStringView{text.data(), text.size()};
}

HosihikariStringView hs_emptyView()
{
    return HosihikariStringView{nullptr, 0};
}

char const hs_emptyStates[] = "{}";

std::string hs_dimensionName(int id)
{
    switch (id) {
    case 0:
        return "Overworld";
    case 1:
        return "Nether";
    case 2:
        return "TheEnd";
    default:
        return std::to_string(id);
    }
}

std::string hs_worldNameFromDimension(::DimensionType dimension)
{
    return hs_dimensionName(static_cast<int>(dimension));
}

std::string hs_actorTypeName(::Actor const& actor)
{
    try {
        auto const& name = actor.getTypeName();
        return std::string{name};
    } catch (...) {
        return {};
    }
}

std::int64_t hs_actorUniqueId(::Actor const& actor)
{
    try {
        if (g_uniqueId != nullptr) {
            return g_uniqueId(&actor).rawID;
        }
        return 0;
    } catch (...) {
        return 0;
    }
}

void hs_actorBlockPos(::Actor const& actor, std::int32_t& x, std::int32_t& y, std::int32_t& z)
{
    try {
        auto const& pos = actor.getPosition();
        x = static_cast<std::int32_t>(std::floor(pos.x));
        y = static_cast<std::int32_t>(std::floor(pos.y));
        z = static_cast<std::int32_t>(std::floor(pos.z));
    } catch (...) {
        x = 0;
        y = 0;
        z = 0;
    }
}

std::string hs_jsonEscape(std::string_view input)
{
    std::string out;
    out.reserve(input.size() + 2);
    for (char const ch : input) {
        auto const c = static_cast<unsigned char>(ch);
        switch (c) {
        case '"':
            out += "\\\"";
            break;
        case '\\':
            out += "\\\\";
            break;
        case '\b':
            out += "\\b";
            break;
        case '\f':
            out += "\\f";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        default:
            if (c < 0x20) {
                char buffer[7];
                std::snprintf(buffer, sizeof(buffer), "\\u%04x", static_cast<unsigned>(c));
                out += buffer;
            } else {
                out += static_cast<char>(c);
            }
            break;
        }
    }
    return out;
}

std::string hs_statesJson(::CompoundTag const& states)
{
    std::string out = "{";
    bool        first = true;
    for (auto const& entry : states.mTags) {
        if (!first) {
            out += ',';
        }
        first = false;
        out += '"';
        out += hs_jsonEscape(entry.first);
        out += "\":";
        ::Tag const& tag = entry.second.get();
        switch (tag.getId()) {
        case ::Tag::Type::Byte:
            out += static_cast<::ByteTag const&>(tag).data != 0 ? "true" : "false";
            break;
        case ::Tag::Type::Short:
            out += std::to_string(static_cast<int>(static_cast<::ShortTag const&>(tag).data));
            break;
        case ::Tag::Type::Int:
            out += std::to_string(static_cast<::IntTag const&>(tag).data);
            break;
        case ::Tag::Type::Int64:
            out += std::to_string(static_cast<long long>(static_cast<::Int64Tag const&>(tag).data));
            break;
        case ::Tag::Type::String: {
            std::string const& text = static_cast<::StringTag const&>(tag);
            out += '"';
            out += hs_jsonEscape(text);
            out += '"';
            break;
        }
        default:
            out += "null";
            break;
        }
    }
    out += '}';
    return out;
}

void hs_readBlockInfo(::Block const& block, std::string& type, std::string& statesJson)
{
    type.clear();
    statesJson = hs_emptyStates;
    try {
        auto const& tags    = block.mSerializationId->mTags;
        auto const  nameIt  = tags.find(std::string{"name"});
        if (nameIt != tags.end() && nameIt->second.hold(::Tag::Type::String)) {
            auto const& name = static_cast<::StringTag const&>(nameIt->second.get());
            type.assign(name.data(), name.size());
        }
        auto const statesIt = tags.find(std::string{"states"});
        if (statesIt != tags.end() && statesIt->second.hold(::Tag::Type::Compound)) {
            statesJson = hs_statesJson(statesIt->second.get<::CompoundTag>());
        }
    } catch (...) {
    }
}

std::int32_t hs_sourceDimension(::BlockSource const& region)
{
    std::int32_t value = 0;
    try {
        if (g_sourceDimension != nullptr) {
            g_sourceDimension(&region, &value);
        }
    } catch (...) {
        value = 0;
    }
    return value;
}

void hs_invoke(
    HosihikariLeviLaminaEntityCallback callback,
    void*                              user_data,
    HosihikariLeviLaminaEntityEvent&   event
) noexcept
{
    try {
        callback(user_data, &event);
    } catch (...) {
    }
}

void hs_initEvent(
    HosihikariLeviLaminaEntityEvent& event,
    std::int32_t                     kind,
    std::uint32_t                    version,
    std::size_t                      size
)
{
    event              = {};
    event.size         = static_cast<std::uint32_t>(size);
    event.version      = version;
    event.kind         = kind;
    event.cancel       = 0;
    event.reserved     = 0;
    event.direction    = -1;
    event.block_type   = hs_emptyView();
    event.block_states = hs_emptyView();
}

std::string hs_regionWorldName(::BlockSource& region)
{
    try {
        return hs_worldNameFromDimension(static_cast<::DimensionType>(hs_sourceDimension(region)));
    } catch (...) {
        return {};
    }
}

void hs_itemInfo(::ItemStackBase const& item, std::string& type, std::int32_t& amount)
{
    type.clear();
    amount = 0;
    try {
        std::string name = item.getTypeName();
        if (name.empty() || name == "minecraft:air") {
            return;
        }
        type   = name;
        amount = static_cast<std::int32_t>(item.mCount);
    } catch (...) {
        type.clear();
        amount = 0;
    }
}

int hs_mapFacing(int raw)
{
    switch (raw) {
    case 0:
        return 0;
    case 1:
        return 1;
    case 2:
        return 3;
    case 3:
        return 2;
    case 4:
        return 5;
    case 5:
        return 4;
    default:
        return -1;
    }
}

int hs_oppositeFacing(int face)
{
    switch (face) {
    case 0:
        return 1;
    case 1:
        return 0;
    case 2:
        return 3;
    case 3:
        return 2;
    case 4:
        return 5;
    case 5:
        return 4;
    default:
        return -1;
    }
}

int hs_pistonCircuitStrength(::BlockSource& region, ::BlockPos const& pos)
{
    try {
        auto& dim = region.getDimension();
        if (!dim.mCircuitSystem) {
            return -1;
        }
        auto& graph = dim.mCircuitSystem->mSceneGraph.get();
        auto  it    = graph.mAllComponents.find(pos);
        if (it != graph.mAllComponents.end() && it->second) {
            return it->second->getStrength();
        }
    } catch (...) {
    }
    return -1;
}

bool hs_isRedstoneTick(::BlockSource& region)
{
    try {
        auto& dim = region.getDimension();
        return dim.mCircuitSystemTickRate >= dim.CIRCUIT_TICK_RATE;
    } catch (...) {
        return false;
    }
}

void hs_removeDetour(void* self) noexcept
{
    auto const original = g_removeOriginal;
    if (original == nullptr) {
        return;
    }
    try {
        if (self != nullptr) {
            auto const& actor = *static_cast<::Actor const*>(self);
            if (!actor.isPlayer()) {
                std::string world      = hs_worldNameFromDimension(actor.getDimensionId());
                std::string entityType = hs_actorTypeName(actor);
                std::int32_t x = 0;
                std::int32_t y = 0;
                std::int32_t z = 0;
                hs_actorBlockPos(actor, x, y, z);
                std::int64_t const entityId = hs_actorUniqueId(actor);

                HosihikariLeviLaminaEntityEvent event{};
                event.size        = hs_entity_event_size_v1;
                event.version     = hs_entity_event_version_v1;
                event.kind        = hs_levilamina_entity_remove;
                event.cancel      = 0;
                event.actor       = self;
                event.x           = x;
                event.y           = y;
                event.z           = z;
                event.reserved    = 0;
                event.entity_id   = entityId;
                event.world       = hs_view(world);
                event.entity_type = hs_view(entityType);
                event.block_type  = hs_emptyView();
                event.block_states = hs_emptyView();

                hs_ticket ticket;
                if (ticket) {
                    hs_invoke(ticket.callback, ticket.user_data, event);
                }
            }
        }
    } catch (...) {
    }
    try {
        original(self);
    } catch (...) {
    }
}

bool hs_explodeImpl(
    ExplodeFn         original,
    void*             self,
    ::BlockSource&    region,
    ::Actor*          source,
    ::Vec3 const&     pos,
    float             explosionRadius,
    bool              fire,
    bool              breaksBlocks,
    float             maxResistance,
    bool              allowUnderwater
) noexcept
{
    if (original == nullptr) {
        return false;
    }
    bool const nested = g_explodeDepth > 0;
    bool       cancelled = false;
    try {
        if (!nested) {
            std::string const world = [&]() -> std::string {
                try {
                    return hs_worldNameFromDimension(static_cast<::DimensionType>(hs_sourceDimension(region)));
                } catch (...) {
                    return {};
                }
            }();
            std::int32_t const x = static_cast<std::int32_t>(std::floor(pos.x));
            std::int32_t const y = static_cast<std::int32_t>(std::floor(pos.y));
            std::int32_t const z = static_cast<std::int32_t>(std::floor(pos.z));

            HosihikariLeviLaminaEntityEvent event{};
            event.size       = hs_entity_event_size_v1;
            event.version    = hs_entity_event_version_v1;
            event.cancel     = 0;
            event.x          = x;
            event.y          = y;
            event.z          = z;
            event.reserved   = 0;
            event.block_type = hs_emptyView();
            event.block_states = hs_emptyView();
            event.world      = hs_view(world);

            std::string entityType;
            std::string blockType;
            std::string blockStates;
            if (source != nullptr) {
                entityType        = hs_actorTypeName(*source);
                event.kind        = hs_levilamina_entity_explode;
                event.actor       = source;
                event.entity_id   = hs_actorUniqueId(*source);
                event.entity_type = hs_view(entityType);
            } else {
                try {
                    ::BlockPos at{};
                    at.x = x;
                    at.y = y;
                    at.z = z;
                    auto const& block = region.getBlock(at);
                    hs_readBlockInfo(block, blockType, blockStates);
                } catch (...) {
                    blockType.clear();
                    blockStates = hs_emptyStates;
                }
                event.kind         = hs_levilamina_block_explode;
                event.actor        = nullptr;
                event.entity_id    = 0;
                event.entity_type  = hs_emptyView();
                event.block_type   = hs_view(blockType);
                event.block_states = hs_view(blockStates);
            }

            hs_ticket ticket;
            if (ticket) {
                hs_invoke(ticket.callback, ticket.user_data, event);
                cancelled = event.cancel != 0;
            }
        }
    } catch (...) {
    }
    if (cancelled) {
        return false;
    }
    ++g_explodeDepth;
    bool result = false;
    try {
        result = original(
            self,
            region,
            source,
            pos,
            explosionRadius,
            fire,
            breaksBlocks,
            maxResistance,
            allowUnderwater
        );
    } catch (...) {
        result = false;
    }
    --g_explodeDepth;
    return result;
}

bool hs_explodeDetour(
    void*             self,
    ::BlockSource&    region,
    ::Actor*          source,
    ::Vec3 const&     pos,
    float             explosionRadius,
    bool              fire,
    bool              breaksBlocks,
    float             maxResistance,
    bool              allowUnderwater
) noexcept
{
    return hs_explodeImpl(
        g_explodeOriginal,
        self,
        region,
        source,
        pos,
        explosionRadius,
        fire,
        breaksBlocks,
        maxResistance,
        allowUnderwater
    );
}

bool hs_explodeVirtualDetour(
    void*             self,
    ::BlockSource&    region,
    ::Actor*          source,
    ::Vec3 const&     pos,
    float             explosionRadius,
    bool              fire,
    bool              breaksBlocks,
    float             maxResistance,
    bool              allowUnderwater
) noexcept
{
    return hs_explodeImpl(
        g_explodeVirtualOriginal,
        self,
        region,
        source,
        pos,
        explosionRadius,
        fire,
        breaksBlocks,
        maxResistance,
        allowUnderwater
    );
}

bool hs_explodeExplosionImpl(
    ExplodeExplosionFn original,
    void*              self,
    ::Explosion&       explosion
) noexcept
{
    if (original == nullptr) {
        return false;
    }
    bool const nested = g_explodeDepth > 0;
    bool       cancelled = false;
    try {
        if (!nested) {
            ::BlockSource& region = explosion.mRegion;
            auto const&    pos    = static_cast<::Vec3 const&>(explosion.mPos);
            std::string const world = [&]() -> std::string {
                try {
                    return hs_worldNameFromDimension(static_cast<::DimensionType>(hs_sourceDimension(region)));
                } catch (...) {
                    return {};
                }
            }();
            std::int32_t const x = static_cast<std::int32_t>(std::floor(pos.x));
            std::int32_t const y = static_cast<std::int32_t>(std::floor(pos.y));
            std::int32_t const z = static_cast<std::int32_t>(std::floor(pos.z));

            ::Actor* source = nullptr;
            try {
                if (self != nullptr) {
                    source = static_cast<::Level*>(self)->fetchEntity(explosion.mSourceID, false);
                }
            } catch (...) {
                source = nullptr;
            }

            HosihikariLeviLaminaEntityEvent event{};
            event.size       = hs_entity_event_size_v1;
            event.version    = hs_entity_event_version_v1;
            event.cancel     = 0;
            event.x          = x;
            event.y          = y;
            event.z          = z;
            event.reserved   = 0;
            event.block_type = hs_emptyView();
            event.block_states = hs_emptyView();
            event.world      = hs_view(world);

            std::string entityType;
            std::string blockType;
            std::string blockStates;
            if (source != nullptr) {
                entityType        = hs_actorTypeName(*source);
                event.kind        = hs_levilamina_entity_explode;
                event.actor       = source;
                event.entity_id   = hs_actorUniqueId(*source);
                event.entity_type = hs_view(entityType);
            } else {
                try {
                    ::BlockPos at{};
                    at.x = x;
                    at.y = y;
                    at.z = z;
                    auto const& block = region.getBlock(at);
                    hs_readBlockInfo(block, blockType, blockStates);
                } catch (...) {
                    blockType.clear();
                    blockStates = hs_emptyStates;
                }
                event.kind         = hs_levilamina_block_explode;
                event.actor        = nullptr;
                event.entity_id    = 0;
                event.entity_type  = hs_emptyView();
                event.block_type   = hs_view(blockType);
                event.block_states = hs_view(blockStates);
            }

            hs_ticket ticket;
            if (ticket) {
                hs_invoke(ticket.callback, ticket.user_data, event);
                cancelled = event.cancel != 0;
            }
        }
    } catch (...) {
    }
    if (cancelled) {
        return false;
    }
    ++g_explodeDepth;
    bool result = false;
    try {
        result = original(self, explosion);
    } catch (...) {
        result = false;
    }
    --g_explodeDepth;
    return result;
}

bool hs_explodeExplosionDetour(void* self, ::Explosion& explosion) noexcept
{
    return hs_explodeExplosionImpl(g_explodeExplosionOriginal, self, explosion);
}

bool hs_explodeExplosionVirtualDetour(void* self, ::Explosion& explosion) noexcept
{
    return hs_explodeExplosionImpl(g_explodeExplosionVirtualOriginal, self, explosion);
}

void hs_knockbackDetour(
    void*                         self,
    ::Actor*                      source,
    float                         damage,
    float                         xd,
    float                         zd,
    ::KnockbackParameters const&  parameters
) noexcept
{
    auto const original = g_knockbackOriginal;
    if (original == nullptr) {
        return;
    }
    bool called = false;
    try {
        hs_ticket ticket;
        if (self == nullptr || !ticket) {
            original(self, source, damage, xd, zd, parameters);
            return;
        }
        auto const&       actor  = *static_cast<::Actor const*>(self);
        ::Vec3 const      before = actor.getPosDelta();
        original(self, source, damage, xd, zd, parameters);
        called = true;
        ::Vec3 const after = actor.getPosDelta();

        HosihikariLeviLaminaEntityEvent event{};
        hs_initEvent(
            event,
            hs_levilamina_entity_knockback,
            hs_entity_event_version_v2,
            hs_entity_event_size_v2
        );
        std::string world      = hs_worldNameFromDimension(actor.getDimensionId());
        std::string entityType = hs_actorTypeName(actor);
        std::int32_t x = 0;
        std::int32_t y = 0;
        std::int32_t z = 0;
        hs_actorBlockPos(actor, x, y, z);
        event.actor       = self;
        event.x           = x;
        event.y           = y;
        event.z           = z;
        event.entity_id   = hs_actorUniqueId(actor);
        event.world       = hs_view(world);
        event.entity_type = hs_view(entityType);

        std::string sourceType;
        if (source != nullptr) {
            sourceType            = hs_actorTypeName(*source);
            event.source_entity_id = hs_actorUniqueId(*source);
        }
        event.source_entity_type = hs_view(sourceType);
        event.knockback_x        = after.x - before.x;
        event.knockback_y        = after.y - before.y;
        event.knockback_z        = after.z - before.z;

        hs_invoke(ticket.callback, ticket.user_data, event);
        if (event.cancel != 0) {
            const_cast<::Vec3&>(actor.getPosDelta()) = before;
        }
        return;
    } catch (...) {
    }
    if (!called) {
        try {
            original(self, source, damage, xd, zd, parameters);
        } catch (...) {
        }
    }
}

void hs_teleportDetour(
    void*            self,
    ::Vec3 const&    pos,
    bool             shouldStopRiding,
    int              cause,
    int              sourceEntityType,
    bool             keepVelocity
) noexcept
{
    auto const original = g_teleportOriginal;
    if (original == nullptr) {
        return;
    }
    bool called = false;
    try {
        if (self != nullptr) {
            auto const& actor = *static_cast<::Actor const*>(self);
            if (!actor.isPlayer()) {
                hs_ticket ticket;
                if (ticket) {
                    HosihikariLeviLaminaEntityEvent event{};
                    hs_initEvent(
                        event,
                        hs_levilamina_entity_teleport,
                        hs_entity_event_version_v2,
                        hs_entity_event_size_v2
                    );
                    std::string world      = hs_worldNameFromDimension(actor.getDimensionId());
                    std::string entityType = hs_actorTypeName(actor);
                    auto const& position   = actor.getPosition();
                    auto const& rotation   = actor.getRotation();
                    std::int32_t x = 0;
                    std::int32_t y = 0;
                    std::int32_t z = 0;
                    hs_actorBlockPos(actor, x, y, z);
                    event.actor       = self;
                    event.x           = x;
                    event.y           = y;
                    event.z           = z;
                    event.entity_id   = hs_actorUniqueId(actor);
                    event.world       = hs_view(world);
                    event.entity_type = hs_view(entityType);
                    event.from_x      = position.x;
                    event.from_y      = position.y;
                    event.from_z      = position.z;
                    event.from_yaw    = rotation.y;
                    event.from_pitch  = rotation.x;
                    event.to_x        = pos.x;
                    event.to_y        = pos.y;
                    event.to_z        = pos.z;
                    event.to_yaw      = rotation.y;
                    event.to_pitch    = rotation.x;
                    hs_invoke(ticket.callback, ticket.user_data, event);
                    if (event.cancel != 0) {
                        return;
                    }
                    ::Vec3 const target{event.to_x, event.to_y, event.to_z};
                    called = true;
                    original(self, target, shouldStopRiding, cause, sourceEntityType, keepVelocity);
                    return;
                }
            }
        }
    } catch (...) {
    }
    if (!called) {
        try {
            original(self, pos, shouldStopRiding, cause, sourceEntityType, keepVelocity);
        } catch (...) {
        }
    }
}

void hs_finishCookingDetour(void* self, ::BlockSource& region, int slot) noexcept
{
    auto const original = g_finishCookingOriginal;
    if (original == nullptr) {
        return;
    }
    try {
        if (self != nullptr) {
            auto&         campfire = *static_cast<::CampfireBlockActor*>(self);
            hs_ticket     ticket;
            if (ticket) {
                HosihikariLeviLaminaEntityEvent event{};
                hs_initEvent(
                    event,
                    hs_levilamina_block_cook,
                    hs_entity_event_version_v3,
                    hs_entity_event_size_v3
                );
                auto const& at    = campfire.getPosition();
                std::string world = hs_regionWorldName(region);
                std::string blockType;
                std::string blockStates = hs_emptyStates;
                try {
                    auto const& block = region.getBlock(at);
                    hs_readBlockInfo(block, blockType, blockStates);
                } catch (...) {
                    blockType.clear();
                    blockStates = hs_emptyStates;
                }
                std::string  sourceType;
                std::string  resultType;
                std::int32_t sourceAmount = 0;
                std::int32_t resultAmount = 0;
                if (slot >= 0 && slot < 4) {
                    auto const& item = campfire.mCookingItem[slot];
                    hs_itemInfo(item, sourceType, sourceAmount);
                    try {
                        ::HashedString const tag{
                            blockType == "minecraft:soul_campfire" ? "soul_campfire" : "campfire"
                        };
                        ::ItemInstance result =
                            region.getLevel().getRecipes().getFurnaceRecipeResult(item, tag);
                        hs_itemInfo(result, resultType, resultAmount);
                    } catch (...) {
                        resultType.clear();
                        resultAmount = 0;
                    }
                }
                event.x               = at.x;
                event.y               = at.y;
                event.z               = at.z;
                event.world           = hs_view(world);
                event.block_type      = hs_view(blockType);
                event.block_states    = hs_view(blockStates);
                event.source_item_type = hs_view(sourceType);
                event.result_item_type = hs_view(resultType);
                event.source_amount   = sourceAmount;
                event.result_amount   = resultAmount;
                hs_invoke(ticket.callback, ticket.user_data, event);
                if (event.cancel != 0) {
                    return;
                }
            }
        }
    } catch (...) {
    }
    try {
        original(self, region, slot);
    } catch (...) {
    }
}

// SymbolView resolves PistonBlockActor::tick to the IVanillaTickBlockActorComponent adjustor
// thunk, so the hook receives the component subobject pointer rather than the block actor.
std::ptrdiff_t hs_pistonTickComponentOffset() noexcept
{
    alignas(::PistonBlockActor) static unsigned char storage[sizeof(::PistonBlockActor)]{};
    auto const* complete  = reinterpret_cast<::PistonBlockActor const*>(storage);
    auto const* component = static_cast<::IVanillaTickBlockActorComponent const*>(complete);
    return reinterpret_cast<char const*>(component) - reinterpret_cast<char const*>(complete);
}

::PistonBlockActor* hs_pistonFromSelf(void* self, ::BlockSource& region)
{
    auto const delta = hs_pistonTickComponentOffset();
    auto*      raw   = static_cast<::PistonBlockActor*>(self);
    auto*      adj   = reinterpret_cast<::PistonBlockActor*>(static_cast<char*>(self) - delta);
    auto valid = [&](::PistonBlockActor* candidate) {
        try {
            auto const& at = candidate->getPosition();
            if (at.y < -512 || at.y > 4096 || std::abs(at.x) > 30000000
                || std::abs(at.z) > 30000000) {
                return false;
            }
            return region.getBlock(at).getTypeName().find("piston") != std::string::npos;
        } catch (...) {
            return false;
        }
    };
    if (delta != 0) {
        if (valid(raw)) {
            return raw;
        }
        if (valid(adj)) {
            return adj;
        }
    }
    return raw;
}

void hs_pistonTickDetour(void* self, ::BlockSource& region) noexcept
{
    auto const original = g_pistonTickOriginal;
    if (original == nullptr) {
        return;
    }
    try {
        if (self != nullptr) {
            auto* pistonPtr = hs_pistonFromSelf(self, region);
            auto& piston    = *pistonPtr;
            bool  extending = false;
            bool  retracting = false;
            try {
                if (hs_isRedstoneTick(region)) {
                    auto const& at       = piston.getPosition();
                    int const   strength = hs_pistonCircuitStrength(region, at);
                    if (strength != -1) {
                        auto const state    = piston.mState;
                        auto const newState = piston.mNewState;
                        if (strength <= 0) {
                            if (state == ::PistonState::Expanded && newState == ::PistonState::Expanded) {
                                retracting = true;
                            } else if (state == ::PistonState::Retracted && static_cast<int>(newState) == 4) {
                                piston.mNewState = ::PistonState::Retracted;
                            }
                        } else {
                            if (state == ::PistonState::Retracted && newState == ::PistonState::Retracted) {
                                extending = true;
                            } else if (state == ::PistonState::Expanded && static_cast<int>(newState) == 5) {
                                piston.mNewState = ::PistonState::Expanded;
                            }
                        }
                    }
                }
            } catch (...) {
            }
            if (extending || retracting) {
                hs_ticket ticket;
                if (ticket) {
                    auto const& at = piston.getPosition();
                    std::string blockType;
                    std::string blockStates = hs_emptyStates;
                    int         direction   = -1;
                    try {
                        auto const&        block = region.getBlock(at);
                        hs_readBlockInfo(block, blockType, blockStates);
                        if (auto facing = block.getState<int>(::VanillaStates::FacingDirection()); facing) {
                            direction = hs_mapFacing(*facing);
                        }
                    } catch (...) {
                    }
                    if (retracting) {
                        direction = hs_oppositeFacing(direction);
                    }
                    HosihikariLeviLaminaEntityEvent event{};
                    hs_initEvent(
                        event,
                        extending ? hs_levilamina_block_piston_extend
                                  : hs_levilamina_block_piston_retract,
                        hs_entity_event_version_v3,
                        hs_entity_event_size_v3
                    );
                    std::string world = hs_regionWorldName(region);
                    event.x            = at.x;
                    event.y            = at.y;
                    event.z            = at.z;
                    event.world        = hs_view(world);
                    event.block_type   = hs_view(blockType);
                    event.block_states = hs_view(blockStates);
                    event.direction    = direction;
                    hs_invoke(ticket.callback, ticket.user_data, event);
                    if (event.cancel != 0) {
                        piston.mNewState = static_cast<::PistonState>(extending ? 4 : 5);
                    }
                }
            }
        }
    } catch (...) {
    }
    try {
        original(self, region);
    } catch (...) {
    }
}

int hs_blockDecayClass(::Block const& block)
{
    try {
        std::string const& name = block.getTypeName();
        if (name.find("_leaves") != std::string::npos) {
            return -2;
        }
        if (name.ends_with("_log") || name.ends_with("_wood")) {
            return 0;
        }
    } catch (...) {
    }
    return -1;
}

bool hs_shouldLeavesDecay(::BlockSource& region, ::BlockPos const& pos)
{
    auto const& block      = region.getBlock(pos);
    bool        updateBit  = block.getState<bool>(::VanillaStates::UpdateBit()).value_or(false);
    bool        persistent = block.getState<bool>(::VanillaStates::PersistentBit()).value_or(false);
    if (!(updateBit && !persistent)) {
        return false;
    }
    constexpr int r  = 4;
    constexpr int r2 = r + 1;
    constexpr int W  = r2 * 2 + 1;
    constexpr int WW = W * W;
    constexpr int WO = W / 2;

    std::int8_t check[W * W * W]{};
    ::AABB const aabb{
        ::Vec3{
            static_cast<float>(pos.x - r2),
            static_cast<float>(pos.y - r2),
            static_cast<float>(pos.z - r2)
        },
        ::Vec3{
            static_cast<float>(pos.x + r2),
            static_cast<float>(pos.y + r2),
            static_cast<float>(pos.z + r2)
        }
    };
    if (region.hasChunksAt(aabb, false)) {
        for (int xo = -r; xo <= r; ++xo) {
            for (int yo = -r; yo <= r; ++yo) {
                for (int zo = -r; zo <= r; ++zo) {
                    auto const& nearby = region.getBlock(::BlockPos{
                        pos.x + xo,
                        pos.y + yo,
                        pos.z + zo
                    });
                    check[(xo + WO) * WW + (yo + WO) * W + (zo + WO)] =
                        static_cast<std::int8_t>(hs_blockDecayClass(nearby));
                }
            }
        }
        for (int i = 1; i <= r; ++i) {
            for (int xo = -r; xo <= r; ++xo) {
                for (int yo = -r; yo <= r; ++yo) {
                    for (int zo = -r; zo <= r; ++zo) {
                        auto const index = (xo + WO) * WW + (yo + WO) * W + (zo + WO);
                        if (check[index] != i - 1) {
                            continue;
                        }
                        auto const grow = [&](int neighbour) {
                            if (check[neighbour] == -2) {
                                check[neighbour] = static_cast<std::int8_t>(i);
                            }
                        };
                        grow((xo + WO - 1) * WW + (yo + WO) * W + (zo + WO));
                        grow((xo + WO + 1) * WW + (yo + WO) * W + (zo + WO));
                        grow((xo + WO) * WW + (yo + WO - 1) * W + (zo + WO));
                        grow((xo + WO) * WW + (yo + WO + 1) * W + (zo + WO));
                        grow((xo + WO) * WW + (yo + WO) * W + (zo + WO - 1));
                        grow((xo + WO) * WW + (yo + WO) * W + (zo + WO + 1));
                    }
                }
            }
        }
    }
    return check[WO * WW + WO * W + WO] < 0;
}

void hs_leavesRandomTickDetour(void const* self, ::BlockEvents::BlockRandomTickEvent& eventData) noexcept
{
    auto const original = g_leavesRandomTickOriginal;
    if (original == nullptr) {
        return;
    }
    bool called = false;
    try {
        hs_ticket ticket;
        if (!ticket) {
            original(self, eventData);
            return;
        }
        ::BlockSource*    region = &eventData.mRegion;
        ::BlockPos const& at     = eventData.mPos.get();
        if (!hs_shouldLeavesDecay(*region, at)) {
            called = true;
            original(self, eventData);
            return;
        }
        auto const& block = region->getBlock(at);
        std::string world = hs_regionWorldName(*region);
        std::string blockType;
        std::string blockStates = hs_emptyStates;
        hs_readBlockInfo(block, blockType, blockStates);
        HosihikariLeviLaminaEntityEvent event{};
        hs_initEvent(
            event,
            hs_levilamina_leaves_decay,
            hs_entity_event_version_v3,
            hs_entity_event_size_v3
        );
        event.x            = at.x;
        event.y            = at.y;
        event.z            = at.z;
        event.world        = hs_view(world);
        event.block_type   = hs_view(blockType);
        event.block_states = hs_view(blockStates);
        hs_invoke(ticket.callback, ticket.user_data, event);
        if (event.cancel != 0) {
            called = true;
            return;
        }
        called = true;
        original(self, eventData);
        return;
    } catch (...) {
    }
    if (!called) {
        try {
            original(self, eventData);
        } catch (...) {
        }
    }
}

}  // namespace

extern "C" {

int hosihikari_levilamina_entity_attach(void* callback, void* user_data) noexcept
{
    clearLastError();
    if (callback == nullptr) {
        setLastError("the callback is null");
        return -1;
    }
    try {
        std::lock_guard lock{g_stateMutex};
        if (g_accepting) {
            if (g_callback == reinterpret_cast<HosihikariLeviLaminaEntityCallback>(callback)
                && g_userData == user_data) {
                return 0;
            }
            setLastError("another callback already owns the entity bridge");
            return -2;
        }
        if (g_patched) {
            setLastError("a previous entity hook is still installed");
            return -2;
        }

        void* const removeTarget = hs_resolve(
            hs_removeSymbol,
            reinterpret_cast<void*>(&hs_actor_remove_symbol)
        );
        void* const explodeTarget = hs_resolve(
            hs_explodeSymbol,
            reinterpret_cast<void*>(&hs_level_explode_symbol)
        );
        void* const explodeVirtualTarget = hs_resolve(hs_explodeVirtualSymbol, nullptr);
        void* const explodeExplosionTarget = hs_resolve(hs_explodeExplosionSymbol, nullptr);
        void* const explodeExplosionVirtualTarget =
            hs_resolve(hs_explodeExplosionVirtualSymbol, nullptr);
        void* const knockbackTarget = hs_resolve(hs_knockbackSymbol, nullptr);
        void* const knockbackAliasTarget = hs_resolve(hs_knockbackAliasSymbol, nullptr);
        void* const teleportTarget = hs_resolve(hs_teleportSymbol, nullptr);
        void* const teleportAliasTarget = hs_resolve(hs_teleportAliasSymbol, nullptr);
        void* const finishCookingTarget = hs_resolve(hs_finishCookingSymbol, nullptr);
        void* const pistonTickTarget = hs_resolve(hs_pistonTickSymbol, nullptr);
        void* const leavesRandomTickTarget = hs_resolve(hs_leavesRandomTickSymbol, nullptr);
        if (explodeVirtualTarget == nullptr || explodeExplosionTarget == nullptr
            || explodeExplosionVirtualTarget == nullptr) {
            setLastError("a level explode symbol could not be resolved");
            return -3;
        }
        if ((knockbackTarget == nullptr && knockbackAliasTarget == nullptr)
            || (teleportTarget == nullptr && teleportAliasTarget == nullptr)
            || finishCookingTarget == nullptr || pistonTickTarget == nullptr
            || leavesRandomTickTarget == nullptr) {
            setLastError("an entity bridge block/entity symbol could not be resolved");
            return -3;
        }
        auto const uniqueIdTarget = static_cast<UniqueIdFn>(hs_resolve(hs_uniqueIdSymbol, nullptr));
        auto const sourceDimensionTarget =
            static_cast<SourceDimensionFn>(hs_resolve(hs_sourceDimensionSymbol, nullptr));
        if (uniqueIdTarget == nullptr || sourceDimensionTarget == nullptr) {
            setLastError("an entity bridge helper symbol could not be resolved");
            return -3;
        }

        hosihikari::inline_hook::installation prepared[hs_hookCount]{};
        std::string                           error;
        if (!hosihikari::inline_hook::prepare_installation(
                removeTarget,
                reinterpret_cast<void*>(&hs_removeDetour),
                prepared[0],
                "Actor::$remove",
                error
            )) {
            setLastError(error.empty() ? "the actor remove hook could not be prepared" : error.c_str());
            return -3;
        }
        if (!hosihikari::inline_hook::prepare_installation(
                explodeTarget,
                reinterpret_cast<void*>(&hs_explodeDetour),
                prepared[1],
                "Level::$explode",
                error
            )) {
            setLastError(error.empty() ? "the level explode hook could not be prepared" : error.c_str());
            return -3;
        }
        if (!hosihikari::inline_hook::prepare_installation(
                explodeVirtualTarget,
                reinterpret_cast<void*>(&hs_explodeVirtualDetour),
                prepared[2],
                "Level::explode",
                error
            )) {
            setLastError(error.empty() ? "the virtual level explode hook could not be prepared" : error.c_str());
            return -3;
        }
        if (!hosihikari::inline_hook::prepare_installation(
                explodeExplosionTarget,
                reinterpret_cast<void*>(&hs_explodeExplosionDetour),
                prepared[3],
                "Level::$explode(Explosion&)",
                error
            )) {
            setLastError(error.empty() ? "the explosion overload hook could not be prepared" : error.c_str());
            return -3;
        }
        if (!hosihikari::inline_hook::prepare_installation(
                explodeExplosionVirtualTarget,
                reinterpret_cast<void*>(&hs_explodeExplosionVirtualDetour),
                prepared[4],
                "Level::explode(Explosion&)",
                error
            )) {
            setLastError(
                error.empty() ? "the virtual explosion overload hook could not be prepared" : error.c_str()
            );
            return -3;
        }
        if (!hosihikari::inline_hook::prepare_installation(
                knockbackTarget != nullptr ? knockbackTarget : knockbackAliasTarget,
                reinterpret_cast<void*>(&hs_knockbackDetour),
                prepared[5],
                "Mob::knockback",
                error
            )) {
            setLastError(error.empty() ? "the knockback hook could not be prepared" : error.c_str());
            return -3;
        }
        if (!hosihikari::inline_hook::prepare_installation(
                teleportTarget != nullptr ? teleportTarget : teleportAliasTarget,
                reinterpret_cast<void*>(&hs_teleportDetour),
                prepared[6],
                "Actor::teleportTo",
                error
            )) {
            setLastError(error.empty() ? "the teleport hook could not be prepared" : error.c_str());
            return -3;
        }
        if (!hosihikari::inline_hook::prepare_installation(
                finishCookingTarget,
                reinterpret_cast<void*>(&hs_finishCookingDetour),
                prepared[7],
                "CampfireBlockActor::_finishCooking",
                error
            )) {
            setLastError(error.empty() ? "the campfire cook hook could not be prepared" : error.c_str());
            return -3;
        }
        if (!hosihikari::inline_hook::prepare_installation(
                pistonTickTarget,
                reinterpret_cast<void*>(&hs_pistonTickDetour),
                prepared[8],
                "PistonBlockActor::tick",
                error
            )) {
            setLastError(error.empty() ? "the piston tick hook could not be prepared" : error.c_str());
            return -3;
        }
        if (!hosihikari::inline_hook::prepare_installation(
                leavesRandomTickTarget,
                reinterpret_cast<void*>(&hs_leavesRandomTickDetour),
                prepared[9],
                "LeavesBlock::randomTick",
                error
            )) {
            setLastError(error.empty() ? "the leaves random tick hook could not be prepared" : error.c_str());
            return -3;
        }

        g_removeOriginal                     = reinterpret_cast<RemoveFn>(prepared[0].trampoline);
        g_explodeOriginal                    = reinterpret_cast<ExplodeFn>(prepared[1].trampoline);
        g_explodeVirtualOriginal             = reinterpret_cast<ExplodeFn>(prepared[2].trampoline);
        g_explodeExplosionOriginal           = reinterpret_cast<ExplodeExplosionFn>(prepared[3].trampoline);
        g_explodeExplosionVirtualOriginal    = reinterpret_cast<ExplodeExplosionFn>(prepared[4].trampoline);
        g_knockbackOriginal                  = reinterpret_cast<KnockbackFn>(prepared[5].trampoline);
        g_teleportOriginal                   = reinterpret_cast<TeleportFn>(prepared[6].trampoline);
        g_finishCookingOriginal              = reinterpret_cast<FinishCookingFn>(prepared[7].trampoline);
        g_pistonTickOriginal                 = reinterpret_cast<PistonTickFn>(prepared[8].trampoline);
        g_leavesRandomTickOriginal           = reinterpret_cast<LeavesRandomTickFn>(prepared[9].trampoline);
        g_uniqueId                           = uniqueIdTarget;
        g_sourceDimension                    = sourceDimensionTarget;

        for (int index = 0; index < hs_hookCount; ++index) {
            if (!hosihikari::inline_hook::commit_patch(prepared[index], true)) {
                for (int undo = index - 1; undo >= 0; --undo) {
                    hosihikari::inline_hook::write_code(
                        prepared[undo].target,
                        prepared[undo].saved,
                        prepared[undo].covered,
                        true
                    );
                }
                setLastError("an entity bridge hook could not be installed");
                return -4;
            }
        }

        for (int index = 0; index < hs_hookCount; ++index) {
            g_installations[index] = prepared[index];
        }
        g_callback         = reinterpret_cast<HosihikariLeviLaminaEntityCallback>(callback);
        g_userData         = user_data;
        g_patched          = true;
        g_accepting        = true;
        return 0;
    } catch (...) {
        setLastError("unknown native exception");
        return -1;
    }
}

void hosihikari_levilamina_entity_detach() noexcept
{
    try {
        hosihikari::inline_hook::installation installations[hs_hookCount]{};
        bool                                  patched = false;
        {
            std::lock_guard lock{g_stateMutex};
            g_accepting = false;
            for (int index = 0; index < hs_hookCount; ++index) {
                installations[index] = g_installations[index];
            }
            patched = g_patched;
            g_patched = false;
        }
        if (patched) {
            for (int index = hs_hookCount - 1; index >= 0; --index) {
                hosihikari::inline_hook::write_code(
                    installations[index].target,
                    installations[index].saved,
                    installations[index].covered,
                    true
                );
            }
        }
        std::unique_lock lock{g_stateMutex};
        g_stateCv.wait_for(lock, std::chrono::seconds(2), [] {
            return g_inflight.load(std::memory_order_acquire) == 0;
        });
        g_callback = nullptr;
        g_userData = nullptr;
    } catch (...) {
    }
}

const char* hosihikari_levilamina_entity_last_error() noexcept
{
    return lastError();
}

const char* hosihikari_levilamina_entity_identifier_name(void const* identifier) noexcept
{
    if (identifier == nullptr) {
        return "";
    }
    try {
        auto const& id        = *static_cast<::ActorDefinitionIdentifier const*>(identifier);
        auto const& canonical = id.mCanonicalName->getString();
        if (!canonical.empty()) {
            return canonical.c_str();
        }
        return id.mFullName->c_str();
    } catch (...) {
        return "";
    }
}

}  // extern "C"
