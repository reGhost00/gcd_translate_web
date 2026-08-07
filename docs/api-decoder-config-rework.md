# 解码器 `mac_decoder_new_with_config` 重设计：对照上游 + 与编码器对称方案

> 2026-08-03。结论：**解码端“已知格式”构造成分应做减法**。`mac_decoder_new_with_config`
> （`mac_decoder_new_full` 的 `fmt` 参数）目前既不能跳过容器解析，又逼用户先去
> “解码”头一次，还泄漏 `mac_ape_info_t` 内部成员。推荐改成与编码镜像的
> “两次 finish + `get_format`”流程，并把 `mac_ape_info_t` 收敛为库私有。
>
> **状态：已实现（2026-08-03）** —— 阶段 B + C 完成，见 §3.6。

---

## TL;DR

- **上游 MAC SDK**：解码端创建 `IAPEDecompress` 时**不需要**任何 PCM 格式参数——
  格式、帧数、时长全部由容器自带，用 `GetInfo(APE_DECOMPRESS_FIELDS)` 查询；
  只有**编码**端 `IAPECompress::Start(..., pwfeInput)` 才必须提供输入格式
  （那是编码器的输入，用户本来就知道）。
- **cmac 现状**：`mac_decoder_new_with_config(fmt)` 给 `fmt` 只做两件事：
  1. 预分配 `dec->allocated`（decoder.c:1091）；
  2. 首次 submit 时“跳过 PREPARE”。但 `mac_decoder_ensure_ape_parsed` 在
     working/pull 路径仍会被无条件调用（decoder.c:703、897、970），
     **容器解析一个也省不掉**。
- **后果**：用户要得到这个 `fmt`，必须先 `mac_misc_ape_parse` —— 等于让用户先做
  一次“解码头部”，与库的初衷相悖；`mac_ape_info_t.seek_table[]`、
  `seek_table64[]`、`*_offset`、descriptor 尺寸、MD5 等 20 个字段全是内部细节，
  却不必要地暴露在公开头里。
- **推荐方案（与编码镜像）**：删掉/停用 `mac_decoder_new_with_config` 与
  `new_full` 的 `fmt` 参数；用户只需：
  1. `mac_decoder_new()` / `mac_decoder_new_with_source()`
  2. `submit_frames` 喂数据
  3. `mac_decoder_finish(dec, blob, &n, NULL, &err)` 查大小（第 1 次，不含
     output）
  4. `mac_decoder_get_format(dec, &fmt, &err)` 取 wave 信息
  5. `mac_decoder_finish(dec, NULL, &n, &pcm, &err)` 取走产物
  与编码器的 `finish` 两次调用完全同构。

---

## 1. 上游处理方式（Monkey's Audio SDK）

参考 https://github.com/fernandotcl/monkeys-audio （MACLib.h）、
官方 SDK `developers.html`。

### 1.1 解码端：绝不问格式

```cpp
IAPEDecompress* dec = CreateIAPEDecompress(file /* 或 memory */);
// 格式、长度、块数全部从容器内读出，用户不问：
dec->GetInfo(APE_INFO_TOTAL_BLOCKS);       // 总 block 数
dec->GetInfo(APE_INFO_SAMPLE_RATE);        // 采样率
...
dec->GetInfo(APE_INFO_WAVEFORMATEX, &wfe); // 或直接的 WAVEFORMATEX 输出
// 流式取 PCM：
while (n > 0) {
    int got = dec->GetData(tmp, n /*blocks*/);  // 回到调用方 buffer
    n -= got;
}
dec->Seek(nBlock);   // 块级跳转（OOP 定位）
```

关键点：
- **创建时零格式输入**。`APEInfo` 在内部解析 `APE_HEADER + SEEK TABLE`，
  解码器需要的一切都从容器来。
- 查询字段用整型枚举（`APE_DECOMPRESS_*`），返回 `intptr_t` 或写
  `WAVEFORMATEX`；没有向用户暴露“布局 struct”。
- **解码是“流式 pull”**：`GetData` 每调用产出 ≤n 块，用户循环到 0。
 内部管理所有缓冲（“the SDK manages all buffering so you don't have to”）。

### 1.2 编码端才要格式

```cpp
IAPECompress *enc = CreateIAPECompress();
enc->Start(filename, &wfe /* 输入 PCM 格式，必需 */, nMaxBytes, level, ...);
enc->AddData(pcm, nBytes);
enc->Finish(...);
```

