// Player drop bridge for the LeviLamina surface.
//
// Hooks Player::$drop(ItemStack const&, bool) through the prelinked MCAPI symbol. The detour
// hands the borrowed player and item pointers and an out cancel flag to the single owner
// callback; a non-zero cancel returns false and skips the original drop. Detach closes the
// admission gate, restores the original prologue, and waits for in-flight callbacks to drain
// before the callback slot is cleared. The trampoline and original pointer stay valid for the
// lifetime of the process so a thread that entered the detour just before the patch was
// restored can still forward safely.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>

#include "drop_bridge.h"
#include "inline_hook.h"

using hosihikari::abi::clearLastError;
using hosihikari::abi::lastError;
using hosihikari::abi::setLastError;

namespace {

// Prelinked MCAPI symbol ?$drop@Player@@QEAA_NAEBVItemStack@@_N@Z. The linker turns the
// declaration into the import thunk; prepare_installation follows the jmp to the real body.
extern "C" bool hs_player_drop(void* self, void const* item, bool randomly)
    __asm__("?$drop@Player@@QEAA_NAEBVItemStack@@_N@Z");

using DropFn = bool (*)(void*, void const*, bool);

// LeviLamina's own symbol database resolves MCAPI symbols that are delay-imported by the
// carrier shim. Resolve Player::$drop before hooking: the delay-import slot points at the
// delay helper until the first call, so unwrapping the import thunk too early would patch a
// thunk that the loader later bypasses.
extern "C" void* hs_ll_symbol_resolve(void const* symbolView, bool disableErrorOutput)
    __asm__("?resolve@SymbolView@memory@ll@@QEBAPEAX_N@Z");

struct HsSymbolView {
    char const* data;
    std::size_t size;
};

constexpr char hs_dropSymbol[] = "?$drop@Player@@QEAA_NAEBVItemStack@@_N@Z";

void* hs_resolveDrop() noexcept
{
    HsSymbolView view{hs_dropSymbol, sizeof(hs_dropSymbol) - 1};
    if (void* resolved = hs_ll_symbol_resolve(&view, false)) {
        return resolved;
    }
    return reinterpret_cast<void*>(&hs_player_drop);
}

std::mutex g_stateMutex;
std::condition_variable g_stateCv;
HosihikariLeviLaminaDropCallback g_callback = nullptr;
void* g_userData = nullptr;
bool g_accepting = false;
std::atomic<std::uint32_t> g_inflight{0};
DropFn g_original = nullptr;

hosihikari::inline_hook::installation g_installation{};
bool g_patched = false;

// Admission ticket copies the callback/user pair and keeps the in-flight counter raised for
// the callback's duration. A closed gate still lets the detour forward to the original.
struct hs_ticket {
    HosihikariLeviLaminaDropCallback callback = nullptr;
    void* user_data = nullptr;
    bool admitted = false;

    hs_ticket() noexcept
    {
        std::lock_guard lock{g_stateMutex};
        if (!g_accepting) {
            return;
        }
        callback = g_callback;
        user_data = g_userData;
        admitted = callback != nullptr;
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

    hs_ticket(hs_ticket const&) = delete;
    hs_ticket& operator=(hs_ticket const&) = delete;

    explicit operator bool() const noexcept { return admitted; }
};

bool hs_dropDetour(void* self, void const* item, bool randomly) noexcept
{
    auto const original = g_original;
    if (original == nullptr) {
        return false;
    }
    if (item == nullptr) {
        try {
            return original(self, item, randomly);
        } catch (...) {
            return false;
        }
    }

    HosihikariLeviLaminaDropEvent event{};
    event.size = sizeof(HosihikariLeviLaminaDropEvent);
    event.version = hs_drop_event_version;
    event.player = self;
    event.item = item;
    event.cancel = 0;
    event.reserved = 0;

    try {
        hs_ticket ticket;
        if (ticket) {
            try {
                ticket.callback(ticket.user_data, &event);
            } catch (...) {
                event.cancel = 0;
            }
        }
    } catch (...) {
        event.cancel = 0;
    }

    if (event.cancel != 0) {
        return false;
    }
    try {
        return original(self, item, randomly);
    } catch (...) {
        return false;
    }
}

}  // namespace

extern "C" {

int hosihikari_levilamina_drop_attach(void* callback, void* user_data) noexcept
{
    clearLastError();
    if (callback == nullptr) {
        setLastError("the callback is null");
        return -1;
    }
    try {
        std::lock_guard lock{g_stateMutex};
        if (g_accepting) {
            if (g_callback == reinterpret_cast<HosihikariLeviLaminaDropCallback>(callback)
                && g_userData == user_data) {
                return 0;
            }
            setLastError("another callback already owns the drop bridge");
            return -2;
        }
        if (g_patched) {
            setLastError("a previous drop hook is still installed");
            return -2;
        }

        hosihikari::inline_hook::installation prepared{};
        std::string error;
        if (!hosihikari::inline_hook::prepare_installation(
                hs_resolveDrop(),
                reinterpret_cast<void*>(&hs_dropDetour),
                prepared,
                "Player::$drop",
                error
            )) {
            setLastError(error.empty() ? "the drop hook could not be prepared" : error.c_str());
            return -3;
        }
        if (!hosihikari::inline_hook::commit_patch(prepared, true)) {
            setLastError("the drop hook could not be installed");
            return -4;
        }

        g_installation = prepared;
        g_original = reinterpret_cast<DropFn>(prepared.trampoline);
        g_callback = reinterpret_cast<HosihikariLeviLaminaDropCallback>(callback);
        g_userData = user_data;
        g_patched = true;
        g_accepting = true;
        return 0;
    } catch (...) {
        setLastError("unknown native exception");
        return -1;
    }
}

void hosihikari_levilamina_drop_detach() noexcept
{
    try {
        hosihikari::inline_hook::installation installation{};
        bool patched = false;
        {
            std::lock_guard lock{g_stateMutex};
            g_accepting = false;
            installation = g_installation;
            patched = g_patched;
            g_patched = false;
        }
        if (patched) {
            hosihikari::inline_hook::write_code(
                installation.target,
                installation.saved,
                installation.covered,
                true
            );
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

const char* hosihikari_levilamina_drop_last_error() noexcept
{
    return lastError();
}

}  // extern "C"
