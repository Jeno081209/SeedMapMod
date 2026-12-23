# LeviMap v1.2.2 逆向：路径点是怎么画出来的

分析对象：`LeviMap.levipack` → `libLeviMap.so`（8,314,856 B，ELF64 AArch64，stripped，NDK r28c）。
方法：`readelf`/`llvm-objdump` 线性反汇编 + `.eh_frame_hdr` 函数边界 + 字符串交叉引用 + 手动数据流；
未使用全库自动分析。以下地址都是文件内 VA（该 .so 的 `.rodata` 文件偏移与 VA 相同，`.text` 偏移差 `0x4000`）。

## 0. 一句话结论

LeviMap 的“路径点”**不是世界空间里的 3D 广告牌**，而是 **ImGui + 自绘 GLES3 覆盖层**上的
**屏幕空间标记**：它把路径点的方块 X/Z 通过小地图的“中心 + 缩放”线性投影成屏幕坐标，
越界时用矩形边界求交把标记钳到屏幕边缘（这就是“指南针/边缘箭头”效果），
再用 ImGui 的 draw list 画图标/文字。游戏内开关 `showWaypointsInWorld` 控制的是这层覆盖。

## 1. 包与加载

```
manifest.json: type=preload-native, entry=libLeviMap.so,
               minecraft_versions=["1.26.6*"], overwrite_folders=["resources"]
NEEDED: libpreloader.so, libEGL.so, libGLESv3.so, libandroid.so, liblog.so, libdl.so, libz.so, libm.so, libc.so
导出：PLGetModRegistration @0x7372a8（168 B）
```

- 静态链接 libc++（无 `libc++_shared.so` 依赖），`BIND_NOW`。
- `resources/` 里 158 个 PNG 全是实体图标（`zombie.png`、`creeper.png`…），没有路径点贴图，
  说明路径点图标是代码里画的几何/文字，不是贴图。
- 关键 import：`pl::memory::hook/unhook`、`pl::input::register{Touch,Mouse,Key}Callback`、
  `pl::input::{show,hide}Keyboard`、`eglGetCurrent{Context,Display,Surface}`、`eglQuerySurface`、
  `eglMakeCurrent`、全套 `gl*`、`__android_log_print`。
  没有任何 `libminecraftpe` 直接符号（引擎访问全靠 vtable/签名解析）。

## 2. 渲染栈：ImGui + 自己的 GL 后端

`.rodata` 里能直接认出 Dear ImGui 的固定字符串/着色器：

```
"#version 300 es"
"uniform mat4 ProjMtx;"
"attribute vec2 Position; attribute vec2 UV; attribute vec4 Color;"
"uniform sampler2D Texture;"
"fragment shader" / "vertex shader" / "shader program"
"uFboSize" / "uMaskMode" / "uTint"      ← 自定义图标遮罩着色器
```

所以它不是“调引擎 UI”，而是**自己起一套 ImGui 上下文 + GLES3 管线**，在游戏帧之后叠加绘制。
这解释了为什么它导入了 EGL/GLES，却没有引擎 UI 符号。

### 帧入口

13 处 `pl::memory::hook` 调用（`bl 0x7dc290`，wrapper 在 `0x7dc290/0x7dc294`），
安装点集中在 `load/enable` 的 `0x735xxx`、`0x737xxx`。其中帧/表面回调是：

```
0x738374  frame/surface detour (804 B)
  eglGetCurrentContext/Display/Surface
  eglQuerySurface(EGL_WIDTH / EGL_HEIGHT)
  宽 < 100 或 高 < 100 → 直接调原函数，不画
  当前 EGL context/display/surface 与缓存不一致：
      eglMakeCurrent(缓存 surface) → 0x750ea4（ImGui/GL 资源切换）
      eglMakeCurrent(原 surface)
  最后 tail-call 原 eglSwapBuffers
```

`0x738698 / 0x738730 / 0x73884c` 是触摸/鼠标/按键回调：把 Android 的 int16 坐标转 float，
按 surface 尺寸归一化后喂给 ImGui；`0x73884c` 里还能看到 `1123024896 = 0x42F00000 = 120.0f`
做除数（滚轮/缩放步长）。

