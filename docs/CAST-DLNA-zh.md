# 投屏到电视（DLNA DMR）· 实现与验证

_状态：**已实现并真机验证**（Windows 11 x64 + RX 9070 XT → Sony X9500H）。本文件描述代码里实际跑的东西，不是提案。_

_原 `CHROMECAST-CAST-PLAN-zh.md` 是 CastV2 方向的设计稿，实施时改走 DLNA，该文件已删除；历史全文在 git 里（`2b51bfb` / `de2611a` / `962d3e3`），第 11 节列了差异。_

---

## 1. 结论先行

工具栏上的 Cast 按钮 → 扫局域网 DMR → 选设备 → 把**观众正在看的帧**（不是源；超分开着就是 FSR 输出档）按输出档尺寸、H.264 + AAC 编成 HLS live，用内置 HTTP 服务喂给电视；控制面走 UPnP AVTransport（`SetAVTransportURI` + `Play`）。电视零安装，本机画面照常渲染，只是本地声音静音——声音由电视自己放。

延迟是 HLS 固有的（2 s 切片、12 片窗口，端到端 6–10 s），本功能不是镜像投屏，不接受"低延迟"这个诉求。

---

## 2. 为什么最后是 DLNA 而不是 Chromecast

设计稿按 Chromecast（CastV2）定案，实施时换成了 DLNA DMR。理由是成本而非偏好：

- CastV2 要自实现协议栈 + 跳过设备证书的 TLS 握手（设计稿 R2 风险），Windows 没有官方桌面 SDK；DLNA 是一个 `SetAVTransportURI`，电视直接拉 HLS 就行。
- X9500H 内置的 DMR 接受 `application/x-mpegURL`，同时暴露 DIAL 端点（`/7084`）。**同一个 friendlyName 下有两类端点，只有声明 `AVTransport:1` 的那个能收我们的 URL** —— 这条在实现里成了硬规则（第 8 节）。

换路的代价：没有 Cast 的遥控/媒体状态回传，只能靠 SOAP `GetTransportInfo` 轮询；也没有"手机当遥控器"那套生态。

---

## 3. 数据流与线程

```text
render thread                     cast session（UI 线程）          child / 后台线程
  RenderFrame
    └─ EnqueueEvaluatedFrameCapture(PresentOutput)   ← 每帧都调用，环满自泊
          │  4 槽异步 readback 环（BGRA8，1080p 约 40 MiB 常驻）
          v
    ResolveOldestCapture → Session::SubmitFrame ──► Encoder::PushFrame ──► ffmpeg.exe
                                                      （非阻塞，满则丢）      │ raw BGRA on pipe:0
                                                                              v
                                                              %TEMP%\dlss5-cast-hls\
                                                              live.m3u8 + seg-NNNNNN.ts
                                                                              │
    CastHttpServer（独立线程，strict allowlist）◄─────────────────────────────┘
          │  http://<LAN IP>:8080/live.m3u8
          v
    TV DMR  ── SOAP SetAVTransportURI + Play（CastControl）
```

三条线程规则：

- `SubmitFrame` / `PushFrame` 不阻塞渲染线程，队列满就是丢帧（投屏丢帧比拖慢播放好）。
- 抓帧环在**没有投屏时也照常 enqueue**，靠 `EnqueueEvaluatedFrameCapture` 自泊在 4 个 pending 上；代价只是那 40 MiB 常驻。
- `Start()` 绝不能等首片落盘：它跑在 UI 线程上，等就会停掉喂帧的渲染循环而自锁（2026-11-21 实测 12 s 全 404 + WinError 10061）。等待被移到 HTTP 侧（第 7 节）。

---

## 4. 模块与职责

| 文件 | 职责 | 关键约束 |
|---|---|---|
| `src/CastDiscovery.{h,cpp}` | SSDP M-SEARCH + WinHTTP 拉 description XML + `GetTransportInfo` 探活 | 不做策略判断；探活永远不改电视状态 |
| `src/CastDevicePolicy.h` | 纯函数集合：身份、TTL、DMR 判定、可达性、显示名、注册表 | 无依赖、无副作用，单测不需要网络 |
| `src/CastSoap.h` | AVTransport SOAP 报文与解析 | 纯字符串层 |
| `src/CastControl.{h,cpp}` | 唯一会改变电视状态的地方：`SetUriAndPlay` / `Play` / `Stop` / `GetTransport` | 副作用动作只在这里 |
| `src/CastEncoder.{h,cpp}` | ffmpeg 子进程：raw BGRA → H.264/AAC → HLS；音频独立解码分支 | 子进程挂 kill-on-close job，进程崩了不会留 ffmpeg 占 GPU |
| `src/CastHttpServer.{h,cpp}` | 单目录静态 HLS 服务 | 严格白名单，无路径解析面 |
| `src/CastSession.{h,cpp}` | 状态机 + 所有权：扫描、Start/Stop、暂停保持、状态行数据 | UI 只跟它对话 |
| `src/main.cpp` | 工具栏按钮、设备菜单、抓帧接线、本地静音、状态行 | 5 处 renderer `Initialize` 必须带 `captureOutput=true` |