- 因为编码时用户是“数据的生产者”，`WAVEFORMATEX` 是**既有事实**，不是从
  某个容器里反推的，所以必须显式给定。
- 这就是**非对称的本质**：
  - 编码：格式 = 输入属性，创建时已知。
  - 解码：格式 = 容器属性，创建时未知、且可通过容器获得。

### 1.3 上游对 cmac 的启示

| | 上游 | cmac 解码现状 | 评价 |
|---|---|---|---|
| 创建解码器需格式 | 否 | `new_with_config(fmt)` 需要 | **多余** |
| 格式从哪来 | 容器内（内部）| 用户必须 `mac_misc_ape_parse` 预解析出 fmt | **本末倒置** |
| 容器解析是否可省 | 不可省（内部统一做） | fmt 参数提供后“貌似可省”，实际仍 parse | 误导 |
| 内部信息是否公开 | 否（枚举查询） | `mac_ape_info_t` 全量公开 | 泄漏内部细节 |
| 产物流式/批式 | 批量+流式 | submit/finish | 一致（见下） |

---

## 2. 现状分析：`mac_decoder_new_with_config` 为什么不合适

### 2.1 提供的 `fmt` 其实省不掉任何解析

`decoder.c` 三处起始路径都会解析容器：

- `mac_decoder_push_submit_blocks_working` L705-710：fmt-preset push 在
  working 起点补 `ensure_ape_parsed`。
- `mac_decoder_pull_submit_blocks_working` L974-989：pull + fmt preset 首轮
  也补解析。
- `mac_decoder_finish`（blob 收尾、pull drain）均已统一走 `ensure_ape_parsed`。

所以 `fmt` 只决定 **“先配 PREPARE 还是直接 WORKING”**，但 workflow 里解析
不可跳过。用用户的话说：“提供了信息后仍必须探测 SEEK TABLE/HEADER”。

### 2.2 用户被迫先“解码”

要拿到 `fmt`（个数字/sample rate/位深/每帧块数）就不让用户调一个
“查看文件头”的接口，而是让他=
```c
mac_ape_info_t info;
mac_misc_ape_parse(blob, len, &info, &err);   // 先手动解析
mac_wavefmt_t fmt;
mac_misc_ape_info_to_wavefmt(&info, &fmt);     // 再转换
mac_decoder_t *dec = mac_decoder_new_with_config(&fmt, &err);
mac_ape_info_free(&info);
```
这一链条有 --- 个矛盾：**让用户在“使用编解码库解码”之前，自己实现了
“解码容器头部”**。这恰恰是库该做而用户不该碰的工作。

### 2.3 `mac_ape_info_t` 公开成员大部分无意义

`cmac.h:691-726` 当前公开 30 个字段：`seek_table64`、`seek_table`、
`descriptor_offset/header_offset/seek_table_offset/...`、`md5[16]`、
`compression_level/format_flags`、`frames_offset/frames_bytes` 等。
这些只有库内部（decoder.c 的 `frame_span/分析/seek`）需要，用户拿不到
“我会用它”，只会把 API 平面变复杂，还会诱使用户绕过正常解码器去手搓容器。

---

## 3. 推荐方案：与编码端镜像的“两次 finish + get_format”

### 3.1 原则

> **两条原则：**
> 1. “已知格式”只属于**编码输入**；解码输出格式一律从容器自动获得，
>    用户通过 `get_format` 查询。
> 2. 公开 API 面应将 容器内部细节 收敛：“库内部非公开”的信息进 private，
>    只把 “**波格式 → wavefmt + 总 PCM 帧数**”这个概念对外。

### 3.2 目标形态（编码 / 解码对照）

| 能力 | 编码器 | 解码器（新） | 现状（解码器） |
|---|---|---|---|
| 自动探测 | `mac_encoder_new()`（WAV 头） | `mac_decoder_new()`（APE 头） | 已有 |
| 带源 | `new_with_source(src)` | `new_with_source(src)` | 已有 |
| 已知格式 | `new_with_config(cfg)`（必需） | **无对应**（应为：无；格式从容器来） | 有 `new_with_config(fmt)` ← 待移除语义 |
| 问格式 | `get_format(enc,&fmt)` | **`get_format(dec,&fmt)`** | 已有 |
| disclaim 尺寸 | `get_total(enc, ...)` | `get_total_pcm_frames(dec, ...)`（新） | 无独立接口 |
| 完成 2 次 | `finish(.,NULL,&n,NULL)` → `finish(.,NULL,&n,&ape)` | `finish(.,blob,&n,NULL)` → `finish(.,NULL,&n,&pcm)` | 已这样工作 |
| 内部结构 | 无 | 无公开 | `mac_ape_info_t` 公开 |

