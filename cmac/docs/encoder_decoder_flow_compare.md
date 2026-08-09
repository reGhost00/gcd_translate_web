# 编码器 / 解码器 workflow 对比：submit 与 process 两条路径

> 目的：梳理 `encoder.c` / `decoder.c` 在 **submit（批处理）** 与 **process（流式）** 两条路径上的现有实现，
> 明确哪些差异是数据结构/协议所必需的，哪些只是历史上自然长出的、可以收敛得更对称。
> 文档面向后续"能否让 `mac_encoder_process_finish` 与 `mac_decoder_process_finish` 同构"的改造问题。

---

## 0. TL;DR

| 维度 | 编码器 | 解码器 | 差异属性 |
|---|---|---:|---|
| 输入消费方向 | `*pcm` 前进（PCM） | `*blob` 前进（APE） | 必要（方向相反） |
| 产物去向 | 内部 `sink`（submit）/ 调用方缓冲（process） | 内部 `sink`（submit）/ 调用方缓冲（process） | 一致 |
| 4 态状态机 | PREPARE→WORKING→DONE；process 用 PROCESS | 同左 | 对称（同一枚举） |
| prepare/working 拆分 | push/pull × 两段 | push/pull × 两段 | 对称 |
| 帧粒度 | 只消费整帧，短帧只能出现在 finish | 可消化任意窗口，断帧留待下次 | 部分必要，可收敛 |
| process finish | **一次性收整段 APEF 拼接 → 重建标准 APE** | **再调一次 process_frames → 重置** | 目前最不对称，是改造候选 |

---

## 1. 公共骨架（两边几乎一致的部分）

- 状态枚举：`PREPARE / WORKING / PROCESS / DONE`（编码 `E_ENCODER_STATE_*`、解码 `E_DECODER_STATE_*`）。
- 分派：`handle.submit` 与 `handle.process` 是一个 union 的两个槽，**submit 与 process 互斥**；
  创建/重置后 `handle.submit` 指向对应模式的 prepare，首次 process 成功后 `handle.process` 指向
  对应模式的 working，并由状态机保证两者互斥。
- 每个公开入口都是「参数/状态检查 + 分派」的薄壳：`mac_encoder_submit_frames`/`_process_frames`、
  `mac_decoder_submit_frames`/`_process_frames` 各自做 `mac_return_error_*` 检查后转发。
- push / pull 两套：pull 在内部 `pull.c` 缓冲区上中转，然后“几乎原样”转发到 push 对应函数，
  只补了 `read` 循环、`pull->prev` 余尾归位、EOF（`MAC_EOF` + `*_submit_done`）语义。

这一层两端已经高度同构，无需改动。

---

## 2. submit 路径

### 2.1 编码器（批处理，PCM → APE）

```
mac_encoder_submit_frames
 ├─ push: mac_encoder_push_submit_blocks_prepare   (首次)
 │    解析 RIFF/WAV 头 → mac_encoder_init_from_wave(enc, cfg)
 │    → 转 WORKING，并把残留在当前窗口里的 PCM 立即喂给 working
 └─ push: mac_encoder_push_submit_blocks_working
       按 spb*align 整帧切块，逐帧:
         mac_frame_encode → 4B 对齐 pad → ape_stream.pack (FinalBytes 修正)
         → misc_ape_builder_append_frame（容器最终源）
         → 同步镜像进 enc->sink（legacy *bytes/*blob 输出用）
        *pcm 推进整帧；<1 帧余尾留在调用方 buffer，本轮 *bytes=0(不消费)
   - 不足整帧 → MAC_NEED_MORE_DATA（调用方继续凑数据）
finish: mac_encoder_submit_finish
 ├─ push: mac_encoder_push_finish(blob, ...)
 │    ├─ 整帧→同上 working；剩余 <1 帧 → 最后短帧 append（nFinalFrameBlocks 记录真实块数）
 │    ├─ framestream.FinishWord 收尾 → builder.finalize → builder.take
 │    └─ 成功：输出归调用方；状态 → PREPARE（可复用）
 └─ pull: mac_encoder_pull_finish
      循环 handle.submit 直到 DONE/EOF；把 pull->prev 余尾再交给 push_finish 短帧化
```

