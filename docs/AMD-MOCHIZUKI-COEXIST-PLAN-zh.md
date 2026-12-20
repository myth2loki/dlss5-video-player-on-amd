# AMD 第二后端：把 Mochizuki 接进播放器并与 lmxxf 并存

_基线：本仓库 `1894a92` / 0.28.x；对照包 `G:\补帧\OptiScaler-AMD-PreSR\OptScaler-NR-1.12.1`；实测日期 2026-10-30。_

## 1. 结论先说

**这不是"再接一个后端"，而是"给现有 AMD 后端加一根分叉"。**

MochizukiNrRuntime.dll 不提供自己的 API 表，它把 **lmxxf 那张表**原样交回来：

```
MochizukiNrGetApi(6, table{struct_size=176}) -> OK, abi_version 6, 21/21 非空
```

凡是 `src/AmdLmxxfApi.h` 已经做过的事——`kAcceptedAbiVersions`、`ValidateApiTable`、
`HasRequiredFunctions`、租约生命周期的顺序、`LmxxfNrJob`（32 字节）——**一个字都不用改**。
差别只有两处：

| | lmxxf | mochizuki |
|---|---|---|
| 表内 `PrepareFrame` | 真实现 | **拒绝桩**：`INVALID_ARGUMENT`，`"Use MochizukiNrPrepareFrame from the current package"` |
| 帧提交 | `api.PrepareFrame(ctx, &LmxxfNrFrameInfo, &job)` | 独立导出 `MochizukiNrPrepareFrame(ctx, &MochizukiNrFrameInfo, &job)` |

其余 20 个表项（`Create/PrepareSession/RecordInputs/EnqueueHip/RecordOutputs/
ExecuteAfterProducer/Poll/Retire/ResetHistory/Drain/GetStatus/GetLastError/
BeginRecordingExecution/EndRecordingExecution/InvalidateRecording/CollectRecording/GetTimings`）
行为与 lmxxf 一致。

所以正确做法**不是**照 `AmdLmxxfEvaluator.cpp`（约 3500 行）再抄一份，而是把
"帧结构体长什么样、用哪个导出提交"抽成一个分叉点，共享 D3D12 资源、上传、引导纹理、
租约机、读回、编码器交接。

## 2. 实测记录（对真实 DLL，2026-10-30）

写代码之前先跑通的四件事，都是可复现的：

| 探测 | 结果 | 含义 |
|---|---|---|
| `MochizukiNrGetApi(v, 176)`，v=1..5,7,8 | `UNSUPPORTED_ABI` | 只认 6，没有降级空间 |
| `MochizukiNrGetApi(6, 176)` | `OK`，`abi_version=6`，21/21 非空 | 与本仓库现有协商完全同一份契约 |
| `MochizukiNrGetApi(6, 136/144/168/184)` | `INVALID_ARGUMENT` | 表长度是精确契约，不做截断 |
| `table.QueryCapabilities(32)` | `OK`，box `16384x16384`，`history=1`，`gfx1201=1` | 时序历史**可用**，RDNA4 路径正确 |
| `table.PrepareFrame(...)` | `INVALID_ARGUMENT` + `"Use MochizukiNrPrepareFrame..."` | 表内入口是桩，必须走独立导出 |
| `MochizukiNrPrepareFrame(null, info, job32)` | `UNAVAILABLE` + `"PrepareFrame: execution unresolved"` | 失败点是"没有会话"，不是 ABI |
| 真机 Create（flags=0） | `INVALID_ARGUMENT` + `"Create: current package recording ABI required"` | **只接受租约会话**：flags 必须是 `RECORDING_LEASES` 或 `RECORDING_LEASES\|INLINE_QUEUE` |
| 真机 PrepareFrame 扫描（job × frame 尺寸） | job 32 + frame **88** → `UNAVAILABLE "building the network"`；frame 112/92/96… 全部 `INVALID_ARGUMENT "PrepareFrame: bad arguments"` | **1.12.1 的帧结构是 88 字节，没有 depth 块**；112 是 0.0.5/主干加了 depth 之后的形态 |

`sizeof(LmxxfNrJob) = 32`（两个后端同尺寸）。帧结构有 **两个版本**，只能靠调用被接受与否来分辨
（`PrepareFrame` 对"尺寸不对"和"参数为空"给的是同一句话）：

```
88  = struct_size…reset（1.12.1 包；无 depth/depth_state/depth_width/depth_height/depth_inverted）
112 = 88 + depth 块（0.0.5 / 上游主干 / 本仓库 vendored 头文件声明的那一版）
```

所以 `Session::PrepareFrame` 先按 112 试，被 `INVALID_ARGUMENT` 拒后用 88 重试，并记住这次会话
的答案（`MochizukiFrameInfoSize()`）。**1.12.1 上 depth 引导等于不存在**，只有运动矢量可用。
注意 fork 现在的 `LmxxfNrJob` 第四个字段叫 `first_pass_output`（偏移 24），本仓库头里叫
`abi6_reserved`（同偏移同长度，都是 8 字节）——**字节兼容，不读它就行**，不必改头文件。

## 3. 并存怎么放：一个目录，两套资产，按 kind 选

文件集合天然不冲突，所以两套可以放同一个 runtime 目录：

```
amd-neural-runtime/
├─ LmxxfNrRuntime.dll            ← lmxxf 走这里
├─ lmxxf-modules/gfx1201/…       ← lmxxf 算子
├─ shaders/                      ← lmxxf 编解码着色器
├─ native-game-tiled-assets/     ← lmxxf 权重
├─ MochizukiNrRuntime.dll        ← mochizuki 走这里
└─ dlssnr-amd/
   ├─ shaders/     (61 个)
   ├─ aco/         (58 records + 58 shaders + shell-aliases.txt)
   ├─ dlssnr.bin   (147,756,560 B, sha256 2b41c888…f7fbd)
   └─ int4/        (只在开 INT4 时需要)
```

选型落点三处，优先级从高到低：

1. 命令行 `--amd-nr-runtime=mochizuki|lmxxf|auto`（`auto` = 目录里有哪个用哪个，两个都在选 lmxxf，保持现有行为不变）
2. `DLSS5.ini` `[AmdNeural] Runtime=`
3. 菜单：AMD 神经子菜单里一对单选（2 项，符合"每组 2~7 项"的规则）

## 4. 要改的文件（按依赖顺序）

### 4.1 已落地（本次提交，纯新增，不影响任何现有路径）

- `third_party/mochizuki/MochizukiNrApi.h` —— vendored 帧契约：`MochizukiNrFrameInfo`(112)、
  `MOCHIZUKI_NR_FRAME_FLAG_*`(1<<8..1<<16)、两个导出的 PFN 类型、两条 `static_assert`。
- `src/AmdMochizukiApi.h` —— 宿主侧构造：`MakeFrameInfo` / `ApplyTemporalGuides` /
  **`ConvertFrame(const LmxxfNrFrameInfo&, passes)`**。最后这个是把改动压到最小的关键：
  求值器继续只填一份 `LmxxfNrFrameInfo`，分叉就是"转换一下 + 换个导出"。
  （`ConvertFrame` 产出的 `struct_size` 只是头文件的 112；真正下发的尺寸由 Session 按会话协商结果覆盖。）

### 4.2 `src/AmdLmxxfRuntime.h/.cpp`：加载器加一个 kind

```cpp
enum class NrKind { Lmxxf, Mochizuki };
const wchar_t* NrKindModuleName(NrKind kind);   // 两个 dll 名
NrKind NrKindForDirectory(const fs::path&);     // 两个都在 -> Lmxxf（不改现有行为）

bool Load(const fs::path& runtimeDirectory, NrKind kind, std::wstring* error);
NrKind Kind() const noexcept;
PFN_MochizukiNrPrepareFrame MochizukiPrepare() const noexcept;
```

`Load` 内部只有三行不同：模块名、`GetProcAddress` 的名字（`LmxxfNrGetApi` /
`MochizukiNrGetApi`）、以及 Mochizuki 额外解析 `MochizukiNrPrepareFrame`。
**协商循环一个字不动**——实测两边都只认 6。

### 4.3 `src/AmdLmxxfSession.h`：加一个重载

```cpp
// 构造时给 prepare 钩子；为空 = lmxxf 路径，行为与今天逐字节相同
Session(const LmxxfNrApi& api, void* context, bool leases = false,
        PFN_MochizukiNrPrepareFrame mochizukiPrepare = nullptr) noexcept;

bool PrepareFrame(const MochizukiNrFrameInfo& info)
{
    if (!mochizukiPrepare_) return Refuse("PrepareFrame: no Mochizuki prepare hook");
    if (!CanPrepare()) return Refuse("PrepareFrame is out of order");
    job_ = MakeJob();                       // 32 字节，两个后端共用
    // 这里不调 StampJobForAbi：mochizuki 只有 ABI 6，没有 24 字节的历史版本
    const int32_t status = mochizukiPrepare_(context_, &info, &job_);
    if (status != LMXXF_NR_OK) return Fail(status, "PrepareFrame");
    if (job_.handle == nullptr) return Refuse("PrepareFrame returned a null job");
    phase_ = CallPhase::Prepared;
    return Succeed();
}
```

### 4.4 `src/AmdLmxxfEvaluator.h/.cpp`：两处提交点 + 一个配置项

配置里加 `amd_lmxxf::NrKind kind{Lmxxf}` 和 `uint32_t modelPasses{1}`（mochizuki 的 pass 数
是**每帧**的，lmxxf 是网络建好时定死的，所以这个字段只在 mochizuki 路径被读）。

两个 `session.PrepareFrame(frameInfo)` 调用点（当前在 3247 / 3426 行附近）改成：

```cpp
if (config.kind == amd_lmxxf::NrKind::Mochizuki)
    ok = session.PrepareFrame(amd_mochizuki::ConvertFrame(frameInfo, config.modelPasses));
else
    ok = session.PrepareFrame(frameInfo);
```

