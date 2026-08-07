# 当前库设计 vs 目标三点设计：差异说明（2026-08-06）

本文按当前工作树代码（2026-08-06 复核行号）与**定稿的三点设计**逐条核对 `encoder` / `decoder` 的实际实现，只描述现状，不修改代码。

参考设计（定稿）：

1. 用户创建编码/解码器时可以提供回调数据源：**提供了回调 = 推挽模式（push-pull）**，否则为**推模式（push）**
2. 推模式下用户通过 `submit` 提交原始数据；推挽模式下还是同一个 `submit` 函数，但语义变成「**让库从 `read` 回调至少读取 xxx 字节**」
3. 用户通过 `finish` 完成编/解码，**`finish` 也可以输入数据**（尾数据）

核对范围：

- `cmac/libs/cmac.h`
- `cmac/libs/srcs/decoder.c`
- `cmac/libs/srcs/encoder.c`
- `cmac/libs/srcs/misc.c`
- `cmac/tools/decode.random.c`
- `cmac/tools/encode.random.c`

---

## 1. 结论

| 设计点 | 是否与描述一致 | 结论 |
| --- | --- | --- |
| ① 回调 ⇒ 推挽，否则推 | **一致** | 构造器签名与分派完全符合；唯一瑕疵在 decoder 公开 `submit` 包装层对推挽模式仍强制 `blob != NULL && *bytes != 0`（见 §3-A） |
| ② `submit` 双语义 | **大体一致** | push：提交原始数据、指针推进、不足 1 帧返回 `NEED_MORE_DATA`；push-pull：忽略 `blob` 入参、从 `read` 读取**固定窗口**（32K/64K），`*bytes` 的「期望大小」提示实际不参与决策 |
| ③ `finish` 完成 + 可带尾数据 | **大体一致** | push：可带尾数据（decoder 有零填充契约、encoder 在 `PREPARE` 下把整块 blob 当 WAV）；push-pull：`finish` 无 `blob` 形参，驱动 `read` 到 EOF |
| `process`（超出三点设计范围） | 已实现但独立 | 是一套 `APEF` 轻量流协议，推模式专用；旧文档 4.x 已详述，本文不再重复 |
| 测试覆盖 | **部分覆盖** | `decode.random.c` 4 条 batch 解码路径；`encode.random.c` 8 条转换路径 + process roundtrip；均无「只够文件头」等边界用例 |

一句话总结：**三点设计与当前实现整体同向，无结构性偏差；剩余差异集中在 4 个不对称/缺失（§3-A/C/D/G）和 2 个文档级偏差（§3-E/F）。**

---

## 2. 逐条核对

### 2.1 设计点 ①：回调 ⇒ 推挽，否则推

**一致。**

- `mac_encoder_new_full(src, cfg, usd, err)`：`src` 非空 → 创建 `pull` 通道（`mac_encoder_init_pull`），`cfg` 非空直接进 `WORKING`，否则 `PREPARE`；`src` 为空 → 推模式
  - `cmac/libs/srcs/encoder.c:777+`
- `mac_decoder_new_full(src, usd, err)`：`src` 非空 → `mac_decoder_pull_new`（分配 `DEF_DECODE_BUFF_SIZE` 缓冲，`decoder.c:856`、挂载于 `924`）；`src` 为空 → 推模式
  - 缺 `src->read` 时返回 `BAD_PARAMETER`（`cmac/libs/cmac.h` 的 `new_full` 注释已写明）
- 无回调的推模式入口：`mac_encoder_new` / `mac_encoder_new_with_config` / `mac_decoder_new`；带回调的入口：`*_new_full` / `*_new_with_source`
- 分派点：`mac_decoder_finish` 按 `dec->pull` 走 `pull_finish` / `push_finish`（`decoder.c:1014-1016`）；`mac_encoder_submit_frames` 直接走 `enc->submit`（`encoder.c:856-863`）

**已修复（2026-08-06 源文件同步修订）**：`mac_decoder_submit_frames` 包装层已削到 `dec && bytes`（`decoder.c:966`），与 encoder（`encoder.c:863`）对称；`blob`/`*bytes` 强制要求只残留在 `push_finish` 内部（`decoder.c:642`），且新加了 PROCESS 状态护栏（`decoder.c:967`）。

### 2.2 设计点 ②：`submit` 双语义

**大体一致，两处文档级偏差。**

**推模式**（decoder：`decoder.c:563-592`；encoder：`encoder.c:336-355`）：

- 用户数据由 `*blob` 指针推进提交；`*bytes` 入参为可用字节数
- 凑不足一整帧/一块：返回 `false` + `MAC_NEED_MORE_DATA`，且**不推进** `*blob`、不改 `*bytes`
  - `decoder.c:571-574`、`encoder.c:341-344`
- 首次调用自动解析文件头（decoder `PREPARE` → `ensure_ape_parsed`，解析成功即切 `WORKING`；encoder `PREPARE` → `misc_encoder_try_parse_header`，把 WAV 头当作首段数据消费）
  - `decoder.c:584-592`、`encoder.c:366-388`
