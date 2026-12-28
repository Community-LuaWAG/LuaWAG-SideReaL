# Stage 24 – Stage 25 主线验收归档摘录


## 2026-12-27 二维运行时产品化整固（单资源原子替换、中文 IME、作者契约与 JIT 默认化评估）

### Stage 24 · Step 1 单资源原子替换与错误定位

涉及 `src/draw/{renderer.cpp,renderer.hpp}`、`src/error/{error.cpp,error.hpp}`、`src/script/primitives.cpp`，净减 108 行。

- `load_shader`、`load_image_from_file`、`load_image_from_snapshot` 与纹理数组页扩容统一采用“准备候选 → 完整校验 → 原子发布 → 旧资源延迟退役”事务。内置着色器失败按致命错误处理，作者自定义着色器缺文件、编译或链接失败均可由 Lua `pcall` 捕获，保留旧句柄与画面。
- `fail_boundary` 改用持久化错误消息缓冲，避免 Lua `longjmp` 跳过局部 `std::string` 析构。报错统一携带资源名、请求路径、Lua 文件行号与 SDL/GLSL 日志。
- 独立原生故障注入覆盖 `glGenTextures → 0`、`glTexImage2D` 返回 `GL error 0x501`、图集准备失败与快照 FBO 失败。累计注入失败 6,000+ 次，其中发行玩家 4,000 次。shader（3,003）、program（1,001）、texture（1,008）、FBO（3）创建与删除相抵后**净增均为 0**。
- 1,024 图片满槽与 32 shader 满槽同名替换、同帧先画 A 换 B 再画 B、双光照段替换，RGBA 均为 0 字节差。

### Step 2 中文 IME 文本输入与作者体验契约复验

涉及 `src/platform/{input_event.hpp,window.hpp,window.cpp}`、`src/input/{input.hpp,input.cpp}`、`src/time/frame.cpp`、`src/engine/engine.cpp`、`src/script/{hook.cpp,primitives.cpp}`。

- 新增 UTF-8 事件 `text_editing`（`text`、`start`、`length`）与 `text_input`（`text`）。平台层即时拷贝文本并检查空指针，普通键鼠事件零文本堆分配。`wag.input` 新增 `start_text_input`、`stop_text_input`、`is_text_input_active`、`set_text_input_area(x, y, w, h [, cursor])`。
- 失焦、显式停止与热重载均自动清理组合状态并冲洗队列中的旧文本事件。同批失焦与得焦按最终焦点态定序。
- 最小中文作者样例从包外中文目录启动，解释器与 JIT 各 3/3 通过。`你好` 单次精确提交 `E4 BD A0 E5 A5 BD`，取消增 0 字，键盘混排、钩子改写隔离及 38 项非法参数报错均通过。`input_check` 在 `-Wswitch-enum -Werror` 下 3/3 通过。
- 48 kHz 单声道 WAV 导入与 32 SE + BGM 抢占复验通过，PCM 引用归零（`33 → 33 → 34 → 33 → 0`）。

### Step 3 双构建锁定、416 进程六工况守护与 JIT 默认化正式评估

核验目录 `build/stage24-step3-20261227/`。Release 与 `WAG_NO_EXTERNAL_DEPS=ON` 双构建均执行 `--clean-first`，结果均为 **0 warning / 0 error / `EXIT=0`**。`src/CMakeLists.txt` 零测试目标。发行文件锁定 SHA-256。

- `LuaWAG.exe`：`6bf2a9e45877ed50cf3ea2bbb0b730c1898c87b09547fab86efbb25f6243a9f1`
- `lua51.dll`：`ec2f5a22d02a446e13be92a315d59c4cc3eb271a153fadd5a4bb0194a313dc28`（未动）

**全量回归通过。** `run_resource_replace.py`、`run_author_contracts.py`、`run_instance_batch.py`（双模式各 134 项）、`tests/f32.lua`（双模式）、`collision_tests`（8/8）、`stage19_checkone` 均通过。热重载双模式各 20 次，零线程泄漏，旧 IME 状态清理通过。两项空闲 0-CPU 均为 `[0,0,0,0,0]`。

同包 `SeedGame` 360 帧双向隔离重放，严格焦点门禁下 HUD、菜单、场景纹理与回放文件全部 0 diff。补充轮次输入后，“世界步 120 暂停 3 轮”反例双向通过。**SeedGame 原生 v2 回放格式尚未记录暂停轮次输入。**

