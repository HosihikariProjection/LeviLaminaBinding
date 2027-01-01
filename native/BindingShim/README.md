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

LeviLamina has no event for actor removal, entity explosions, block explosions, knockback, teleport, campfire cooking, piston movement, or leaves decay (mob spawn is covered natively by `SpawningMobEvent`). `entity_bridge.cpp` detours ten entry points and hands one managed owner a record:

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
6. `?knockback@Mob@@UEAAXPEAVActor@@MMMAEBUKnockbackParameters@@@Z` (alias `?$knockback@Mob@@QEAAX...` resolves to the same address) — kind 14. The detour captures `Actor::getPosDelta()` before calling the original and reports the delta the original produced in `knockback_x/y/z`; a cancel restores the captured position delta on the actor.
7. `?teleportTo@Actor@@UEAAXAEBVVec3@@_NHH1@Z` (alias `?$teleportTo@Actor@@QEAAX...` resolves to the same address) — kind 15, players skipped. The callback sees `from_*` (current position and rotation) and `to_*` (requested position with the actor's current rotation, since `teleportTo` does not take rotation). Cancel skips the original; otherwise the detour reads `to_x/y/z` back from the record and calls the original with the rewritten `Vec3`.
8. `?_finishCooking@CampfireBlockActor@@QEAAXAEAVBlockSource@@H@Z` — kind 16. Reads the cooking slot item and looks up the campfire/soul-campfire furnace recipe (`Recipes::getFurnaceRecipeResult`) to fill `source_item_type`/`result_item_type`/amounts; cancel returns without calling the original, so the cooking slot stays occupied and retries on later ticks.
9. `?tick@PistonBlockActor@@UEAAXAEAVBlockSource@@@Z` — kinds 17 (extend) and 18 (retract). `SymbolView` resolves this name to the `IVanillaTickBlockActorComponent` adjustor thunk, so the hook receives the component subobject pointer; the detour recovers the `PistonBlockActor` by subtracting the compile-time base offset after validating the candidate position against the block source. On a redstone tick it reads the circuit component strength (`CircuitSystem`/`CircuitSceneGraph` via `Dimension::mCircuitSystem`) and the actor's `mState`/`mNewState`, fires extend or retract with the contract direction, and a cancel writes the sentinel `mNewState` values 4/5 (the original ignores unknown states and does nothing; the next tick with the opposite signal clears the sentinel).
10. `?randomTick@LeavesBlock@@QEBAXAEAVBlockRandomTickEvent@BlockEvents@@@Z` — kind 19. Before calling the original the detour evaluates the vanilla decay condition (the `update_bit`/`persistent_bit` states plus the radius-4 log/wood/leaves flood fill) so a cancel returns before the original spawns drops or sets air; a leaf that will not decay simply forwards to the original.

Direction mapping for piston events: the block state `facing_direction` (0 down, 1 up, 2 north, 3 south, 4 west, 5 east) is mapped to the contract `BlockFace` (0 down, 1 up, 2 north, 3 south, 4 west, 5 east) with 2↔3 and 4↔5 swapped; retract reports the opposite face. Cook and leaves events report `direction = -1`.

Both MCAPI and virtual entry points of the same explosion are hooked; a thread-local depth guard lets only the outermost call publish, so the nested entry point calls its original without emitting a second event. Cancel (`cancel != 0`) returns `false` without calling the original explosion, which suppresses the explosion and block damage.

Record (`entity_bridge.h`, aligned to the shared `HosihikariShim` ABI; all strings and `actor` are borrowed for the callback only). Each record starts with the same 112-byte version 1 prefix; new fields are appended and `size`/`version` tell the consumer which fields are present:

| Version | Size | Kinds | Notes |
| --- | --- | --- | --- |
| 1 | 112 | 10 spawn (reserved), 11 remove, 12 entity_explode, 13 block_explode | prefix unchanged |
| 2 | 192 | 14 entity_knockback, 15 entity_teleport | appends source/knockback/from/to fields |
| 3 | 240 | 16 block_cook, 17 block_piston_extend, 18 block_piston_retract, 19 leaves_decay | appends item/direction/amount fields |

Version 1 prefix:

| Offset | Size | Field | Meaning |
| --- | --- | --- | --- |
| 0 | 4 | `size` | `sizeof` of the record for this kind (112/192/240) |
| 4 | 4 | `version` | 1/2/3 |
| 8 | 4 | `kind` | kind value |
| 12 | 4 | `cancel` | in: 0; out: non-zero requests cancel |
| 16 | 8 | `actor` | borrowed `Actor*`; null for block events |
| 24 | 4 | `x` | block coordinates (`floor(position)` or block position) |
| 28 | 4 | `y` | |
| 32 | 4 | `z` | |
| 36 | 4 | `reserved` | 0 |
| 40 | 8 | `entity_id` | actor unique id for entity events; 0 for block events |
| 48 | 16 | `world` | `StringView`: `Overworld` / `Nether` / `TheEnd` (or dimension id) |
| 64 | 16 | `entity_type` | `StringView`: canonical type name (e.g. `minecraft:tnt`); empty for block events |
| 80 | 16 | `block_type` | `StringView`: block serialization name (`minecraft:stone`); empty for entity events |
| 96 | 16 | `block_states` | `StringView`: UTF-8 JSON of the block `states` compound, `"{}"` when empty; empty for entity events |

Version 2 additions (offsets 112–191):

| Offset | Size | Field | Meaning |
| --- | --- | --- | --- |
| 112 | 8 | `source_entity_id` | knockback source actor unique id; 0 when no source |
| 120 | 16 | `source_entity_type` | `StringView`: knockback source type; empty when no source |
| 136 | 4 | `knockback_x` | knockback position delta x |
| 140 | 4 | `knockback_y` | |
| 144 | 4 | `knockback_z` | |
| 148 | 4 | `from_x` | teleport: actor position/rotation before the call |
| 152 | 4 | `from_y` | |
| 156 | 4 | `from_z` | |
| 160 | 4 | `from_yaw` | degrees |
| 164 | 4 | `from_pitch` | degrees |
| 168 | 4 | `to_x` | teleport: target position (writable; read back into the original call) |
| 172 | 4 | `to_y` | |
| 176 | 4 | `to_z` | |
| 180 | 4 | `to_yaw` | readback only (teleportTo does not apply rotation) |
| 184 | 4 | `to_pitch` | readback only |

Version 3 additions (offsets 192–239):

| Offset | Size | Field | Meaning |
| --- | --- | --- | --- |
| 192 | 16 | `source_item_type` | `StringView`: cooking slot item type; empty when absent |
| 208 | 16 | `result_item_type` | `StringView`: recipe result item type; empty when absent |
| 224 | 4 | `direction` | piston contract `BlockFace`; -1 for cook/leaves or unknown |
| 228 | 4 | `source_amount` | cooking slot item count; others 0 |
| 232 | 4 | `result_amount` | recipe result count; others 0 |

`attach` returns `0` on success, `-1` for a null callback, `-2` for a different active owner, `-3` when a symbol or hook preparation fails, and `-4` when committing a patch fails (earlier patches are rolled back). `detach` restores all ten prologues in reverse order and waits up to 2 s for in-flight callbacks.

### Live probe notes (BDS 1.26.60.6 / LeviLamina 26.60.13)

Observed on the `run-1.26.60.6-ll26614` probe server. `/summon` of a pig plus `/teleport <selector> x y z` produces kind 15 with the requested target and the actor's current rotation; rewriting `to_x/y/z` moves the pig to the rewritten target, and cancelling leaves it at the origin. `/damage <target> 1 entity_attack entity <damager>` produces kind 14 with the damager's id/type and the measured delta; cancelling keeps the cow at its origin (`getPosDelta()` restored). A redstone block beside a piston fires kind 17 with the mapped facing (raw 4 → contract 5, retract 4); cancelling extend keeps the block in front and cancelling retract keeps the arm extended. Feeding a campfire slot produces kind 16 with `minecraft:beef` → `minecraft:cooked_beef` and amounts 1/1; cancelling suppresses the drop and retries while the slot stays occupied. Oak leaves placed with `update_bit=true, persistent_bit=false` and no log produce kind 19 with the leaves block type/states; cancelling keeps the block (no crash, event repeats while the leaf remains eligible).

### SpawningMobEvent (LL native, not part of this bridge)

LL publishes `SpawningMobEvent` from its `Spawner::$spawnMob` hook; `/summon` in 1.26.60.6 bypasses it, while spawner-driven spawns fire it. Verified through the generated Interop event objects: `identifier()` is an `ActorDefinitionIdentifier` whose name is readable with `hosihikari_levilamina_entity_identifier_name`; `pos()` gives the spawn position; `AsWorldEvent().blockSource()` yields a usable `BlockSource` (its `_getDimensionId()` returns 0 for Overworld once the shim's delay-load patch is present); `AsCancellable_ll__event__SpawnMobEvent_().cancel()` makes the LL hook return `nullptr`, so no mob is created (confirmed: a follow-up `kill` finds no target, and no remove event is emitted for the cancelled spawn).

## Delay-load resolution

The shim links MCAPI symbols through `bedrock_runtime_api.lib` with `/DELAYLOAD:bedrock_runtime.dll`, but the server root ships no `bedrock_runtime.dll`; without a fix the first generated wrapper call that uses an MCAPI symbol raises the delay-load error `0xC06D007E`. `delay_load.cpp` runs a static initializer when the DLL loads: it walks the module's delay-import directory, resolves every `bedrock_runtime.dll` import name through `SymbolView`, and writes the address into the delay IAT slot (`__pfnDliNotifyHook2` remains as a fallback). Deploying the rebuilt shim replaces any older copy in the carrier's host mod directory too; the host mod loads its own `Hosihikari.Binding.LeviLamina.Shim.dll`, so a stale host copy keeps failing generated wrappers even when the plugin ships a new one.
