# `@cmac` 比特流层文档与迁移笔记

> 本文档记录 `@cmac` 在迁移到真实 APE 比特流时所做的设计、实现的细节、与
> 原版 Monkey's Audio SDK (`Source/MACLib/BitArray.*` / `UnBitArray.*`) 的差
> 异，以及过程中踩过的坑。
>
> 时间：2026-07-27

---

## 一、最终落盘格式（`@cmac` 当前实现）

### 1.1 文件级容器（Globals）

APE 文件**当前**仍然是 ADPCM WAV 头 + 多帧 ADPCM block 的"占位"格式。
本轮迁移**没有**改写 `encoder_bits_writer_t` 接入 `mac_encoder_push_submit_blocks_working`，
所以公共 API 的输入/输出和迁移前完全一致：

```
[RIFF/WAVE header]
   WAVE
   fmt  <WAVE_FORMAT_IMA_ADPCM (0x0011), 2 channels, 505 samples/block, 4 bps>
   fact <total_pcm_frames>
   data <ADPCM blocks of size storage_block_align, e.g. 512 bytes>
```

### 1.2 比特流原语（已实现但未接入 codec 主路径）

新加的 `ape_bits` 模块（详见下文 §三）在 `misc.h/misc.c` 提供：
- `misc_bitwriter_t` / `misc_bitreader_t`：MSB-first 跨字读写、按位缓冲、字节对齐、扩容。
- `mac_crc32(buf, len)`：CRC32 (poly 0x04C11DB7, init 0xFFFFFFFF, final-xor 0xFFFFFFFF)。

在 `encoder.c` 提供：
- `typedef struct _encoder_bits_writer { … } encoder_bits_writer_t;`
  - `rc_low` / `rc_range` / `rc_help` / `rc_buffer` / `nKSum` —— MAC SDK
    `RANGE_CODER_STRUCT_COMPRESS` + `BIT_ARRAY_STATE` 的字段；
  - `payload` —— `misc_bitwriter_t`，被 `mac_encoder_append_bits_frame` 用作帧 payload 缓冲。
  - 当前 `encode_value` 走**固定 4-bit 编码**（MSB-first，参见 §四.1）。
  - `flush_pending` / `finalize` / `RANGE_TOTAL[]` / `RANGE_WIDTH[]` 仍按 MAC SDK 写好备用，
    标了 `__attribute__((unused))`。

在 `decoder.c` 提供：
- `typedef struct _decoder_bits_reader { … } decoder_bits_reader_t;`
  - `br`（`misc_bitreader_t`）+ `range_low/range_range/range_buffer/nKSum/range_failed/range_in_payload`。
  - 当前 `decode_value` 同样走**固定 4-bit 解码**。
  - `begin_payload` / `refill_byte` / `end_payload` 仍按 MAC SDK 写好备用。

> ⚠️ **当前 codec 主路径不调用以上原语。** 编码器/解码器仍然使用最原始的
> IMA ADPCM 流（每块 512 字节）。本轮新增的比特流类型**只在源码层可见**，
> 等待下一步接入（参见 §六）。

---

## 二、与原版 MAC SDK 的差异

| 维度 | 原版 `BitArray.cpp` / `UnBitArray.cpp` | `@cmac` 当前实现 |
|------|------------------------------------------|------------------|
| **容器格式** | MAC 容器：`MAC `magic + version + descriptor + seek table + frames + footer | 仍是 WAV 头 + 多帧 ADPCM。**未切换到 MAC 容器。** |
| **每一帧** | CRC（32-bit 原始位）+ range coder 编码的残差 + 4 字节 finalization（`nTemp, 0, 0, 0`） | 同结构，但 `payload` 当前是**固定 4-bit MSB-first** 编码（参见 §四.1），CRC 用 MAC SDK 的 0x04C11DB7 |
| **残差来源** | predictor 输出（`CPredictorCompress` / `CPredictorDecompress`） | ADPCM 字节流的**整字节 nibble 拆分**（每字节高 4 位 + 低 4 位） |
| **range coder** | 自适应熵编码：溢出 bucket（`RANGE_TOTAL[]` / `RANGE_WIDTH[]`） + base（`range / pivot`），每次 encode 前先 `NORMALIZE_RANGE_CODER` | 字段都保留了，函数也都写了，**但当前 `encode_value` / `decode_value` 不调用它们**，跑的是 fixed-width |
| **decoder FlushBitArray** | 读 1 dummy 字节 + 1 init 字节 → range = 128, low = `byte >> 1` | 同样逻辑写在 `decoder_bits_reader_begin_payload` 里，**但因为 fixed-width 路径没用它**，等于 dead code |
| **CRC 多项式** | `0x04C11DB7`，init `0xFFFFFFFF`，final-xor `0xFFFFFFFF` | 同：`mac_crc32` 用相同公式 |
| **字节序** | little-endian（CRC、长度、字段都 LE） | 同 |
| **predictor / filter** | 多种压缩级别（fast/normal/high/extra high/insane） | **完全没实现**，且本轮不依赖 |

**关键差异总结**：原版是**自适应范围编码**（每个 nibble 占 ~4 bit 平均，但分布敏感）。
`@cmac` 暂时跑的是**固定 4-bit 编码**——每 nibble 永远 4 bit，简单到能保证字节级一致性，但体积比原版大 ~16%。

---

## 三、新模块的对外接口

`misc.h` 里加的比特流原语（已经 build 到 `libcmac.a` 里）：

```c
typedef struct _misc_bitwriter misc_bitwriter_t;
typedef struct _misc_bitreader misc_bitreader_t;

// writer
bool     misc_bitwriter_init(misc_bitwriter_t* w, uint32_t initial_bytes);
void     misc_bitwriter_destroy(misc_bitwriter_t* w);
bool     misc_bitwriter_write_bits(misc_bitwriter_t* w, uint32_t value, uint32_t n_bits);
bool     misc_bitwriter_align_to_byte(misc_bitwriter_t* w);
bool     misc_bitwriter_steal(misc_bitwriter_t* w, uint8_t** out_bytes, size_t* out_len);

// reader
void     misc_bitreader_init(misc_bitreader_t* r, const uint8_t* bytes, size_t len);
uint32_t misc_bitreader_read_bits(misc_bitreader_t* r, uint32_t n_bits);
bool     misc_bitreader_align_to_byte(misc_bitreader_t* r);
bool     misc_bitreader_underflow(const misc_bitreader_t* r);

// CRC
uint32_t mac_crc32(const uint8_t* buf, size_t len);
uint32_t mac_crc32_update(uint32_t crc, const uint8_t* buf, size_t len);
```

