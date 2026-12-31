// UnlimitedSummons v1.0.0
// Target: Skyrim Special Edition / Anniversary Edition 1.7.104.0 only.
//
// Design:
//   Vanilla function ID 40056 (RVA 0x72A370) enforces the commanded-actor limit:
//     - reads iMaxSummonedCreatures (global RVA 0x20AB840, default 1)
//     - applies Perk Entry Point 0x44 ("Mod Commanded Actor Limit", e.g. Twin Souls)
//     - if commanded-count exceeds the limit, dispels the oldest commanded actors
//     - finally registers the new commanded actor at RVA 0x72A53C..0x72A591
//
//   This plugin does NOT modify the global setting, any record, or any perk.
//   It hooks the single call site of ID 40056 (ID 39950 + 0x12B = RVA 0x726E0B)
//   to remember the AIProcess pointer of a call made by the player (arg3 Actor*
//   compared against the engine PlayerCharacter singleton at RVA 0x3230778).
//
//   A small code cave patched over the conditional jump at RVA 0x72A49F
//   (ID 40056 + 0x12F, "jle 0x72A53C") checks whether the current AIProcess
//   equals the remembered player process. For the player it jumps straight to
//   the original registration tail at 0x72A53C, skipping only the dispel loop.
//   For every other caster the original test/jle/loop behavior is reproduced.
//   Registration of the newly summoned actor is therefore always preserved.

#include <windows.h>

#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace {

constexpr wchar_t kLogFileName[] = L"UnlimitedSummons.log";
constexpr const char* kPluginNameA = "UnlimitedSummons";
constexpr uint32_t kPluginVersion = 0x01000000u;   // 1.0.0.0
constexpr uint32_t kRuntimeVersion = 0x01070680u;  // 1.7.104.0

// --- Verified Skyrim AE 1.7.104.0 RVAs (relative to SkyrimSE.exe base) ---
constexpr uintptr_t kLimitFunctionRva = 0x72A370;      // Address Library ID 40056
constexpr uintptr_t kCallSiteRva = 0x726E0B;           // ID 39950 + 0x12B: call ID 40056
constexpr uintptr_t kDispelBranchRva = 0x72A49F;       // ID 40056 + 0x12F: jle 0x72A53C
constexpr uintptr_t kDispelLoopEntryRva = 0x72A4A5;    // target when dispel loop runs
constexpr uintptr_t kRegisterTailRva = 0x72A53C;       // target when dispel loop is skipped
constexpr uintptr_t kPlayerSingletonRva = 0x3230778;  // Address Library ID 403521 (PlayerCharacter*)

// Verified machine-code context. Any mismatch aborts installation (fail-closed).
constexpr uint8_t kExpectedLimitPrologue[] = {
    0x40, 0x57, 0x48, 0x83, 0xEC, 0x40, 0x48, 0xC7,
    0x44, 0x24, 0x20, 0xFE, 0xFF, 0xFF, 0xFF};
constexpr uint8_t kExpectedCallSite[] = {0xE8, 0x60, 0x35, 0x00, 0x00, 0x90};
constexpr uint8_t kExpectedBranch[] = {0x0F, 0x8E, 0x97, 0x00, 0x00, 0x00};

constexpr size_t kNearAllocSize = 0x1000;
constexpr size_t kCallRelayOffset = 0x00;
constexpr size_t kBranchCaveOffset = 0x20;

uintptr_t g_exeBase = 0;
HMODULE g_thisModule = nullptr;
std::atomic<void*> g_playerProcess{nullptr};
std::atomic<bool> g_logOpened{false};
FILE* g_logFile = nullptr;

using LimitFunction = void(__fastcall*)(void* aiProcess, void* controller, void* actor);
LimitFunction g_originalLimitFunction = nullptr;

void Log(const char* fmt, ...) noexcept
{
    if (!g_logOpened.exchange(true, std::memory_order_acq_rel)) {
        wchar_t modulePath[MAX_PATH]{};
        if (g_thisModule && GetModuleFileNameW(g_thisModule, modulePath, MAX_PATH) > 0) {
            wchar_t* slash = wcsrchr(modulePath, L'\\');
            if (slash) {
                slash[1] = L'\0';
                wchar_t logPath[MAX_PATH]{};
                _snwprintf_s(logPath, _countof(logPath), _TRUNCATE, L"%s%s", modulePath, kLogFileName);
                FILE* fp = nullptr;
                if (_wfopen_s(&fp, logPath, L"w, ccs=UTF-8") == 0) {
                    g_logFile = fp;
                }
            }
        }
    }
    if (!g_logFile) {
        return;
    }
    std::va_list args;
    va_start(args, fmt);
    std::vfprintf(g_logFile, fmt, args);
    va_end(args);
    std::fputc('\n', g_logFile);
    std::fflush(g_logFile);
}

