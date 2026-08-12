# ape 播放后端精简：cmac 库还需补齐哪些接口

> **更新**：播放面最小集已落地，见 `design-playback-read-frames.md`。  
> 默认后端改为 `miniaudio.ape.playback.c`（`MAC_BUILD_WITH_PLAYER_PLAYBACK`），  
> 使用 `mac_decoder_read_frames_s16/f32` + `seek_to_frame` + `get_prev_frame`。  
> 下文保留为历史分析；§3 缺口中 3.1–3.3 已完成（命名略有差异）。
>
> 承接 `docs/compress-flow.md` 第 263 行的问题：现在 ape 的播放后端
> `fu_custom_decoder_ape_t` 比 opus / vorbis / wavpack 三个后端要复杂
> 一截——成员更多、`init` 流程更长、`seek_to_pcm_frame` 还要自己重新
> 解码并丢弃。原因是 cmac 现在的 API 主要面向"批量解码 / 容器写入"
> 两个用法，没有把"播放"这种最常见的应用场景封装好。
>
> 本文先把后端复杂度的根源列清楚，再把缺的接口一项一项列出来，最后
> 给出"补齐后"的简化后端草图。

## 1. 现状：四个后端的复杂度对比

`tools/player.c` 里的四个解码后端大致结构如下（数据成员 + `init`
+ `read/seek` 关键路径）：

| 后端 | 文件 | 数据成员数 | init 做的事 | seek 做的事 |
|---|---|---|---|---|
| opus  | `miniaudio.opus.c`        | 5  | `op_open_callbacks` / `op_open_file` | `op_pcm_seek`（底层 seek table） |
| vorbis| `miniaudio.vorbis.c`      | 5  | `ov_open_callbacks` / `ov_fopen`    | `ov_pcm_seek_lap` |
| wavpack| `miniaudio.wavpack.c`    | 6  | `WavpackOpenFileInputStreamEx` 等  | `WavpackSeekSample` |
| ape   | `miniaudio.ape.process.c` | **11** | `mac_decoder_new_with_source` + `process_frames` header parse + 自建 s16 sink + 手动 cursor + 手动 PCM 转换 | 回到 0 字节、从头 process 一路丢帧 |

> ape 的 push / push_pull 两个变体稍简单，但代价是 init 时一次性 slurp
> 整个 APE 字节流、然后 `submit_finish` 把全文件 PCM 解出来放在一个
> 巨大的内存里——对一首 30 分钟的 CD 级 APE 来说这个内存占用是
> 几百 MB，跟 `fu_custom_decoder_ape_t` 复杂度换了个地方而已。

ape 的 process 后端多出来的成员（`miniaudio.extra.h:59-75`）：

```c
mac_decoder_t* dec;        // ← opus 没有
mac_wavefmt_t  wfe;        // ← opus 只有 ma_format 一个字段
uint64_t total;            // ← opus 临时调 op_pcm_total()
uint64_t cursor;           // ← opus 没有，靠 op_pcm_tell()
uint8_t*  sink;            // ← opus 没有
uint32_t  sink_cap;        // ← opus 没有
uint32_t  sink_write;      // ← opus 没有
uint32_t  sink_read;       // ← opus 没有
FILE* file;                // ← opus 没有
void* usd;                 // 一样
```

加 init 里的复杂度（`miniaudio.ape.process.c:114-158`）：

1. 写一份 `mac_data_source_t` vtable（read / seek / query 三个回调）
   来桥接 miniaudio 的 `onRead/onSeek/onTell`，opus/vorbis 不用这层。
2. 用 `mac_decoder_process_frames(dec, NULL, 0, NULL, NULL, &err)` 触发
   "只解析头、不生产 PCM"——这是 cmac 头里专门支持的"查询模式"，但
   没有更友好的别名。
3. 自己维护 `sink_read / sink_write` 双指针环形，把
   `process_frames` 的"一次解一个 container block"包装成"连续 PCM 流"。
4. `read_pcm_frames` 里手动处理 `MAC_NEED_MORE_SPACE`（grow sink）、
   `MA_AT_END`（EOF）、`MA_SUCCESS`（继续）三种返回。

seek（`miniaudio.ape.process.c:337-385`）最离谱：它先把 source 倒回
开头、调 `mac_decoder_reset`，然后一遍一遍 `process_frames` 出来扔掉，
直到解到目标帧——APE 容器里明明有 seek table、库内部也有
`mac_decoder_seek_reminder_for` 和 `mac_decoder_frame_span`，但都
是 `static`，外面用不上。

## 2. 对照：opus / vorbis / wavpack 的"原生播放面"

