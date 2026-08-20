# mac_encoder_convert 设计记录

本文记录当前 `mac_encoder_convert` 在现有代码基础上的推荐实现方向，重点回答：

1. 一个 APE frame 大概多长时间 / 多少字节
2. `mac_convert_t` 是否适合作为链式任务节点
3. “每个节点完成后等待下一个节点完成，因此主线程只等第一个节点”这套模型是否成立

---

## 1. 一个 APE frame 大概多长时间 / 多少字节？

当前默认整帧大小来自：

- `cmac/libs/srcs/encoder.c:69`
  - `MAC_ENCODE_DEFAULT_SAMPLES_PER_BLOCK = 73728`

也就是 **1 个完整 APE frame = 73728 个 PCM sample frames**。

### 1.1 时长

```text
frame_seconds = samples_per_block / sample_rate
```

常见采样率下：

| 采样率 | 1 个 APE frame 时长 |
| --- | --- |
| 44100 Hz | 73728 / 44100 ≈ **1.672 s** |
| 48000 Hz | 73728 / 48000 = **1.536 s** |
| 96000 Hz | 73728 / 96000 = **0.768 s** |

因此：

- **30 秒** 大约是  
  - 44.1k：18 个 APE frame  
  - 48k：20 个 APE frame
- **10 秒** 大约是  
  - 44.1k：6 个 APE frame  
  - 48k：7 个 APE frame

### 1.2 字节数

#### 编码输入侧：对应多少 PCM 字节

```text
pcm_bytes_per_full_frame = samples_per_block * block_align
```

16-bit PCM 下：

| 声道 | block_align | 1 个完整 frame 对应 PCM 字节 |
| --- | --- | --- |
| mono | 2 | 73728 * 2 = **147456 B** |
| stereo | 4 | 73728 * 4 = **294912 B** |

#### 解码输入侧：APE 文件里 1 个 frame 占多少字节

这个**不固定**，取决于：

- 音频内容
- 压缩级别
- 是否最后短帧

应通过 seek table 计算：

```text
frame_bytes[i] = seek[i + 1] - seek[i]
```

所以：

- **编码**：更适合按 **PCM sample frame** 切段
- **解码**：更适合按 **APE frame index** 切段

---

## 2. `mac_convert_t` 结构建议

你现在倾向于类似：

```c
typedef struct _mac_convert {
    mac_vfs_source_t core;
    struct _mac_convert* next;
    mac_encoder_t* enc;
    pthread_t th;
    uint64_t offset, range; /* 要处理的帧 */
    uint32_t idx;
} mac_convert_t;
```

### 2.1 方向上是可行的

但有两个建议：

1. `offset/range` 不要保持抽象名，最好直接写单位
2. 编码和解码最好分开命名，不要共用同一套 frame 单位

### 2.2 编码侧推荐字段

```c
typedef struct _mac_encode_job {
    mac_vfs_source_t core;
    struct _mac_encode_job* next;
    pthread_t th;

    uint64_t pcm_offset_frames;   /* PCM sample frame */
    uint64_t pcm_range_frames;    /* PCM sample frame */
    uint32_t idx;
    bool is_last;

    uint8_t* apef;
    uint32_t apef_bytes;          /* !!! 单独字段，不要复用 range */

    bool failed;
    mac_error_code_e err_code;
} mac_encode_job_t;
```

### 2.3 解码侧推荐字段

```c
typedef struct _mac_decode_job {
    mac_vfs_source_t core;
    struct _mac_decode_job* next;
    pthread_t th;

    uint64_t ape_frame_offset;    /* APE frame index */
    uint64_t ape_frame_count;     /* APE frame count */
    uint32_t idx;
    bool is_last;

    bool failed;
    mac_error_code_e err_code;
} mac_decode_job_t;
```

### 2.4 为什么不要复用 `range`

这是最重要的一点。

**编码阶段的 `range` 表示 PCM sample frame 数；**
**assembly 阶段需要的又是该 job 产出的字节数。**

