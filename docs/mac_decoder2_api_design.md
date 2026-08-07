# mac_decoder2 API 设计建议

## 1. 先统一术语

当前描述里有两个容易混淆的层次，建议先拆开：

- **WAV 文件字节流**：RIFF/WAVE 容器，包含 `fmt` / `fact` / `data` 等 chunk。
- **ADPCM 数据**：`data` chunk 里的 IMA ADPCM 压缩块，不含 RIFF 头。
- **ADPCM block**：一次最小可独立解码的压缩块，大小通常是 `storage_block_align` 字节。
- **PCM frame**：所有声道在同一采样时刻的一组 sample。  
  例如 16-bit stereo 中，`1 frame = 4 bytes`。
- **PCM blob**：只有 PCM payload，不含 WAV 头。
- **WAV blob**：可直接写入文件的完整 RIFF/WAVE 字节流。

> 建议把“返回整个解码后的 pcm blob，直接 write 到文件就是 wav”改成“返回完整 **WAV blob**”或“返回 **PCM blob**，再额外调用 `wave_write_pcm()` 包装成 WAV”。  
> 否则术语会混淆。

## 2. 核心结论

1. **`submit` 对外应接受任意大小的输入字节**，不要强制用户按 1 frame 或 1 block 切。
2. **`seek` 对外应使用 PCM frame 作为单位**，类型建议用 `uint64_t`。
3. **内部解码粒度仍然是 ADPCM block**，但这应是实现细节，不应该泄漏成主要用户接口。
4. **`done` 最好拆成“结束/重置”和“取结果”两类职责**，避免一个函数同时做太多事。
5. **如果支持从文件中间开始喂数据，decoder 必须先知道格式信息**；否则仅靠中间某段 ADPCM 数据无法完成初始化。

## 3. 当前描述里最值得先改的点

### 3.1 `submit_frames` 这个名字不准

从你描述的行为看，这个接口提交的是**压缩字节**，不是“frame”。

如果输入是 WAV/ADPCM 数据，建议名字改成下面之一：

- `mac_decoder2_submit_bytes`
- `mac_decoder2_feed`
- `mac_decoder2_submit`

如果保留 `submit_frames`，以后会很容易让人误以为它提交的是 PCM frame 数，尤其是存在 `seek(frame)` 时更容易混淆。

### 3.2 `uint8_t** blob + uint64_t* bytes` 同时承担输入和输出，语义太挤

你现在的描述是：

- 调用方传入一段 ADPCM 数据；
- 函数会修改传入的指针，让它指向解码后的数据；
- 这是弱引用。

这样会带来几个问题：

1. **输入和输出复用同一组参数，语义不清楚**。
2. 调用方**不知道到底消费了多少输入字节**。
3. `*blob` 改成输出后，原输入位置就丢了。
4. 一旦支持“任意大小输入”，**部分消费**就会变成必须表达的语义。

建议至少把下面三件事分开：

- 输入：`const uint8_t* data, uint64_t data_bytes`
- 输出：`const uint8_t** pcm, uint64_t* pcm_bytes`
- 消费量：`uint64_t* consumed_bytes`

如果想保持 C 风格且不引入太多参数，最好用一个结果结构体。

## 4. 单位建议

| 操作 | 对外单位 | 内部单位 | 建议原因 |
| --- | --- | --- | --- |
| submit 输入 | **字节**，且允许任意大小 | header bytes + ADPCM blocks | 最贴近文件/网络/IO 读取模型 |
| submit 输出 | **PCM frames** + PCM bytes | PCM frames | `frames` 语义稳定，`bytes` 使用方便 |
| seek | **PCM frame** | block index + block 内丢弃的 frame 数 | 最贴近播放器/时间线语义 |
| 可选 UI 辅助 seek | 毫秒 | frame | 方便上层 UI，核心 API 不必用毫秒 |

### 为什么 `submit` 不建议用 “1 frame” 作为单位

因为输入侧面对的是**压缩数据**，不是 PCM。  
ADPCM 的最小独立解码粒度是 block，不是 frame。让调用方自己按 frame 提交既不自然，也做不到准确对应。