关键点：

- **工作帧永远是整块**（`spb * align`），路径上不允许中间短帧；短帧只出现在 finish 尾部。
- 产物「双写」：`misc_ape_builder` + `enc->sink` 各存一份（sink 是为兼容旧 `*bytes`/`*blob` 弱指针 API）。
- finish 有 `output==NULL` 查询模式（估体积）/ `output!=NULL` 拿走产物的两种形态，且成功后**重置回 PREPARE**。

### 2.2 解码器（批处理，APE → PCM）

```
mac_decoder_submit_frames
 ├─ push: mac_decoder_push_submit_blocks_prepare
 │     解析容器头（ape_info：descriptor/header/seek table）
 │     → WORKING；把数据 App ，若已塞满则同时解码
 └─ push: mac_decoder_push_submit_blocks_working
       mac_decoder_ape_working(..., output=NULL /*sink 模式*/)
       按 seek table 把窗口拆帧解出来，PCM append 进 dec->sink；
       *blob 推进到未消费处，*pcm = sink 中新增段起点（弱引用）
finish: mac_decoder_submit_finish
    驱动 working 处理（尾部不足一帧时先算出最后一帧所需窗口大小，零填充；
    解码入 sink → output==NULL 查长度并 DONE；否则 steal sink → 重置 PREPARE
```

关键点：

- 解码器天然能处理“任意长度的窗口”：
  缺帧 → `MAC_NEED_MORE_DATA`；帧放不下 → `MAC_NEED_MORE_SPACE`（区分无产出/部分产出）。
  这个过程不需要“整块”约束，因为帧尺寸来自 seek table，可直接定位。
- 与编码器一样：finish 查询/拿走两种形态；两种成功后都**重置回 PREPARE**，可以复用实例。

### 2.3 submit 对称性小结

| 行为 | 编码器 | 解码器 | 是否必要差异 |
|---|---|---|---|
| 消费单位 | 整 APE 帧（PCM 输入） | 任意窗口（APE 输入） | 必要：APE 帧必须整体解码，PCM 可任意切帧 |
| 断帧处理 | 留在调用方 buffer（不 copy） | 留在窗口或内部 memmove | 必要 |
| 短帧 | 只有 finish 尾部可达 | 任意最后帧就是   短帧 | 必要（编码端约束） |
| `*blob` 语义 | 输出弱引用（产物在 sink） | 输入/输出=消费位置 | baseline 反，但两边各自自然 |
| 查询/拿走 | 两模式都有 | 两模式都有 | 已对称 |
| 复用 | 重置回 PREPARE | 重置回 PREPARE | 已对称 |
| 内部存储 | builder + sink 双份 | 仅 sink | **可收敛**（见 §5.B1） |

---

## 3. process 路径（无缓冲流式）

### 3.1 编码器 process

```
mac_encoder_process_frames(push)
├─ PREPARE（state==0）: mac_encoder_push_process_frames_prepare
│    解析 WAV 头（同 §2.1）→ *ape 写 20B APEF 全局头
│    [chan u32][rate u32][align u32][spb u32] → *bytes=20；state→PROCESS
└─ WORKING（handle.process）: mac_encoder_push_process_frames_working
       输入 *pcm：切成 ≤spb 的帧（**允许最后一条短帧**），
       逐帧: mac_encoder_process_emit_frame → [u32 frame_bytes][u32 samples][coded]
       写入调用方缓冲（*ape 由调用方自行推进，库不保存任何数据）
       不足 1 采样 → MAC_NEED_MORE_DATA
pull、变体：read 循环自动灌入，缓冲区内状态 与 push 相同

mac_encoder_process_finish(enc, process, *bytes, output, err)
  ← 调用方必须把之前每次 process_frames 的产物**完整、有序拼接**传回来
   ├─ 校验 APEF 前 20B 与配置一致性（channels/rate/align/spb）
   ├─ 逐个帧头 walk（u32 长度+块数），拒绝中间短帧/截断
   ├─ 逐帧 mac_encoder_append_raw_frame(builder, stream, ...)
   │     —— 与 submit 路径的 4B pad + 帧流 pack 完全一致，为容器真正落盘的同一函数
   ├─ 帧流 FinishWord → builder.set_final_frame_blocks(final_blocks)
   └─ builder.finalize → take → *output；**state → DONE（不可复用！）**
```

