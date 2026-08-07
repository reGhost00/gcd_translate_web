# cmac 设计问答

## Q1: `mac_wavefmt_t` 冗余成员分析

### 结构体定义

```c
typedef struct _mac_wavefmt {
    mac_wave_type_e format;
    uint32_t samples_per_sec;
    uint32_t avg_bytes_per_sec;       // ← 问题焦点
    mac_wave_bits_per_sample_e bits_per_sample;
    uint16_t channels;
    uint16_t block_align;
    uint16_t samples_per_block;       // ← 问题焦点
} mac_wavefmt_t;
```

### `avg_bytes_per_sec`

对于 PCM 音频，`avg_bytes_per_sec` = `samples_per_sec × channels × (bits_per_sample / 8)`，完全可由其他字段推导，看起来冗余。但是：

- **它是 WAVEFORMATEX 标准字段**（Microsoft 定义），任何 WAV 头操作都需要它。
- **用于交叉校验**：`misc_encoder_try_parse_header`（`encoder.c:223`）从 WAV 头解析到该值后，会与计算值比对，以发现畸形的 WAV 文件。
- **用于 WAV 头写出**：`mac_misc_wave_pcm_header_wrap`（`codec.c:69`）必须按规范格式写出完整 WAV 头，不能跳字段。

### `samples_per_block`

该字段在不同场景含义不同：

| 场景 | 意义 | 典型值 |
|---|---|---|
| **编码器** | APE blocks-per-frame，即每帧包含多少 PCM sample | 73728 |
| **解码器 init** | 传入的 APE 配置参数，用于分配 buffer 和验证一致性 | 73728 |
| **ADPCM WAV 头**（`codec.c:106-108`） | WAVEFORMATEX.cbSize 后的 SamplesPerBlock 扩展字段 | 505 |

对于 APE 编码器，此值传入 `mac_misc_ape_builder_new`（`encoder.c:75`）作为 `blocks_per_frame`，也是 `mac_encoder_push_submit_blocks_working`（`encoder.c:251`）切分 PCM 帧的基本单位。解码端 `mac_decoder_init_core`（`decoder.c:1002`）要求该值非零。

### 能否精简？

- **可以精简的**：如果把 `mac_wavefmt_t` 拆分为"内部表示"和"WAV 头表示"两个结构体，则 `avg_bytes_per_sec` 在内部可以去掉。但代价是增加类型转换和冗余代码。当前用同一个结构体表达两种场景是合理的权衡。
- **不能精简的**：`samples_per_block` 是 APE codec 的核心参数（编码帧大小），必须存在。`avg_bytes_per_sec` 因为 WAV 互操作性必须保留。

**结论**：当前设计可接受。`avg_bytes_per_sec` 用于 WAV 头读写和交叉验证；`samples_per_block` 是 APE 编码器的基本帧参数。

---

## Q2: `misc_encoder_try_parse_header` 以 12 字节为起点的设计

### 函数位置

- `encoder.c:179-244`
- `encode.0.c:77-142`

### 为什么不直接强转为 44 字节 `misc_wave_header_t`？

标准 44 字节 WAV 头只是最常见的情况，以下合法变体都会导致强制类型转换失败：

| 变体 | 说明 |
|---|---|
| **扩展 fmt chunk** | `fmt_size` 可以 > 16（PCM 通常 16，但某些工具写 18、20、40），`misc_wave_header_t` 无法表达。 |
| **非标准 chunk 顺序** | `fmt ` 和 `data` chunk 之间可以有 `fact`、`LIST`、`bext`、`iXML` 等任意数量的其他 chunk。 |
| **data chunk 不紧接 fmt** | 常见于录音软件生成的 WAV，中间插入大量 metadata chunk。 |
| **chunk padding** | 每个 RIFF chunk 数据体在奇数长度时末尾有 1 字节 padding。 |

### 通用 RIFF chunk 遍历算法

