# cmac 后续工作与架构

> 2026-07-28 完成 P0 修复：**3rd-party APE 全部可解码** + finish 内部 0 补足。
> 自此 `convert_push/pull/process` 三个工具与 ffmpeg 输出字节级一致。

## P0 修复（已合并）

上一轮诊断的根因 + 本轮的修法：

| 项 | 修复前 | 修复后 |
|----|--------|--------|
| `mac_misc_ape_parse` | 32-bit raw seek，不带回卷 | `int64_t seek_table64`（MAC `Convert32BitSeekTable` 累加 0x100000000）|
| 帧入口 nSkip | 完全没算 | `mac_decoder_seek_reminder_for(info, i) = (seek[i]-seek[0])%4` |
| 跨 submit leftover | 没保留 | `mac_decoder_t.ape_leftover[3]` + `ape_leftover_bytes:2` |
| `mac_frame_decode` | 假定 frame 4B 对齐 | 新 `mac_frame_decode_skip(data, len, n_skip_bytes, ...)` 跳过前置 N 字节；旧 API 等价于 n_skip_bytes=0 |
| `mac_decoder_finish(blob=tail, *bytes=remain)` | 透传 `mac_decoder_ape_working` 必 NEED_MORE | 内部 `mac_decoder_pad_tail` 用 `seek[-1]` 倒推末帧大小，0 补足至完整末帧 |
| readme 描述 | "请确保 ape 有足够的空间" | "**库内部自动** 0 补足" |

**实测**（`hero--enrique iglesias.ape` 等 4 个 3rd-party .ape）：

- `convert_push / pull / process` 全部 OK
- 解码 PCM = `ffmpeg -i ... -f s16le`（逐字节比较 46,626,048 字节 = 0 差异）
- 自编码回环 `test_ape_e2e` 仍 PASS（4B padding 路径未动）

## 进度

| 项 | 状态 |
|----|------|
| A 容器层 | **完成** |
| 独立帧编解码 | **完成**（含 `mac_frame_decode_skip`） |
| 流式 prepare/working **无 ape_acc** | **完成** |
| 跨 submit leftover 累积 | **完成** |
| `mac_*_process_frames` | **完成**（window 语义，不缓存输入） |
| `test_ape_e2e` 多帧（5s） | **PASS** |
| ffmpeg 解多帧 `e2e_out.ape` | **PASS** duration 正确、无 Error decoding frame |
| convert.pull / push / process chunked | **对齐** NEED_MORE 不推进 curr |
| 3rd-party APE 解码 | **✅ 完成** — `hero / K歌之王 / 不如不见 / 好心分手` byte-perfect |
| 自编码文件回环 | **完成**（4B padding 后的 path） |

## Decoder（关键）

- **不持有**原始 APE 字节；仅持有 parse 后的 `ape_info.seek_table64`
- `ape_file_pos`：用户窗口基址对应的文件绝对偏移
- `ape_leftover[3]` + `ape_leftover_bytes`：跨 submit 累积上一帧末 `nSkip_next` 字节
- prepare：`mac_misc_ape_parse` 于用户指针；`NEED_MORE` **不改** curr/bytes
- working：从窗口内按 seek 切完整帧解码；首帧 nSkip 用 leftover 补；无完整帧 → `NEED_MORE` 不改指针
- finish(blob)：内部 `mac_decoder_pad_tail` 0 补足至末帧完整 frame 大小
- finish(NULL)：查 sink 尺寸、保留 format；finish(&out)：steal + `clear_session`

## Encoder Fixup

- 每帧 coded body **pad 到 4 字节**，跨帧 leftover 恒 0，避免 seek/Fixup 错位
- `mac_frame_stream_pack` 仍保留 MAC 式 bswap Fixup（兼容 leftover≠0 路径）
- finish 仍 append 4-byte final word
- **遗留**：encoder 路径已自洽，但还需单测：encoder 强制 leftover=1/2/3 → decode 对齐
  （虽自路径恒 0，但 `mac_frame_stream_pack` 仍保留了 nonempty leftover 的兼容分支）。

## 限制

- 仅 16-bit mono/stereo；自编码 3990 路径
- 第三方 APE 现在可解（level 2000，多帧大小不整除 4、final_frame_blocks < blocks_per_frame）
- 无 SIMD

## 验证

