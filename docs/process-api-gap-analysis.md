# cmac 公开 API 与「流式产物自累积」用法的契合度分析

日期：2026-08-05
目标：评估用户描述的"submit 循环 + 自累积产物"用法能否仅靠现有公开 API
（不解 APE 容器内部细节、不手撕 APEF）落地；列出编码/解码两侧各缺什么。

## 1. 用户期望的用法（目标 API 形态）

```c
/* 解码侧 */
mac_decoder_t* dec = mac_decoder_new();
while (!eof) {
    uint8_t* output = NULL;          /* 调用方期望：本次新增 PCM 的起始位置 */
    uint32_t read = fread(chunk);    /* 任意大小块 */
    if (read && mac_decoder_submit_frames(dec, &chunk, &output, &read, NULL)) {
        /* output..output+read-1 是本次新增 PCM；自己 merge 到总产物 */
        /* chunk 已被推过 consumed 字节，剩下的是未消费尾巴，留给下次 */
    }
}
/* EOF 后再决定要不要调 finish 拿尾巴 / 关流 */
```

```c
/* 编码侧（对称） */
mac_encoder_t* enc = mac_encoder_new();
while (!eof) {
    uint8_t* output = NULL;
    uint32_t read = fread(pcm_chunk);
    if (read && mac_encoder_submit_frames(enc, &pcm_chunk, &output, &read, NULL)) {
        /* output..output+read-1 是本次新增 APE；自己 merge */
    }
}
mac_encoder_finish(enc, ...);   /* 仍需要（flush 容器 / 尾帧） */
```

要点：
- **每次**成功的 submit 都把"本次新增产物"以**原始字节**形式返回；
- 库**不**在内部做长期累积（sink 只作为"本次产物的临时缓冲"，立刻交给调用方）；
- 调用方负责把所有 output 段拼接成完整的 PCM / APE；
- chunk 的未消费部分由调用方保留，无需把已消费字节清零之类的怪约定。

## 2. 现有公开 API 速览

### 2.1 解码

| API | 形态 | 角色 |
|---|---|---|
| `mac_decoder_new()` / `*_new_with_source()` | 构造 push / push-pull | 入口 |
| `mac_decoder_submit_frames(dec, **blob, **pcm, *bytes, *err)` | 主循环 | APE 字节 → PCM |
| `mac_decoder_process_frames(dec, **ape, **pcm, *bytes, *err)` | 备用循环 | APEF 流 → PCM |
| `mac_decoder_finish(dec, *blob, *bytes, **output, *err)` | 收尾 | 取走 sink / 排水 |
| `mac_decoder_get_format()` / `_get_frames()` | 查询 | DONE 态限定 |

### 2.2 编码

| API | 形态 | 角色 |
|---|---|---|
| `mac_encoder_new()` / `*_new_with_source()` / `*_new_with_config()` | 构造 | 入口 |
| `mac_encoder_submit_frames(enc, **pcm, **blob, *bytes, *err)` | 主循环 | PCM → APE |
| `mac_encoder_process_frames(enc, **pcm, **ape, *bytes, *err)` | 备用循环 | PCM → APEF 流 |
| `mac_encoder_finish(enc, *blob, *bytes, **output, *err)` | 收尾 | 取走 APE / 尾帧 |

## 3. 解码侧：能不能用 `submit_frames` 直接满足目标用法？

### 3.1 `submit_frames` 的 `pcm` 参数实际语义

源码（`decoder.c:683` `mac_decoder_push_submit_blocks_working` → `mac_decoder_ape_working`）：

```c
uint8_t* user_out = output ? *output : NULL;
...
if (user_out) {
    /* 直通模式：caller buffer 容量 caller 自管 */
    memcpy(user_out + produced_total, dec->buff, want);
}
else if (...) {
    c_byte_array_append(dec->sink, dec->buff, want);
}
...
if (output && produced_total && !user_out && dec->sink) {
    *output = dec->sink->data + prev;     /* sink 弱指针 */
}
*produced = produced_total;
```

三种行为（实际代码的真相，文档没明说）：