```c
if (bytes < 12) return MAC_NEED_MORE_DATA;  // 至少够 RIFF + WAVE 标记
pos = 12;
while (pos + 8 <= bytes) {                  // 迭代所有 chunk
    chunk_id   = data[pos..pos+3]
    chunk_size = LE32(data[pos+4..pos+7])
    is_fmt     = chunk_id == "fmt "
    is_data    = chunk_id == "data"
    // 解析 fmt / 记录 data 偏移
    pos += 8 + align_up(chunk_size, 2);     // 跳到下一个 chunk
}
```

从偏移 12 开始是因为 RIFF 容器的前 12 字节是固定结构：`RIFF(4) + size(4) + WAVE(4)`，第 12 字节起才是第一个子 chunk。

**结论**：当前设计的通用 chunk 迭代是 RIFF 解析的正确做法。强制类型转换为固定 44 字节结构体会破坏对大量合法 WAV 文件的支持。

---

## Q3: `mac_misc_ape_builder*` 公有 API 的必要性

### 公有声明

全部声明在 `cmac.h:735-789`，以 `MAC_API` 导出，包括：
- `mac_misc_ape_builder_new` / `free`
- `mac_misc_ape_builder_append_frame` / `append_raw` / `adjust_last_seek`
- `mac_misc_ape_builder_set_final_frame_blocks`
- `mac_misc_ape_builder_finalize` / `take`
- 若干 getter（`frame_count`、`frames_bytes`、`blocks_per_frame`、`final_frame_blocks`）

### 使用场景

| 场景 | 文件 | 说明 |
|---|---|---|
| **编码器内部** | `encoder.c` | 编码每个 PCM 帧后调用 `append_frame`，finish 时调用 `finalize` + `take` |
| **单元测试** | `test_ape_container.c` | 手动构造帧数据，验证 builder + finalize + MD5 + parse 的完整 pipeline |

### 分析

这些接口暴露了极低层次的 APE 容器构造原语。调用者需要理解 APE 帧流、seek table、MD5、leftover 管理等内部细节才能正确使用。这是双刃剑：

- **赞成暴露的理由**：
  - 允许第三方实现自定义编码器（非 PCM 输入，但复用 APE 容器层）
  - 便于测试独立验证容器逻辑
  - 与 `mac_misc_ape_parse`（公有解析接口）对称

- **反对暴露的理由**：
  - 增加 API surface 维护成本
  - 大部分用户只需要 `mac_encoder_finish` 拿到完整 APE 流
  - 接口耦合了内部实现细节（如 seek table 调整、leftover 管理）

**结论**：当前设计合理，但建议降级为内部接口或用 `// @private` 标记，除非有明确的第三方使用需求。编码器自身已经是 builder 的完整消费者，外部用户通过 `mac_encoder_finish` 获取 APE 输出即可。

---

## Q4: `mac_encoder_pull_finish` 与 `mac_encoder_push_finish` 的差异分析

### 代码位置（`encoder.c`）

| 函数 | 行号 |
|---|---|
| `mac_encoder_push_finish` | 328-418 |
| `mac_encoder_pull_finish` | 501-554 |
| 外层调度 `mac_encoder_finish` | 843-855 |

### 差异对比

