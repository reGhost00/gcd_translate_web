# 目标
重新实现一个基于 C 的 ape 编解码静态库
- 提供 C 接口方便其它项目使用；公共 API 可直接产出可写盘的 `.ape`
- meson & cmake；静态库，子项目嵌入
- 仅支持最新（≈3990）比特流；仅 gcc/clang；仅 sse4.2/avx2/avx512
- 回调数据源 + 推 / 推挽 /（高级）拉
- **目标对齐**：兼容 MAC SDK（参考 `Source/MACLib`）产出的全部 3990 文件，含
  任意 `compression_level` (1000/2000/3000) 与 `blocks_per_frame` (73728 / 73728·4 /
  73728·16)、含 8/16/24-bit，含 mono/stereo/multichannel。
  物理约束（仅 16-bit mono/stereo）可在后续放开。

# 代码风格
类 Gnome：申请/释放成对；`xxx_new`/`xxx_free` 或 `init`/`destroy`；一行一语句。

# APE 文件结构（磁盘顺序）

```
[JUNK?][APE_DESCRIPTOR 52][APE_HEADER 24][SEEK TABLE n*4]
[HEADER DATA?][APE FRAMES…][TERMINATING?][APE TAG?]
```

不是 RIFF chunk 链；descriptor 预存各段 size，seek 表存**文件绝对字节偏移**。

**关键不变量**（来自 MAC SDK 的 `APECompressCreate::WriteFrame`）：

```
write_frame(pcm):                                              // MAC SDK
    seek_table[i] = current_io_position + m_nFinalBytes        // 绝对偏移
    FixupFrame(p, len, m_nFinalWord, m_nFinalBytes)            // switchBS + memmove + switchBS
    write(p, aligned_len = (len + final) & ~3)                 // 按 4B 写入
    m_nFinalWord = *(uint32*)(p + aligned_len)                 // 末尾 0..3 字节作下帧 leftover
    m_nFinalBytes = (len + final) % 4
```

→ **逐帧尾部 + 跨帧 leftover**：`FixupFrame` 使用 *SwitchBufferBytes* 翻转每 4 字节
字序，并把上一帧 final word 字节移至本帧起点。读端必须：

1. 用 `nSeekRemainder = (seek_byte[i] - seek_byte[0]) % 4` 回退到 4 字节边界，
   多读 `nSeekRemainder + 4` 字节的 buffer trailer。
2. `DecodeFrame(nSeekRemainder, blocks_per_frame)` 启动时调用
   `FillAndResetBitArray(0, nSkipBytes*8)` 直接**越过**前 `nSeekRemainder` 字节。
3. （可选）seek 表落盘前对值做 `Convert32BitSeekTable` 的 `nSeekAdd` 回卷累加
   （>4 GiB 文件才用得到，但实现规范应保留）。

→ **完成**（详见 `docs/todo.md` 与源码）：
- `mac_ape_info_t.seek_table64` 已扩展 `int64_t` 数组，parse 时按 `Convert32BitSeekTable` 累加 `0x100000000`。
- `mac_decoder_seek_reminder_for(info, frame_idx)` 提供 `(seek[i] - seek[0]) % 4`。
- `mac_decoder_ape_working` 在每帧入口计算 `nSkip`，把 `dec->ape_leftover`（跨 submit 累积的 0..3 字节）与 frame body 拼装成 `[nSkip|frame|tail]` 的私有 buffer，传给
- `mac_frame_decode_skip(data, data_bytes, n_skip_bytes, ...)`：库内部的私有 API，公开为 header 以便未来直接 mmap 解码路径复用。
- `mac_decoder_finish(blob=tail, *bytes=remain)`（推模式）：`mac_decoder_finish_window_size` 计算末帧完整窗口后**原地**读取用户 buffer —— 调用方需自行 `memset(0, 已消费前缀)` 并把尾段 memmove 回 buffer 基部（约定见 `cmac.h` 与 `tools/convert.*`）。**注意**：`mac_decoder_pad_tail` 已不存在，用户**仍需**为尾部对齐预留并清零空间（readme 同步说明）。

# 分层

