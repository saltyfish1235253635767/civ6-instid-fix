#include "syncfix_core.h"
#include "forward_exports.h"

#include <windows.h>

#include <cstdio>
#include <cwchar>

// ============================================================================
// GameCore proxy（独立加载入口）
// - 本 DLL 编译为 GameCore_XP2_InstIdFix_FinalRelease.dll；Config/InstIdFix_Config.sql 把
//   GameCores 表 Expansion2 的 DllPrefix 指到这里，游戏加载它（替代原版 GameCore）。
// - DllMain 只做安全动作（pin + 无 patch）；真正的安装逻辑在 DllCreateGameContext 里——
//   游戏加载 GameCore 时调用，loader lock 已释放，InstallSyncFixOnce/VirtualProtect/加锁都安全。
// - DllCreateGameContext：装 instId 读写闭环补丁 → LoadLibrary 原版 GameCore → 转发 DllCreateGameContext。
// - 与 InstIdFix.dll（c6se 插件）分工：插件走 GetPlugin（c6se 环境），本 proxy 走 DllCreateGameContext（独立环境），
//   两者都调同一套 install；日志 LogInfo 在 syncfix_core.cpp，本 proxy 链接它 → 独立环境（不装 c6se）也能写 InstIdFix.log。
// ============================================================================

namespace {

HMODULE g_vanillaGameCore = nullptr;
DWORD   g_vanillaGameCoreError = 0;

using FnDllCreateGameContext = void* (*)(void*, void*, void*, void*);
using FnDllDestroyGameContext = void (*)(void*, void*, void*, void*);

void PinSelfModule(void* addrInModule) {
    HMODULE self = nullptr;
    GetModuleHandleExW(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
        reinterpret_cast<LPCWSTR>(addrInModule),
        &self);
}

HMODULE EnsureVanillaGameCore() {
    if (g_vanillaGameCore) {
        // 验证旧句柄还活着：原版 GameCore 若被卸载（返回主菜单/切规则集），GetModuleHandleW 返回 0 或新句柄。
        HMODULE cur = GetModuleHandleW(L"GameCore_XP2_FinalRelease.dll");
        if (cur == g_vanillaGameCore) {
            return g_vanillaGameCore;
        }
        g_vanillaGameCore = nullptr;   // 旧句柄已失效，重新加载
    }
    HMODULE h = GetModuleHandleW(L"GameCore_XP2_FinalRelease.dll");
    if (!h) {
        h = LoadLibraryExW(L"GameCore_XP2_FinalRelease.dll", nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    }
    if (!h) {
        // Fallback: resolve relative to CivilizationVI.exe -> ..\..\..\DLC\Expansion2\Binaries\Win64\GameCore_XP2_FinalRelease.dll
        wchar_t exePath[MAX_PATH * 2]{};
        if (GetModuleFileNameW(nullptr, exePath, MAX_PATH * 2) > 0) {
            wchar_t* slash = wcsrchr(exePath, L'\\');
            for (int up = 0; up < 3 && slash; ++up) {
                *slash = L'\0';
                slash = wcsrchr(exePath, L'\\');
            }
            if (slash) {
                *slash = L'\0';
                wchar_t full[MAX_PATH * 2]{};
                _snwprintf(full, MAX_PATH * 2 - 1,
                           L"%s\\DLC\\Expansion2\\Binaries\\Win64\\GameCore_XP2_FinalRelease.dll",
                           exePath);
                h = LoadLibraryExW(full, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
            }
        }
    }
    if (!h) {
        // DllMain（loader lock）里不写日志（CRT 锁/fopen 不安全），错误码由 DllCreateGameContext 记录
        g_vanillaGameCoreError = GetLastError();
    }
    g_vanillaGameCore = h;
    return h;
}

}  // namespace

extern "C" {

__declspec(dllexport) void* DllCreateGameContext(void* a1, void* a2, void* a3, void* a4) {
    PinSelfModule(reinterpret_cast<void*>(&DllCreateGameContext));
    civ6syncfix::InstallSyncFixOnce();
    HMODULE h = EnsureVanillaGameCore();
    if (!h) return nullptr;
    auto fn = reinterpret_cast<FnDllCreateGameContext>(
        reinterpret_cast<void*>(GetProcAddress(h, "DllCreateGameContext")));
    if (!fn) {
        civ6syncfix::LogInfo("ERROR: DllCreateGameContext not found in vanilla GameCore_XP2_FinalRelease.dll");
        return nullptr;
    }
    return fn(a1, a2, a3, a4);
}

__declspec(dllexport) void DllDestroyGameContext(void* a1, void* a2, void* a3, void* a4) {
    HMODULE h = EnsureVanillaGameCore();
    if (!h) return;
    auto fn = reinterpret_cast<FnDllDestroyGameContext>(
        reinterpret_cast<void*>(GetProcAddress(h, "DllDestroyGameContext")));
    if (fn) {
        fn(a1, a2, a3, a4);
    }
}

// GameCore_XP2 第三个非 Lua 导出：转发给原版（proxy 必须完整转发，缺了会崩）
__declspec(dllexport) uint64_t EXP_GetTelemetrySessionHash() {
    HMODULE h = EnsureVanillaGameCore();
    if (!h) return 0;
    auto fn = reinterpret_cast<uint64_t(*)()>(
        reinterpret_cast<void*>(GetProcAddress(h, "EXP_GetTelemetrySessionHash")));
    if (!fn) return 0;
    return fn();
}

}  // extern "C"

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hinst);
        PinSelfModule(reinterpret_cast<void*>(&DllMain));
        EnsureVanillaGameCore();   // GCML 规范：DllMain 里先加载原版（相对路径机器无关），让 forwarder 按名解析成功
    }
    return TRUE;
}