| 维度 | `push_finish` | `pull_finish` |
|---|---|---|
| **数据来源** | 接收 `blob` 参数（最后一段 PCM 数据） | 忽略 `blob`，循环调用 `enc->submit` 驱动用户 read 回调直到 EOF |
| **PREPARE 状态处理** | 需要解析 WAV 头（如果有剩余 blob） | 不需要——拉模式的 WAV 解析已在 `pull_submit_blocks_prepare` 完成，状态已转为 WORKING 或 DONE |
| **WORKING 状态处理** | 解析剩余 blob，按 align 截齐后提交编码 | 不需要额外处理——循环 submit 已在 pull_submit_blocks_working 中处理 |
| **最后帧 block 计算** | `encoder.c:362-368`：优先用 `cfg.total_pcm_frames` 计算余数 | `encoder.c:521-531`：逻辑相同但代码重复，出现两个独立实现 |
| **Finish word** | `encoder.c:371-376`：调用 `mac_frame_stream_finish_word` 后 `append_raw` | `encoder.c:533-539`：完全相同逻辑，代码重复 |
| **APE builder finalize/take** | `encoder.c:396-411` | `encoder.c:541-546`：完全相同逻辑，代码重复 |
| **状态重置** | `encoder.c:413-417`：重置 `submit` / `state` / `frames` / `ape_header_written` | `encoder.c:549-553`：额外重置 `pull->prev = 0` |
| **输出 size query** | `encoder.c:378-393`：输出为 NULL 时只计算大小 | `encoder.c:507-515`：相同模式但独立实现 |

### 差异根源

两种模式的数据到达模型根本不同：

```
push:  用户逐次调用 submit(in_buf, ...) → finish(in_buf, ...)
        数据由用户主动推送，finish 时可能还有最后的 blob 需要消化

pull:  用户调用 submit(NULL, ...) → 内部 read 回调拉数据
        finish 时需要持续调用 submit 直到 read 返回 0 (EOF)
        数据由库的 read 回调拉取，finish 时没有新的 blob
```

### 能否统一？

**PREPARE / WORKING 阶段**对应 `push_submit_blocks_*` 和 `pull_submit_blocks_*` 的关系已经做到了统一——pull 的 submit 函数内部 delegate 给 push 的 submit 函数，差异仅在于数据来源（pull 多一层 read + compaction）。

**FINISH 阶段**有根本差异：

1. `push_finish` 需要处理 FINISH 调用时可能仍处于 PREPARE 状态（用户一次性传入了 WAV 头 + 所有数据）的特殊情况，直接解析 WAV 头后编码剩余数据。
2. `pull_finish` 不可能处于 PREPARE 状态——因为外部每次 submit 调用时，如果还处于 PREPARE，`pull_submit_blocks_prepare` 已经把 WAV 头解析完了。

**统一方案**——可以提取公共部分：

```
// 伪代码：公共的 finish 后半段
static bool encoder_finish_common(mac_encoder_t* enc,
    uint32_t* bytes, uint8_t** output, mac_error_t** err)
{
    // 1. final_frame_blocks 计算
    // 2. finish word 写入
    // 3. APE builder finalize + take 或 sink steal
    // 4. 状态重置
}
```

这样 `push_finish` 只需要处理"消化剩余 blob + 转换到 DONE"，`pull_finish` 只需要处理"循环 submit 直到 DONE"，然后两者调用同一个公共函数完成后续工作。

**结论**：差异源于两种模式的数据到达模型，是合理的。但 APE builder finalization 部分的代码重复（约 30 行）可以提取成共享函数来消除。目前的设计虽然可以工作但不满足 DRY 原则。

---

## Q5: process 模式重设计——「立刻消费产物、不写 sink」的可行性分析（2026-08-06）

### 5.1 需求回顾

用户场景：播放器等需要**立刻消费产物**的调用方。batch 的 `submit` 通过 `*pcm` 弱指针暴露产物，但产物仍被写入内部 `sink`，随播放持续占用内存。`process_frames` 应专为此场景设计：

- 产物**不缓存到 sink**，直接写用户缓冲区（容量受 `*out_size` 约束，不足返回 `MAC_NEED_MORE_SPACE`）
- 除「不写 sink」外，语义尽量与 `submit + finish` 相同（同一输入流 `.ape` 容器、`NEED_MORE_DATA` 推进规则一致）
- 有专门的模式位识别 process/batch，混用返回错误；只在创建后首次（PREPARE 态）进入
- 推挽模式下 `in_size` = 最小读取字节（0 = 任意、`~0U` = 读到 EOF）

目标签名（用户草案）：

