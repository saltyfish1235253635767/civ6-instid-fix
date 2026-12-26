# gen_forward.py — 安装时按原版 GameCore 实际路径生成 forward_exports.h（解决分发）
# 用法: python gen_forward.py <原版GameCore_XP2_FinalRelease.dll绝对路径> <输出forward_exports.h>
#   <路径> 自动归一化为反斜杠 + 双反斜杠（C 字符串转义后 = 单反斜杠）
import sys, os

def main():
    if len(sys.argv) != 3:
        print("用法: python gen_forward.py <GameCore_XP2_FinalRelease.dll绝对路径> <forward_exports.h输出>")
        return 1
    dll = sys.argv[1].replace('/', '\\')
    if dll.lower().endswith('.dll'):
        dll = dll[:-4]  # 去掉 .dll，模板里会补 .dll
    # C 源码字符串里需要双反斜杠（转义后 DLL 内是单反斜杠）
    dll_escaped = dll.replace('\\', '\\\\')

    defpath = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'src', 'gamecore_exports.def')
    # 兼容：若 src 下没有，回退到同目录
    if not os.path.exists(defpath):
        defpath = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'gamecore_exports.def')

    lines = open(defpath, encoding='utf-8').read().splitlines()
    out = []
    n = 0
    for l in lines:
        s = l.strip()
        if s == 'EXPORTS' or s in ('DllCreateGameContext', 'DllDestroyGameContext'):
            continue
        if '=' in s:
            name = s.split('=', 1)[0].strip()
            n += 1
            out.append(f'#pragma comment(linker, "/export:{name}=\\"{dll_escaped}.dll\\".{name},@{n}")')
    # EXP_GetTelemetrySessionHash 由 gamecore_proxy.cpp 的 dllexport 提供，不在此生成
    open(sys.argv[2], 'w', encoding='ascii').write('\n'.join(out) + '\n')
    print(f"生成 {n} 个 forwarder pragma -> {sys.argv[2]}")

if __name__ == '__main__':
    sys.exit(main())
