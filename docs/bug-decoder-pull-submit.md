# cmac 解码器 push-pull（source）模式 bug：submit 状态机被覆盖 + finish 吞错 + pull 不解析容器

## ✅ 已修复（2026-08-03）

`cmac/libs/srcs/decoder.c` 已按第 4 节修复方向落实，本文件 4 个问题全部解决
（含 `mac_decoder_reset_all` 一并修正 pull 分支）。实测回归（`e2e_out.ape`
745336B、`mf_test.pull.ape` 60772B / 166272 帧）：

```
-type 1..8 全部 PCM MATCH  (cmac 220500 frames 44100 Hz 2 ch vs ffmpeg 220500 frames)
  decode_random.exe -type 3  mf_test.pull.ape → PCM MATCH  (166272 frames 48000 Hz 2 ch)
  8/8 类型全 MATCH，无 Memory leak、无崩溃
```

具体修复落点（现行行号为修复后）：

1. `mac_decoder_push_submit_blocks_prepare` 第 731-732 行改为按 `dec->pull`
   分支切 working：
   ```c
   dec->state = E_DECODER_STATE_WORKING;
   if (!dec->pull)
       dec->submit = mac_decoder_push_submit_blocks_working;
   ```
   pull wrapper 成功路径（第 1035 行）仍显式
   `dec->submit = mac_decoder_pull_submit_blocks_working`，双保险。
2. `mac_decoder_finish` 的 pull 分支如实返回 `mac_decoder_pull_finish` 结果
   （不再恒 true）；`mac_decoder_pull_finish` 自己处理查询 / 取走 / EOF /
   错误路径并正确 propagate，`mac_error_t` 不再泄漏。
3. `mac_decoder_pull_submit_blocks_working` 开头补
   `if (!dec->ape_parsed) mac_decoder_ensure_ape_parsed(...)`，使
   `mac_decoder_new_full(src, fmt)` 的 pull 解码与 push 行为一致（修复 Bug C）。
4. `mac_decoder_pull_submit_blocks_prepare` 的 `read == 0` 路径报
   `MAC_ERROR_OPERATION_FAILED`，drain 里按 `MAC_EOF` / 尾 junk 正常结束，
   不再静默失败或空转（修复 Bug D）。
5. pull 收尾不再直接 `MAC_OPERATION_FAILED`，EOF 视为成功结束。

> 本部分原文（TL;DR / 现象 / 根因 / 复现）保留作为旧版行为记录。

## TL;DR

`decode_random`（`cmac/tools/decode.random.c`）用 `mac_decoder_new_with_source` /
`mac_decoder_new_full` 走 push-pull 模式解码合法 APE 文件时，4 条路径（`-type 3/4/7/8`）
全部失败，且失败方式各不相同（报错 / 崩溃 / 静默 0 帧 + 泄漏）。根因在
`cmac/libs/srcs/decoder.c`，共 3 个问题 + 1 个潜在问题：

1. **`mac_decoder_push_submit_blocks_prepare`（第 713 行）无条件把 `dec->submit`
   覆盖成 `mac_decoder_push_submit_blocks_working`**。pull 模式的 wrapper
   `mac_decoder_pull_submit_blocks_prepare`（第 881-900 行）只在**成功**路径上把
   `dec->submit` 换回 `mac_decoder_pull_submit_blocks_working`（第 895 行）。
   真实 APE 文件的第一个帧（约 248KB 压缩数据）必然装不进第一个读窗口
   （4KB / 随机 ≤256KB）→ 必然返回 `MAC_NEED_MORE_DATA` → pull 解码器从此
   挂着 **push 版 working 函数**：`-type 3` 报 `invalid operation:
   mac_decoder_ape_working`；`-type 4` 在 `mac_decoder_pull_finish` 的 drain
   循环（第 915 行）里以 `blob=NULL` 调用 push 版函数 → `*blob` 空指针解引用，
   **进程崩溃 0xC0000005**。与编码器 Bug 1（`encoder.c:382`）同构。
2. **`mac_decoder_finish` 的 pull 分支（第 1158-1161 行）忽略
   `mac_decoder_pull_finish` 的返回值，恒返回 true**。drain 失败时调用方看到
   “成功”，拿到的是空 sink（0 帧）；同时被 propagate 出来的
   `mac_error_t`（16 字节结构 + 512 字节消息缓冲，`misc.c:311-332`）无人消费，
   按调用方“返回 true 即无错”的常规契约被丢弃 → **每跑一次泄漏 16B + 512B**。