```c
bool MAC_API mac_decoder_process_frames(mac_decoder_t* dec,
    uint8_t** ape, uint32_t in_size,      // push: 输入/已消费前进
    uint8_t* pcm, uint32_t* out_size,     // in=容量, out=产物大小（pcm==NULL = 只解析头）
    mac_error_t** err);
```

### 5.2 现状盘点：核心机制已经存在

| 已有机制 | 位置 | 与本设计的关系 |
|---|---|---|
| **直通产物模式** | `decoder.c:511-514`：`ape_working` 内 `if (user_out) memcpy(user_out + produced_total, ...)` 否则写 sink | **正是「不写 sink」的核心，已实现**，只是公开路径（`decoder.c:563` 传 `pcm_out = NULL`）从未走到 |
| **消费前进语义** | `decoder.c:528-539`：按 seek table 计算 `new_pos`，`*available = win_len - 已消费`，残帧留给用户 | 与「`*ape` 前进 = 已消费」完全一致；`push_submit_blocks_working` 的 `decoder.c:570-572` 已在公开层做同样推进 |
| **真实 `.ape` 容器解析** | `decoder.c:180-219` `ensure_ape_parsed` → `mac_misc_ape_parse`（`codec.c:610-696`，MAC/MACF 魔数 + descriptor + header + **seek table 在头部**） | process 可直接复用，输入就是 batch 同一容器流 |
| **帧流式解码** | `decoder.c:445-526`：seek-table 定位、跨 submit 的 `ape_leftover` 捕获（`362-388`）、nSkip 拼帧（`393-410`） | 已支持跨调用续传，process 无需新写 |
| **模式位** | `encoder.c:85-87` `E_ENCODER_API_MODE_{NONE,BATCH,PROCESS}` + 护栏（`864/907/983`） | encoder 已完整实现；decoder 的枚举与设置被注释（`decoder.c:30-32`、`1037-1038`），恢复即可 |
| **错误码** | `cmac.h:170-171` `MAC_NEED_MORE_DATA` / `MAC_NEED_MORE_SPACE`；`180` `MAC_ERROR_TOO_MUCH_DATA` | 已定义但**零使用**，正好服务本设计 |

**结论：设计可行，且比预想的容易——`ape_working` 的直通模式就是为这个场景准备的（注释 `decoder.c:511-513` 写着「直通模式：caller buffer 容量 caller 自管」），只是从未接到公开 API。**

### 5.3 需要新增的东西（增量清单）

1. **输出容量协商**：`ape_working` 目前对直通缓冲**无容量上限**（`decoder.c:511` 注释「容量自管」）。需在帧循环内、**解码前**检查 `want > capacity - produced_total`（`want` 在 `decoder.c:479-491` 已算好）：
   - 全部放不下且 `produced_total == 0` → `false` + `MAC_NEED_MORE_SPACE`，`*out_size = want`（所需最小容量），**不推进**该帧（`dec->ape_frame_idx` 只在该帧成功后才 `++`，`decoder.c:520`，天然可重试）
   - 已产部分帧 → 返回 `true`，`*out_size = produced_total`，输入已前进；用户用剩余输入重进即可
2. **`pcm == NULL` 查询模式**（只解析头）：`ensure_ape_parsed` 成功后**只消费头**（前进到 `frames_offset`），不消费帧数据；返回 `true`。若头不完整 → `NEED_MORE_DATA` 且不前进。
3. **decoder 模式护栏**：2026-08-06 源文件已改用 state 检查——`submit_frames`（`decoder.c:967`）与 `finish`（`decoder.c:1013`）在有 `PROCESS` 状态时报 `INVALID_OPERATION`，`process_frames` 自检（`decoder.c:1036`）。`E_DECODER_API_MODE` 枚举仍注释（`decoder.c:30-32`、`1037-1038`）为 encoder 提供等效 mode 位方案，二者选一即可。
4. **公开包装层**：新增 `process_frames` 包装，PREPARE 态先 `ensure_ape_parsed`，然后直接调 `ape_working`（传非空 output 即直通）。**现有 `decoder.c:1032-1087` 的 APEF 协议实现整个废弃**（它吃 20 字节 APEF 头、无 seek table，与 submit 输入流不同，正是用户否决的）。

