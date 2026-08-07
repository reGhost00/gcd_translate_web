# cmac 编码器 push-pull（source）模式 bug：submit 状态机被覆盖 + ape_builder 泄漏

## ✅ 已修复 / 状态确认（2026-08-03）

`cmac/libs/srcs/encoder.c` 现行代码（`encode_random -type 1..8` 无参数随机 wav
回归）已全部通过：

```
-type 1..8 全部 PCM roundtrip MATCH  (540313 / 485011 frames 44100 Hz 1 ch)
  含 -type 7/8（pull + wav 输入，PREPARE 头解析路径）—— 本文件 Bug 1 的主触发场景
  junk 输入（非音频）→ CONVERT FAILED，无 Memory leak / 无崩溃
```

- **Bug 1（submit 状态机被覆盖）已修复**。`mac_encoder_pull_submit_blocks_prepare`
  的**成功**路径（现行第 576 行）显式 `enc->submit = mac_encoder_pull_submit_blocks_working`，
  且 `mac_encoder_pull_finish`（第 588 行）现在如实返回结果、正确走 drain /
  NEED_MORE / EOF 分支 —— 与解码器 Bug A 同构修复。wav 输入不再出现
  `bad parameter: mac_encoder_push_submit_blocks_working`，也不再空转。
- **Bug 2（`mac_encoder_free` 第 755 行 `ape_builder` 释放被注释）仍潜在存在**，
  但当前所有测试路径不触发：正常路径在 `push_finish` 第 476-477 行取走后已释放
  builder（`misc_ape_builder_free` + 置 NULL）；失败路径（junk 输入）在 PREPARE
  阶段失败、`mac_encoder_ensure_ape_builder` 还没创建 builder，故无泄漏。
  **仅在“已编码≥1 帧但未调 `mac_encoder_finish` 直接 `free`”的异常路径会泄漏**。
  修复方向不变：第 755 行取消注释 `misc_ape_builder_free`。

> 本部分原文（TL;DR / 现象 / 根因 / 复现 / 建议）保留作为旧版行为记录；
> 第 6.3 节的“显式 -type 3/4 + wav 仍复现 Bug 1/2”已过时 —— 实测现已 MATCH。

## TL;DR

`convert_random`（`cmac/tools/convert.random.c`）用 `mac_encoder_new_with_source` 走
push-pull 模式时，encode 会失败/产出截断，并伴随内存泄漏。根因在 `cmac/libs/srcs/encoder.c`：

1. **`mac_encoder_push_submit_blocks_prepare` 无条件把 `enc->submit` 覆盖成
   `mac_encoder_push_submit_blocks_working`（第 382 行）**。pull 模式下这里必须换成
   `mac_encoder_pull_submit_blocks_working`。后果：PREPARE 成功后的每一次
   `mac_encoder_submit_frames` 都会以 **push 语义**解释调用方的参数（pull 模式下
   `*pcm` 是 NULL、`*bytes` 只是随机提示），于是一直 `MAC_NEED_MORE_DATA`
   空转，直到 `*bytes == 0` 时报 `MAC_ERROR_BAD_PARAMETER`（函数名
   `mac_encoder_push_submit_blocks_working`）。
2. **`mac_encoder_free` 不释放 `enc->ape_builder`（第 812 行被注释掉）**。凡是
   开始编码但没走到 `finish` 的 encoder，其 ape_builder 内部缓冲全部泄漏。

---

## 1. 现象

环境：Windows + MSYS2 UCRT64 clang，`cmac/build`，`convert_random.exe`，
`mac_encoder_new_with_source` + 循环 `mac_encoder_submit_frames`。

### 1.1 `-type 3`（pull 分块 submit，`bytes` 随机数）

```
=== [3] test_convert_source_submit_with_cmac  (generated sine wav, 978446 bytes, ...) ===
mac_encoder_push_submit_blocks_prepare
push_submit_blocks_prepare: 32768
prepare: available 32768 read 32768
mac_encoder_push_submit_blocks_prepare
push_submit_blocks_prepare: 65536
prepare: available 65536 read 32768
mac_encoder_push_submit_blocks_prepare
push_submit_blocks_prepare: 98304
prepare: available 98304 read 32768
mac_encoder_push_submit_blocks_prepare
push_submit_blocks_prepare: 131072
prepare: available 131072 read 32768
mac_encoder_push_submit_blocks_prepare
push_submit_blocks_prepare: 163840
  CONVERT FAILED
```

期间驱动侧看到约 1000 次 `[dbg] submit fail: want=NNNNN code=2`（`MAC_NEED_MORE_DATA`），
直到某次 `want=0 code=3`：

```
[dbg] submit fail: want=0 code=3
Error: bad parameter: mac_encoder_push_submit_blocks_working
Memory leak: 12 blocks 67808 bytes
  (含 512x5、65536、72、64、24、16x3 —— ape_builder 及其内部缓冲)
```

### 1.2 `-type 4`（pull 单次 finish）