bool BytesEqual(const void* ptr, const uint8_t* expected, size_t size) noexcept
{
    return std::memcmp(ptr, expected, size) == 0;
}

bool WriteCode(void* addr, const void* data, size_t size, const char* what) noexcept
{
    DWORD oldProtect = 0;
    if (!VirtualProtect(addr, size, PAGE_EXECUTE_READWRITE, &oldProtect)) {
        Log("[error] VirtualProtect(RWX) failed for %s: %lu", what, GetLastError());
        return false;
    }

    std::memcpy(addr, data, size);
    FlushInstructionCache(GetCurrentProcess(), addr, size);

    DWORD restoreProtect = 0;
    if (!VirtualProtect(addr, size, oldProtect, &restoreProtect)) {
        Log("[error] VirtualProtect(restore) failed for %s: %lu", what, GetLastError());
        return false;
    }
    return true;
}

uintptr_t AlignUp(uintptr_t value, uintptr_t alignment) noexcept
{
    return (value + alignment - 1) & ~(alignment - 1);
}

void* AllocateNear(uintptr_t anchor, size_t size) noexcept
{
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    const uintptr_t gran = si.dwAllocationGranularity ? si.dwAllocationGranularity : 0x10000;
    const uintptr_t span = 0x5E000000ULL;  // stay well inside +/-2 GiB for rel32 jumps
    const uintptr_t skip = 0x04000000ULL;  // skip the executable image itself

    auto tryScan = [&](uintptr_t start, uintptr_t end, int direction) -> void* {
        uintptr_t addr = AlignUp(start, gran);
        while (direction > 0 ? addr < end : addr > end) {
            MEMORY_BASIC_INFORMATION mbi{};
            if (!VirtualQuery(reinterpret_cast<LPCVOID>(addr), &mbi, sizeof(mbi))) {
                break;
            }
            const uintptr_t regionBase = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
            const uintptr_t regionEnd = regionBase + mbi.RegionSize;
            if (mbi.State == MEM_FREE) {
                const uintptr_t candidate = AlignUp(regionBase, gran);
                if (candidate + size <= regionEnd && candidate != 0) {
                    void* mem = VirtualAlloc(reinterpret_cast<LPVOID>(candidate), size,
                                             MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
                    if (mem) {
                        return mem;
                    }
                }
            }
            if (direction > 0) {
                if (regionEnd <= addr) {
                    break;
                }
                addr = regionEnd;
            } else {
                if (regionBase >= addr) {
                    break;
                }
                addr = regionBase;
            }
        }
        return nullptr;
    };

    if (void* p = tryScan(anchor + skip, anchor + span, +1)) {
        return p;
    }
    if (anchor > span) {
        if (void* p = tryScan(anchor - skip, anchor - span, -1)) {
            return p;
        }
    }
    return nullptr;
}

void EmitMovRaxImm64(uint8_t*& p, uint64_t value) noexcept
{
    *p++ = 0x48;
    *p++ = 0xB8;
    std::memcpy(p, &value, sizeof(value));
    p += sizeof(value);
}

void EmitJmpRax(uint8_t*& p) noexcept
{
    *p++ = 0xFF;
    *p++ = 0xE0;
}

// Called through the relocated call site (ID 39950 + 0x12B).
// Native arguments on Windows x64: rcx=AIProcess*, rdx=controller*, r8=Actor* caster.
void __fastcall HookedCommandedActorLimit(void* aiProcess, void* controller, void* actor) noexcept
{
    void* player = nullptr;
    if (g_exeBase) {
        player = *reinterpret_cast<void* const volatile*>(g_exeBase + kPlayerSingletonRva);
    }

    const bool isPlayer = (player != nullptr && actor == player && aiProcess != nullptr);
    void* previousPlayerProcess = nullptr;
    if (isPlayer) {
        previousPlayerProcess = g_playerProcess.exchange(aiProcess, std::memory_order_acq_rel);
    }

    // Always execute the original function so duplicate checks and the
    // registration tail at 0x72A53C remain untouched. Only the branch cave
    // skips the dispel loop, and only while rbp (AIProcess*) matches
    // g_playerProcess, which is set exclusively around this player call.
    g_originalLimitFunction(aiProcess, controller, actor);

    if (isPlayer) {
        g_playerProcess.store(previousPlayerProcess, std::memory_order_release);
    }
}

bool ValidateAndPatch() noexcept
{
    HMODULE exeModule = GetModuleHandleW(nullptr);
    if (!exeModule) {
        Log("[error] GetModuleHandleW(nullptr) failed: %lu", GetLastError());
        return false;
    }
    g_exeBase = reinterpret_cast<uintptr_t>(exeModule);
    Log("[info] UnlimitedSummons v1.0.0 (target 1.7.104.0)");
    Log("[info] SkyrimSE.exe base = 0x%llX", static_cast<unsigned long long>(g_exeBase));

    const void* limitPrologue = reinterpret_cast<const void*>(g_exeBase + kLimitFunctionRva);
    const void* callSite = reinterpret_cast<const void*>(g_exeBase + kCallSiteRva);
    const void* dispelBranch = reinterpret_cast<const void*>(g_exeBase + kDispelBranchRva);

    if (!BytesEqual(limitPrologue, kExpectedLimitPrologue, sizeof(kExpectedLimitPrologue))) {
        Log("[error] ID 40056 prologue mismatch at RVA 0x%llX; refusing to patch",
            static_cast<unsigned long long>(kLimitFunctionRva));
        return false;
    }
    if (!BytesEqual(callSite, kExpectedCallSite, sizeof(kExpectedCallSite))) {
        Log("[error] call site mismatch at RVA 0x%llX; refusing to patch",
            static_cast<unsigned long long>(kCallSiteRva));
        return false;
    }
    if (!BytesEqual(dispelBranch, kExpectedBranch, sizeof(kExpectedBranch))) {
        Log("[error] dispel branch mismatch at RVA 0x%llX; refusing to patch",
            static_cast<unsigned long long>(kDispelBranchRva));
        return false;
    }

    uint8_t* nearMem = static_cast<uint8_t*>(AllocateNear(g_exeBase, kNearAllocSize));
    if (!nearMem) {
        Log("[error] failed to allocate executable memory within +/-2 GiB of SkyrimSE.exe");
        return false;
    }
    Log("[info] near code page = 0x%llX", static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(nearMem)));

    uint8_t* const callRelay = nearMem + kCallRelayOffset;
    uint8_t* const branchCave = nearMem + kBranchCaveOffset;

    // call relay: mov rax, HookedCommandedActorLimit ; jmp rax
    {
        uint8_t* p = callRelay;
        EmitMovRaxImm64(p, reinterpret_cast<uint64_t>(&HookedCommandedActorLimit));
        EmitJmpRax(p);
    }

    // branch cave:
    //   mov rax, &g_playerProcess
    //   cmp rbp, qword ptr [rax]
    //   je  skip_dispel
    //   test esi, esi
    //   jle skip_dispel
    //   mov rax, (base + kDispelLoopEntryRva) ; jmp rax
    // skip_dispel:
    //   mov rax, (base + kRegisterTailRva) ; jmp rax
    {
        uint8_t* p = branchCave;
        EmitMovRaxImm64(p, reinterpret_cast<uint64_t>(&g_playerProcess));
        *p++ = 0x48; *p++ = 0x3B; *p++ = 0x28;  // cmp rbp, [rax]
        *p++ = 0x74; *p++ = 0x10;                // je +0x10 -> skip_dispel
        *p++ = 0x85; *p++ = 0xF6;                // test esi, esi
        *p++ = 0x7E; *p++ = 0x0C;                // jle +0x0C -> skip_dispel
        EmitMovRaxImm64(p, static_cast<uint64_t>(g_exeBase + kDispelLoopEntryRva));
        EmitJmpRax(p);
        EmitMovRaxImm64(p, static_cast<uint64_t>(g_exeBase + kRegisterTailRva));
        EmitJmpRax(p);
        Log("[info] branch cave size = %zu bytes", static_cast<size_t>(p - branchCave));
    }

    // Ensure both patched relative branches stay in rel32 range.
    const intptr_t callRel = static_cast<intptr_t>(reinterpret_cast<uintptr_t>(callRelay)) -
                             static_cast<intptr_t>(g_exeBase + kCallSiteRva + 5);
    const intptr_t branchRel = static_cast<intptr_t>(reinterpret_cast<uintptr_t>(branchCave)) -
                               static_cast<intptr_t>(g_exeBase + kDispelBranchRva + 5);
    if (callRel < INT32_MIN || callRel > INT32_MAX || branchRel < INT32_MIN || branchRel > INT32_MAX) {
        Log("[error] near allocation out of rel32 range (call=%lld branch=%lld)",
            static_cast<long long>(callRel), static_cast<long long>(branchRel));
        return false;
    }

    g_originalLimitFunction = reinterpret_cast<LimitFunction>(g_exeBase + kLimitFunctionRva);

    uint8_t branchPatch[6]{};
    branchPatch[0] = 0xE9;
    const int32_t branchRel32 = static_cast<int32_t>(branchRel);
    std::memcpy(&branchPatch[1], &branchRel32, 4);
    branchPatch[5] = 0x90;

    uint8_t callPatch[5]{};
    callPatch[0] = 0xE8;
    const int32_t callRel32 = static_cast<int32_t>(callRel);
    std::memcpy(&callPatch[1], &callRel32, 4);

    // Install branch cave first; on failure restore it. The call site patch is
    // applied last so the thunk is never reachable before the cave exists.
    if (!WriteCode(const_cast<void*>(dispelBranch), branchPatch, sizeof(branchPatch), "dispel branch")) {
        return false;
    }
    if (!WriteCode(const_cast<void*>(callSite), callPatch, sizeof(callPatch), "limit call site")) {
        Log("[warn] restoring original dispel branch after call-site patch failure");
        WriteCode(const_cast<void*>(dispelBranch), kExpectedBranch, sizeof(kExpectedBranch), "dispel branch rollback");
        return false;
    }

    Log("[info] call site patched: RVA 0x%llX -> relay 0x%llX",
        static_cast<unsigned long long>(kCallSiteRva), static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(callRelay)));
    Log("[info] dispel branch patched: RVA 0x%llX -> cave 0x%llX",
        static_cast<unsigned long long>(kDispelBranchRva), static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(branchCave)));
    Log("[info] player singleton pointer slot = 0x%llX",
        static_cast<unsigned long long>(g_exeBase + kPlayerSingletonRva));
    Log("[info] install OK");
    return true;
}

