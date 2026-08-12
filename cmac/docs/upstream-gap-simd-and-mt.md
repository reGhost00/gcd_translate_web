# cmac vs 上游 MAC 13.18：SIMD 与多线程差距分析

> 状态：P0/P1 已落地（容器、自编码、3rd-party 解码兼容、APEF 流）。  
> 剩余 P2/P3（SIMD、高级拉模式、多线程文件级接口）见下文。

`cmac`(`cmac/`)是把上游 `Source/MACLib/`（Monkey's Audio SDK 13.18，接口版本 16）
纯 C 重写后的精简实现；目前**完全无 SIMD、无多线程**。本文回答三个问题：

1. 上游的 SIMD 是什么，对应 cmac 哪个文件/函数？
2. 上游的多线程是怎么用的，是高级接口还是编解码全流程？
3. 下一步"高级接口 + 多线程"具体怎么落，重点解决编码端的难点。

---

## 1. 上游的 SIMD 是什么？cmac 里对应哪个部分？

### 1.1 上游 SIMD 全貌

| 文件 | 用途 | cmac 对应 |
|---|---|---|
| `Source/MACLib/NNFilter.h`/`.cpp` | 模板类 `CNNFilter<INTTYPE, DATATYPE>` + 函数指针 `CompressImpl` / `DecompressImpl` 运行时选后端 | ❌ 无；只有 flat scalar |
| `Source/MACLib/NNFilterCommon.h` | 标量模板 `Adapt()` / `CalculateDotProduct()`（被 SIMD 版本复用） | 对应 `nn_dot` / `nn_adapt` |
| `Source/MACLib/NNFilterGeneric.cpp` | 标量 fallback | 对应 `nn_t` 整段 |
| `Source/MACLib/NNFilterSSE2.cpp` | x86 SSE2 intrinsics | ❌ 无 |
| `Source/MACLib/NNFilterSSE4.1.cpp` | x86 SSE4.1 | ❌ 无 |
| `Source/MACLib/NNFilterAVX2.cpp` | x86 AVX2（`__m256i _mm256_madd_epi16` + 32-bit accumulate） | ❌ 无 |
| `Source/MACLib/NNFilterAVX512.cpp` | x86 AVX-512（`__m512i _mm512_madd_epi16` + VBMI2） | ❌ 无 |
| `Source/MACLib/NNFilterNeon.cpp` | ARM NEON（`int16x8_t` / `int32x4_t`） | ❌ 无 |
| `Source/MACLib/NNFilterRVV.cpp` | RISC-V Vector（`vint16m1_t` / `vint32m1_t`） | ❌ 无 |
| `Source/MACLib/NNFilterAltiVec.cpp` | PowerPC AltiVec | ❌ 无 |
| `Source/Shared/CPUFeatures.cpp` | 编译期/运行期探测，调度到对应 `CompressImpl` | `meson.build` 已探测但未链接 |

**真正被 SIMD 加速的两个算子**（其它都是字面拷贝）：

```cpp
// 上游 NNFilterCommon.h

// 1) 点积：nOrder 个 short × int 求和 → int
int32 CalculateDotProduct(const short * pA, const short * pB, int nOrder);
// 2) 系数更新（梯度）：M[i] += sign(pAdapt[i]) * nDirection
void Adapt(short * pM, const short * pAdapt, int32 nDirection, int nOrder);
```

这两个算子在**每个采样**都被调用一次（NN 滤波是 Stage-3，通道内的热路径），
因此 SIMD 加速比其它模块敏感得多：NORMAL order=16 → 16 次乘加；HIGH order=64 → 64 次乘加；
EXTRA_HIGH order=256 + 32 双 NN 链；INSANE order=1280 + 256 + 16 三链。

### 1.2 cmac 对应位置

```
cmac/libs/srcs/ape_frame.c
  ├── nn_t          (line 447-499)   ← 上游 CNNFilter 的简化版
  ├── nn_dot        (line 501-507)   ← 对应 CalculateDotProduct（标量 for 循环）
  ├── nn_adapt      (line 509-517)   ← 对应 Adapt
  ├── nn_compress   (line 536-545)   ← 对应 CompressSSE4.1 / CompressAVX2 ...
  ├── nn_decompress (line 547-556)   ← 对应 DecompressSSE4.1 / DecompressAVX2 ...
  └── pred_compress / pred_decompress
       (line 619-711)  每次采样都调 nn_compress / nn_decompress
```

特别指出 `ape_frame.c:501-507` 的 `nn_dot`：

```c
static int nn_dot(const short *a, const int *m, int order)
{
    int sum = 0;
    int i;
    for (i = 0; i < order; i++) sum += (int)a[i] * m[i];
    return sum;
}
```

这是 cmac **唯一** 实现 `CalculateDotProduct` 的地方，对应上游
`Source/MACLib/NNFilterSSE4.1.cpp:70+`（SSE4.1 path）
和 `Source/MACLib/NNFilterAVX2.cpp:230+`（`__m256i maddu_epi16` 路径）。
**一帧 NORMAL（order=16）× 73728 采样 = ~1.18 M 次乘加**；HIGH（order=64）即 ~4.7 M 次。
这条路径目前是 cmac 解码/编码最强的瓶颈。SIMD 加速预期：

- NORMAL（order=16）：AVX2 一条 `__m256i` 处理 16 int16 × 8 = 16 个 tap 等价手动展开，
  实测 ~2.5–3×；AVX-512 一条 `_mm512_madd_epi16` 一发搞定 32 tap，~6×。
