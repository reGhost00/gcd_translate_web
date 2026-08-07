# 库设计 vs 用户描述 — 差异清单

日期：2026-08-05
范围：`cmac/libs/{cmac.h, srcs/decoder.c, srcs/encoder.c}` + `cmac/tools/{decode.random.c, encode.random.c}`
对照：用户描述的"理想 API"。

---

## 0. 总览

| 维度 | 用户描述 | 当前实现 | 一致性 |
|---|---|---|---|
| 解码器状态 | `PREPARE / WORKING` 两态 | `PREPARE / WORKING / PROCESS / DONE` 四态 | 差 |
| 编码器状态 | `PREPARE / WORKING` 两态 | `PREPARE / WORKING / PROCESS / DONE` 四态 | 差 |
| submit 的 `*pcm` 语义 | 单一："非 NULL 即弱指针" | 三态：NULL→sink 弱指针 / 非 NULL→直通 / NEED_MORE→不变 | 差 |
| finish 的调用次数 | 一次 = 单步 | 必须两次（query + steal） | 差 |
| process_frames 输入域 | 原始 APE 字节（容器） | APEF 流（**不是**完整 `.ape` 容器） | 差 |
| process_frames 签名 | `(dec, **ape, in_size, *pcm, *out_size, *err)` | `(dec, **ape, **pcm, *bytes, *err)` | 差 |
| process_frames push-pull | 支持 | 不支持（pull 解码器 → INVALID_OPERATION） | 差 |
| process_frames 输入 ≤ 头 | 返回 true + 推进 | 返回 NEED_MORE_DATA | 差 |
| process_frames 输出不足 | `MAC_NEED_MORE_SPACE` + 改写所需大小 | 无对应路径（依赖 caller 预分配） | 差 |
| submit/finish 与 process 互斥 | 是 | 是（mode 标志 + state 检查） | 一致 |
| process 有专用状态 | 是 | 是（`E_DECODER_STATE_PROCESS`） | 一致 |
| push-pull 入口 | `mac_decoder_new_with_source` | `mac_decoder_new_with_source` | 一致 |
| encoder config 跳过探测 | 是 | 是（`mac_encoder_new_with_config` → `WORKING`） | 一致 |
| 测试程序覆盖 process | 应已覆盖 | 仅 encode.random.c type 9，decode.random.c **无** process 测试 | 部分 |

---

## 1. 解码器

### 1.1 状态机：用户描述的两态 vs 实际四态

用户：
> 解码器有 prepare / working 两种状态，刚创建时是 prepare 状态

实际（`decoder.c:21-27`）：
```c
typedef enum _mac_decoder_state {
    E_DECODER_STATE_PREPARE,
    E_DECODER_STATE_WORKING,
    E_DECODER_STATE_PROCESS,
    E_DECODER_STATE_DONE,
} mac_decoder_state_e;
```
- 多出 `PROCESS`（process 模式专用）和 `DONE`（finish 查询态）。
- 用户描述的"如果未提供 output 参数，finish 会将状态切换到 done"对应实际的 `E_DECODER_STATE_DONE`，但后续行为有别（见 1.5）。

### 1.2 submit_frames — `*bytes > 0` 硬约束

用户：
> 参数 `*blob` 是原始数据，`*bytes` 是原始数据的大小

实际（`decoder.c:1090`）：
```c
mac_return_error_if_fail(dec && blob && bytes && *bytes, err, MAC_ERROR_BAD_PARAMETER);
```
`*bytes == 0` 直接返回 `MAC_ERROR_BAD_PARAMETER`。用户描述里循环用 `ape_data_size`（fread 可能返回 0）作为退出哨兵，与当前实现**冲突**——EOF 必须跳出循环再切 `finish`，不能用 `*bytes=0` 触发 flush。

### 1.3 submit_frames — `*pcm` 参数的真实三态（与文档/描述不一致）

用户描述：
> 产物缓存在库内部 sink 中。特别地，如果用户提供了 pcm，会修改 `*pcm` 指向此次产物。这个是弱指针

实际行为（`decoder.c:541-667` `mac_decoder_ape_working` + 文档 `cmac.h:566-572`）：