单测：`CastDevicePolicyTests` / `CastSoapTests` / `CastHttpServerTests`（`ctest` 里的 `Cast*` 三项，全设备无关）。

---

## 5. 抓帧：从呈现帧到编码器

`CaptureSource` 只有两档，别混：

- `NeuralOutput`（默认）：抓 descriptor 1，仅供缓存/导出，要求这帧真的跑过 DLSS。**投屏不用这档。**
- `PresentOutput`（投屏用）：抓**观众看到的那一档**。真正由 DLSS 出图时退到 descriptor 1；AMD 上 `UpscalePresentActive()` 时抓 `UpscaleSRV`（`m_upscaleSharp`，输出 rung 尺寸）；两者都没有时抓 descriptor 4（`m_dlssColor`）。两档都是 FP16、输出尺寸，走同一个 present shader 落到 BGRA8 cache target，不改 present 状态。

接线细节，全部是踩过的坑：

- `Initialize` **第 10 参是 `captureOutput`**（第 9 参是 `preserveSource`，很容易看错）。`main.cpp` 里 5 处 `.Initialize(` 调用全部以 `...,preserveSource,true` 收尾；漏一处，那条路径上的投屏就静默断流。
- 开关超分会**换 renderer**（`EnableUpscaling()` 建候选再 move），候选的 `Initialize` 漏传第 10 参就是"能选但什么也不做"。YouTube 切分辨率同理。
- drain 硬闸：`Start()` 记下 `LastRenderedFrameNumber()` 作 base，`SubmitFrame` 丢弃 `renderId < base` 的积压帧，否则会先播几帧投屏前的老画面。
- 编码尺寸取 `m_renderer->OutputW()/OutputH()`，不是写死的 1920×1080——超分开着时输出档更大，`-video_size` 不匹配会让 ffmpeg 按错 stride 读帧。

---

## 6. 编码与 HLS 参数

ffmpeg 子进程（`CastEncoder.cpp`）：

```text
-f rawvideo -pixel_format bgra -video_size WxH -framerate FPS -i pipe:0
[-ss <player position> -i <media> -map 1:a:0?] -map 0:v:0
-c:v h264_amf -quality speed -b:v 8000k        # 首选；AMF 不可用则
-c:v libx264 -preset ultrafast -tune zerolatency -b:v 8000k
-pix_fmt yuv420p -g FPS [-c:a aac -b:a 128k]
-f hls -hls_time 2 -hls_list_size 12 -hls_flags delete_segments
-hls_segment_type mpegts -hls_segment_filename <dir>/seg-%06d.ts <dir>/live.m3u8
```

- **`-framerate` 必须等于源帧率**，不是固定 30。rawvideo 输入没有墙钟，一帧进一帧出；23.976 的片子按 30 喂，HLS 时间轴只按 0.8× 走，电视几分钟就把 24 s 窗口放空然后开始缓冲。源码里取 `decoder.FrameRate()` 四舍五入（23.976 → 24，0.1% 漂移可接受），未知时才回落到 30。
- 音频是**独立解码分支**：从当前播放位置 `-ss` 起解，绕开播放器的直通路径。没有音轨就只出视频。
- 切片 2 s、窗口 12 片（24 s），老片自动删。这是电视端缓冲与"暂停不断流"的折中，不是随便定的。

---

## 7. HTTP 服务

`CastHttpServer` 只服务一个目录，且只认两个名字：`live.m3u8` 和 `seg-<数字>.ts`。**没有通用路径解析器**，所以不存在遍历面——白名单而不是"拦截 `..`"的黑名单。

三条曾经直接决定"电视能不能播"的规则：