```
应用 / tools
    ↓ cmac.h
容器 mac_misc_ape_* / tag_builder   （写盘、parse、seek table、MD5、tag、frame alignment）
    ↓
codec mac_encoder_t / mac_decoder_t （submit / finish / 帧状态机 / nSeekRemainder 重定位）
    ↓
帧封装 [nSkipBytes | size|crc|payload] （过渡）→ 真实 MAC frame（位流位序、范围编码）
    ↓
熵编码 + predictor （PE 范围编码器 + 3950-style predictor）
```

# 数据模型

| 模式 | 创建 | 驱动 | sink |
|------|------|------|------|
| **推** | `*_new` / `*_new_with_config`（编码器）；解码器仅 `*_new`（2026-08-03 起，格式由容器自动解析） | 用户 `submit` | 默认可缓存产物 |
| **推挽** | `*_new_with_source`（或 `*_new_full(src, …)`，`src != NULL`） | 用户 `submit` 触发 `read` | 库缓存 |
| **拉** | 高级 API（todo） | 库内部拉完整源 | 自动整文件 |

**模式判定规则（2026-08-06 定稿）**：创建编/解码器时只要提供了回调数据源（`src != NULL`、含 `read`）即为**推挽**，否则为**推**。
推模式下 `submit` 提交原始数据；推挽下 `submit` 语义变为「让库从 `read` 读取至少 `*bytes` 字节」，输入数据参数忽略（解码器侧 `blob` 可传 NULL）。`finish` 完成编解码并输出产物；推模式 `finish` 可携带最后一段数据，推挽模式 `finish` 忽略输入并持续 `read` 直到 EOF。

`submit` 只处理完整帧；尾帧由 `finish` 处理。`nSeekRemainder` 由 codec 层在帧入口
处理，对上层透明。

# Config 对称性（Q1 结论）

## 首次 submit 一定要解析头吗？

| | 编码器 | 解码器 |
|--|--------|--------|
| 无 config | **是**：探测/解析输入流头（历史兼容 WAV 探测；APE 路径解析 DESCRIPTOR+HEADER+SEEK+ALIGN） | **是**：`mac_misc_ape_parse` + 应用 `Convert32BitSeekTable` 等价处理 |
| 有 config、PCM 完备 | **跳过 PCM 探测**，直接 working；PCM 格式取自 config | **不代替** APE 容器头；仅提供**输出 PCM 期望布局**校验/缓冲预分配 |
| 有 config、仅 level（PCM 字段为 0） | **停 PREPARE**，仍探测 WAV；`compression_level` 保留 | （解码器无此旋钮） |

## `mac_encoder_new_with_config` 合理字段

用户易知的音频与编码参数——`mac_encoder_config_t`：

- `pcm_format`：channels / sample_rate / bits / block_align（可全 0 = 仍探测）
- `samples_per_block`（= APE `nBlocksPerFrame`；0 时按 `level` 推导）
- `compression_level` / `level`
- 可选 `total_pcm_frames`（辅助 last final frame）

**不是**描述符/seek 表。

## `mac_decoder_new_with_config` 不应是 RAW 头

**不要**要求用户拼 `[DESCRIPTOR][HEADER][SEEK]`。

**2026-08-03 更新**：本接口已按 `docs/api-decoder-config-rework.md` 移除——解码
端的“已知格式”构造成分被删除（`mac_decoder_new_with_config` 入 `#ifdef _old`，
`mac_decoder_new_full` 的 `fmt` 参数去掉）。格式一律由容器自动解析，通过
`mac_decoder_get_format` / `mac_decoder_get_frames` 查询（DONE 态限定，与编码器
对称）；`mac_ape_info_t` 及其容器 API 收敛为库内部（`srcs/misc.h`）。以下旧设计
仅作历史对照。

合理对称物只有**音频格式**（与 encoder 两侧共享概念）：

```c
// 语义（目标）——输出/校验用，不是容器本身：layout expected after decode
typedef mac_wavefmt_t mac_decoder_config_t; // 过渡：继续用 wavefmt
// 或独立：
// typedef struct { uint16_t channels; uint32_t sample_rate; uint16_t bits; uint32_t blocks_per_frame; } mac_codec_format_t;
```

行为：