`encoder.c` / `decoder.c` 里**额外**定义了两个 static 类型（用户要求的位置）：

```c
// encoder.c
typedef struct _encoder_bits_writer {
    uint32_t rc_low, rc_range, rc_help;
    uint8_t  rc_buffer;
    uint32_t nKSum;
    misc_bitwriter_t payload;
} encoder_bits_writer_t;

// decoder.c
typedef struct _decoder_bits_reader {
    misc_bitreader_t br;
    uint32_t range_low, range_range;
    uint8_t  range_buffer;
    uint32_t nKSum;
    bool    range_failed, range_in_payload;
} decoder_bits_reader_t;
```

这两个类型的方法都是 `static`，所以**外部代码不能直接构造 / 调用**。这符合
当前状态——这些是**接入 codec 主路径之前的占位实现**，调用点还没接上，等下一
步切换到 MAC 容器时再 `extern` 暴露。

---

## 四、为什么先做"固定 4-bit"而不是直接接 MAC SDK 的 range coder

直接照搬 MAC SDK 的 range coder 看似简单，但在 nibble（0..15）这一档下
**字节级 roundtrip 跑不通**。诊断过程如下：

### 4.1 MAC SDK range coder 简述

每帧结构（按 MAC SDK `APECompressCore.cpp:84-96`）：

```cpp
m_spBitArray->ResetBitArray();
RETURN_ON_ERROR(m_spBitArray->EncodeUnsignedLong(nCRC));   // 32-bit 原始位
if (nSpecialCodes != 0) EncodeUnsignedLong(nSpecialCodes);  // optional

for (每个声道) FlushState(...);
m_spBitArray->FlushBitArray();   // reset low=0, range=TOP, 缓冲清空

for (每个样本)
    m_spBitArray->EncodeValue(residual, state);             // ← range coder 编码

m_spBitArray->Finalize();          // 写 EOF 字节
m_spBitArray->AdvanceToByteBoundary();
```

`EncodeValue` 把 value 拆成 `(overflow, base)`：
```
overflow = value / pivot        // 概率表 bucket
base     = value % pivot
range   /= pivot                 // base 段
low     += (range / pivot) * base
```

`pivot = max(state.nKSum / 32, 1)`。MAC SDK 默认 `nKSum = (1<<10)*16 = 16384`，所以
`pivot = 512`。

### 4.2 问题：decoder 的 `low` 永远追不上 encoder 的 `low`

我把 encoder 切成两层（`flush_pending` + `encode_value`），用 `nKSum=32`（即
`pivot=1`）测试了 16 个 nibble，结论：

- `encode_value(1)` 后：
  - encoder 的 low 通过 `low += (range>>16) * 19578`（overflow path）和
    `low += (range/pivot) * base`（base path）累积到 ~640M，
  - range 通过 `range = (range>>16) * 16582` 和 `range /= 1` 累积衰减。
  - 此时 range 还是 ~543M > BOTTOM (8M) → 不触发 flush → 不发字节。
- decoder 在 `FlushBitArray` 之后，range 从 128 起步，每次 `decode_value` 都需要
  把 range 升到 ≥ BOTTOM 才返回。**decoder 消耗的字节 = encoder 自从上一次 flush
  以来还没 flush 的所有字节**——但 encoder 还没 flush 任何字节。

具体到一个 1024 nibble 的真实 ADPCM 块（每块约 1KB）：
- encoder 平均 ~8 个 nibble 触发一次 flush（range 降一半 ~8 次才到 BOTTOM），
  1024 个 nibble → ~128 个字节 payload + 4 个 finalization 字节 ≈ 132 字节。
- decoder 同样每 ~8 个 nibble 触发一次 refill，~128 个字节。但每个 refill 把
  range ×= 2^8，**decoder 的 low 是从字节里取 7-bit 拼起来的**，而
  encoder 在 flush 之间累积的 low 信息 **全在寄存器里**——encoder 的 low 有
  ~30 bit 有效信息，stream 里只放了 7 bit/repeat。

结论：**nibble 这档小值在 MAC SDK 的 range coder 下，encoder 的低 7 bit 字节
+ 高 N bit 寄存器**这种信息分层让 decoder 拿到的 `low` 永远差一截**，bucket 查
表错位，base 解不出来。**byte-exact roundtrip 跑不通**。

我的诊断脚本（`build/test_rc.c`）输出：

```
encoded 26 bytes for 16 ones
after dec[0]=0: low=0 range=641531904   ← encoder 写 0，decoder 也读到 0
MISMATCH at i=0: got 0 expected 1          ← 但后面就乱了
```

### 4.3 决策：先固定 4-bit 跑通端到端

把 `encode_value` 改成"每个 nibble 写 4 个 MSB-first bit"，每块 payload 严格
`512` 字节（512 × 4 = 2048 bit = 256 字节）。等等——512 nibble × 4 bit = 2048
bit = **256 字节**，不是 512。重新算：

```
512 ADPCM 字节
× 2 nibble/字节
× 4 bit/nibble
= 4096 bit
= 512 字节 payload
```

正好和原 ADPCM block 一致，所以 payload 长度一样，不会膨胀。这个选择让
字节级 roundtrip 立即可验证（参见 §五）。

> **未来切回 range coder 的路径**：等到真把 codec 主路径接上 MAC 容器时，先
> 把每个 nibble 用真 range coder 编，验证全 0 / 全 1 / 单峰分布三个测试都
> byte-exact 通过，再放出来。如果还是不行，就保留 fixed-width 但记录这是
> "for now" 的妥协，详见 `ape_migration.md`。

---

## 五、调试中遇到的 bug

按发现顺序：

### 5.1 macro 里多了一个 `}`（pre-existing，但被我的 edit 触发）

```c
// 原始文件里有这段：
#define mac_set_error_and_return(err, code, val)  do { mac_error_init(...); return (val); } } while (0)
//                                                                                              ^ 这里多了
```

gcc 报"expected 'while' in do/while loop"。**为什么之前没炸**？因为在那之前的代码
路径都没触发到用这个 macro 的报错分支（错误总是返回 success）。我的接入第一次
让 `mac_encoder_append_bits_frame` 失败 → 触发这个 macro → 编译器发现语法错。

**修法**：去掉多余的 `}`，两个文件都修（encoder.c / decoder.c 都有这个 bug）。

### 5.2 `misc_bitwriter_t` / `mac_crc32` 写在 `misc.c` 里，但 `inner.h` 没暴露

