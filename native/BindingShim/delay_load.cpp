// Delay-load resolution for the carrier's bedrock_runtime.dll surface.
//
// The shim links MCAPI symbols through bedrock_runtime_api.lib with
// /DELAYLOAD:bedrock_runtime.dll, but the server root ships no such DLL. At load time the
// delay-import IAT slots are filled through LeviLamina's SymbolView database, and the delay
// helper hook covers any slot that could not be resolved during module initialization.

#include <cstddef>
#include <cstdint>
#include <cstring>

#include <windows.h>
#define DELAYIMP_INSECURE_WRITABLE_HOOKS
#include <delayimp.h>

namespace {

extern "C" void* hs_ll_symbol_resolve(void const* symbolView, bool disableErrorOutput)
    __asm__("?resolve@SymbolView@memory@ll@@QEBAPEAX_N@Z");

struct HsSymbolView {
    char const* data;
    std::size_t size;
};

void* resolve_symbol(char const* name)
{
    HsSymbolView view{name, std::strlen(name)};
    return hs_ll_symbol_resolve(&view, true);
}

void patch_delay_imports(HMODULE module)
{
    if (module == nullptr) {
        return;
    }
    auto* const base = reinterpret_cast<std::uint8_t*>(module);
    auto* const dos  = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) {
        return;
    }
    auto* const nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) {
        return;
    }
    auto const& directory =
        nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT];
    if (directory.VirtualAddress == 0 || directory.Size == 0) {
        return;
    }
    auto* descriptor = reinterpret_cast<ImgDelayDescr*>(base + directory.VirtualAddress);
    for (; descriptor->rvaDLLName != 0; ++descriptor) {
        if ((descriptor->grAttrs & 1) == 0) {
            continue;
        }
        char const* const dll = reinterpret_cast<char const*>(base + descriptor->rvaDLLName);
        if (::_stricmp(dll, "bedrock_runtime.dll") != 0) {
            continue;
        }
        if (descriptor->rvaINT == 0 || descriptor->rvaIAT == 0) {
            continue;
        }
        auto* names = reinterpret_cast<IMAGE_THUNK_DATA64*>(base + descriptor->rvaINT);
        auto* slots = reinterpret_cast<IMAGE_THUNK_DATA64*>(base + descriptor->rvaIAT);
        for (; names->u1.AddressOfData != 0; ++names, ++slots) {
            if ((names->u1.Ordinal & IMAGE_ORDINAL_FLAG64) != 0) {
                continue;
            }
            auto* const import = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(
                base + (names->u1.AddressOfData & 0x7fffffffULL)
            );
            char const* const name = reinterpret_cast<char const*>(import->Name);
            void* const       resolved = resolve_symbol(name);
            if (resolved == nullptr) {
                continue;
            }
            DWORD old = 0;
            if (::VirtualProtect(&slots->u1.Function, sizeof(void*), PAGE_READWRITE, &old) != 0) {
                slots->u1.Function = reinterpret_cast<ULONG_PTR>(resolved);
                ::VirtualProtect(&slots->u1.Function, sizeof(void*), old, &old);
            }
        }
    }
}

FARPROC WINAPI hs_delayHook(unsigned notify, PDelayLoadInfo info)
{
    if (info == nullptr) {
        return nullptr;
    }
    if (notify == dliNotePreLoadLibrary) {
        if (info->szDll != nullptr && ::_stricmp(info->szDll, "bedrock_runtime.dll") == 0) {
            return reinterpret_cast<FARPROC>(::GetModuleHandleW(nullptr));
        }
        return nullptr;
    }
    if (notify == dliNotePreGetProcAddress && info->dlp.szProcName != nullptr) {
        if (void* const resolved = resolve_symbol(info->dlp.szProcName)) {
            return reinterpret_cast<FARPROC>(resolved);
        }
    }
    return nullptr;
}

struct DelayImportInitializer {
    DelayImportInitializer()
    {
        HMODULE module = nullptr;
        if (::GetModuleHandleExW(
                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS
                    | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCWSTR>(&hs_delayHook),
                &module
            )
            != 0) {
            patch_delay_imports(module);
        }
    }
};

DelayImportInitializer const g_delayImportInitializer{};

}  // namespace

extern "C" PfnDliHook __pfnDliNotifyHook2 = hs_delayHook;