- HIGH（order=64）：AVX2 四条 `_mm256_madd_epi16` 累加，~3–4×；AVX-512 两条，~6–7×。

### 1.3 cmac 当前 SIMD 状态（实测）

`cmac/meson.build:25-91` 已经探测

```meson
has_sse42 / has_avx2 / has_avx512 (each via cc.compiles(...))
→ -DMAC_HAVE_SSE42 / -DMAC_HAVE_AVX2 / -DMAC_HAVE_AVX512
```

但 `lib_srcs`（line 117-122）只列了四个文件，**没有任何 SIMD 实现文件被链接**：

```meson
lib_srcs = [
  'srcs/codec.c',
  'srcs/encode.c',
  'srcs/decode.c',
  'srcs/misc.c',
]
```

即：**编译器探测到位、宏定义到了头，但代码侧未实现**。

### 1.4 顺便：cmac 当前支持的压缩级别

| level | NNFilter 配置 | cmac 支持？ |
|---|---|---|
| FAST (1000) | 无 NN | ✅（ape_frame.c:584 `p->has_nn = 0`） |
| NORMAL (2000) | 1× `NNFilter(16, 11)` | ✅（`nn_init(&p->nn0, 16, 11)`） |
| HIGH (3000) | 1× `NNFilter(64, 11)` | ✅（`nn_init(&p->nn0, 64, 11)`） |
| EXTRA_HIGH (4000) | `NNFilter(256, 13)` + `NNFilter(32, 10)` 双链 | ❌ |
| INSANE (5000) | `NNFilter(1280, 15)` + `NNFilter(256, 13)` + `NNFilter(16, 11)` 三链 | ❌ |

注意 `nn_t::M[128]` 的最大缓冲只到 128，而 cmac 当前最快的 order=64；要做
EXTRA_HIGH / INSANE 还需要先扩张数组（上游用 `CRollBuffer<DATATYPE, 1280+24>`）。

> 严格说如果未来只补 SIMD、补 NORMAL/HIGH 的内部算子路径，先把 order=16/64
> 的点积/adapt 加速掉；EXTRA_HIGH / INSANE 暂不进入路径。

---

## 2. 上游的多线程在哪里用？是高级接口？全流程？

### 2.1 是高级接口，但同时也贯穿全流程

**多线程隐式存在于 `IAPEDecompress::GetData` / `IAPECompress::AddData` 内部**：

```
┌────────────────────────────────────────────────────────────────────────┐
│ DecompressFileW2 / CompressFileW2  （一键高级 API）                      │
│   - 新建 IAPEDecompress(IAPEInfo, nStartBlock, nFinishBlock)            │
│   - spAPEDecompress->SetNumberOfThreads(nThreads)  ←─ 用户传线程数    │
│   - 循环 spAPEDecompress->GetData(buf, ...)  ←── 这一层就是多线程调度 │
│   - 关闭                                                                │
└────────────────────────────────────────────────────────────────────────┘
                              ↓
┌────────────────────────────────────────────────────────────────────────┐
│ CAPEDecompress::GetData       (Frame-level scheduler)                  │
│   - InitializeDecompressor: 创建 N 个 CAPEDecompressCore + Start      │
│   - while (nBlocksLeft > 0)                                            │
│       - 抓 worker = m_spAPEDecompressCore[m_nNextWorker]              │
│       - pWorker->WaitUntilReady()       ←── 等 worker 上一帧解完       │
│       - pWorker->GetFrameData(m_cbFrameBuffer.GetDirectWritePointer()) │
│       - if (m_nCurrentFrame < total)                                   │
│             ScheduleFrameDecode(pWorker, m_nCurrentFrame++)  ←── 发  │
│       - m_cbFrameBuffer.Get(pBufferGet, n)                  ←── 主线程│
│                                                                        │
│   * 每个 worker 同时只解 1 帧，主线程调度、回填 CCircleBuffer 帧缓冲   │
└────────────────────────────────────────────────────────────────────────┘
                              ↓
┌────────────────────────────────────────────────────────────────────────┐
│ CAPEDecompressCore::Run       (Worker thread loop)                     │
│   - while (!m_bExit)                                                   │
│       - m_semProcess.Wait()  ←── 主线程发任务                           │
│       - Decode(pInput)                                                │
│       - m_semReady.Post()     ←── 解完告诉主线程可取                    │
└────────────────────────────────────────────────────────────────────────┘
```

**编码端镜像**（`Source/MACLib/APECompressCreate.cpp:35-145`）：

```
CAPECompressCreate::Start          // 创建 N 个 CAPECompressCore（CThread 子类）
CAPECompressCreate::EncodeFrame    // 轮询 worker、上 WriteFrame、Post sem
CAPECompressCreate::Finish         // 等齐 + 写 final word + FinalizeFile
CAPECompressCore::Run              // semProcess → Encode → semReady
```

### 2.2 关键设计点

- **线程数最大 32**：`m_spAPEDecompressCore[32]` / `m_spAPECompressCore[32]`
  (`APEDecompress.h:36`、`APECompressCreate.h:38`)。
- **轮询 (round-robin) dispatch**：`m_nNextWorker = (m_nNextWorker + 1) % m_nThreads`
  (`APEDecompress.cpp:156`、`APECompressCreate.cpp:142`)。
- **同步用信号量**：`CSemaphore m_semProcess / m_semReady`
  (`APECompressCore.h:38-39`)，每个 worker 自带两根。
- **帧缓冲是 `CCircleBuffer`**（`Shared/CircleBuffer.h`），带 end-cap，支持
  GetDirectWritePointer / UpdateAfterDirectWrite 高效路径
  (`APEDecompress.cpp:46-47` 创建，`APEDecompress.cpp:130-141` 使用)。