**六工况性能守护。** 对照 Stage 22（`993c1a6c...`），416 个有效进程通过静音门禁，最低空闲率 78.88%。三项首轮波动经独立 6 对交叉与 10 对同包复测均未复现，未发现可复现的超限退化。

- `collision-fixed one` −4.14% / −5.25% / −7.83%，`ecs-render-32k` −6.11% / −13.90% / −14.17%，`overdraw-matched-alpha` −4.22% / −0.18% / −9.17%。
- `collision-moving one` −4.68%，`lighting` −7.78%，`SeedGame` 游玩 −6.52% / 回放 −10.29%。

**JIT 默认化裁决。** 稳态工作集对解释器为 146.15 vs 145.53 MiB（+0.42%），对 Sunder 为 146.03 vs 145.14 MiB（+0.68%）。两组稳态与峰值工作集均 6/6 通过 110% 预算，预热与稳态工作 P95 无可复现回退。非管理员环境缺少 `SeProfileSingleProcessPrivilege`，无法可靠重置 Windows 文件缓存，冷启动受控样本为 0，结论待定。暖启动校噪后仍待定（对解释器 +5.93% / 对 Sunder +1.36%）。按主线纪律，**继续保持 `lua_jit = false` 为默认**。

### Stage 25 方向定调（专项架构调研结论）

当前核心玩家 10.62 MB，`Projects/` 独立 `.glsl` 共 6 份、317 行。`shaderc + SPIRV-Cross` 达 14.34 MB，含 DXC 达 37+ MB。SDL 3.4.18 的 D3D12 后端将交换链缓冲数硬限制为 2–3，且未启用 `FRAME_LATENCY_WAITABLE_OBJECT`。

Stage 25 首选**原生 Direct3D 11 + DXGI Flip Model + 原生 HLSL 5.0**。保留 SDL3 负责窗口、输入与音频，使用系统自带的 `d3dcompiler_47.dll`，额外运行时依赖 0 MB，不叠加着色器转译层。先用约 800 行最小原型（MVP）做 4 臂受控 A/B 验真。

### Stage 25 · Step 1 与 Step 1b（原生 D3D11 + HLSL 5.0 最小原型与 240 Hz DWM 长尾根因修复）

核验目录 `build/stage25-d3d11-mvp-20261227/`、`build/stage25-step1b-20261227/`。

**原型与构建。** 新增 `src/draw/d3d11_mvp.{hpp,cpp}`（30 + 632 行），10 个既有 `src/` 接缝文件以 `template<bool D3D>` 编译期分流，GL 默认热路径 `run_one_frame<false>` 反汇编 2,370 条指令逐条一致。从 System32 动态加载 `d3d11.dll` 与 `d3dcompiler_47.dll`，额外运行时 DLL 增量 **0 MB**，6 个既有 DLL 逐字节不变。

`Release` 与 `WAG_NO_EXTERNAL_DEPS=ON` 双构建（`--clean-first`）均 0 warning / 0 error / `EXIT=0`。`LuaWAG.exe` 2,002,960 B（较 Stage 24 +64 KB），SHA-256 `659d44ea45e9b6b8e8f8f25bb10e882db92da2bd85d9c4c05178adf5c7105b51`（NoExt `ae7e3b16...`），`lua51.dll` 未动（`ec2f5a22...`）。

**长尾根因与路线修正。** Step 1 首版在 240 Hz 持续桌面合成（DWM 周期 4,166.4 µs）下出现约 1.85 ms 周期性 P99 长尾。Step 1b 用半透明背景配合 `DwmFlush` 稳定复现，`WAG_D3D11_QPC=1` 实测 97.4% 耗时落在 `Present()`，waitable 臂阻塞转移至 `WaitForSingleObject()`。

15 组候选筛选中，窗口模式 Flip Model 增至 3/4 缓冲或开关 tearing 均无法稳定消除阻塞（1,488–1,751 µs）。改用窗口单缓冲 `DXGI_SWAP_EFFECT_DISCARD` + `Present(0, 0)`（净增 5 行）后周期性长尾消失，静态桌面 P99 319–404 µs，持续 240 Hz 合成下 P99 782–865 µs。**窗口模式基线修正为 `DISCARD (BufferCount=1)`，Flip Model 暂判窗口路线 No-Go。**

