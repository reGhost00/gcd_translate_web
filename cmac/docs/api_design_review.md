# cmac API 设计回顾与分析

> 本文档回答 @design.md 末尾的 5 个问题，基于上游 MAC SDK 3990+ 的行为和 cmac 当前架构。

---

## Q1: decoder_new_with_config 的 config 到底是什么？

### 现状

| 创建方式 | 编码器 | 解码器 |
|----------|--------|--------|
| `_new()` | 自动从 PCM 数据解析 WAV 头 → 推断参数 | 自动从 APE blob 解析 DESCRIPTOR + HEADER → 推断参数 |
| `_new_with_config` | 提供 `mac_encoder_config_t`（含 pcm_format, samples_per_block, adpcm_bps 等） | 提供 `mac_wavefmt_t*`（含 channels, sample_rate, samples_per_block 等） |

### 关键发现

**解码器 `new_with_config` 的 config 是 PCM 格式描述，不是 APE 文件头的二进制内容。**

原因：

1. **encoder 侧**：`mac_encoder_new_with_config` 的 config 描述的是**输入**（PCM 格式）。同样地，decoder 的 config 描述的也应该是**输入/输出双方的最低公共信息**——即解码后的 PCM 长什么样。

2. **真实 APE 的解码**：APE_DESCRIPTOR + APE_HEADER 是**容器层**的内部细节。如果要求用户在创建解码器之前就手动解析出这些 52+24 字节，那整个容器层 API 就没有意义了。正确的流程是：

```
用户拿到 .ape blob → 库内部调用 mac_misc_ape_parse → 自动填充 mac_ape_info_t → 开始 decode
```

3. **当前 decoder_init_core 的验证逻辑**（decoder.c:693-724）：它只检查 `channels`, `samples_per_sec`, `bits_per_sample==16`, `block_align==channels*2`, `samples_per_block`。这完全不需要用户提供 APE 文件头。

### 建议

**2026-08-03 更新（已实施，见 `docs/api-decoder-config-rework.md`）**：上述
“对称 config”方向最终被推翻 —— 解码端“已知格式”构造成分整体做了减法：
`mac_decoder_new_with_config` 停用（入 `#ifdef _old`），`mac_decoder_new_full`
去掉 `fmt` 参数；格式一律由容器自动解析，经 `mac_decoder_get_format` /
`mac_decoder_get_frames`（DONE 态限定）查询，与编码器“两次 finish +
get_format”镜像。`mac_ape_info_t` 及容器 API 收敛为库内部（`srcs/misc.h`）。
以下旧建议仅作历史对照。

`mac_decoder_new_with_config` 的 config 应改为一个新类型 `mac_decoder_config_t`，语义与 `mac_encoder_config_t` 对称：

```c
typedef struct _mac_decoder_config {
    mac_wavefmt_t pcm_format;       // 解码输出的 PCM 格式
    uint16_t      samples_per_block; // 对应 APE_HEADER.nBlocksPerFrame
    uint64_t      total_pcm_frames;  // 可选：总 PCM 帧数
} mac_decoder_config_t;
```

这比直接暴露 [APE_DESCRIPTOR][APE_HEADER][SEEK TABLE] 对用户友好得多。用户只需知道"输入是 44100Hz 16bit 立体声的 APE"即可。

如果需要从已有 APE 文件获取这些参数，流程是：
1. 用 `mac_misc_ape_parse(blob, len, &info, NULL)` 解析
2. 从 `info.channels`, `info.sample_rate`, `info.bits_per_sample`, `info.blocks_per_frame` 填入 config
3. 创建解码器

---

## Q2: process_frames 接口与 seek 支持

### 上游 MAC SDK 的对应设计

上游 `IAPEDecompress` 只有两个核心接口：

| 接口 | 签名 | 语义 |
|------|------|------|
| `GetData` | `int GetData(uint8_t* buf, int64 nBlocks, int64* pRetrieved, APE_GET_DATA_PROCESSING* proc)` | 解码最多 nBlocks 个 block 到 buf |
| `Seek` | `int Seek(int64 nBlockOffset)` | 跳转到绝对 block 位置 |

