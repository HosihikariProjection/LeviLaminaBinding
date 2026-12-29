// Player drop bridge for the LeviLamina surface.
//
// LeviLamina has no player drop event, so a detour over Player::$drop reports the borrowed
// player and item pointers before the drop runs. The callback may set cancel to 1 to skip the
// original drop and return false. This header is deliberately local to the shim rather than
// part of the shared binding ABI.
#pragma once

#include <cstddef>
#include <cstdint>

#include "generated/win-x64-server/levilamina/hosihikari_abi.h"

extern "C" {

constexpr std::uint32_t hs_drop_event_version = 1;

// 32-byte record handed to the callback. player and item are borrowed for the callback only;
// the managed side reads the stack through the Interop wrappers while the callback runs.
struct HosihikariLeviLaminaDropEvent {
    std::uint32_t size;     // sizeof(HosihikariLeviLaminaDropEvent) = 32
    std::uint32_t version;  // hs_drop_event_version
    void*         player;   // Player*, borrowed for the callback only
    const void*   item;     // ItemStack const*, borrowed for the callback only
    std::int32_t  cancel;   // in: 0; out: 1 to skip the original drop
    std::int32_t  reserved; // 0
};

static_assert(sizeof(HosihikariLeviLaminaDropEvent) == 32, "drop event layout changed");
static_assert(offsetof(HosihikariLeviLaminaDropEvent, size) == 0, "drop event layout changed");
static_assert(offsetof(HosihikariLeviLaminaDropEvent, version) == 4, "drop event layout changed");
static_assert(offsetof(HosihikariLeviLaminaDropEvent, player) == 8, "drop event layout changed");
static_assert(offsetof(HosihikariLeviLaminaDropEvent, item) == 16, "drop event layout changed");
static_assert(offsetof(HosihikariLeviLaminaDropEvent, cancel) == 24, "drop event layout changed");
static_assert(offsetof(HosihikariLeviLaminaDropEvent, reserved) == 28, "drop event layout changed");

typedef void (*HosihikariLeviLaminaDropCallback)(
    void* user_data,
    HosihikariLeviLaminaDropEvent* event
);

// Installs the detour and registers the single owner callback. Re-attaching with the same
// callback and user data is a no-op; a different owner returns -2. Returns 0 on success.
HOSIHIKARI_SHIM_EXPORT int hosihikari_levilamina_drop_attach(
    void* callback,
    void* user_data
) noexcept;

// Removes the detour and waits (bounded) for in-flight callbacks to drain.
HOSIHIKARI_SHIM_EXPORT void hosihikari_levilamina_drop_detach() noexcept;

HOSIHIKARI_SHIM_EXPORT const char* hosihikari_levilamina_drop_last_error() noexcept;

}  // extern "C"