### 5.4 用户草案中需要修正的一个语义（case2 数据丢失）

草案 case2：「头 + ≥1 帧数据但无输出 → 返回 false + `NEED_MORE_SPACE`，且移动 `remain ape_data_size` 大小」。

**这是数据丢失 bug**：输入已消费但产物无处可放，用户 realloc 后继续时数据已经没了，会死循环或解码错乱。建议改为：

- `pcm == NULL`（查询态）→ **只消费头**，帧数据全部留下，返回 `true`
- `NEED_MORE_SPACE` 只在实际提供输出缓冲且放不下第一帧时返回（§5.3-1）

「最后 1 帧由用户自己填充满」的场景：在真实容器（seek table 已知 `total_frames`）下**不需要填充**，解码器按 seek table 自然终止；填充只对无 seek table 的自描述流有意义，属可选行为，文档说明即可。

### 5.5 encoder 侧：存在根本性不对称，建议保留自描述帧流

`.ape` 容器的布局是 `descriptor(52) + header(24) + seek table(4×N) + 帧数据 + term`，而 **seek table 内容（每帧绝对偏移）依赖全部帧的大小，只能在 `finalize` 时确定**（`codec.c:506-570`）。因此：

- **decoder 可以流式消费真实 `.ape`**：seek table 在文件头部，`mac_misc_ape_parse` 一次读入（`codec.c:654` 需 `total_frames*4` 字节），之后帧定位全靠它
- **encoder 无法流式产出真实 `.ape`**：头必须先写，但内容最后才知道

所以 encoder 侧建议：

1. **保持 APEF 自描述帧流输出**（现 `encoder.c:870-969`：20 字节全局头 + `[frame_bytes u32][frame_blocks u32][payload]`），仅补上容量协商（`*out_size` 语义、`NEED_MORE_SPACE`）与签名对称化：
   ```c
   bool MAC_API mac_encoder_process_frames(mac_encoder_t* enc,
       uint8_t** pcm, uint32_t in_size,   // PCM 输入/已消费
       uint8_t* ape, uint32_t* out_size,  // APEF 输出，in=容量 out=产物
       mac_error_t** err);
   ```
2. **decoder process 建议支持双格式自动探测**：魔数 `MAC `/`MACF` → 真实容器（ape_working 直通，播放器主场景）；`APEF` → 轻量帧流（与 encoder process 配套，传输场景）。成本是入口一个 `memcmp` 分派，两个路径共享 `mac_frame_decode`。

### 5.6 待决问题（需要用户拍板）

| 问题 | 选项 | 备注 |
|---|---|---|
| decoder process 是否同时支持 APEF 输入 | 只吃真实 `.ape` / 双格式探测 | 若只吃 `.ape`，encoder process 的产物无法喂回 decoder process |
| encoder 是否允许 WORKING 态首次进 process | 否（用户要求 PREPARE 首次）/ 允许（兼容 `new_with_config` 直接 WORKING） | encoder.c:929-936 现在允许，需收紧 |
| pull 模式 `in_size` 语义 | 0=任意 / `~0U`=读到 EOF / 数值=最少读取 | 实现上 pull 窗口读取逻辑可复用 `pull_submit_blocks_*`（`decoder.c:707-801`） |
| `mac_encoder_process_frames` 是否保留旧签名过渡期 | 直接破坏性变更 / 加新函数 | 影响 `tools/encode.random.c:1325`、`decode.random.c` 的 process 用例 |

### 5.7 实施顺序建议