**关键特征**：
- `GetData` 是**每调用产生新输出**的流式接口，**没有**内部累积所有输出
- 内部有一个单帧的 `CCircleBuffer`（~4608 blocks）作为 jitter buffer
- 用户自行循环调用直到 nBlocksRetrieved == 0
- **没有**类似 `process_frames` 的公开接口——帧解码是完全内部的

### process_frames 的可行性

`mac_decoder_process_frames` 完全可行且与上游设计方向一致。实际它比 `GetData` 更灵活——通过指针移动的方式允许用户零拷贝消费。

实现要点：

```c
bool mac_decoder_process_frames(mac_decoder_t* dec,
    uint8_t** ape,    // in/out: 输入 APE 数据指针，输出未消费部分
    uint8_t** pcm,    // out: 产出的 PCM 数据指针（弱引用，非拷贝）
    uint32_t* bytes,  // in/out: 输入大小，输出本次产出的 PCM 字节数
    mac_error_t** err)
{
    // 1. 如果是首次调用，解析 APE 文件头（lazy init）
    if (!dec->ape_parsed) {
        if (!mac_decoder_ensure_ape_parsed(dec, *ape, *bytes, err))
            return false;
    }
    // 2. 从 ape_frame_idx 开始，解码尽可能多的帧（至少 1 帧）
    // 3. 产物直接指向内部 buffer，不拷贝到 sink
    // 4. 移动 *ape 指针指向已消费的 APE 数据末尾
    // 5. *pcm 指向解码产物的 PCM 起始位置
    // 6. *bytes = 产物 PCM 字节数
}
```

与当前 `submit_frames` 的核心区别：
- **不累积**到 `sink`（`c_byte_array_t`），产物直接给用户
- **不等待 finish**，每次调用都出结果
- 适合播放器场景：解码一帧 → 送入音频设备 → 下次调用解码下一帧

**`mac_decoder_process_frames` 的用户使用模式建议改为更直接的 API**，避免你示意的 memmove 操作：

```c
// 更直接、零拷贝的用法：
uint8_t* ape_data = ...;  // 整段 APE blob
uint32_t ape_size = ...;
uint8_t* pcm_ptr = NULL;
uint32_t pcm_bytes = 0;

// 循环调用直到读完
while (ape_size > 0) {
    uint32_t produced = ape_size;
    if (!mac_decoder_process_frames(dec, &ape_data, &pcm_ptr, &produced, &err))
        break;
    // 使用 pcm_ptr[0..produced-1]，直接在库的内部 buffer 上消费
    // 无需 memmove、无需额外分配
    play_audio(pcm_ptr, produced);
    ape_size -= produced;  // ape_data 已被推进
}
```

### encoder 侧对称接口

`mac_encoder_process_frames` 同样可行。它把 PCM 直接编码为 APE 帧，产物通过 `*ape` 弱引用返回。

### seek_to_frame 可行性

**在推模式（push）下**（完整 blob 在内存中）：
- 直接把 `dec->ape_frame_idx` 设为目标帧索引即可实现 O(1) 跳跃
- 无需额外 I/O，因为 `dec->ape_blob` 持有完整数据

```c
bool mac_decoder_seek_to_frame(mac_decoder_t* dec, uint32_t frame_idx,
                                mac_error_t** err)
{
    if (!dec->ape_parsed) {
        mac_set_error(err, MAC_ERROR_INVALID_OPERATION);
        return false;
    }
    if (frame_idx >= dec->ape_info.total_frames) {
        mac_set_error(err, MAC_ERROR_BAD_PARAMETER);
        return false;
    }
    dec->ape_frame_idx = frame_idx;
    c_byte_array_set_size(dec->sink, 0); // 清空累积输出
    dec->frames = frame_idx * dec->ape_info.blocks_per_frame;
    return true;
}
```

**在推挽模式（pull）下**（有 `mac_data_source_t::seek` 回调）：
- 用 seek table 中的文件偏移 + `read` 回调来定位到帧数据
- 比 push 模式复杂，但因为 VFS 已经提供了 seek 函数，同样可以实现

**Seek 的语义**：
- **帧级定位**：跳到第 N 帧的开头，下一帧 decode 从此开始
- **块级定位**（更精细）：跳到第 N 个 block，等价于上游 `IAPEDecompress::Seek(nBlockOffset)`
  - 计算目标帧 = nBlockOffset / blocks_per_frame
  - 计算帧内偏移 = nBlockOffset % blocks_per_frame
  - seek 到目标帧 → decode → 丢弃前 offset 个 block