```text
# 既有 — 全部 PASS
cmac/build/tools/test_ape_e2e.exe
cmac/build/tools/test_ape_container.exe
ffmpeg -i cmac/build/e2e_out.ape -f null -
convert_pull.exe cmac/build/e2e_out.ape
convert_push.exe cmac/build/e2e_out.ape
convert_process.exe cmac/build/e2e_out.ape

# 3rd-party 解码 — 全部 PASS，PCM 字节级 = ffmpeg
convert_push.exe "3rd Party/hero--enrique iglesias.ape"   # 46,626,048 B PCM
convert_push.exe "3rd Party/K歌之王.ape"                  # 39,661,812 B PCM
convert_push.exe "3rd Party/不如不见.ape"                  # 44,104,760 B PCM
convert_push.exe "3rd Party/好心分手.ape"                  # 31,916,640 B PCM

# 编码 round-trip（无损路径：flac/wav/mp3 → ape → wav）
convert_push.exe "3rd Party/12 Lilliburlero.flac"
convert_push.exe "3rd Party/12 Lilliburlero.ape"   # decode 与 ffmpeg -i 自己的 .ape 输出字节级一致
```

## 下一步建议

1. **P1**（自动化）：把 `nSeekRemainder` 单测和 encoder leftover=1/2/3 单测补到 `test_ape_*` 系列；
   新增 >4 GiB seek rollover 的合成 blob 测试（`Convert32BitSeekTable` 累加 0x100000000）。
2. **P1**（API）：把 `mac_decoder_apply_ape_info(dec, info)` 做出来，UI 已知 APE 时跳过二次 parse。
3. **P1**（协议）：追加 `seek_to_frame`。
4. **P2**：24/32-bit、多通道、SIMD NN Filter 移植、3rd-party 普通级（1000/3000）的实际兼容测试。
5. **P3**：性能 PR（与 ffmpeg 拉通测一遍端到端 throughput）。

## 播放器：miniaudio.ape.c 后端（结论：可行）

结论：完全照 `tools/comm/miniaudio.opus.c`（`fu_custom_decoder_opus`）的模式实现即可，
cmac 侧只缺 2 个 API（见下），补齐后后端 + player.c 接线就能播放 / 拖动 / 自动连播。

- `ma_decoding_backend_vtable` 只需 {onInit, onInitFile, onUninit}；onInit 把 miniaudio
  的 onRead/onSeek/onTell 包成 `mac_data_source_t{read, seek, close}`（cmac.h:344 已预留 seek
  成员，目前 pull 路径从不调用它）走 `mac_decoder_new_with_source`（pull 模式）
- 返回的 `ma_data_source` 自己实现 onGetFormat / onReadPcmFrames / onSeek / onGetCursor /
  onGetLength（ma_data_source vtable 见 miniaudio.h:5843-5846）
- onGetFormat 报 s16 + 真实 rate/channels（cmac 原生 s16 输出）；播放器设备是 f32/2ch/44100，
  格式/声道/采样率转换与重采样交给 miniaudio（与 opus 后端同法）
- 拖动走 `ma_decoder_seek_to_pcm_frame`（player.c:757/766）；时长打开时查询（player.c:286）

### 缺的 API（按阻塞顺序）

1. **P1 `mac_decoder_seek_to_frame(dec, frame, err)`** —— 即"下一步建议"第 3 条的展开：
   - `frame_idx = clamp(frame / blocks_per_frame, 0, total_frames-1)`（末帧按 final_frame_blocks）
   - 目标偏移 = `ape_info.seek_table64[frame_idx]`
   - pull：先 `src.seek(off, MAC_FILE_SEEK_SET, usd)`（需在 pull 路径接上 seek 回调），再复位
     `pull->prev=0`、`ape_file_pos=off`、`ape_frame_idx`，清 `ape_leftover` 与帧计数
   - push：输入不可重定位 → 只重置位置标签，调用方需自行从该偏移重新喂数据
   - 态要求：≥ PROCESS（prepare 已完成、seek 表在手）
   - 正确性关键：每帧 nSkip 现算（`mac_decoder_seek_reminder_for`），窗口从 seek64[idx] 起喂即可，
     不依赖前一帧，leftover 必须清零
2. **P1 `mac_decoder_get_frames` 放宽到 PROCESS 态**：现在 DONE-only（decoder.c:1006-1014，
   与 encoder finish 查询对称），但 `wave.total_pcm_frames` 在 prepare 时已算出；
   播放器在打开时就要时长（总时长显示 + 自动连播判断），DONE 门槛会阻塞。
3. **P2 player.c 接线**：exts[]（player.c:358）与对话框 filter[]（:497）加 `".ape"`；
   customBackendVTable[]（:245-267）加 ape vtable 与扩展名分支。

### 验证

- 顺序播放 hero / 12 Lilliburlero 等 .ape：PCM 与 convert_* 输出一致
- seek 对拍：随机 frame 跳转后解码输出 == 顺序解码同偏移（或与 ffmpeg 同帧对拍）
- 快进/快退 5s（DEF_SEEK_STEP）、拖动条、自动下一首、暂停恢复


