# Stage 12 Step 1　短帧渲染决策 · 2026-12-25

**唯一目标为将场景裁剪使能的实际状态检查放在 begin_frame，降低收集后 GL_BLEND 查询出现长等待的频率。** 选入 Step 2 的私有无探针候选 SHA-256 为 `b026a0f1fb5e44bfd52bd07a63f6604540c73871ba8d4b35adc5c3a59caf9508`。当前 overdraw 的 P95 未达下述门槛，发布基线仍为 Stage 11。

[整帧、QPC、GPU、单因素实验与对手 SHA-256](tables.md) · [方法和复现](method.md) · [逐进程](processes.csv) · [各段分位数](summary.csv)

## 选择依据

- RTX 4060 Laptop，GL 3.3，NVIDIA 621.14。atlas-regions 原路径 1,800 帧按混合查询耗时 20 µs 划分。慢组 699 帧，整帧 / 查询 / swap 中位数 186.30 / 155.10 / 10.60 µs。快组 1,101 帧，分别 97.50 / 0.10 / 63.50 µs。逐帧先加查询和 swap 再取中位数得到 167.00 和 63.70 µs。候选五项共 6,000 帧的混合查询均低于 20 µs。等待可随前序 GL 调用改变，证据不足以归因到驱动内部的特定机制。
- 实例 XY 每帧 16,384 B，atlas-regions 原路径上传 1.30 µs，set_positions 2.80 µs、submit_instances 2.20 µs。即使将混合查询移至 XY 前、逐帧换存储、双 VBO 三槽轮换、发射后 flush，整帧仍为 177.25 / 175.10 / 171.90 / 148.05 µs。没有 XY 的 tile-scroll 同样有 140.70 µs 查询。particles 在清屏后额外查询混合状态也能达到 95.35 µs。额外查询仅作因果筛选。
- present_frame_ 正常呈现会关闭裁剪，下一帧通常还需启用。观察到的收益与提前读实际 GL 状态后的整帧节奏相关，不能归功于省掉一次 glEnable。原路径 GPU 标记组 atlas-regions 的 CPU P50 已变为 93.40 µs，交换前 GPU 时间跨度 20.48 µs。标记本身会改变节奏，采用独立无探针对作性能裁决。
- 无探针配对中 atlas-regions 小于 120 µs 的帧从 692/3,600 增至 2,536/3,600。第 4 对反转，基线 89.70、候选 131.45 µs，计入总数。atlas 的 2,048 次 11 参数调用所在收集段仍需 46.60 µs，候选整帧 135.23 µs 高于历史 Unity 126.95。overdraw 的逐对 P95 比中位数为 1.336。各工况进程数有限，历史 Unity 数字只作参照。
- Stage 11 全部控制组相对历史 Stage 6，前四项 P50 从 224.48 / 207.68 / 220.83 / 203.18 降至 176.60 / 174.00 / 157.25 / 155.40 µs，仍全部高于历史 Unity。同期 Stage 11 / 10 仅两对，逐对比中位数 1.58 / 0.96 / 0.85 / 0.97。跨日期降幅无法单独归给 Stage 11。

## Step 2 设计和 A/B 门槛（拟定）

只改 `src/draw/renderer.cpp:821` 的 `renderer::begin_frame`，位于信箱清屏、视口设置之后，场景清屏之前。

```cpp
if (glIsEnabled(GL_SCISSOR_TEST) == GL_FALSE) glEnable(GL_SCISSOR_TEST);
glScissor(box.x, box.y, box.w, box.h);
```

关闭时走原启用调用，开启时直接写本帧裁剪盒。每次都设置同一盒并按原色清屏。以当前上下文实际状态为准。保留 FBO、信箱区域、视口、快照与 shader probe 顺序、材质和 alpha、混合因子与方程、排序、实例退路及上传语义。保留 sort_and_emit_draws_ 在最后公开钩子后的混合读取，空绘制、分段提交或待处理光照等未取得状态的路径继续由 present_frame_ 在呈现时读取。候选不引入 glGetError、强制提交、计时器、跨帧缓存或按场景分支。

1. 使用同编译选项的私有 Release A（Stage 11）与 B（单行候选）。六项各做 12 个全新独立进程对，AB / BA 各 6 对，逐轮轮换工况起点。五个诊断工况加 target。保持 640×360、原 Project、JIT、相同电源和驱动、每次启动前连续 5 秒 CPU 空闲 ≥75% 且输入静默 ≥5 秒、focus_anchor 与 SDL 非激活、零焦点偏离。每进程 t=241..840，保留全部有效反转与尾帧。每档取逐对 B/A 的中位数。
2. atlas-regions、particles、tile-scroll 各要求 P50 至少 10/12 对胜、比值 ≤0.80，atlas 要求至少 9/12 对胜且比值 ≤0.95。target、overdraw 的 P50 比值 ≤1.05。全部六项 P95 和 P99 各 ≤1.10。单列每项进程 P50 范围和每对结果。任一失败则保留 Stage 11，定位失败工况后再评估同一目标。
3. 候选重跑 blend_check 12/12、instance_batch JIT 和解释器各 56/56。按原夹具比 t23/t24 的整幅 RGBA，要求每帧 0 字节差且相邻帧有运动。另核对裁剪原本开/关、非全窗口信箱和渲染目标切换。Step 1 私有候选已通过上述两套测试及本次五项 10/10 张逐字节比较，atlas 与 atlas-regions 同刻也完全一致。target 留待 Step 2。

## Step 3 正式复赛计划（待 Step 2 通过）

- 固定 Stage 6 本地 Windows Unity 6000.3.29f1 Mono / D3D11 玩家、脚本和启动参数。atlas-regions、atlas、particles、target 使用 Base/UnityNon3D，tile-scroll 使用 Gameplay/UnityGameplay。SideReaL 的 atlas-regions 使用 Regions 和 atlas 模式。版本身份核对见 [冻结表](tables.md) 末尾的 exe、UnityPlayer.dll 与 Assembly-CSharp.dll。Stage 4 的 overdraw 使用 UnityOverdraw 单列参考，独立于五项主赛。
- 启动门槛同上。先做双方原夹具的 verify、相邻帧与 motion 校验，核对 atlas-regions 图元 control/full/foreground 为 4/4100/4096，按原协议验收像素和运动。正式计时使用无探针玩家。每项 26 对，五项共 130 对、260 次计时启动。按 `SGXSG / GXS / SGXGS / GSXSG / SXG / GSXSG` 执行。S 为 Side 自配 10 对，G 为 Unity 自配 10 对，X 为跨引擎 6 对，首组 Side 先，逐组交替。
- 每进程 600 个整帧间隔，P50 取第 300、301 项均值，P95/P99 取第 570/594 项。每档各自以 10 个自配 max/min 的第 9 小值取 P90，两方较大者为 N。公布 6 个原始 Side/Unity 比值、乘 N 后比值、两种胜场和 1.05/1.25 预算计数。沿用 Stage 6，atlas-regions 为 matched，每档至少 5/6 对校正比严格小于 1 才判该档领先。其余四项只报描述性结果。