**"裁剪（cropping）"**：通过 `seek_to_frame(start)` + 限制 `total_frames` 或拦截 `process_frames` 到 `end`，等价于上游 `CreateIAPEDecompressEx2(info, startBlock, finishBlock, &err)`。这在播放器中用于循环播放片段/预览选段。

---

## Q3: ape_format.c 能否合并进 encoder.c 和 decoder.c？

### 当前依赖关系

```
encoder.c ──调用──→ mac_misc_ape_builder_new/append_frame/finalize/take      [来自 ape_format.c]
                    mac_misc_ape_barr_data/size

decoder.c ──调用──→ mac_misc_ape_parse/get_frame/ape_info_free               [来自 ape_format.c]
                    mac_misc_ape_barr_data/size
```

### 合并可行性分析

ape_format.c 包含 5 个逻辑区域：

| 区域 | 行数 | 被谁使用 | 能否合并 |
|------|------|----------|----------|
| MD5 实现 | ~115 行 | 仅 builder（ape_format.c 内部） | 可留在原地或移至 misc.c |
| bit I/O 辅助 | ~35 行 | 整个 ape_format.c | encoder.c/decoder.c 有各自的重复实现 |
| APE Tag | ~200 行 | builder（finalize 时序列化），parse 时解析 | 最好独立成 ape_tag.c |
| APE Builder | ~275 行 | 仅 encoder | 可合并入 encoder.c |
| APE Parser | ~120 行 | 仅 decoder | 可合并入 decoder.c |

**不建议强行合并**，理由如下：

1. **单一职责**：encoder.c 已经 860 行（含 ADPCM 编码、bits_writer、推拉状态机、WAV 头解析），再塞入 275 行 builder 逻辑和 115 行 MD5 就接近 1250 行。decoder.c 也类似。

2. **独立可测性**：容器层有自己的 `test_ape_container` 测试，不依赖 codec。合并后无法单独测试容器逻辑。

3. **抽象边界**：容器层（APE 文件格式）和 codec 层（PCM↔压缩帧）是正交的概念。合并会模糊这个边界。

### 推荐方案：保持分离，清理重复

| 动作 | 说明 |
|------|------|
| **不动** | ape_format.c 保持独立文件 |
| **提取公共** | `wr_u16_le`, `rd_u16_le`, `wr_u32_le`, `rd_u32_le` 移到 `misc.h`/`misc.c`，替换 encoder.c/decoder.c 中的重复实现 |
| **MD5** | 留在 ape_format.c 作为 static，或移至 misc.c 作为内部工具 |
| **Tag** | 保持现状，或按 design.md 提议独立为 `ape_tag.c`（当 Tag API 需要公开到 cmac.h 时） |
| **验证** | `ninja test_ape_container` 继续通过；`ninja test_encoder` / `ninja test_decoder` 继续通过 |

---

## Q4: 下一步可推进的工作

### 优先级建议

基于 todo.md 的现有进度（Step A 完成、B 部分完成、C 未开始、D 基本完成、E 未做）：

| 优先级 | 工作项 | 独立性 | 验证方式 |
|--------|--------|--------|----------|
| **P0** | **convert tools 输出真 .ape**（Step E 的第一步） | 独立；不需要 range coder | `ffprobe out.ape` 能识别；上游 MAC.exe 能解码 |
| **P0** | **添加 process_frames 接口**（本条 Q2） | 独立；不改变现有 submit 路径 | 已有 encoder/decoder 的 roundtrip 测试 |
| **P0** | **修复 encoder 末帧块数** | 独立 | 编码非整秒 PCM → `final_frame_blocks` 正确 |
| **P1** | ~~公共容器 API 暴露到 cmac.h~~ **已完成相反方向**（2026-08-03）：容器 API 收敛为库内部（`srcs/misc.h`） | 独立 | `test_ape_container` 改用 cmac.h |
| **P1** | **Range coder 单元测试**（Step C） | 完全独立 | nibble 字节级 roundtrip |
| **P2** | **添加 seek_to_frame 接口**（本条 Q2） | 依赖 process_frames | 编码 → seek → 解码验证 |
| **P2** | **API 对称性重构**（本条 Q1/Q5） | 较独立 | 编译 + 现有测试 |
| **P3** | **预测器替换 ADPCM** | 依赖 range coder | PCM roundtrip 无损验证 |