// --- SKSE plugin declaration (layout matches SKSE's PluginVersionData, size 0x350) ---
struct PluginVersionData
{
    uint32_t dataVersion;
    uint32_t pluginVersion;
    char pluginName[256];
    char author[256];
    char supportEmail[252];
    uint8_t noStructUse : 1;
    uint8_t padding1 : 7;
    uint8_t padding2;
    uint16_t padding3;
    uint8_t addressLibrary : 1;
    uint8_t sigScanning : 1;
    uint8_t structsPost629 : 1;
    uint8_t padding4 : 5;
    uint8_t padding5;
    uint16_t padding6;
    uint32_t compatibleVersions[16];
    uint32_t xseMinimum;
};
static_assert(sizeof(PluginVersionData) == 0x350, "SKSE PluginVersionData layout mismatch");
static_assert(offsetof(PluginVersionData, pluginName) == 0x008, "pluginName offset");
static_assert(offsetof(PluginVersionData, compatibleVersions) == 0x30C, "compatibleVersions offset");
static_assert(offsetof(PluginVersionData, xseMinimum) == 0x34C, "xseMinimum offset");

constexpr PluginVersionData MakePluginVersionData() noexcept
{
    PluginVersionData data{};
    data.dataVersion = 1;
    data.pluginVersion = kPluginVersion;
    constexpr const char* name = "UnlimitedSummons";
    constexpr const char* author = "SkyrimAI";
    for (size_t i = 0; i < sizeof(data.pluginName) && name[i] != '\0'; ++i) {
        data.pluginName[i] = name[i];
    }
    for (size_t i = 0; i < sizeof(data.author) && author[i] != '\0'; ++i) {
        data.author[i] = author[i];
    }
    data.noStructUse = false;
    data.addressLibrary = false;
    data.sigScanning = false;
    data.structsPost629 = true;
    data.compatibleVersions[0] = kRuntimeVersion;
    data.xseMinimum = 0;
    return data;
}

struct PluginInfo
{
    uint32_t infoVersion;
    const char* name;
    uint32_t version;
};

}  // namespace

extern "C" __declspec(dllexport) constinit PluginVersionData SKSEPlugin_Version = MakePluginVersionData();

extern "C" __declspec(dllexport) bool SKSEPlugin_Query(void* /*skseInterface*/, PluginInfo* info)
{
    if (!info) {
        return false;
    }
    info->infoVersion = 1;
    info->name = kPluginNameA;
    info->version = kPluginVersion;
    return true;
}

extern "C" __declspec(dllexport) bool SKSEPlugin_Load(const void* /*skseLoadInterface*/)
{
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                            reinterpret_cast<LPCWSTR>(&SKSEPlugin_Load), &g_thisModule)) {
        g_thisModule = nullptr;
    }
    return ValidateAndPatch();
}
