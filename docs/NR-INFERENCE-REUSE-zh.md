# AMD NR 推理复用（Neural settings · NR inference reuse）

> 机制参考 Veyra-NRVideo 的 `docs/NR_INFERENCE_REUSE_2026-11-07.md`，实现为本工程自有代码；
> 未复制其 GPL-3.0 源码，也未采纳其 AMD 后端的未验收结论。

## 控制入口

`Neural settings` 左列 Look 组下方的 `NR inference reuse` 四档下拉：

| 档位 | `NeuralSettings::nrReuseDivisor` | 含义 |
|---|---|---|
| Off（默认） | 0 | 每帧都跑网络，画面与开关出现前逐帧一致 |
| 1 of 2 frames | 2 | 每 2 个源帧 1 帧复用 |
| 1 of 3 frames | 3 | 每 3 帧 1 帧复用 |
| 1 of 4 frames | 4 | 每 4 帧 1 帧复用 |

`1` 不是除数（会变成"每帧复用"→ 残差链永远不刷新），读档/读命令行/UI 归一化后一律落到 Off。
只有 AMD 后端建这个控件，NVIDIA 保持原有画面与键。

## 机制

每 N 帧中 1 帧不调用 runtime，改为把**上一次完整推理帧的 NR 残差**沿本帧运动场 warp 后叠加到本帧源：

```
output = saturate(current + (oldNeural - oldSource) * trust)
```

- 搬运的是残差，不是旧画面：当前帧的细节和位置不会被上一帧覆盖。
- 亮度/细节不匹配、出界时 `trust` 降为 0，退回未增强的本帧源。
- 绝不连续复用两帧：key 帧永远是上一次完整推理，错误运动矢量最多影响一帧。
- 切镜、seek、`ResetTemporal`、任务切换都清 key，不跨镜头搬运残差。

代码：`src/NrReuseShader.h`（HLSL）、`src/AmdLmxxfEvaluator.cpp`（`RecordNrReuseKey` /
`RecordNrReuse` / `SubmitReusedFrame`）。重用一个已存在的五 SRV 描述符表和根签名，
新加 5 个描述符给复用 pass；`stability == Off` 时仍创建它需要的资源。

## 必须同步的落点（改这个设置时不要漏）

1. 持久化：`src/NeuralSettings.cpp` 的 `[NeuralSettings] ReuseDivisor`。
2. 缓存身份：`src/NeuralStabilitySettings.h` 的 `AmdNeuralSettingsDocument` 与
   `CanonicalNeuralSettingsForBackend`；Off 不写 term，旧键不变。
3. 重启条件：`src/main.cpp` `ApplyNeuralSettings` 的 restart 判定。
4. 跨进程：`src/NeuralWorker.cpp` 的 `--amd-nr-reuse`（只在 AMD 分支写，默认不写；
   非法值在 worker 侧拒绝）。
5. bring-up：`src/OfflineNeuralRenderer.cpp` 的 `broughtUpNrReuse`，换档重建 evaluator，
   `ResetForJob` 清 key。
6. UI 三处：控件创建、`SyncNeuralSettingControls`、`ReadNeuralSettingControls`、
   `WM_COMMAND` 的 `CBN_SELCHANGE` 分发。

`evaluations_` / `neuralEvaluations_` 对复用帧也 +1：收据里这两个数是"产出的帧数"，
不是网络调用次数；没有它，`attempt.neuralEvaluations < attempt.frames` 会把合成帧判成假渲染。
诊断另用 `AmdLmxxfEvaluator::NrReusedFrames()`。

## 验证

- `RenderSettingsTests`：归一化（0/1/5→Off，2/3/4 保留）、ini 往返、AMD 缓存键。
- `NeuralWorkerTests`：参数往返、默认不写、非法值拒绝。
- `PlayerUiRegressionTests`：AMD 面板控件存在、4 档、读回写设置并进缓存键。
- 构建（本机）：PowerShell 注入 `INCLUDE`/`LIB`（vcvars 路径见 `build-local.cmd`）后
  `ninja -C build-ninja <target>`；`build-ci` 的 MSBuild 在 Path/PATH 重复时会出现
  `MSB6001 CL.exe 命令行开关无效`，与代码无关。

## 边界 / 未验证

- 收益数字来自 Veyra 的 NGX 路径（4K60/4 层：16.24→8.36 ms、52.8→60 fps），
  **不能外推到本工程的 AMD 后端**；本工程尚未做实卡 A/B。
- 默认 Off。P95 不会改善：推理帧仍按全成本计；收益只在平均帧时和丢帧。
- 需要 Motion vectors 引导；没有有效运动时 `canReuse` 为假，每帧完整推理。
- 未做画面 A/B（PSNR / 差值像素 / 真机帧时），发布前必须先补。