### 最容易分解且独立验证的 3 项

1. **末帧块数修复**：只改 encoder.c 中 finish 时的逻辑，加一行 `mac_misc_ape_builder_set_final_frame_blocks`。测试：编码 1.5 秒（非 blocks_per_frame 整数倍）的 WAV。

2. **process_frames 接口**：新增函数，不改现有 submit 逻辑。测试：编码器用 process_frames 产生的 APE 帧与 submit_frames+finish 产生的字节级一致。

3. **公共 bit I/O 提取**：纯重构，把 `wr_u16_le` 等移到 misc.c。测试：编译通过 + 现有测试全部通过。

---

## Q5: API 设计与架构优化建议

### 1. Config 参数对称性

| 当前问题 | 建议 |
|----------|------|
| `mac_encoder_new_with_config` 接受 `mac_encoder_config_t*` | 保持 |
| `mac_decoder_new_with_config` 接受 `mac_wavefmt_t*` | ~~改为 `mac_decoder_config_t*`~~ **已移除**（2026-08-03，见 `docs/api-decoder-config-rework.md`）：解码端不需要“已知格式”入口，格式由容器自动解析 |
| decoder 的 `new_with_config` 语义是"跳过 APE 头解析" | ~~文档应清晰说明：提供 config 就跳过解析，否则第一次 submit 自动解析~~ **已移除**：`mac_decoder_new_full` 去掉 `fmt` 参数；解析只在 prepare/finish 各一次 |

这样 encoder 和 decoder 的 `new_full(src, cfg, usd, err)` 接口签名对称——enc 用 `mac_encoder_config_t*`、dec 用 `mac_decoder_config_t*`，都是 `NULL` 表示自动解析。

### 2. 消除冗余缓冲

```c
// encoder.c:373-376 中，submit 时同时写 sink 和 ape_builder：
c_byte_array_append(enc->sink, enc->buff, (uint32_t)wrote);   // sink: 原始 ADPCM
mac_encoder_process_adpcm_block(enc, enc->buff, (uint32_t)wrote, err); // ape_builder: 封装后的帧
```

**问题**：`sink` 中的数据最终不再使用（ape_builder 是 source of truth），却一直保留到 free。在大文件编码时浪费内存。

**建议**：当 ape_builder 已激活时，停止向 sink 写入。sink 只在"legacy WAV 路径"使用。

### 3. 解码器的 ape_blob 所有权

```c
dec->ape_blob     = blob;    // 非拥有指针
dec->ape_blob_len = bytes;
```

**问题**：decoder 保存了用户传入 blob 的非拥有指针。如果用户在 finish 之前释放了原始 APE 数据，`mac_misc_ape_get_frame` 会访问野指针。

**建议**：考虑两种方案：
- **文档约束**：声明 `ape_blob` 必须在 decoder 生命周期内保持有效（类似 Rust 的借用规则）
- **安全拷贝**：在首次 `ensure_ape_parsed` 时把 seek table 拷贝出来，但不保留整段 blob。需要 frame 数据时按偏移从原始 buffer 读取（要求用户数据仍在）。

推荐前者（文档约束），因为后者破坏了零拷贝设计目标。上游 MAC SDK 也是同样的约定——`IAPEIO` 指向的文件必须在 decode 期间保持可读。

### 4. process_frames 与 submit_frames 的共存设计

两个接口语义重叠但用法不同：

| | `submit_frames` + `finish` | `process_frames` |
|---|---|---|
| 累积产物 | 累积到 sink，finish 时一次输出 | 每次调用直接输出，不累积 |
| 适合场景 | 编码/解码整文件 | 播放器、流式处理 |
| 状态管理 | prepare → working → done | 无状态机，每次都工作 |

**建议**：两者用同一个状态机变量（`typeof(submit)` 函数指针或独立的 `process` 函数指针）区分。创建时根据是 `_new()` 还是 `_new_for_streaming()` 设置不同的处理函数。

### 5. 引用计数的必要性

encoder 和 decoder 都实现了 `_ref()`/`_unref()`。在当前架构下（单线程、单次使用），引用计数带来额外复杂度而无实际收益。