1. **Content-Type 必须对**：`.m3u8` → `application/vnd.apple.mpegurl`，`.ts` → `video/mp2t`。全给 `application/octet-stream` 时，电视每个请求都 200/206 成功，然后报"当前内容无法播放"。
2. **首个 playlist GET 要等就绪**：DMR 在 `SetAVTransportURI` 返回的瞬间就来拉，撞上首片未落盘就是 404，而且不重试。`ServeOne` 里用 `HlsReady()`（m3u8 + 至少一个非空 seg，≤15 s，可被 stop 打断）把这一条 GET 挂住，而不是在 `Start()` 里 sleep。
3. **要 Range 和 CORS**：每个响应带 `Access-Control-Allow-Origin: *`，支持 `bytes=` 单段 Range（`ParseRange` 是纯函数，越界即 `nullopt`，整数溢出不会回绕）。

一次连一个连接就够：DMR 只发几个顺序 GET，切片几 MB。

---

## 8. 设备身份、能力与可达性

`CastDevicePolicy.h` 里三条规则，每条都曾经是一个真 bug：

- **身份是 UDN**，不是 IP、不是 friendlyName。DHCP 会换 IP；一台 Sony 电视会在同一个 IP 上暴露两个同名 DMR。注册表按 UDN 建键，重扫只刷新 `lastSeen`，不新增条目。
- **可达 ≠ 可投**。没有活动实例的 DMR 用 `GetTransportInfo` 合法地回 501 fault，这证明端点活着而不是离线。真正的"能不能播"只有 `SetAVTransportURI` 能回答——拿它去探活会劫持电视正在放的内容。
- **只有声明 `AVTransport:1` 的才是 DMR**。同机的 DIAL/ScalarWebAPI 端点（bilibili 走的那条）收不了我们的 URL，菜单里如实标 "DIAL · not a DMR"，不伪装成离线 DMR。

菜单呈现（`DeviceMenu()`）：离线与 TTL 90 s 关联；`UPnP-error-501` 标 "idle · reachable"；同名设备加 uuid 后 5 位后缀（`SONY KD-55X9500H (a3f21)`）；按 friendlyName 稳定排序，避免每次打开菜单顺序乱跳。每次扫描最多探 8 台、单台 1.2 s，窗口 4 s，可被 `CancelScan()` 提前打断。

代码里的标签是**枚举不是句子**（`DeviceLabel`），文案归 `Localization.h`——后端不决定界面语言。

---

## 9. 生命周期与边界

- **暂停**：渲染循环停了，rawvideo 就没帧进。`SetPaused(true)` 先补一帧缓存帧，再起一个 `holdThread` 按编码 fps 重复喂同一帧，HLS 因此不停流，电视不会掉出 PLAYING。播放器自己的暂停状态不受影响。
- **恢复**：`StopHold()` join 后再继续喂新帧。
- **换片/换源**：`Unload()` 里 `OnSourceChanged()` 停投但**记住设备**；本地静音同时恢复（不走菜单停止那条路径）。
- **停止**：工具栏再点一次、菜单 Stop、关窗三条路径都进 `Stop()`；幂等，先 join hold 线程再拆 encoder，然后 best-effort 给电视发 `Stop`（失败忽略），删 HLS 临时目录。
- **失败**：`Start()` 的失败点都会回滚（停 encoder、停 HTTP、join 线程）并把原因给状态/toast。**没有自动重连**——`CastSession.h` 注释里写的"重启子进程再推一次"在代码里没有实现，别照着注释写文档。
- **本地声音**：投屏开始时 `SetCastLocalMute(true)`，电视放自己的音轨；`Stop()` 或被换源路径停投时恢复。只在 `Start()` 成功后才静音。
- **seek**：投屏期间不重推 URL、不重锚 HLS 时间轴，行为未验证。要"从头投"就停掉再投。

---

## 10. UI：按钮、菜单、状态行

- 入口是工具栏的 Cast 按钮（图标是投屏符号，不是全屏——两个挨着时都像全屏）。**没有快捷键**，也不在 File 菜单里（设计稿写的是 File 菜单，实现改了）。
- 按钮文字随状态变：`Cast · Scanning` / `Cast · Connecting` / `Cast · <设备名>`；扫描与连接期间按钮不可用。
- 菜单项：停止（只在投屏中出现在最上面）、设备行（带上面那些标签，当前设备打勾）、Rescan（扫描中置灰）。菜单不阻塞打开——没扫过就先起后台扫描，立刻弹出占位项。
- 状态行在投屏期间被投屏独占：`Cast · <设备名> · 1920×1080 · h264_amf`。导出进行时导出优先。
- toast：`Cast · Scanning…` / `Scan complete · N devices` / `Casting to · <设备名>` / `Casting stopped` / 失败原因。

---

## 11. 与旧 Chromecast 方案的差异