| 用户传 `*pcm` | 行为 | `*pcm` 出参 |
|---|---|---|
| `NULL` | 走 sink：库把 PCM 追加到内部 `dec->sink` | 库把 `*pcm` 改成指向 sink 中本次新增段的起点 |
| 非 NULL | 走直通：库把 PCM memcpy 到用户给的 buffer（`user_out + produced_total`） | **不变**（仍指向调用方原 buffer） |
| NEED_MORE_DATA | 都进入"啥也没产"分支 | 不变 |

**结论**：把"产物交还用户"这件事，库是支持的，但**形态非常隐蔽**：

- 走 sink 时：`*pcm` 是个**弱引用**，下次 submit 可能被 realloc 失效；
  用户必须**立刻** `memcpy` 出来（这一限制文档有写，但写的是"weak pointer into the
  library's PCM sink buffer"，根本没提"非 NULL 就是直通写用户 buffer"这件事）。
- 走直通时：`pcm` 必须是 `const uint8_t*`，且必须**事先分配够大**。
  但 `produced_total` 是几帧 PCM 之和，单帧 ≈ `blocks_per_frame * channels * 2`
  （典型 73728 帧 × 2 ch × 2 B ≈ 295 KB），调用方无法预知本次会产多少帧，
  只能按上限预分配。

### 3.2 与目标用法的差距

| 目标用法 | 现有 API 是否能给 | 备注 |
|---|---|---|
| `pcm` 出参是 `uint8_t*`（可写指针，库赋值为产物起点） | **否**。签名是 `const uint8_t** pcm`，类型对不上；用户写的 `uint8_t**` 传给 `const uint8_t**` 在严格 C 下是 warning | 要么改签名，要么让用户写 `const uint8_t* out = NULL`（语义与"merge output"略拧） |
| 每次成功的 submit 都能拿到**新产物的字节** | **是，但有限制**。要满足：(a) 喂非空块 (`*bytes > 0`)；(b) 接受产物是 sink 弱指针或者要预分配直通 buffer | sink 弱指针的"立刻拷出"负担 |
| EOF 处理（`fread` 返回 0） | **不是用 submit**。需要切到 `mac_decoder_finish`，且**两次**调用（先 query `*bytes`，再 steal `**output`） | 与"循环里 merge output"的节拍不一致 |
| unconsumed 字节管理 | **是**。`*blob` 出参被推进到 consumed 之后；调用方继续往下走就是未消费尾巴 | 工作良好 |
| leftover / `nSeekRemainder` / 跨 submit 帧状态 | **是**。库内部 `dec->ape_leftover` + `mac_decoder_capture_next_leftover` + `mac_frame_decode_skip` 全自动 | 调用方零感知 |
| 输入是完整 .ape 容器（带 MAC/MACF + seek table） | **是**。`mac_decoder_ensure_ape_parsed` 内部 `mac_misc_ape_parse` | OK |
| 输入是裸 APEF 流（APEF header + framed packets） | **否**。这条路径是 `mac_decoder_process_frames`，**且语义与目标不同**——它要 `**pcm` 非 NULL 的 caller buffer，不能传 NULL 拿 sink 弱指针 | 见 §5 |

### 3.3 `pcm` 参数的"语义没说清"是设计缺陷

文档（`cmac.h:566`）写的是：
> optional output pointer (when non-NULL and the call succeeds, set to a
> weak pointer into the library's PCM sink buffer; copy out before the
> next call, since the sink may be reallocated).

但代码（见 §3.1）实际是把"非 NULL"当作"caller 直通 buffer"。也就是说：

- 文档承诺：传非 NULL → 拿到弱指针；
- 实际行为：传非 NULL → 库把 PCM 写进 caller buffer，不修改 `*pcm`。

这是一个会咬人的不一致：用户照文档写
`const uint8_t* pcm = NULL; ... &pcm ...`，能工作但每次都要拷；
照"实际行为"写 `uint8_t buf[...]; &buf`（前提是把签名放宽），能省一次拷贝但文档说不是这么用的。

**缺口 A**：把 `pcm` 出参的"三种模式 + 生命周期 + 直通容量契约"写成可执行文档，
或干脆拆成两个独立参数（`pcm_buf` 容量入、`pcm_ptr` 产物出）。

### 3.4 sink 的"交还时机"过于隐式

