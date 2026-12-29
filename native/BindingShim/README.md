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
build.ps1                                      clang-cl build against LL + fmt
```

Generated sources are produced by `HosihikariProjection/BindingGenerator` with `--native-root --link-carrier` and committed here; `scripts/regenerate.ps1` and `scripts/verify_generated.py` maintain the integration.

## Status

The committed carrier-linked v1 table has 9,111 functions. `build.ps1` compiles it with clang-cl against `LeviLamina.lib`, fmt, and the prelinked Bedrock runtime import library, and links the hand-written `inline_hook.cpp` and `drop_bridge.cpp` objects into the same `Hosihikari.Binding.LeviLamina.Shim.dll` (no table function or exported table count changes). The generator's smoke tests exercise string construction, string results, field access, opaque parameters, out-of-line methods, and lifecycle calls. `scripts/run-runtime-smoke.ps1` loads the shim inside BDS 1.26.51.1 with LeviLamina 26.51.9 and validates out-of-line `ll::Error` calls plus the exception boundary. Director factories are emitted into the same table for eligible callback interfaces; `ListenerBase` is exercised end-to-end through `EventBus`, and an `IPacketHandler` director is registered with `PacketRegistrar`.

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