**正确性与回归 14 项全通过。** ECS 32K 8 张截屏 `bad_pixels = 0`，`t=23/840` 状态 `0-ULP`，碰撞 `841/841`。8 光源 `lighting`（原生 HLSL 5.0）、`overdraw-matched-alpha`、缩放滤镜与 GL 3.3 逐像素对比最大通道差均为 0。HLSL 原子替换、拒绝 GLSL、同帧退役及既有 GL 回归套件全通过。

**持续 240 Hz 合成受控实测。** 150/150，零拒收，最低空闲 88.32%。5 工况 6 轮交错中位数（GL → D3D11 immediate，P50/P95/P99 单位 µs，稳态工作集单位 MiB）。

- `collision-fixed one`：`140.1/720.6/1,138.2 → 64.9/232.6/865.0`（`74.8 → 60.1`）
- `collision-moving one`：`230.5/864.8/1,208.9 → 142.8/388.4/782.0`（`75.7 → 60.7`）
- `ecs-render-32k`：`161.2/1,057.0/1,588.7 → 77.8/411.9/843.7`（`85.7 → 61.0`）
- `lighting`：`84.0/564.0/1,355.7 → 39.3/158.6/795.5`（`71.2 → 56.7`）
- `overdraw-matched-alpha`：`84.0/488.5/1,428.7 → 40.6/160.9/812.6`（`77.6 → 56.4`）

五工况几何平均 P50 **−49.99%**（原始 30/30 胜）、P95 **−65.03%**（29/30 胜）、P99 **−38.62%**（29/30 胜），稳态工作集下降 14.52–24.71 MiB。ECS 10 对自噪声测得 P99 预算 1.297×，校噪 **6/6 胜（统计领先）**。P50/P95 原始均 6/6 胜，因 D3D11 进程间自噪声较高（1.717× / 2.325×），校噪均为 4/2/0（胜/待定/负，`undetermined`）。

**裁决。Go，进入 Stage 25 Step 2（原生 D3D11 + HLSL 5.0 全量渲染器迁移，保留 GL 3.3 对照与回退）。**

### Stage 25 · Step 2a 与 Step 2b（原生 D3D11 全量渲染器与二维光照、工程 HLSL 迁移）

核验目录：`build/stage25-step2a-20261227/`、`build/stage25-step2b-20261227/`。

- **核心渲染器。** 补齐 8 种 `blend_state`、2×4×2 材质与雾化组合、任意索引三角网格（含 Lua `draw_mesh(image, layer, z, vertices, indices)`）、实例化图集与纹理数组页扩容、动态 RGBA 更新与写时复制、快照裁剪替换、非全屏自定义 HLSL、最小化/缩放/休眠重绘、`reset_for_reload` 与 `DXGI_ERROR_DEVICE_REMOVED/RESET` 诊断保护。46 项核心矩阵（10,598,400 像素）相对 GL 3.3 **最大通道差 0**。
- **二维光照。** 完整迁移至 `src/draw/light/d3d11.inl`，覆盖 960×540 RGBA16F 光图、遮蔽图与带掩码、多光带穿插、点光/聚光阴影、`light_stats` 全字段对齐、原子替换与单帧 128 退役上限。25 项光照矩阵（12,280,815 像素）相对 GL 3.3 **最大通道差 0**。
- **原生着色器契约。** `wag.draw.backend()` 返回 `"gl" | "d3d11"`，`Lumi` 新增 `shader.load_native(name, stem)`。D3D11 下 `load_shader` 继续明确拒绝 `.glsl`，`wag.light.load_shader(dir)` 读取 `light.hlsl`。`Projects/{SeedGame,Begin,LightStatsProbe}` 新增 8 个原生 `.hlsl`，既有 7 个 `.glsl` 逐字节未动。
- **工程与回归。** `SeedGame` 360 帧双向隔离回放（GL → D3D11 / D3D11 → GL），比对 363 帧、85,478,400 像素，最大通道差 1 LSB，差异占比 0.00030%，HUD 与中文字体新增差异 0，回放文件与世界状态逐字节一致。`Begin` 与 `LightStatsProbe` 最大通道差均为 1 LSB。连续 350 次热重载零 GPU 对象泄漏。GL 与 D3D11 既有回归全过，含 `run_instance_batch` 双模式 67/67、`f32.lua`、`run_resource_replace`、`run_author_contracts`、`collision_tests` 8/8。

### Stage 25 · Step 3、Step 4a 与 Step 4b（全工况守门、热路径与 DXBC 缓存、1080p 呈现专项）

核验目录：`build/stage25-step3-20261227/`、`build/stage25-step4a-20261228/`、`build/stage25-step4b-20261228/`。