**建议**：暂保留（文档说"所有操作都不是线程安全的"），但在 `cmac.h` 中标记为实验性，或干脆去掉直到有明确的多主共享需求。

### 6. 容器层 API 的公开化

`mac_misc_ape_*` 系列目前是内部 API（放在 `libs/srcs/ape_format.h` 而非 `libs/cmac.h`）。

**建议**：将以下函数加入 `cmac.h`，让工具代码可以直接构建/解析 APE 文件：
- `mac_misc_ape_parse` / `mac_ape_info_free`
- `mac_misc_ape_get_frame`
- `mac_misc_ape_builder_*`（完整的构建器 API）
- `mac_misc_ape_tag_*`（如果 Tag 需要公开）
- `mac_misc_ape_md5_recompute`

### 7. 错误处理一致性

Encoder 的 `mac_set_error_and_return` 宏使用 `MAC_ERROR_DOMAIN_ENCODE`，Decoder 使用 `MAC_ERROR_DOMAIN_DECODE`。但 `ape_format.c` 的 `mac_misc_ape_parse` 对非 APE 文件返回 `MAC_ERROR_DOMAIN_DECODE`——如果解析器在编码路径（如校验）也被调用，会导致 domain 错乱。

**建议**：容器层函数使用 `MAC_ERROR_DOMAIN_GLOBAL` 或新增 `MAC_ERROR_DOMAIN_CONTAINER`，与编解码器的 domain 明确区分。

---

## 总结

| 问题 | 结论 |
|------|------|
| Q1: decoder config | 应为 PCM 格式描述（`mac_decoder_config_t`），不是 APE 头裸字节 |
| Q2: process_frames | 可行，与上游 GetData 精神一致；seek_to_frame 在推模式下 O(1) 可行 |
| Q3: ape_format.c 合并 | 不建议合并；保持 3 文件分离，提取公共 bit I/O 到 misc.c |
| Q4: 下一步 | P0: tools 输出真 .ape + process_frames + 末帧块数；P1: range coder |
| Q5: 架构优化 | config 对称化、消除 sink 冗余、文档化 blob 生命周期、错误 domain 分离 |



APE 格式设计上有两层 >4 GiB 支持机制：
字段	作用
APE_DESCRIPTOR.nAPEFrameDataBytesHigh	高 32 位 frame data 字节数；用于在不知道 seek 表的情况下定位文件尾部 / tag。独立于 seek 表。
Seek table 32-bit 回卷	MAC SDK 编码器写入 seek_table[i] = (uint32_t)(io_position + final_bytes)，所以 32-bit 值故意在 >4 GiB 时回卷。解码端用 Convert32BitSeekTable 累加 0x100000000 还原。
docs/todo.md 顶部已写了这一段说明；README 容量限制也写在 cmac.h 头部 file-level comment 里：**"cmac currently caps each individual source at 4 GiB"**。
2. mac_decoder_finish in-place refactor（删除 mac_decoder_pad_tail 内部 alloc）
- mac_decoder_finish(blob, &bytes, …) 现在只计算 mac_decoder_finish_window_size 拿最小窗口字节数，不再 mac_malloc。
- 用户的约定：blob 已经满足"consumed prefix 已 memset 为 0 + 尾部 memmove 到 base"，库读 in-place，余下 bytes..win_bytes 区域由调用方预设好的 0 覆盖。
- convert.{push,pull,process}.c 在调用 finish 前都先做：
if (remain) {
    memset(buf, 0, consumed);
    memmove(buf, buf + consumed, remain);
}
const uint8_t* tail = remain ? buf : NULL;
mac_decoder_finish(dec, tail, &remain, …);
- mac_decoder_ensure_ape_parsed 仍然处理首次解析需要更大缓冲时回 NEED_MORE_DATA，不缓存用户原始数据。
3. cmac.h 完整文档
- 顶部 file-level comment 介绍 lib、memory models、capacity、error model。
- 每个 enum 字段加了 inline /**< */ Doxygen 注释。
- 每个 struct 字段加了 docs。
- 每个 MAC_API 公开函数加了完整 Doxygen 块：\param / \return / Behaviour summary / 内存契约 / 调用模式。
- readme.md 同步更新了对 finish 的合约描述。
4. 回归验证