- 每次至少产 1 帧：decoder 无输出缓冲容量协商，产物进内部 `sink`

**推挽模式**（decoder：`decoder.c:707-752`（working）/ `754-798`（prepare）；encoder：`encoder.c:527-554` / `560-597`）：

- `blob` 入参完全忽略，库从 `pull->src.read(buff, expect, usd)` 读取
- **读取量 = `max(DEF_*_BUFF_SIZE, *bytes)`**：encoder `DEF_ENCODE_BUFF_SIZE = 32768u`（`encoder.c:74`），decoder `DEF_DECODE_BUFF_SIZE = (1 << 16)`（`decoder.c:18`，注释残留「32768u」）；`*bytes` 提示已参与决策（`encoder.c:563`、`decoder.c:758`），但下限仍是固定窗口
  - 与 readme「*bytes 只是期望，不代表实际读取的精确大小」一致；但 readme 的「最少每次 4096 字节」已过时（§3-E）
- `read == 0` 即源结束：置 `DONE` + `submit = submit_finish`，残尾不足一帧时丢弃并报 `EOF`（decoder）或留给 `finish` 处理（encoder）
  - `decoder.c:721-736`、`encoder.c:537-540`
- 首次调用（`PREPARE` 态）内部循环读到解析成功为止，**不对外暴露 `NEED_MORE_DATA`**
  - `decoder.c:754-798`、`encoder.c:560-597`
- 推挽模式永不返回 `NEED_MORE_DATA`（源耗尽直接 `EOF`/`DONE`）

### 2.3 设计点 ③：`finish` 完成 + 可带尾数据

**大体一致，一个契约级差异（§3-F）延续，原 §3-C/G 不对称已修复。**

**推模式 decoder**（`decoder.c:640-689`）：

- 可带尾数据：`blob && bytes && *bytes` 且未 `DONE` 时消费之
  - 若仍在 `PREPARE`，先把 `blob` 当文件头解析（`decoder.c:642-645`）
  - 之后按 `mac_decoder_finish_window_size` 原地解码末段（`decoder.c:647-660`），用 `mac_decoder_last_frame_span` 保证末帧读全（`decoder.c:594-616`）
- **契约差异（§3-F）**：调用方必须先 `memset(0, 已消费前缀)` + `memmove(尾段到基址)`，库才会在 `blob[0..need-1]` 内安全读末帧（`decoder.c:618-627` 注释；测试 `decode.random.c:594-601` 照做）。此契约只写进 `cmac.h` / `design.md`，readme 未提
- 两段式收尾：`finish(output==NULL)` = 查询产物大小并进 `DONE`（`decoder.c:674-680`）；`finish(output!=NULL)` = 空 sink 检查（`decoder.c:682`）→ steal 产物、`submit = push_prepare` + `mac_decoder_reset_core`（`decoder.c:685-688`）

**推模式 encoder**（`encoder.c:389-454`）：

- 可带尾数据：
  - `PREPARE` 状态：整块 `blob` 当「WAV 头 + 体」解析并编码（`encoder.c:423-427` 附近）
  - `WORKING` 状态：`blob` 为 PCM 尾段（不足一块会被压进下一帧）
- 两段式收尾：query → `DONE` + `submit = submit_finish`；steal → 取 builder 产物、回 `PREPARE`

**推挽模式**（decoder `pull_finish`：`decoder.c:800-840`；encoder `pull_finish`：`encoder.c:601-636`）：

- **`finish` 无 `blob` 形参**：尾数据只能来自 `read`，`while (state != DONE) submit(...)` 驱动到源结束
  - `decoder.c:810`、`encoder.c:603`
- encoder 的 <1 帧残尾存于 `pull->prev`，`finish` 最后走 `push_finish` 收掉（`encoder.c:617-625`）
- steal 后复位：decoder `decoder.c:836-839`（`submit = pull_prepare` + `mac_decoder_reset_core`），encoder `encoder.c:629-633` 同理
  - 2026-08-06 修订后 decoder pull 与 push 的 steal/query 复位已**对称**（见 §3-C，原不对称已修复）

---

## 3. 核对中发现的问题清单（只记录，不改码）