引导期要补的**唯一**语义差异：style/intensity/tone 在 lmxxf 上是"写文件、重载 DLL、网络按
它编译"；在 mochizuki 上是会话态 `MochizukiNrSetControls(MochizukiNrControls)`，网络重建由
它自己在后台做。所以：

- `Runtime` 增加 `SetControls(const MochizukiNrControls&, std::wstring*)`（依赖 4.5 的控件头）；
- `AmdLmxxfEvaluator::BringUpRuntime()` 里，mochizuki 分支在 `PrepareSession` 之前下发一次
  controls，然后**不**等待网络就绪——首帧建网络要几分钟，期间帧直通。

### 4.5 控件与进度（可以晚一个提交）

Mochizuki 的画面参数全在 `MochizukiNrControls`（约 60 个字段：intensity/style/local_tone/
local_structure/skin_structure/automatic_mask/max_ratio/history_strength/white_point/apply_model/
linear_input/max_passes/drs_mode/preprocess 六个/enlarge_mode/classic_scaler/aco_mode/int4_mixed/
renodx 一整套）。头文件不在发布包里，要从 fork 取
`OptiScaler/dlssnr/backend/mochizuki_runtime/MochizukiNrControls.h`（同 MIT，vendored 到
`third_party/mochizuki/`）。

第一版**建议只接 6 个**：`intensity`、`style`、`local_tone`、`local_structure`、
`skin_structure`、`max_passes` —— 与现有菜单的"风格/强度/多 pass"一一对应，其余保持默认。
`MochizukiNrGetControlDefaults` 需要一个活会话（无会话调用返回非 OK），所以默认值只能拿
结构体零值 + 头文件注释里的 default 作为初值。

`MochizukiNrGetBuildProgress(ctx, &progress)` 给出 `active/completed/total/start_tick/stage[96]`，
正好接现有状态栏——首帧那几分钟**必须**有进度，否则用户会当成卡死（这是与 lmxxf 最大的
体验差异：lmxxf 的建网没有可读进度）。

### 4.6 装配与打包

- `NeuralWorker.cpp` / `OfflineNeuralRenderer.cpp`：`request.amdRuntimeKind` 透传到
  `AmdLmxxfEvaluatorConfig`；日志行 `Neural backend: amd` 后面补 `nr=mochizuki`。
- `src/NeuralPreflight.cpp`：预检按 kind 找对应 DLL + 模型；mochizuki 缺 `dlssnr-amd/dlssnr.bin`
  要在预检就报，而不是等首帧。
- `tools/package_amd_release.ps1` + `package_amd_release.bat`：把
  `MochizukiNrRuntime.dll`、`dlssnr-amd/**` 纳入清单（模型 147MB，建议单独一个
  `-WithMochizuki` 开关，别把默认包撑大一倍）。
- `tests/AmdMochizukiApiTests.cpp`：纯逻辑，不需要 GPU——`ConvertFrame` 的字段映射、
  flags 传递、`reset`/`depth_inverted` 提升、`struct_size` 恒定 112。挂进现有 ctest。

## 5. 风险与坑（都是实测/读源码得来）

1. **首帧建网络几分钟，且改任何"容量"都会重建**：分辨率、`model_scale`、`passes`、
   `max_passes`、`linear_input`、`preprocess`、`compact_transfer`、`enlarge_mode`、
   `int4_mixed` 都算。`max_passes=0`（自动）在降 pass 时保留大分配，只是省 GPU 时间不省显存。
2. **ACO 在 Vulkan 设备创建时定死**：`aco_mode` 改了要重启进程才生效；`dlssnr-amd/aco/`
   不全时自动退回驱动编译器（首启更慢，功能不受影响）。
3. **`_FORCE_INLINE`/`INLINE_QUEUE`/`DIRECT_RECORDING` 一条都别开**：那是 adopted vkd3d
   的路径，Windows D3D12 宿主开了会被 `PrepareFrame` 直接拒（`INVALID_ARGUMENT`）。
4. **不要给覆盖层传 `depth_inverted=1`**：那是游戏反深度的语义；本机合成的深度是正向。
5. **日志分开看**：mochizuki 的初始化/建网/失败都进统一日志（OptiScaler 那边是
   `OptiScaler.log`），播放器这边沿用现有 `neural-worker.log`，但**不要**去找
   `dlssnr_on_amd.log`（那是 daniel 后端的）。
6. **两套资产同目录时不要共享 `shaders/`**：lmxxf 用根 `shaders/`，mochizuki 用
   `dlssnr-amd/shaders/`，串版本会静默编出错的网络。
7. **1.12.1 的 `LOCAL-TEST.txt` 自述未跑 release 测试**；同目录还有 `1.13.0-alpha8`，
   真要上生产先在两版之间做一次同片 A/B。

## 6. 验收（照现有口径，不新造指标）

- `AmdMochizukiApiTests`：字段映射与尺寸，无 GPU。
- 真机：同一段 1080p30 10s 素材，`--amd-nr-runtime=lmxxf` 与 `=mochizuki` 各跑一次，比
  `NeuralEvaluations` / 墙钟 ms/帧 / `history=` 状态行 / 输出帧 framemd5 差异率。
- 并存验收：同一目录两套资产，切 kind 不需要删文件；切回 lmxxf 后行为与今天逐字节一致
  （日志 `abi_version 6, table 176 bytes` 不变）。
- 首帧体验：建网期间必须能看到进度行且在推进；期间帧直通、不报失败。

## 7. 已经跑通的验证（2026-10-30，本机 9070 XT）

探针 `tests/AmdMochizukiRuntimeProbe.cpp`（`build-mz/AmdMochizukiRuntimeProbe.exe <包根>`）：

```
runtime   G://补帧//...//OptScaler-NR-1.12.1//MochizukiNrRuntime.dll
          sha256 176bc30841b0a3f94404a8977f4cf614d70c121dfaf987e16dcc0062f42ae751
ABI       GetApi(6,176) OK / 21 项全非空；1..5、7 全 UNSUPPORTED_ABI
caps      16384x16384 history=1 gfx1201=1
Create    flags=RECORDING_LEASES -> OK（flags=0 -> "current package recording ABI required"）
Prepare   112 被拒 -> 88 接受 -> UNAVAILABLE "building the network"
建网      0s→70s，stage "Creating pipelines" 3/25→20/25，最后 "Finishing"
链         PrepareFrame / RecordInputs / RecordOutputs / Begin / EnqueueHip /
          End / Invalidate / Collect —— 全部 OK(0)
输出      private_output 独立纹理 1920x1080 format 87
          均值亮度 128.26（输入 127.00），mean|产−入| RGB = 3.69
          → 既非黑帧也非原帧；PNG: amd-mochizuki-probe-output.png（平滑渐变，无块效应/接缝）
status    "mochizuki 1920x1080, network 0.00 ms (p95 0.00), 1 frames"（首帧，计时未采集）
```

排错注意：`last_error` 会在协商成功后仍显示 `GetApi: unsupported abi_version`——那是探针自己
用 1..5/7 试出来的**全局**残留错误，不是这次会话的失败，别照它排查。

尚未验证：多帧时序（history）、带运动矢量的一帧、`SetControls` 改风格后的重建、
以及 112 字节的 0.0.5 包（本机只有 1.12.1）。

## 8. 播放器求值器真机验收（2026-10-30，`DLSS5_AMD_NR_RUNTIME=mochizuki`）

`tests/AmdLmxxfEvaluatorSmoke.cpp` 就是产品渲染路径（`OfflineNeuralRenderer` →
`AmdLmxxfEvaluator` → 运行时），改的只是 evaluator 的 `kind`：

```
run 1  300 帧 1080p30          result ok / nativeEvaluations=300 / historyResets=1
       墙钟 8710 ms (29.0 ms/帧)，其中建网 1303 ms
       submit 中位 12.1 ms、最慢 20.3 ms；运行时自报 network 8.32 ms
run 2  seek+preroll 18 帧      ok，18/18 求值
run 3  编码器失败重试 12 帧     ok，NVENC→软件回退策略照旧
run 4  借用 device/queue 3 帧   ok，显存可读（2262 MiB / 15419）
run 5  合成静止序列 24 帧 ×2    ok（见下方"历史"结论）
run 6  文件引导 pan 6 臂 ×20    ok
run 7  真实解码视频 静止/行走    ok
RESULT: ok（95 条断言全绿，exit 0）
```

冷启 vs 热启：首轮建网 66 s（"Creating pipelines" 2/25→23/25），之后每次 **1.3 s**。

**重要未证明项（不要当成已支持）**：给运动矢量/深度之后，产出的帧与不给时
**逐位相同（divergence 0.000）**，而且这个包的 `GetStatus` 根本没有 `history=` 字段
（只有 `mochizuki WxH, network X ms, N frames`）。也就是说 **1.12.1 上的时序历史未观测到任何效果**；
最可能的原因是它的 88 字节帧结构装不下 depth 块（`MochizukiNrFrameInfo` 的 depth 四件套在 112 字节
版本里），而历史融合需要 depth。smoke 里相关断言已按后端分开：mochizuki 只打印 `note`，不再假装
"engaged"。

### 产品选择链路（A，已接完）

- **类型**：`NeuralRenderTypes.h` 加 `AmdNrRuntime{Lmxxf,Mochizuki}` + `AmdNrRuntimeName/ParseAmdNrRuntime`；
  `NeuralRenderRequest::amdNrRuntime`（**默认 mochizuki** —— 它一次建网、之后从这张网出图；
  lmxxf 仍在菜单里可选）。
- **协议**：worker 参数 `--amd-nr-runtime`（只在非默认时发，即只有 lmxxf 才发），
  旧 helper 收到的命令行逐字节不变。
- **端到端**：`RenderSettings::amdNrRuntime`（聚合初值同步）→ `NeuralJobInputs` → `StageExport::Job`
  → `NeuralRenderRequest` → `AmdLmxxfEvaluatorConfig.kind`。