`0x750ea4` 是 ImGui/GL 后端的**上下文/资源清理**函数（内部有 `glDeleteTextures`、
ImGui 的 `Windows`/`DrawData` 结构释放路径）；在 surface 切换时先调用它，再切回原 context。

## 3. 路径点数据模型

### 3.1 每个维度一个文件

字符串 `"waypoints"`（0x2c1c9）、`"dim_"`（0x23072）、`"waypoints.json"`（0x2e8c3）+
`std::to_string(dimension)` 拼出：

```
dim_<dimension>_waypoints.json
```

加载函数 `0x728d50`（4800 B，含整个文件 IO + JSON 解析），保存函数在 `0x729xxx`。
读写都先锁全局互斥量 `0x7fa398`。

### 3.2 Waypoint 结构：56 字节

从 vector 析构循环 `0x728cc8` 可以读出元素步长 `0x38`；从“拷贝一个 Waypoint 到结果结构”的
`0x764e54` 可以读出字段：

```
struct Waypoint {              // sizeof = 0x38
    uint64_t      id;          // +0x00   （8 字节；可能是 id/保留，拷贝时整块搬走）
    std::string   name;        // +0x08   libc++ string（flag@+8, size@+0x10, ptr@+0x18）
    int32_t       x;           // +0x20   方块坐标（注意是 int，不是 float）
    int32_t       y;           // +0x24
    int32_t       z;           // +0x28
    uint32_t      color;       // +0x2C   ARGB
    uint16_t      flags/icon;  // +0x30
    // +0x32..+0x37 padding
};
```

`0x764e54` 里 `ldr q0,[x1,#0x20]; str q0,[x0,#0x20]` 一次搬走 x/y/z/color，
`ldrh w8,[x1,#0x30]` 搬 flags，`+0x38` 置“有效”位 —— 结构布局由此确定。

### 3.3 全局容器

`WaypointManager` 全局在 `0x7fa340`：

```
+0x00  loaded/enabled 标志（字节）
+0x08  std::string 临时/文件名
+0x40  std::vector<Waypoint> begin   (0x7fa380)
+0x48  end                           (0x7fa388)
+0x50  cap                           (0x7fa390)
+0x58  std::mutex                    (0x7fa398)
```

`0x72a0f0` 是“取快照”`std::vector<Waypoint>`（sret 返回，调用时先锁 `+0x18`）；
`0x72a010` 是清空。所有渲染/查询都拿快照，避免持锁绘制。

## 4. 路径点显示算法（核心）

### 4.1 投影：小地图中心 + 缩放

`0x74db24`（900 B）是“给定屏幕点，找最近路径点”的函数，也是整套投影逻辑最清楚的一处。
它先检查 `showWaypointsInWorld` 全局字节（`0x7fa700`）必须为 1，然后：

```
scale   = [0x7f93dc]                 ; 每方块像素（>0 才画）
camX/Z  = [0x7fa754] / [0x7fa758]    ; 地图中心（世界坐标）
offX/Y  = [0x7fa73c] / [0x7fa740]    ; 屏幕偏移
viewW/H = getter 0x7bf3b4 返回值 +8   ; 视口尺寸
for each wp in snapshot:             ; 步长 0x38
    sx = (wp.x + 0.5 - camX) * scale + offX
    sy = (wp.z + 0.5 - camZ) * scale + offY
```

即 **X/Z 线性映射**，不是透视投影；Y 不参与屏幕位置（小地图是俯视）。
`0x72a0f0` 的快照消费者只有 5 处：`0x741230`（配置 UI）、`0x747980`/`0x74b14c`（大 UI）、
`0x74db24`（本函数）、`0x75a678`（保存）。**没有一处把 Waypoint 投到 3D 世界坐标** ——
所以“游戏内路径点”是小地图覆盖层，不是世界空间 billboard。

### 4.2 越界钳制 = 边缘箭头

对每个点：

