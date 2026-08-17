# 编码器 config 分阶 + convert 按 range 并行

> 回答 `docs/todo.md` 两条：
> 1. 只想设压缩等级、PCM 未知时，为什么 `cfg != NULL` 会直接 WORKING 并失败，怎么拆。
> 2. `mac_encoder_convert` 能否基于推挽 `process`、按总帧数切 range 并行；合不合理、缺什么、上游怎么做。

相关代码：`cmac/libs/srcs/encoder.c`、`cmac/libs/cmac.h`、`cmac/libs/srcs/misc.c`、`Source/MACLib/MACLib.cpp`、`Source/MACLib/APECompressCreate.cpp`。
并行总策略见 `docs/upstream-gap-simd-and-mt.md` §3.3 方案 A；本文只谈 **当前代码能否落地** 和 **该怎么改**。

---

## 1. Config：等级与 PCM 必须解耦

### 1.1 现状

`mac_encoder_init_core`（`encoder.c:977`）把 `cfg` 当成布尔开关：

| 入参 | 状态 | 后果 |
|---|---|---|
| `cfg == NULL` | PREPARE | 首次 submit/process 探测 WAV；`compression_level` 恒为 0 → 运行时落到 NORMAL |
| `cfg != NULL` | **立刻 WORKING** | `mac_encoder_init_config` 强制校验 PCM；失败则构造失败 |

`init_config`（`encoder.c:933`）硬性要求：

- `pcm_format.format == PCM`
- `channels != 0`、`samples_per_sec != 0`
- `bits_per_sample != 0`（否则 `storage == 0`）
- `block_align` / `avg_bytes_per_sec` 要么为 0（按 s16 推导），要么必须等于推导值

WORKING 后 `push_submit_blocks_working`（`encoder.c:358`）还要求 `block_align && samples_per_block`，否则 `INVALID_OPERATION`。

因此「只填 `level = HIGH`、其余清零」会在构造期失败；即便绕过校验进入 WORKING，输入也会被当成裸 PCM，WAV 头被当采样。

`cfg->level` 其实已经拷到独立字段 `enc->compression_level`（`encoder.c:984`），后面再也没读 `enc->cfg.level`。等级和 PCM **数据上已经分开，状态机没有分开**。

没有 `mac_encoder_set_level`。`mac_encoder_new()` 无法选 EXTRA/INSANE。测试只能拼一份完整 PCM config（`encode.random.c:753`）。

### 1.2 上游怎么拆

上游 **没有** `mac_encoder_config_t`，是两层 API：

| 层 | API | 用户给什么 | PCM 从哪来 |
|---|---|---|---|
| 文件级 | `CompressFileW2(path, nCompressionLevel, …)` | **只有等级** | `CInputSource` 打开文件后填 `WAVEFORMATEX` |
| 流级 | `IAPECompress::Start(wfe, nCompressionLevel, …)` | 等级 **+ 完整 PCM** | 调用方必须给 `WAVEFORMATEX` |

`blocks_per_frame` 不让用户设，由等级推导（`APECompressCreate.cpp:77-81`）：FAST/NORMAL/HIGH = 73728，EXTRA ×4，INSANE ×16。cmac 的 `mac_frame_blocks_per_frame()`（`frames.c:25`）已经写了同一公式，**编码器 init 从未调用**——`samples_per_block` 缺省永远是 73728。

`mac_encoder_convert(path, level)` 对应上游文件级；`mac_encoder_new_with_config(cfg)` 对应流级 `Start`。现在两层挤在同一个 `if (cfg)` 里。

### 1.3 推荐改法：PCM 完备才进 WORKING

不要新状态。PREPARE 已经是「PCM 未决」。把 `cfg` 拆成两档旋钮：

```
pcm_ready(fmt) =
    fmt.format == PCM
    && fmt.channels
    && fmt.samples_per_sec
    && fmt.bits_per_sample
```

```
init_core(enc, cfg):
    if (!cfg):
        samples_per_block = 73728
        state = PREPARE
        return
    enc.compression_level = cfg.level          # 0 → 稍后 NORMAL
    enc.cfg = *cfg
    if (!enc.cfg.samples_per_block)
        enc.cfg.samples_per_block = mac_frame_blocks_per_frame(level)
    if (pcm_ready(cfg.pcm_format)):
        init_config(...)                       # 现有严格校验
        state = WORKING
    else:
        # 只收下 level / 可选 samples_per_block；PCM 留给探测
        state = PREPARE
```