### 为什么 `seek` 不建议直接用 “1 block” 作为单位

因为 block 是**编解码实现细节**，不是用户真正关心的位置单位。  
播放器、时间轴、缓存系统更关心的是：

- 第几个 PCM frame；
- 第几毫秒；
- 或者第几个 sample position。

block 只适合在内部换算，不适合作为主要对外语义。

## 5. `submit` 的推荐行为

### 5.1 建议对外允许任意大小输入

这是最友好的形式，也是最符合实际 IO 的形式。

推荐行为：

1. **header 未解析完成前**：内部缓存，直到足够解析 WAV/ADPCM 格式。
2. **header 已解析后**：内部尽可能按完整 block 解码。
3. **尾部不足一个 block 的残留字节**：内部暂存，等待下一次 `submit`。
4. **输出 PCM**：返回一段弱引用，生命周期只到下一次会修改内部状态的调用为止。

这意味着：

- 调用方可以按任意缓冲区大小喂数据；
- decoder 内部负责 block 对齐；
- 不要求调用方了解 `samples_per_block` 或 `block_align`。

### 5.2 需要明确“弱引用输出”的生命周期

建议文档中明确写成：

- `submit` 返回的 PCM 指针由 decoder 持有；
- **在下一次 `submit` / `seek` / `reset` / `done` / `free` 后立即失效**；
- 如果调用方需要长期保留，必须自行复制。

### 5.3 建议显式返回“消费了多少输入”

因为允许任意大小输入以后，下面这种场景会变成常态：

- 本次只够解析 2 个完整 block；
- 尾巴还剩不到 1 个 block；
- decoder 需要告诉调用方“我消费了多少输入”和“还需要更多数据”。

否则调用方很难写出稳定的循环。

## 6. `seek` 的推荐语义

### 6.1 对外用 PCM frame，类型用 `uint64_t`

建议：

```c
mac_error_code_e mac_decoder2_seek_to_frame(
    mac_decoder2_t* dec,
    uint64_t frame,
    uint64_t* input_offset,
    uint32_t* discard_frames);
```

含义：

- `frame`：用户想跳到的 PCM frame 位置。
- `input_offset`：调用方下一次应从原始输入流的哪个字节位置开始喂。
- `discard_frames`：首个解码 block 里需要丢弃多少个前导 PCM frame。

换算关系通常是：

```text
block_index     = frame / samples_per_block
discard_frames  = frame % samples_per_block
input_offset    = data_offset + block_index * storage_block_align
```

这样做的好处是：

- **用户可以精确 seek 到任意 frame**；
- **底层输入仍然只需要 seek 到 block 边界**；
- block 对齐仍由 decoder 内部处理。

### 6.2 `seek` 在 push 模型里不是真正的“移动文件指针”

因为文件/网络 IO 在调用方手里，所以 decoder 的 `seek` 实际上做的应该是：

1. 清掉当前 block 残留状态；
2. 重置本段解码上下文；
3. 告诉调用方“你接下来应该从哪里喂数据”。

所以从接口语义看，`seek_to_frame()` 比单纯的 `seek(offset)` 更准确。

### 6.3 fresh decoder 不能只靠“中间那段 ADPCM 数据”启动

如果用户一上来就从文件中间开始喂，而 decoder 还不知道这些信息：

- `data_offset`
- `storage_block_align`
- `samples_per_block`
- `channels`
- `sample_rate`
- `bps`

那么它实际上没法正确解码。

因此需要二选一：

1. **先从文件头喂到格式解析完成，再允许随机 seek**；
2. **构造 decoder 时直接传入格式信息**，让它可以从中间直接开始。

如果你要支持播放器场景，第二种通常更实用。

## 7. 建议把“输入是 WAV”与“输入是裸 ADPCM block”分开

从当前核心代码看，既有 `wave_try_parse()`，又有“提交 adpcm 数据”的描述。  
这说明现在“容器层输入”和“编解码层输入”是混在一起的。

建议拆成两种初始化路径：

### 7.1 路径 A：输入是完整 WAV 字节流

适合文件顺序解码：

