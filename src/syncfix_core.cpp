#include "syncfix_core.h"

#include <windows.h>

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <vector>



namespace civ6syncfix {

namespace {

struct PatternDef {
    const char* name;
    size_t      targetOffset;  // offset from pattern match start to instruction to patch
    const char* hexPattern;
};


enum GameCorePatternIdx {
    kGcDmInstId8 = 0,
    kGcInstIdFix,
    kGcMIdSerialize,
    kGcDmInstIdWriteFix,
};

static const PatternDef kGameCorePatterns[kGameCorePatternCount] = {
    // 登记实例读 instId（0x97556C mov edx,[rdi+0xe8]）→ 读全局序号 g_curInstId
    {"GC_DM_InstId8", 0x0C,
     "48 8D 8F 38 01 00 00 E8 ?? ?? ?? ?? 8B 97 E8 00 00 00 48 8B 08 48 8B 01 FF 50 50"},
    // 管理器计数器读处修复（0x945B89 mov edx,[r15+0xb0] → 读全局序号，绕开所有覆盖点）— 唯一
    {"GC_InstIdFix", 0,
     "41 8B 97 B0 00 00 00 4C 89 A4 24 70 01 00 00 8D 42 01 41 89 87 B0 00 00 00"},
    // m_id 序列化（FUN_1804C4020，序列化 param_1+0x10=+0xe8 4 字节）→ 入口写 g_curInstId，让归档键读稳定序号 — 唯一
    {"GC_MIdSerialize", 0,
     "40 53 48 83 EC 50 33 C0 48 C7 44 24 20 FF FF FF FF 48 8B DA 48 89 44 24 38 48 89 44 24 40 4C 8D 41 10 48 8B 02 41 B9 04 00 00 00"},
    // 09 号登记入口（FUN_1809754f0）→ 两段 patch 修 instId 生成点（call 前存序号到 r12，return 点写回 +0xe8）— 唯一
    {"DmRegister_InstIdFix", 0,
     "48 89 5C 24 18 89 54 24 10 57 48 83 EC 20 44 0F B6 44 24 30 48 8D 54 24 38 48 8B F9 48 81 C1 D8 00 00 00 E8 48 45 95 FF"},
};

SRWLOCK g_logLock      = SRWLOCK_INIT;
SRWLOCK g_gameCoreLock = SRWLOCK_INIT;
wchar_t g_logPath[MAX_PATH * 2]{};
bool    g_logPathReady = false;

HMODULE        g_patchedGameCoreMod      = nullptr;
const uint8_t* g_patchedGameCoreSentinel = nullptr;
HMODULE        g_failedGameCoreMod       = nullptr;

std::atomic<bool> g_installAttempted{false};
std::atomic<bool> g_installSucceeded{false};


// 管理器计数器的稳定序号（替代被覆盖的 [r15+0xb0]）
static volatile uint32_t g_instIdSeq = 1;   // 从 1 起，避免 0 被当成无效
static volatile uint32_t g_curInstId = 0;   // 当前 modifier 的序号（创建时存下，登记时读，避免 g_instIdSeq 错位）






void EnsureLogPath() {
    if (g_logPathReady) return;
    wchar_t localApp[MAX_PATH]{};
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", localApp, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        _snwprintf(g_logPath, MAX_PATH * 2 - 1,
                   L"%s\\Firaxis Games\\Sid Meier's Civilization VI\\Logs\\InstIdFix.log",
                   localApp);
    } else {
        wcscpy(g_logPath, L"InstIdFix.log");
    }
    g_logPathReady = true;
}


int ParseHexByte(char hi, char lo) {
    auto v = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        return -1;
    };
    int a = v(hi), b = v(lo);
    return (a < 0 || b < 0) ? -1 : ((a << 4) | b);
}

void ParsePattern(const char* hex, std::vector<uint8_t>& bytes, std::vector<uint8_t>& mask) {
    bytes.clear();
    mask.clear();
    for (const char* p = hex; *p;) {
        while (*p == ' ' || *p == '\t') ++p;
        if (!*p) break;
        if (p[0] == '?' && p[1] == '?') {
            bytes.push_back(0);
            mask.push_back(0);
            p += 2;
        } else {
            int val = ParseHexByte(p[0], p[1]);
            bytes.push_back(static_cast<uint8_t>(val < 0 ? 0 : val));
            mask.push_back(1);
            p += 2;
        }
    }
}