3. **pull 模式的 working 路径（第 853-879 行）从不调用
   `mac_decoder_ensure_ape_parsed`**。`mac_decoder_new_full(src, fmt)`（有 fmt，
   第 1048 行直接从 working 开始）解码 APE 容器时 `ape_info` 永远是空的
   （`total_frames == 0`、`ape_parsed == 0`）→ `mac_decoder_ape_working` 把
   整个流当作“帧结束后的垃圾”全部消费、产出 0 PCM → `-type 7/8` 静默解出 0 帧。
   对照：push 模式的 `mac_decoder_push_finish` 会在第 776-781 行自行解析容器，
   所以 `-type 5/6`（`new_with_config` + push）正常。
4. **（潜在）`mac_decoder_pull_submit_blocks_prepare` 读到 EOF（read==0）时
   `return false` 却不设置任何错误（第 898-899 行）**。drain 循环里
   `!ok && frame_idx >= total && ape_parsed` 判定不成立（还有帧未解）时，
   循环拿不到错误、条件永不满足 → 无限空转。当前被问题 1 的崩溃掩盖，尚未实测触发。

---

## 1. 现象

环境：Windows + MSYS2 UCRT64 clang，`cmac/build`，`decode_random.exe`。
测试文件：`D:\dev\MAC_1318_SDK\e2e_out.ape`（745336 字节，220500 帧，
44100 Hz / 2 ch，compression level 2000，3 帧，单帧压缩数据约 248KB ——
ffmpeg 可完整解码出 220500 帧）。

### 1.1 `-type 1/2/5/6`（纯 push）—— 全部正常

```
=== [2] test_decode_push_finish_with_cmac  (input: ...e2e_out.ape, 745336 bytes) ===
  cmac decode: 220500 frames 44100 Hz 2 ch
  PCM MATCH  (cmac 220500 frames 44100 Hz 2 ch vs ffmpeg 220500 frames 44100 Hz 2 ch)
```

`mac_decoder_new` / `mac_decoder_new_with_config` + push 的 4 条路径全部
`PCM MATCH`、无泄漏。问题锁定在 `mac_data_source`（pull）路径。

### 1.2 `-type 3`（`mac_decoder_new_with_source` + 分块 submit）

```
=== [3] test_decode_source_submit_with_cmac  (input: ...e2e_out.ape, 745336 bytes) ===
  DECODE FAILED
Error: invalid operation: mac_decoder_ape_working
```

100% 可复现，`mac_decoder_submit_frames` 在第 2 次调用即失败，无泄漏。

### 1.3 `-type 4`（`mac_decoder_new_with_source` + finish 排水）

```
EXITED code=-1073741819        (0xC0000005 ACCESS VIOLATION)
```

`mac_decoder_finish` → `mac_decoder_pull_finish` 的 drain 循环里崩溃，无任何输出。

### 1.4 `-type 7/8`（`mac_decoder_new_full` + fmt 预设 + pull）

```
=== [8] test_decode_source_finish_cfg_with_cmac  (input: ...e2e_out.ape, 745336 bytes) ===
  cmac decode: 0 frames 44100 Hz 2 ch
  PCM MISMATCH  (cmac 0 frames 44100 Hz 2 ch vs ffmpeg 220500 frames 44100 Hz 2 ch)
Memory leak: 00000234920C6FC0 16 bytes
Memory leak: 00000234920611D0 512 bytes
Memory leak: 2 blocks 528 bytes
```

解码“成功”但 0 帧（采样率/声道数来自 preset fmt，`mac_decoder_get_format` 正常返回）；
每次运行泄漏 16B + 512B（正是 1 个未释放的 `mac_error_t`）。

### 1.5 另一份有效文件（cmac 自产）同样复现

`cmac/build/mf_test.pull.ape`（60772 字节，166272 帧 48000Hz 2ch，
cmac 编码产物、新版容器）：

- `-type 1`（push submit）：`PCM MATCH`（对照）；
- `-type 3`（pull submit）：`Error: invalid operation: mac_decoder_ape_working`，
  与 1.2 一致。

说明本文件的 3 个 pull bug 与具体文件无关（只要是 cmac 能解析的新版容器即复现）。

---

## 2. 根因分析

### 2.1 Bug A：PREPARE 成功后 submit 状态机被切到 push 版 working