```
if 0 <= sx <= viewW and 0 <= sy <= viewH:
    hit = (sx, sy)                       ; 屏幕内，直接用
else:
    dx = sx - offX; dy = sy - offY       ; 相对屏幕中心
    ; 分别算与左/右、上/下边的交点参数，取更近的一条边
    tx = (dx > 0 ? (viewW - offX) : (0 - offX)) / dx
    ty = (dy > 0 ? (viewH - offY) : (0 - offY)) / dy
    t  = min(tx, ty) （带 0x3A83126F≈0.001 保护）
    hit = (offX + dx*t, offY + dy*t)     ; 钳到最近边缘
dist2 = (hit.x - tapX)^2 + (hit.y - tapY)^2
保留 dist2 最小的 Waypoint，拷贝到结果（0x764e54）
```

这段就是 LeviMap 的“指南针”行为：**屏幕内的点画在真实位置，屏幕外的点贴边显示**。
代码里用 `fabd`/`fdiv`/`fcsel` 实现，阈值 `0x3A83126F` 防除零。

### 4.3 绘制层

投影只算出屏幕坐标；真正画出来的是 ImGui。路径点图标的颜色来自 `Waypoint.color`，
图标索引来自 `+0x30`，名称来自 `name`；配置 UI 里能改名字/颜色/维度/是否显示。
由于是 ImGui draw list，标记天然是 2D、屏幕空间、永远朝向屏幕，不会被地形遮挡。

### 4.4 开关与死亡点

配置键（JSON/菜单）包括：

```
showWaypoints / showWaypointsInWorld / recordDeathWaypoints / deathWaypointMode
```

`deathWaypointMode` 有 “Latest per dim” 等取值；死亡时按维度写一个路径点，
同样走上面的 vector + `dim_N_waypoints.json`。设置页文案在 `0x747xxx` 的 ImGui 构建函数里。

## 5. 对我们的实现意味着什么

1. LeviMap 的“路径点”是**小地图上的 2D 标记**，没有真正的世界空间 3D 标记，
   也没有“屏幕外→指南针条”的独立组件；它靠钳边实现。
2. 它把 **Y 也存进了 Waypoint**（+0x24），但小地图投影不用 Y；只有当玩家点开详情时才显示。
   这正好对应本 mod 的需求：**有精确 Y 的显示 Y/高度差，没有 Y 的只显示方位+距离**。
3. 它的 UI 走 ImGui 自绘 GL，代价是要 hook EGL、维护 GL 状态、打包字体/图标；
   而 BedrockTools 的 Compass 用宿主 HUD draw-command（`pl::modmenu::submitDrawCommands`），
   不需要碰 GL。本 mod 选择后者：风险低、和 Mod Menu 配置天然打通，
   指南针条/刻度/方位字/距离标签都用 `Text/Line/RectFilled/TriangleFilled` 画。
4. 本 mod 的结构坐标来自 `cubiomes_bedrock`（SeedLens 同源），不是运行时读区块；
   因此服务器/无 op 也能用，且进世界前就能算。

## 6. 证据索引

| 事实 | 地址/命令 |
|---|---|
| 导出入口 | `nm -D libLeviMap.so` → `PLGetModRegistration @0x7372a8` |
| 13 个 hook 安装点 | `grep 'bl.*0x7dc290' dis.txt` → `0x737930 … 0x7382f4` |
| 帧/表面 detour | `0x738374`，`eglQuerySurface` + `0x750ea4` |
| 触摸/键鼠回调 | `0x738698`、`0x738730`、`0x73884c` |
| ImGui 着色器 | `strings` → `#version 300 es`、`ProjMtx`、`uFboSize/uMaskMode/uTint` |
| 路径点文件名 | `0x2c1c9`/`0x23072`/`0x2e8c3` + `to_string` |
| Waypoint 布局 | `0x728cc8`（步长 0x38）、`0x764e54`（字段拷贝） |
| 全局容器 | `0x7fa340`，vector `+0x40`，mutex `+0x58` |
| 快照 getter | `0x72a0f0` |
| 投影 + 钳边 | `0x74db24` |
| 显示开关 | `0x74db24` 读 `[0x7fa700]` |

> 说明：`0x7fa700` 的具体写入点没有做完整数据流（配置反序列化里有多处间接写），
> 但“该字节为 1 才画 + 菜单项 `showWaypointsInWorld`”这一对应关系有字符串与分支双重证据。
