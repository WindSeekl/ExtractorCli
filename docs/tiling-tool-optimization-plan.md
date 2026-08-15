# 切片工具优化方案

## 1. 最终目标

将 OSGB 转 3D Tiles 固化为一次执行、可续切、可追踪的生产工具链。最终 LOD 必须是同一棵空间树中的真实模型逐级替换：

```text
远景：全域低精度真实模型代理（REPLACE）
  └─ 中景：每个源 Tile 的 parent.b3dm（REPLACE）
       └─ 近景：该 Tile 的 group B3DM（REPLACE）
```

顶层不再使用整城贴图平面。远景内容必须具备真实几何、纹理和高程轮廓，并能在更精层级就绪后按区域卸载。

## 2. 已确认的根因

旧链路在每块 Tile 转换时已经生成 `parent.proxybin`，但完成后会删除临时 proxy 目录；全局发布阶段拿不到可继续合并的模型，只能生成一张 `overview.b3dm` 贴图平面并以 `ADD` 挂在根节点。

该设计有两个无法通过参数修复的矛盾：

- 根节点使用 `ADD`：贴图和粗模长期共存，浪费显存并产生遮挡、颜色错位等问题。
- 单张全局贴图使用 `REPLACE`：任一子区域进入中景时，整张贴图可能过早卸载，造成闪烁或整片空白。

因此问题不在单独某个 `geometricError` 或 bbox 数值，而在顶层资源和树结构不匹配。

## 3. 保留的稳定切片能力

### 3.1 叶级转换

- 根 OSGB 生成每 Tile 的 `parent.b3dm`。
- detail group 生成精模 group B3DM。
- group 使用紧凑纹理结果，避免把未缩放 full 纹理误写入成果。
- B3DM 包含 POSITION min/max，且文件按 8 字节边界对齐。

### 3.2 坏数据容错

- 同组中某些叶 OSGB 不可读：跳过坏叶，继续处理有效兄弟叶。
- 某个 group 全部不可读：跳过该 group，保留该 Tile 的 `parent.b3dm`。
- 只要至少一个源 Tile 成功，就继续发布并标记“部分成功”。
- 只有全部源 Tile 都失败，任务才失败。
- `content-report.json` / 汇总报告记录跳过项和失败原因。

### 3.3 续切

- 已有有效 `content-report.json`、`parent.b3dm` 和版本信息的 Tile 直接复用。
- 新顶层能力不通过提升叶级 `runnerVersion` 强制全量重切。
- 旧成果缺少顶层 sidecar 时，只重读该 Tile 的根 OSGB 补 `parent.proxybin`；不得重做 group 精模。

## 4. 新顶层真实模型金字塔

### 4.1 稳定中间产物

每个成功 Tile 保留：

```text
Work/top/leaves/<Tile>.proxybin
```

该文件保存未减全局 `localOrigin` 的代理模型，供更高层继续合并。group/full 临时文件仍按原规则清理，避免空间膨胀。

### 4.2 空间归并

1. 从成功 Tile 名称提取有符号网格坐标。
2. 先减去全局最小 `x/y`，避免负数右移和跨零分桶错误。
3. 按 2×2 空间桶自底向上合并，直到收敛为一个根。
4. 单子节点直接提升；多个子节点才生成父级真实模型。
5. 父 bbox 永远取所有子 bbox 的并集，不能采用简化后缩小的几何范围。

### 4.3 父级模型生成

每个父节点执行：

```text
子 proxybin
  → 合并
  → 连通几何简化
  → 纹理缩放
  → 父 proxybin（继续向上合并）
  → 父 B3DM（当前层渲染）
```

禁止采用“均匀抽取若干独立三角形”的旧简化方式。该方式会直接删除曲面连接区域并制造破洞。应使用保持拓扑连续性的边折叠简化，并为每个非空 mesh/material 保留最低预算。

每次顶层构建必须写入唯一版本目录：

```text
TopModels/<buildId>/                 # 本次父级 B3DM 与 External JSON
Work/top/builds/<buildId>/           # 本次父级 proxybin
```

构建期间不得覆盖当前 `tileset.json` 正在引用的旧 `TopModels`。任一合并或校验失败时，新目录保持未引用状态，旧入口继续完整可用。