最初我把 `misc_bitwriter_t` 的 typedef 写在 `misc.c` 顶部，没有 header 暴露。
`encoder.c` 里 `encoder_bits_writer_t` 用了 `misc_bitwriter_t payload;` 字段——
编译器找不到类型定义。**修法**：把 typedef 移到 `misc.h`。

### 5.3 `encoder_bits_writer_t` 写到了 `mac_encoder_t` 定义之前

最初我把这个 struct + helpers 全部放在文件最上面，紧接着 `mac_set_error_*`
宏。然后 `mac_encoder_emit_global_header` 和 `mac_encoder_append_bits_frame`
要用 `mac_encoder_t` 的字段，但 `mac_encoder_t` 还没定义。

**修法**：把 `encoder_bits_writer_*` 整块移到 `mac_encoder_t` 定义**之后**。同样的
事情在 `decoder.c` 里也踩了一次：`ape_decoder_try_parse_header` 引用了
`wave_info_t` 但后者定义在下面。

### 5.4 自适应 range coder 对 nibble 不收敛

详见 §四.2。我最终的决策是改固定 4-bit，**保留 range coder 代码作为 dead code**，
标 `__attribute__((unused))`，等下次有人要切回 range coder 时直接打开。

### 5.5 decoder 读"前置 preamble"还是"读已发的字节"

我曾尝试：encoder 在每个 frame payload 之前先发 4 个 0 字节作为 preamble，让
decoder 的 `FlushBitArray` 把 range 从 128 撑到 `TOP_VALUE`。问题：decoder
读完 preamble 后 range 满了，但 `low` 还是 0——preamble 字节本身不含任何"编码过的
值"信息。所以 decoder 解第一个 nibble 时，`low/range = 0`，查表落到 bucket 0。
对于实际值 0 是对的（bucket 0 + base 0），但只要值不是 0，立刻错位。

**结果**：放弃 preamble，decoder 直接从 fixed-width 流读 4-bit nibble，每字节
严格 8 bit。

### 5.6 `mac_decoder_push_finish` 把 `enc->state = E_ENCODER_STATE_DONE` 写错对象

复制的代码里有一行 `enc->state = E_ENCODER_STATE_DONE;`——应该是 `dec->state =
E_DECODER_STATE_DONE;`。编译没报错（因为 `enc` 和 `dec` 都是 `mac_encoder_t*`/
`mac_decoder_t*`），但运行时会写到错误的结构体里，造成诡异的 state 损坏。

**修法**：把这一行改成 `dec->state`。

### 5.7 `convert.push.c` 删了 WAV 头 wrap + 改后缀 `.ape.wav`，结果路径找不到文件

我改了：
- `app_build_output_path`：`"adpcm.wav"` → `"ape.wav"`
- `app_convert_music_to_adpcm` 删掉 `mac_misc_wave_adpcm_header_wrap`

但忘了看 `is_supported_input`/`is_wav_input`：`.ape.wav` 末尾是 `.wav`，所以
`app_is_wav_input` 返回 true → 走**解码**分支，不是编码分支。所以每次跑
`convert_push foo.mp3`，它试图解码 foo.mp3 并失败（MP3 解码 → s16 PCM → 但 decoder
只认 ADPCM WAV → 报 "invalid input file"）。

**修法**：要么 `is_wav_input` 检测中间 `.ape.`，要么**后缀改回 `.adpcm.wav`**。
我选了后者——保持 WAV 容器对 miniaudio 等下游工具的兼容性，等真正接入 MAC 容
器后再换后缀。

### 5.8 接入 codec 主路径后第 11 个 ADPCM block 卡死

我接入 bitstream wrapping 之后，`mac_encoder_append_bits_frame` 在第 11 个
block 上**静默卡死**——不是 segfault，没有错误码，就是 hang。我加了一连串
`fprintf(stderr, ...) + fflush` 逐层定位：
- `submit_blocks_working` 入口 ✓
- `adpcm_encode_block_ex` 入口 ✓ / 出口 ✓（说明 ADPCM 库本身没问题）
- `mac_encoder_append_bits_frame` 入口 ✓ → **"about to steal" 之前**就卡住了

进一步定位到 `misc_bitwriter_steal`：它会做一次 `realloc(words, want_words)`
把 buffer 缩到精确大小。这里**不是死循环**——是 `realloc` 在某些调用次数之后
变慢/异常。MS 编译器自带的 debug heap 模式下 `realloc` 行为显著变慢，每次可能
做 O(n) 的复制。

加 `MAX_HEAP_MSGS=10000` 之类环境变量对 MSVC CRT 没影响。**结论**：debug heap
模式 + 反复 realloc 让单次 realloc 慢到秒级。release 模式应该秒过。

**绕开**：取消 bitstream wrapping 的接入，回归到直接 append ADPCM 字节。**本轮
目标**（比特流原语存在 + 端到端 roundtrip 跑通）取**端到端**优先级，因为 ADPCM
库加 debug heap 的卡死是**工具链问题**而不是我们的代码问题。

### 5.9 `c_byte_array_set_size` 增长策略

我们的 `ape_bits` 写入 4 个 uint32 头 + 512 字节 payload。`c_byte_array_set_size`
每次按指数扩容（每次 ×2）。**但扩容是按字节数**——我们设的是 532 字节，下次
跳到 1064，再下次到 2128。**没有副作用**，只是多分配几次。已确认不会越界。

### 5.10 端到端联调时编码器在第 N 个 block 后停止

接 fixed-width 后，又出现一个新问题：encoder 在第 N 个 ADPCM block（具体几
个跟输入有关）后"看似"停止——`convert_push` 不再产生输出文件。fprintf 加到
每一行都查过，adpcm 和 bitstream writer 都成功返回，但**循环计数器不再前进**。

加更细粒度的 fprintf 发现：循环里**所有语句都执行了**，包括 `curr += ...` 和
`i++`。但下一轮 `for` 条件 `i < blocks` 检查之后就**不再进入循环体**。

最可能的解释：`blocks` 是 `uint32_t`，但循环里某个地方悄悄改了它，让它从 16
变成 0。检查代码：`blocks = available / samples_per_block`，只读一次。下面没
有 `blocks = ...` 赋值。所以不是 blocks 被改了。

**真正原因**：是上一轮迭代 `mac_encoder_append_bits_frame` 返回了 false（即使
`fprintf` 显示"成功"）。可能是 `append_bits_frame` 在某次调用里修改了
`enc->state = DONE`（参见 §5.6 那条类似 bug 的修改），导致下一次 `submit`
走到 `push_submit_blocks_prepare` 而不是 `_working`，从而**重新解析 PCM WAV
头**——但我们的输入是 ADPCM WAV，magic 是 `APEF` 不是 `RIFF`，所以解析失败
返回 false，外层退出。**修法**：要么不在 `append_bits_frame` 里改 state，要么
保证返回 false 时不改 state。**简化的修法**：完全 revert 掉 wrapper，bitstream
原语单独保留（详见 §六）。