这两个量不是一个维度。

因此请不要做这种事情：

```c
job->range = pcm_frames;   // 先表示输入 PCM frame
...
job->range = apef_bytes;   // 后面又改成输出字节数
```

这会导致：

- spawn 条件判断混乱
- assembly 遍历时难以读懂
- 很容易写出“前面按帧算、后面按字节算”的 bug

**正确做法是拆成两个字段：**

- `pcm_range_frames`
- `apef_bytes`

---

## 3. 编码用 PCM frame、解码用 APE frame —— 这个倾向是对的

我同意这个拆分。

### 编码

编码侧拿到的是：

- `sample_rate`
- `block_align`
- `samples_per_block`
- `total_pcm_frames`

这时切段最自然的是：

- `offset/range` 用 **PCM sample frame**

因为输入文件 seek 也更直接：

```text
byte_offset = data_offset + pcm_offset_frames * block_align
```

### 解码

解码侧拿到的是：

- `total_frames`
- `blocks_per_frame`
- `final_frame_blocks`
- `seek_table64`

这时切段最自然的是：

- `offset/range` 用 **APE frame index**

因为文件字节边界由 seek table 直接给出，不需要反推。

---

## 4. “链式 spawn + 父线程 join 子线程”模型能不能成立？

### 4.1 结论

**可以成立。**

也就是说，你可以设计成：

1. 当前节点处理自己的数据
2. 如果后面还有足够多的数据，并且线程数还没到上限，就创建一个 `next`
3. 当前节点在退出前 `pthread_join(next->th, NULL)`
4. 主线程只需要 `pthread_join(head->th, NULL)`

这样会形成一条“完成链”：

```text
head join child
child join grandchild
grandchild join ...
```

因此：

> **主线程等第一个节点完成，确实可以表示所有数据都已经处理完毕。**

---

### 4.2 但成立有前提

必须同时满足下面几个条件：

#### 条件 1：每个节点最多只生成一个 `next`

如果一个节点可能生成多个 child，那么结构就变成树，不再是链。

一旦变成树：

- `join(head)` 只能保证 head 自己退出
- 不能自动保证整棵树都退出

所以这个模型只适合：

- **线性链**
- 不是 DAG
- 更不是 fork-join 树

#### 条件 2：父节点必须 `pthread_join(next->th)`，不能只轮询 done 标志

`done` 只代表“逻辑完成”。

它**不代表**：

- 线程句柄资源已经释放
- 线程栈已被回收
- 子线程不会再写状态

所以必须是真正的：

```c
if (job->next)
    pthread_join(job->next->th, NULL);
```

#### 条件 3：`next` 只能在 `pthread_create()` 成功后发布

安全顺序是：

1. 初始化 child 结构
2. `pthread_create(&child->th, ...)`
3. 若成功，再让父节点把 `next = child`

不要先写 `next`，再试图创建线程。

否则父节点尾部可能去 join 一个并未真正启动的 child。

#### 条件 4：错误必须沿链向前传播

即使 `join` 成立，仍然要有：

- `failed`
- `err_code`

父线程 `join(child)` 之后，要检查 child 是否失败，并把错误继续往前传。

不然主线程虽然只 join head，但拿不到深层节点的失败原因。

---

## 5. 对你这版“30 秒起步、剩余 > 10 秒再开子线程”的判断

### 5.1 策略本身是合理的

对于编码，先把：

```text
30 秒
10 秒
```

都换算成 **PCM sample frame**，再对齐到 `samples_per_block` 即可。

例如：

```text
chunk_pcm_frames = align_up(30 * sample_rate, samples_per_block)
min_tail_pcm_frames = align_up(10 * sample_rate, samples_per_block)
```

这样：

- 除最后一段外，所有 segment 都是完整 frame 边界
- 不会把中间某段切成短帧

### 5.2 推荐的 spawn 条件

链式模型里，worker 可以在开始时做一次判断：