这三个后端之所以简单，是因为底层库各自都暴露了同一套语义相同的
查询接口：

| 能力 | opus | vorbis | wavpack |
|---|---|---|---|
| 打开（文件 / 回调） | `op_open_file` / `op_open_callbacks` | `ov_fopen` / `ov_open_callbacks` | `WavpackOpenFileInputStreamEx` / ...OpenStreamInputEx |
| 输出格式 | `op_channel_count` + 手工 | `ov_info` | `WavpackGetFormat` |
| 总 PCM 帧数 | `op_pcm_total` | `ov_pcm_total` | `WavpackGetNumSamples` |
| 当前 PCM 帧 | `op_pcm_tell` | `ov_pcm_tell_lap` | `WavpackGetSamplePosition` |
| 跳到 PCM 帧 | `op_pcm_seek` | `ov_pcm_seek_lap` | `WavpackSeekSample` |
| 读 PCM | `op_read` / `op_read_float` | `ov_read` | `WavpackUnpackSamples` |
| 重置 | （重建文件对象） | （重建文件对象） | （重建 ctx） |

注意这四个能力 `总帧数 / 当前帧 / 跳到帧 / 读帧` 在三个库都是
**同一个层级**（文件对象方法），而不是要外部维护 sink / cursor。
`miniaudio.opus.c` 直接把这套一一对应到 `ma_data_source_vtable` 五
个回调上即可，整个文件 227 行没有任何"额外"状态。

## 3. cmac 现在暴露的 vs. 缺的

`libs/cmac.h` 现在对外暴露的解码 API（去掉 `new` / `free` / `ref`
`unref` 这种通用样板）：

```c
// 头部信息查询
mac_decoder_get_format(dec, *wfe, *err);   // 输出 PCM 格式
mac_decoder_get_frames(dec, *frames, *err); // 总 PCM 帧数

// 批量 submit / finish（push 或 push-pull）
mac_decoder_submit_frames(dec, **blob, **pcm, *bytes, *err);
mac_decoder_submit_finish(dec, *blob, *bytes, **output, *err);

// process 流式
mac_decoder_process_frames(dec, **ape, in_size, *pcm, *out_size, *err);
mac_decoder_process_finish(dec, **ape, in_size, *pcm, *out_size, *err);

// 复位
mac_decoder_reset(dec);
```

对照 opus 的能力列表，缺的就是下面这几个——也是问题里点名的
"mac_decoder_get_frames / seek_to_frame 之类"：

### 3.1 `mac_decoder_get_cursor_in_pcm_frames`

> 现在没有"当前已解码到第几帧"的查询，只能自己维护 `cursor` 字段
> 并在 `read` 里累加——opus 直接 `op_pcm_tell` 就完事。

需要的语义：
- 进程状态（`E_DECODER_STATE_PROCESS`）下实时返回当前 PCM cursor；
- submit/finish 模式下，cursor 即"已通过 sink 服务出去的字节数"
  （实现时把 sink 的逻辑 cursor 也算进去）；
- 还没解码任何一帧时返回 0。

签名建议：

```c
/**
 * 返回自解码开始以来已经通过库产出（而不是仅停留在 sink 中）的
 * PCM 帧数。对 process 模式实时刷新；对 batch 模式返回
 * 已通过 mac_decoder_submit_finish 提交出去的字节数 / block_align。
 *
 * 仅在调用方拥有有效解码状态（PROCESS / DONE）时返回 true。
 */
bool MAC_API mac_decoder_get_cursor_in_pcm_frames(
    mac_decoder_t* dec, uint64_t* frames, mac_error_t** err);
```

有了它，后端里的 `uint64_t cursor;` 可以删掉。

### 3.2 `mac_decoder_seek_to_pcm_frame`

> APE 容器里本来就有 seek table，库内部也已经实现了
> `mac_decoder_frame_span(info, frame_idx, *off, *len)` 和
> `mac_decoder_seek_reminder_for(info, frame_idx)`（见
> `libs/srcs/decoder.c:230` 与 `:253`），但都是 `static`。
> 现在外部只能重置 + 重新解一遍，非常浪费。

需要的语义：
- 把 decoder 重新定位到第 `frame_index` 个 PCM 帧；
- 用 seek table 找到目标帧的字节偏移、调 `mac_decoder_reset` 清掉
  旧 sink、再用 push/pull 把目标帧之前的所有字节重新灌一遍并丢弃
  （或者更聪明地只灌目标帧 + 之前的 nSkip 余尾）；