### 3.3 建议的最终调用方式（解码）

```c
mac_decoder_t *dec = mac_decoder_new();            // 或 new_with_source
// …… submit_frames 喂入 APE（可循环）……
mac_wavefmt_t fmt;
mac_encoder_get?  取总数先 get_format：
mac_decoder_get_format(dec, &fmt, &err);           // 现在肯定可用（容器已解析）

uint32_t n = 0;
mac_decoder_finish(dec, tail, &n, NULL, &err);     // 第 1 次：查询总 PCM 字节数
mac_decoder_finish(dec, NULL, &n, (uint8_t**)&pcm, &err);  // 第 2 次：取走
mac_decoder_free(dec);
```

与 `dec_finish_steal`（`decode.random.c:538-569`）已实现的当属同构 ——
`decode.random.c` 的 `-type 2/4/6/8` 已经用“两次 finish”并 `PCM MATCH`，
证明此模式已在当前库内可行。

### 3.4 需要做的代码改动（建议分阶段）

1. **判定阶段 A（纯文档/兼容）**：
   - 在 `cmac.h` 标记 `mac_decoder_new_with_config` 与 `new_full` 的
     `fmt` 参数为 deprecated（`@deprecated`），文档说明“不提供格式，
     用 `new()` + 自动解析；若只想校验请注意它的寻址不是可信源”。
   - `mac_ape_info_t` 注释补“内部结构”。
2. **阶段 B（推荐）**：
   - 增加 `mac_decoder_get_total_pcm_frames(dec, &b)`（或并入一个
     `mac_decoder_info_t`：`{ mac_wavefmt_t w; uint64_t total_pcm_frames; }`）。
   - `mac_ape_info_t` / `mac_misc_ape_parse` / `get_frame` 标记为
     “advanced internal”（从公开文档降级，保留对兼容）或迁移到
     `srcs/` 内部头。
   - 工具 `decode.random.c` 的 `5-8` 通道去掉 fmt 前置（改为用 `new()`），
     验证 8/8 仍 `PCM MATCH`（预期保持，因为 5-8 当前也是先 parse 出 fmt）。
3. **阶段 C（可选强拆）**：
   - 删除 `mac_decoder_new_with_config`；`new_full` 保留但 `fmt` 改为
     `NULL` / 丢弃。

### 3.5 为什么“两次 finish”对称且本质更好

- 与编码 `mac_encoder_finish` 两遍（先查大小，再 `tool` 取）语义完全对称：
  编码“刷 APE”，解码“刷 PCM”，编码帧。/解码帧数目同样都交给 finish 决定。
- 用户不需要在“创建”时刻知道格式 —— 解两次，变量一生只有 `new()` 一个，
  破框复杂度 = 为“过早地知道格式”而创建的 `with_config` 分支。
- `get_format` 在 `finish` 第 1 次后必然有效（容器已解析），所以
  “获取产物前先问格式”的顺序天然成立。

### 3.6 实现记录（2026-08-03）

按 §3.4 阶段 B + C 完成：

- **cmac.h**：
  - `mac_decoder_new_full(const mac_data_source_t* src, void* usd, mac_error_t** err)`
    —— `fmt` 参数删除。
  - `mac_decoder_new_with_config` 移入 `#ifdef _old` 并标 deprecated（旧 fmt-preset
    路径仅对照用，不参与发布构建）。
  - 新增 `mac_decoder_get_frames(dec, uint64_t* frames, err)`。
  - `mac_decoder_get_format` 文档改为 **DONE 态限定**（两次 finish 之间可调）。
  - 容器 section（`mac_ape_info_t` 及 `mac_misc_ape_parse`/`get_frame`/
    `ape_info_free`/`to_wavefmt`/`md5_recompute`）整体移入 `#ifdef _old`；
    声明迁至 `srcs/misc.h` `#pragma region ape_container_internal` 作库内部使用。
- **srcs/misc.h**：新增 `ape_container_internal` region（`mac_ape_info_t` 完整
  定义 + 5 个函数声明）；实现仍在 `srcs/codec.c` 未迁移。