int32_t ReadRel32(const uint8_t* p) {
    int32_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

// Allocate one 4 KB RWX page within +/- 1.25 GB of anchor so E9/E8/0F 85 rel32 always reaches the whole .text section.
uint8_t* AllocNearPage(uintptr_t anchor) {
    constexpr uintptr_t kGran = 0x10000;
    constexpr uintptr_t kMaxDist = 0x50000000ULL;  // 1.25 GB (< 2 GB rel32 limit)

    uintptr_t lo = (anchor > kMaxDist) ? ((anchor - kMaxDist) & ~(kGran - 1)) : kGran;
    uintptr_t hi = anchor + kMaxDist;

    // Scan upward from anchor first, then downward.
    for (int dir = 0; dir < 2; ++dir) {
        uintptr_t cur = (dir == 0) ? ((anchor + kGran) & ~(kGran - 1))
                                   : ((anchor - kGran) & ~(kGran - 1));
        while ((dir == 0 && cur < hi) || (dir == 1 && cur >= lo)) {
            MEMORY_BASIC_INFORMATION mbi{};
            if (VirtualQuery(reinterpret_cast<void*>(cur), &mbi, sizeof(mbi)) == 0) {
                break;
            }
            if (mbi.State == MEM_FREE && mbi.RegionSize >= 0x1000) {
                uintptr_t cand = (reinterpret_cast<uintptr_t>(mbi.BaseAddress) + kGran - 1) & ~(kGran - 1);
                if (cand >= lo && cand < hi) {
                    void* mem = VirtualAlloc(reinterpret_cast<void*>(cand), 0x1000,
                                             MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
                    if (mem) {
                        std::memset(mem, 0xCC, 0x1000);
                        return static_cast<uint8_t*>(mem);
                    }
                }
            }
            if (dir == 0) {
                uintptr_t next = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
                if (next <= cur) break;
                cur = next;
            } else {
                uintptr_t base = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
                if (base < kGran || base <= lo) break;
                cur = base - kGran;
            }
        }
    }
    return nullptr;
}

struct StubBuilder {
    uint8_t* base = nullptr;
    size_t   pos  = 0;
    size_t   cap  = 0;

    uint8_t* cur() const { return base + pos; }

    void align16() {
        while ((pos & 15) != 0 && pos < cap) {
            base[pos++] = 0xCC;
        }
    }

    void emitBytes(const uint8_t* src, size_t n) {
        std::memcpy(base + pos, src, n);
        pos += n;
    }

    template <size_t N>
    void emit(const uint8_t (&arr)[N]) {
        emitBytes(arr, N);
    }

    void emitU64(uint64_t v) {
        std::memcpy(base + pos, &v, sizeof(v));
        pos += sizeof(v);
    }

    void emitRel32Branch(uint8_t opcode, const uint8_t* dst) {
        base[pos++] = opcode;
        intptr_t rel = reinterpret_cast<intptr_t>(dst) - reinterpret_cast<intptr_t>(base + pos + 4);
        int32_t r32 = static_cast<int32_t>(rel);
        std::memcpy(base + pos, &r32, 4);
        pos += 4;
    }


};

bool WriteCodeBytes(uint8_t* dst, const uint8_t* src, size_t n) {
    DWORD oldProt = 0;
    if (!VirtualProtect(dst, n, PAGE_EXECUTE_READWRITE, &oldProt)) {
        return false;
    }
    std::memcpy(dst, src, n);
    DWORD dummy = 0;
    VirtualProtect(dst, n, oldProt, &dummy);
    FlushInstructionCache(GetCurrentProcess(), dst, n);
    return true;
}


bool PatchJmpRel32(uint8_t* site, size_t origLen, const uint8_t* target) {
    if (origLen < 5 || origLen > 64) return false;
    uint8_t buf[64];
    buf[0] = 0xE9;
    intptr_t rel = reinterpret_cast<intptr_t>(target) - reinterpret_cast<intptr_t>(site + 5);
    if (rel < INT32_MIN || rel > INT32_MAX) return false;
    int32_t r32 = static_cast<int32_t>(rel);
    std::memcpy(buf + 1, &r32, 4);
    for (size_t i = 5; i < origLen; ++i) buf[i] = 0x90;
    return WriteCodeBytes(site, buf, origLen);
}




bool GetExeTextSection(HMODULE exeMod, uint8_t** outBase, size_t* outSize) {
    auto* base = reinterpret_cast<uint8_t*>(exeMod);
    auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;
    const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
        if (std::memcmp(sec[i].Name, ".text", 5) == 0) {
            *outBase = base + sec[i].VirtualAddress;
            *outSize = sec[i].Misc.VirtualSize ? sec[i].Misc.VirtualSize : sec[i].SizeOfRawData;
            return true;
        }
    }
    return false;
}

}  // namespace