现在的模式是"调用方传 NULL 拿弱指针，调用方传 buf 拿直通"，靠 `*pcm` 是不是 NULL 区分。
用户期望的"产物以字节流形式交还"实际上**要求**库不要长期持有 sink，否则调用方
合并到总产物时还得记得"先 memcpy 再写"。**缺口 B**：sink 模式应该把字节**移动**
或**拷贝**给调用方（move-out / copy-out），而不是只给一个会被下次 submit 覆盖的
弱指针。

或者，更激进一点：干脆让 sink 模式与直通模式等价——内部统一"先拷贝到调用方传入
的 buffer；调用方没传 buffer 时内部 malloc 一块交出所有权"。这就是用户描述的
process 路径的设计意图，但当前把它做成了另一条**独立** API（`process_frames`）
而不是 submit_frames 的可选项，详见 §5。

## 4. 编码侧：能不能用 `submit_frames` 直接满足目标用法？

### 4.1 `mac_encoder_submit_frames` 的 `blob` 参数

源码（`encoder.c:856` 公开壳子，分发到 `dec->submit`）：

```c
bool MAC_API mac_encoder_submit_frames(mac_encoder_t* enc,
    uint8_t** pcm, const uint8_t** blob, uint32_t* bytes, mac_error_t** err);
```

文档（`cmac.h:421`）写的是：
> optional: when non-NULL and the call succeeds, weak pointer into the
> encoder's internal sink at the start of the bytes appended by this call.

实际行为：**永远走 sink**（不像解码器有直通模式）。`*blob` 出参指向内部 sink
本次新增段的起点，下次 submit 可能被 realloc 失效。

### 4.2 与目标用法的差距

| 目标用法 | 现有 API 是否能给 | 备注 |
|---|---|---|
| 每次成功的 submit 都能拿到**新产物的 APE 字节** | **是，但有保留**。产物是 sink 弱指针 | 同 §3.2 第 2 行 |
| EOF（喂空 PCM 也能拿尾巴） | **不是用 submit**。必须切到 `mac_encoder_finish`，且 APE 容器的头/尾是 finish 阶段才补齐的，submit 阶段给的"产物"是裸帧 bytes | 调用方得知道"前面 merge 的东西不是完整 .ape 文件，finish 后还要拼" |
| 输入是裸 PCM16 字节 | **是** | OK |
| 输入是 WAV 字节流（编码器首次 submit 探测头） | **是** | OK，但 sink 仍是弱指针 |
| 输入是裸 PCM 但带 PCM 头（`mac_encoder_new_with_config`） | **是** | OK |

### 4.3 APE 容器头 / seek table 是 submit 看不到的

`mac_encoder_submit_frames` 写进 sink 的不是完整 APE 容器——DESCRIPTOR、HEADER、
SEEK TABLE 都是 `mac_encoder_finish`（更具体说是 `mac_misc_ape_builder_finalize`）
阶段在 sink 前面 prepend/append 的。调用方如果在循环里 merge blob，写盘时还得
回头处理这件事。

`mac_encoder_process_frames`（APEF 流路径）绕过了这个问题：第一次调用写 APEF
header + framed packet，**不依赖** APE 容器的 builder，所以产物是**自包含的**
APEF 流字节——这正是用户期望"submit 循环里 merge output"时希望拿到的形态。

**缺口 C**：编码器缺一个"在 submit 路径上不依赖 ape_builder、产物形态与
process_frames 对称（caller-owned buffer 写出）"的选项。或者反过来：让
`process_frames` 把容器头/尾的拼接也归并进来（编码侧就完全对称了）。

## 5. `process_frames` 为什么不能直接复用为"submit 的另一种模式"

按 `cmac.h:589-609`：

> Streaming decode of the lightweight `APEF` process stream produced by
> `mac_encoder_process_frames()` — **not** of full `.ape` containers.

它的输入不是 .ape 容器（`MAC `/`MACF` + seek table），而是：
- APEF 流：`[APEF 4B][channels u32][sample_rate u32][block_align u32][samples_per_block u32]` (20B)
- 包：`[frame_bytes u32][pcm_frames u32][frame_body bytes]`

它的输出约束：

```c
mac_return_error_if_fail(dec && ape && *ape && pcm && *pcm && bytes && *bytes, ...);
```

`*pcm` 必须**非 NULL**——caller 必须**事先**给出 PCM 缓冲，且容量必须**足够**
装下本次能解出的所有 PCM。`*bytes` 出参是"写出的 PCM 字节数"。