1. `ape_working` 加 `capacity` 参数（`NULL` = 无上限 = 现状，向后兼容）
2. 公开层新增 `process_frames`（PREPARE → `ensure_ape_parsed` → `ape_working` 直通），旧 APEF 实现删除
3. 恢复 decoder `E_DECODER_API_MODE` + 护栏（对齐 encoder.c:85-87）
4. `misc.c` 补 `MAC_NEED_MORE_SPACE` 错误文案（现缺，`misc.c:354-369` 只映射了 TOO_MUCH_DATA/NO_DATA/NEED_MORE_DATA/EOF；NO_DATA 已在 2026-08-06 补上）
5. encoder process 签名对称化 + 容量协商
6. 测试：decode.random.c 增加「直通 process 播放循环」（含容量不足、只够头、跨调用残帧）

**总评：设计方向正确，`ape_working` 直通模式使其近乎「免费」。主要工作不是写解码逻辑，而是补容量协商、恢复模式位、以及明确 encoder/decoder 之间的格式不对称。**

---

## Q6: encoder process 模式直接构造完整 APE 容器的架构建议（2026-08-07）

### 6.1 结论

可以采用上游编码器常见的“先占位、持续写帧、结束时回填”策略，但有一个必要前提：**输出目标必须支持随机访问，或者库必须保存尚不能提交的容器前部/全部帧数据**。

标准 APE 文件把 descriptor、header 和 seek table 放在帧数据之前。descriptor 中的帧区大小与 MD5、header 中的总帧数和最后一帧 blocks、seek table 的长度及每项偏移，最迟到 finish 才能完全确定。因此，已经通过现有 `mac_encoder_process_frames` 返回并被调用方立即发送或丢弃的字节，finish 无法再原地修正。仅在每次 process 中更新编码器内部的 header 副本并不能修正此前已经交给调用方的副本。

建议把编码帧与容器落盘分成两层：

```text
PCM -> frame encoder -> frame record/offset accumulator -> seekable APE writer
                                                       -> finish patch header
```

process 模式仍不使用当前 batch `sink` 缓存完整产物；它把帧立即写入调用方提供的可 seek 输出目标，并仅在内存中保留固定大小元数据、seek 项和编码器工作区。

### 6.2 推荐模式：已知总 PCM 帧数时预留精确头部

当 `mac_encoder_config_t.total_pcm_frames != 0` 时，可以在开始编码前精确计算：

```c
total_ape_frames = ceil(total_pcm_frames / samples_per_block);
seek_bytes = total_ape_frames * sizeof(uint32_t);
frames_offset = descriptor_bytes + header_bytes + seek_bytes + header_data_bytes;
```

推荐流程：

1. **prepare**
   - 验证 `total_pcm_frames`、`samples_per_block` 和 PCM 格式。
   - 计算总 APE 帧数及 seek table 大小。
   - 向可 seek 输出目标写入零占位的 descriptor、header、seek table 和可选 header data。
   - 记录 `frames_offset`、当前输出位置、帧计数、累计 blocks、帧数据字节数和 MD5 状态。
2. **每次 process**
   - 只编码完整帧；不足一帧的 PCM 留给调用方，最后交给 process finish。
   - 写帧前记录当前位置，转换为 APE seek 项并写入内存中的 seek 数组，或立即回填对应 seek 槽。
   - 将编码后的帧直接写到 `frames_offset` 之后，不进入 batch sink。
   - 更新 `total_frames`、`frames_bytes`、累计 PCM blocks、最后帧候选值和 MD5。
3. **process finish**
   - 编码最后不足一整帧的 PCM，确定 `final_frame_blocks`。
   - 写 finish word、terminating data/tag（如果有）。
   - 完成 MD5，构造最终 descriptor/header。
   - seek 回文件起点，覆盖 descriptor/header/seek table 占位区，再 seek 回文件尾。
   - flush；成功后进入 DONE。

这种方案的内存复杂度为 `O(frame_work_buffer + frame_count)`；如果每个 seek 项在 process 时直接回填到输出目标，内存中的 seek table也可以降到 `O(1)`。

### 6.3 总长度未知时不能安全预留任意 seek table