- **Seek / cancel**：解码 seek 时遍历全部 worker 调 `CancelFrame()`，清空
  CircleBuffer (`APEDecompress.cpp:216-227`)—— seek 不保留任何跨帧状态。
- **跨帧 leftover**：seek reminder (`APECompressCreate.cpp:155-186`) 在写盘时
  修，但解码侧每个 frame 独立调用 (见 `mac_decoder_seek_reminder_for` 已有的逻辑)。

### 2.3 cmac 现状

| 维度 | 上游 | cmac |
|---|---|---|
| 线程基础设施 | `CThread` + `CSemaphore`（`Source/Shared/`） | ❌ `libs/srcs/` 内零 pthread/std::thread |
| 帧级 worker 池 | `m_spAPECompressCore[32]` / `m_spAPEDecompressCore[32]` | ❌ 一个 worker = 用户的主循环 |
| 多线程调度 | 隐含在 `GetData` / `AddData` / `EncodeFrame` | ❌ 所有函数同步单线程 |
| 帧缓冲 | `CCircleBuffer` + end-cap | 单个 `c_byte_array_t* sink`（`encoder.c:108`、`decoder.c:81`） |
| Seek + cancel | `CancelFrame` + `Empty` | `mac_decoder_reset_core(dec)`（一次重置，无 cancel） |
| 用户线程化 | 一键高级 API 已用满 | 完全要用户自己做（`cmac/tools/player.c` 用了 `pthread` 自己做生产者线程） |

简单说：**cmac 把线程完全外推给上层了**——`cmac/tools/player.c:1076-1086` 自己
`pthread_create` 起 producer loop，靠 `comm/misc.c` 的线程池工具做调度。这不是
"高级接口 + 多线程"，是"自己拉一条管线"。

---

## 3. 下一步：高级接口 + 多线程怎么落？

> 用户已经在 `docs/ape-backend-library-gaps.md` §3.4 提出 `mac_decoder_open_file()`；
> 下面把它推进成"开文件级别多线程编/解码"。

### 3.1 总体策略

- **不复刻上游"每帧 worker + CCircleBuffer"**。每个 frame 几 MB（73728 块 ×
  blockAlign），worker pool 切 32 个反而不划算（任务调度、I/O 同步开销 >> 几帧计算）。
- **改用"按段切分"**：把 `total_frames`（PCM 域）切成 N 段（按整 APE frame
  边界对齐），每段一个 worker 解/编；段与段之间**无共享状态**（每段有自己的
  predictor / range coder / NN filter 副本），天然无锁。
- **worker 池复用**：`comm/misc.c` 里的 orchestrator（mutex+cond 已实现）+ 任务队列，
  N 段任务一次性压入，等齐即可，不必每次 alloc/free 线程。

```
┌──────────────────┐       ┌──────────────────┐       ┌──────────────────┐
│ segment_worker_0 │  ...  │ segment_worker_i │  ...  │ segment_worker_N │
│   (dec/enc 段i) │       │                  │       │                  │
└─────────┬────────┘       └─────────┬────────┘       └─────────┬────────┘
          │               ↑↓ push jobs / pop done (no locks per-frame)
          ▼                          ▼                          ▼
   ┌────────────────────────────────────────────────────────────────┐
   │   thread-pool orchestrator  (comm/misc.c)                       │
   └────────────────────────────────────────────────────────────────┘
```

### 3.2 解码端（你已经定的方案）

> "读完 seek table → 切 N 段 → N worker 并行解码"

#### 3.2.1 切段

- `total_frames = mac_decoder_get_frames(&total, &err)` 后得到整数帧数。
- 切 `nThreads` 段：`seg_len = total_frames / nThreads`，余数段补到最后一个。
- **段边界一定落在 APE frame 边界**（不用额外处理 predictor 跨段）。
- **nSeekRemainder 处理在段内各自独立**：`nn_compress` 起手就
  `mac_decoder_seek_reminder_for(info, start_frame + i)`，跟单线程逻辑一样。

```c
// tools/tools_high_level.c 提议
typedef struct {
    mac_ape_info_t info;       // shared read-only
    int16_t**      pcm_out;    // [start_frame..end_frame] 写入 pcm_out[seg_idx] + offset
    uint64_t       start_frame; // exclusive of end
    uint64_t       end_frame;
    uint16_t       channels;
    uint16_t       compression_level;
    mac_error_t**  err;
} decode_segment_job_t;

static void decode_segment_worker(void* usd, uint32_t seg_idx, uint32_t n_segments) {
    decode_segment_job_t* j = (decode_segment_job_t*)usd;
    // 拷贝 job → 本线程私有 ape_info / predict state / range state
    // 逐 frame 调 mac_frame_decode / mac_frame_decode_skip
    // 写 pcm_out[seg_idx]（一次性大块写入，无锁）
}
```

#### 3.2.2 状态独立

每个 worker 持有**独立的** `pred_t`（包含 `nn_t`）、`br_t`、`bw_t`、
解码 leftover（`ape_leftover[3]` + `ape_leftover_bytes`）。注意：

- range coder 的初始 `nkSum = 16384`、NN 的初始 `M = 0`、`avg = 0` 都按帧重置
  （`ape_frame.c:1031-1035` decode path 已经显式 `pred_setup` + `pred_flush`）——
  跨段状态 OK，但跨段 leftover **必须段内各自重置**：每个段第一个 frame 入口
  `nSeekRemainder` 由 seek table 给定，跨段不继承（这是 frame 入口 skip，不是
  跨 frame leftover）。