`decoder.c:708` `mac_decoder_push_submit_blocks_prepare`：

```c
static bool mac_decoder_push_submit_blocks_prepare(mac_decoder_t* dec, uint8_t** blob, const uint8_t** pcm, uint32_t* bytes, mac_error_t** err) {
    if (MAC_UNLIKELY(!mac_decoder_ensure_ape_parsed(dec, *blob, *bytes, err)))
        return false;

    dec->submit = mac_decoder_push_submit_blocks_working;   // ← 第 713 行，无条件
    dec->state = E_DECODER_STATE_WORKING;
    return mac_decoder_push_submit_blocks_working(dec, blob, pcm, bytes, err);  // ← 可能 NEED_MORE
}
```

`mac_decoder_pull_submit_blocks_prepare`（第 881-900 行）复用 `push_submit_blocks_prepare`
（第 892 行），但后者不知道自己在 pull 模式下，第 713 行把 `dec->submit` 切成了 **push**
的 working 函数；pull wrapper **只在成功路径**（第 895 行）换回
`mac_decoder_pull_submit_blocks_working`。

真实文件必然触发：`mac_misc_ape_parse` 只需 ≥76 字节（`codec.c:888`）+ 寻址表
（`codec.c:915/944`）即解析成功（约 88 字节），但第一帧数据约 248KB ——
首个 pull 窗口（4KB drain / 随机 1..262144）必然出现“头已解析、帧未到齐”的
`MAC_NEED_MORE_DATA`。于是 `dec->submit` 从此指向 push 版 working：

- **`-type 3`**：下一次 `mac_decoder_submit_frames`（`dec->submit` 分发）以
  pull 语义调用 push 版函数：`base = *blob = NULL`，`win = *bytes = want` →
  `mac_decoder_ape_working(dec, NULL, want, ...)` → 第 550 行
  `if (!tar_align || !win)` → `MAC_ERROR_INVALID_OPERATION`，`__func__` 正是
  `mac_decoder_ape_working` —— 与实测报错逐字一致。
- **`-type 4`**：`mac_decoder_pull_finish` 的 drain 循环（第 911-931 行）直接调
  `dec->submit(dec, NULL, NULL, &want, &inner_err)`（第 915 行，绕过
  `mac_decoder_submit_frames` 的参数守卫）→ push 版函数第 693 行
  `uint8_t* base = *blob;` 对 `blob==NULL` 解引用 → **0xC0000005 崩溃**。

修复方向（与编码器 Bug 1 相同）：第 713 行按 pull 分支：

```c
    dec->state = E_DECODER_STATE_WORKING;
    dec->submit = dec->pull
        ? mac_decoder_pull_submit_blocks_working
        : mac_decoder_push_submit_blocks_working;
```

**衍生隐患（数据丢失）**：若首个窗口连头都装不下（`want < 88`），
`mac_decoder_pull_submit_blocks_prepare` 失败且不 compact（`pull->prev` 保持 0），
调用方重试时新数据从 `pull->buff + 0` 覆盖写入，而 `blob_src` 已前进 ——
半截头永久丢失，后续解析报 `MAC_ERROR_INVALID_INPUT_FILE`（`codec.c:893`）。

### 2.2 Bug B：`mac_decoder_finish` pull 分支恒返回 true + 泄漏 mac_error_t

`decoder.c:1158`：

```c
    } else if (dec->pull) {
        /* No caller data: drain pull source to EOF. */
        mac_decoder_pull_finish(dec, bytes, output, err);   // ← 返回值被丢弃
        return true;                                        // ← 恒 true
    }
```

`mac_decoder_pull_finish` 的 drain 在失败路径会把错误 propagate 到 `err`
（第 922 行），但 `mac_decoder_finish` 忽略 false、返回 true。于是：

- 调用方按“true = 成功”处理 → 拿到空 sink（0 帧）却不自知，还照常调
  `mac_decoder_get_format`（返回 preset fmt）→ 打印“0 帧 44100Hz 2ch”；
- `err` 里那个 `mac_error_t`（16B 结构 + 512B 消息缓冲，`misc.c:311-332`）
  在“返回 true 即无错”的常规契约下无人 free → 每次 16B + 512B 泄漏（实测
  与泄漏报告完全吻合，含 `mac_decoder_pull_finish` drain 里 EOF 路径
  `pull_submit_finish` 产生的 `MAC_EOF` 错误对象）。