```
=== [4] test_convert_source_finish_with_cmac  (generated sine wav, 978446 bytes, 489201 frames) ===
  test_convert_source_finish_with_cmac: PCM roundtrip MISMATCH  (decoded 78336 frames vs source 489201 frames)
Memory leak: 8 blocks 2112 bytes (512x4 + 16x4)
```

产物 APE 只有 78336 帧（约等于"最后一个读窗口的尾巴"被单独编成的一小帧），
主体 41 万帧直接丢失；且仍有小量泄漏。

### 1.3 对照：纯 push 模式全部正常

`-type 1/2/5/6/7/8`（`mac_encoder_new` / `mac_encoder_new_with_config` +
`mac_encoder_finish`）全部 `PCM roundtrip MATCH`、无泄漏。只有走
`mac_data_source`（`mac_encoder_new_with_source` / `mac_encoder_new_full`）
的 3/4 失败 —— 问题锁定在 push-pull 路径。

> 注意：**非 wav 输入**（`mac_encoder_new_full` + config，直接 WORKING 状态、
> 不经过 PREPARE 头解析）的 `-type 3/4` 实测可 `MATCH` —— Bug 1 只在
> **wav 输入**（`mac_encoder_new_with_source`，PREPARE 解析 WAV 头）时被触发，
> 因为只有 PREPARE 成功后才会把 `enc->submit` 错误地切成 push 版 working
> （见 2.1）。因此最稳定的复现是 `-type 3/4` + wav 文件/生成的 wav blob。

---

## 2. 根因分析

### 2.1 Bug 1：PREPARE 成功后 submit 状态机被切到 push 版 working

`encoder.c:357` `mac_encoder_push_submit_blocks_prepare` 的收尾：

```c
    *bytes = produced;
    enc->state = E_ENCODER_STATE_WORKING;
    enc->submit = mac_encoder_push_submit_blocks_working;   // ← 第 382 行
    return true;
```

`mac_encoder_pull_submit_blocks_prepare`（第 566 行）**直接复用**
`push_submit_blocks_prepare`（第 579 行），但后者不知道自己在 pull 模式下，
把 `enc->submit` 切成了 **push** 的 working 函数。

之后调用方的 `mac_encoder_submit_frames`（第 910 行）就分发到
`mac_encoder_push_submit_blocks_working`：

```c
    mac_return_error_if_fail(pcm && *bytes, err, MAC_ERROR_BAD_PARAMETER);  // 328 行
    ...
    uint32_t available = *bytes / align;
    uint32_t blocks = available / spb;
    mac_return_error_if_fail(blocks, err, MAC_NEED_MORE_DATA);             // 334 行
```

而 push-pull 调用方按 pull 语义传参（`*pcm` 为 NULL/无意义、`*bytes` 是读提示），
于是：

- `*bytes` < 一帧（spb×align = 147456 字节）时：无限 `MAC_NEED_MORE_DATA` 空转
  （实测约 1000 次），驱动以为还能喂就继续提交；
- 某次随机 `*bytes == 0` 时：第 328 行直接报 `MAC_ERROR_BAD_PARAMETER`，
  `__func__` 正是 `mac_encoder_push_submit_blocks_working` —— 与实测报错完全一致；
- 若 `*bytes` ≥ 一帧则会把 NULL 指针当 PCM 窗口直接解引用（崩溃风险）。

正确行为：第 382 行应按 `enc->pull != NULL` 分支，pull 模式切到
`mac_encoder_pull_submit_blocks_working`（第 522 行那个，内部自行
`pull->src.read` 并维护 `pull->prev` 尾巴）。

### 2.2 Bug 2：`mac_encoder_free` 不释放 ape_builder

`encoder.c:807`：

```c
void MAC_API mac_encoder_free(mac_encoder_t* enc)
{
    if (MAC_UNLIKELY(!enc)) return;
    mac_encoder_pull_free(enc->pull);
    c_byte_array_unref(enc->sink);
    // if (enc->ape_builder) mac_misc_ape_builder_free(enc->ape_builder);  // ← 被注释
    mac_free(enc);
}
```

任何"编过至少一帧但没走 `mac_encoder_finish` 的取走"路径都会把
`ape_builder` 及其内部缓冲（实测 512×5 + 65536 + 72 + 64 + 24 + 16×3）泄漏。
`mac_encoder_reset_cache`（第 947-950 行）里是**有**释放 builder 的，
说明 `free` 里漏掉是笔误。

### 2.3 `-type 4` 产物截断的机理

`mac_encoder_finish` → `mac_encoder_pull_finish`（第 645 行）：

```c
    while (E_ENCODER_STATE_DONE != enc->state) {
        uint8_t* ignored = NULL;
        uint32_t want = 0;
        if (enc->submit(enc, &ignored, NULL, &want, &last_err))
            continue;
        ...
        if (last_err && last_err->code == MAC_NEED_MORE_DATA) { ...; continue; }
        break;   // ← Bug 1 把 submit 切成 push 版后，want=0 必走到这里
    }
```

