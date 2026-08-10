# player APE process 后端卡顿 / 抖动原因与设计对比

本文记录 `cmac/tools/comm/miniaudio.ape.process.c` 在播放器中的卡顿问题、修复点，以及它相比 `opus` 等后端为什么明显更复杂。

## 1. 现象

现象出现在 **APE process 播放后端**：

- 正常连续播放时会出现卡顿、抖动；
- `seek` 之后更明显；
- 听感像 PCM 数据有**空隙**或**重叠**。

其它 APE 后端（`push` / `push_pull`）虽然播放正确，但它们是在初始化阶段就把整首歌全解出来，所以：

- 首次打开文件会卡；
- seek 只是移动已解码 PCM 的游标，不是真正的流式解码。

---

## 2. 根因

### 2.1 真正的问题不在 APE 解码本身，而在 **process 后端把 PCM 写入 `framesOut` 时用了错误的步长**

问题点在 `fu_ape_read_pcm_frames()`：

- `player.c` 里播放器输出格式固定是 `ma_format_f32`：`cmac/tools/player.c:734`
- producer 每次会拉一整秒：`DEF_RING_NODE_FRAMES = DEF_SAMPLE_RATE`，也就是 44100 帧：`cmac/tools/player.c:38`, `cmac/tools/player.c:945`
- APE process 后端内部 `sink` 存的是 **s16 PCM**，所以它用 `bytesPerFrame = channels * 2` 统计缓存帧数：`cmac/tools/comm/miniaudio.ape.process.c:297`

这本身没问题，问题出在旧代码把输出指针也按这个 **s16 步长** 往后挪。

process 后端实际是这样工作的：

1. `fu_ape_refill_sink()` 调 `mac_decoder_process_frames()`，往内部 `sink` 里继续解一块 s16 PCM：`cmac/tools/comm/miniaudio.ape.process.c:216-256`
2. `fu_ape_read_pcm_frames()` 再把 `sink` 中的 s16 数据搬给 miniaudio 的 `framesOut`：`cmac/tools/comm/miniaudio.ape.process.c:284-330`
3. 如果目标输出格式是 `f32`，`fu_ape_deliver()` 会先做 `s16 -> f32` 转换：`cmac/tools/comm/miniaudio.ape.process.c:269-279`

旧代码的问题是：

- `framesOut` 是 **f32 帧缓冲**
- 但第二段、第三段……数据的写入偏移却按 **s16 每帧 2*channels 字节** 计算

修复后改成：

- 用 `ma_offset_pcm_frames_ptr(framesOut, totalRead, ape->format, channels)` 计算输出偏移：`cmac/tools/comm/miniaudio.ape.process.c:306`

这和正常后端的写法一致，例如 opus：

- `op_read_float(..., ma_offset_pcm_frames_ptr(...))`：`cmac/tools/comm/miniaudio.opus.c:164`

---

### 2.2 为什么这个 bug 在播放时必现，而不是偶发

因为 player 一次不是只拉几百帧，而是一次拉 **44100 帧**：

- `player.c:38`
- `player.c:945`

而 APE process 后端的内部 PCM `sink` 初始容量只有 `64 KiB`：

- `APE_REFILL_INIT`：`cmac/tools/comm/miniaudio.ape.process.c:208`

所以一次 `ma_decoder_read_pcm_frames()` 基本总会走多轮：

1. `refill sink`
2. `deliver 一段`
3. `refill sink`
4. `deliver 下一段`
5. ...

只要进入第二轮 `deliver`，旧代码就会把第二段 float PCM 写到**错误的位置**，从而覆盖前面已经写好的数据，听感就会变成：

- 有的样本被重复（重叠）
- 有的样本被跳过（空隙）
- 整体表现为抖动 / 卡顿

---

### 2.3 为什么 seek 之后更严重

`seek` 的实现不是“底层解码器原生跳到目标帧”，而是：

1. `onSeek(..., 0, start)` 把源流回到开头：`cmac/tools/comm/miniaudio.ape.process.c:343`
2. `mac_decoder_reset(ape->dec)` 重置 cmac decoder：`cmac/tools/comm/miniaudio.ape.process.c:345`
3. 之后反复 `fu_ape_refill_sink()`，把从文件头重新解出来的 PCM **丢弃到目标点附近**：`cmac/tools/comm/miniaudio.ape.process.c:337-383`
4. 落到目标帧所在块时，把未消费尾巴留在 `sink` 里：`cmac/tools/comm/miniaudio.ape.process.c:375`