- `submit` 可以先吃 RIFF/WAVE header；
- 之后持续吃 `data` chunk；
- `seek_to_frame()` 可以基于已解析的头信息工作。

### 7.2 路径 B：输入是裸 IMA ADPCM block

适合播放器、缓存系统、外部已经知道格式的场景：

- `new` 时显式传入 `channels / rate / block_align / samples_per_block / bps`；
- `submit` 直接吃裸 ADPCM 数据；
- 不再依赖 WAV header。

这样比用一个接口同时兼容两种输入更清晰。

## 8. `done` 建议拆职责

当前预期里 `done` 同时做了这些事：

1. 清理 decoder 状态；
2. 可选返回整个结果；
3. 结果可能还是“可直接写文件的 WAV”；
4. 还要兼顾随机 seek / 中间开始喂数据的情况。

职责偏多，建议拆开。

### 8.1 推荐拆法

- `mac_decoder2_finish()`：声明输入结束，检查是否存在半个 block 之类的错误。
- `mac_decoder2_take_pcm()`：拿累计的 PCM blob。
- `mac_decoder2_take_wav()`：拿可直接写文件的 WAV blob。
- `mac_decoder2_reset()`：清状态但不取结果。

这样顺序会更清晰：

1. `submit...`
2. `finish()`
3. `take_pcm()` 或 `take_wav()`
4. `reset()` 或 `free()`

### 8.2 如果暂时不想拆 API

那至少建议让 `done` 明确一个结果类型：

```c
typedef enum _mac_decoder2_result_kind {
    MAC_DECODER2_RESULT_NONE,
    MAC_DECODER2_RESULT_PCM,
    MAC_DECODER2_RESULT_WAV,
} mac_decoder2_result_kind_e;
```

否则“返回的是 PCM 还是 WAV”会一直模糊。

## 9. 随机访问时，“最终整文件输出”要先定义边界

这是最容易被忽略、但实际很重要的一点。

如果用户：

1. 先解码文件前半段；
2. 然后 `seek` 到中间；
3. 再解码另一段；
4. 最后要求 `done()` 返回“整个 wav”；

那么这里至少有三种可能语义：

### 9.1 只返回“当前连续解码段”

最简单，也最适合播放器。  
例如用户 seek 到 30 秒处后，只返回从 30 秒开始连续解码得到的结果。

**这是最推荐的第一版语义。**

### 9.2 按原时间线重建整段，缺失区域补静音

适合某些离线导出场景，但要解决：

- 输出总长度如何确定；
- 缺失区域如何填充；
- 多次覆盖同一区域时如何处理。

实现复杂度明显更高。

### 9.3 如果存在不连续输入，直接报错，不允许导出“整文件”

这个语义也成立，而且比“自动补静音”更安全。

---

建议第一版优先采用 **9.1**：

- `seek` 后开始的是一个新的连续段；
- `done/take_*` 返回的是**当前段**；
- 如果以后要做“稀疏块拼装成整文件”，单独做 builder API，不要混在 streaming decoder 里。

## 10. 建议的 API 草案

下面是一个更稳的接口方向，重点是语义，不是要求完全照抄：

```c
typedef struct _mac_decoder2_config {
    bool input_is_wav_stream;       /* true: submit 输入是 WAV 文件字节流 */
    mac_wavefmt_t storage_format;   /* raw adpcm 模式下需要 */
    uint16_t samples_per_block;     /* raw adpcm 模式下需要 */
    uint16_t storage_block_align;   /* raw adpcm 模式下需要 */
    uint8_t adpcm_bps;              /* raw adpcm 模式下需要 */
    uint64_t total_pcm_frames;      /* 可选 */
    bool retain_all_output;         /* 是否累计全部 PCM 供 take_* 使用 */
} mac_decoder2_config_t;

typedef struct _mac_decoder2_submit_result {
    const uint8_t* pcm;             /* weak ref */
    uint64_t pcm_bytes;
    uint64_t pcm_frames;
    uint64_t consumed_input_bytes;
} mac_decoder2_submit_result_t;

mac_decoder2_t* mac_decoder2_new(
    const mac_decoder2_config_t* cfg,
    mac_error_code_e* err);

mac_error_code_e mac_decoder2_submit_bytes(
    mac_decoder2_t* dec,
    const uint8_t* data,
    uint64_t data_bytes,
    mac_decoder2_submit_result_t* out);

mac_error_code_e mac_decoder2_seek_to_frame(
    mac_decoder2_t* dec,
    uint64_t frame,
    uint64_t* input_offset,
    uint32_t* discard_frames);

mac_error_code_e mac_decoder2_finish(mac_decoder2_t* dec);

uint8_t* mac_decoder2_take_pcm(
    mac_decoder2_t* dec,
    uint64_t* bytes,
    mac_error_code_e* err);

uint8_t* mac_decoder2_take_wav(
    mac_decoder2_t* dec,
    uint64_t* bytes,
    mac_error_code_e* err);

void mac_decoder2_reset(mac_decoder2_t* dec);
void mac_decoder2_unref(mac_decoder2_t* dec);
```