这是与解码器差异最大的地方，后面 §4 单独分析。

### 3.2 解码器 process

```
mac_decoder_process_frames
├─ PREPARE（首次）：mac_decoder_push_process_frames_prepare
│    识别 magic：
│      "APEF"/"APE " → 20B APEF 头解析 → 数据窗（sink 模式）
│      真实 .ape    → mac_decoder_ensure_ape_parsed→ 头留在窗口内
│     state→PROCESS；若 pcm 非空立即继续解码第一块
└─ WORKING：探针
      APEF：8B 帧头循环，直接 → mac_frame_decode 到调用方 PCM
      真实 ape：mac_decoder_ape_working(passthrough) —— 直接写调用方缓冲
        容量不足 → NEARED_MORE_SPACE（首帧放不下）/ 停止本轮（部分产出）
        输入不足 → NEEDED_MORE_DATA
  pcm==NULL 时（供”仅解析/查询”）：不消费、不产出，out_size=0

mac_decoder_process_finish(dec, ape, bytes, pcm, out_size, err)
  → 就是 再调一次 mac_decoder_process_frames(…)
  → mac_decoder_reset_core(dec)（空掉 seek table / wave 信息）
    → 状态回 PREPARE（可复用实例）
```

---

## 4. 差异清单与定性

### A. 必要差异（由协议/数据流向决定，无法也无需消除）

1. **输入输出方向相反**：encoder 输入 PCM、输出编码字节；decoder 输入编码字节、输出 PCM。
   所以 push 用相同的“消费指针 + 大小”变量，但语义各自颠倒（`*pcm` vs `*blob`）。签名不可能完全一致。必要。
2. **容器帧的完整性约束**：APE 帧的解码必须先整体读入（解码器天然按 seek table 定位帧）；
   而 PCM 编码可以任意切块（编码器天然整帧消费）。解码“任意窗口/部分帧”对编码器没有意义。必要。
3. **短帧/尾帧语义**：APE 规范要求最后一帧可短（`nFinalFrameBlocks`）。
   编码端必须由 finish 阶段决定“尾帧”；解码端只是读而已。必要。
4. **APEF 头与真实 .ape 头的处理位置**：decoder 必须同时接受两种格式（能自动识别）；
   encoder 只产出 APEF（process）/ 标准 APE（submit）。解码端这种“双格式”只属于解码。必要。

### B. 可以做得更对称的差异（候选）

#### B1. 编码器 submit 内部「双份存储」（builder + sink）

encoder 把同一帧数据同时 append 给 `misc_ape_builder` 和 `enc->sink`，仅为了弱引用输出。
decoder 只有一个 sink。这是历史惯性；可以考虑让 sink 成为唯一存储、builder 仅在 finish
时基于 sink 重建（可省一次拷贝+少一类内存泄漏面）。代价：finish 时多一遍嵌套，弱引用指针语义不破。
**可收敛**，但收益有限，优先级低。

#### B2. decoder process 的探针静默 vs encoder 的NEED_状态

- decoder process `pcm==NULL` 时 work 函数直接 `return true`（不消费输入）。
- encoder process 没有等价“只测容量”路径（调用方必须提供足够缓冲）。
这是对称性缺陷；不过 encoder 侧本质上没有“查询”需求（不产生 PCM）。不必要强行对齐。

#### B3. 错误码家族（按目前实现）

- 输入不足：encoder submits/process 都用 `MAC_NEEDED_MORE_DATA`；decoder 同。
- 缓冲不足：decoder 有 `MAC_NEEDED_MORE_SPACE`（且区分首帧/部分产出）；encoder 的 process 输出缓冲写不下
  只有“写失败 / 调用方自扩”这种非结构化处理，没有 `NEEDED_MORE_SPACE` 协议。
  实际上 encoder process 输出长度完全可预测（每帧 ≤ spf_bytes+8），不是真缺口。次要。