1. **默认推荐**：`mac_decoder_new()` + 流式 submit → 库自己 `mac_misc_ape_parse`。
2. **with_config**：用户已知 rate/ch/bits（例如 UI 已 ffprobe）时预分配缓冲；**首次仍以流上的 APE 头为准**，不一致则报错。
3. **高级（播放器 mmap 整文件）**：先 `mac_misc_ape_parse`，再（计划）`mac_decoder_apply_ape_info(dec, &info)` 跳过二次 parse；seek table 仍来自 info，**不是**用户手填。
4. **新增**：`info.seek_table[]` 必须包含每个帧起点附近的"绝对偏移"，但**入口
   仍由 codec 层回退到 4 字节对齐 + 越过 `nSeekRemainder*8` bits**。

→ **可跳过的工作**仅有“探测未知格式”；**不可跳过**的是 seek table + 帧对齐
   + 范围编码器状态跨帧重建。

# 低级 API（当前 / 目标）

```c
// 推：submit 缓存帧；finish output≠NULL → 完整 .ape / 完整 PCM
bool mac_encoder_submit_frames(mac_encoder_t*, uint8_t** pcm, const uint8_t** ape_or_null, uint32_t* bytes, mac_error_t**);
bool mac_encoder_finish(mac_encoder_t*, const uint8_t* tail_pcm, uint32_t* bytes, uint8_t** output_ape, mac_error_t**);

bool mac_decoder_submit_frames(mac_decoder_t*, uint8_t** ape, const uint8_t** pcm_or_null, uint32_t* bytes, mac_error_t**);
bool mac_decoder_finish(mac_decoder_t*, const uint8_t* tail_ape, uint32_t* bytes, uint8_t** output_pcm, mac_error_t**);
```

## process_frames
```c
// 产物写入调用方缓冲区（直接写，无内部 sink）
bool MAC_API mac_encoder_process_frames(mac_encoder_t* enc, uint8_t** pcm, uint8_t in_size, uint8_t* ape, uint8_t* out_size, uint32_t* bytes, mac_error_t** err);
bool MAC_API mac_decoder_process_frames(mac_decoder_t* dec, uint8_t** ape, uint8_t** pcm, uint32_t* bytes, mac_error_t** err);
```

- `process` 与 `submit`/`finish` 互斥；encoder 有 `E_ENCODER_API_MODE` 硬隔离，
  decoder 无 mode 字段（依赖 `submit` 置为 `mac_decoder_submit_finish` → EOF 兜底）。
- **没有**输出容量协商：无 `MAC_NEED_MORE_SPACE` / `MAC_ERROR_TOO_MUCH_DATA`，
  `*bytes` 为「输入原始字节数 → 输出产物字节数」，非 back-pressure 协议。
- decoder process 强制 `ape && *ape && pcm && *pcm && bytes && *bytes`（不支持只解析头/查询）。
- 推挽（pull）模式：`mac_encoder_process_frames` 在 `enc->pull` 时允许 `pcm == NULL`；解码器入口对 pull 同样放行。
- `mac_encoder_process_frames` 在 PREPARE 或 WORKING 时走 prepare（WORKING = 已有 PCM config，跳过探头）。

（旧「目标 API」——NULL 查询、in_size/out_size、NEED_MORE_SPACE——见
`docs/api-design-diff-current-vs-requested.md`，与当前实现不符，未实现。）

# APEF 进程流格式（cmac 独家）

> APEF 是 cmac 为**无 seek table 的自描述帧流**发明的容器魔数，只用于
> `mac_encoder_process_frames` ↔ `mac_decoder_process_frames` 配套的流式接口；
> 不是 Monkey's Audio 文件格式，上游 MAC SDK / ffmpeg 均不认识、也产不出。
> 帧载荷本身是标准 APE 帧位流，与 .ape 文件内帧数据完全一致。

## 布局（encoder.c:870-900 / decoder.c:88-123）

```
[APEF 4B][channels u32][sample_rate u32][block_align u32][samples_per_block u32]  ← 20 字节全局头
[frame_bytes u32][pcm_frames u32][frame_body bytes] × N                            ← 每帧 8 字节头 + 载荷
```

全局头即 decoder 所需的全部格式信息（声道/采样率/block_align/blocks_per_frame）；
每帧自带字节长度与 PCM 帧数，解码端无需 seek table 即可定界、可任意截断/拼接重试。

## 为什么存在