| 用户传 `*pcm` | 行为 | `*pcm` 出参 |
|---|---|---|
| `NULL` | 走 sink：PCM 追加到内部 `dec->sink` | 库把 `*pcm` 改成指向 sink 中本次新增段的起点 |
| 非 NULL | 走直通：库把 PCM memcpy 到 caller buffer（`user_out + produced_total`） | **不变**（仍指向 caller 原 buffer） |
| NEED_MORE_DATA 时 | "啥也没产"分支 | 不变 |

**关键差异**：
- 文档（`cmac.h:566-572`）承诺的"非 NULL → 弱指针"实际是"非 NULL → 直通写 caller buffer"，与代码不符（详见 `docs/process-api-gap-analysis.md §3.1`）。
- 用户描述里"非 NULL → 弱指针"对当前实现也不成立：非 NULL 是**直通模式**，caller 必须预分配足够大的 buffer。
- 这意味着用户描述的用法（"拿到弱指针立刻消费"）在 `submit_frames` 里**只能**通过传 `*pcm == NULL` 实现（产物是 sink 弱指针），不是传非 NULL。

### 1.4 用户提问：prepare → working 时"刚好够头、没多余"如何处理

用户：
> 如果提供的数据刚好足够解析文件头，进入 working 后没有多余的数据会怎样？

实际（`decoder.c:704-712` `mac_decoder_push_submit_blocks_prepare`）：
```c
if (mac_decoder_ensure_ape_parsed(dec, *blob, *bytes, err)) {
    dec->state = E_DECODER_STATE_WORKING;
    dec->submit = mac_decoder_push_submit_blocks_working;
    return mac_decoder_push_submit_blocks_working(dec, blob, pcm, bytes, err);
}
```
然后 `push_submit_blocks_working`（`decoder.c:683-702`）在窗口不足时：
```c
if (!produced && dec->ape_frame_idx < dec->ape_info.total_frames) {
    mac_set_error_and_return(err, MAC_NEED_MORE_DATA, false);
}
```
**结论**：返回 `false` + `MAC_NEED_MORE_DATA`，**不修改** `*blob` / `*bytes`（见 `decoder.c:696` 之前的注释 "do not mutate blob or bytes"）。caller 可重试当前 buffer（已包含头）。与用户隐含期望一致，但请注意 `*bytes` 出参不会被改回原值——是 `NEED_MORE_DATA` 失败而非"成功但 *bytes=0"。

### 1.5 mac_decoder_finish — 必须两次调用