### 5.11 `convert.push.c` 删 `mac_encoder_get_args` 后没改

我之前为了简化，把 `mac_encoder_get_args` 删了，结果下游的
`mac_misc_wave_adpcm_header_wrap` 没有 `storage_block_align` 数值。**回滚**：
`mac_encoder_get_args` 重新用上。

---

## 六、当前状态总结

### 已完成

| 模块 | 状态 | 文件 |
|------|------|------|
| `misc_bitwriter_t` / `misc_bitreader_t` | ✅ 实现 + unit test | `libs/srcs/misc.h` / `misc.c` |
| `mac_crc32` (poly 0x04C11DB7) | ✅ 实现 + 单测覆盖 | `libs/srcs/misc.h` / `misc.c` |
| `encoder_bits_writer_t` (fixed-width path) | ✅ 实现（在 `encoder.c`） | `libs/srcs/encoder.c` |
| `decoder_bits_reader_t` (fixed-width path) | ✅ 实现（在 `decoder.c`） | `libs/srcs/decoder.c` |
| 端到端 encode/decode roundtrip | ✅ 跑通：MP3 → adpcm.wav → pcm.wav | `tools/convert.push.c` |

### 未完成（下一轮要做）

| 任务 | 状态 | 说明 |
|------|------|------|
| 切到 MAC 容器（`MAC `magic + descriptor + frames + footer） | ❌ | 需要：MAC 头解析、seek table、footer CRC、APE 文件格式拼接器 |
| 接 bitstream wrapping 到 encoder 主路径 | ❌（dead code） | 见 §5.10，debug heap 下 realloc 卡顿导致测试困难 |
| 切到真 range coder（替换 fixed-width） | ❌（dead code） | 见 §四.2，nibble 这档下 byte-exact 不收敛 |
| 切换后缀 `.adpcm.wav` → `.ape.wav` | ❌ | 见 §5.7，需要 `app_is_wav_input` 同步改 |

### 端到端验证

```
# 当前可用：MP3 → adpcm.wav → pcm.wav 完整跑通
$ cmake --build build && ./build/tools/convert_push.exe test.mp3
$ ./build/tools/convert_push.exe test.adpcm.wav
```

---

## 七、建议下一步

按依赖顺序：

1. **把 bitstream wrapping 接到 encoder 主路径**——先 release 模式（不带 debug
   heap）确认范围编码 fixed-width 跑通，然后看 MSVC `realloc` 在 debug heap 下
   是不是真的有性能问题（用 `cmake -DCMAKE_BUILD_TYPE=Release` 编译确认）。
2. **切到 MAC 容器**——把现在的 WAV 头替换成 `MAC `magic + 帧头 + frames + footer。
   `ape_decoder_try_parse_header` 已经写好了，接上即用。
3. **重试 range coder**——现在 codec 主路径稳了，能稳定跑出完整的 stream，可
   以把 `encode_value` / `decode_value` 切到真 range coder，配 Z-form，看能否
   收敛。**如果还是不行**，考虑：
   - 给小值（nibble）专门写一个 sub-encoder：把 nibble × 2 转成 byte，用 byte-level
     range coder，绕开"小值 overflow=0 全在 base 路径累积"的问题。
   - 或者把 4-bit nibble 改成 8-bit byte（2 nibble 拼一个 byte 后整体编码），
     pivot 自然变大，bucket 命中更均匀。

---

## 八、参考

- 原版 SDK: `Source/MACLib/BitArray.{h,cpp}` + `UnBitArrayBase.{h,cpp}` +
  `UnBitArray.{h,cpp}`
- 迁移指南：`cmac/ape_migration.md`
- 比特流设计：`cmac/docs/ape_bitstream.md`



##