| | 真实 .ape 容器 | APEF |
|---|---|---|
| seek table | 必需，且位于**文件头部**；写盘前必须知道全部帧偏移 | 无 |
| 编码侧 | 要么预知总帧数（上游 `InitializeFile` 先写全 0 表占位、Finish 回填，`APECompressCreate.cpp:275-281, 352-357`），要么整文件缓存后回填 | 帧自带长度，边编边出，**长度未知**也可 |
| 解码侧首帧延迟 | prepare 必须先把整张 seek table 缓冲进窗口（`codec.c` 要求 `seek_table_offset + total_frames*4 ≤ bytes`）才出音频 | 20 字节即可开工 |
| 随机访问 | 支持（seek 表 + nSkip 对齐） | 不支持（纯顺序流） |

结论：**APEF 只服务编码侧**（流式/长度未知输出）。解码侧真实 .ape 在 prepare
即可读全 seek table，顺序解码并不需要 APEF——decoder 的 `process_frames`
双格式自动探测（`MAC `/`MACF` → ape_working 直通；`APEF`/`APE ` → 8 字节帧头
循环）只是为了把 encoder process 的产物喂回 decoder process，形成自洽闭环。

## 演进为 cmac 独家新 ape 格式的建议（按风险递增）

1. **维持现状（推荐默认）**：APEF 仅作进程内/内存流格式，不落盘、不对外；
   落盘一律标准 .ape（`MAC `）。对外"流式编码"= 已知总长度 + 占位回填（上游同款
   做法），APEF 只出现在内存管道里。
2. **APEF 文件化**：魔数沿用 `APEF`（或 `CMAC`），扩展名 `.apef`；头加版本、
   flags、MD5，可选稀疏索引。适合"录制型无 seek 流"。代价：上游/ffmpeg 不可读，
   播放器必须内置 cmac，且无法拖进度条。
3. **新版本号 v4.0（魔数 `MAC ` 不变）**：descriptor 增字段或 `nFormatFlags`
   加 `NO_SEEK_TABLE` 类标志位。兼容性最差——旧播放器对该位行为未定义，
   读一个"没有 seek table"的文件会产生与 v3.98 旧布局类似的风险
   （这正是本次新增 `MAC_ERROR_UNSUPPORTED_INPUT_FILE` 版本门要拦截的一类问题）。
4. **混合（当前架构的自然结论）**：APEF 负责"流"（内存/管道），.ape 负责"盘"，
   两者共享同一帧位流（`mac_frame_encode/decode`），转换零成本。

约束提醒：上游 `CAPEHeader::Analyze`（`APEHeader.cpp:164`）以
`nVersion >= 3980` 分流新旧格式；cmac 只解析新格式（v3.98+），对旧布局
（v3.97 及更早，如 `3rd Party` 的 Yesterday Once More / Hotel California）
在 prepare 阶段直接返回 `MAC_ERROR_UNSUPPORTED_INPUT_FILE`（`codec.c` 版本门）。
若推新版本号，descriptor 布局必须保持对 v3.98+ 既有解析器向后可读。

## seek（目标 API）

```c
// encode：仅在内存 builder / 已缓存帧上下文有意义——“从第 N 帧起丢弃”用于裁剪导出
bool mac_encoder_seek_to_frame(mac_encoder_t* enc, uint32_t frame_idx, mac_error_t** err);

// decode：依赖 seek table；重置帧内状态，下次 process/submit 从 frame_idx 出 PCM
bool mac_decoder_seek_to_frame(mac_decoder_t* dec, uint32_t frame_idx, mac_error_t** err);
// 若输入不可回看且未持有整 blob，需要 data_source.seek + 重新定位 ape_blob
```

实现前提：容器 `mac_ape_info_t.seek_table` 已解析（含 `nSeekAdd` 回卷）；predictor
状态按帧重置；帧入口应用 `nSeekRemainder` 跳过。

# 容器公开 API（已实现 + 待补）

见 `cmac.h` `misc_ape_container` / `misc_tag`：

- builder_new / append_frame / set_final_frame_blocks / finalize / take
- parse / get_frame / md5_recompute / info_to_wavefmt / ape_info_free
- tag_builder_new / set_field / wrap_ape_and_free / parse

**待补**：
- `ape_info_t.seek_byte_table64`（绝对偏移已应用回卷）或在 parse 里直接
  返回 int64 数组；现有 `uint32* seek_table` 用 `int64` 替代最稳。