const char* GameCorePatternName(int index) {
    if (index < 0 || index >= kGameCorePatternCount) return "invalid";
    return kGameCorePatterns[index].name;
}



void LogInfo(const char* fmt, ...) {
    AcquireSRWLockExclusive(&g_logLock);
    EnsureLogPath();

    SYSTEMTIME st{};
    GetLocalTime(&st);

    FILE* f = _wfopen(g_logPath, L"a");
    if (f) {
        fprintf(f, "[%04u-%02u-%02u %02u:%02u:%02u.%03u] [InstIdFix] ",
                st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
        va_list ap;
        va_start(ap, fmt);
        vfprintf(f, fmt, ap);
        va_end(ap);
        fputc('\n', f);
        fclose(f);
    }
    ReleaseSRWLockExclusive(&g_logLock);
}




bool ScanGameCoreTextSection(const uint8_t* textBase, size_t textSize, GameCoreTargets* out) {
    *out = GameCoreTargets{};
    out->textBase = textBase;
    out->textSize = textSize;

    std::vector<uint8_t> patBytes;
    std::vector<uint8_t> patMask;

    for (int p = 0; p < kGameCorePatternCount; ++p) {
        ParsePattern(kGameCorePatterns[p].hexPattern, patBytes, patMask);
        const size_t plen = patBytes.size();
        if (plen == 0 || plen > textSize) continue;

        size_t anchor = 0;
        while (anchor < plen && patMask[anchor] == 0) ++anchor;
        const uint8_t anchorByte = patBytes[anchor];

        int count = 0;
        size_t firstHit = 0;
        const size_t limit = textSize - plen;
        for (size_t i = 0; i <= limit; ++i) {
            if (textBase[i + anchor] != anchorByte) continue;
            bool match = true;
            for (size_t j = 0; j < plen; ++j) {
                if (patMask[j] && textBase[i + j] != patBytes[j]) {
                    match = false;
                    break;
                }
            }
            if (match) {
                if (count == 0) firstHit = i + kGameCorePatterns[p].targetOffset;
                ++count;
            }
        }
        out->matchCounts[p] = count;
        if (count == 1) {
            out->found[p] = true;
            out->offsets[p] = firstHit;
            out->matchedCount++;
        }
    }

    if (out->matchedCount != kGameCorePatternCount) {
        return false;
    }


    return true;
}

bool InstallGameCoreFixesIfNeeded() {
    AcquireSRWLockExclusive(&g_gameCoreLock);

    HMODULE gcMod = GetModuleHandleW(L"GameCore_XP2_FinalRelease.dll");
    if (!gcMod) {
        ReleaseSRWLockExclusive(&g_gameCoreLock);
        return false;
    }

    // Fast path: same HMODULE and our in-place sentinel byte (0xE9 at MIdSerialize jmp) is still patched.
    // If Civ6 unloaded and reloaded a fresh GameCore_XP2_FinalRelease.dll even at the exact same base,
    // the sentinel byte reverts to 0x40 and we cleanly re-apply the instId fixes!
    if (gcMod == g_patchedGameCoreMod && g_patchedGameCoreSentinel && *g_patchedGameCoreSentinel == 0xE9) {
        ReleaseSRWLockExclusive(&g_gameCoreLock);
        return true;
    }

    uint8_t* textBase = nullptr;
    size_t textSize = 0;
    if (!GetExeTextSection(gcMod, &textBase, &textSize)) {
        if (g_failedGameCoreMod != gcMod) {
            g_failedGameCoreMod = gcMod;
            LogInfo("WARNING: Could not locate .text section of GameCore_XP2_FinalRelease.dll (%p).", gcMod);
        }
        ReleaseSRWLockExclusive(&g_gameCoreLock);
        return false;
    }

    GameCoreTargets gcr{};
    if (!ScanGameCoreTextSection(textBase, textSize, &gcr)) {
        if (g_failedGameCoreMod != gcMod) {
            g_failedGameCoreMod = gcMod;
            LogInfo("WARNING: GameCore_XP2_FinalRelease.dll (%p) signatures did not match (%d/%d). "
                    "Another core-fix mod (such as Civ6CoreFix/3823991616) may already be loaded; skipping GameCore fixes safely.",
                    gcMod, gcr.matchedCount, kGameCorePatternCount);
            for (int i = 0; i < kGameCorePatternCount; ++i) {
                if (!gcr.found[i]) {
                    LogInfo("  GC MISSING/AMBIGUOUS: %s (matches=%d)", GameCorePatternName(i), gcr.matchCounts[i]);
                }
            }
        }
        ReleaseSRWLockExclusive(&g_gameCoreLock);
        return false;
    }

    uint8_t* stubPage = AllocNearPage(reinterpret_cast<uintptr_t>(textBase + textSize / 2));
    if (!stubPage) {
        if (g_failedGameCoreMod != gcMod) {
            g_failedGameCoreMod = gcMod;
            LogInfo("ERROR: Failed to allocate near trampoline page for GameCore_XP2_FinalRelease.dll (%p).", gcMod);
        }
        ReleaseSRWLockExclusive(&g_gameCoreLock);
        return false;
    }

    StubBuilder sb{stubPage, 0, 0x1000};
#define LOG_STUB(name) LogInfo("STUB_OFF: %s @ +0x%zX", name, sb.pos)

    // 13) 登记实例读 instId（0x97556C mov edx,[rdi+0xe8]）→ 读全局序号 g_curInstId
    sb.align16();
    const uint8_t* stubInstId8 = sb.cur();
    LOG_STUB("InstId8");
    {
        const uint8_t* site = textBase + gcr.offsets[kGcDmInstId8];  // 已含 targetOffset 0x0C
        const uint8_t fix1[] = {
            0x8B, 0x97, 0xE8, 0x00, 0x00, 0x00,  // mov edx, [rdi+0xe8]  (偷的字节)
            0x49, 0xBA,                            // mov r10, imm64（&g_curInstId）
        };
        const uint8_t fix2[] = {
            0x41, 0x8B, 0x12,                      // mov edx, [r10]（edx = g_curInstId，覆盖被污染 +0xe8）
        };
        sb.emit(fix1);
        sb.emitU64(reinterpret_cast<uint64_t>(&g_curInstId));
        sb.emit(fix2);
        sb.emitRel32Branch(0xE9, site + 6);
    }


    // 16) 管理器计数器读处修复：0x945B89 mov edx,[r15+0xb0] → 读全局序号
    sb.align16();
    const uint8_t* stubInstIdFix = sb.cur();
    LOG_STUB("InstIdFix");
    {
        const uint8_t* site = textBase + gcr.offsets[kGcInstIdFix];  // = 0x945B89
        const uint8_t code1[] = { 0x48, 0xB8 };  // mov rax, imm64（&g_instIdSeq）
        const uint8_t code2[] = {
            0x8B, 0x10,  // mov edx, [rax]（读 g_instIdSeq）
            0x49, 0xBA,  // mov r10, imm64（&g_curInstId）
        };
        const uint8_t code3[] = {
            0x41, 0x89, 0x12,  // mov [r10], edx（g_curInstId = 当前序号）
            0xF0, 0xFF, 0x00,  // lock inc dword [rax]（线程安全自增）
        };
        sb.emit(code1);
        sb.emitU64(reinterpret_cast<uint64_t>(&g_instIdSeq));
        sb.emit(code2);
        sb.emitU64(reinterpret_cast<uint64_t>(&g_curInstId));
        sb.emit(code3);
        sb.emitRel32Branch(0xE9, site + 7);  // jmp 0x945B90
    }

    // 17) m_id 序列化（93 号 FUN_1804C4020）：入口写 +0xe8 = g_curInstId，让归档键读稳定序号
    sb.align16();
    const uint8_t* stubMIdSerialize = sb.cur();
    LOG_STUB("MIdSerialize");
    {
        const uint8_t* site = textBase + gcr.offsets[kGcMIdSerialize];  // = 0x4C4020
        const uint8_t code1[] = {
            0x49, 0xBA,  // mov r10, imm64（&g_curInstId）
        };
        const uint8_t code2[] = {
            0x41, 0x8B, 0x02,  // mov eax, [r10]（eax = g_curInstId）
            0x89, 0x41, 0x10,  // mov [rcx+0x10], eax（+0xe8 = g_curInstId）
        };
        sb.emitBytes(site, 6);  // 偷的字节：push rbx + sub rsp,0x50
        sb.emit(code1);
        sb.emitU64(reinterpret_cast<uint64_t>(&g_curInstId));
        sb.emit(code2);
        sb.emitRel32Branch(0xE9, site + 6);  // jmp 0x4C4026
    }

    // 21) instId 生成点修复 Patch A：call FUN_1802c9a60 前存序号到 r12（callee-saved，跨 call 保留）
    sb.align16();
    const uint8_t* stubInstIdSave = sb.cur();
    LOG_STUB("InstIdSave");
    {
        const uint8_t* site = textBase + gcr.offsets[kGcDmInstIdWriteFix] + 28;  // = 0x97550C（add rcx,0xd8）
        const uint8_t fix[] = {
            0x41, 0x52,                                // push r12（保存 callee-saved，跨 call 不破坏）
            0x48, 0x83, 0xEC, 0x08,                    // sub rsp, 0x8（对齐，rsp = S-0x40，%16=0）
            0x44, 0x8B, 0x64, 0x24, 0x48,              // mov r12d, [rsp+0x48]（= prologue 存的序号，非 edx——edx 已被 lea rdx 改成地址）
            0x48, 0x81, 0xC1, 0xD8, 0x00, 0x00, 0x00,  // add rcx, 0xd8（重放）
        };
        sb.emit(fix);
        sb.emitRel32Branch(0xE9, site + 7);             // jmp 0x975513（call）
    }

    // 22) instId 生成点修复 Patch B：return 点写回 +0xe8 = r12d + 验证日志
    sb.align16();
    const uint8_t* stubInstIdWrite = sb.cur();
    LOG_STUB("InstIdWrite");
    {
        const uint8_t* site = textBase + gcr.offsets[kGcDmInstIdWriteFix] + 40;  // = 0x975518（or eax,-1）
        const uint8_t core[] = {
            0x44, 0x89, 0xA7, 0xE8, 0x00, 0x00, 0x00,  // mov [rdi+0xe8], r12d（写回序号）
            0x48, 0x83, 0xC4, 0x08,                    // add rsp, 0x8（恢复 Patch A 的 sub 0x8）
            0x41, 0x5A,                                // pop r12（恢复 callee-saved r12）
            0x83, 0xC8, 0xFF,                          // or eax, -1（重放①）
            0x48, 0x8D, 0x4F, 0x48,                    // lea rcx, [rdi+0x48]（重放②）
            0x66, 0x89, 0x44, 0x24, 0x30,              // mov [rsp+0x30], ax（重放③）
            0xB8, 0x45, 0x00, 0x00, 0x00,              // mov eax, 0x45（重放④）
            0x66, 0x89, 0x44, 0x24, 0x32,              // mov [rsp+0x32], ax（重放⑤）
        };
        sb.emit(core);
        sb.emitRel32Branch(0xE9, site + 22);            // jmp 0x97552E
    }

    DWORD oldStubProt = 0;
    VirtualProtect(stubPage, 0x1000, PAGE_EXECUTE_READ, &oldStubProt);
    FlushInstructionCache(GetCurrentProcess(), stubPage, 0x1000);


    bool ok = true;
    ok &= PatchJmpRel32(textBase + gcr.offsets[kGcDmInstId8], 6, stubInstId8);
    ok &= PatchJmpRel32(textBase + gcr.offsets[kGcInstIdFix], 7, stubInstIdFix);
    ok &= PatchJmpRel32(textBase + gcr.offsets[kGcMIdSerialize], 6, stubMIdSerialize);
    ok &= PatchJmpRel32(textBase + gcr.offsets[kGcDmInstIdWriteFix] + 28, 7,  stubInstIdSave);
    ok &= PatchJmpRel32(textBase + gcr.offsets[kGcDmInstIdWriteFix] + 40, 22, stubInstIdWrite);

    if (ok) {
        g_patchedGameCoreMod = gcMod;
        g_patchedGameCoreSentinel = textBase + gcr.offsets[kGcMIdSerialize];
        g_failedGameCoreMod = nullptr;
        LogInfo("SUCCESS: instId read-bypass + write-fix installed @ %p (trampolines=%zu bytes @ %p).",
                gcMod, sb.pos, stubPage);
    } else {
        LogInfo("ERROR: One or more GameCore_XP2 patch writes failed @ %p!", gcMod);
    }

    ReleaseSRWLockExclusive(&g_gameCoreLock);
    return ok;
}

bool InstallSyncFixOnce() {
    // Process-wide environment guard prevents duplicate EXE patching if both C6SE and GameCore DLLs exist.
    if (g_installAttempted.exchange(true)) {
        InstallGameCoreFixesIfNeeded();
        return g_installSucceeded.load();
    }
    wchar_t envBuf[8]{};
    if (GetEnvironmentVariableW(L"CIV6_SYNCFIX_V1_ACTIVE", envBuf, 8) > 0) {
        LogInfo("Already active in this process (CIV6_SYNCFIX_V1_ACTIVE=1). Skipping EXE re-patch.");
        g_installSucceeded.store(true);
        InstallGameCoreFixesIfNeeded();
        return true;
    }

    // ==== instId-only 版：不装 EXE 同步 64 位化补丁（与"64 位化 mod"兼容），只装 GameCore instId 读写闭环 ====
    g_installSucceeded.store(true);
    InstallGameCoreFixesIfNeeded();
    return true;
}

}  // namespace civ6syncfix