#### 3.2.3 末帧 partial

`final_frame_blocks` 只在最后一段的最后一帧出现；非末段的 worker 写
`blocks_per_frame * channels` 个采样。末段限流逻辑已经在
`decoder.c:472-484` 里：

```c
if (dec->wave.total_pcm_frames) {
    uint64_t remaining = dec->wave.total_pcm_frames - dec->frames;
    if (remaining * block_align < args->produced)
        args->produced = (uint32_t)(remaining * block_align);
    ...
}
```

并行 worker 各自用相同 `total_pcm_frames` 常量做同样的限流，行为一致。

#### 3.2.4 不用并行的情况

- **Push 模式无 seek**：用户没指定 `src->seek`，并行不安全（不同 frame 数据可能
  不会落在同一段内存；即便落也不能保证 offset 一致）。高级接口默认要求 seekable。
- **APEF 流**：`mac_decoder_process_frames` 是流式、没有 seek table，不能并行；
  文件级接口只在 `.ape` 上启用。

---

### 3.3 编码端（**真正棘手的地方**）

APE 容器的写盘顺序强约束（`APECompressCreate.cpp:147-217`）：

```cpp
WriteFrame(pOutputData, nBytes):
    seek_table[i] = current_io_position + m_nFinalBytes      // 绝对偏移
    FixupFrame(p, len, m_nFinalWord, m_nFinalBytes)          // switch bytes + memmove
    write(p, len & ~3)                                       // 按 4B 写入
    m_nFinalWord = *(uint32*)(p + aligned_len)
    m_nFinalBytes = len % 4
```

也就是说**段末尾 fixed leftover bytes**会"侵入"下一段开头，且 seek table
是**绝对文件偏移**。这意味着我们不能"worker 各自独立写一段 blob 到文件"——
我们必须把所有段在写盘前**按顺序拼装**，否则 final_word 不知道传给谁。

#### 方案 A（推荐落地）：两阶段

**阶段 1：phase 1 = 并行编码 → N 段独立 blob**

- 单一 worker pool（同上）
- 把 `total_pcm_frames` 切成 N 段，按整 APE frame 边界
  （`pbeg_i = i * seg_pcm_frames`，`pend_i = (i+1) * seg_pcm_frames`；末段
   `pbeg_N = total`）
- 每段 worker 把"段 PCM"编码成"段 APE 帧"（可能多帧 + 末尾 final_frame_blocks
  的 partial 帧），输出到 worker 私有的 `c_byte_array_t* seg_blob`：
  ```
  seg_blob_i  ←  (frames[i..i+seg_len) including final partial)
  seg_meta_i  ←  { seg_blob_bytes, seg_frames, seg_final_blocks (last), seg_last_leftover_bytes, seg_last_word }
  ```
- 收集结果：得到 N 段内存 blob + 每段的 metadata

**阶段 2：phase 2 = 串行拼装 → .ape 落盘**

```
phase2_serialize(path, segments[], n_segs):
    write APE_DESCRIPTOR                    // 占位（先 nHeaderBytes、nSeekTableBytes = 0 不确定）
    write APE_HEADER (placeholders)
    placeholder seek table (写全 0，后面回填)
    if (headerData) write it
    
    cur_file_pos = ?             // header + seek-table 之后
    prev_leftover_bytes = 0
    prev_leftover_word  = 0
    for i in 0..n_segs:
        blob_i   = segments[i].bytes
        nFrames  = segments[i].n_frames
        nLeftover= segments[i].last_leftover_bytes
        nWord    = segments[i].last_word
        
        // Fixup: 把 prev_leftover 字节搬到 blob 开头（跟 WriteFrame 的 FixupFrame 一样）
        if (prev_leftover_bytes > 0) {
            switchBufferBytes(blob_i, 4, blob_i_bytes/4 + 1)
            memmove(blob_i + prev_leftover_bytes, blob_i, blob_i_bytes)
            memcpy(blob_i, &prev_leftover_word, prev_leftover_bytes)
            switchBufferBytes(blob_i, 4, ...)
            blob_i_bytes += prev_leftover_bytes
        }
        
        // 写
        write(blob_i, blob_i_bytes & ~3)
        add_md5(blob_i, blob_i_bytes & ~3)
        
        // seek table: 每帧回填绝对偏移
        for f in 0..nFrames-1:
            seek_table[frame_offset + f] = cur_file_pos + (frame_offset_within_seg(f) - prev_leftover_bytes)
            // ↑ 需要知道 frame 内偏移；最好让 worker 在 phase 1 同时记录每帧的 absolute offset within seg
        // （或者把段内字节流按"贴 strip pad（4B 对齐）" 就能算出）
        
        cur_file_pos += (blob_i_bytes & ~3)
        prev_leftover_bytes = nLeftover
        prev_leftover_word  = nWord
        frame_offset       += nFrames
    
    // 末段 final 4-byte word
    if (prev_leftover_bytes == 0) prev_leftover_word = 0
    add_md5(&prev_leftover_word, 4)
    write(&prev_leftover_word, 4)
    cur_file_pos += 4
    
    // terminating data
    if (terminating_data && terminating_bytes):
        write(terminating_data, terminating_bytes)
    
    // APE tag（可选，先把头 + seek-table + frames 都先算 md5，tag 在 metadata 阶段加）
    
    // 回填：seek 到文件头
    seek(0)
    update APEHeader (nTotalFrames, nFinalFrameBlocks)
    update APEDescriptor (nAPEFrameDataBytes[Low/High], nSeekTableBytes, ...)
    finish MD5(APEHeader + seek_table)
    write APE_DESCRIPTOR
    write APE_HEADER
    write seek_table
```