| 项 | 设计稿（CastV2） | 实际（DLNA） |
|---|---|---|
| 发现 | mDNS `_googlecast._tcp` | SSDP `M-SEARCH` + description XML |
| 协议 | CastV2 protobuf over TLS（跳过设备证书） | UPnP AVTransport SOAP，明文 HTTP |
| 接收端 | Default Media Receiver `CC1AD845` | 电视自带 DMR（X9500H 的 `AVTransport:1`） |
| 入口 | File > Cast to TV | 工具栏 Cast 按钮 |
| 状态回传 | Cast 频道消息 | `GetTransportInfo` 轮询 |
| 隔离 | HTTP 服务在子进程 | 独立线程（`CastHttpServer` 只服务白名单目录） |

设计稿里 POC 的 R1/R2/R3 三条风险、抓帧的分层定位过程、以及"12.5/12.6/12.7"三段排障记录都在 git 历史里，不在维护文档里保留。

---

## 12. 默认值与文件位置

| 项 | 值 | 可改 |
|---|---|---|
| HTTP 端口 | 8080，绑 `0.0.0.0` | 代码内 `Config`，无 UI |
| HLS 目录 | `%TEMP%\dlss5-cast-hls\`，每次 Start 清空、Stop 删除 | 否 |
| 编码器 | `h264_amf` 优先，启动前 dry-run 探测，失败退 `libx264` | 否 |
| 码率 | 8000 kbps | 否 |
| 分辨率 | 渲染器输出档（不超分=源尺寸，超分=输出 rung） | 否 |
| 帧率 | 源帧率（未知时 30） | 否 |
| 上次设备 | 日志同目录 `dlna-last-device.txt`（存 UDN） | 否 |
| 扫描窗口 | 4 s，最多探 8 台 | 否 |

没有配置文件里的 `[Cast]` 段——设计稿里的 INI 计划没有落地，设备记忆走的是上面那个小文件。

---

## 13. 验证

真机脚本在 `tools/verification/`，判据都是"电视自己说的"或"HTTP 真的服务出切片"，不看日志自述：

| 脚本 | 判据 |
|---|---|
| `verify_cast_capture.py` | `GET /live.m3u8` 200 且含 seg 行；切片 200、非空、跨采样增长 |
| `verify_cast_headers.py` | `.m3u8` 与 `.ts` 的 Content-Type 正确 |
| `verify_cast_stop.py` | `GetTransportInfo` 从 PLAYING 变 STOPPED，本地端口不再应答 |
| `verify_cast_pause.py` | 暂停期间切片继续增长、电视保持 PLAYING；恢复后继续 |
| `verify_cast_features.py --feature neural\|framegen` | 功能必须日志实证激活（`neural=live` / `framegen=on`），再查抓帧+出流+PLAYING |
| `verify_product_hls_on_tv.py` | 分层验证：产品参数编出的切片 + 产品 `CastHttpServer` → 电视 PLAYING |
| `cast_http_runner.cpp` / `diag_cast_http.py` / `drive_cast.py` | 上面几个脚本的共用驱动与单服务进程夹具 |

方法论教训（两条，写在这里免得再犯）：功能类验证先确认功能**真激活**，否则验的是关闭态；DMR 状态单次采样会撞瞬时缓冲（`PAUSED_PLAYBACK` 出现在 `re-anchoring` 瞬间），要多次采样、偶发判 INCONCLUSIVE 而不是 FAIL。

---

## 14. 已知限制

- Windows / D3D12 专用：抓帧、SSDP、HTTP 全在 Win32 路径上。
- 明文 HTTP + 无鉴权：同局域网任何人都能拉到你的投屏流。
- 不支持 4K/HDR 直出：输出档多大就编多大，码率固定 8 Mbps，大画面会糊。
- 没有重连、没有码率/分辨率 UI、没有遥控与播放状态同步（电视上按遥控暂停，本机不知道）。
- 投屏时本地静音是整条音轨的静音，不是跟随电视音量。

---

## 15. 旧「doc 14.x」编号的落点（历史）

原设计稿第 14 章从未进仓库（只存在于实施机器的本地文档），早期源码注释按它编号。**这些注释已改成直接引用本文件章节**，下表只用于读旧 commit 和旧 issue：

| 旧编号 | 本文件 |
|---|---|
| 14.1 HTTP 服务 | §7 |
| 14.2 抓帧 drain 硬闸 | §5 |
| 14.3 / 14.4 编码器选择、暂停保持 | §6 / §9 |
| 14.6 生命周期六条边界 | §9 |
| 14.8 多设备身份 | §8 |
| 14.9 可达性判定 | §8 |
