# LeviLamina BindingShim

The native side of the LeviLamina binding: it includes the LL/Bedrock headers and projects the selected declarations into the C ABI described in PJ-0004.

## Target

- Windows x64 only, matching upstream LeviLamina's release/CI support.
- Built with the LeviLamina ecosystem: xmake, clang-cl, MSVC STL, `/MD`, C++20/23 as required by the headers.
- The default link-safe mode emits header-only calls without a carrier import library. `--link-carrier` links `LeviLamina.lib` plus the carrier package libraries and admits exported out-of-line members. MCAPI symbols follow LeviLamina's own symbol toolchain (`symbolprovider` / `prelink` / `bedrockdata`).
- The C ABI is a versioned function table returned by `hosihikari_get_binding_table_v1()`. No CLR hosting, no HostingShim responsibilities, no C++ exceptions crossing the boundary; failures are reported through `hosihikari_get_last_error()`.

## Layout

```
generated/
  win-x64-server/levilamina/binding_table.h    versioned table declaration
  win-x64-server/levilamina/binding_table.cpp  extern "C" implementations and directors
inline_hook.{h,cpp}                            x64 inline detour helper (near-target trampoline)
drop_bridge.{h,cpp}                            Player::$drop detour bridge and drop event ABI
entity_bridge.{h,cpp}                          actor remove/explosion detour bridge and event ABI
delay_load.cpp                                 bedrock_runtime.dll delay-import IAT patcher
build.ps1                                      clang-cl build against LL + fmt
```

Generated sources are produced by `HosihikariProjection/BindingGenerator` with `--native-root --link-carrier` and committed here; `scripts/regenerate.ps1` and `scripts/verify_generated.py` maintain the integration.

## Status

The committed carrier-linked v1 table has 9,111 functions. `build.ps1` compiles it with clang-cl against `LeviLamina.lib`, fmt, and the prelinked Bedrock runtime import library, and links the hand-written `inline_hook.cpp`, `drop_bridge.cpp`, `entity_bridge.cpp`, and `delay_load.cpp` objects into the same `Hosihikari.Binding.LeviLamina.Shim.dll` (no table function or exported table count changes). The generator's smoke tests exercise string construction, string results, field access, opaque parameters, out-of-line methods, and lifecycle calls. `scripts/run-runtime-smoke.ps1` loads the shim inside BDS 1.26.51.1 with LeviLamina 26.51.9 and validates out-of-line `ll::Error` calls plus the exception boundary. Director factories are emitted into the same table for eligible callback interfaces; `ListenerBase` is exercised end-to-end through `EventBus`, and an `IPacketHandler` director is registered with `PacketRegistrar`.

## Player drop bridge

`Player::$drop(ItemStack const&, bool)` is detoured to publish a drop event to one managed owner. The bridge lives in the same DLL and adds three plain C exports:

```c
int         hosihikari_levilamina_drop_attach(void* callback, void* user_data);
void        hosihikari_levilamina_drop_detach(void);
const char* hosihikari_levilamina_drop_last_error(void);
```

- `attach` resolves `?$drop@Player@@QEAA_NAEBVItemStack@@_N@Z` through LeviLamina's `SymbolView` (falling back to the prelinked import when resolution fails), follows jump thunks to the executable body, and installs an inline detour. It returns `0` on success; repeating `attach` with the same callback/user data is idempotent (`0`), another active owner returns `-2`, a null callback returns `-1`, and hook preparation/install failures return `-3`/`-4` with `last_error` set.
- `detach` closes admission, restores the original prologue, waits (up to 2 s) for in-flight callbacks to drain, and clears the owner. It is idempotent and safe to call twice. The trampoline and original pointer stay valid for the process lifetime, so a detour entered just before restoration can still forward.
- `last_error` returns a process-lifetime UTF-8 string describing the last failure (`""` after success); callers treat it as borrowed.

Callback record (`drop_bridge.h`, aligned to the shared `HosihikariShim` ABI):

| Offset | Size | Field | Meaning |
| --- | --- | --- | --- |
| 0 | 4 | `size` | `sizeof` = 32 |
| 4 | 4 | `version` | 1 |
| 8 | 8 | `player` | borrowed `Player*` for the callback |
| 16 | 8 | `item` | borrowed `ItemStack const*` for the callback |
| 24 | 4 | `cancel` | in: 0; out: non-zero skips the original drop and returns false |
| 28 | 4 | `reserved` | 0 |

`callback` has type `void (*)(void* user_data, HosihikariLeviLaminaDropEvent*)` and runs on the server thread. A null item pointer forwards directly to the original; otherwise the detour fills the record, invokes the callback with exceptions swallowed (resetting `cancel` to 0), returns `false` without calling the original when `cancel != 0`, and otherwise calls the original through the trampoline and returns its result. Managed callers may read the borrowed item via `ItemStack.Borrow(event.item).AsItemStackBase()` and the player via `Player.Borrow(event.player)` while the callback is running; the native side only passes the two pointers and the cancel flag.

`build.ps1` produces the DLL under `artifacts/native/`; `scripts/verify_generated.py` still checks the generated table (9,111 functions). The bridge contract is covered by the `Hosihikari.Binding.LeviLamina.Shim` drop smoke probe: attach null/same-owner/other-owner/detach-twice semantics, 32-byte record offsets, callback item/player reads (`mCount`, `getAuxValue`, `getTypeName`, `getRealName`), cancel skipping the original with the carried stack unchanged, default forwarding calling the original once, and detach producing no callback.