对比：push 分支（第 1156 行）如实返回 `mac_decoder_push_finish` 的结果。
pull 分支应与之一致，例如 `return mac_decoder_pull_finish(...)` 并修正
`mac_decoder_pull_finish` 的返回值语义（查询/取走路径应返回 true）。

### 2.3 Bug C：pull + fmt 预设的解码器从不解析 APE 容器

`mac_decoder_init_pull` 带 fmt 时（第 1047-1050 行）直接
`dec->submit = mac_decoder_pull_submit_blocks_working`，而该函数
（第 853-879 行）只做 `read` → `push_submit_blocks_working` →
`mac_decoder_ape_working`，**没有任何 `ensure_ape_parsed`**。容器解析只存在于
push 路径（`push_submit_blocks_prepare` 第 710 行、`push_finish` 第 776-781 行）。

后果（`-type 7/8` = `mac_decoder_new_full(src, fmt)`）：
`dec->ape_info` 全零（`total_frames == 0`、`ape_parsed == 0`、`seek_table == NULL`），
`mac_decoder_ape_working` 的帧循环（第 568 行 `while (frame_idx < total_frames)`）
一次都不进，第 657-659 行“帧已解完 → 消费整个窗口” → 每轮 submit 消费全部、
产出 0 PCM；source 读完即 EOF（`pull_submit_finish`，`MAC_EOF`）。
加上 Bug B 的“恒 true”，最终静默产出 0 帧。

对照：push + fmt（`-type 5/6` = `mac_decoder_new_with_config`）正常，因为
`mac_decoder_push_finish` 第 776-781 行会补解析容器。

修复方向：`mac_decoder_pull_submit_blocks_working`（或 drain 前）补
`if (!dec->ape_parsed) mac_decoder_ensure_ape_parsed(dec, buff, available, err);`，
与 push 路径对齐；`mac_decoder_pull_finish` 的 drain 也应在
`(total_frames == 0 && !ape_parsed)` 时先补解析（当前循环条件里已经显式预留了
这个状态，见第 912 行）。

### 2.4 Bug D（潜在）：pull prepare 在 EOF 时静默失败

`decoder.c:881-899`：`pull->src.read` 返回 0 时 `return false` 且**不设错误**。
`mac_decoder_pull_finish` drain 循环里 `!ok && ape_frame_idx >= total_frames &&
ape_parsed`（第 926-929 行）判定不成立时（EOF 时仍有帧未解出，例如流被截断），
循环既拿不到错误也无法退出 → 无限空转。当前被 Bug A 的崩溃掩盖（drain 第二次
迭代就崩溃），但修复 Bug A 后此路径会成为新的挂死点，建议 `read==0` 时按
“帧未解完 → `MAC_ERROR_INVALID_INPUT_FILE`”处理。

---

## 3. 复现

```
cmake --build cmac/build --target decode_random --config Debug
PATH=D:\Scoop\apps\msys2\current\ucrt64\bin;$env:PATH   # ffmpeg DLL
.\cmac\build\tools\decode_random.exe -type 1 e2e_out.ape    # MATCH（对照）
.\cmac\build\tools\decode_random.exe -type 3 e2e_out.ape    # invalid operation: mac_decoder_ape_working
.\cmac\build\tools\decode_random.exe -type 4 e2e_out.ape    # 崩溃 0xC0000005
.\cmac\build\tools\decode_random.exe -type 7 e2e_out.ape    # 0 帧 + 16B/512B 泄漏
.\cmac\build\tools\decode_random.exe -type 8 e2e_out.ape    # 0 帧 + 16B/512B 泄漏
```

`mf_test.pull.ape`（cmac 自产）同样复现 `-type 3/4/7/8` 的问题。
注意：`3rd Party/` 下的 `.ape` 样本（Carpenters / Eagles 等）**不适用于复现本文件
的 pull bug** —— 它们是旧版 v3.9x 变体容器（见第 6 节），cmac 在任何模式下都解析
不了，表现为 `Need more data` / `invalid input file: mac_misc_ape_parse`。

---

## 4. 修复建议

`cmac/libs/srcs/decoder.c`：

1. 第 713 行改为按 `dec->pull` 分支切换（见 2.1 代码）；
2. 第 1158-1161 行返回 `mac_decoder_pull_finish` 的真实结果（并让查询/取走
   路径返回 true），使调用方拿不到错误时不会再泄漏 `mac_error_t`；