- 失败时（seek table 缺失、frame_index 越界、不可 seek 的源）回
  `MAC_ERROR_INVALID_OPERATION` 或 `MAC_ERROR_BAD_PARAMETER`，不
  抛异常；
- 如果源不可 seek（`src->seek == NULL`），同样返回错误。

签名建议：

```c
/**
 * 把解码器重新定位到第 `frame_index` 个 PCM 帧（0-based）。
 *
 * 调用前必须确保源是 seekable 的（push 模式要求源 vtable 提供
 * seek / query；push-pull 模式下用户提供的 mac_data_source_t
 * 也必须带 seek + query）。
 *
 * 行为：
 *  - 抹掉当前的 PCM sink 和 APE window；
 *  - 利用容器的 seek table（如果有）把源跳到目标 frame 的字节偏移；
 *  - 重新灌入直到目标 frame 解完，丢弃过程中产出的所有 PCM；
 *  - `frame_index` >= 总帧数时返回 MAC_ERROR_BAD_PARAMETER；
 *  - 源不带 seek / query 时返回 MAC_ERROR_INVALID_OPERATION。
 *
 * 调用成功后，下一次 mac_decoder_process_frames / _submit_frames
 * 从 `frame_index` 开始产出 PCM。
 */
bool MAC_API mac_decoder_seek_to_pcm_frame(
    mac_decoder_t* dec, uint64_t frame_index, mac_error_t** err);
```

有了它，`fu_ape_seek_to_pcm_frame` 整个
`onSeek → mac_decoder_reset → refill_sink loop` 循环（process.c
第 337–385 行）可以被替换成一行 `mac_decoder_seek_to_pcm_frame(ape->dec, frame, &err)`。

### 3.3 `mac_decoder_read_pcm_frames`（便利读函数）

> process 模式现在的"解一个 container block、把 s16 写到 sink"循环
> （`fu_ape_refill_sink` + `fu_ape_deliver`，process.c 第 216–282 行）
> 是后端复杂度的最大头。这个循环其实是库内部的样板，每次有人想接
> APE 到一个数据源就得重抄一遍。

需要的语义：
- 单次调用内部循环 `process_frames`，把 `frames_count` 个 PCM 帧写到
  `pcm`（interleaved s16）；
- 自动处理 `MAC_NEED_MORE_SPACE`（grow buffer）、`MAC_NEED_MORE_DATA`、
  `MAC_EOF`；
- 在 EOF 时返回已读数 + `MA_AT_END`（与 miniaudio 一致）；
- `frame_index` 跟踪依旧走 `get_cursor_in_pcm_frames` 同款逻辑。

签名建议：

```c
/**
 * 流式读取 PCM 帧到调用方提供的 buffer（interleaved s16）。
 *
 * 内部循环调用 mac_decoder_process_frames 直到：
 *   - 累计产出 frames_count 帧；
 *   - 遇到 EOF（*frames_read 写实际产出数）；
 *   - 遇到不可恢复错误。
 *
 * 自动扩容：内部维护的 buffer 会在 MAC_NEED_MORE_SPACE 时自动
 * realloc，调用方不需要自己处理 sink。
 *
 * 配合 mac_decoder_get_cursor_in_pcm_frames 使用，可以在 read
 * 路径里同时拿到"读到了哪一帧"。
 */
bool MAC_API mac_decoder_read_pcm_frames(
    mac_decoder_t* dec,
    int16_t* pcm, uint64_t frames_count,
    uint64_t* frames_read,
    mac_error_t** err);
```

有了它，`fu_custom_decoder_ape_t` 里的整个 `sink/sink_cap/sink_read/
sink_write` 字段都可以删掉——后端只需要 `dec` 一个状态字段。

### 3.4 `mac_decoder_open_file`

> push-pull 模式现在要用户自己实现 `mac_data_source_t` vtable 三个
> 回调（read / seek / query），后端代码里 `fu_ape_callback__read/
> seek/query` 这段桥接逻辑（process.c 第 32–68 行）也是样板。

需要的语义：
- 单调用打开一个本地文件，内部包好 FILE → `mac_data_source_t` 桥接；
- 返回的 `mac_decoder_t` 走 push-pull 模式，但用户不需要关心 source
  vtable；
- uninit 时自动 `fclose`。

签名建议：

```c
/**
 * 便利构造器：打开一个本地 .ape 文件，按 push-pull 模式解码。
 *
 * 等价于 "fopen + 用一个内部 FILE* 桥接 mac_data_source_t +
 * mac_decoder_new_with_source"，但不需要调用方写 vtable。
 *
 * 文件必须可 seek（seek 用 fseek/tell）。失败时（路径错误、不是
 * 合法 .ape 等）返回 NULL，*err 写明原因。
 */
mac_decoder_t* MAC_API mac_decoder_open_file(
    const char* path, mac_error_t** err);
```