## Entity bridge

LeviLamina has no event for actor removal, entity explosions, or block explosions (mob spawn is covered natively by `SpawningMobEvent`). `entity_bridge.cpp` detours five entry points and hands one managed owner a record:

```c
int         hosihikari_levilamina_entity_attach(void* callback, void* user_data);
void        hosihikari_levilamina_entity_detach(void);
const char* hosihikari_levilamina_entity_last_error(void);
const char* hosihikari_levilamina_entity_identifier_name(void const* identifier);
```

The last export reads the canonical name of a borrowed `ActorDefinitionIdentifier` (`mCanonicalName->getString()` or `mFullName`), e.g. `minecraft:zombie`; the pointer stays valid while the identifier is alive, and a null identifier returns `""`.

Hooks (all targets resolved through `SymbolView`, with jump-thunk following):

1. `?$remove@Actor@@QEAAXXZ` — players are skipped; kind 11; no cancel.
2. `?$explode@Level@@QEAA_NAEAVBlockSource@@PEAVActor@@AEBVVec3@@M_N3M3@Z` and
3. `?explode@Level@@UEAA_NAEAVBlockSource@@PEAVActor@@AEBVVec3@@M_N3M3@Z` — nine-argument overload (source actor null → block explode, non-null → entity explode).
4. `?$explode@Level@@QEAA_NAEAVExplosion@@@Z` and
5. `?explode@Level@@UEAA_NAEAVExplosion@@@Z` — `Explosion&` overload; the source actor is looked up with `Level::fetchEntity(explosion.mSourceID, false)`. Natural TNT in 1.26.60.6 goes through this overload.

Both MCAPI and virtual entry points of the same explosion are hooked; a thread-local depth guard lets only the outermost call publish, so the nested entry point calls its original without emitting a second event. Cancel (`cancel != 0`) returns `false` without calling the original explosion, which suppresses the explosion and block damage.

Record (`entity_bridge.h`, 112 bytes, aligned to the shared `HosihikariShim` ABI; all strings and `actor` are borrowed for the callback only):

| Offset | Size | Field | Meaning |
| --- | --- | --- | --- |
| 0 | 4 | `size` | `sizeof` = 112 |
| 4 | 4 | `version` | 1 |
| 8 | 4 | `kind` | 10 spawn (reserved), 11 remove, 12 entity_explode, 13 block_explode |
| 12 | 4 | `cancel` | in: 0; out: non-zero suppresses the explosion; remove ignores it |
| 16 | 8 | `actor` | borrowed `Actor*`; null for block_explode |
| 24 | 4 | `x` | block coordinates (`floor(position)`) |
| 28 | 4 | `y` | |
| 32 | 4 | `z` | |
| 36 | 4 | `reserved` | 0 |
| 40 | 8 | `entity_id` | actor unique id for kinds 11/12; 0 for block_explode |
| 48 | 16 | `world` | `StringView`: `Overworld` / `Nether` / `TheEnd` (or dimension id) |
| 64 | 16 | `entity_type` | `StringView`: canonical type name (e.g. `minecraft:tnt`); empty for block_explode |
| 80 | 16 | `block_type` | `StringView`: block serialization name (`minecraft:stone`); only block_explode |
| 96 | 16 | `block_states` | `StringView`: UTF-8 JSON of the block `states` compound, `"{}"` when empty; only block_explode |

`attach` returns `0` on success, `-1` for a null callback, `-2` for a different active owner, `-3` when a symbol or hook preparation fails, and `-4` when committing a patch fails (earlier patches are rolled back). `detach` restores all five prologues in reverse order and waits up to 2 s for in-flight callbacks.

### SpawningMobEvent (LL native, not part of this bridge)

LL publishes `SpawningMobEvent` from its `Spawner::$spawnMob` hook; `/summon` in 1.26.60.6 bypasses it, while spawner-driven spawns fire it. Verified through the generated Interop event objects: `identifier()` is an `ActorDefinitionIdentifier` whose name is readable with `hosihikari_levilamina_entity_identifier_name`; `pos()` gives the spawn position; `AsWorldEvent().blockSource()` yields a usable `BlockSource` (its `_getDimensionId()` returns 0 for Overworld once the shim's delay-load patch is present); `AsCancellable_ll__event__SpawnMobEvent_().cancel()` makes the LL hook return `nullptr`, so no mob is created (confirmed: a follow-up `kill` finds no target, and no remove event is emitted for the cancelled spawn).

## Delay-load resolution

The shim links MCAPI symbols through `bedrock_runtime_api.lib` with `/DELAYLOAD:bedrock_runtime.dll`, but the server root ships no `bedrock_runtime.dll`; without a fix the first generated wrapper call that uses an MCAPI symbol raises the delay-load error `0xC06D007E`. `delay_load.cpp` runs a static initializer when the DLL loads: it walks the module's delay-import directory, resolves every `bedrock_runtime.dll` import name through `SymbolView`, and writes the address into the delay IAT slot (`__pfnDliNotifyHook2` remains as a fallback). Deploying the rebuilt shim replaces any older copy in the carrier's host mod directory too; the host mod loads its own `Hosihikari.Binding.LeviLamina.Shim.dll`, so a stale host copy keeps failing generated wrappers even when the plugin ships a new one.