- **decoder.c**：
  - 构造函数/init 区（L1120-1322）双份：`#ifdef _old` 保留旧 fmt-preset 版本；
    `#else` 新版本无 `fmt`，一律 `submit = *_prepare`、`state = PREPARE`、
    `allocated = DEF_DECODE_BUFF_SIZE`。
  - push/pull working：`#ifdef _old` 保留旧路径；`#else` 新路径开头
    `!dec->ape_parsed` 报 `MAC_ERROR_INVALID_OPERATION`（正常不可达，容器只在
    prepare/finish 整流时解析一次）。
  - `mac_decoder_get_format` 增加 DONE 态门控；新增 `mac_decoder_get_frames`
    （同门控，返回 `wave.total_pcm_frames`）。
- **decode.random.c**：删除 `parse_ape_format`；`dec_finish_steal` 增加
  `mac_decoder_get_frames` 查询；`-type 5/6` 用 `mac_decoder_new()`、
  `-type 7/8` 用 `mac_decoder_new_full(&ds, &bs, NULL)`；帮助文本更新。
- **回归（2026-08-03）**：
  - `e2e_out.ape`（220500 帧 44100 Hz 2ch）`-type 1..8` 全部 `PCM MATCH`，无泄漏。
  - `3rd Party/` 现代容器样本（hero、Concerto 05/08）各型 `PCM MATCH`。
  - Eagles/Carpenters/Despacito 失败为既有 v3.9x 变体问题（§6），新旧通道
    行为一致，非本次回归。

---

## 4. 对照表（一个 CR 可读的完整 diff）

| 维度 | 旧 | 新（目标） |
|---|---|---|
| 解码器创建已知格式的入口 | `mac_decoder_new_with_config(const mac_wavefmt_t*, ...)` | 删除或 deprecated |
| 格式获取 | `mac_misc_ape_parse` + `.........：to_wavefmt` | `mac_decoder_get_format`（容器自动解） |
| 公共容器结构体 | `mac_ape_info_t` 全量公开 | 仅 `mac_decoder_info_t`（wavefmt+total）公开 |
| finish 次数 | 1 | 2（与编码一致） |
| 解码 4 型 | 5-8 需预 parse | 5-8 用 `new`，同样可跑 |

---

## 5. 兼容性与迁移

1. **兼容期**保留 `mac_decoder_new_with_config` 实现，但语义改为兼容垫片：
   - `fmt` 仅当“非空”时用其 `samples_per_block` 预分配 & 校验，
     其余一律与 `new` 相同（仍在首次 submit 自动解析容器）。
   - 不引入 fmt 时无损失。
2. **文档**：`docs/API_DESIGN` 及 `cmac/docs/design.md` 增加“格式从容器
   自动获取”的引导 —— 删掉“以 config 跳过容器解析”的错误预期
   （design.md 提到 `new_with_config` 语义是“跳过探测”曾被误导）。
3. **工具回归**：`decode_random -type 1..8` 期望 8/8 仍 `PCM MATCH`，
   无 `Memory leak`。

---

## 6. 尚未解决/待定项

- ~~**`get_format` 目前返回 `MAC_ERROR_INVALID_OPERATION` 当容器未解析时*~~
  ~~依然位为 give，属阶段 B 一起澄清~~ —— **已定**：`get_format`/`get_frames`
  仅在 `E_DECODER_STATE_DONE`（两次 finish 之间）可调，其余状态返回
  `MAC_ERROR_INVALID_OPERATION`，与编码器 `get_format` 对称；文档已写入 cmac.h。
- `mac_decoder_get_total_pcm_frames` 的加入是否也要 `get_total_frames`？
  公开面平衡即可。 —— **已实现**为 `mac_decoder_get_frames`（返回
  `wave.total_pcm_frames`）；未再加 get_total_frames。
- 旧容器（`v3.9x` 变体）解析失败问题与本次无关（见
  `docs/bug-decoder-…`第 6 节）；新的 `mac_decoder_info` 口也不应改变那行为。

---

## 7. 参考

- cmac 公开头：`cmac/libs/cmac.h`（decoder 490-621；`mac_ape_info_t` 691-726）
- 实现：`cmac/libs/srcs/decoder.c`（init L1079-1141；working L700- / 855-1003）
- 工具已实现的两次 finish 样例：`cmac/tools/decode.random.c:538-569`
  （`dec_finish_steal`），`-type 2/4/6/8` 已在用并 `PCM MATCH`。
- 上游 SDK 参考：`monkeysaudio.com/developers.html`；
  `MACLib/lib_ape.h`（DECOMPRESS_* 字段）；`APESimple.cs`（GetData 循环）。