```c
remain = total_pcm_frames - (job->pcm_offset_frames + job->pcm_range_frames);
if (remain > min_tail_pcm_frames && live_threads < cpu_count) {
    spawn_next(...);
}
```

也就是说：

- **30 秒** 是“当前节点大概处理多大一段”
- **10 秒** 是“后面还剩多少时才值得再开一个线程”

这套判定是合理的。

---

## 6. 但我建议注意这 3 个实现细节

### 6.1 线程计数最好单独维护，不要拿 `idx` 或 `njob` 兼做多重语义

建议有两个概念：

- `idx`：逻辑顺序编号（assembly 排序用）
- `live_threads` / `spawned_jobs`：调度计数

不要混在一个字段里。

### 6.2 `next` 适合做生命周期链，不适合做调度依据

也就是说：

- `next` 的职责是：**join / free / error forward**
- 调度依据仍然应该看：
  - `offset`
  - `range`
  - `total`
  - `cpu_count`

不要写成“如果 next 为空就说明后面没工作”。

### 6.3 当前节点的 frame 区间不要在运行后被重写

最典型的错误是：

```c
job->pcm_range_frames = ...;  // 输入范围
...
job->pcm_range_frames = produced_bytes; // 又拿来放输出字节数
```

一旦这么做：

- 后续 child spawn 逻辑
- 调试日志
- assembly 排查

都会非常混乱。

正确做法仍然是：

- 输入区间字段不变
- 输出结果字段单独记录

---

## 7. 是否比“固定 worker 数 + 原子领任务”更推荐？

### 7.1 链式模型的优点

1. 主线程逻辑简单
   - 只 `join(head)`

2. 比较贴近你现在的思维模型
   - “从一个节点开始逐步扩张”

3. 生命周期天然串起来
   - 不需要 main thread 维护复杂的 join 列表

### 7.2 链式模型的缺点

1. worker 同时承担：
   - 编码
   - 扩张
   - join child
   - 回传错误

2. 一旦以后想从“一条链”升级成“多分支并发”，结构会很快变复杂

3. 调试时更像递归展开，不如固定 worker 池直观

### 7.3 我的判断

如果你现在明确想要的是：

- **从一个节点开始**
- **根据剩余量继续扩张**
- **主线程只等头节点**

那么这套链式模型**完全可以作为第一版实现**。

它不是错的，只是要把边界条件做严。

---

## 8. 对当前实现的特别提醒

你现在的代码已经有链式雏形：

- job 里有 `pthread_t th`
- worker 末尾 `pthread_join(child->th, NULL)`
- 主线程只 `pthread_join(ctx.jobs->th, NULL)`

也就是“head 完成 == 全链完成”的骨架已经有了。

但是为了避免把 bug 带大，我建议你检查这两类问题：

1. **spawn 条件是否只用“输入 frame 单位”计算**
   - 不能混入输出字节数

2. **输入区间字段是否被复用成输出字段**
   - 例如 `range` 既表示 PCM frame，又被改成 `apef` 字节数

如果有这类复用，链式 join 虽然成立，**但数据分段和 assembly 仍然会错**。

---

## 9. 最终建议

### 我建议你现在就这么做

1. 保留链式模型
2. 保留“主线程只等第一个节点”
3. 编码侧用：
   - `pcm_offset_frames`
   - `pcm_range_frames`
4. 额外增加：
   - `apef`
   - `apef_bytes`
   - `failed`
   - `err_code`
   - `is_last`
5. 父节点退出前必须：
   - `pthread_join(next->th, NULL)`
   - 合并 `next->failed / err_code`

### 一句话结论

> **可以这样做。只要每个节点最多只生成一个 child，并且父节点在退出前显式 join 子节点，那么主线程只等第一个节点完成，就可以等价表示整条链上的所有数据都已处理完毕。**

但实现上请务必把：

- **输入区间**
- **输出字节数**

拆成不同字段，不要复用 `range`。