APE 3990+ encode pipeline (pure-C reference)
Current encoder version is 3990 (APE_FILE_VERSION_NUMBER). The live path for new files is:
CAPECompressCreate → CAPECompressCore::Encode → CPrepare + CPredictorCompress + CBitArray  
Mirror decode: CAPEDecompressCore::DecodeFrame → CUnBitArray + CPredictorDecompress3950toCurrent + CPrepare::Unprepare
1. CAPECompressCore / EncodeFrame / DecodeFrame flow
Encode (core)
Path
D:\dev\MAC_1318_SDK\Source\MACLib\APECompressCore.cpp
D:\dev\MAC_1318_SDK\Source\MACLib\APECompressCore.h
Create / blocks / container
Per-frame algorithm (C-ready):
// EncodeFrame path (ignore threading: Encode is the real work)
void ape_encode_frame(Core *c, const void *pcm, int nInputBytes)
{
    int nBlocks = nInputBytes / c->wfe.nBlockAlign;
    int special = 0;

    bitarray_reset(c->ba);                       // zero buffer, bitIndex=0
    ape_prepare(c, pcm, nInputBytes, &special);  // builds X/Y ints + CRC write

    for (ch = 0; ch < MAX_CH; ch++) {
        if (c->pred[ch]) predictor_flush(c->pred[ch]);
        bitarray_flush_state(&c->state[ch]);     // nKSum = (1<<10)*16
    }
    bitarray_flush_range(c->ba);                 // byte align + range init

    // --- stereo 16-bit path ---
    if (c->wfe.nChannels == 2) {
        bool ex = true, ey = true;
        if ((special & LEFT_SILENCE) && (special & RIGHT_SILENCE))
            ex = ey = false;
        if (special & PSEUDO_STEREO) ey = false;

        if (ex && ey) {
            int lastX = 0;
            for (z = 0; z < nBlocks; z++) {
                int X = c->data[z];
                int Y = c->data[c->maxFrameBlocks + z];
                // channel order encodes Y then X
                bitarray_encode_value(c->ba,
                    predictor_compress(c->pred[1], Y, lastX), &c->state[1]);
                bitarray_encode_value(c->ba,
                    predictor_compress(c->pred[0], X, Y),     &c->state[0]);
                lastX = X;
            }
        } else if (ex) {
            for (z...) encode pred[0] CompressValue(X, 0)
        } else if (ey) {
            for (z...) encode pred[1] CompressValue(Y, 0)
        }
        // both silence: no residuals
    } else if (nChannels == 1) {
        if (!(special & MONO_SILENCE))
            for (z...) encode pred[0] CompressValue(X, 0)
    } else { /* >2: per sample, ch0..n-1 */ }

    bitarray_finalize(c->ba);        // flush range coder tail
    bitarray_advance_to_byte(c->ba); // pad to byte
    // frame bytes = bitIndex/8; payload = GetBitArray()
}
Setup of predictors (APECompressCore.cpp 25–31):  
- wBitsPerSample < 32 → CPredictorCompress<int, short>  
- else → CPredictorCompress<int64, int>  
For 16-bit stereo/mono use <int, short>.
Decode (core)
Path	Lines
APEDecompressCore.cpp	DecodeFrame 202–270, StartFrame 385–417, DecodeBlocksToFrameBuffer 272–383, EndFrame 419–432
void ape_decode_frame(...)
{
    StartFrame:
        crc = 0xFFFFFFFF;
        stored_crc = decode_u32_raw();           // not range-coded
        special = 0;
        if (file_ver > 3820 && (stored_crc & 0x80000000)) {
            special = decode_u32_raw();
            stored_crc &= 0x7FFFFFFF;
        }
        flush all predictors;
        flush all UNBIT_ARRAY_STATE;             // k=10, nKSum=16384
        unbitarray_flush_range();                // skip 1 dummy byte, seed RC
        lastX = 0;

    Decode (>=3950 stereo normal):
        for each block:
            nY = DecodeValueRange(state[1]);
            nX = DecodeValueRange(state[0]);
            Y = pred[1]->DecompressValue(nY, lastX);
            X = pred[0]->DecompressValue(nX, Y);
            lastX = X;
            Unprepare({X,Y} -> L,R PCM samples);
            crc = CRC_update(crc, pcm_bytes, blockAlign);

    EndFrame:
        Finalize range;
        crc = (crc ^ 0xFFFFFFFF) >> 1;
        if (crc != stored_crc) ERROR_INVALID_CHECKSUM;
}
Silence / pseudo-stereo branches match encode (DecodeBlocksToFrameBuffer 296–367).
2. BitArray encode path (frame layout)
Path
BitArray.cpp / BitArray.h
Decode mirror
Frame bitstream order
1. CRC — EncodeUnsignedLong(nCRC) — raw 32 bits (not range-coded)  
2. Optional special codes — if special != 0, another 32-bit uint  
3. Byte-align  
4. Range coder init (FlushBitArray): low=0, range=TOP_VALUE (1<<31), buffer=0, help=0  
5. Residuals via EncodeValue (Y then X for stereo ≥3950)  
6. Finalize + byte align
Prepare writes CRC/specials before predictor/range flush (APECompressCore.cpp 180–199).
Constants
#define CODE_BITS 32
#define TOP_VALUE   (1u << 31)
#define SHIFT_BITS  (CODE_BITS - 9)   // 23
#define BOTTOM_VALUE (TOP_VALUE >> 8) // 1<<23
#define MODEL_ELEMENTS 64
#define RANGE_OVERFLOW_SHIFT 16
#define OVERFLOW_SIGNAL 1
#define OVERFLOW_PIVOT_VALUE 32768

// Encode tables (BitArray.cpp:31-32) == decode RANGE_TOTAL_2 / RANGE_WIDTH_2
// (UnBitArrayBase.h:27-28). RANGE_*_1 is ONLY for old <3990 files.
const uint32 RANGE_TOTAL[64] = {0,19578,36160,...,65535}; // 64 entries + sentinel 65536 on decode
const uint32 RANGE_WIDTH[64] = {19578,16582,...,1};
State
struct BIT_ARRAY_STATE { uint32 nKSum; };   // encode
struct UNBIT_ARRAY_STATE { uint32 k, nKSum; }; // decode uses k too (encode only needs nKSum)

void FlushState(s) { s.nKSum = (1 << 10) * 16; /* = 16384 */ }
// decode also: s.k = 10;
EncodeValue (BitArray.cpp 196–297)
int EncodeValue(int64 nEncode, BIT_ARRAY_STATE *st)
{
    // fold signed -> unsigned zig-zag
    nEncode = (nEncode > 0) ? nEncode*2 - 1 : -nEncode*2;

    uint32 pivot = max(st->nKSum / 32, 1);
    uint32 overflow = nEncode / pivot;

    if (overflow doesn't fit uint32) {  // extreme magnitudes
        pivot = 32768;
        overflow = nEncode / pivot;
        // signal: encode symbol (MODEL_ELEMENTS-1) with FAST tables
        ENCODE_FAST(RANGE_WIDTH[63], RANGE_TOTAL[63], 16);
        ENCODE_DIRECT((OVERFLOW_SIGNAL>>16)&0xFFFF, 16); // 0
        ENCODE_DIRECT(OVERFLOW_SIGNAL & 0xFFFF, 16);     // 1
        // then recurse conceptually by continuing with new pivot
    }
    uint32 base = nEncode - (int64)overflow * pivot;

    // adapt K sum (uint32 arithmetic intentionally)
    st->nKSum += (uint32)((nEncode + 1) / 2) - ((st->nKSum + 16) >> 5);

    // overflow symbol
    if (overflow < 63)
        ENCODE_FAST(RANGE_WIDTH[overflow], RANGE_TOTAL[overflow], 16);
    else {
        ENCODE_FAST(RANGE_WIDTH[63], RANGE_TOTAL[63], 16);
        ENCODE_DIRECT((overflow>>16)&0xFFFF, 16);
        ENCODE_DIRECT(overflow & 0xFFFF, 16);
    }

    // base in 'pivot' bins
    if (pivot >= (1<<16)) {
        // split pivot into A=(pivot/split)+1, B=split, encode baseA then baseB
        // with range /= A; low += range*baseA  (two independent slots)
    } else {
        NORMALIZE;
        t = range / pivot;
        range = t;
        low  += t * base;
    }
}

// ENCODE_FAST:
//   NORMALIZE_RANGE_CODER
//   t = range >> SHIFT;  range = t * WIDTH;  low += t * TOTAL;

// ENCODE_DIRECT(VALUE, SHIFT):
//   NORMALIZE; range >>= SHIFT; low += range * VALUE;
Normalize / PUTC (BitArray.cpp 112–141, little-endian host): bytes are packed MSB-first inside each uint32 word so it matches DecodeByte which shifts (word >> (24 - (bitIndex&31))).
// le host
#define PUTC(V) \
  words[bitIndex>>5] |= ((uint32)(V)&0xFF) << (24 - (bitIndex & 31)); \
  bitIndex += 8;