- **持久化**：`[AmdNeural] Runtime=lmxxf|mochizuki`，读在 `ReadSavedAmdNrRuntime()`，
  与 Style 同一节一起保存。**ini 里没有这一项时走默认（mochizuki）**；
  已有的 `Runtime=lmxxf` 会继续生效，改默认不会覆盖别人机器上存下来的选择。
- **缓存键**：`AmdNeuralSettingsDocument()` 首行是 `backend=amd-<runtime>`，**函数签名里的默认
  runtime 跟产品默认一致（mochizuki）**，所以省略参数写出来的键不会描述另一个后端的画；
  显式 lmxxf 的键仍逐字节是 `backend=amd-lmxxf`（`AmdLmxxfApiTests` 用显式 wrapper 钉住这一点）。
  两个后端不会互相命中缓存。
- **菜单风格/Passes 真的生效**：`MochizukiNrSetControls` 已接。控件结构的 **struct_size 由运行时决定**
  （`GetControlDefaults` 只接受包自己的尺寸，1.12.1 与我们 vendored 的 2026-10-28 头不同），
  所以 `Runtime::MochizukiControlsSize()` 探一次、把头部字段拷进该尺寸的零填充 payload。
- **预检**：mochizuki 树不走 lmxxf 的摘要锁（它没有本仓库钉住的 SHA256SUMS），改查
  `MochizukiNrRuntime.dll` / `dlssnr-amd/dlssnr.bin` / `dlssnr-amd/shaders` 三个必要物。
- **打包**：`tools/package_amd_release.ps1` 的布局校验允许 mochizuki-only 树，清单里两个 DLL 都记 SHA256。

回归：全量 `cmake --build build-ninja` 绿（`/W4 /WX`），`PolicyTests` 406 例全过，
smoke 七个 run 全绿（300 帧 30.2 ms/帧、submit 中位 12.5 ms、带 controls 日志）。

⚠️ 同一份 smoke 在**本机 lmxxf 包**上 run 5–7 报 `history=off`（run 1–4 全绿）。逐点审过本次改动对
lmxxf 路径的六个接触面（Load、assets 目录、lease 标志、Session 的 prepare 钩子、PrepareFrame 分叉、
WaitForMochizukiNetwork 早退）都是行为中性的，判断是本地包/时序模式既有问题，不是这次引入的；
需要在 lmxxf 侧单独确认 `DLSS5_TEMPORAL_MODE`。

## 9. UI 开关（A + C，已落地）

**位置**：`DLSS → Neural presets` 子菜单，紧跟 AMD style 单选块之后：

```
── AMD style: what the model is asked for ──
   Style 0 / Style 1 / Style 2
──────────────────────────────
   AMD runtime: which network draws the frame      (灰标题)
 ✓ lmxxf · HIP modules (default)
   mochizuki · Vulkan, builds its network once
```

- ID 段：`IDM_NEURAL_AMD_RUNTIME_FIRST = 498`，`_COUNT = 2`（避开 495-497 style、480-486 scale/history）。
- 本地化：`Localization.h` 三个键（`menu.amd_runtime_header/_lmxxf/_mochizuki`）。
- 同步：`SyncFeatureMenuState` 里 `CheckMenuRadioItem` + NVIDIA 上两项一起 `MF_GRAYED`。
- 动作：`SetAmdNrRuntime()` —— 与 `SetAmdStyle()` 同一条重启路径（`DetachLivePlayback` →
  `StopLiveNeuralSession` → `PerformSeek` → `StartLiveNeuralSession`，暂停态走
  `SchedulePausedSettingsPreview`），随后 `SaveVideoSettings()` 写 `[AmdNeural] Runtime=`。
- 启动页状态行会明说当前是哪个：`lmxxf · N files` / `mochizuki · model and shaders present`。

验收（本机，2026-10-30）：

| 指标 | 结果 |
|---|---|
| 全量构建（含播放器/worker/测试，`/W4 /WX`） | 绿 |
| `PolicyTests` | 406 例全过（菜单分组规则含在内） |
| `PlayerUiRegressionTests` | 64 例 / 3062 断言 / **22 failures** |
| 同上，但把我的改动 `git stash` 掉重编 | **同样 22 failures**（`export_stages_dialog_test`、
  `neural_settings_dialog_test`、`encoder_settings_dialog_test`）→ **本次改动净增 0** |
| `[AmdNeural] Runtime=lmxxf` 落盘 | 已由测试进程写入，说明保存路径通 |

## 10. 选中 mochizuki 时弹"NVIDIA 驱动太旧"——根因与修复（2026-10-30）

现场：选中 mochizuki 后弹 `Neural rendering needs a newer NVIDIA driver / 570.29 < 610.47`。
日志（`build-ninja/DLSSVideoPlayer.log`）里的真相是两件事叠加：

```
[07:33:10] AMD neural runtime identified: digest 73 ms over 707 files   ← 走的是 lmxxf 的摘要锁
[07:33:29] Active neural session ended early: kind=preflight
           detail=The AMD neural runtime directory could not be resolved; ...
```

1. **包不在运行时目录里**：播放器只解析一棵树（`amd-neural-runtime/` 或 `DLSS5_AMD_RUNTIME_DIR`），
   而里面只有 lmxxf；worker 按 kind=mochizuki 找 `MochizukiNrRuntime.dll` 失败 → Preflight。
2. **失败被误报成 NVIDIA 驱动问题**：`NoteNeuralFailure` 只判断
   `failure==Preflight && ClassifyNeuralDriver(detectedGpu)!=Ok`，**没看后端**；这台机器上
   `detectedGpu` 是 NVIDIA（570.29），于是 AMD 的"包缺失"被翻译成"换个 NVIDIA 驱动"。

修复：
- `NoteNeuralFailure`：driver-floor 分支加 `neuralBackend == Nvidia` 前提，AMD 的 Preflight
  现在显示它自己的 detail。
- `PrepareAmdRuntime`：按 kind 分叉。mochizuki 不再跑 lmxxf 的 707 文件摘要锁与 manifest 校验，
  改为对 `MochizukiNrRuntime.dll` + `dlssnr-amd/dlssnr.bin` + `dlssnr-amd/shaders/**` 做身份摘要，
  缺件时明确说缺什么。
- `StageExport` / `OfflineNeuralRenderer`：解析失败文案点名**缺哪个模块、在哪个目录找的**
  （旧句 "put amd-neural-runtime beside the module" 对已经这么做过的人只会误导）。
- `StageExport` 的解析补上 `job.amdNrRuntime`（原来写死 lmxxf）。
- smoke 的 borrowed-device 臂新建 config 时漏了 `kind`，一直悄悄在测 lmxxf → 已补。

部署：把 `MochizukiNrRuntime.dll` + `dlssnr-amd/` 放进**同一个** `amd-neural-runtime/`（与 lmxxf
并存，文件名不冲突）。已在本机 `F:/dlss5-video/dlss5-video-amd/amd-neural-runtime/` 完成，
smoke 以该目录跑 300 帧全绿（31.2 ms/帧，热建网 1.5 s）。

## 11. 建网时间：ACO 打开、顺序修正、等待状态（2026-10-30）

原来的首帧等待是 **66–73 s**（`Creating pipelines 3/24 → 24/24`，驱动在编译网络）。三个发现：

1. **`aco_mode` 一直是 0**。`MochizukiNrControls` 的零值不等于运行时默认值：文档默认 ACO 开（1），
   而零初始化＝关。包里的 `dlssnr-amd/aco/`（58 records + 58 shaders + shell-aliases）因此从未被用过。
2. **下发顺序错了**。ACO 在 **Vulkan 设备创建时**定死，而设备在 `PrepareSession` 里创建；
   我们原来在 `PrepareSession` 之后才 `SetControls`，所以即使写 1 也只会得到
   “ACO mode applies on the next game start”。现在 mochizuki 的 `SetControls` 移到 `PrepareSession` 之前
   （lmxxf 顺序不变）。
3. **运行时的日志默认是关的**（`MochizukiNrSetLogging`），所有 ACO / pipeline / 建网决策都在
   `<包根>/mochizuki_nr.log`，不打开就只能看到状态码。已在 bring-up 里打开。

实测（9070 XT，`mochizuki_nr.log` 的 phase 归因）：

```
ACO=0，驱动 LLPC 缓存冷（首次）     graph build 66–73 s   pipelines 66 s（24 条驱动编译）
ACO=1，删掉 AMD VkCache 后           graph build 6.41 s    pipelines 5.11 s（29 条 PAL 导入）
ACO=0，同状态                        graph build 6.81 s    pipelines 5.33 s（24 条）
ACO=1，稳态（已有缓存）              graph build 1.49 s    pipelines 0.23 s
```

- 删除的只是 `%LOCALAPPDATA%\AMD\VkCache`（250 MB，可重建）。**`AMD\DxcCache`（6.4 GB）动不了**
  （`Permission denied`，被占用），所以“完全首次”的对照做不了 —— 上面 ACO=0 那一行吃到的是它，
  这也意味着 66–73 s 是一次性成本，落在 LLPC 的编译缓存里，**换驱动版本才会再次支付**。
- `GetInfo` 现已上报 `aco_requested=1 / aco_effective=1`（`Runtime::Info`，结构尺寸同样是按包探测的，
  1.12.1 的 `MochizukiNrInfo` 与我们 vendored 头不同长）。
- `mochizuki_nr.log` 里的 `ACO records 58/58 match aco/shaders` 与
  `ACO network ready: 29 imported pipelines` 是 ACO 真的生效的证据，不是“设了就算”。

### 等待状态

新阶段 `NeuralRenderPhase::BuildingNetwork`（追加在枚举末尾，`IsKnownPhase` 同步放宽）：

- worker 在 `evaluator.Initialize()` 之前发一条该阶段的 progress（只有 AMD+mochizuki）；
- 播放器 `warm_up` 多一步 `BuildingNetwork`，文案
  `building the network (a first build takes about a minute, later ones seconds)`；
- `StateForProgressPhase` 把它映射到 `Acquiring`（会话还在起，不是渲染停滞）。