外部 Tile 的规范化 JSON 也放在该版本目录中，内部 URI 再引用原 `Tiles/<Tile>/parent.b3dm` 和 group B3DM；不得在发布过程中逐个原地改写正式 Tile JSON。

### 4.4 坐标规则

- proxybin 始终保留输出局部坐标，不能逐层重复变换。
- 只在写父 B3DM 的副本上减一次统一 `localOrigin`。
- ENU → ECEF transform 仅设置在全局 root 一次。
- 所有成功 Tile 的 `localOrigin` 必须一致，否则拒绝发布。

### 4.5 LOD 与误差

- 顶层真实模型节点：`REPLACE`。
- 外部 Tile 根：`REPLACE`。
- Tile 内 parent → group：`REPLACE`。
- 父 `geometricError` 必须大于等于所有子误差，并随层级向上单调增加。
- 先用 `max(profileRootError, rootBboxDiagonal / pixelTarget)` 得到实际根误差，再按树高在 `externalError` 与根误差之间单调插值，避免每层乘 2 导致全城根误差失控。

## 5. 发布流程

生产入口按以下顺序执行一次：

1. 切片或续切全部源 Tile。
2. 汇总成功、跳过和失败 Tile。
3. 如果成功数为 0，停止并判定失败。
4. 补齐缺失的叶代理 sidecar。
5. 单进程、自底向上构建真实模型金字塔。
6. 校验临时全局树和全部顶层 B3DM。
7. 校验成功且旧入口备份成功后，使用同盘原子替换切换全局 `tileset.json`。
8. 输出 `model-pyramid-report.json` 和 `publication-validation.json`。

顶层阶段只能读取已有 proxy；只有补旧 sidecar 时允许重读根 OSGB。它不得重新解码 detail group。

## 6. 发布门禁

必须同时通过：

- 所有 content URI 存在且非空。
- B3DM magic、version、声明长度、GLB 偏移和 8 字节对齐正确。
- POSITION accessor 含 min/max。
- 顶层 B3DM 的顶点数大于 4、索引数大于 6，排除伪装成模型的两三角形贴图平面。
- 所有节点均为 `REPLACE`。
- geometricError 从父到子单调不增。
- 父 bbox 完整包含子 bbox。
- 全局入口不再引用 `overview.b3dm`。
- 顶层重建前后已有 parent/group B3DM 的哈希和修改时间不变。
- 重复执行可复用 leaf proxy，不重复切片。
- 顶层构建失败时保留原正式入口，不发布半成品。

## 7. 视觉验收

使用 LayerView 固定远、中、近三个机位验证：

1. 远景能一次看到全域低精度真实模型，并具备高程轮廓和视差；不是一张平面贴图。
2. 中景按区域从顶层模型替换为 Tile 粗模，无整屏空白、闪烁或父子长期叠加。
3. 近景从粗模替换为 group 精模，原有纹理和细节不退化。
4. LOD 交接过程中无新增破洞、接缝、分割线和颜色错位。
5. 坏叶区域至少保留可用的父粗模，并可从报告追溯降级原因。

## 8. 已排除的方案

以下方案禁止重新并入正式链路：

- 根节点 `ADD` 持续叠加整城贴图和模型。
- 单张全局贴图直接改为 `REPLACE`。
- 裁切并重新编码多张 JPEG 概览瓦片。
- 使用独立三角形抽样生成顶层低模。
- 复制旧仓库的虚拟目录、临时 OSGB 和重复逐层简化实现。
- 为增加顶层能力而强制重切全部有效叶级成果。

## 9. 当前实施状态

- 原生真实模型金字塔模式已实现于 `FullProxyRunner --build-top-pyramid`。
- Windows 与 Linux/Wine 一键脚本已改为调用原生顶层发布，不再依赖 Python/Pillow 的贴图发布链路。
- 正常 6 Tile、含 0 字节坏叶 Tile、真实相邻 2×2 Tile 小样本已通过结构与 B3DM 自动校验。
- 旧成果补 sidecar 后，已有叶 B3DM 哈希保持不变；第二次顶层执行会复用 sidecar。
- 正式全量成果切换前，仍需完成更大范围性能/内存试跑和 LayerView 固定三机位验收。
