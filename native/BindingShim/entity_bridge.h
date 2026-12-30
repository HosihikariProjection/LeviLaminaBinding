// Entity and explosion bridge for the LeviLamina surface.
//
// LeviLamina publishes mob spawn through SpawningMobEvent/SpawnedMobEvent, but it has no event
// for actor removal, entity explosions or block explosions. Inline detours over the actor remove
// and level explosion entry points feed this bridge so the managed event capability can report
// them. The header is deliberately local to the shim rather than part of the shared binding ABI.
#pragma once

#include <cstddef>
#include <cstdint>

#include "generated/win-x64-server/levilamina/hosihikari_abi.h"

extern "C" {

enum HosihikariLeviLaminaEntityEventKind : std::int32_t {
    hs_levilamina_entity_spawn   = 10, // reserved: the managed adapter publishes EntitySpawn from SpawningMobEvent
    hs_levilamina_entity_remove  = 11, // allow only
    hs_levilamina_entity_explode = 12, // cancel: skip the original explosion
    hs_levilamina_block_explode  = 13, // cancel: skip the original explosion
};

constexpr std::uint32_t hs_entity_event_version = 1;

// 112-byte record handed to the callback. All string views and actor are borrowed for the
// callback only.
struct HosihikariLeviLaminaEntityEvent {
    std::uint32_t        size;         // sizeof(HosihikariLeviLaminaEntityEvent) = 112
    std::uint32_t        version;      // hs_entity_event_version
    std::int32_t         kind;         // HosihikariLeviLaminaEntityEventKind
    std::int32_t         cancel;       // in: 0; out: non-zero requests cancel (entity_remove ignores it)
    void*                actor;        // Actor*, borrowed for the callback only; null for block_explode
    std::int32_t         x;            // block coordinates (explosion position or entity position)
    std::int32_t         y;
    std::int32_t         z;
    std::int32_t         reserved;     // 0
    std::int64_t         entity_id;    // entity_remove/entity_explode: actor unique id; block_explode: 0
    HosihikariStringView world;        // Overworld / Nether / TheEnd (dimension id otherwise)
    HosihikariStringView entity_type;  // canonical entity type name (e.g. minecraft:zombie); block_explode: empty
    HosihikariStringView block_type;   // block_explode: block serialization name; other kinds: empty
    HosihikariStringView block_states; // block_explode: UTF-8 JSON object; "{}" when empty; other kinds: empty
};

static_assert(sizeof(HosihikariLeviLaminaEntityEvent) == 112, "entity event layout changed");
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