也就是说：第一次（或换驱动后）那次 60 多秒，缓冲窗现在会明说是**在建网**，而不是冻在
“0.0 s buffered”。

## 12. Mochizuki 选项进 Neural settings（与 lmxxf 分开）

**右栏按运行时生成，不是共用**：`BuildNeuralSettingControls` 在 AMD+mochizuki 时调用
`BuildMochizukiCostGroup`，lmxxf 走原来的列。区别：

| lmxxf 右栏 | mochizuki 右栏 |
|---|---|
| Passes（含 0.5× Small） | Passes（1/2/3，无 Small —— Small 是 lmxxf 的 0.44 网络） |
| Skin protect（多 pass 蒙版）、Chained history | **Highlight guard**（1.00–8.00，默认 2.00） |
| Multi-pass predict / skip | **History strength**（0–100 %） |
| Temporal mode（Off/Fast/EMA/EMA+detail） | **Render the network**（关＝原帧直通，A/B） |
| Stability（Off/Low/Medium/High） | **Preprocess · auto exposure, filmic** |
| Guides | **INT4 mixed network** + Guides |

窗口标题带上运行时名（`Neural settings · mochizuki`），切换运行时会**重建面板**（两套列共用坐标，
就地改不了）。

**数据链路**（一个结构，一条参数，一个 ini 段）：

```
MochizukiOptions (NeuralRenderTypes.h)
  → RenderSettings.mochizuki → NeuralJobInputs → StageExport::Job
  → NeuralRenderRequest.mochizuki → 命令行 --amd-mochizuki="k=v,..."（默认值不发）
  → AmdLmxxfEvaluatorConfig.mochizuki → MochizukiNrSetControls（PrepareSession 之前）
```

- **默认值＝空串**：默认面板不发参数，老 helper 的命令行逐字节不变，缓存键也不变。
- **缓存键**：`AmdNeuralSettingsDocument` 多一项 `mochizuki=`，**仅在 mochizuki 且非默认时**写入；
  lmxxf 的键逐字节不变（PolicyTests 钉住）。
- **ini**：`[AmdNeural] MochizukiMaxRatio / MochizukiHistory / MochizukiApply / MochizukiPreprocess /
  MochizukiInt4 / MochizukiDrs`。**Intensity / Local tone / Local structure / Skin structure /
  Automatic mask 不在其中**——它们就是 `[NeuralSettings]` 的那五个键，建 job 时拷进去，
  避免两处写同一个值。
- **会重建网络的项**：Preprocess、INT4（运行时的规则），这两条在 tooltip 里写明了。
  `drs_mode` 只走 ini（视频一个 job 一个分辨率，面板上不占位）。
- **真机验证**（`DLSS5_MZ_OPTIONS` 喂同一个 wire 格式给 smoke）：
  `controls(intensity=1.250 style=1 tone=0.50 structure=1.50 skin=0.75 mask=0)`，
  `prep(want=1 latch=1 active=1 mode=1 curve=3)` —— 值真的到了运行时，不只是到了我们的结构体。

### 已知缺口（不要在文档里假装有）

- **Color strength 在 AMD 上是死的**（两个运行时都一样）：它是每帧字段，求值器恒发 1.0。
  NVIDIA 的 add-on 会读它，所以这一栏只在 NVIDIA 上有效。要修就同时改 lmxxf 的渲染，
  属于另一轮（会改变既有 lmxxf 出片）。
- **Intensity 上限仍是 1.00**（`kIntensityMax`，NVIDIA 实测 >1 无效），而 mochizuki 接受 0–2。
  放开它要动 `CanonicalNeuralSettings` 的折叠规则和缓存身份，没做。
- `linear_input` / `max_passes` / `compact_transfer` / `enlarge_mode` / `classic_scaler` /
  RenoDX 整块（`reno_*`）没有进面板：前三项要么是重建项要么没有画面差别，后两块是另一张网络。

## 13. 画质 A/B：mochizuki 到底比 lmxxf 好在哪（2026-10-30）

观感上"mochizuki 更好看"这件事，可以测，但不能用一个数测。下面这套是实际跑出来的，
连同**两个被我判为不可用**的指标一起记下来，免得下次又拿它们下结论。

### 13.1 测法

新增 `tests/AmdNrAbCompare.cpp`（`tests/HardwareTests.cmake` 里用 `dlss_video_player_test()` 建目标，
**不注册 ctest**——它不是断言型测试，是量具；一个量具没有 pass/fail，只有读数），
配套指标脚本 `tools/ab-metrics/ab_metrics.py`：

```
AmdNrAbCompare <runtimeDir> <input.bgra> <w> <h> <fps> <frames> <outDir>
  -> <outDir>/lmxxf/NNNNN.bgra 与 <outDir>/mochizuki/NNNNN.bgra
```

输入是 **raw BGRA 序列而不是视频文件**：解码在外部做一次，两个 arm 读到逐字节相同的帧，
不会有一个 arm 在解码器上赢。引导场由渲染器自己算（同一套 estimator），也不手动喂。

素材：`tools/benchmark/fixtures/demo-capture-20260912.mp4`，

```
crop=1280:720:500:149      # 砍掉播放器面板控件栏与左右黑边，只留画面
mid.mkv                    # ffv1 rgb24 无损
  -> truth.bgra / truth720.bgra       # 无损下采样到目标尺寸（640x360 那份 scale 过）
  -> input.mp4 / input720.mp4         # 同尺寸 x264 crf28，模拟低码率源
```

两份都从**同一个 mid** 派生，所以帧索引严格一致（66 帧 / 30 fps / 2.2 s），不需要对齐。

### 13.2 数据

**640×360**（左＝与真值比，越小越好；temporal 是无参考的帧间运动比）

| | PSNR↑ | 平坦区噪声↓ | 误差抖动↓ | temporal | 高频细节 | 色偏↓ | **低频闪烁↓** |
|---|---|---|---|---|---|---|---|
| 真值 | — | 0 | 0 | 1.000 | 1.000 | 0 | **7.55** |
| 压缩输入（未处理） | 33.96 | 2.27 | 3.34 | 0.944 | 0.962 | 0.662 | **7.35** |
| lmxxf | 25.25 | 8.78 | 10.27 | 1.283 | 1.038 | 0.458 | **10.32** |
| mochizuki | **27.74** | **6.78** | **7.12** | **1.083** | 0.945 | 1.750 | **8.44** |

**1280×720**

| | PSNR↑ | 平坦区噪声↓ | 误差抖动↓ | temporal | 高频细节 | 色偏↓ | **低频闪烁↓** |
|---|---|---|---|---|---|---|---|
| 真值 | — | 0 | 0 | 1.000 | 1.000 | 0 | **8.95** |
| 压缩输入 | 37.28 | 1.94 | 2.51 | 0.958 | 0.976 | 0.634 | **8.68** |
| lmxxf | 26.24 | 9.73 | 9.18 | 1.252 | 1.017 | 1.365 | **11.20** |
| mochizuki | **27.36** | 9.73 | **7.36** | **1.117** | 0.935 | **0.280** | **9.97** |

每帧网络耗时（runtime 自报）：mochizuki 更快，也更稳。

| | lmxxf | mochizuki |
|---|---|---|
| 640p 单帧网络 | 3.22 ms | **1.98 ms**（p95 2.02） |
| 720p 单帧网络 | 8.79 ms | **3.48 ms**（p95 3.53） |
| 66 帧全程 | 2693 / 3225 ms | **2179 / 2540 ms** |

### 13.3 结论

**唯一跨分辨率稳定的差异是低频时间稳定性**（先把画面 4× 均值池化去掉高频，再算时间二阶差分
`|y[2:] - 2y[1:-1] + y[:-2]|`，即"每帧重新摇一次"的程度）：

| | 内容本身 | mochizuki | lmxxf |
|---|---|---|---|
| 640p | 7.55 | 8.44（+12%） | 10.32（**+37%**） |
| 720p | 8.95 | 9.97（+11%） | 11.20（**+25%**） |

即 **lmxxf 每帧都在重新决定画面，mochizuki 基本贴着内容走**。这是观看时最容易察觉的劣化
（运动镜头里的"沙沙"感），也正是"看起来更好"最可能的来源。

次要结论，方向一致但幅度小：
- PSNR 一致略好（+2.5 dB @640p、+1.1 dB @720p）。
- **锐度是 lmxxf 略强**（高频能量 +3.8% @640p / +1.7% @720p；强边缘梯度比 1.006，mochizuki 0.915，
  均为 640p）。喜欢"更锋利"的观感，lmxxf 反而更醒目；代价就是上面那 2~3 倍的额外抖动。

### 13.4 两个被剔除的指标（不要在别处引用）

换一个分辨率就**方向翻转**，按"换个尺度还能不能复现"的判据作废——不是"分不开好坏"，
而是"分得开但结论不稳定"：

| 指标 | 640p | 720p |
|---|---|---|
| 平坦区噪声 | mochizuki 好 23%（6.78 vs 8.78） | **打平**（9.73 vs 9.73） |
| 色偏 | lmxxf 好（0.458 vs 1.750） | **mochizuki 好**（0.280 vs 1.365） |

它们测的是"这一帧内容 + 这一个缩放比的巧合"，不是运行时的性质。

### 13.5 ⚠️ PSNR 单独用会得出反向结论

两个后端的 PSNR（25~27）**都远低于什么都不做的压缩输入（34~37）**。照这个数读，结论会是
"神经渲染在毁画"。不成立：降噪和细节重建本来就会偏离原始像素，PSNR 惩罚一切重建。

本轮一开始就是被这个数带偏的，第一版报告写成"后端把噪声放大 3~4 倍"，实际是**指标实现错了**
（加权残差没除以权重和）**加上取帧取错了**（`-frames:v 1` 取的是第 0 帧，不是你以为的那帧；
序列要 `-vf select=eq(n\,30) -fps_mode passthrough`）。两次都靠"已知好/已知坏对照"发现的。

### 13.6 复现