对应编码器 `mac_encoder_process_frames`：

```c
mac_return_error_if_fail(enc && pcm && *pcm && ape && *ape && bytes && *bytes, ...);
```

同样**强制** caller 同时持有 input buffer 和 output buffer，且 input 必须是
APEF 流而非 .ape。

也就是说：

- 编码器的 `process_frames` 已经完美符合"submit 循环 + 自累积"形态，只是输入
  不是 .ape、APE 容器封装不归它管；
- 解码器的 `process_frames` 也符合目标形态，但**输入是 APEF 流**而非 .ape；
  测试集里目前**没有 APEF 流文件**（`3rd Party/` 全是完整 .ape 容器）。

**缺口 D**：解码器的 `submit_frames` 没有"直通写 caller buffer + 走 sink 拿
弱指针"之外的第三档——`process_frames` 才是直通档，但**只接受 APEF 流**。
要让 `submit_frames` 也支持 caller 直通、产物可 stream-out（与编码器
`process_frames` 对称），需要把"直通档"做出来。

## 6. EOF / "喂 0 字节" 的尴尬

`mac_decoder_submit_frames` 与 `mac_encoder_submit_frames` 都强制 `*bytes > 0`：

```c
mac_return_error_if_fail(dec && blob && bytes && *bytes, ...);  // MAC_ERROR_BAD_PARAMETER
mac_return_error_if_fail(enc && bytes, ...);
```

调用方不能在循环里"喂 0 字节当哨兵"。EOF 必须显式跳出循环再走 `finish`。
而且 `finish` 的语义对调用方是两步：

```c
mac_decoder_finish(dec, NULL, &n, NULL, &err);   /* 第 1 次：拿 PCM 字节数 */
mac_decoder_finish(dec, NULL, &n, &pcm, &err);   /* 第 2 次：偷走 sink */
```

**缺口 E**：要么把 `submit_frames` 改成允许 `*bytes == 0`（此时仅 flush 内部
state，不读输入），要么把"取走 sink"做成不依赖两次调用的单步 API
（参见 `docs/api-decoder-config-rework.md` 与 `docs/mac_decoder2_api_design.md`
的 `take_pcm` 建议——这与用户期望的"循环里 merge output"是对偶的）。

## 7. 总结：缺什么、按什么优先级补

按用户描述的"submit 循环 + 自累积产物"目标，**当前公开 API 还不完全够用**，
缺的是把"process 路径的设计意图"合并进 submit 路径，而不是再开第三条 API。
建议顺序：

1. **D（最高）**：让 `mac_decoder_submit_frames` 支持 caller 直通模式（与编码器
   `process_frames` 对称），签名放宽到允许 `uint8_t** pcm` 或者新增
   `out_buf` / `out_capacity` 参数。这一项不开，下面 2/3/4 的体验就永远是
   "喂一段 .ape → 必须 finish 两次" 的别扭节奏。
2. **E**：解 `*bytes > 0` 的硬约束，让循环里能以 `*bytes = 0` 作为"flush
   当前残留"哨兵；或者新增 `submit_eof()` / `flush()` 这种语义明确的 API。
3. **B**：sink 模式把"产物交还"做成 copy-out 或 move-out，不要再让调用方
   "猜 `*pcm` 是不是被改写过、是不是会被下次 submit 覆盖"。
4. **A**：把 `pcm` 出参三种模式（NULL sink / 非 NULL 直通 / NEED_MORE 不变）
   写到 doxygen 里，并明示"直通模式的 caller buffer 至少要装下 `N` 帧 PCM"
   的契约（`N` 是 `blocks_per_frame`，API 层应允许通过 `mac_decoder_get_args`
   拿到，**这条已经存在但与 submit 的直通契约没串起来**）。
5. **C**：编码器 `submit_frames` 与 `process_frames` 的产物形态不一致——
   submit 是 sink 弱指针、process 是 caller 直通。如果"自累积产物"是目标，
   编码器这边也需要同样的对称改造（让 submit 也支持 caller 直通）。
6. 测试侧：如果上面 1-5 都做完，`tools/decode.random.c` 只需要新增"直通
   caller PCM buffer + 不依赖 finish 拿产物"的 driver 即可，**不需要任何
   ape → apef 转码逻辑**——这正是用户期望的工具侧不泄漏容器细节。