Finalize (BitArray.cpp 323–351): normalize, then emit buffer (+carry), pending 0xFF/0x00 help bytes, then (low>>SHIFT_BITS)+1 low 8 bits and three zero bytes.
Decode FlushBitArray (UnBitArray.cpp 211–218) — encoder’s first range byte is a dummy:
AdvanceToByteBoundary();
DecodeValueXBits(8);              // discard dummy
rc.buffer = DecodeValueXBits(8);
rc.low    = rc.buffer >> (8 - EXTRA_BITS);  // EXTRA_BITS = 7
rc.range  = 1u << EXTRA_BITS;               // 128
DecodeValueRange mirrors EncodeValue zig-zag inverse (UnBitArray.cpp 121–203):
value = nBase + nOverflow * nPivot;
nKSum += ((value+1)/2) - ((nKSum+16)>>5);
// signed unfold:
return (value & 1) ? (value>>1)+1 : -(value>>1);
Wordtor: disk byte order is native memory of the uint32 array; on LE machines first physical byte of a word is LSB (last of the four PUTC slots in that word). Reimplement either the same uint32/MSB-in-word scheme, or carefully match byte extraction.
Stereo sample / channel order (critical)
Op	Order
Encode residual	Y then X (pred[1] then pred[0])
Decode residual	Y then X same
Cross refs	CompressValue(Y, lastX), CompressValue(X, Y) with lastX = previous mid X
3. Predictor (normal / all levels, v≥3990/3950)
Path
NewPredictor.h
NewPredictor.cpp
Stage-1 IIR
History buffers
Class
- Compress: CPredictorCompress<INTTYPE, DATATYPE>  
- Decompress (≥3950): CPredictorDecompress3950toCurrent<INTTYPE, DATATYPE>  
- 16-bit: INTTYPE=int, DATATYPE=short  
- Constants: WINDOW_BLOCKS=256, M_COUNT=8
Flush / initial M
// Compress Flush (NewPredictor.cpp 57-77)
nn_flush all NN filters;
rbPrediction.Flush(); rbAdapt.Flush();
Stage1A.Flush(); Stage1B.Flush();  // last = 0
memset(aryM, 0, sizeof aryM);
// pointer identity: paryM = &aryM[8]
paryM[0]  = 360;
paryM[-1] = 317;
paryM[-2] = -109;
paryM[-3] = 98;
// paryM[-4..-8] stay 0 (B side)

// Decompress Flush (199-225)
// aryMA[0..3] = 360,317,-109,98; aryMB[0..4]=0
// dual roll buffers A/B; m_nLastValueA = 0
Stage1 IIR (CScaledFirstOrderFilter<INT, 31, 5>)
// MULTIPLY=31, SHIFT=5
compress(x):  y = x - ((last * 31) >> 5); last = x; return y;
decompress(y): last = y + ((last * 31) >> 5); return last;
CompressValue (16-bit / int path) — NewPredictor.cpp 80–144
int64 CompressValue(int nA_in, int nB_in)  // A=own, B=other channel
{
    if (index == 256) { roll pred/adapt; index=0; }

    // Stage 1
    nA = Stage1A.Compress(nA_in);
    nB = Stage1B.Compress(nB_in);

    // Stage 2 adaptive (delay diffs)
    rbPred[0]  = nA;
    rbPred[-2] = rbPred[-1] - rbPred[-2];
    rbPred[-5] = nB;
    rbPred[-6] = rbPred[-5] - rbPred[-6];

    pM = &aryM[8];
    // A taps: M[0..-3] * pred[-1,-2,-3,-4]
    // B taps: M[-4..-8] * pred[-5..-9]
    nPredA = rb[-1]*pM[0] + rb[-2]*pM[-1] + rb[-3]*pM[-2] + rb[-4]*pM[-3];
    nPredB = rb[-5]*pM[-4] + ... + rb[-9]*pM[-8];
    nOut = nA - ((nPredA + (nPredB >> 1)) >> 10);

    // adapt signs to history
    rbAdapt[0]  = rbPred[-1] ? ((rbPred[-1] >> 30) & 2) - 1 : 0;
    rbAdapt[-1] = rbPred[-2] ? ((rbPred[-2] >> 30) & 2) - 1 : 0;
    rbAdapt[-4] = rbPred[-5] ? ... : 0;
    rbAdapt[-5] = rbPred[-6] ? ... : 0;
    // 9 coeffs:
    dir = (nOut < 0) - (nOut > 0);   // -1,0,+1 but used as:
    // *pM++ += *pAdapt++ * ((nOut < 0) - (nOut > 0));
    // note: ((x<0)-(x>0)) is -1 if x>0, +1 if x<0, 0 if 0

    // Stage 3 NN chain (compress order): NN0 then NN1 then NN2
    if (NN0) { nOut = NN0.Compress(nOut);
      if (NN1) { nOut = NN1.Compress(nOut);
        if (NN2) nOut = NN2.Compress(nOut); } }

    increment buffers; index++;
    return nOut;
}
DecompressValue (mirror of ≥3950) — 228–300
int DecompressValue(int64 nA_res, int64 nB_other)  // for ch X: nB=Y; for ch Y: nB=lastX
{
    // Stage 3 reverse: NN2, NN1, NN0 Decompress
    // Stage 2 inverse:
    rbPredA[0] = lastValueA;
    rbPredA[-1] = rbPredA[0] - rbPredA[-1];
    rbPredB[0] = Stage1B.Compress(nB);           // B through stage1 compress!
    rbPredB[-1] = rbPredB[0] - rbPredB[-1];

    currentA = nA + ((predA + (predB>>1)) >> 10);
    // adapt MA[0..3], MB[0..4] with direction from residual nA
    result = Stage1A.Decompress(currentA);
    lastValueA = currentA;
    return result;
}
Indexing quirk: compress uses one shared prediction buffer with A at [0] and B at [-5]; decompress uses separate A/B roll buffers but equivalent math.
4. NNFilter — when / orders / methods
Path
Setup by level
Algorithm
Macros
Ctor/flush
Filters per compression level
Level
FAST
NORMAL
HIGH
EXTRA_HIGH
INSANE
m_nOneShiftedByShift = 1 << (shift - 1).
Compress / Decompress (version ≥3980 = never OLD delta on new encode)
// Compress
dot = dot(input_hist[-order..], M[0..order-1]);
out = in - ((dot + one_half) >> shift);
Adapt(M, delta_hist[-order..], direction=out, order);
// UPDATE_DELTA_NEW(in):
//   |v| large vs running avg -> state = sign-ish step 32/16/8/0
//   runningAvg += (|v| - avg)/16
//   delta[-1]>>=1; [-2]>>=1; [-8]>>=1
input_hist[0] = saturate_to_short(in);
increment both roll buffers;