构造后的 handle 跟状态走，不跟 `cfg` 指针走：

- PREPARE → `*_submit_blocks_prepare` / process prepare（探 WAV）
- WORKING → `*_submit_blocks_working`（裸 PCM，不探头）

`mac_encoder_new_with_config(&(mac_encoder_config_t){ .level = HIGH })` 于是合法：停在 PREPARE，第一次喂 WAV 时带上 HIGH。

可选再加 `mac_encoder_set_level(enc, level)`，仅 PREPARE 可调，给 `new()` 之后补等级。不是必须，partial config 已经覆盖 convert。

### 1.4 必须顺手修的三处

1. **`mac_encoder_process_frames` 入口**（`encoder.c:1204`）  
   `enc->state && state != PROCESS` 会把 WORKING 直接打成 `INVALID_OPERATION`。  
   prepare 函数已经写了「WORKING 则跳过探头、只写 APEF 头」（`encoder.c:790, 902`），注释也说 PREPARE/**WORKING** → prepare，但公开门禁没放行。  
   convert 工人是「PCM 已知 + process 一段 range」，必须走这条。改成：

   ```
   PREPARE | WORKING → prepare
   PROCESS           → handle.process
   其它              → INVALID_OPERATION
   ```

2. **`samples_per_block` 跟等级挂钩**  
   `samples_per_block == 0` 时调 `mac_frame_blocks_per_frame(level)`，不要写死 73728。否则 EXTRA/INSANE 帧长与上游不一致，互操作失败。用户显式传入的非 0 值仍尊重。

3. **`mac_encoder_reset`**  
   现在清 `cfg`、回 PREPARE，但不把 `handle.submit` 拨回 prepare，也不清 `compression_level`。reset 后下一次 submit 会调 WORKING 函数撞上零 PCM。reset 应恢复 PREPARE handle，并决定是否保留 level（建议保留：reset 是清流，不是清旋钮）。

### 1.5 不推荐的做法

- 新 IDLE 状态：和 PREPARE 重复。
- 把 `level` 拆出独立构造函数却仍让 `cfg != NULL` 无条件 WORKING：治标不治本。
- 允许 WORKING 后再改 PCM：WORKING 已经按 `block_align` / `samples_per_block` 切窗，中途改会破坏帧边界。

---

## 2. convert：按 range 切、用推挽 process 并行

### 2.1 目标形态

```
uint8_t* mac_encoder_convert(path, level, cancellable, *bytes, **err);
```

输入一条 WAV（目标含 IMA ADPCM），输出可直接落盘的标准 `.ape` blob。

设想：

1. 打开文件，解析头，得到 PCM 布局 + `total_pcm_frames`。
2. 进入「PCM 已决」后，按总 PCM 帧数切 range。
3. 每段最少约 10 s，线程数 ≤ CPU 核。
4. 每段一个推挽 process 工人，编出 APEF 包。
5. 主线程拼接，一次 `process_finish` 出标准 `.ape`。

### 2.2 结论先说

| 问题 | 答案 |
|---|---|
| 方向对不对 | **对。** APE 帧在 codec 层独立（每帧 `pred_setup`），容器 leftover 可以留到串行拼装。按段切比上游「一帧一个 worker」更适合 73728 采样的帧。 |
| 现在的代码能不能直接做 | **不能。** 骨架（`mac_encoder_convert_job_t.offset/range`）在，管线全是洞。 |
| 上游是不是这么做的 | **不是。** 上游是单路读 PCM + N 个 worker 轮转编 **一帧**，主线程串行 `WriteFrame`。没有 range。 |

### 2.3 上游实际怎么做

`CompressFileW2`（`MACLib.cpp:438`）：

```
CreateInputSource(path)          // 探 WAV/AIFF/W64/CAF，填 wfe + 总块数
CreateIAPECompress
SetNumberOfThreads(n)            // 必须在 Start 之前
Start(wfe, level, header, …)     // 占位写 descriptor/header/seek 表
loop AddDataFromInputSource      // 顺序读 PCM
Finish                           // 等齐 worker，写 leftover word，回填头
```

线程（`APECompressCreate.cpp:118` + `GetNumberThreads`）：

- 默认 **1**；`APE_THREADS_AUTOMATIC` = `hardware_concurrency()/2`；硬顶 **32**。
- 每个 `CAPECompressCore` 同时只编 **1 帧**。
- 主线程 RR：`WaitUntilReady` → `WriteFrame`（含 `FixupFrame` leftover）→ `EncodeFrame` 投下帧。
- leftover 0..3 字节侵入下一帧，所以 **写盘必须串行、保序**。
- `ConvertFileW2` 是 APE→APE 转码，线程只加在解码端。

不抄这个模型：一帧 ~1.7 s PCM（44.1 k / 73728 / stereo ≈ 295 KiB），调度开销相对划不来，cmac 也没有 `CCircleBuffer`。`upstream-gap-simd-and-mt.md` §3.3 已经否掉方案 C。

### 2.4 为什么 process 适合做 range

`process` 产物是 APEF（`encoder.c:706-737`），不是 `.ape`：

```
[APEF 4][ch u32][rate u32][align u32][spb u32]     // 20 B，全局一次
[frame_bytes u32][pcm_frames u32][body] × N        // 每帧自描述
```

关键性质：

- `mac_encoder_process_emit_frame` 只调 `mac_frame_encode`，**不**做 `FixupFrame`。帧与帧在 codec 层无共享状态。
- leftover / seek 表 / MD5 全部发生在 `mac_encoder_process_finish`（`encoder.c:1215`）里，对拼接后的包串行 `mac_frame_stream_pack`。
- `process_finish` 硬约束（`encoder.c:1240`）：**只有最后一包可以短**；中间包的 `pcm_frames` 必须等于 `samples_per_block`。

所以正确切法是：工人只出 APEF **帧包**（不要各自 `process_finish`），主线程拼

```
[一份全局头][job0 包…][job1 包…][jobN 包…]
```

再调一次 `process_finish`。这就是方案 A 的 phase-1 / phase-2，APEF 当段间交换格式。

submit 路径不适合：它边编边往同一个 `ape_builder` 里 `FixupFrame`，工人之间会抢 leftover。

### 2.5 按现在的代码，缺什么

#### 阻塞项（不做就跑不起来）

| # | 缺口 | 位置 | 影响 |
|---|---|---|---|
| 1 | convert 是坏掉的 stub | `encoder.c:1100` | 栈上半初始化 encoder；`pthread_create(NULL, …)` UB；工人只 `join next`；返回的 sink 是 NULL |
| 2 | VFS `read` / `seek` / `query` 空实现 | `misc.c:17-28` | 推挽拉不到字节，也不能 seek 到 range 起点。`clone` 已能再开一个 `CreateFileW`，可用 |
| 3 | Q1：level-only config 进不了「PCM 已决」 | `encoder.c:977` | convert 签名只有 `level`，没有 PCM |
| 4 | `process_frames` 拒绝 WORKING | `encoder.c:1204` | 工人即便带齐 PCM config 也无法 process |
| 5 | 公开 `process_frames` 强制 `pcm && *pcm` | `encoder.c:1203` | 推挽忽略 pcm，但门禁仍要哑指针。解码器已经放行 `ape == NULL` |
| 6 | pull process **不知道 range** | `encoder.c:808` | 一直 `read` 到 EOF。中段工人会吃掉后面工人的 PCM，并在段末吐出短帧，`process_finish` 直接 `INVALID_INPUT_FILE` |
| 7 | pull process working 每次只灌一桶就 `break` | `encoder.c:848` | 调用方必须循环调到 range 耗尽。可以，但要自己数已消费帧 |
| 8 | 一个 `mac_encoder_t` 不能共享 | `encoder.c:104` | `cfg/state/frames/pull` 无锁。每 job 必须自有 encoder + clone 后的 VFS |
| 9 | WAV 探头拒 ADPCM | `encoder.c:285` | 注释写「支持 adpcm」，`fmt == 0x0011` 被拒。`adpcm-lib.c` 未接入 |
| 10 | `cancellable` 未轮询 | convert / process | 取消无效 |
| 11 | 工人动态再 `pthread_create` 的设想 | `encoder.c:926` | 链表 join、竞态、无法预知 N。应在主线程算完所有 range 再投递 |

#### 约束（实现时写错就会坏）

- range 按 **APE 帧** 切，即 `offset` / `range` 对齐 `samples_per_block`。只有 **最后一个 job** 的最后一帧可以短。
- 每个 prepare 都写 20 B APEF 头。拼接时只留 **一份** 头，其余丢掉。
- `process_finish` 若 `cfg.total_pcm_frames != 0`，会校验总和（`encoder.c:1249`）。拼装用的那个 encoder 必须带上全文件帧数。
- ADPCM 块间有 predictor / step。不能按 PCM range 去切 ADPCM 字节。必须先解成 PCM，再切。
- 源必须可 seek。纯流、不可回看，退回单线程。

### 2.6 切段公式（10 s / 核数）

用 **APE 帧数** 做单位，不要用裸 PCM 采样当 range 再临时对齐。

```
spb   = samples_per_block            # 0 → mac_frame_blocks_per_frame(level)
rate  = pcm.samples_per_sec
n_ape = ceil(total_pcm / spb)        # 含可能短的末帧
min_ape = max(1, ceil(rate * 10 / spb))
n_jobs  = min(ncpu, max(1, n_ape / min_ape))
```

44.1 kHz：

| level | spb | 1 帧时长 | 10 s ≈ | 3 分钟歌 |
|---|---|---|---|---|
| FAST/NORMAL/HIGH | 73728 | ~1.67 s | 6 帧 | ~108 帧，最多 18 job，再夹到 ncpu |
| EXTRA | 294912 | ~6.69 s | 2 帧 | 帧已经够粗 |
| INSANE | 1179648 | ~26.7 s | 1 帧 | 一帧就超过 10 s |

短于 `min_ape` 帧的文件：`n_jobs = 1`，不要为了「用满核」切出 0.5 s 的段。

`ncpu` 用 `misc_get_hardware_concurrency()`，**不要**再减 1（当前 stub `max_jobs = hw - 1` 在 1 核上变成 0）。建议夹到 `[1, 32]`，对齐上游，也远小于 orchestrator 的 64。

主线程一次性算好：

```
for i in 0..n_jobs-1:
    start_ape = i * (n_ape / n_jobs) + min(i, n_ape % n_jobs)
    end_ape   = start_ape + (n_ape / n_jobs) + (i < n_ape % n_jobs)
    job[i].offset = start_ape * spb
    job[i].range  = min(end_ape * spb, total_pcm) - job[i].offset
```

余数摊到前面的 job，不要全塞进最后一个。

### 2.7 推荐管线

```
                    ┌─ 主线程 ─────────────────────────────────────┐
                    │ 1. vfs_init(path)                            │
                    │ 2. 读足够字节，parse WAV 头                    │
                    │    PCM16 → data_offset, total_pcm, fmt        │
                    │    IMA ADPCM → 整段解成临时 PCM（见 2.8）      │
                    │ 3. 用 §1 的 partial config 建「模板」：        │
                    │    level + 已解析 PCM + total_pcm_frames      │
                    │    （此时 PCM 完备 → WORKING，process 可进）   │
                    │ 4. 按 §2.6 算 n_jobs 和每个 offset/range      │
                    └──────────────────┬────────────────────────────┘
                                       │
          ┌───────────────┬────────────┼────────────┬───────────────┐
          ▼               ▼            ▼            ▼               ▼
     job 0            job 1         …          job N-1
     clone VFS        clone VFS                clone VFS
     seek(data + offset*align)
     包一层 range 帽：read 累计满 range 之后返回 0
     自有 encoder = new_full(capped_src, &full_cfg)
     loop process_frames 直到 EOF
     丢掉自己的 20 B 头，留下帧包
          │               │                         │
          └───────────────┴────────────┬────────────┘
                                       ▼
                    主线程：APEF头 + 按 idx 拼接帧包
                    一个 encoder（可复用模板）process_finish
                    → 标准 .ape blob
                    轮询 cancellable：frame / job / 拼装前
```

**range 帽**是现在 pull process 缺的那一块：工人的 `src.read` 看到「本段已经吐出 `range * block_align` 字节」就返回 0。这样不用改 `pull_process_frames_working` 的循环结构，EOF 语义落到数据源上。

工人用 **推挽 process**（`new_full(src, &full_cfg)`）符合「基于推挽 process」的设想。也可以 seek + 一次读满 range 再走推 process，实现更简单，但大段（数分钟 × 多核）会多占一份 PCM 内存。推挽按桶拉（现在一桶 `max(64K, spb*align)`，至少一帧）更稳。

拼装不要每个工人调 `process_finish`。那个函数会 `reset_core` 并清掉 cfg。

### 2.8 ADPCM

IMA ADPCM（`WAVE_FORMAT_IMA_ADPCM = 0x0011`）按块保存 step/predictor，**不能**按 PCM range 去切压缩字节。

两条路：

1. **先串行解整文件到 PCM，再按 §2.7 切**（推荐第一版）。`cmac/libs/comm/adpcm-lib.c` 已有编解码。内存代价 = 整首 PCM（3 分钟 stereo 16-bit ≈ 30 MiB）。
2. 主线程按 ADPCM 块顺序解，解够一个 job 的 PCM 就投递——流水线，实现复杂，第二版再做。

探头要扩展：接受 tag 1 和 tag 0x0011；ADPCM 还要读 `samples_per_block`（常见 505）才能从 `data` 大小算 `total_pcm_frames`。解码器里残留的 `misc_decoder_try_parse_header`（`decoder.c:315`）是旧「解码器吃 ADPCM」设计，不要复用错层。

不支持 ADPCM 就应在探头明确 `UNSUPPORTED`，不要让注释和实现打架。

### 2.9 线程怎么起

不用线程池。`mac_encoder_convert` 一次调用算完就结束，复用线程的收益盖不过实现成本。

主线程只起 job0。每个 worker 自己决定要不要再 spawn child：

```
child->offset = curr->offset + curr->range
child->range  = min(total - child->offset, curr->range)
```

条件：`idx > 0`（还剩线程名额）且 `offset + 2*range < total`（后面至少还能再塞一段同样长的 range）。否则本线程把余下全部吃掉。

因此前 N-1 段等长（对齐 `samples_per_block`，约 10 s），最后一段略长（不到 2×range，或在顶到核数时吃掉剩余）。链表 `next` + 出口 `pthread_join(next)`，主线程只 join job0。

`ncpu` 用未夹 6..64 的原始核数，再夹到 `[1, 32]`。

### 2.10 `mac_decoder_convert`

声明在 `cmac.h:687`，**没有 .c**。比编码简单：

1. 推挽打开 `.ape`，prepare 读完 descriptor + header + seek 表。
2. 沿 seek 表按 APE 帧切段（已经对齐）。
3. 每工人 clone VFS，seek 到 `seek_table[start]`，按 `nSeekRemainder` 解自己的帧。
4. 写入预分配 PCM 的对应偏移，无锁。
5. 主线程包 WAV 头。

解码没有 leftover 拼装。不要走 APEF。APEF 无 seek 表，不能并行。

切段同样用 10 s / ncpu：`min_ape = ceil(rate * 10 / blocks_per_frame)`。

### 2.11 现有 stub 建议直接重写

`encoder.c:1100-1126` 问题不是差几行 todo：

- 栈上 `mac_encoder_t` 没走 `init_core`，无 sink / cfg / state。
- `mac_encoder_pull_new((mac_data_source_t*)&job, &job)` — job 不是 data source。
- 在 PREPARE 之前调 `pull_process_frames_working`。
- `pthread_create` 返回值赋给 `pthread_t`。
- `cancellable` 未用。
- 只初始化 `job[0]`。

保留 `mac_encoder_convert_job_t` 的字段（`offset/range/idx/sink`）可以，函数体建议整段换掉。

---

## 3. 和现有文档的关系

- `design.md`「Config 对称性」仍写「有 config → 直接 working」「compression_level 后续」。以本文 §1 为准：config 可以只有等级；PCM 完备才 WORKING。
- `upstream-gap-simd-and-mt.md` §3.3 方案 A / §4 convert 仍成立。本文补的是 **process/APEF 作为 phase-1 交换格式**，以及 **当前文件里的具体阻塞项**。
- SIMD、async、`mac_async_result_t` 不在 convert 第一版范围。

---

## 4. 实施顺序

```
P0  §1 partial config + process 入口放行 WORKING + samples_per_block 跟等级   ✅
P0  填 VFS read/seek/query；range 帽（累计读满 range 返回 0）                 ✅
P0  mac_encoder_convert：探头 → 工人 spawn child → process → process_finish  ✅
    convert.cli 写出同目录 .ape
P1  帧 / job 边界轮询 cancellable                                            ✅（已接）
P1  探头接受 IMA ADPCM：整文件解成 PCM 再走同一条并行路径                    ✅
P2  mac_decoder_convert（seek 表切段）
P2  与上游 CompressFileW2 同文件字节级对照
```

第一版验收：PCM16 WAV → `mac_encoder_convert` → blob 与单线程 `new() + submit_finish`（同一 level）字节一致；再与上游 `mac.exe -cXXXX` 对照。