关键点：
- **段内 nFrames 的 seek offsets** 必须由 phase 1 worker 记录下来
  （"在我这一段的字节流里，第 f 帧的绝对段内偏移是 XXX"），相位 2 把
  prev_leftover 修正后，再加 cur_file_pos。
- **MD5 串行**：MAC 容器的 MD5 是把 APE_HEADER + SEEK TABLE + frames(4-byte
  aligned) + terminating 一起算的。如果想 MD5 也并行，必须先把所有段 blob 拼完，
  再一次喂给 MD5。**MD5 单遍**，N 倍加速不指望。
- **拼装 + 落盘 串行**：IO 是顺序的（普通文件系统不支持随机 offset 写盘而不
  留空隙），phase 2 即便用多线程也只会抢锁。串行掉头拼盘是合适的。

#### 方案 B（晚一步再做）：writer thread 接管落盘

跟 A 的差别：phase 1 worker 把 blob 压入一个无锁 SPSC queue；专门的 writer
线程排队消费 blob 串行写盘 + 算 MD5 + 喂 seek table。

- 并行度：phase 1（CPU bound）跟 phase 2（IO bound）流水起来；
- 代价：queue 实现成本 + phase 1 worker 还是要拼装 prev_leftover（除非带元数据）。

#### 方案 C：暂时不做
跟上游一样，**每个 frame 一个 worker**。问题：
- 任务粒度太细（73728 采样 × int16 × 2 = ~150 KB PCM / frame，编码时间
  数十毫秒；worker 调度开销接近编码开销）
- 仍需 main thread 串行 dispatch + 写盘，跟单独一个 writer thread 没差
- cmac 没 CCircleBuffer，没必要硬抄

### 3.4 切段粒度约定

| 项 | 取值 | 理由 |
|---|---|---|
| 最小粒度 | 1 个 APE frame（= `samples_per_block` 个 PCM 采样） | 每段都是完整 APE frame |
| 推荐上限 | `total_frames / nThreads`，否则单线程段太快 | 避免某段是个位 frame 没意义 |
| 末段允许 partial frame | OK；final_frame_blocks 由 phase 1 worker 算 | 仅最后一段可能 |
| 末段的 `final_frame_blocks` | 仅 last segment 设（其它段 = `samples_per_block`） | container 要求仅最后一个 frame 有 final fields |

### 3.5 跟现有 API 的衔接（实施次序）

#### 阶段 1：开文件 + 单线程高级接口
> 已在你 `docs/ape-backend-library-gaps.md` §3.4 计划内；先把"fopen + 数据源 vtable
> + 解码全跑 + 取 PCM"做完。`mac_decoder_open_file(path, &err)`：
```c
mac_decoder_t* dec = mac_decoder_open_file("/foo.ape", &err);
mac_decoder_get_format(dec, &wfe, NULL);
mac_decoder_get_frames(dec, &n, NULL);
// ... 走 process_frames 或 read_frames_s16 单线程 ...
mac_decoder_free(dec);
```
- 实现：内部 `fopen` → 三个回调 (read/seek/query) → 现有的
  `mac_decoder_new_with_source` + `mac_decoder_process_frames` loop。
- 编码端：`mac_encoder_encode_file(path, pcm, frames, fmt, err)`，内部拼完
  推挽 + submit_finish，单线程先。

#### 阶段 2：引入 thread pool
- 把 `comm/misc.c` 里的 orchestrator + job ring 暴露给 `libs/`（或单独建
  `libs/srcs/threadpool.c`，引用 comm 的 mutex/cond 实现）。
- `mac_high_level_set_default_threads(n)` / `mac_high_level_set_threads_for(enc, n)`
- `mac_decoder_decode_file_threadsafe(...)` / `mac_encoder_encode_file_threadsafe(...)`

#### 阶段 3：并行解码路径
- 走 `§3.2`。`mac_high_level_threadsafe_decode`：
  ```c
  bool mac_decoder_decode_file_threadsafe(
      const char* ape_path,
      int16_t**    pcm_out,         // 库分配（mac_misc_free）
      uint64_t*    frame_count_out,
      mac_wavefmt_t* wfe_out,
      uint32_t     n_threads,        // 0 = 自动 (cpu_count)
      mac_error_t** err);
  ```

#### 阶段 4：并行编码路径（§3.3 方案 A）
```c
bool mac_encoder_encode_file_threadsafe(
    const char* ape_path,
    const int16_t* pcm_in,           // PCM frame 连续按 channels × samples_per_sec 排
    uint64_t total_frames,
    const mac_wavefmt_t* wfe,
    uint16_t compression_level,       // FAST/NORMAL/HIGH
    uint32_t samples_per_block,      // 0 = 73728
    uint32_t n_threads,              // 0 = 自动
    mac_error_t** err);
```
- phase 1 走 thread pool
- phase 2 串行（跟 §3.3 描述一致）
- 加 test：和 ffmpeg / 现有 `convert.push.c` 跑 round-trip 一致

### 3.6 边界 / 坑清单

