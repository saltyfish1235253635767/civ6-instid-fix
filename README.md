# civ6-instid-fix

修复《文明6》（Sid Meier's Civilization VI）联机对局中，动态修饰符实例 ID（instId）非确定导致的回合不同步（desync）。

Fixes multiplayer turn desync in Sid Meier's Civilization VI caused by non-deterministic dynamic-modifier instance IDs (instId).

## 问题根源 / Root Cause

引擎在登记动态修饰符时，把实例 ID（instId）误写成一个非确定、随 ASLR 变化的值，主客机各不相同，导致区域生产力加成（百分比）在挂载后主客机数据存在不一致，以及 AI 决策出现混乱不合预期等问题。

When registering a dynamic modifier, the engine writes its instance ID (instId) as a non-deterministic value that varies with ASLR and differs between host and client. This makes district production percentage bonuses diverge after mounting, and AI decisions behave unexpectedly.

## 修复方式 / Fix

- **读处绕开三处**（登记 / 创建 / 序列化）：这三处原本都直接读被污染成非确定大数的 instId，现统一改为读取全局维护的确定性序号。
- **写侧修复（Patch A/B）**：把覆盖点写 `+0xe8` 改回确定性序号。
- 双管齐下把 instId 稳定为确定性递增序号，消除主客机分叉。

- **Three read-side bypasses** (registration / creation / serialization): these originally read the corrupted non-deterministic instId directly, and now read a globally maintained deterministic sequence instead.
- **Write-side patch (Patch A/B)**: restores the deterministic value at the `+0xe8` overwrite site.
- Together they stabilize instId into a deterministic incrementing sequence and eliminate host/client divergence.

## 安装 / Install

`mod/` 是一个完整的文明6 mod 树（已含编译好的 DLL）。

1. 把 `mod/` 复制到 `Documents\My Games\Sid Meier's Civilization VI\Mods\`，并重命名为任意名字（例如 `InstIdFix`）。
2. 在游戏「模组」里启用。
3. **联机双方都必须启用本补丁**，否则仍会不同步。

`mod/` is a complete Civ 6 mod tree (compiled DLLs included).

1. Copy `mod/` into `Documents\My Games\Sid Meier's Civilization VI\Mods\` and rename it (e.g. `InstIdFix`).
2. Enable it in the in-game "Mods" screen.
3. **All multiplayer participants must enable this patch**, otherwise desync persists.

## 编译 / Build

需要 MSVC（Visual Studio 2022）。源码在 `src/`，`forward_exports.h` 已生成（相对名转发 `GameCore_XP2_FinalRelease`，机器无关，通常无需重跑）。

Requires MSVC (Visual Studio 2022). Source is in `src/`; `forward_exports.h` is already generated (relative-name forwarding to `GameCore_XP2_FinalRelease`, machine-independent — normally no need to regenerate).

```bat
:: （可选）重新生成 forward_exports.h —— 用相对名生成机器无关的转发导出
:: python gen_forward.py GameCore_XP2_FinalRelease src\forward_exports.h

cd src
call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat"

:: GameCore proxy（独立加载入口）
cl /nologo /std:c++17 /utf-8 /O2 /MT /LD /EHsc syncfix_core.cpp gamecore_proxy.cpp /Fe:GameCore_XP2_InstIdFix_FinalRelease.dll

:: c6se 插件（可选，c6se 环境用）
cl /nologo /std:c++17 /utf-8 /O2 /MT /LD /EHsc syncfix_core.cpp c6se_entry.cpp /Fe:InstIdFix.dll
```

编译产物需放入 `mod/Binaries/Win64/`（proxy）与 `mod/Binaries/Win64/c6se/`（插件）。

Put the built proxy into `mod/Binaries/Win64/` and the plugin into `mod/Binaries/Win64/c6se/`.

## 兼容性 / Compatibility

- 与任何「同步 64 位化 mod」兼容（不修改游戏 EXE，地址空间隔离）。
- 仅针对 Expansion2（风云变幻）的 `GameCore_XP2_FinalRelease.dll`。

- Compatible with any "64-bit sync" mod (does not patch the game EXE; address-space isolated).
- Targets only Expansion2 (Gathering Storm) `GameCore_XP2_FinalRelease.dll`.

## 许可 / License

MIT
