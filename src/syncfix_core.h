#pragma once

#include <cstddef>
#include <cstdint>
#include <windows.h>

namespace civ6syncfix {

// instId-only 版：只修 DynamicModifier 实例 ID（instId）非确定导致的主客机分叉。
// 不碰 EXE 同步 64 位化，与任何"同步 64 位化 mod"兼容（地址空间隔离）。
// Idempotent across reloads; if any pattern fails verification, patches 0 bytes and returns false.
bool InstallSyncFixOnce();

// Install (or re-apply after GameCore unload/reload) the instId 读写闭环：
//   读处绕开三处（0x97556C / 0x945B89 / 0x4C4020）+ 写侧修复 Patch A/B（0x97550C / 0x975518）。
// Safe to call repeatedly; fast no-op once the currently loaded GameCore module is patched.
bool InstallGameCoreFixesIfNeeded();

// Log a formatted line to %LOCALAPPDATA%\Firaxis Games\Sid Meier's Civilization VI\Logs\InstIdFix.log.
void LogInfo(const char* fmt, ...);

constexpr int kGameCorePatternCount = 4;

struct GameCoreTargets {
    const uint8_t* textBase = nullptr;
    size_t         textSize = 0;
    size_t         offsets[kGameCorePatternCount]{};
    bool           found[kGameCorePatternCount]{};
    int            matchCounts[kGameCorePatternCount]{};
    int            matchedCount = 0;
};

bool ScanGameCoreTextSection(const uint8_t* textBase, size_t textSize, GameCoreTargets* out);
const char* GameCorePatternName(int index);

}  // namespace civ6syncfix