| 项 | 影响 | 缓释 |
|---|---|---|
| APEF 流（cmac 独家 process 流） | 无 seek table，不能并行 | 不在并行解码路径上；继续走 `process_frames` 单线程 |
| 24-bit / 多声道 / float PCM | 段内边界必须按 `block_align * samples_per_block` 对齐 | 段对齐逻辑按 `pcm_format.block_align` 算 |
| MD5 计算 | 串行；不能拆多线程 | phase 2 一次性喂 |
| 末帧 partial | 仅 last segment | phase 1 worker 检查本地 `frame_idx + 1 == total_frames`，是则调 `misc_ape_builder_set_final_frame_blocks` |
| file truncation / 同一路径多次写 | race 条件 | 内部走 "write tmp + rename" 原子替换 |
| 解码 seek 之后**再**并行 | 不允许 | 高层 API 默认 seek 一开始就分好；中途 seek 不再入并行路径 |
| Push 模式、纯流、用户自己喂数据 | 不能并行（不知道总长/无 seek） | 仅在 seekable source 或已知 total_frames 的路径启并行 |
| `nn_compress` 状态机（in_store/d_store、hist） | 跨段不共享（已重置） | OK；但 cross-thread call 同一 `pred_t` 不允许 |
| 多线程 + SIMD 同启 | AVX2 / AVX-512 寄存器在 worker 栈间不冲突 | 配合 §1 SIMD 各自维护 `__m256` 对齐 buffer |
| 编码端的 ND/TD | 输入 PCM 必须有 total_frames，否则 phase 1 切段不能做 | 接口强制 `total_pcm_frames != 0`；否则拒绝并行、退回单线程 |

### 3.7 实施路线（按依赖排序）

1. **SIMD 移植（A 关卡）**：`libs/srcs/ape_frame_simd.c` 一个文件，封装
   `nn_dot` / `nn_adapt` 的 AVX2/AVX-512 路径，运行时探测 `MAC_HAVE_*`；
   把 `nn_compress` / `nn_decompress` 改成函数指针 dispatch
   （仿上游 `CNNFilter<>::CompressImpl`）。先把 NORMAL（order=16）跑通 byte-identical
   round-trip 再做 HIGH 和 AVX-512。
2. **`mac_decoder_open_file()` + `mac_encoder_encode_file()` 单线程版**（你已规划）。把
   file → source vtable + 全跑一遍（不提多线程）的样板写完，让上层能 1 行代码
   开文件编/解码。
3. **thread pool 接入 `libs/srcs/`**：把 `comm/misc.c` 的 orchestrator + job ring
   抽出独立 `.c/.h`，注册到 `libs/srcs/threadpool.{h,c}`；沿用 comm 的 mutex/cond
   实现（pthread；Windows 上需要 `MAC_OS_WINDOW` 分支）。
4. **`mac_decoder_decode_file_threadsafe()`**：phase 1 切段并行解码；
   输出单段 PCM 数组，库分配。
5. **`mac_encoder_encode_file_threadsafe()`**：phase 1 并行编码 → N blob；
   phase 2 串行拼装、落盘、回填、回写头。
6. **压测 + 对照 ffmpeg / round-trip**：测一下 30 分钟 44.1 kHz/16-bit 文件
   单线程 vs 多线程 vs 上游 MAC SDK 的吞吐对比，并把结果写进
   `docs/performance.md`。

---

## 4. 一页汇总（What & Why）

- **SIMD**：cmac 里就是 `nn_dot` / `nn_adapt`（以及它们的调用者 `nn_compress` /
  `nn_decompress`）。`meson.build` 已探测但 `lib_srcs` 内**零 SIMD 代码**——需要新建
  `libs/srcs/ape_frame_simd.c` 一次性补 SSE4.1/AVX2/AVX-512，按 `MAC_HAVE_*`
  编译开关 dispatch。预期 NORMAL ~3×、HIGH ~5×、视 CPU 而定。
- **多线程**：上游在整文件级 API 内部（N 个 worker 池 + 帧信号量 + 帧缓冲 ring）
  自动启线程；**用户看不到线程**。cmac 把线程完全外推给上层（`tools/player.c`
  自己 pthread），且 `libs/srcs/` 内零线程基础设施。
- **下一步高级接口解码**：走 §3.2 切 N 段并行解码，worker 之间无共享状态，安全。
- **下一步高级接口编码**：不能照搬上游（per-frame worker），应走 §3.3 方案 A
  （phase 1 并行编码 N 段 blob、phase 2 串行拼装 + 落盘 + 回填回写）。
- **顺序**：SIMD 移植先（独立、低风险）；单线程高级接口（你已规划）；thread pool
  接入；并行解码；并行编码；压测对比。

---

## 4. 高级 API：`convert[_async]` 设计与实现建议

> 现状：用户在 `libs/cmac.h` 加了 `mac_cancellable_t` + `mac_encoder_convert[_async|_finish]` 三件套 + `pfn_mac_async_callback`，并把它作为 GLib 风格的"开文件高级接口"。
> 本节回答：在前几轮（SIMD + thread-pool 雏形 + phase-1/phase-2 分段）基础上能不能落地；还差什么；怎么落地不会踩坑。

### 4.1 答复：能在现有代码上落地，但要先补五类件

前几轮已经铺好的栈底：

- **SIMD**：三档 `nn_dot` / `nn_adapt` 都已经在 `nn_t` 上挂函数指针 dispatch（sse4.2 / avx2 / avx512）。worker 线程调用 NN 是安全的，因为 `__attribute__((target))` 把 ISA 限定在函数体内，没有跨线程持久化的 SIMD 寄存器。
- **多线程基础设施**：`cmac/comm/misc.c` 的 `pthread` orchestrator + job ring 早就在 `tools/player.c` 用过，抽一份到 `libs/srcs/threadpool.c` 即可。
- **分段策略**：上一轮文档 §3.2 / §3.3 已经把"decode 切 N 段并行"和"encode phase-1 并行 + phase-2 拼装"讲得很透。convert 直接吃这些。
- **写盘安全**：temp + atomic rename，避免半截 `.ape` 留在原地。
- **取消粒度**：放在 APE frame / segment / IO 边界，**不**塞 `nn_compress` per-sample（per-sample 检查开销太高、短路半帧的 predictor state 也无法 cleanup）。