- **A.（已修复）decoder 公开 submit 包装层原要求 `blob && bytes && *bytes`**：2026-08-06 源文件修订后已削到 `dec && bytes`（`decoder.c:966`），与 encoder 对称；`push_finish` 内部 `decoder.c:642` 的 `blob && *bytes` 条件仅为「有尾段才消费」的判断，非强制入参
- **B. decoder 的模式护栏改用 state 检查**：`E_DECODER_API_MODE` 仍被注释（`decoder.c:29-32`、`1037-1038`），但 `submit_frames` 已加 `PROCESS` 状态护栏（`decoder.c:967`）、`finish` 同（`decoder.c:1013`）、`process_frames` 自检（`decoder.c:1036`）。与 encoder 的 mode 位方案不同但效果等价；process 后 submit 现在返回显式 `INVALID_OPERATION` 而非 EOF 兜底
- **C.（已修复）decoder pull_finish 复位与 query 不对称**：2026-08-06 修订后 query 路径置 `submit = submit_finish`（`decoder.c:832`）、steal 路径调 `mac_decoder_reset_core`（`decoder.c:838`），与 push 路径（`decoder.c:678`、`decoder.c:687`）对称；`decoder.c:682` 还补了 steal 前 `MAC_ERROR_NO_DATA` 空 sink 检查
- **D. `MAC_NEED_MORE_SPACE` 无错误文案**：`mac_error_init`（`misc.c:354-369`）映射了 `TOO_MUCH_DATA`/`NO_DATA`/`NEED_MORE_DATA`/`EOF`，但**没有** `MAC_NEED_MORE_SPACE` 分支 → 若 Q5 的 process 重设计开始使用它，会落到「Error: unknown」。`MAC_ERROR_NO_DATA` 在 2026-08-06 已补映射（`misc.c:360-362`）
- **E. 推挽读取窗口（部分缓解）**：encoder/decoder 的 pull prepare 已改为 `expect = max(DEF_*_BUFF_SIZE, *bytes)`（`encoder.c:563`、`decoder.c:758`），`*bytes` 提示现在参与读取量决策；但下限仍是 32K/64K 硬编码窗口，readme「最少每次 4096 字节」仍过时
- **F. decoder push finish 零填充契约未进 readme**：直接按 readme 语义传原始缓冲会越界读；契约仅见于 `cmac.h` 与 `design.md`（与 `decoder.c:618-627` 注释一致）
- **G.（已修复）空源错误码不对称**：2026-08-06 修订后 decoder（`decoder.c:796`）与 encoder（`encoder.c:596`）pull prepare 在 `read == 0` 时均返回 `MAC_EOF`
- **H. 澄清（非问题）**：`encode.0.c` / `decode.0.c` 整个文件被 `#ifdef MAC_TEST_WAV` 包裹（该宏未定义），虽然被 `libs/CMakeLists.txt:1` 的 glob 编进工程，但产物是 628B 空对象，与 `encoder.c` / `decoder.c` 的公共符号**不冲突**（2026-08-06 复核 build 目录确认）

---

## 4. 测试覆盖（2026-08-06 复核行号）

### 4.1 `decode.random.c`：仅 4 条 batch 解码路径

| driver | 行号 | 覆盖的设计点 |
| --- | --- | --- |
| `dec_push_submit_driver`（推 submit 分块 + finish 尾数据） | `decode.random.c:549-619`（submit `570`，finish `604`，零填充契约 `594-601`） | ②③（推） |
| `dec_push_finish_driver`（推 finish 整块单发） | `decode.random.c:622-647`（finish `635`） | ③（推） |
| `dec_source_submit_driver`（推挽 submit 至 EOF） | `decode.random.c:650-679`（submit `657`，`NEED_MORE_DATA`/`EOF` 处理 `663-672`） | ②③（推挽） |
| `dec_source_finish_driver`（推挽 finish 单发） | `decode.random.c:682-685` | ③（推挽） |

公共收尾 `dec_finish_steal`：`decode.random.c:513-546`（query finish `517` → `get_format`/`get_frames` `526/532` → steal finish `534`）。

**不覆盖**：decoder process、process/batch 混用、恰好只够文件头的边界、`*bytes=0` / `blob=NULL` 等非法入参。

### 4.2 `encode.random.c`：8 条转换路径 + process roundtrip

- push：`test_convert_push_submit_with_cmac` `1186` / `push_finish` `1199`；wav 变体 `1238` / `1254`
- 推挽：`source_submit` `1212` / `source_finish` `1225`；wav 变体 `1270` / `1286`
- process：`test_convert_process_with_cmac` `1325`（经 `mac_decoder_process_frames` 回环验证）
- usage：`encode.random.c:1825-1837`（`-type 1..9`）

---

## 5. 与 2026-08-05 旧文档的承接

旧文档以「process 目标签名」为基准对比，其中 process 部分（独立 `APEF` 流协议、只支持 push、无 `NEED_MORE_SPACE`、无「只解析头/无输出探测」、decoder 混用隔离不完整）在新三点设计中已**不在范围内**，要点已同步进 `cmac/docs/design.md:139-165`。本文按新基准重写，process 细节不再重复。

旧文档中的 decoder 行号（`decoder.c:1088-1092`、`1127-1169`、`1219-1268` 等）对应更早的工作树，已全部按 2026-08-06 行号更新（见 §2/§3 引用）。

---

## 6. 总结

- **设计点 ①（回调 ⇒ 推挽）**：完全一致
- **设计点 ②（submit 双语义）**：一致，两处文档级偏差（`*bytes` 提示不参与读取量决策；readme「4096」过时）
- **设计点 ③（finish 完成 + 尾数据）**：一致，一个契约级差异（decoder 零填充，§3-F）与三个实现不对称（§3-A/C/G）
- 建议修复优先级：A（API 层行为矛盾，直接影响推挽调用方）> F（越界读安全契约）> C（跨流残留）> D/E/G（文案、文档、错误码细节）