## 11. 如果你想尽量少改现有接口

如果你暂时不想大改，可以先只做下面这些最重要的收敛：

1. **把 `submit_frames` 改名成 `submit_bytes`**。
2. **`seek` 改为 `uint64_t frame` 单位**。
3. **给 `submit` 增加 `consumed_input_bytes` 输出**。
4. **明确 `done` 返回的是 PCM 还是 WAV**。
5. **明确“seek 之后的 done 只导出当前连续段”**。
6. **如果支持 fresh decoder 从中间开始喂，`new` 必须能接收外部格式参数**。

这 6 条先落下去，接口会清晰很多。

## 12. 额外建议

### 12.1 `new(uint32_t cnt)` 这个参数名太弱

如果它不是非常显而易见的公共概念，建议换成 config struct。  
这样未来增加：

- 输入模式；
- 是否累计输出；
- 已知格式信息；
- 大文件策略；

都不会继续堆到函数参数里。

### 12.2 建议统一使用 `uint64_t` 表示位置和长度

至少这些值建议统一 64 位：

- 输入偏移；
- 输入字节数；
- PCM frame 位置；
- 输出字节数。

即使标准 RIFF/WAV 最终仍然受 4 GiB 限制，**接口层** 仍然应该尽量避免 32 位位置值。

### 12.3 如果最终输出是标准 WAV，要明确大文件上限

如果 `take_wav()` 返回的是经典 RIFF/WAV，那么单个 chunk 大小本身有 32 位限制。  
建议至少文档明确：

- 超过上限时显式报错；
- 或未来支持 RF64 / W64。

### 12.4 同一 decoder 实例最好定义为单线程串行使用

如果后面需要异步任务，建议放到外层 orchestrator。  
不要让“同步 submit”和“异步 submit”共用一套含糊的状态语义，否则接口会越来越难解释。

## 13. 推荐的用户使用流程

### 13.1 顺序解码 WAV 文件

1. `mac_decoder2_new(...)`
2. 反复 `mac_decoder2_submit_bytes(...)`
3. 每次取弱引用 PCM 输出，按需消费或复制
4. 输入结束后 `mac_decoder2_finish(...)`
5. 需要导出时调用 `mac_decoder2_take_wav(...)` 或 `mac_decoder2_take_pcm(...)`

### 13.2 从中间开始播放

1. `mac_decoder2_new(...)`
2. 保证 decoder 已知格式信息  
   - 要么先喂过头部  
   - 要么 `new` 时显式提供格式
3. 调用 `mac_decoder2_seek_to_frame(target_frame, &input_offset, &discard_frames)`
4. 调用方把源文件/缓存移动到 `input_offset`
5. 把后续字节按任意块大小喂给 `submit`
6. decoder 首个 block 丢弃 `discard_frames`
7. 后续正常连续解码

## 14. 最终建议的取舍

如果只保留一个最核心的结论，我建议是：

- **submit：任意大小字节输入**
- **seek：PCM frame 单位**
- **内部：block 对齐**
- **done：不要同时承担 reset 和导出全部语义**

这套划分对顺序解码、播放器 seek、以及以后扩展 raw ADPCM / WAV 两种输入模式都更稳。