```bash
# 两个后端各渲染一遍（同一份输入；outdir 下得到 lmxxf/ 与 mochizuki/ 两套帧）
./build-ninja/AmdNrAbCompare.exe amd-neural-runtime input.bgra 1280 720 30 66 frames

# 指标（需要 numpy；代码在 tools/ab-metrics/ab_metrics.py）
python tools/ab-metrics/ab_metrics.py <workdir> 1280 720 --frames frames
```

`<workdir>` 里要有 `truth.bgra`（干净参考）、`input.bgra`（喂给运行时的退化序列），
以及 `--frames` 指的那层目录下的 `lmxxf/NNNNN.bgra` 与 `mochizuki/NNNNN.bgra`。
输出列与本节的表一一对应，标定用的 640p/720p 数据可由上面的命令复算出来。

### 13.7 没覆盖的

- **单段素材、66 帧**。换片、换内容类型（动画 / 胶片颗粒 / 高对比夜景）结论可能不同。
- **两边都是各自默认配置**：lmxxf 默认 2 passes，mochizuki 1 pass。所以 mochizuki 是**用更少的
  计算量做到了更稳**，这个方向对结论有利，但"同 pass 数对比"没做。
- 只测了 `--amd-nr-runtime` 两条默认路径，没测 INT4 / Preprocess / 不同 Highlight guard。
- 素材是 1080p 录制下采样 + x264 重压，不是真实低码率片源。

## 14. ACO 到底开没开：读哪一行才算数（2026-10-31）

**结论：默认开着，而且在本机（9070 XT / 26.10.1 LLPC）确实生效。**

代码侧：`AmdLmxxfEvaluator::ApplyMochizukiControls()` 里 `controls.aco_mode =
AcoModeFromEnvironment()`，即**默认 1（开）**，只有环境变量 `DLSS5_MZ_ACO=0` 才关。
面板上没有这个开关——ACO 在 Vulkan 设备创建时就定死了，改它必须重建会话，所以只留了
环境变量这一个逃生口。

### 14.1 判据（三个来源，按可信度排）

1. **运行时自己的日志** `amd-neural-runtime/mochizuki_nr.log`，建网时会连着写三行：

   ```
   [mochizuki] ACO records 58/58 match aco/shaders; shells native=53 alias=5 self=0
   [nr] ACO network: pipeline binaries on AMD Radeon RX 9070 XT, 26.10.1 (LLPC) (driverVersion 0x008001a0)
   [mochizuki] ACO network ready: 29 imported pipelines
   ```

   以及每帧 input 行里的 `aco=1`。**必须看到 `ACO network ready: 29 imported pipelines`**，
   光有 `ACO records 58/58 match` 只说明包里的记录文件对得上，不代表导入成功。

2. **探针读数**（`build-mz/AmdMochizukiRuntimeProbe.exe`，见 14.3 复现）：

   ```
   --- step 6b SetControls (aco_mode is decided here) ---
     SetControls -> OK (struct_size 532), aco_mode requested=1 (DLSS5_MZ_ACO=0 turns it off)
     ACO: requested=1 effective=1
     session: network 1920x1080, passes=1, build 1.719839 s
   ```

   `requested` 是我们给的值，`effective` 是运行时实际走成的。**两者都是 1 才算开**；
   失败时 `effective=0` 且括号里带 `aco_fallback` 的原因文本（驱动编译 / PAL 拒绝）。

3. 播放器日志 `run-fg/DLSSVideoPlayer.log` 的 `  ACO: requested=1 effective=?` 行
   （`AmdLmxxfEvaluator` 在建网后打印）。**这行只在网络真的建起来后才出现**，
   receipt 里 `failure=cancelled` 的会话不会有。

### 14.2 🐞 三个会让"ACO 没开"被误判成"开了"的坑

- **别用建网耗时判断。** 冷启动时 ACO 是 1.5 s vs 驱动编译 66 s，看着很好分；
  但 `dlssnr-amd/pipeline.cache` 一旦命中，**关掉 ACO 也只有 1.38 s**（实测），
  和开着的 1.72 s 分不开。所以耗时是旁证，`aco_effective` 才是判据。
- **别在 `PrepareSession` 之后立刻读 `GetInfo`。** 那时网络还没建，
  `aco_effective` 恒 0、`model_w/h` 是 0x0、`build_seconds` 是 0——
  这是"还没发生"，不是"失败"。必须在首帧建网之后读（播放器在
  `WaitForMochizukiNetwork()` 之后读，探针在 step 9-13 之后读）。
- **`SetControls` 夹在 Create 与 PrepareSession 中间。** 早于 Create 会被拒：
  `set-controls before the session exists | GetApi: unsupported abi_version`；
  晚于 PrepareSession 则 ACO 已经定死，值到了也不改（运行时原话是"next game start"）。

### 14.3 复现

```bash
source /f/tmp/msvcenv.sh
cl /nologo /std:c++20 /EHsc /MD /O2 /W4 /WX /D NOMINMAX /D _CRT_SECURE_NO_WARNINGS \
   /D WIN32_LEAN_AND_MEAN /D UNICODE /D _UNICODE /c /Fo:build-mz/AmdMochizukiRuntimeProbe.obj \
   tests/AmdMochizukiRuntimeProbe.cpp /I src /I third_party/lmxxf /I third_party/mochizuki
link /nologo /OUT:build-mz/AmdMochizukiRuntimeProbe.exe \
   build-mz/AmdMochizukiRuntimeProbe.obj build-mz/AmdLmxxfRuntime.obj \
   bcrypt.lib d3d12.lib dxgi.lib ole32.lib

./build-mz/AmdMochizukiRuntimeProbe.exe 'F:\dlss5-video\dlss5-video-amd\amd-neural-runtime'
# 对照（已知坏）：关掉，requested=0 effective=0
DLSS5_MZ_ACO=0 ./build-mz/AmdMochizukiRuntimeProbe.exe 'F:\dlss5-video\dlss5-video-amd\amd-neural-runtime'
```

探针要传**绝对路径**的 runtime 目录：传相对路径 `amd-neural-runtime` 会在
`LoadLibraryExW` 上失败（GetLastError=87），看着像包坏了其实是参数问题。

## 15. 上游新版怎么处理：0.0.8.1 与 C ABI 是两条线（2026-10-31）

**结论：`DLSSNR-AMD-Vulkan-Windows-0.0.8.1-preview` 不能直接集成，原因不是版本旧，
而是它没有那套 C ABI。**

### 15.1 证据：它导出什么

| 模块 | 大小 | 导出函数 | 能否当 runtime 用 |
|---|---|---|---|
| `reshade/dlssnr_amd.addon64` | 6.12 MB | `AddonUninit`、`NAME`、`DESCRIPTION` | 否（ReShade addon，要 ReShade 宿主） |
| `optiscaler/asi/dlssnr-amd.asi` | 8.15 MB | `InitializeASI` | 否（OptiScaler 插件入口） |
| 我们的 `MochizukiNrRuntime.dll`（1.12.1） | 1.47 MB | `MochizukiNrGetApi`、`PrepareFrame`、`SetControls`… 共 11 个 | 是 |

两个 0.0.8.1 模块里 `grep -a "MochizukiNr"` 命中 **0 次**：不只是没导出，
那套命名在二进制里根本不存在。所以 `LoadLibraryExW` + `GetProcAddress` 全路径
（`src/AmdLmxxfRuntime.h` 的握手）在它上面无法成立。

**两条线是不同发行版**，版本号不可比：

- **DLSSNR-AMD** 0.0.8.1（2026-10-31 编译）= 最新实现，游戏注入形态
  （ReShade addon / OptiScaler 插件），带 4 个网络、Passes 1–30、wilsjo2 style。
- **OptScaler-NR** 1.12.1 / 1.13.0-alpha8 = 同一套 Vulkan 实现的**可独立加载外壳**，
  提供 `MochizukiNrRuntime.dll` 与那 11 个导出。我们集成的是这条线。

### 15.2 资源层面：同源，且 0.0.8.1 是超集

逐字节对比（我们 `amd-neural-runtime/dlssnr-amd` vs 0.0.8.1 的同名目录）：

| 项 | 我们（1.12.1） | 0.0.8.1 | 对比结果 |
|---|---|---|---|
| `aco/records` | 58 | 101 | 我们 58 条**全部命中且逐字节相同**；多出 43 条属新网络 |
| `shaders` | 61 项 | 63 项 | 61 项里 54 个逐字节相同，4 个 `.txt` 差几个字节（换行/常量），`.spv` 全同 |
| `int4/` | 有 | 有（无 `pipeline-binaries`、`pipeline.cache`） | 同构 |
| `dlssnr.bin` | 147,756,560 B | **不含** | 0.0.8.1 要安装时从 `nvngx_dlssnr.dll` 310.9.16/310.8.0 提取 |
| `dlssnr-small.bin` | **不含** | 也不含（同需提取） | small 是 CC_SMALL_FP8 的权重 |

所以：**我们跑的正是 0.0.8.1 里的 CC_SILVER_AARDWOLD（310.8.0）网络**，
新包对这条网络没有任何字节级改进；它多出来的 43 条记录属于
CC_SMALL_FP8 / EXPERIMENTAL / INT4_MIXED，缺了新 DLL 与模型都用不上。

### 15.3 真能升级的那一半：`network_model`

`MochizukiNrControls::network_model` 早就存在（`third_party/mochizuki/MochizukiNrControls.h:187`）：

```
/* 0: 310.8.0 original, 1: 310.9.16 small (default). Rebuilds; owns upstream model selection. */
```

**播放器从来没给它赋过值**（`ApplyMochizukiControls` 里只有零初始化 = 0 = original）。
探针现在可以用 `DLSS5_MZ_NETWORK=1` 试 small。实测结论要分开说：

- 对 **1.12.1** 的 DLL：`SetControls` 接受 `network_model=1`，建网成功（2.10 s）、
  `ACO effective=1`，但**输出与 original 逐位相同**（129.567131 / 5.073529，
  连 `persist:` 行数都一样 14 行）→ 这个字段在该版本上被接受但没有实现切换。
  要真拿到 small，需要带 `dlssnr-small.bin` 且实现了该分支的 DLL。