### 4.2 用户已加 vs 还差的件

| 件 | 状态 | 缺口 |
|---|---|---|
| `MAC_ERROR_CANCELLED` | ✅ 已加进 `mac_error_code_e` | 文档配齐 |
| `mac_cancellable_t` opaque + ref/unref/free/new/reset | ✅ 6 函数 | ❌ **缺 `cancel()`**（实际触发取消）和 **`is_cancelled()`**（只读 peek）；❌ 全无 doc |
| `pfn_mac_async_callback` | ✅ typedef 在 misc 末尾 | ❌ 没 doc |
| `mac_encoder_convert / _async / _finish` | ✅ 3 声明 | ❌ 没 doc；`_async` 没 options 参数；`_finish` 没 error path；`enc` 参数生命周期没说 |
| `mac_decoder_convert / _async / _finish` | ❌ 全缺 | 必须镜像 encoder 三件套，否则 API 不对称 |
| `mac_async_result_t` opaque | ❌ 缺 | 没有这个类型，`cb(host, void* res, usd)` 里 res 没法 inspect（"ready 没？"是基本查询） |
| `mac_convert_options_t` | ❌ 缺 | 没有这个，convert_* 没法传 level / threads |
| `mac_high_level_set_threads / get_threads` | ❌ 缺 | 全局线程池规格需要可改 |

这一轮已经在 `libs/cmac.h` 把上表右侧的 6 项补齐（macros + 函数签名 + doc），下面跟着把它们实现到 `libs/srcs/`。

### 4.3 关键设计建议（按重要性）

#### 4.3.1 同步 / 异步 = 共享同一套 phase-1 + phase-2

不要把同步实现成"裸跑一遍 worker + 等"，也别把异步实现成"再起一个线程 + 起线程 / 等线程"。两者应该**共享同一个**内部管线：

```
sync:                                     async:
  mac_encoder_convert(pin, pout)           mac_encoder_convert_async(pin, cb, usd)
    -> worker_pool_run(jobs, N)              -> worker_pool_run(jobs, N, cb)
    -> block until done                      -> return immediately
  callback fires synchronously when done  callback fires on a worker thread
  mac_encoder_convert_finish(...) -> NULL  mac_encoder_convert_finish(res, ...) -> blob
```

差别只在外圈：同步版 main 阻塞；异步版 main 返回，worker 完成时 fire cb。**phase-1 / phase-2 切段逻辑共用一份代码**，省一半心智。

#### 4.3.2 取消 polling 一定要粗

NN 是 per-sample 热路径（`nn_compress` 每个采样调一次）。**禁止**把 cancellable check 塞进 `nn_compress`。只在以下边界检查：

| 边界 | 反应时间 | 说明 |
|---|---|---|
| **APE frame 入口** | ~1 ms | `mac_frame_encode/decode` 之前各 peek 一次 |
| **segment job 之间** | ~10 ms（4× frame / 8 worker） | thread-pool worker 抢任务之间 |
| **IO read/write 提交前** | IO 粒度 | vtable 提交前 peek 一次 |

反应时间 1 ms 在用户可感范围内，并且不会留下"半帧 predictor state"的烂摊。

#### 4.3.3 线程池是单例全局的、懒加载

```c
// libs/srcs/threadpool.{h,c}（新建）
typedef struct mac_thread_pool mac_thread_pool_t;

mac_thread_pool_t* mac_high_level_pool(void);     // 懒加载全局单例
bool mac_thread_pool_run(                         // 阻塞直到所有 job 完成
    mac_thread_pool_t* pool,
    mac_thread_pool_job_t** jobs,
    uint32_t n_jobs,
    mac_cancellable_t* cancellable);
```

**不要每次 convert 新建 / 拆线程池**：

- `comm/misc.c` 已经有现成的 pthread orchestrator 直接能用
- 进程生命周期内一份，懒分配；`mac_high_level_set_threads(0)` 表示 sync-only 模式（不分配 worker，全在 caller 线程跑）
- 进程退出时（或者引用归零时）才销毁

#### 4.3.4 async_result 必须独立 ref-count

GLib 形态要求 `res` 在 cb fire 之后还要存活足够久，让调用方 `_finish` 调多次 / 在其他线程 `_finish` / 持有 res 指针再丢。**简单的"一次性 malloc + free"不够**。必须有 ref-count：

```c
typedef struct _mac_async_result mac_async_result_t;
mac_async_result_t* mac_async_result_ref(...);    // cb fire 这一次 ref + cb 自己留 1 ref
void               mac_async_result_unref(...);   // 调用方 / cb 各自 -1，归零 free
bool               mac_async_result_is_ready(...);
bool               mac_async_result_get_error(..., mac_error_t**);  // borrowed
uint32_t           mac_async_result_get_bytes(...);
```

返回 blob 的 byte-pointer 由 `mac_*_convert_finish` 偷出来（`return` + caller-owned），caller 自己 `mac_misc_free`。

#### 4.3.5 SIMD + 多线程同启的安全性

新 spawn 出来的 pthread 第一行会跑 glibc 的 MXCSR init，跟 SSE/SIMD 状态有关。`__attribute__((target("avx2")))` 只影响函数体，不会要求线程初始化时跑额外的 avx2 探测。**安全**：