PREPARE 成功（第 5 个读窗口编出第 1 帧）后，submit 被切成 push 版 working，
`want = 0` 立即 `BAD_PARAMETER` → 循环 break —— 剩下的约 40 万帧根本没读。
随后只把 `pull->prev`（16340 字节尾巴）通过 `push_finish` 编成一个小帧，
所以解码出来只有 78336 帧。泄漏的 512×4 + 16×4 与 Bug 2 相关，具体对象待
进一步定位（`take` 之后仍有 4 组 512/16 未释放）。

---

## 3. 复现

```
cmake --build cmac/build --target convert_random --config Debug
PATH=D:\Scoop\apps\msys2\current\ucrt64\bin;$env:PATH  # ffmpeg DLL
.\cmac\build\tools\convert_random.exe -type 3   # 失败 + 12 块泄漏
.\cmac\build\tools\convert_random.exe -type 4   # MISMATCH + 8 块泄漏
```

---

## 4. 修复建议

`cmac/libs/srcs/encoder.c`：

1. 第 382 行附近改为：

```c
    enc->state = E_ENCODER_STATE_WORKING;
    enc->submit = enc->pull
        ? mac_encoder_pull_submit_blocks_working
        : mac_encoder_push_submit_blocks_working;
```

2. 第 812 行取消注释：

```c
    if (enc->ape_builder) mac_misc_ape_builder_free(enc->ape_builder);
```

修复后再跑 `-type 3/4` 应 `PCM roundtrip MATCH` 且无 `Memory leak`。

---

## 5. 关联

- 调用方：`cmac/tools/convert.random.c` 的 `pull_chunked_driver` /
  `pull_finish_driver`（`-type 3/4`，`mac_encoder_new_with_source`）
- push 模式（`-type 1/2/5-8`）不受影响，全部 MATCH
- `encode.0.c` 是旧版副本（未参与构建），其中 pull prepare 的草稿实现
  （第 599-641 行注释块）已表明"pull 完成 prepare 后应切
  `mac_encoder_pull_submit_blocks_working`"的意图，印证此修复方向

---

## 6. 后续排查记录（工具侧，非 cmac bug）

### 6.1 `3rd Party` FLAC 样本全类型 CONVERT FAILED

2026-08-01 排查 `3rd Party/15 Pictures At An Exhibition - The Great Gate Of Kiev.flac`
在 `-type 1..4` 全部失败。经最小复现程序（`avformat_open_input` + `av_find_best_stream`）
定位为**工具侧**两处问题，均在 `cmac/tools/convert.random.c`：

1. **`av_find_best_stream` 前未调 `avformat_find_stream_info`**：带封面图（mjpeg 附随流）
   的 FLAC，在只有 `avformat_open_input` 的情况下 `av_find_best_stream` 返回垃圾值
   `-1381258232`（而非 `0`），导致解码打开失败。`ffmpeg_dec_open` 已加
   `avformat_find_stream_info` 前置调用修复（与 ffprobe 一致的标准用法）。
2. **解码循环遇非音频包即 break**：读帧循环里 `pkt->stream_index != stream_idx`
   时直接 break，而封面图包（stream 1）常排在前，导致"解码成功但 0 帧"、
   `in->size == 0` → 编码器 finish 时 `ape_builder` 为空 → `MAC_ERROR_NO_DATA`
   （`mac_error_init` 未覆盖该 code，打印为 `Error: unknown: mac_encoder_push_finish`）。
   已改为 `continue` 跳过非音频包。

修复后该 FLAC 全部 4 类型 `PCM roundtrip MATCH`（15002820 帧 44100Hz 2ch）。

### 6.2 `03. Kitaro - Lady of Dreams.flac` 并非坏文件

早期曾按 ffmpeg CLI 报 `invalid sync code` 判定该文件损坏。实际用库 API 走
`convert_random -type 1` 可完整解码并 MATCH（21892416 帧）；CLI 报错来自
ffmpeg 附加的额外探测行为，不影响本工具路径。文件无需排除。

### 6.3 全目录回归

`convert_random.exe "3rd Party"`（随机类型 1–8）：
- 全部音频样本（flac/ape/wav，含 48kHz 与带封面 FLAC）均 `PCM roundtrip MATCH`，无泄漏；
- `TMonkey (Delphi)/` 下的 .pas/.txt/.dfm 等非音频文件正确报 `CONVERT FAILED`；
- 工具侧 blob 泄漏修复（`ffmpeg_dec_close` 释放 `custom_opaque`）无回归；
- 旧记录曾称“显式 `-type 3/4` + wav 输入仍复现本文件的 cmac Bug 1/2（MISMATCH
  78336 帧 / `bad parameter` + 泄漏）”—— **该结论已过时**。2026-08-03 回归：
  `-type 1..8` 全部 `PCM roundtrip MATCH`、无泄漏，Bug 1 已修复；
  Bug 2（被注释的 builder 释放）仅剩编码中途直接 `free` 的潜在路径，
  测试工具不走该路径故不报泄漏（详见顶部“已修复 / 状态确认”）。