3. pull working / drain 补 `ensure_ape_parsed`（见 2.3），使
   `mac_decoder_new_full(src, fmt)` 的 pull 解码与 push 行为一致；
4. `mac_decoder_pull_submit_blocks_prepare` 的 `read == 0` 路径补错误码
   （见 2.4）。

修复后再跑 `-type 3/4/7/8` 应全部 `PCM MATCH` 且无 `Memory leak`、无崩溃。

---

## 5. 关联

- 调用方：`cmac/tools/decode.random.c` 的 `dec_source_submit_driver` /
  `dec_source_finish_driver`（`-type 3/4/7/8`，`mac_decoder_new_with_source` /
  `mac_decoder_new_full`）。工具侧 `dec_finish_steal` 已按“先查询后取走”调用
  `mac_decoder_finish`（取走会清 session），与库的既有契约一致，问题全在库侧。
- push 模式（`-type 1/2/5/6`）不受影响，全部 MATCH、无泄漏。
- 与 `docs/bug-encoder-pull-submit.md` 的编码器 Bug 1 同构：
  `encoder.c:382` / `decoder.c:713` 都是 PREPARE 成功后无条件切到 push 版
  working，pull wrapper 只在成功路径换回 —— 建议一并修复。
- `decode.0.c` 是旧版副本（未参与构建），其中 pull prepare（第 302-321 行）
  的草稿同样只在校验成功后换回 pull working，印证问题一直在 pull 路径。
- `mac_error_init`（`misc.c:333` 起）未覆盖 `MAC_ERROR_NO_DATA` 等 code 的
  映射（打印 `Error: unknown`），与本文件问题 2 的 16B+512B 泄漏无直接关系，
  但同属错误处理路径的已知缺陷。

---

## 6. 另：旧版 v3.9x 变体容器解析失败（全模式受影响，与 pull 无关）

排查中发现的另一个 cmac 问题：`3rd Party/` 下的 `.ape` 样本是**旧版/变体容器**，
`mac_misc_ape_parse` 无法解析，导致任何模式下（含 push 的 `-type 5/6`）都失败。
与第 2 节的 pull bug 无关，单独记录。

以 `3rd Party/Carpenters-Yesterday Once More.ape`（23716071 字节）为例，头部：

```
4D 41 43 20 82 0F D0 07 | 16 00 02 00 | 44 AC 00 00 | 2C 00 00 00
00 00 00 00 | 24 00 00 00 | 2C 39 04 00 | 00 80 00 00
24 00 00 00 52 49 46 46 D4 E4 86 02 57 41 56 45 | 66 6D 74 20 10 00 00 00 ...
```

- 前 36 字节为旧式描述符（version_encoder=3970、version_program=2000 = 压缩级别）；
- 偏移 36 起紧接着是 `RIFF D4 E4 86 02 WAVE fmt `（16 字节 MD5 槽位 + 后续
  `fmt ` 块）—— 即**旧格式描述符后直接是 WAV 负载**，没有新版布局中的
  `header_bytes=24`、MD5、压缩帧与寻址表等结构。

`mac_misc_ape_parse`（`codec.c:881`）按新版字段布局解读：`descriptor_bytes`
读成 0x00020016=131094、`header_bytes` 读成 0xAC44=44100、`total_frames`
（从 `seek_table_offset+12` 读文件数据）≈ 35.9 亿 → `codec.c:944`
`seek_table_offset + total_frames*4 > bytes` 恒成立 → 即使传入整个文件
（23.7MB）也返回 `MAC_NEED_MORE_DATA`。实测：

```
-type 5/6（push + cfg，整个文件进 finish）：Need more data: mac_misc_ape_parse
-type 3（pull）：首个窗口解析失败 → 重试覆盖缓冲 → invalid input file: mac_misc_ape_parse
```

ffmpeg 可正常解码这些样本（ffmpeg 的 APE demuxer 兼容旧版），所以
`convert_random` 时代的**编码**回归不受影响；但 cmac 的 APE **解析器目前不兼容
v3.9x 旧容器**（若需兼容，应按 `version_encoder` 走旧布局：36 字节描述符、
无 MD5、负载从偏移 36 开始）。

> 附带说明：中文名样本（如“夕阳之歌.ape”）经 PowerShell 控制台以 GBK 转码传参时
> 会被工具判为 `READ FAILED`，属测试环境的编码问题，与库无关；用 ASCII 文件名
> 的同源文件验证行为一致。