#### B4. process_finish 之后的复用行为（**重点**）

- decoder：`mac_decoder_process_finish` 成功后 **重置回 PREPARE**，可立即再处理新流；
- encoder：`mac_encoder_process_finish` 成功后把 `state` 置为 **DONE**，且不重置 handle/帧计数，
  实例变成“一次性”，要再处理只能 new/reset。

这是明显不一致。但要改成“重置回 PREPARE”需要同时清掉 `handle.process` 回到 prepare、
`handle.submit` 也回 prepare（因为 submit/process 互斥）。两者可保持一致。**强烈建议统一**。

#### B5. 编码器 APEF 产物持久化与 finish 输入形态（**本次改造的核心**）

- decoder 的 `process_fetch` 无内部产物缓冲，天然支持“再打一次 process_frames 尾部清空机制”；
- encoder 的 process 产物**从来不入库内**（设计如此：最大化流式，减少 buffering），
  所以 finish 必须一次性收下调用方整段拼接，自己再去解析/重排成标准 APE。

差异其实不“错”——它等价于“把流式输出延迟到 finish 再做容器化”。但可以改成与
decoder 一样“内部存产物、finish 只做尾帧与收尾”的样式，收益见 §5。

---

## 5. 对「能否让 encoder_process_finish 与 decoder 同构」的分析

### 5.1 现状为何不同？

decoder 的解码产物本来就是**连续可拼接的 PCM**，finish 只需要在实现上“把剩下来的尾巴做完”；
encoder 的编码产物是**自带帧头的 APEF**，若库不缓冲，finish 就必须重新消费“整条流”。

### 5.2 最小改动方案（推荐，改造成本中低）

把“调用方拼接后交给 finish”改成 encoder 内部“就地累积”：

1. `mac_encoder_process_emit_frame` 产出的帧头数据，同时 append 进 `enc->sink`（submit 路径 scheduler 已有该模式），
   process 模式写入两处：调用方缓冲（沿用） + 内部 sink（新增）。
2. `mac_encoder_process_finish` 改为“仅参数校验 + 可选最后一帧”：
   - 从 sink 取值 → `mac_encoder_append_raw_frame` 重建帧流 → FinishWord → set_final → finalize → take。
   - 与 3.1 当前 body 完全等价，只是数据来源从调用参数变成内部。
3. 同时把状态改回 PREPARE + 清 handle（对齐 B4）。
4. API 简化：`process` 参数可以保留（兼容，且仍可做校验），并可新增一个 `NULL` 分支表示“只读内部累积”。

这样 `mac_encoder_process_finish` 就变成与 `mac_decoder_process_finish` 同构的“尾部收口 + reset”函数，
当前它内部那段"逐一 walk APEF + 拼容器"的代码可从公开路径中消失（保留为校验/防御）。

> 代价：
> - 编码期间多一份 APEF 拷贝（sink），内存与 submit 路径的实际一致（本来就双份）；
> - `*ape` 弱指针仍指向 sink，若调用方想零拷贝流式，会退化为必要时读取缓冲——需在文档注明。

### 5.3 备选方案（不开内部缓存）

如果明确不想为流式场景多占内存，则保持现状的“全量拼接”契约即可，
并把 B4（finish 后复位）单独先做。两条路不互斥。

---

## 6. 结论（差异清单性质汇总）

- **必要差异**：方向相反、帧粒度的消费规则、短帧语义、decoder 双格式识别 —— 这些不要试图统一。
- **可收敛差异**（按收益排序）：
  1. encoder process_finish 之后不重置、DONE 到底 → 改为与取值后重置到 PREPARE（B4，收益高、风险低）。
  2. encoder process 产物改为内部 sink 累积 + finish 只收尾（§5.2），使 finish 语义与 decoder 完全同构（收益中等）。
  3. submit 双份存储 → 单 sink（B1，收益中低）。
  4. NEEDED_MORE_SPACE 等error taxonomy 做对齐（B3，收益低）。

先在文档层面对齐之后的落地分两期：先做 B4（低风险行为修正），再评估 §5.2 的 API 变更。