所以 seek 后的第一轮播放，通常会马上经历：

- 一个“块尾残留”
- 再接一个或多个新的 `refill`

这意味着**一次 read 调用里更容易发生多段 deliver**，旧的错误偏移问题会更集中地触发，所以听感更糟。

---

## 3. 修复内容

修复只有一个关键点：

- `fu_ape_read_pcm_frames()` 在把第 `totalRead` 帧之后的数据写到 `framesOut` 时，不再使用内部 s16 `sink` 的 `bytesPerFrame`
- 而是按**目标输出格式**（当前播放器是 `f32`）计算真正的帧偏移

修复后：

- process 后端与 whole-file push 后端在
  1. 从文件头读取 44100 帧
  2. seek 到中间位置再读 44100 帧
  
  的 PCM 内容一致

---

## 4. 和其它后端的对比

### 4.1 opus 后端为什么简单

`fu_custom_decoder_opus_t` 只有这些核心成员：

- `ds`
- `onRead/onSeek/onTell`
- `format`
- `file`
- `usd`

见：`cmac/tools/comm/miniaudio.extra.h:18-25`

原因是 `opusfile` 已经直接提供了播放器真正需要的能力：

1. **直接读 PCM 帧**
   - `fu_opus_read_pcm_frames()` 直接调 `op_read_float` / `op_read`：`cmac/tools/comm/miniaudio.opus.c:142-184`
2. **原生 seek 到 PCM 帧**
   - `op_pcm_seek()`：`cmac/tools/comm/miniaudio.opus.c:188-197`
3. **原生 tell / total**
   - `op_pcm_tell()` / `op_pcm_total()`：`cmac/tools/comm/miniaudio.opus.c:199-220`

所以 backend 只是在“转发 libopusfile 的能力”。

---

### 4.2 APE process 后端为什么复杂

`fu_custom_decoder_ape_t` 当前多了这些核心状态：

- `dec`
- `wfe`
- `total`
- `cursor`
- `sink`
- `sink_cap`
- `sink_write`
- `sink_read`

见：`cmac/tools/comm/miniaudio.extra.h:59-73`

比 opus 多出来的本质上是三类状态：

#### A. 解码器状态

- `mac_decoder_t* dec`
- `mac_wavefmt_t wfe`

原因：cmac 不是像 opusfile 那样直接给“读帧”API，而是先暴露一个更底层的 process 解码器，需要后端自己驱动。

#### B. 播放器级 PCM 缓冲状态

- `sink`
- `sink_cap`
- `sink_write`
- `sink_read`

原因：`mac_decoder_process_frames()` 是**块式**接口，不是“给我 N 帧 PCM”接口。  
它一次可能产出比 miniaudio 当前请求更多的数据，所以 backend 必须自己缓存多出来的 PCM。

#### C. 传输 / seek 状态

- `total`
- `cursor`

原因：cmac 目前没有像 opusfile 那样直接给：

- `read_pcm_frames`
- `seek_to_pcm_frame`
- `tell_pcm_frame`

所以 backend 只能自己维护“已经播到哪里了”。

---

### 4.3 push / push-pull whole-file APE 后端为什么反而简单

APE 的 `push` / `push_pull` whole-file 后端虽然初始化卡顿，但结构反而更简单：

- 初始化阶段就把整首歌解码为一整块 PCM
- 播放时只是在内存里切片

所以它们只需要：

- `pcm`
- `pcm_bytes`
- `channels`
- `sample_rate`
- `total`
- `cursor`

见：

- `fu_custom_decoder_ape_push_t`：`cmac/tools/comm/miniaudio.extra.h:80-92`
- `fu_custom_decoder_ape_pull_t`：`cmac/tools/comm/miniaudio.extra.h:99-112`

process 后端复杂，根本原因不是代码写得“笨”，而是它在补齐库没直接提供的播放器能力。

---

## 5. 如何精简 `fu_custom_decoder_ape_t`

### 5.1 只做结构体层面的精简

如果不动库设计，结构体本身可以先做轻量整理：

1. 把 `sink/sink_cap/sink_write/sink_read` 合成一个子结构，例如：