有了它，`fu_ape_callback_*`（read/seek/query 三个 static 桥接）+ 
`fu_ape_file_read/seek/tell`（FILE 适配的 ma 回调）共 ~60 行样板
可以全删。

### 3.5 （可选）单字段 getter：`mac_decoder_get_channel_count` / `mac_decoder_get_sample_rate`

> `wfe.channels` / `wfe.samples_per_sec` 也能用，但每次访问要走
> `mac_decoder_get_format`，代码里到处都是"我先调 get_format 再
> 用 channels 字段"的两次拷贝。

这两个只是为了 API 更好用，可以最后做——上面四项是阻塞精简的关键。

## 4. 补齐后端能瘦多少

把这四项加进 `cmac.h` 之后，`tools/comm/miniaudio.ape.process.c`
可以从 408 行 + `fu_custom_decoder_ape_t` 11 个字段，压到约 150 行 +
4–5 个字段。粗略地：

```c
typedef struct _fu_custom_decoder_ape {
    ma_data_source_base ds;
    ma_read_proc onRead;
    ma_seek_proc onSeek;
    ma_tell_proc onTell;
    ma_format format;
    mac_decoder_t* dec;
    FILE* file;            /* 仅 _file 变体需要 */
    void* usd;
} fu_custom_decoder_ape_t;
```

`init` 路径（伪代码）：

```c
fu_decoder_ape_init(...) {
    ape->dec = mac_decoder_open_file_or_new_with_source(...);  /* §3.4 */
    return MA_SUCCESS;
}
fu_ape_read_pcm_frames(...) {
    return mac_decoder_read_pcm_frames(ape->dec, scratch_s16,
                                       frames_count, frames_read, err);  /* §3.3 */
}
fu_ape_seek_to_pcm_frame(...) {
    return mac_decoder_seek_to_pcm_frame(ape->dec, frame_number, err);  /* §3.2 */
}
fu_ape_get_cursor_in_pcm_frames(...) {
    return mac_decoder_get_cursor_in_pcm_frames(ape->dec, *cursor, err);  /* §3.1 */
}
fu_ape_get_length_in_pcm_frames(...) {
    return mac_decoder_get_frames(ape->dec, *length, err);  /* 已有 */
}
```

后端代码量、对 `mac_decoder_t` 内部状态的依赖全部砍到 opus 同级。
player.c 里的 `def_ma_decoding_backend_vtable_ape` 三个 `#elif`
（push / push_pull / process）也可以收敛到一个，`tools/player.c:166-289`
整段 `extra_decoders_ape` region 可以缩到 30 行。

## 5. 实施顺序建议

1. **`mac_decoder_get_cursor_in_pcm_frames`** — 最容易，process 模式
   已有 sink 跟踪，submit 模式跟踪 byte counter 即可；可用于单元测试
   `cursor` 与 PCM 字节数对齐。
2. **`mac_decoder_seek_to_pcm_frame`** — 复用内部 `frame_span` +
   `seek_reminder_for`，写个 `tools/test_seek.c` 用一个真实的 APE
   文件（hero--enrique iglesias.ape 之类）做 round-trip 测试。
3. **`mac_decoder_read_pcm_frames`** — 在 process 模式上做最自然，
   内部走 `process_frames` loop，挪到 `decoder.c` 里；它会让
   `miniaudio.ape.process.c` 立刻瘦下来。
4. **`mac_decoder_open_file`** — 包装一个 `FILE`-backed
   `mac_data_source_t`，对 `tools/convert.*.c` 也有用（命令行工具
   不必再自己开 FILE）。

这四项都是"播放语义"，对 encode 路径零侵入——`design.md` 里的
P0 / P1 进度（容器 parse / 3rd-party 编码兼容 / WAV+APEF 兼容）
不受影响。

## 6. 结论

后端之所以复杂，不是因为后端代码写得烂，而是 cmac 库把"播放"
这一类用法拆成了零碎的 `process_frames` + sink 管理 + cursor 维护
的组合拳，逼着每个上层封装都自己再实现一遍。补齐
`get_cursor_in_pcm_frames` / `seek_to_pcm_frame` /
`read_pcm_frames` / `open_file` 四个播放语义接口之后，
`fu_custom_decoder_ape_t` 可以收敛到 opus 同等体量，`tools/player.c`
里的 APE 注册段也能从 120+ 行缩到 30 行。