- 对 **1.13.0-alpha8** 的 DLL：ABI 协商 `6 / 176`（与本仓库头文件一致）、
  `SetControls(532)` 通过、探针 `RESULT: ok`。它自带 `dlssnr-small.bin`
  （113,917,248 B）与 62 条记录，是**目前唯一可用的、比 1.12.1 新的 C ABI 版本**。

### 15.4 所以怎么办

1. **等**：OptScaler-NR 发行版跟到 0.0.8.1 的实现（拿到 4 个网络 + 新 ACO）。
   这是唯一能吃到 0.0.8.1 全部能力的路。
2. **先升到 1.13.0-alpha8**：只换 DLL + `dlssnr-small.bin` + 新 `aco/shaders`，
   ABI 已验证兼容；再在面板加 `network_model` 选项，做一次 A/B（照 §13 的量具）。
   风险：alpha 版，且 small 网络的实际画质/速度还没测。
3. **写 ReShade 宿主**：不推荐。addon 要 Present 钩子、纹理管理与 ImGui，
   等于把播放器改成游戏宿主。
4. 想要 0.0.8.1 的模型，必须自备 `nvngx_dlssnr.dll`（310.9.16 最好），
   用它的 `model-tools\dlssnr_extract_model.exe` 提取 `dlssnr-small.bin` /
   `dlssnr.bin`；本机目前没有这个 NVIDIA DLL。

### 15.5 已落地：运行时升到 1.13.0-alpha8 + 面板可选网络（2026-10-31）

按方案 2 执行完毕，改动分三块：

**运行时包**（`amd-neural-runtime/`，不进 git）

| 文件 | 之前（1.12.1） | 现在（1.13.0-alpha8） |
|---|---|---|
| `MochizukiNrRuntime.dll` | 1,465,632 | **1,697,568**（导出表不变，11 个） |
| `dlssnr-amd/aco/records` | 58 | **62** |
| `dlssnr-amd/shaders` | 61 项 | **62** |
| `dlssnr-amd/dlssnr-small.bin` | 无 | **113,917,248**（新增） |
| `dlssnr-amd/dlssnr.bin` | 147,756,560 | 保留不动（310.8.0） |
| `dlssnr-amd/dlssnr-int4.bin` | 53,211,392 | 保留不动 |

1.12.1 的 DLL / `aco` / `shaders` 备份在 `F:\dlss5-video\mz-backup-1.12.1\`
（故意放在 runtime 目录外，否则打包脚本会把备份一起打进包）。

**代码**

- `MochizukiOptions::networkModel`（0 original / 1 small），进 `FormatMochizukiOptions`
  的 wire（`network=%u`，`ParseMochizukiOptions` 要求 12 个键齐全，越界值直接拒）
  与缓存键（`mochizuki=...` 整行进 settings 文档）。
- `ApplyMochizukiControls` 写 `controls.network_model`；**文件缺失时回退到 0 并记日志**，
  不让"面板说 small、渲染跑 original"这种情况静默发生。
- 面板：Mochizuki 组第一行加 Network 下拉（Mochizuki 组整体下移 24 px，最低控件
  312+top，仍在 486 设计高度内）；ini 键 `[AmdNeural] MochizukiNetwork`。
- `runtimeDigest` 把 `dlssnr-small.bin` 也算进身份（存在才加）。

**实测**

| 项 | original（0） | small（1） |
|---|---|---|
| 探针（1920x1080 梯度帧）mean luminance | 129.567131 | 128.084412 |
| 探针 mean \|输出−输入\| (RGB) | 5.073529 | 7.361313 |
| 建网 | 2.32 s | **1.56 s** |
| 模型 pack | `dlssnr.bin (599 entries)` | `dlssnr-small.bin (255 entries)` |
| ACO | effective=1（28 条管线） | effective=1 |

端到端（`--render` 同一段 2 秒、48 帧，`MochizukiNetwork` 0 vs 1）：
SSIM **0.9896**（Y 0.9879），两版确实不同；同一网络重跑 SSIM **1.000000**，逐位一致。
测试：PolicyTests 407 全过、AmdLmxxfApiTests PASS、RenderSettingsTests 静默通过、
UI 回归 65 用例 22 失败（与基线同为 22，无新增）。

### 15.6 运行时再升一版：1.13.4（2026-11-03）

上游 OptScaler-NR 出到 **1.13.4**（`G://补帧//OptiScaler-AMD-PreSR//OptScaler-NR-1.13.4`，
DLL 2026-10-31）。只换了 `MochizukiNrRuntime.dll`：`1,697,568 -> 1,797,920` 字节，
`sha256` 前 12 位 `f76252d1df1f`；`dlssnr-amd/` 下 452 个 `aco` + `shaders` 文件
**逐字节相同**，`dlssnr.bin` / `dlssnr-small.bin` 的 md5 也与旧包一致，所以这次升级
不动资源、不动模型。旧的 1.13.0-alpha8 DLL 备份在
`F://dlss5-video//mz-backup-1.13.0//`（runtime 目录外，免得被打进包）。

验证（9070 XT / 26.10.1）：

| 项 | 1.13.4 |
|---|---|
| ABI 协商 | `6 / 176`（与仓库头文件一致，未改代码） |
| `SetControls` | `OK (struct_size 532)` —— 控制块尺寸没变，**不需要同步头文件** |
| ACO | `requested=1 effective=1` |
| 建网 | original **2.01 s** / small **1.64 s** |
| 探针输出 | original 129.567131 / 5.073529；small 128.084412 / 7.361313（与 1.13.0-alpha8 **数值相同**） |
| 端到端 | 同一段、同一 ini：两版 SSIM **1.000000**（Y/U/V 全 1.0），逐位一致 |

结论：1.13.4 是**行为中性**的稳定性升级。官方 README 说明它做的是生命周期重构
（跨 API 无关队列的等待、**显存泄漏**、**着色器取消**、26.9.2+ 驱动修复）——对离线
整片渲染有意义的是后三项。`runtimeDigest` 里含 DLL 哈希，所以换 DLL 会让**所有神经
缓存失效**，首帧要重算一遍，这是唯一可感知的代价。

> ⚠️ 比对这个升级时的坑：第一次拿 `rep-a.mkv` 当基准得到 SSIM 0.9849，差点判成
> "新版改了画面"。实际是那份基准是在 `[AmdNeural] Style=2, Pass2Follow=1` 下渲的，
> 而当前 ini 是 `Style=0, Pass2Follow=0` —— 换回旧 DLL 重渲得到的是**同一个** 0.9849，
> 才确认差异来自 ini 不是 DLL。**A/B 的基准必须和被测配置同源，否则数字会骗人。**

### 15.7 RenoDX 那一段：为什么"OptiScaler 里 style 很不一样"

`MochizukiNrControls` 共 532 字节，偏移 180 起是整整一段 **RenoDX** 字段
（`renodx_enabled`、`reno_style`、`reno_intensity`、`reno_pass_*`、`reno_look_*`…）。
本仓库一直零初始化发过去，等于 RenoDX 关。OptiScaler 的 ini 把它们分成两组：

- `MochizukiStyle`（Pass 1 的模型风格，0/1/2）← 本仓库用的就是这个（`controls.style`）
- `MochizukiRenoDX` / `MochizukiRenoStyle` / Reno 的 tone、structure、transfer、color、look
  ← **本仓库没接**

包内 `docs/mochizuki.md` 还有一句关键说明：

> Natural and Cinematic retain the vendored core's enabled **post-network style grade**;
> Standard is not graded. There is no product menu, INI or controls-ABI switch for this grade.

也就是说 style 1/2 = 出网之后一道**调色级**，Standard 不调色。这解释了实测的观感差异
为什么强依赖内容：

| 素材 | Style 0 ↔ 2（SSIM） |
|---|---|
| `darkfate` 暗场 | 0.9701（几乎看不出） |
| `tos` 明亮霓虹场景 | **0.9467**（抬亮、偏暖、对比降低，一眼可见） |

另外面板左上那个 **Style 下拉曾经是死控件**：把 `[AmdNeural] Style` 固定住只翻它，
SSIM **1.000000** —— 它只写 `m_neuralSettings.style`，唯一效果是让缓存键失效、
白重渲一遍。真正生效的是 `[AmdNeural] Style`（菜单那条路）→ `request.amdStyle`。

> **2026-11-08 已修**：三处入口（面板 Style 下拉 / 菜单 AMD style 单选 / `--style`）
> 现在写的是同一个 `m_amdStyle`，再经 `request.amdStyle` 落到 lmxxf 的
> `DLSS5_STYLE` 与 Mochizuki 的 `MochizukiNrControls::style`。
> 修之前 `--style` 也只写 `neuralSettings.style`，同样到不了像素。
> 面板的读（`ReadNeuralSettingControls`）与显示（`SyncNeuralSettingControls`）
> 都改成读这个值，`m_neuralSettings.style` 只是跟随它的镜像，
> 这样 `CanonicalNeuralSettings` 里的 `style=` 不会和实际渲染不一致。
> 验收：`--style default` vs `--style natural` 同一段 24 帧，
> worker 日志 `style=0` / `style=1`，两段 PSNR **56.96 dB**（链路确定性，
> 若没生效会是逐帧相同）。
> **注意**：修前面板显示的值从未生效，所以老 profile 里
> `[NeuralSettings] Style` 与 `[AmdNeural] Style` 可能不一致；
> 修后以 `[AmdNeural] Style`（真正渲染的那个）为准，面板会跟着它显示。

> 临时探针（已删除）把 RenoDX 按 OptiScaler 默认值点亮后：开 vs 关 SSIM 0.9722，
> `reno_style` 0 vs 2 = 0.9839（暗场）。可见 RenoDX 本身就会改画面，想复现 OptiScaler
> 那种明显观感，需要把这一段接进面板，而不是继续调 `controls.style`。