## 8. 附：当前 API 与目标用法的兼容性矩阵

| 用户期望的行为 | `decoder_submit_frames` 现状 | `encoder_submit_frames` 现状 | 备注 |
|---|---|---|---|
| `**output` 出参每次拿到产物 | 仅 sink 弱指针（NULL 路径） | 仅 sink 弱指针 | 缺 caller 直通 |
| 输出可以"拿到即合并到总产物" | 必须 memcpy，sink 会被 realloc | 必须 memcpy | 缺 copy-out |
| `*bytes == 0` 触发 flush | 报 BAD_PARAMETER | 报 BAD_PARAMETER | 缺 flush 哨兵 |
| EOF 后拿尾巴 | `finish × 2`（query → steal） | `finish × 2`（query → steal） | 与循环节拍不一致 |
| 未消费字节自动留尾 | OK（`*blob` 推进） | OK（`*pcm` 推进） | OK |
| caller 自定义输出 buffer | **仅 process_frames 支持** | **仅 process_frames 支持** | submit 路径缺 |
| 跨 submit 帧状态 / leftover | OK（库内部） | OK（库内部） | OK |
| 容器解析 | OK（首 submit 自动） | OK（首 submit 自动，或 config 跳过） | OK |


请帮忙检查现在库的设计是否和下面描述的相同，写一个文档描述差异：
解码：
用户通过 mac_decoder_new 创建“推”模式或 mac_decoder_new_with_source 创建“推挽”模式的解码器实例
解码器有 prepare / working 两种状态，刚创建时是 prepare 状态
在“推”模式下用户通过 mac_decoder_submit_frames 提交原始数据。参数 *blob 是原始数据，*bytes 是原始数据的大小
函数只会编码完整 1 帧的数据。prepare 模式下此函数会先尝试解析文件头，解析成功后进入 working 并尝试解码（问题：如果提供的数据刚好足够解析文件头，进入 working 后没有多余的数据会怎样？）
如果函数成功，*blob 会推进已消费的大小，*bytes 改为此次调用的产物的大小。产物缓存在库内部 sink 中。特别地，如果用户提供了 pcm, 会修改 *pcm 指向此次产物。这个是弱指针，这是方便用户想要立刻消费产物的设计

用户调用 mac_decoder_finish 表示已提供所有数据，解码完成。
用户在调用此函数时可以通过 blob 和 *bytes 提供最后剩余的数据。如果未提供 output 参数，此函数会将解码器状态切换到 done 后续将不能再调用 mac_decoder_submit_frames 或带 blob/*bytes 参数的 mac_decoder_finish
如果提供了 output 参数，将通过此参数返回 sink 中的数据，然后重置解码器状态
用户还可以通过 mac_decoder_finish 一次性提供所有所有数据

编码：
对于编码，用户可以通过 mac_encoder_new_with_config 在创建编码器时额外提供输入流的信息，这会让编码直接进入 working 状态，其它同上

@cmac/tools/decode.random.c 和 encode.random.c 是测试程序，应该已经覆盖上面描述的所有情况

新的 process 模式
对于用户想要立刻消费产物的情况，例如播放器，用户可以通过 submit 的 pcm 弱指针拿到产物然后播放。
然而在此场景下 sink 中数据用户实际上不会使用，这会导致随着播放的持续占用越来越多的内存
mac_decoder_process_frames 是为这种场景设计的，它的产物不会缓存到 sink 中，所以它不能和上面的 submit/finish 混用
1 有专门的 process 状态用于识别模式
2 用户只能在 prepare 状态下调用，通常是创建编码/解码器后首次调用。混合调用 process 和 submit/finish 返回错误
3 todo：这个函数的参数语义可能需要重新设计，我倾向于：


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

编码器的逻辑类似


当前库的设计是库内部有一个 sink 保存产物, submit + finish 这个路径产生的产物会缓存在这个 sink 里面。 process 的设计就是不用这个 sink， 每次生成的产物直接返回给用户。用户期望的使用方式是：

mac_decoder_t* dec = mac_decoder_new();
uint8_t* pcm = NULL;
uint32_t total = 0;
while (!eof) {
   uint8_t* output = NULL;
   uint
   if (!mac_decoder_submit_frames(dec, ))
}