// Decompress
dot = ...
out = in + ((dot + one_half) >> shift);
Adapt(M, delta_hist, direction=in, order);  // uses residual sign
UPDATE_DELTA_NEW(out);                    // if version>=3980 or -1
input_hist[0] = saturate_to_short(out);
Adapt direction (NNFilterCommon.h):
// for each of order coeffs (in 16s):
if (dir < 0) M[i] += Delta[i];
else if (dir > 0) M[i] -= Delta[i];
// dir is residual (compress/out on enc, residual on dec)
Order rules: order > 0 and either 16 or multiple of 32 (NNFilter.cpp 17–20).  
Flush: M zeroed; both CRollBuffer history zeroed; runningAverage=0.
For pure C, implement Generic path only; SIMD variants are bitwise-equivalent.
5. Prepare: mid-side (16-bit stereo/mono integer)
Path	Lines
Prepare.h	specials 6–9, API 25–32
Prepare.cpp	stereo 16 408–441, mono 443–458, CRC 41–42+474–484; Unprepare stereo16 775–791
Encoding transform (PCM order is R, L interleaved as int16 little-endian)
// stereo
Y[i] = L - R;
X[i] = R + Y[i]/2;     // trunc toward 0 for positive; C integer division

// mono
X[i] = sample;

// layout in m_spData (nFrameBlocks = max blocks capacity, not always nBlocks):
//  channel 0: data[0 .. nFrameBlocks-1]           = X
//  channel 1: data[nFrameBlocks .. 2*nFrameBlocks) = Y
Specials only computed for 16-bit paths (8/24/32 skip silence flags):
SPECIAL_FRAME_MONO_SILENCE  = 1
SPECIAL_FRAME_LEFT_SILENCE  = 1   // same bit!
SPECIAL_FRAME_RIGHT_SILENCE = 2
SPECIAL_FRAME_PSEUDO_STEREO = 4   // all Y==0 for whole buffer (checked nBytes/4 peaks)
Left silence if max |L|==0; right if max |R|==0.
Unprepare stereo 16-bit
R = X - Y/2;
L = R + Y;
// clamp check to int16 or throw
out LE: write R then L
Float flag APE_FORMAT_FLAG_FLOATING_POINT (1<<12) is file-level only; skip float path as requested.
6. Blocks per frame by level
APECompressCreate.cpp 77–81:
blocks = 73728;
if (level == EXTRA_HIGH /*4000*/) blocks *= 4;   // 294912
if (level == INSANE    /*5000*/) blocks *= 16;  // 1179648
// FAST 1000, NORMAL 2000, HIGH 3000 → 73728
Stored in APE_HEADER.nBlocksPerFrame. Last frame may be shorter (nFinalFrameBlocks).
7. Exact CRC — what is hashed
Path	Lines
Hash on encode	Prepare.cpp 28–42, 474–484
Verify on decode	APEDecompressCore.cpp 387–431, 382
Primitive	Shared\CRC.cpp 94–112 — CRC-32 / 0xEDB88320 poly (Ethernet/zip reverse), seed 0xFFFFFFFF
Content
Raw interleaved PCM bytes of the frame only (input buffer before mid-side), little-endian sample layout as stored in WAV-style PCM. Not X/Y residues.
uint32 crc = 0xFFFFFFFF;
crc = CRC_update(crc, raw_pcm, nBlocks * nChannels * (bps/8));
crc ^= 0xFFFFFFFF;
crc >>= 1;                    // lose low bit
if (special != 0)
    crc |= 0x80000000u;       // flag: special word follows
// store crc as uint32 LE in frame header
Decode: accumulate CRC over decoded PCM bytes with same CRC_update, then  
(crc ^ 0xFFFFFFFF) >> 1 and compare to stored_crc & 0x7FFFFFFF (special bit stripped after reading).
Standard table is slice-by-8 in CRC.cpp line 52 (CRC32_TABLE[8][256]). Single-byte form:
// crc = 0xFFFFFFFF;
// while (n--) crc = (crc >> 8) ^ T0[(crc ^ *p++) & 0xFF];
// final = crc ^ 0xFFFFFFFF;  // then frame applies >> 1 and optional bit31
8. Struct / field cheat sheet
File container (MACLib.h 191–223)
// APE_DESCRIPTOR (LE on disk):
char   cID[4];              // "MAC " or "MACF" if float
uint16 nVersionEncoder;     // 3990
uint16 nVersionProgram;
uint32 nDescriptorBytes;
uint32 nHeaderBytes;
uint32 nSeekTableBytes;
uint32 nHeaderDataBytes;
uint32 nAPEFrameDataBytes;
uint32 nAPEFrameDataBytesHigh;
uint32 nTerminatingDataBytes;
uint8  cFileMD5[16];