### 15.8 默认画质的重定：去掉第二档的独立调色（2026-11-03）

用户反馈"科技感（塑料/发灰）+ 鬼影"都在。用 `F://dlss5-video//tmp//qmetric.py`
在同一段运动最剧烈的地方（`darkfate` 43–46 s，72 帧，1920×800）量了八组：

| 组 | 配置 | 鬼影↓ | 细节 | 闪烁↓ | 亮度差 | 彩度 | 局部对比 |
|---|---|---|---|---|---|---|---|
| 00 | 旧默认（2 档，第 2 档独立 Cinematic 1.02，tone 2.0） | **0.955** | 0.869 | **25.72** | −1.68 | **0.782** | 0.903 |
| 01 | passes = 1 | 0.554 | 0.885 | 26.51 | −1.20 | 0.919 | 0.962 |
| 02 | 2 档跟随（tone 2.0） | 0.736 | 0.932 | 26.44 | −1.26 | 0.923 | 0.981 |
| 05 | 2 档跟随 + tone 1.0 | 0.590 | 0.932 | 26.29 | −1.49 | 0.932 | 0.976 |
| 06 | 2 档跟随 + tone 1.5 | 0.702 | 0.929 | 26.34 | −1.49 | 0.926 | 0.976 |
| 07 | 1 档 + tone 1.0 | **0.399** | 0.879 | 26.28 | −1.46 | 0.931 | 0.953 |
| **08** | **2 档跟随 + tone 1.0 + History 0.70** | 0.584 | **0.935** | 26.32 | −1.49 | **0.933** | **0.978** |
| 09 | 2 档独立但 style = Standard | 0.590 | 0.932 | 26.29 | −1.49 | 0.932 | 0.976 |

指标（`qmetric.py`）：**鬼影** = 运动像素上 `max(0, |输出−当前真值| − |输出−上一帧真值|)` 的均值，
即"残留了多少上一帧"，越低越好；**细节 / 彩度 / 局部对比** = 相对源片的比值，1.0 为与源一致；
**闪烁** = 4× 池化亮度的二阶时间差分，越低越稳。

结论：

1. **鬼影的主因是第二档，不是 History。** 0.955 →（跟随）0.590 →（1 档）0.554；
   History 1.0→0.5/0.7 只挪动约 1%（04 的 0.943、08 的 0.584）。
2. **"科技感"是第二档的调色级把画面压平了**：彩度 0.782、局部对比 0.903、细节 0.869，
   换成跟随或 Standard 后回到 0.93 / 0.98 / 0.93。`LocalTone` 2.0→1.0 本身不改变彩度
   （03 的 0.792），只是把局部对比再抬一档，让塑料感更明显。

因此默认值改为（`NeuralSettings.h` / `NeuralRenderTypes.h` / `AmdLmxxfPolicy.h`）：

| 值 | 旧 | 新 |
|---|---|---|
| `NeuralSettings::localTone` | 2.0 | **1.0** |
| `MochizukiOptions::localTone` | 2.0 | **1.0**（两处必须一致，否则 `MochizukiOptionsAreDefault` 会把产品默认判成"非默认"） |
| `MochizukiOptions::historyStrength` | 1.0 | **0.70** |
| `MochizukiPassOptions::style` | 1（Natural） | **0**（Standard，和 dialog 第一项一致） |
| `kAmdStyleDefault` | 1 | **0**（Natural/Cinematic 是要主动选的调色，不是每个会话的起点） |
| `Mochizuki` 默认档数 | 2 | 2（不变，`DefaultPassesFor`） |

验证：部署后的 `run-fg`（ini 也写成这套）重渲同一段，与第 08 组 **SSIM 1.000000**，
说明面板/ini/代码三处是同一套值。

顺手试了 `AmdStability=low`：闪烁 26.32→26.19（−0.5%），细节 0.935→0.896（−4%）、
局部对比 0.978→0.952 —— 拿纹理换 0.5% 的稳定性不划算，**保持 Off**。

### 15.9 两个一键按钮（2026-11-03）

面板右列、`Neural passes` 下面多了一组 **`Later passes · one click`**，两个按钮各自把一整档写全
（不是下拉，没有选项要挑）：

| 按钮 | 写入 | 同时把档数抬到 |
|---|---|---|
| **Pass 2 · full look** | `Follow=0, Style=Standard, Intensity=1.00, Tone=0, Structure=1.00, Skin=-1, Mask=1` | 2 |
| **Pass 3 · subtle look** | 同上，`Intensity=0.50` | 3 |

点一下立刻生效（走 `ApplyNeuralSettings()`，会按需重启会话）。设计上三点：

1. **写全七个字段**，所以对话框里残留的值不会在点击后活着——否则"一键"只是"部分一键"。
2. **档数跟着抬**：给一个不运行的档配 look 是看不见的设置，按钮顺手把 ladder 移过去。
3. 第三个档用 **0.50** 而不是 1.0：满强度的三档鬼影 0.833，半强度 0.616（§15.8 的表）。

**Reset 仍然是纯复位**：`m_mochizuki={}` 之后 pass 2 / pass 3 都回到 `follow pass 1`，档数回到
运行时的默认 2，不额外应用任何 preset。一键预设是它自己的两个按钮，Reset 不是第三个按钮——
试过让 Reset 等于点 `Pass 3`（档数抬到 3、写 0.50），结论是它会悄悄改变每帧成本（+14%）与鬼影，
不符合"复位"的含义，已回退。

面板因此比 lmxxf 的面板高 **56 design units（486 → 542）**，说明行与底部按钮整体下移；
`NeuralPanelHeight()` 统一回答"这个面板多高"，`WM_SIZE` / `WM_GETMINMAXINFO` / 创建窗口都走它。

> 想更狠地去鬼影就走 1 档（第 07 组：0.399，比旧默认低 58%），代价是细节略平（0.879）。
> 想保留 Cinematic 的调色，放在**全局** `[AmdNeural] Style=2`，不要叠在第二档上——
> 叠两遍就是 00 组那个"发灰 + 拖影"的效果。

## 16. 每档独立设置：pass 2 / pass 3 各有一套 look（2026-11-03）

**ABI 一直支持，host 一直没填。** `MochizukiNrControls` 里有个
`MochizukiNrPassControls pass[2]`（`pass[0]` 是第 2 档、`pass[1]` 是第 3 档），
每档自带 `style / intensity / local_tone / local_structure / skin_structure /
automatic_mask` 六个值加一个 `used`。`used = 0` 是"跟随第 1 档"，且**该档 tone 归 0**
（每档重复加 tone 会复合，这是上游刻意的默认）。

之前的 `ApplyMochizukiControls` 只写全局那 11 个字段，`pass[]` 全零 → 等价于
OptiScaler 里的 `FollowPass1 = 1`，三档画面完全一致。

### 16.1 现在的做法

| 层 | 改动 |
|---|---|
| 数据 | `MochizukiPassOptions`（`followPass1/style/intensity/localTone/localStructure/skinStructure/autoMask`），`MochizukiOptions::pass2/pass3` |
| 应用 | `ApplyMochizukiControls` 逐档填 `controls.pass[0..1]`；`followPass1` 时留零，否则 `used=1` 并写六个字段 |
| wire | `FormatMochizukiOptions` 追加 `pass2=…`、`pass3=…`，每档 7 个值用 **`|`** 分隔（外层逗号切分，嵌套逗号会把一档劈成两段）；`ParseMochizukiOptions` 要求 **14 个键**齐全，八段、缺段、越界一律拒 |
| 缓存键 | 自动：`mochizuki=` 整行进 settings 文档 |
| ini | `[AmdNeural] MochizukiPass2Follow/Style/Intensity/Tone/Structure/Skin/Mask`，Pass3 同 |
| UI | 神经面板右列 **"Neural passes" 下拉右侧**加 **"Pass settings…"** 按钮（同一行的同一件事：档数 + 每档的 look）。**按钮随档数显隐**：1 档没有后档可设，按钮整个隐藏；2 档只开 **Pass 2 一列**（窗口 560 宽）；3 档开两列（1040 宽）。窗口里 follow 时整列灰化，底部 Reset / Apply / Close；两档窗口的标题是 `Mochizuki · per-pass settings · Pass 2`，且说明文字去掉了"Pass 3 只在三档运行"那句 |

独立窗口而不是塞进主面板：主面板右列已经到 334 / 486 设计单位，十四个控件放不下。
主面板同时加宽到 **1040×486**（两列 16..~500 与 520..1024），滑条行多了 `trackWidth` 参数，
否则加宽后控件宽度不变、右侧留一条空白。

> 档数联动写在 `UpdatePerPassDoor()`：它读**下拉框当前的选项**（不是
> `m_neuralSettings.passes`，那个要等同一轮读取才回写），`ShowWindow(button, passes>=2)`，
> 并在 `m_passColumns != wanted` 时 `DestroyWindow(m_passWnd)`。
>
> 🐞 最初只在 `passes < m_passColumns` 时关窗，于是 **2 档开着窗口 → 改成 3 档 → 再点按钮**
> 会走到"窗口已存在就直接 Show"的早退分支：三档下打开的还是那个单列窗口，标题写着
> per-pass settings 却只有 Pass 2 一列。现在改成"档数不等就关"，并且
> `ShowMochizukiPassSettings()` 自己也校验 `m_passColumns == wanted`，不匹配就重建。
> UI 回归补了这条路径（2→3 之后 `m_passWnd == nullptr`，再点开必须有 `IDC_PP_P3_*`），
> 以及两档/三档窗口的宽高比（560×430 与 1040×430，按比例断言以适配缩放的显示器）。

