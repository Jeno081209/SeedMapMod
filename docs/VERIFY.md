# 验证记录

## 1. 签名（1.26.66.1，`libminecraftpe.so` 327 MB（`work/lib/26.66/`），sha256 a696368983080442…）

`python3 tools/verify.py ../lib/26.66/libminecraftpe.so`：

```
ClientInstanceUpdate: 1 hit(s) ['0x9b7b418']
ClientInstanceGetLocalPlayer: 1 hit(s) ['0x9b7f7b0']
```

两条都是**唯一命中**才允许构建；`build.sh` 第一步会跑这个检查，失败即退出。

签名来源：BedrockTools 1.5.14（`minecraft_versions: 1.26.6X.X`）的 `Signatures.cpp`，
其 `Actor::mStateVectorComponent=0x228`、`mActorRotationComponent=0x238` 也用于本模组读取
玩家坐标/朝向（同一 1.26.6X 偏移档）。

## 2. 结构扫描器（真机运行的自测二进制）

`tools/scan_test.c` 直接链接 `src/scan.c` + cubiomes，编译成 aarch64 可执行文件在设备上跑：

```
$ ./build_test/scan_test 1838653313963318735 2 100 0 2500 0x100000   # 末地城
n=93
... 20 696 -2147483648 1048 0        ← 与 /locate 和 Chunkbase 的 (696,1048) 一致

$ ./build_test/scan_test 1838653313963318735 0 -900 2300 2600 0x1    # 村庄
0 -1304 ... 2792
0 -888  ... 2312
0 -248  ... 2360
0 -1464 ... 1784
```

四个村庄与项目笔记里用户提供的 `/locate` 真值完全一致，末地城与 Chunkbase 26.60 一致。
远古城市返回 `y=-51`；试炼密室返回 `y=-35/-21/-26…`（`getVariant().y`）。

性能（设备实测）：主世界全类型、半径 8192、上限 8192 → **1.8 s**；默认半径 2048 约 0.1–0.3 s，
在后台线程执行。

## 3. 产物自检

```
exports: PLGetModRegistration
NEEDED:  libpreloader.so, libdl.so, liblog.so, libm.so, libc.so
size:    1,405,176 B
sha256:  e577780190946073592ea04f735c61fd89a400892dcbb95228f931aae8f68656
```

- 没有未定义的 `_ZN2lm…`。
- `.levipack` 根目录是 `manifest.json` + `libSeedMap.so` + `icon.png`。

## 4. 尚未在真机运行验证的部分

本机没有可用的设备控制通道（T0），无法启动游戏做端到端截图验证。以下项需要一次真机运行确认：

1. Mod 菜单里能看到“种子结构罗盘”并保存种子（注册契约已按 preloader 源码实现：
   `load()` 同步注册、`modId=ctx.id()`、失败在 `enable()` 重试）。
2. HUD 的实际坐标/字号（宿主 `HudOverlay` 用 Canvas 像素 + `drawText` 基线；本模组已按该实现
   对齐基线，但不同分辨率/安全区仍可能需要调 `界面缩放` / `指南针 X,Y`）。
3. `ClientInstanceUpdate` / `GetLocalPlayer` 的实机调用（签名唯一，偏移取自 BedrockTools 1.26.6X，
   但未在本机 1.26.66.1 进程里观测过）。

失败时的定位顺序：`logcat | grep SeedMap` 看签名/钩子/扫描日志 → 看菜单注册日志
→ 若 HUD 完全不显示，先把 `指南针 X=60, Y=100, 界面缩放=150` 试一次。
