// Entity and explosion bridge for the LeviLamina surface.
//
// LeviLamina publishes mob spawn through SpawningMobEvent/SpawnedMobEvent, but it has no event
// for actor removal, explosions, knockback, teleport, block cooking, piston movement or leaves
// decay. Inline detours over those entry points feed this bridge so the managed event capability
// can report them. The header is deliberately local to the shim rather than part of the shared
// binding ABI.
#pragma once

#include <cstddef>
#include <cstdint>

#include "generated/win-x64-server/levilamina/hosihikari_abi.h"

extern "C" {

enum HosihikariLeviLaminaEntityEventKind : std::int32_t {
    hs_levilamina_entity_spawn          = 10, // reserved: the managed adapter publishes EntitySpawn from SpawningMobEvent
    hs_levilamina_entity_remove         = 11, // allow only
    hs_levilamina_entity_explode        = 12, // cancel: skip the original explosion
    hs_levilamina_block_explode         = 13, // cancel: skip the original explosion
    hs_levilamina_entity_knockback      = 14, // cancel: clear the knockback position delta
    hs_levilamina_entity_teleport       = 15, // cancel: skip teleport; rewrite: apply to_x/y/z
    hs_levilamina_block_cook            = 16, // cancel: skip the original finish-cooking step
    hs_levilamina_block_piston_extend   = 17, // cancel: suppress piston extension
    hs_levilamina_block_piston_retract  = 18, // cancel: suppress piston retraction
    hs_levilamina_leaves_decay          = 19, // cancel: keep the leaves block
};

constexpr std::uint32_t hs_entity_event_version    = 3;
constexpr std::uint32_t hs_entity_event_version_v1 = 1;
constexpr std::uint32_t hs_entity_event_version_v2 = 2;
constexpr std::uint32_t hs_entity_event_version_v3 = 3;
constexpr std::size_t   hs_entity_event_size_v1    = 112;
constexpr std::size_t   hs_entity_event_size_v2    = 192;
constexpr std::size_t   hs_entity_event_size_v3    = 240;

// Version 1 record (112 bytes): kinds 10-13.
struct HosihikariLeviLaminaEntityEventV1 {
    std::uint32_t        size;         // sizeof(HosihikariLeviLaminaEntityEventV1) = 112
    std::uint32_t        version;      // 1
    std::int32_t         kind;         // HosihikariLeviLaminaEntityEventKind
    std::int32_t         cancel;       // in: 0; out: non-zero requests cancel
    void*                actor;        // Actor*, borrowed for the callback only; null for block events
    std::int32_t         x;            // block coordinates (explosion position or entity position)
    std::int32_t         y;
    std::int32_t         z;
    std::int32_t         reserved;     // 0
    std::int64_t         entity_id;    // entity events: actor unique id; block events: 0
    HosihikariStringView world;        // Overworld / Nether / TheEnd (dimension id otherwise)
    HosihikariStringView entity_type;  // canonical entity type name (e.g. minecraft:zombie); block events: empty
    HosihikariStringView block_type;   // block events: block serialization name; entity events: empty
    HosihikariStringView block_states; // block events: UTF-8 JSON object; "{}" when empty; entity events: empty
};

// Version 2 record (192 bytes): kinds 14-15; the version 1 prefix is unchanged.
struct HosihikariLeviLaminaEntityEventV2 {
    std::uint32_t        size;
    std::uint32_t        version;
    std::int32_t         kind;
    std::int32_t         cancel;
    void*                actor;
    std::int32_t         x;
    std::int32_t         y;
    std::int32_t         z;
    std::int32_t         reserved;
    std::int64_t         entity_id;
    HosihikariStringView world;
    HosihikariStringView entity_type;
    HosihikariStringView block_type;
    HosihikariStringView block_states;

    // Version 2 additions.
    std::int64_t         source_entity_id;   // knockback source actor unique id; 0 when no source
    HosihikariStringView source_entity_type; // knockback source actor type; empty when no source
    float                knockback_x;        // knockback: position delta caused by the knockback
    float                knockback_y;
    float                knockback_z;
    float                from_x;             // teleport: actor position/rotation before the call
    float                from_y;
    float                from_z;
    float                from_yaw;           // degrees
    float                from_pitch;         // degrees
    float                to_x;               // teleport: requested (and writable) target position
    float                to_y;
    float                to_z;
    float                to_yaw;             // degrees; readback only (teleportTo does not apply rotation)
    float                to_pitch;           // degrees; readback only
};

// Version 3 record (240 bytes): kinds 16-19; the version 2 prefix is unchanged.
struct HosihikariLeviLaminaEntityEvent {
    std::uint32_t        size;
    std::uint32_t        version;
    std::int32_t         kind;
    std::int32_t         cancel;
    void*                actor;
    std::int32_t         x;
    std::int32_t         y;
    std::int32_t         z;
    std::int32_t         reserved;
    std::int64_t         entity_id;
    HosihikariStringView world;
    HosihikariStringView entity_type;
    HosihikariStringView block_type;
    HosihikariStringView block_states;

    std::int64_t         source_entity_id;
    HosihikariStringView source_entity_type;
    float                knockback_x;
    float                knockback_y;
    float                knockback_z;
    float                from_x;
    float                from_y;
    float                from_z;
    float                from_yaw;
    float                from_pitch;
    float                to_x;
    float                to_y;
    float                to_z;
    float                to_yaw;
    float                to_pitch;

    // Version 3 additions.
    HosihikariStringView source_item_type;   // block_cook: cooking slot item type; empty when absent
    HosihikariStringView result_item_type;   // block_cook: recipe result item type; empty when absent
    std::int32_t         direction;          // piston extend/retract: contract BlockFace (0 Down..5 East, -1 unknown); cook/leaves: -1
    std::int32_t         source_amount;      // block_cook: cooking slot item count; others: 0
    std::int32_t         result_amount;      // block_cook: recipe result count; others: 0
};

static_assert(sizeof(HosihikariLeviLaminaEntityEventV1) == 112, "entity event v1 layout changed");
static_assert(sizeof(HosihikariLeviLaminaEntityEventV2) == 192, "entity event v2 layout changed");
static_assert(sizeof(HosihikariLeviLaminaEntityEvent) == 240, "entity event v3 layout changed");
static_assert(offsetof(HosihikariLeviLaminaEntityEvent, size) == 0, "entity event layout changed");
static_assert(offsetof(HosihikariLeviLaminaEntityEvent, version) == 4, "entity event layout changed");
static_assert(offsetof(HosihikariLeviLaminaEntityEvent, kind) == 8, "entity event layout changed");
static_assert(offsetof(HosihikariLeviLaminaEntityEvent, cancel) == 12, "entity event layout changed");
static_assert(offsetof(HosihikariLeviLaminaEntityEvent, actor) == 16, "entity event layout changed");
static_assert(offsetof(HosihikariLeviLaminaEntityEvent, x) == 24, "entity event layout changed");
static_assert(offsetof(HosihikariLeviLaminaEntityEvent, y) == 28, "entity event layout changed");
static_assert(offsetof(HosihikariLeviLaminaEntityEvent, z) == 32, "entity event layout changed");
static_assert(offsetof(HosihikariLeviLaminaEntityEvent, reserved) == 36, "entity event layout changed");
static_assert(offsetof(HosihikariLeviLaminaEntityEvent, entity_id) == 40, "entity event layout changed");
static_assert(offsetof(HosihikariLeviLaminaEntityEvent, world) == 48, "entity event layout changed");
static_assert(offsetof(HosihikariLeviLaminaEntityEvent, entity_type) == 64, "entity event layout changed");
static_assert(offsetof(HosihikariLeviLaminaEntityEvent, block_type) == 80, "entity event layout changed");
static_assert(offsetof(HosihikariLeviLaminaEntityEvent, block_states) == 96, "entity event layout changed");
static_assert(offsetof(HosihikariLeviLaminaEntityEvent, source_entity_id) == 112, "entity event v2 layout changed");
static_assert(offsetof(HosihikariLeviLaminaEntityEvent, source_entity_type) == 120, "entity event v2 layout changed");
static_assert(offsetof(HosihikariLeviLaminaEntityEvent, knockback_x) == 136, "entity event v2 layout changed");
static_assert(offsetof(HosihikariLeviLaminaEntityEvent, knockback_y) == 140, "entity event v2 layout changed");
static_assert(offsetof(HosihikariLeviLaminaEntityEvent, knockback_z) == 144, "entity event v2 layout changed");
static_assert(offsetof(HosihikariLeviLaminaEntityEvent, from_x) == 148, "entity event v2 layout changed");
static_assert(offsetof(HosihikariLeviLaminaEntityEvent, from_y) == 152, "entity event v2 layout changed");
static_assert(offsetof(HosihikariLeviLaminaEntityEvent, from_z) == 156, "entity event v2 layout changed");
static_assert(offsetof(HosihikariLeviLaminaEntityEvent, from_yaw) == 160, "entity event v2 layout changed");
static_assert(offsetof(HosihikariLeviLaminaEntityEvent, from_pitch) == 164, "entity event v2 layout changed");
static_assert(offsetof(HosihikariLeviLaminaEntityEvent, to_x) == 168, "entity event v2 layout changed");
static_assert(offsetof(HosihikariLeviLaminaEntityEvent, to_y) == 172, "entity event v2 layout changed");
static_assert(offsetof(HosihikariLeviLaminaEntityEvent, to_z) == 176, "entity event v2 layout changed");
static_assert(offsetof(HosihikariLeviLaminaEntityEvent, to_yaw) == 180, "entity event v2 layout changed");
static_assert(offsetof(HosihikariLeviLaminaEntityEvent, to_pitch) == 184, "entity event v2 layout changed");
static_assert(offsetof(HosihikariLeviLaminaEntityEvent, source_item_type) == 192, "entity event v3 layout changed");
static_assert(offsetof(HosihikariLeviLaminaEntityEvent, result_item_type) == 208, "entity event v3 layout changed");
static_assert(offsetof(HosihikariLeviLaminaEntityEvent, direction) == 224, "entity event v3 layout changed");
static_assert(offsetof(HosihikariLeviLaminaEntityEvent, source_amount) == 228, "entity event v3 layout changed");
static_assert(offsetof(HosihikariLeviLaminaEntityEvent, result_amount) == 232, "entity event v3 layout changed");

typedef void (*HosihikariLeviLaminaEntityCallback)(
    void* user_data,
    HosihikariLeviLaminaEntityEvent* event
);

// Installs the detours and registers the single owner callback. Re-attaching with the same
// callback and user data is a no-op; a different owner returns -2. Returns 0 on success.
HOSIHIKARI_SHIM_EXPORT int hosihikari_levilamina_entity_attach(
    void* callback,
    void* user_data
) noexcept;

// Removes the detours and waits (bounded) for in-flight callbacks to drain.
HOSIHIKARI_SHIM_EXPORT void hosihikari_levilamina_entity_detach() noexcept;

HOSIHIKARI_SHIM_EXPORT const char* hosihikari_levilamina_entity_last_error() noexcept;

// Reads the canonical name of a borrowed ActorDefinitionIdentifier (e.g. SpawnMobEvent::identifier()).
// The returned pointer is valid while the identifier stays alive; returns "" for null.
HOSIHIKARI_SHIM_EXPORT const char* hosihikari_levilamina_entity_identifier_name(
    void const* identifier
) noexcept;

}  // extern "C"