现在 finish 内部的逻辑似乎和设计不符。按照设计 @cmac\readme.md
用户在调用 finish 时可以提供额外的原始数据，finish 内部会读满 1 帧，所以应该有类似 celi 之类向上取整的计算，类似 decoder.0.c 里 mac_decoder_push_finish
以解码为例，在 convert.pull.c L500 附近，这里应该有一个将 remain 的数据复制到一个已经填 0 的足够大的空间，然后 finish 是提交的是这个后面有填 0 空间的缓冲区
但是实际上没有。为什么会这样？现在的 finish 逻辑是什么？还是说 ape 不需要像 wav 那样必须凑满 1 帧才能压缩？

请写一个文档回答下面问题：
1 mac_wavefmt_t::avg_bytes_per_sec 这个成员是什么东西？ samples_per_block 又有什么用？正常情况下描述 pcm 应该只需要 sample_rate/channels/bits_per_sample 就够了，这个结构体里的其它成员是否有必要？它们都在什么地方使用？能不能精简？
2 misc_encoder_try_parse_header 这个函数用来尝试解析 wav 文件头， wav 的文件头应该是 44 bytes 的而且每个字段的大小和位置都有规范，但是这个函数似乎已 12 bytes 为起始检查，为什么会这样设计？能不能直接看 bytes 是否大于 44 然后将传入的数据强制类型转换为 
typedef struct _misc_wave_header {
    char     riff_id[4];
    uint32_t riff_size;
    char     wave_id[4];
    char     fmt_id[4];
    uint32_t fmt_size;
    uint16_t audio_fmt;
    uint16_t num_channels;
    uint32_t sample_rate;
    uint32_t byte_rate;
    uint16_t block_align;
    uint16_t bits_per_sample;
    char     data_id[4];
    uint32_t data_size;
} misc_wave_header_t;

3 库暴露了容器相关的操作 mac_misc_ape_builder** 问题是这些方法是否有必要暴露？
4 mac_encoder_pull_finish 和 mac_encoder_push_finish 之间看上去好像差异很大，具体有哪些差异？这种差异是合理的吗？
在 prepare / working 阶段，推挽的逻辑都是调用户提供的 read 函数，缓存然后调 push 的对应函数。finish 能不能也这样？

## Encoder process APE 封装

- APEF 仅作为 `mac_encoder_process_frames` 的库内临时表达，不能当作标准 APE 暴露或使用。
- `mac_encoder_process_finish` 接收此前所有 process 调用产物的完整、有序拼接，并使用 APE builder 生成标准 APE。
- 只有最后一帧允许少于 `samples_per_block`；中间短帧、截断数据和配置不匹配必须报错。
- `encode.random.c` 的 process 测试最终统一通过标准 APE 验证，不再包含 decoder process 回环测试。
- 后续补充截断 APEF、重复 finish、短帧、MD5 和输出 PCM 一致性测试。

## Encoder process / submit 验证（已修 bug）

- `encode.random.c` 类型 1-9 全部通过（`-type 1..9 <wav>`，PCM roundtrip MATCH）。
- 修复 `push_chunked_driver` 卡死：原先 `avail < CHUNK_FIXED` 限制累积，而 working 按整帧
  （`spb*align`=294912 B）判定 `MAC_NEED_MORE_DATA`，`CHUNK_FIXED`=262144B 永远差一截 → 死循环。
  现在只要 `pos < size` 就继续累积，NEED_MORE 时不再原地打转。
- 修复 `mac_encoder_push_process_frames_prepare`：此前把 `*bytes` 写成剩余 PCM 字节数而不是
  20 字节 APEF 头长度，导致 driver 把垃圾数据接到头后面，`process_finish` 报 INVALID_INPUT_FILE。
- 修复 `mac_encoder_pull_process_frames_*`：working 每轮都重复写 APEF 头；现改为 prepare 只写一次头，
  working 只写帧。
- 已知限制（非回归）：`wav_parse` 只接受 PCM16 WAV；`3rd Party/Croatian_Rhapsody_马克西姆.wav`
  （IMA ADPCM, fmt=17）和 v3.97 旧格式 .ape（Eagles / Carpenters）按设计被拒绝。



1–2 已写：`cmac/docs/convert-config-and-range.md`
   - Q1：cfg 拆成「等级」和「PCM 完备」两档；PCM 未决停 PREPARE，完备才 WORKING。
   - Q2：按 range 切 + 推挽 process 方向对，现码不能直接做；上游是每帧一个 worker 不是切段。