`total_pcm_frames == 0` 时，帧数没有可靠上界。直接预留一个固定“大 seek table”有三个问题：

- 预留不足时，后续扩容会移动整个帧区，所有 seek 值都需要调整；
- 预留过大时，会在文件头和帧数据间留下非规范空洞，不能简单把未用区域保留在最终文件中；
- 已经把帧数据交给顺序输出调用方后，库无法在 finish 时把帧区前移。

因此未知总长度时建议只支持以下两种策略之一：

#### 策略 A：临时帧存储，finish 时组装

process 将编码帧写到临时文件、调用方 spool 或独立 frame sink；内存只保存 seek 相对偏移。finish 知道总帧数后，先写最终 descriptor/header/seek table，再顺序复制临时帧数据。

优点是适用于不可 seek 的最终输出；缺点是需要二次 I/O，且不再是严格意义上的“编码后立即得到最终 APE 字节”。临时存储可由回调提供，避免库自行决定文件系统位置。

#### 策略 B：要求调用方提供可重定位存储

输出目标除 `write/seek` 外再提供 `insert/remove` 或 `truncate/move_range` 能力。finish 扩大或收缩头部后移动帧区，再修正 seek table。该接口复杂、不同 VFS 很难高效实现，不建议作为首选公共 API。

**不建议**让当前顺序缓冲区式 `process_frames` 返回“临时 APE 文件片段”，然后期望 finish 只返回一个补丁：普通调用方无法把补丁应用到已经发送的流，且产物在 finish 前不是有效的标准 APE 文件。

### 6.4 公共 API 分层建议

保留现有自描述 APEF process 流作为纯顺序、低延迟传输格式；另增一个面向标准 APE 容器的 seekable writer 模式，不要让同一函数根据隐含条件改变输出格式。

建议接口形态：

```c
typedef struct _mac_data_sink {
    pfn_mac_notifyb         open;
    pfn_mac_vfs_write       write;
    pfn_mac_vfs_seek        seek;
    pfn_mac_vfs_query_size  query;
    pfn_mac_notify          close;
} mac_data_sink_t;

mac_encoder_t* mac_encoder_new_with_sink(
    const mac_data_sink_t* sink,
    const mac_encoder_config_t* cfg,
    void* usd,
    mac_error_t** err);

bool mac_encoder_process_frames(...);
bool mac_encoder_process_finish(...);
```

语义上应明确区分：

| 模式 | 输出 | 是否标准 APE | 是否要求 seek | 库内缓存 |
|---|---|---:|---:|---:|
| batch submit/finish | finish 返回完整 blob | 是 | 否 | 完整容器 |
| APEF process | 每次返回自描述帧包 | 否 | 否 | 不缓存产物 |
| seekable APE process | 每帧直接写 data sink，finish 回填头 | 是 | 是 | 元数据/可选 seek 项 |
| spool APE process | 每帧写临时 sink，finish 复制到最终 sink | 是 | 最终 sink 可顺序写 | 临时外部存储 |

为避免 API 含混，seekable APE process 的 `process_frames` 最好只报告“消费的 PCM 字节数”和“写出的 APE 字节数”，而不再返回指向内部 APE 缓冲区的指针。写失败、seek 失败或短写统一返回 `MAC_ERROR_OPERATION_FAILED`，并使实例进入不可继续的错误状态。

### 6.5 内部状态建议

可新增独立于 `mac_misc_ape_builder_t` 的流式容器写入器：

```c
typedef struct _mac_ape_stream_writer {
    mac_data_sink_t sink;
    void* usd;
    uint64_t frames_offset;
    uint64_t output_pos;
    uint64_t frames_bytes;
    uint64_t total_pcm_frames;
    uint32_t expected_frames;
    uint32_t written_frames;
    uint32_t final_frame_blocks;
    uint32_t seek_bytes;
    mac_md5_context_t md5;
} mac_ape_stream_writer_t;
```

职责边界：