- **生产命名。** 收口为 `src/draw/d3d11_backend.{hpp,cpp}`（1,274 + 48 行）、`src/draw/d3d11_cache.inl`（129 行）、`src/draw/sha256.hpp`（67 行）、`src/draw/light/d3d11.inl`（231 行）与宏 `WAG_HAVE_D3D11`，旧原型标识残留 0。
- **编译与缓存。** 内置着色器按需编译。新增内容寻址原生 DXBC 磁盘缓存（`%LOCALAPPDATA%\LuaWAG\d3d11_cache\`），含编译器指纹、源码 SHA-256、76 字节头校验与原子落盘，异常静默回退 `D3DCompile`，18 项缓存专项全过。
- **热路径。** 消除 `draw()` 冗余绑定并改用紧凑资源槽，`SeedGame` 前六类绑定由 78 次/帧降至 11 次/帧。共享 `src/light/occluder_pool.hpp` 按存活数提前结束扫描，`LightStatsProbe` 光照 CPU 耗时由 89 µs 降至 18.5 µs。
- **Step 4b 呈现。** 17 配置 × 12 工况（204 格）联合筛选 1080p 60 FPS 与 640×360 不限帧，窗口单缓冲 `DISCARD (BufferCount=1)` 仍为最佳统一生产方案。1080p 60 FPS 下，所有受测 D3D11 呈现路径的 WDDM/DXGI 底噪较 NVIDIA 线程化 GL `SwapBuffers` 高约 20–45 µs。Flip Model 使 240 Hz 持续合成下的不限帧长尾恶化 139%–171%。6,000 帧 `lighting` 消融未见确定性回归。

### Stage 25 · Step 4c（最终正式六轮全矩阵验收与默认后端裁决）

核验目录：`build/stage25-step4c-20261228/`（`summary.json`、`实测数据.md`）。

双档 `--clean-first` 均 0 warning / 0 error，新增运行时 DLL **0 MB**，6 个既有 DLL 逐字节不变，GL `run_one_frame<false>` 机器码零新增分支。最终锁定 SHA-256：

- `LuaWAG.exe`（Release，2,101,353 B，较 Stage 24 +162 KB）：`c7a0314983ac54fa2d279d2414b9c0d715620588bfd7571437c647efb8680ae9`
- `LuaWAG.exe`（NoExternalDeps，1,103,322 B）：`f887b2d67846aeb018916275c1764b100132f5a5928893391fc1c8f03f2762ee`
- `lua51.dll`（未动）：`ec2f5a22d02a446e13be92a315d59c4cc3eb271a153fadd5a4bb0194a313dc28`

224 个进程通过安静门控（最低 CPU 空闲 87.95%、最低输入空闲 19,575.9 s）。下列耗时均按 GL 3.3 → D3D11 immediate、P50/P95/P99 六轮中位数列示（µs），稳态工作集单位 MiB。

**640×360 静态桌面五工况（6 轮，括号内为稳态工作集）。**

- `collision-fixed one`：`163.07/342.65/546.55 → 61.57/183.90/341.90`（`74.85 → 58.76`）
- `collision-moving one`：`238.88/450.20/727.35 → 140.63/241.30/334.60`（`75.49 → 59.46`）
- `ecs-render-32k`：`135.35/355.45/944.70 → 80.45/253.70/516.20`（`86.24 → 60.50`）
- `lighting`：`80.12/233.90/441.75 → 38.48/155.60/267.00`（`71.12 → 55.94`）
- `overdraw-matched-alpha`：`74.05/257.05/522.95 → 37.38/129.70/250.25`（`79.10 → 55.27`）

五工况几何平均 **−49.76% / −41.43% / −46.10%**（原始胜场 **30/30、28/30、25/30**）。

**640×360 240 Hz 持续合成四工况（6 轮，DwmFlush 周期中位数 4.1676 ms）。**

- `collision-fixed one`：`131.80/886.25/1,414.30 → 53.42/181.15/815.85`
- `ecs-render-32k`：`172.38/1,199.85/1,680.45 → 83.40/386.20/852.30`
- `lighting`：`86.05/476.70/1,325.85 → 39.65/165.10/810.95`
- `overdraw-matched-alpha`：`86.47/675.40/1,324.75 → 37.13/192.80/746.55`

四工况几何平均 **−55.62% / −71.60% / −43.65%**（原始胜场 **24/24、24/24、24/24**）。

**ECS 10 对严格校噪（80 样本）。** 静态桌面 **P50 判胜（5/6）**，P95/P99 未决（1/6、3/6，均 0 负场）。240 Hz 持续合成 **P50、P95、P99 均 6/6 全胜**。两后端 F32 五工作线程空闲态均为 `[0,0,0,0,0]`。

**真实工程 1080p 60 FPS（6 轮，整帧工作耗时，括号内为稳态工作集变化）。**

- `SeedGame` 游玩：`227.00/619.00/1,036.00 → 276.25/562.00/909.50`（−24.42 MiB）
- `SeedGame` 回放：`224.00/562.50/886.00 → 265.25/489.50/735.00`（−29.28 MiB）
- `LightStatsProbe`：`123.00/392.50/734.50 → 161.75/321.00/511.50`（−14.71 MiB）

D3D11 整帧 P50 最高占 60 FPS 预算 1.657%，三项 P99 均优于 GL。12 份回放与 24 份世界状态各自逐字节一致。暖启动：`SeedGame` `622.31 → 605.42 ms`（−16.89 ms，DXBC 命中 48/48），`LightStatsProbe` `439.73 → 441.22 ms`（+1.49 ms，DXBC 命中 54/54）。

**裁决。原生 D3D11 + HLSL 5.0 已达生产级可选后端提交标准。推荐 Windows 保持默认 GL 3.3，通过 `--gpu-backend=d3d11` 生产级启用 D3D11，待多硬件、严格冷启动及既有 GLSL 工程兼容策略确认后再切默认。**

### Stage 25 · 同后端复赛（SideReaL Native D3D11 vs Unity 6000.3.29f1 D3D11）

核验目录 `build/stage25-unity-rematch-20261228/`（`实测数据.md`、`summary.json`）。只读复用既有独立 Unity Player，未触碰 Unity Hub/Editor/Licensing，源码改动为零。

SideReaL 锁定 Step 4c Release EXE（`c7a03149...`，`--gpu-backend=d3d11 --lua-jit`，`FL11_0 DISCARD immediate`，6 线程 `f32_pool`）。视觉沿用 Stage 22 独立 `ECS.exe`（Entities 1.5.0、Burst 1.8.31、31 workers、AOT、`RenderPrimitives`），静态、动态碰撞分别沿用 Stage 19 独立 `UnityCollision.exe`、`UnityDynamic2D.exe`。

等价性核验全通过。32K 视觉 4/4 张桌面截图均为 `bad_pixels = 0`，`t=23/840` 状态均为 `0-ULP`，终态 52/52 一致。静态、动态碰撞双方均通过 841/841 帧几何碰撞 Oracle。

正式复赛 78 对 / 156 进程，最低 CPU 空闲 88.13%，最低输入空闲 22,034.6 s。下表按 SideReaL vs Unity 排列，全帧耗时单位 µs，倍率 = `Unity / SideReaL`，胜场为 SideReaL 校噪胜场。

| 工况 | P50 | P95 | P99 | 稳态工作集（MiB） |
|---|---|---|---|---|
| `ecs-render-32k` | 58.33 vs 182.83（**3.135×**，6/6） | 200.75 vs 529.50（**2.638×**，6/6） | 371.20 vs 1,075.75（**2.898×**，6/6） | 61.91 vs 199.89（降 69.0%） |
| `collision-fixed one` | 44.08 vs 138.75（**3.148×**，6/6） | 158.60 vs 868.20（5.474×，4/6） | 539.75 vs 1,560.30（**2.891×**，6/6） | 61.86 vs 145.74 |
| `collision-moving one` | 135.35 vs 844.90（**6.242×**，6/6） | 253.70 vs 1,040.45（**4.101×**，6/6） | 381.20 vs 1,181.25（**3.099×**，6/6） | 62.55 vs 169.35 |

对照 GL 3.3 历史成绩，视觉 P50 倍率较 Stage 22（1.355×）净增 131.3%。较 Stage 19，静态碰撞由 0.791× 反超至 3.148×，SideReaL P50 下降 74.8%，动态碰撞 P50 倍率由 4.394× 净增 42.1%。

**9 项耗时指标原始 54/54 全胜，校噪后 8/9 项 `side_leads`、1 项 `undetermined`、0 项 `unity_leads`。** 静态碰撞 P95 原始 6/6 胜，Unity 自噪声 P90 达 3.639×，校噪后 4/6，低于 5/6 判定门槛。三项 P50 均校噪 6/6 胜，SideReaL 稳态工作集约为 Unity 的 31%–42%。