```c
typedef struct {
    uint8_t* data;
    uint32_t cap;
    uint32_t read;
    uint32_t write;
} fu_pcm_cache_t;
```

2. 把 `onRead/onSeek/onTell/file/usd` 也包成一个 `source` 子结构
3. 把 `wfe/total/cursor` 包成一个 `stream_info + transport` 子结构

这样**成员数量不会真正减少**，但含义会清楚很多。

---

### 5.2 真正减少成员，必须补库级 API

如果要像 opus 那样明显精简，核心不是改 player，而是补 cmac 的高层接口。

最值得补的是：

#### 1. `mac_decoder_read_pcm_frames()`

形态类似：

```c
bool mac_decoder_read_pcm_frames(mac_decoder_t* dec,
    void* out, uint64_t want_frames, uint64_t* got_frames, mac_error_t** err);
```

这样：

- backend 不再需要 `sink/sink_cap/sink_read/sink_write`
- “process 块输出”剩余的 PCM 由库内部自己缓存

#### 2. `mac_decoder_seek_to_pcm_frame()`

当前 process seek 是“回到文件头重新解到目标点”：`cmac/tools/comm/miniaudio.ape.process.c:337-383`

如果库能基于：

- seek table
- `src.seek`
- 当前 frame index / leftover 状态

直接做真正的帧 seek，那么 backend 就不需要自己实现“rewind + decode-and-discard”。

这不只会精简成员，也会大幅改善 seek 的卡顿。

#### 3. `mac_decoder_tell_pcm_frame()`

当前 `cursor` 只能由 backend 自己维护。

如果库直接提供 tell：

- backend 就不必再额外维护 `cursor`
- 也更不容易和内部状态失配

#### 4. 更稳定的 metadata 生命周期

当前 backend 要缓存 `wfe` / `total`，是因为 reset / seek 后它还得立即回答：

- data format
- total length

如果库能保证这些 metadata 在同一流生命周期里稳定可查，backend 对 `wfe` / `total` 的缓存需求也会降低。

---

## 6. 对库设计的判断

### 6.1 当前库设计并不是“错”，但它更像 **codec API**，不是 **playback API**

`mac_decoder_process_frames()` 当前更像：

- “给我一点输入，我尽量吐出一个或多个完整解码块”

而播放器真正想要的是：

- “给我精确 N 帧 PCM”
- “跳到第 M 帧”
- “告诉我现在在哪一帧”

这两层抽象不一样。

因此，当前 APE process 后端复杂，不是单纯代码问题，而是 **播放器适配层在代替库做高层流控**。

---

### 6.2 当前库设计的不足，主要是这三点

1. **缺少 frame-oriented read API**
   - 后端不得不自己维护 PCM spill buffer

2. **缺少原生 seek/tell**
   - 后端不得不 rewind + re-decode

3. **输出类型固定偏底层**
   - process 输出天然是 s16 PCM，播放器若想用 f32，还要自己再转一层

---

## 7. 建议

### 短期

1. 保留当前修复
2. 保留 `fu_custom_decoder_ape_t` 现有逻辑
3. 仅做结构体分组整理（cache/source/state）

### 中期

在 cmac 库里新增：

1. `mac_decoder_read_pcm_frames`
2. `mac_decoder_seek_to_pcm_frame`
3. `mac_decoder_tell_pcm_frame`

### 长期

如果播放器是重要场景，可以单独提供一层：

- `mac_stream_decoder_t`

它直接面向：

- 读 PCM 帧
- seek/tell/length
- 可选 f32 输出

那时 APE / opus / vorbis / wavpack 这些后端的复杂度会真正接近。

---

## 8. 总结

这次卡顿的直接原因很具体：

- **APE process 后端把多段 PCM 写入 `framesOut` 时，用了 s16 的帧步长去推进 f32 目标缓冲区**

修复后这个后端在连续读取和 seek 后读取上都能和 whole-file push 后端对齐。

但从更高层看，`fu_custom_decoder_ape_t` 之所以比 opus 后端复杂很多，不是偶然：

- opusfile 已经直接提供了播放器想要的 API
- cmac 目前提供的是更底层的 codec/process API

所以 backend 只好自己补：

- PCM staging
- cursor bookkeeping
- seek replay

**结论：当前库设计能用，但对播放器来说抽象层级偏低，确实还有继续补高层 API 的空间。**