- frame encoder 只负责 PCM → APE frame bytes；
- stream writer 负责占位、seek 偏移、输出位置、MD5 和 finish 回填；
- batch builder 继续负责内存 blob，不应为了复用而强迫 stream writer 写入 `c_byte_array_t`；
- 两者共享 descriptor/header 序列化、seek 值计算和 final-frame 校验函数，避免形成两套容器格式逻辑。

所有文件偏移和累计大小内部使用 `uint64_t`。若当前公开 APE 实现仍限制单源 4 GiB，应在写入或 seek 值超过可表示范围前返回明确错误，不能静默截断为 `uint32_t`。

### 6.6 seek table 更新策略

有两种可行实现：

1. **内存累计，finish 一次回填**：实现简单，顺序写帧期间不需要频繁 seek；代价是每帧 4 或 8 字节内存。
2. **每帧立即回填 seek 槽**：写帧前保存文件尾位置，seek 到对应槽写 offset，再 seek 回文件尾；内存最小，但每帧增加两次 seek，机械磁盘和远程 VFS 性能较差。

推荐默认使用内存累计、finish 一次回填。以 73728 blocks/frame 计算，数小时音频的 seek table 通常也很小。只有极端低 `samples_per_block` 或受限设备才考虑逐项回填。

“每次 process 时更新 header/descriptor”没有必要：这些字段在 finish 前都不是最终值，频繁回填会增加随机 I/O，却不能让未完成文件获得可靠的可播放性。process 阶段只更新**内存状态和 seek 累计值**；默认在 finish 一次性回填。若需要崩溃恢复，可增加可选 checkpoint 策略，而不应作为正常热路径。

### 6.7 MD5、失败恢复与可见性

- descriptor 的 MD5 必须覆盖与现有 builder 完全相同的范围和顺序；应提取公共 MD5 更新函数并用 batch 产物做逐字节对照测试。
- 占位头写出后，输出目标在 finish 前不是完整有效文件。文档必须规定只有 process finish 成功后产物才可发布。
- 推荐调用方先写临时路径，finish 成功后原子 rename；失败时 truncate 或删除临时文件。
- process finish 应可检测 PCM 总帧数与配置不一致：已知总长度时，多数据返回 `MAC_ERROR_TOO_MUCH_DATA`，少数据返回 `MAC_ERROR_NO_DATA` 或新增更明确的长度不匹配错误。
- finish 回填失败后不得继续 process；否则帧区和头部状态可能不一致。

### 6.8 与上游策略的关系

该方案与上游按文件写入的核心思路一致：先保留容器前部位置，编码期间持续写帧并记录 seek，结束时回到文件头写最终元数据。真正可复用的是**随机访问输出 + finish 回填**，而不是简单地在当前顺序 process 输出前放一个固定占位头。

### 6.9 推荐实施顺序

1. 从 `mac_misc_ape_builder_finalize` 提取 descriptor/header 序列化、seek 计算和 MD5 公共逻辑。
2. 新增内部 `mac_ape_stream_writer_t`，先只支持 `total_pcm_frames != 0` 的精确预留模式。
3. 新增 seekable data sink 构造入口和 `mac_encoder_process_finish`，保持现有 APEF process API 行为不变。
4. 增加 batch 与 seekable-process 的逐字节一致性测试，包括单帧、多帧、短末帧、mono/stereo 和不同压缩等级。
5. 增加短写、seek 失败、finish 回填失败、总帧数不一致及 4 GiB 边界测试。
6. 确有未知长度需求后，再增加外部 spool 模式；不要先实现固定超大占位或帧区整体搬移。

**建议结论：可以做，而且适合需要边编码边落盘、但不希望把完整 APE 缓存在内存中的场景。首版应限定“已知总 PCM 帧数 + 可 seek 输出目标”，finish 只做末帧编码和一次性头部回填；未知总长度改走外部 spool。现有顺序 APEF process 模式继续保留，用于网络传输和不可 seek 输出。**