用户：
> 如果未提供 output 参数，此函数会将解码器状态切换到 done，后续将不能再调用 `mac_decoder_submit_frames` 或带 blob/*bytes 参数的 `mac_decoder_finish`
> 如果提供了 output 参数，将通过此参数返回 sink 中的数据，然后重置解码器状态

实际（`decoder.c:1127-1184`）：

| 调用序列 | 实际行为 | 状态变迁 |
|---|---|---|
| `finish(dec, blob, &n, NULL, &err)` | 跑完剩余 frame；`*bytes = sink->len` | `→ DONE` |
| `finish(dec, NULL, &n, NULL, &err)` | 同上（query） | `→ DONE` |
| `finish(dec, NULL, &n, &pcm, &err)` | 偷走 sink（`c_byte_array_steal`） | `→ PREPARE`（重置） |

**关键差异**：
- **必须两次调用**：先 query（`output==NULL`）拿 PCM 字节数与触发 DONE 态，再 steal（`output!=NULL`）拿所有权。DONE 态是查询 `get_format` / `get_frames` 的门控（`decoder.c:1100-1104`、`1110-1115`）。
- 用户的"output=NULL → DONE；output 非 NULL → 取 sink + 重置"在当前实现里**不是互斥分支**，是**两个顺序调用**——第一次必须 NULL 才能进 DONE、第二次必须非 NULL 才能取走。
- DONE 态下的 `submit_frames` 不会"报错"：dispatch 到 `mac_decoder_submit_finish`（`decoder.c:466-472`），返回 `MAC_EOF`，不算严格拒绝。
- DONE 态下 `finish` 带 `blob` 不报错但**不干活**：`mac_decoder_push_finish`（`decoder.c:768`）首行 `if (E_DECODER_STATE_DONE != dec->state && blob && bytes && *bytes)` 把整个 working 跳过；pull 路径 (`decoder.c:1140-1161`) 也只在 `state == PREPARE` 才 parse header。所以"不能调用"是事实上的 no-op，不是显式错误。
- `mac_decoder_get_format` / `_get_frames` 仅在 **DONE 态**可调（`decoder.c:1100`、`1113`），与用户描述"如果未提供 output 参数，此函数会将解码器状态切换到 done 后续将不能再调用"形成对照——用户的"DONE"语义是"被冻结"，实际是"查询门控窗口"。

### 1.6 push mode finish 的非显式契约

用户：
> 用户在调用此函数时可以通过 blob 和 `*bytes` 提供最后剩余的数据

实际（`cmac.h:614-635`、`decoder.c:748-764` `mac_decoder_finish_window_size`）：
> The buffer must already contain zeroed prefix bytes matching the previously-consumed count, and the new tail moved to the buffer base

push finish 要求 caller **预先把已消费前缀清零**（隐式填充），并把剩余 tail 移到 buffer 起点。这与用户描述的"通过 blob 和 *bytes 提供最后剩余的数据"差一截——caller 必须做 `memset(0, consumed)` + `memmove(tail_to_base)`，工具侧 `decode.random.c:596-604` 显式做了这件事。

### 1.7 process_frames — 根本性差异

用户期望的签名（提案，未实现）：
```c
bool MAC_API mac_decoder_process_frames(mac_decoder_t* dec, uint8_t** ape,
    uint32_t in_size, uint8_t* pcm, uint32_t* out_size, mac_error_t** err);
```

实际（`cmac.h:610`、`decoder.c:1217-1270`）：
```c
bool MAC_API mac_decoder_process_frames(mac_decoder_t* dec, uint8_t** ape,
    uint8_t** pcm, uint32_t* bytes, mac_error_t** err);
```

| 维度 | 用户提案 | 实际 | 差异 |
|---|---|---|---|
| 输入大小参数 | `in_size`（普通 `uint32_t`） | `*bytes`（pointer，in/out） | 提案更简洁 |
| 输出大小参数 | `*out_size`（pointer，in=容量 / out=产物） | `*bytes`（pointer，与 submit 同形） | 一致 |
| 输入域 | 完整 .ape 容器（"原始数据"） | **APEF 流**（APEF header + framed packets） | 根本差异 |
| push-pull | 支持（`in_size=0` 库内自填；`in_size=~0U` 读 EOF） | **拒绝**（`mac_return_error_if_true(dec->pull, ...)`） | 差 |
| 输入 ≤ 头 | 返回 `true` + `*ape` 推进 `in_size` | 返回 `MAC_NEED_MORE_DATA`（`decoder.c:1264-1265`） | 差 |
| 输入含头但 caller 无 PCM buffer | 返回 `false` + `MAC_NEED_MORE_SPACE` | 当前**强制** `*pcm` 非 NULL（`decoder.c:1219`），缺 buffer 路径无定义 | 差 |
| 输出不足 | `MAC_NEED_MORE_SPACE` + `*out_size` 改为所需大小 | 无对应分支，依赖 caller 预分配 | 差 |
| 输出容量查询 | `pcm=NULL, *out_size=cap` → 返回所需大小 | `*pcm` 必须非 NULL | 差 |
| 与 submit/finish 互斥 | 是 | 是（`mode == BATCH` 时返回 `INVALID_OPERATION`，且 `state != PROCESS` 也拒绝） | 一致 |
| 状态要求 | "通常 prepare 状态下首次调用" | 必须 `PREPARE`（首调）或 `PROCESS`（后续），其他状态返回 `INVALID_OPERATION` | 一致（更严格） |

### 1.8 push-pull + process 的"立刻消费产物"路径不存在

用户期望的语义：
> 播放器，用户可以通过 submit 的 pcm 弱指针拿到产物然后播放。然而在此场景下 sink 中数据用户实际上不会使用，这会导致随着播放的持续占用越来越多的内存。`mac_decoder_process_frames` 是为这种场景设计的，它的产物不会缓存到 sink 中，所以它不能和上面的 submit/finish 混用

实际：
- push-pull（`mac_decoder_new_with_source`）+ process_frames 组合**不可用**：process_frames 直接拒绝 pull decoder（`decoder.c:1220`）。播放器要"边拉边播"只能走 `submit_frames` + 手动 `memcpy` 出 sink，或切到 APEF 流输入。
- push + process_frames 输入域是 **APEF 流**（不是 .ape 容器），无法直接用于回放完整 .ape 文件。
- 用户期望的"零拷贝、零缓存"在完整 .ape 输入上目前**没有 API 入口**——必须经 APEF 流路径或忍受 sink 累积（`docs/process-api-gap-analysis.md §3-§5`）。

---

## 2. 编码器

### 2.1 状态机：同样四态 vs 两态

实际（`encoder.c:77-82`）：
```c
typedef enum _mac_encoder_state {
    E_ENCODER_STATE_PREPARE,
    E_ENCODER_STATE_WORKING,
    E_ENCODER_STATE_PROCESS,
    E_ENCODER_STATE_DONE
} mac_encoder_state_e;
```

### 2.2 mac_encoder_new_with_config 跳过探测 → WORKING

用户：
> 用户可以通过 `mac_encoder_new_with_config` 在创建编码器时额外提供输入流的信息，这会让编码直接进入 working 状态

实际（`encoder.c:700-717` `mac_encoder_init_core`）：
```c
if (cfg) {
    memcpy(&enc->cfg, cfg, sizeof(mac_encoder_config_t));
    ...
    enc->state = E_ENCODER_STATE_WORKING;
}
else {
    ...
    enc->state = E_ENCODER_STATE_PREPARE;
}
```
✓ 一致。

### 2.3 submit_frames — `*pcm` 语义

用户没有专门描述编码器 submit 的 `*pcm` 语义，但与解码器对称：
- `pcm` 入参（caller 持有的 PCM 缓冲）：成功时推进 consumed 字节（整帧边界，余尾留 caller）。
- `*blob` 出参（APE 产物弱指针）：写入 `enc->sink`，下次 submit 可能被 realloc 失效。
- 与解码器不同：编码器 submit **永远走 sink**（`encoder.c:336-359` `mac_encoder_push_submit_blocks_working`），没有直通模式。详见 `docs/process-api-gap-analysis.md §4`。

### 2.4 finish — 同样两次调用 + 容器 finalize 在第 2 次

实际（`encoder.c:389-498`、`975-985`）：
- 第 1 次 `finish(blob, &n, NULL)`：处理余尾 + 设 `DONE`，`*bytes` 是产物下界（含容器前缀估算）。
- 第 2 次 `finish(NULL, &n, &ape)`：`misc_ape_builder_finalize` + `take`，把完整 APE 容器交出。
- push-pull 第 1 次 `blob` 被忽略，库内部 drain 到 EOF 再走 push_finish（`encoder.c:601-636`）。

### 2.5 process_frames — 同样有 input 域限制

实际（`cmac.h:456`、`encoder.c:898-964`）：
```c
bool MAC_API mac_encoder_process_frames(mac_encoder_t* enc, uint8_t** pcm,
    uint8_t** ape, uint32_t* bytes, mac_error_t** err);
```
- 输入 PCM（裸 PCM16 或 WAV 字节流），输出 APEF 流（不是完整 .ape 容器）。
- 用户期望的 `in_size`（普通 `uint32_t`）签名未实现。
- push-pull 直接拒绝（`encoder.c:901`）。
- 编码器侧与解码器对称的 NEED_MORE_SPACE 路径也未实现。

---

## 3. 测试程序覆盖

### 3.1 decode.random.c（4 个 driver，`-type 1..4`）

| 用户描述场景 | 测试函数 | 覆盖 |
|---|---|---|
| push 模式，chunked submit | `test_decode_push_submit_with_cmac` (`-type 1`) | ✓ |
| push 模式，一次性 finish | `test_decode_push_finish_with_cmac` (`-type 2`) | ✓ |
| push-pull 模式，chunked submit | `test_decode_source_submit_with_cmac` (`-type 3`) | ✓ |
| push-pull 模式，finish 排水 | `test_decode_source_finish_with_cmac` (`-type 4`) | ✓ |
| submit 产物 pcm 弱指针用法 | — | ✗ 未覆盖（`pcm` 一直传 NULL） |
| finish 的两阶段（query + steal） | `dec_finish_steal` (`decode.random.c:513-546`) | ✓ 隐含覆盖 |
| process 路径 | — | ✗ 未覆盖（`mac_decoder_process_frames` 未在 decode.random.c 出现） |
| 容器解析失败（输入不足） | 通过 `*bytes==0` / 短头触发 | 部分（NEED_MORE_DATA 路径） |
| 用户提问的"刚好够头"场景 | — | ✗ 未专门覆盖 |

### 3.2 encode.random.c（9 个 driver，`-type 1..9`）

| 用户描述场景 | 测试函数 | 覆盖 |
|---|---|---|
| push 模式，chunked submit | `test_convert_push_submit_with_cmac` (`-type 1`) | ✓ |
| push 模式，一次性 finish | `test_convert_push_finish_with_cmac` (`-type 2`) | ✓ |
| push-pull 模式，chunked submit | `test_convert_source_submit_with_cmac` (`-type 3`) | ✓ |
| push-pull 模式，finish 排水 | `test_convert_source_finish_with_cmac` (`-type 4`) | ✓ |
| wav 输入 + 探测（PREPARE 路径） | `test_convert_wav_*` (`-type 5..8`) | ✓ |
| 非 wav 输入（PCM16 + config/WORKING） | 同上（wav 路径的 else 分支） | ✓ |
| process 模式（APEF 流） | `test_convert_process_with_cmac` (`-type 9`) | ✓ 编码 + 解码 roundtrip |
| submit 产物 ape 弱指针用法 | `push_chunked_driver` 等都传 `NULL` | ✗ 未覆盖 |
| 用户期望的"立刻消费产物"循环 | — | ✗ 未覆盖（type 9 仍每次 malloc `out` 后 free） |

### 3.3 缺失覆盖的"用户期望用法"

- **submit 的弱指针用法**：`pcm` / `blob` 出参非 NULL 路径均未在测试里走过——目前测试都传 NULL 让库走 sink，再由 `finish` 偷走。
- **process 的 NEED_MORE_DATA / NEED_MORE_SPACE 路径**：未触发。
- **解码器 process_frames**：`decode.random.c` 完全未使用；`encode.random.c` 仅在 `verify_process_stream` 内对**编码器产生的 APEF 流**调用了一次，未覆盖完整 .ape 输入走 process 的路径（因为 API 拒绝）。
- **DONE 态下 finish 带 blob 的 no-op 行为**：未测试。

---

## 4. 关键缺口汇总（按用户期望的优先级）

1. **`mac_decoder_submit_frames` 的 `*pcm` 语义未文档化**（实际是三态，文档说一种，描述说一种）。`docs/process-api-gap-analysis.md §3.3` 已列。
2. **`mac_decoder_finish` / `mac_encoder_finish` 的两阶段调用与用户描述的"一次 = 单步"不符**。`docs/api-decoder-config-rework.md §1` 已列。
3. **`mac_decoder_process_frames` / `mac_encoder_process_frames` 的签名与作用域**：
   - 实际仅处理 APEF 流（**非**完整 .ape），无法用于"播放完整 .ape + 零缓存"的用户期望场景。
   - 签名 `(dec, **ape, **pcm, *bytes, *err)` 与用户提案的 `(dec, **ape, in_size, *pcm, *out_size, *err)` 不同：`in_size` 是普通 `uint32_t`，缺 `NEED_MORE_SPACE` + `*out_size` 改写路径。
   - push-pull 入口被关闭，破坏"边拉边播"用例。
4. **`*bytes == 0` 触发 flush 的哨兵不存在**：必须显式跳出循环 + `finish`。
5. **process 模式下"输入刚好够头 / 输出 buffer 不足"路径未实现** `NEED_MORE_SPACE` + 自动改写 `*out_size` 的语义。

---

## 5. 参考

- 公开头：`cmac/libs/cmac.h`
- 解码实现：`cmac/libs/srcs/decoder.c`
- 编码实现：`cmac/libs/srcs/encoder.c`
- 测试：`cmac/tools/decode.random.c`、`cmac/tools/encode.random.c`
- 历史设计：`cmac/docs/design.md` §"process_frames（Q2 / 播放器无缓存 · 目标 API）"
- gap 分析：`docs/process-api-gap-analysis.md` §3-§5（最详细的现状→期望对照）
- 解码器 config 减法：`docs/api-decoder-config-rework.md`