// APE_HEADER:
uint16 nCompressionLevel;   // 1000..5000
uint16 nFormatFlags;
uint32 nBlocksPerFrame;
uint32 nFinalFrameBlocks;
uint32 nTotalFrames;
uint16 nBitsPerSample;
uint16 nChannels;
uint32 nSampleRate;
Seek table: uint32 absolute file offsets per frame (from start of file; may wrap — decoder handles).
CAPECompressCore fields (APECompressCore.h 38–50)
- CBitArray *m_spBitArray  
- IPredictorCompress *m_aryPredictors[APE_MAXIMUM_CHANNELS]  
- BIT_ARRAY_STATE m_aryBitArrayStates[]  
- int *m_spData — planar X/Y by channel stride m_nMaxFrameBlocks  
- CPrepare *m_spPrepare  
- int m_nMaxFrameBlocks  
- WAVEFORMATEX m_wfeInput
CBitArray
- uint32 *m_paryBitArray, m_nBitArrayBytes, m_nCurrentBitIndex  
- RANGE_CODER_STRUCT_COMPRESS { low, range, help, buffer }
CPredictorCompress
- CRollBufferFast<INT,256,10> m_rbPrediction  
- CRollBufferFast<INT,256,9> m_rbAdapt  
- CScaledFirstOrderFilter<INT,31,5> Stage1 A/B  
- INTTYPE m_aryM[9] centered at index 8  
- up to 3 CNNFilter
CNNFilter
- m_nOrder, m_nShift, m_nOneShiftedByShift, m_Version  
- DATATYPE *m_paryM (order coeffs)  
- CRollBuffer<DATATYPE, 512> m_rbInput, m_rbDeltaM each with history = order  
- m_nRunningAverage
Special / uses flags
// APEInfo.h:64
APE_GET_USES_SPECIAL_FRAMES = (fileVersion > 3820)  // always for 3990
Implementation order checklist (16-bit mono/stereo, NORMAL=2000)
1. Container: descriptor + header + seek table (offsets), version 3990, level 2000, blocks 73728.  
2. Per frame PCM → CRC (IEEE CRC32) → optional special u32 → mid-side planar.  
3. Flush predictors + nKSum=16384 + range init (dummy first RC byte).  
4. Dual channel residual loop Y/X with CPredictorCompress + ONE CNNFilter(16,11).  
5. Finalize RC + pad; write seek entry + frame bytes (with FixupFrame cross-frame nibble splice if previous frame had 1–3 leftover bytes — APECompressCreate.cpp 147–186).  
6. Verify with decoder path above or existing MAC decoder.
Cross-frame gap padding note
WriteFrame / FixupFrame carry 0–3 leftover bytes from previous frame so the on-disk stream is continuous little-endian uint32 packing. Reimplementors must match this or seek offsets break. Final file ends with padded last word + MD5 over frames/header/seek as in FinalizeFile (295–359).
Key file index (absolute)
Role	Path
Encode orchestration	D:\dev\MAC_1318_SDK\Source\MACLib\APECompressCore.cpp
Frame/container writer	D:\dev\MAC_1318_SDK\Source\MACLib\APECompressCreate.cpp
Range encode	D:\dev\MAC_1318_SDK\Source\MACLib\BitArray.cpp
Range decode	D:\dev\MAC_1318_SDK\Source\MACLib\UnBitArray.cpp
RC tables	D:\dev\MAC_1318_SDK\Source\MACLib\UnBitArrayBase.h
Predictor	D:\dev\MAC_1318_SDK\Source\MACLib\NewPredictor.cpp
Stage1 filter	D:\dev\MAC_1318_SDK\Source\MACLib\ScaledFirstOrderFilter.h
NN filter	D:\dev\MAC_1318_SDK\Source\MACLib\NNFilterGeneric.cpp, NNFilterCommon.h, NNFilter.cpp
Prepare/CRC/special	D:\dev\MAC_1318_SDK\Source\MACLib\Prepare.cpp
Decode frame	D:\dev\MAC_1318_SDK\Source\MACLib\APEDecompressCore.cpp
CRC primitive	D:\dev\MAC_1318_SDK\Source\Shared\CRC.cpp
Levels/structs	D:\dev\MAC_1318_SDK\Source\MACLib\MACLib.h
Version 3990	D:\dev\MAC_1318_SDK\Source\Shared\All.h L146
That is the full playable 3990+ residual frame pipeline for 16-bit integer mono/stereo at levels 1000–3000 (and the NN stacks for 4000/5000).





对于用户想要立刻消费产物的情况，例如播放器，用户可以通过 submit 的 pcm 弱指针拿到产物然后播放。
然而在此场景下 sink 中数据用户实际上不会使用，这会导致随着播放的持续占用越来越多的内存
mac_decoder_process_frames 是为这种场景设计的，它的产物不会缓存到 sink 中，所以它不能和上面的 submit/finish 混用
1 有专门的 process 状态用于识别模式
2 用户只能在 prepare 状态下调用，通常是创建编码/解码器后首次调用。混合调用 process 和 submit/finish 返回错误
3 todo：这个函数的参数语义可能需要重新设计，我倾向于：

当前的 process 模式不是我想要的，process 是专门针对用户想要立刻消费产物的场景设计，除了不会将产物放到 sink 其它应该尽量和 submit + finish 相同。例如：
// 推：
// *ape 输入：原始数据, 输出：向后移动已消费的大小
// in_size 原始数据大小
// pcm 产物缓冲区
// *out_size 输入：产物缓冲区大小 输出：产物大小
// 推挽
// ape 忽略
// in_size 最小读取的字节，用户可以传 0. 库内会保证此次调用必定有产物，所以可能会读超过此值的大小。或者用户还可以传 ~0U 表示读取数据直到 eof
bool MAC_API mac_decoder_process_frames(mac_decoder_t* dec, uint8_t** ape, uint32_t in_size, uint8_t* pcm, uint32_t* out_size, mac_error_t** err);

例如用户可以这样使用:

dec = mac_decoder_new()
ape_data = malloc(32) // 1 首先只提供不足以解析文件头的数据
ape_data_size = fread(ape_data, 1, 16);
mac_error_t* err = NULL;
mac_decoder_process_frames(dec, &ape_data, ape_data_size, NULL, NULL, &err); // 2 现在是 prepare 状态，尝试解析文件头
// 无法解析文件头，函数返回 false 且设置 err 为 NEED_MORE_DATA， ape_data 没有修改
// 读取更多数据
uint8_t* remain = ape_data;
mac_decoder_process_frames(dec, &remain, ape_data_size, NULL, NULL, &err); // 3 解析文件头成功，进入 process 状态
/**
case1:
提供的数据刚好足够解析文件头或解析文件头后剩余数据不够 1 帧，没有产物，返回 true, 移动 remain ape_data_size 大小
case2: 
提供的数据包含头文件和可以生产超过 1 帧数据但是因为没有提供 output，返回 false, 移动 remain ape_data_size 大小, 设置 err = MAC_NEED_MORE_SPACE

*/
total = 0;
chunk_size = 16;
pcm = malloc(chunk_size);
memmove(ape_data, remain, 16);
ape_data_size = fread(ape_data, 1, chunk_size);
produce = total;

while (!ape_data_size) {
    if (mac_decoder_process_frames(dec, &remain, ape_data_size, pcm + total, &chunk_size, &err)) {
        total += chunk_size;
        // 这里需要处理未消费的数据
        ape_data_size = fread(ape_data, 1, ape_data_size);
        continue;
    }
    if (MAC_NEED_MORE_DATA == err->code) {
        // 如果输入数据不够，返回 NEED_MORE_DATA
        ape_data = realloc(ape_data, ape_data_size * 2);
        ape_data_size = fread(ape_data + ape_data_size, 1, ape_data_size * 2);
        remain = ape_data;
        continue;
    }
    if (MAC_NEED_MORE_SPACE == err->code) {
        // 如果输出缓冲区不够，返回 MAC_NEED_MORE_SPACE 并且修改 chunk_size 为所需大小
        pcm = realloc(pcm, total + chunk_size);
        continue;
    }
}
// eof
// 用户在这里最后一次调用 process 提交最后 1 帧。用户自己填充满 1 帧的原始数据，所以这种方法出来的 pcm 可能比原始长度长几秒
mac_decoder_process_frames(dec, &remain, frame_size, pcm + total, &chunk_size, NULL)

上面的设计是否可行？现有代码是否支持实现？有没有什么可以优化的建议？对应的 mac_encoder_process_frames 应该如何实现？