- 公开 helper `ape_info_get_seek_remainder(info, frame_idx)`（对外标 SEMANTIC
  提示，但实现常驻 `mac_decoder_ape_working`）。

MD5 乱序：`header_data ‖ frames(4B 对齐) ‖ term ‖ APE_HEADER ‖ SEEK`（不含 descriptor）。  
Tag：fields + footer（CONTAINS_FOOTER）；`wrap` 接到 finish 后的 blob。

`mac_encoder_finish` → **完整 .ape**（descriptor+header+seek+frames）。  
`mac_misc_wave_*_header_wrap` 仅过渡。

# 高级 API（todo）
`new_from_path` / decode_to_wav / async 等，基于推挽 + seekable source。

# 本轮修改摘要（P0）

1. 容器/tag API 进入 `cmac.h`；`test_ape_container` 仅依赖公开头。
2. encoder finish：设置 `final_frame_blocks`；`take` 后 free builder。
3. `convert.push`：`mp3/flac/wav → .ape`，`.ape → .pcm.wav`。
4. `mac_misc_ape_info_to_wavefmt` / `mac_misc_tag_builder_parse`。

# 实现现状（2026-07-28 复盘 + 2026-07-28 完成 P0 修复）

- ✅ 容器 / 自编码 3990 / 自回放（自文件）、NEED_MORE 不推进。
- ✅ **3rd-party 解码**：`hero--enrique iglesias.ape`、`K歌之王.ape`、
  `不如不见.ape`、`好心分手.ape`、`Die Verbannten...mp3` 等 — 全部通过
  `convert_push / convert_pull / convert_process` 解码，PCM 与
  `ffmpeg -i ... -f s16le` 完全字节级一致。
- ✅ **跨 submit leftover 累积**：`mac_decoder_t.ape_leftover[3]` +
  `ape_leftover_bytes:2` 把前一帧的 `nSkip_next` 字节 (0..3) 保留给下次调用。
- ✅ **`mac_frame_decode_skip` 内部 API** 暴露在 `ape_frame.h`，允许直接
  mmap 整文件的高级用户跳过前置 N 字节后再进 range coder。
- ✅ **finish 原地解码末段**：`mac_decoder_finish_window_size` + `mac_decoder_push_finish`
  原地读取用户 buffer 的尾段（调用方负责已消费前缀清零 + 尾部 memmove），推挽模式由
  `read` 驱动到 EOF，无需用户管理 buffer 布局。
- ❌ 多 bit-depth（24/32-bit 文件）、6+ 声道、多 bit-rate 文件尚未验证。
- ❌ SIMD 路径（`NNFilterSSE4.1`/`AVX2`/`AVX512`）尚未移植。
- ❌ 高级拉 API / 应用 `apply_ape_info`。
- ❌ Tag Builder 写出去的文件没有走真实 APE Tag 解析路径回测。

# 下一步（详见 docs/todo.md）

1. ✅ P0 完成：修正 3rd-party 解码 — `mac_misc_ape_parse` 应用 `Convert32BitSeekTable`
   等价回卷累加（`mac_ape_info_t.seek_table64`），`mac_decoder_ape_working`
   计算 `nSkip = (seek[i] - seek[0]) % 4`，跨 submit leftover 在
   `mac_decoder_t.ape_leftover` 累积，调 `mac_frame_decode_skip` 跳过前缀。
   `finish` 内部 0 补足末帧。
2. P1：编/解码共用 bring-up 单测 — encoder 强制 leftover=1/2/3 路径与 decoder
   对齐；新增 `nSeekRemainder` 单元用 0/1/2/3 字节已知 test 文件；模拟 >4 GiB
   seek rollover（用合成 blob 测试 `Convert32BitSeekTable` 累加）。
3. P2：8/16/24/32-bit + 1/2/N 声道 Support；范围编码器和 predictor 跟随 MAC SDK。
4. P2：seek_to_frame；apply_ape_info；高级拉 API。
5. P3：NN Filter SIMD 移植；性能 PR（与 ffmpeg 拉通对比）。

# 历史问答摘要

- finish 现可写盘完整 ape；tag 用 `tag_builder_wrap_ape_and_free` 后追加。  
- APE 非 RIFF；容器层已落地并可单测。  
- **2026-07-28**：发现 3rd-party 全部解码失败，根因 = 未实现 `nSeekRemainder`
  skip-bytes 路径。