> 🐞 更根本的一条：`ReadNeuralSettingControls` 读档数时用的是 **lmxxf 的 4 项映射**
> （索引 0 = Small 模型），而 Mochizuki 的下拉只有 **3 项**（索引 = 档数−1）。于是
> 选 `3 passes`(索引 2) 存成 **2**、选 `2 passes`(索引 1) 存成 **1**、选 `1`(索引 0)
> 被当成 Small 模型（顺手把 lmxxf 的 Small 开关打开）。这个读回路径在**任何控件变化**
> 时都会跑，所以 Mochizuki 下每动一下面板档数就静默掉一档——面板显示 3、实际跑 2，
> per-pass 窗口也就按 2 建列。现在 Mochizuki 单独一条分支读 `index+1` 并 clamp 到 1..3，
> lmxxf / NVIDIA 的映射不动。UI 回归改成**走真实控件路径**（`CB_SETCURSEL` +
> `WM_COMMAND/CBN_SELCHANGE`）断言 1/2/3 → 1/2/3，并在 3 档点开按钮断言两列都在。

> ⚠️ 按钮最初放在 Mochizuki 列的 `y=340+top`（386），而面板底部有一条 **848 单位宽、
> y=396..434** 的说明文字（`neural.settings.note`，横跨两列），按钮正好被它盖住——
> 看得见"控件存在"的测试全绿，屏幕上却什么都没有。所以位置改到 passes 行，并在
> UI 回归里加了"在右列上半区"的几何断言（`corners[0].x*2 >= client.right`、
> `corners[1].y*3 <= client.bottom`）：掉进 note 那条带就等于看不见。

### 16.2 实测（9070 XT，`darkfate` 2 秒 48 帧，passes=2）

| 改动 | 与默认的 SSIM |
|---|---|
| `Pass2Follow=0`，intensity 2.00 / tone 0.50 / style 1 | **0.9783** |
| 同上但 style 保持 0（与全局一致） | **0.9895** |

第二条排除了"style 引起的差异"：只动第 2 档的 intensity 与 tone，画面就已经不同，
说明 1.13 的 runtime 确实在按 `pass[0]` 渲染。回归：PolicyTests **423** 全过
（含新增的 wire 往返与"follow=2 / 八段"两个拒绝用例）、UI 回归 66 用例 22 失败
（与基线同为 22，无新增）。

### 16.3 两个必须知道的边界

- **第 3 档只在 `passes = 3` 时运行**，第 2 档要 `passes ≥ 2`。默认 2 passes，所以
  Pass 3 那一列现在改了也不进画面——面板照实灰化做不到（它不知道 passes），
  所以窗口里的说明行写了这句。
- **`followPass1` 时该档 tone 恒为 0**，不是继承 pass 1 的 2.0。用户在 pass 1 面板上
  把 tone 设成 2.0，第 2 档仍然是 0——这是上游防复合的设计，不是 bug。

## 17. 遍数设置搬到二级页面（2026-12-20）

神经面板右列的 **`Neural passes` 下拉、`Pass settings…` 门、`Later passes · one click`
两个一键按钮以及 RenoDX 提示行** 搬到独立工具窗 **`Mochizuki · 多遍设置`**
（`ShowMochizukiPassesSettings`，486×216 design units），形态与 `RenoDX 设置` 一致：
主面板右列 RenoDX 行下方新增一行 **标题 `Neural passes`（左）+ 门按钮 `多遍设置…`（右，
`IDC_NS_MZ_PASSES_SETTINGS`，与 `RenoDX 设置…` 同列对齐）**，点开即用；RenoDX 路由开启时门置灰，页面里的下拉、两个预设和 per-pass 门也一起置灰
（门内下拉固定显示 1 档，`ApplyLaterPassPreset` 对路由开启时的直达调用直接拒绝）。

| 项 | 搬走之后 |
|---|---|
| 主面板右列 | 只剩 RenoDX 行 → `Neural passes` 标题 + `多遍设置…` 门（与 RenoDX 行同构、按钮同列）→ Mochizuki 自己的控件（网络 / 高光保护 / 历史 / 渲染开关 / 预处理 / INT4）→ Guide 两项 |
| 页面控件 | 复用原 id：`IDC_NS_PASSES`（3 项）、`IDC_NS_MZ_PASSES`、`IDC_NS_MZ_PASS2_PRESET`、`IDC_NS_MZ_PASS3_PRESET`；页脚新 id `IDC_MZP_RESET/APPLY/CLOSE` |
| 页面语义 | 与 per-pass 窗一致直接改实时设置：下拉改动读回档数 → 同步 per-pass 门 → 700 ms 暂停预览；一键预设仍立刻 `ApplyNeuralSettings()` 并同步页面下拉；Reset 把 pass2/pass3 归零（follow pass 1）+ 档数回运行时默认 2；Apply 走 `ApplyNeuralSettings()` |
| 档数联动 | `UpdatePerPassDoor` 改读宿主窗口的下拉（页面拥有它）；**档数降到 1 时开着的 per-pass 窗也关闭**（原来只在列数不匹配时关，1 档会留下 2 档的窗） |
| 面板高度 | 右列 Guide 行现在止于 y=396，必须让开 `IDC_NS_STATE` 的 `372+drop`；`drop` 从 82 改为 32，面板 568 → 518 design units |
| 小修 | `RenoDX 设置…` 按钮宽 200 → 168（原右缘 1052 超出 1040 客户区）；提示文案 `RenoDX 关闭时` → `RenoDX 开启时`（`route==1` 才置灰，原文说反了） |
| lmxxf / NVIDIA 右列重排（2026-12-21） | 同一面板另一分支原就叠字：`IDC_NS_MP_SKIP` 传 `x=212+right`（helper 再加 16/132 → label 748、combo 864..1144，超出 1040 客户区 104），且各行 22 单位紧贴 ⇒ 选项互相覆盖、`Temporal mode` 压在 `GUIDES SENT TO THE MODEL` 上。现：检查框行 `y=72+top`（skin 532..768、chained 780..1020）、`Predict`/`Later passes` 行 `y=100+top`（`Later passes` x=right+208、combo 860..1024 宽 164）、`Temporal mode` 单独一行 `y=132+top`，下方 `guideBase=160+top`（AMD，含 Temporal 行）/`140+top`（NVIDIA），依次 +26/+64/+92/+126；底部 355 < `IDC_NS_STATE` 372，面板仍是 1040×486 |

回归：`PlayerUiRegressionTests` 66 用例 / 3238 断言 / 22 失败（基线同为 22，Mochizuki
用例全过；新增 78 条断言覆盖门、页面几何、下拉→门联动、1 档关 per-pass 窗、预设、
Reset、RenoDX 置灰与拒绝）。截图：`neural-panel-mochizuki.png`、
`mochizuki-passes-page.png`（`DLSS5_UI_SHOTS` 输出）。

### 17.1 lmxxf 面板同样给两扇门（2026-12-21）

用户把运行时切到 lmxxf（`[AmdNeural] Runtime=lmxxf`，00:21 菜单切换）后发现右列
「RenoDX 设置」与「Neural passes 设置」两扇门都不见了：两者此前只在 `BuildMochizukiCostGroup`
里建，lmxxf 走的还是旧的内联 `BuildNeuralSettingControls` else 分支（且该分支刚修完叠字）。

现在 **AMD 两个运行时的右列同构**：

| 行 | Mochizuki | lmxxf |
|---|---|---|
| `QUALITY AND RENDER TIME` 下 | `[ ] RenoDX` + `RenoDX 设置…`（按路由置灰） | 同位置两控件都在，但**恒灰**（调色层只存在于 Mochizuki 包）；下面一行提示 `neural.settings.renodx_unsupported`：「当前运行时（lmxxf）不支持 RenoDX 调色层；切到 Mochizuki 运行时可用」 |
| 第二行 | `Neural passes` 标题 + `多遍设置…` 门 | 同左（`neural.tip.passespage_open_lmxxf`） |
| 右侧其余 | MOCHIZUKI 自有控件 | Guides（Motion vectors / Depth）+ Across frames（Scene cuts / Temporal stability） |
| 门打开的页面 | `Mochizuki · 多遍设置` 486×216（原样） | `lmxxf · 多遍设置` 486×236：4 档 ladder（Small 0.5× / 1 / 2 / 3）+ Keep skin tones + Keep temporal history per pass + Predict third pass + Later passes（Skip ViT + C512）+ Temporal mode；底部 Reset / Apply / Close |

- lmxxf 页面直接改实时设置（`ReadLmxxfPassControls`），置灰规则与原内联控件一致：chained / skin /
  skip 仅 >1 档、predict 仅 3 档、Temporal mode 仅 1 档 Original（`AmdTemporalModeCanRun`）；
  页面 Reset = Small 关、3 档、chained/skin/predict/skip 开、Temporal mode 回默认 Off；
  下拉/开关/复选框改动会同步主面板（`SyncNeuralSettingControls`）并 `SchedulePausedSettingsPreview`。
  `IDC_NS_PASSES / SKIN_PROTECT / CHAINED / MP_PREDICT / MP_SKIP / TEMPORAL_MODE` 已从 lmxxf 主面板移除。
- lmxxf 主面板不再能读这些控件后，`ReadNeuralSettingControls` 对它们全部加 `GetDlgItem` 守卫
  （`CheckBoxState(nullptr)` 为 false，缺控件时会把 chainedHistory/skinProtect/predict 静默清零）；
  灰掉的 RenoDX checkbox 不参与读回（不覆盖已存 `route`）；NVIDIA 后端面板保持原内联布局。
- 命名随泛化：`m_mzPassesWnd → m_passesPageWnd`、`ShowPassesPage`、`SyncPassesPageControls`、
  `BuildPassesPageControls`（按 `MochizukiRuntime()` 分流 page 布局与 WndProc 分支）、类名
  `DLSSVideoPassesPageClassV1`；切运行时仍销毁页面重建。
- 回归：`PlayerUiRegressionTests` 66 用例 / 3371 断言 / 22 失败（基线同 22）；
  `neural_settings_dialog_amd_ladder_test` 改为经门操作页面（两扇门存在与禁用状态、面板不再有内联控件、
  页面几何、4 档计数与索引、Small/3 档/1 档的置灰联动、owner-draw 翻转、Apply 写 `SmallModel`、Reset），
  截图 `neural-panel-amd-lmxxf.png`、`passes-page-amd-lmxxf.png`。