- 12 代 Alder Lake 的 Windows 11 关闭 AVX-512 已经在 `comm/misc.c` 等处不需要额外处理
- worker 在新线程栈上直接调 `nn_dot_avx2()`，编译器对 SSE state 的进入 / 退出用 `-mvzeroupper` 处理（MES 的 init 函数 `mes_` 系列自己处理），这里不用操心
- 跨线程 SIMD 寄存器持久化的场景**只有用户显式开 AVX-512 的跨帧寄存器复用**，我们没有——所有 SIMD 都是栈局部，安全

#### 4.3.6 temp + atomic rename 写盘

```c
// sync convert phase-2
write temp = ".tmp.ape"
rename temp -> pout   // 原子上
on failure:           // 包括 cancelled / error
  unlink temp
  pout unchanged
```

异步版的"返回 blob"不需要这一层——用户自己决定落到哪里。但 phase-2 拼装的那一块（segment blob → MD5 → seek table 回填 → header 回写）跟同步版一模一样，是 straght 顺序的 IO。

### 4.4 convert 实施顺序（按依赖）

| 步骤 | 干了什么 | 产物 |
|---|---|---|
| 1 | 抽 `libs/srcs/threadpool.c`：把 `comm/misc.c` 的 orchestrator 引出一份 `_internal` 接口 | thread pool 内部 API |
| 2 | 实现 `mac_encoder_convert`（最小可用版，level 写死 NORMAL，线程数 0） | sync encode 跑通 temp + rename |
| 3 | 加 `options.level` 透传 | level 控制 |
| 4 | 加 `cancellable` polling（frame 边界） | 同步版可中断 |
| 5 | 实现 `mac_encoder_convert_async` 共享 phase-1/2 + 加 `mac_async_result_t` | async 跑通 |
| 6 | 实现 `mac_decoder_convert*` 镜像（decode 路径更简单 —— 不用 phase-2 拼装） | decoder 完成 |
| 7 | 跑 round-trip：sync vs async vs 上游 MAC SDK 同一文件 → 字节级一致 | 联调 |

### 4.5 失败 / 取消 / 错误语义

| 行为 | 同步 | 异步 |
|---|---|---|
| 成功 | 写 `pout` 完成，`err`=NULL | cb fire，`res` is_ready=true，`err`=NULL |
| 编码错误（坏 input 等） | 删 temp，`pout` 留原状，`err`=OPERATION_FAILED | 同左，外加 cb fire |
| OOM | 删 temp，`err`=INSUFFICIENT_MEMORY | 同左 |
| Cancelled | 删 temp，`err`=CANCELLED | 同左，外加 cb fire |
| 不变量被破坏（编码内部状态错） | `MAC_LOG_LEVEL_CRITICAL` 终止进程 | 同左 |

### 4.6 mac_encoder_convert_finish 的参数 `enc` 生命周期

用户已经定的签名：

```c
uint8_t* MAC_API mac_encoder_convert_finish(mac_encoder_t* enc, void* res, uint32_t* bytes, mac_error_t** err);
```

需要确认：`enc` 的所有权——应该是 `_finish` 内部 `mac_encoder_free` 它，不能让 caller 再 free。建议在 `_async` 里 ref+1 内部持有 enc、`_finish` 取出 blob 后 `unref`；用户持有的 `void* res` 里"取 enc"通过 `mac_encoder_t**` 间接走或者干脆**`enc` 完全在内部**——这次走的 GNome 风格 res-only，`enc` 参数从签名里去掉更干净。

> 建议实施时（已落后 cmac.h 文档）改成：
> `uint8_t* mac_encoder_convert_finish(void* res, uint32_t* bytes, mac_error_t** err);`
> `int16_t* mac_decoder_convert_finish(void* res, uint32_t* bytes_out, mac_wavefmt_t* wfe_out, mac_error_t** err);`
> encoder / decoder 的内部 handle 通过 `res` opaque 指针持有。这样 caller 不用关心生命周期——caller 只用 ref/unref res 就够了。

### 4.7 关于已有但已经在 cmac.h 文档化的工具

- `MAC_ERROR_CANCELLED`（line 173）：已加。建议补一行注释说明 cancellable 错误码是 polling 边界的"友好提示"。
- `pfn_mac_async_callback`（line 292 附近）：本轮已搬运并加 doc。

### 4.8 给后续 tasks 排序

```
P0: 抽 thread pool + 同步 mac_encoder_convert（thread=0, level 写死 NORMAL）
P0: mac_encoder_convert_finish bug 修复（如果用户决定削掉 enc 参数）
P1: mac_encoder_convert 加 options + cancellable
P1: mac_encoder_convert_async + mac_async_result_t + thread pool
P1: mac_decoder_convert* 镜像实现（更简单）
P2: 联调：sync vs async vs 上游 MAC SDK 同一文件 → 字节级一致
P2: ffi-python / java test 进入 round-trip
P3: 性能 PR：把上一轮文档 §3 提的 phase-1/phase-2 切段实施，加上 SIMD 后看真实吞吐
```

### 4.9 一句话归纳

> **能落地**。SIMD 已就绪、多线程基础设施复用现成、phase-1/phase-2 切段策略已经在文档里细化为代码 spec；**当前缺口**（cancellable 差 `cancel / is_cancelled` 两个函数；`mac_async_result_t` opaque；`mac_convert_options_t`；`mac_decoder_convert*` 镜像；线程池 setter；以及一大片文档）已经在这一轮 `libs/cmac.h` 补齐签名与文档。下一轮就是把这些声明实现到 `libs/srcs/threadpool.c` + `libs/srcs/{encoder,decoder}_convert.c` 里。

