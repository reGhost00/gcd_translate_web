# maclite2 编码 API 设计文档

> 配套实现:`maclite.h` (C 公开头) + `srcs/codec.h` (私有 C++ 内部头) + `srcs/encoder.cc` (C ABI 骨架)
>
> 上游参考:`docs/COMPRESS_MIGRATION.md` 中梳理的 `CompressFileW2 → CAPECompress → CAPECompressCreate → CAPECompressCore → CPrepare → CPredictorCompress → CBitArray` 调用链。
>
> 目标:把上游 C++ 接口(IAPECompress + CInputSource)翻译成统一的、不透明的、可在 C 与 C++ 项目里使用的纯 C 句柄型 API。

---

## 1. 设计原则

1. **不暴露任何 C++ 类名 / 内部概念。** 用户面对的永远是 `mac_codec_t *`、整数错误码、函数指针回调。
2. **高/低级 + 异步 三轨 API。** 用户能选最合适自己场景的轨道。
3. **错误码值与上游一致。** `MAC_ERR_*` 直接复用 `APE::ERROR_*` 数值,便于在某些场景移植。
4. **可移植 C 调用约定 `__stdcall`。** 这与上游保持一致,也方便 Windows 上 Winamp 插件复用。
5. **句柄多态。** 同一 `mac_codec_t *` 类型既能装编码器又能装解码器,内部 `kind` 区分。低层可以再拆。
6. **回调解耦。** 用户数据可以是任何东西(void*),通过回调送出/入。

---

## 2. 三轨 API 总体图

```
┌──────────────────────────────────────────────────────────────┐
│                      高  轨  (一站式)                        │
│                                                              │
│  mac_encoder_compress_wav_to_file(in, out, level, cbs)       │
│  mac_encoder_compress_full(usr, read_cb, write_cb, ...)      │
└──────────────────────────────────────────────────────────────┘

┌──────────────────────────────────────────────────────────────┐
│                  低  轨  (用户控制, 帧级)                     │
│                                                              │
│  mac_encoder_create_to_file(out, fmt, level, ...)            │
│      │                                                       │
│      ├─ mac_encoder_compress_frame           (整帧入栈)      │
│      ├─ mac_encoder_compress_frame_full      (回调读)        │
│      ├─ mac_encoder_compress_buffer          (取内部 buf)    │
│      │       └─ mac_encoder_compress_buffer_commit          │
│      └─ mac_encoder_compress_end(out_path)                   │
└──────────────────────────────────────────────────────────────┘

┌──────────────────────────────────────────────────────────────┐
│                  异  步  轨  (后台线程)                       │
│                                                              │
│  mac_encoder_compress_async(...)      ← 启动并立即返回      │
│      │                                                       │
│      ├─ mac_encoder_compress_progress()    ← 查询进度        │
│      ├─ mac_encoder_compress_cancel()      ← 取消            │
│      └─ mac_encoder_compress_finish(to_file, timeout_ms)     │
└──────────────────────────────────────────────────────────────┘

                       ╲  ╱
                        ╳
                       ╱  ╲
                mac_codec_destroy()
```

---

## 3. 三种"喂入 PCM"形式的语义映射

| 上游 C++ 接口 | maclite2 C API | 谁负责 buffer | 适合场景 |
|---|---|---|---|
| `CAPECompress::AddData(pcm, n)` (memcpy) | `mac_encoder_compress_frame(codec, pcm_full_frame)` | **调用方分配** 整一帧 | 用户已经在做整帧切片(实时流输入) |
| `CAPECompress::AddDataFromInputSource(src, ...)` | `mac_encoder_compress_frame_full(codec, usr, fill_cb)` | **库内部**锁 buffer,callback 直写 | 大文件 / 网络流 / 自定义容器 |
| `CAPECompress::LockBuffer / UnlockBuffer` | `mac_encoder_compress_buffer` + `_commit` | **库内部**,调用方 memcpy | 一帧之内的少量更新 |

> 三个入口最后都把累积的 PCM 汇入 `CAPECompressCreate::EncodeFrame`(`APECompressCreate.cpp:138`),区别只在于 buffer 谁拥有、谁提供。
>
> 内部对应:`EncoderImpl::PushFrame`、`EncoderImpl::PushBufFill`、`EncoderImpl::LockBuffer/CommitBuffer`(见 `srcs/encoder.cc`)。

---

## 4. 每个公共函数的详细契约

### 4.1 一站式高级轨

#### `mac_encoder_compress_wav_to_file`

```c
int32_t mac_encoder_compress_wav_to_file(
    const char            *in_path,
    const char            *out_path,
    int32_t                level,
    const mac_callbacks_t *cbs);
```

- **目标**:终极便利,等价上游 `CompressFileW(in, out, ...)`。
- **内部步骤**:
  1. 在 `srcs/wav_reader.cc` 里实现 `WavReader::Open(in_path)` 嗅探 RIFF/`WAVE`。
  2. 取 `fmt`(nChannels, nSamplesPerSec, wBitsPerSample, nBlockAlign)。
  3. 用 `mac_encoder_create_to_file` 拿到 `mac_codec_t *c`。
  4. 用 `cbs->on_progress` 驱动循环,内部循环调用 `WavReader::GetFrame` → `mac_encoder_compress_frame_full`。
  5. `mac_encoder_compress_end(c, nullptr)`(terminating bytes 已存于 `WavReader`)。
  6. `mac_codec_destroy(c)`。
- **错误传播**:
  - 找不到 RIFF 头 → `MAC_ERR_INVALID_INPUT_FILE`
  - `wBitsPerSample ∉ {8,16,24,32}` → `MAC_ERR_INPUT_FILE_UNSUPPORTED_BIT_DEPTH`
  - `nChannels < 1 || > 32` → `MAC_ERR_INPUT_FILE_UNSUPPORTED_CHANNEL_COUNT`
- **占位**:当前在 `encoder.cc:380-401` 仅返回 `MAC_ERR_UNDEFINED`,等待 `wav_reader.cc`。

#### `mac_encoder_compress_full`

```c
int32_t mac_encoder_compress_full(
    void                *io_user,
    mac_read_cb          read_cb,
    mac_write_cb         write_cb,
    const mac_wavefmt_t *fmt,
    int32_t              level,
    int64_t              n_total_bytes,
    const mac_callbacks_t *cbs);
```

- **目标**:纯数据流一站式。读侧是 `read_cb`,写侧是 `write_cb`。
- **循环条件**:
  - 当 `read_cb` 返回 0 → EOF,跳出
  - 当 `read_cb` 返回负数 → 视为错误码,返回该码
  - 当 `n_total_bytes > 0` 且已写入 ≥ `n_total_bytes` → 跳出
- **dest 文件**:不创建,完全依赖 `write_cb` 落地。

---

### 4.2 编码 codec 生命周期

#### `mac_encoder_create` / `mac_encoder_create_to_file`

```c
mac_codec_t * mac_encoder_create(
    void                *out_io_user,
    mac_write_cb         write_cb,
    const mac_wavefmt_t *fmt,
    int32_t              level,
    int64_t              n_total_bytes,
    const mac_callbacks_t *cbs,
    int32_t             *err);

mac_codec_t * mac_encoder_create_to_file(
    const char         *out_path,
    const mac_wavefmt_t *fmt,
    int32_t              level,
    int64_t              n_total_bytes,
    const mac_callbacks_t *cbs,
    int32_t             *err);
```

- **不变式**:
  - 返回 `mac_codec_t *`,内部 `kind == MAC_CODEC_KIND_ENCODER`,`enc` 已 `Init`。
  - 一旦 `Init` 成功,后续任何错误必须能 `End()` 清理(理由:即使 `End()` 失败,文件 descriptor 也是强一致的——上游 `FinalizeFile` 已经 `seek(0) → 重写 → seek(end)`,文件依然可读)。
  - `err` 字段可选,传入则必写。
- **成功返回的 codec**:
  - `mac_encoder_compress_*` 中的任意一个可以调用。
  - 接受三种喂入方式。
  - 直到调用 `mac_encoder_compress_end` 之后才能销毁。

#### `mac_encoder_compress_frame`

```c
int32_t mac_encoder_compress_frame(mac_codec_t *codec, const void *pcm_frame);
```

- **输入大小约束**:`pcm_frame` 长度必须严格等于一整帧字节数:
  - `nBlockAlign * blocks_per_frame(level)`,level → blocks_per_frame 见 `EncoderImpl::Init`(`encoder.cc:135-141`)。
- **对齐约束**:内部已 `nBlockAlign` 对齐(必需),否则 `CPrepare::Prepare` 中 `nTotalBlocks` 计算会出错。
- **调用频率**:每次调用内部只触发 **一次** `CAPECompressCreate::EncodeFrame`。
- **失败模式**:
  - 已 `End()` → `MAC_ERR_INVALID_FUNCTION_PARAMETER`
  - 用户 buffer ≠ full-frame → 不强制检查(后续 `EncodeOneFrame` 可能丢位,典型症状是乱码)→建议用户传 `MAC_ERR_BAD_PARAMETER`,留给 `commit_buffer` 校验。

#### `mac_encoder_compress_frame_full`

```c
int32_t mac_encoder_compress_frame_full(mac_codec_t   *codec,
                                        void          *read_user,
                                        mac_read_cb    fill_cb);
```

- **行为**:等价上游 `AddDataFromInputSource`(`APECompress.cpp:220-278`)。
- **内部循环**:
  1. `LockBuffer(buf, avail)`(拿 `avail = nFullFrame - buf_already_filled`)
  2. `want = min(avail, bytes_left)`(若用户给了 `n_total_bytes`)
  3. 向下对齐 `nBlockAlign`
  4. `fill_cb(read_user, buf, want)` → 实际填充字节数 `got`
  5. `got` 再按 `nBlockAlign` 对齐
  6. `CommitBuffer(got)`
- **`read_cb` 协议**:
  - 返回 ≥ 0:实际读取的字节数,= 0 表示 EOF
  - 返回 < 0:错误码,直接传出
- **是否循环**:**否**,每调一次只填 *一次* `LockBuffer`,期望用户在外层 `while` 驱动(等价 `CompressFileW2:493-511` 主循环)。

#### `mac_encoder_compress_buffer` / `mac_encoder_compress_buffer_commit`

```c
int32_t mac_encoder_compress_buffer(mac_codec_t *codec,
                                    void **out_buf,
                                    int64_t *out_avail);

int32_t mac_encoder_compress_buffer_commit(mac_codec_t *codec,
                                           int64_t     n_bytes_written);
```

- **目的**:让用户直接拿到库内一帧缓冲,memcpy 进去,**适合极致低延迟场景**(实时采集 → memcpy → commit)。
- **缓冲粒度**:`out_avail` 是一帧减已缓冲的字节数。
- **`buf` 生命周期**:**只**在下一次 `_commit` / `_end` / `_frame_full` / `_frame` 前有效。

#### `mac_encoder_compress_end`

```c
int32_t mac_encoder_compress_end(mac_codec_t *codec, const char *out_path);
```

- **行为**:
  1. 把 `buf_` 中残留的不足一帧 PCM 当作尾帧交给 `CAPECompressCreate`(走 `APECompress::ProcessBuffer(true)` 阈值 0 的路径)。
  2. 调 `CAPECompressCreate::Finish(pTerminatingData=可能来自 WavReader 的 terminating bytes 或 NULL, nTerminating, nWAVTerminating)`(`APECompressCreate.cpp:188-217`)。
     - 若 `out_path == NULL` ⇒ 走 `write_cb`,且数据已经写到 `wb` 前面;若 `mac_encoder_create_to_file` 则是写到文件。
     - 若 `out_path != NULL` ⇒ 用于"已有 `write_cb` 写到内存缓冲区,最后落盘"。暂为占位。
  3. `FinalizeFile` 自动 seek 回 0 重写 `APE_DESCRIPTOR`(MD5 + 总数据字节数)。
- **幂等性**:重复调用第二次起,直接返回 `MAC_ERR_INVALID_FUNCTION_PARAMETER`,且不再动文件。
- **替代上游**:`CAPECompress::Finish`(`APECompress.cpp:162-166`)。
- **错误传播**:
  - `FinalizeFile` 失败(IO)→ `MAC_ERR_IO_WRITE`
  - MD5 校验不匹配不应发生在编码端,只要 buffer 满了 + 完整 commit 就没问题。

---

### 4.3 异步轨

#### `mac_encoder_compress_async`

```c
mac_codec_t * mac_encoder_compress_async(
    void                *usr,
    mac_read_cb          read_cb,
    mac_write_cb         write_cb,
    const mac_wavefmt_t *fmt,
    int32_t              level,
    int64_t              n_total_bytes,
    const mac_callbacks_t *cbs,
    int32_t             *err);
```

- **内部动作**:
  1. 同步:构造 codec (相当于 `encoder_create`)
  2. 启动 `std::thread` 跑 `mac_encoder_compress_full` 的内部循环
  3. 立即返回 codec 指针
- **句柄语义**:
  - 返回后,**主线程不应再调用任何低级 `mac_encoder_compress_*`**(竞争)。
  - 只能调 `mac_encoder_compress_progress / cancel / finish / codec_destroy`。
- **后台终止**:`finish` 回收线程;若不调 `finish`,`destroy` 会内部 cancel + join。

#### `mac_encoder_compress_finish`

```c
int32_t mac_encoder_compress_finish(mac_codec_t *codec,
                                    const char  *to_file,
                                    int32_t      timeout_ms);
```

- **to_file**:
  - NULL ⇒ 仅回收线程
  - 非 NULL ⇒ 把已经在 `write_cb` 里累计的数据落盘(**前提:** 用户自己的 `write_cb` 把字节缓冲到了内存中,本接口还做不到不借助用户 `to_file` 的无缝落盘——实际设计留给用户用 `mac_write_cb` 把字节写到 `fopen` 的文件句柄即可,本参数主要是给"已在 `AsyncCtx::write_cb` 中把字节写到内存"的用户一个最终转存机会)
- **timeout_ms**:
  - 0 → 永久等待(`thread::join`)
  - >0 → 用 `std::future::wait_for`,到时间则 `detach()` 线程,返回 `MAC_ERR_INTERNAL`。
- **错误**:
  - 编码内部出错 → 返回后台保存的错误码(`c->bg_err`),但 codec 仍需 `destroy`。
  - timeout 到 → 返回 `MAC_ERR_INTERNAL`。

#### `mac_encoder_compress_progress`

```c
int32_t mac_encoder_compress_progress(mac_codec_t *codec);   /* 0..100 */
```

- 直接读 atomic 字段;`-1` 表示尚未启动。
- 实际值由后台线程调 `EncoderImpl::UpdateProgress` 写入。
- 进度估算:`(int)((double)done * 100.0 / (double)total)`,这是 `EncoderImpl::UpdateProgress` 的实现(对单轮 encode,total = `n_total_bytes`)。

#### `mac_encoder_compress_cancel`

```c
void mac_encoder_compress_cancel(mac_codec_t *codec);
```

- **当前实现是占位**:`encoder.cc:444-449`。
- **真正设计**:在 `AsyncCtx` 里加 `std::atomic<bool> cancelled`,并在传进线程的回调 wrapper 中:
  - `cbs.on_kill` 替换成检查 `cancelled` 的 lambda(返回 `MAC_KILL_FLAG_STOP`)
  - 后台线程在 `mac_encoder_compress_full` 的循环里,每次 `read_cb` 前先看一眼 atomic,如果置 1 则跳出循环并 `End()`。
- **注意点**:`MAC_KILL_FLAG_STOP` 只能向前传递到 `EncoderImpl::End()`,而 `End()` 之后才能安全释放资源。

---

### 4.4 错误码

| 名称 | 值 | 何时返回 |
|---|---:|---|
| `MAC_OK` | 0 | 成功 |
| `MAC_ERR_IO_READ` | 1000 | `read_cb` / 文件读失败 |
| `MAC_ERR_IO_WRITE` | 1001 | `write_cb` / 文件写失败 |
| `MAC_ERR_INVALID_INPUT_FILE` | 1002 | WavReader 嗅不到头 |
| `MAC_ERR_INVALID_OUTPUT_FILE` | 1003 | create_to_file 打不开 |
| `MAC_ERR_INPUT_FILE_TOO_LARGE` | 1004 | header / terminating 超过 8 MiB |
| `MAC_ERR_INPUT_FILE_UNSUPPORTED_BIT_DEPTH` | 1005 | 非 8/16/24/32 |
| `MAC_ERR_INPUT_FILE_UNSUPPORTED_SAMPLE_RATE` | 1006 | 暂未使用 |
| `MAC_ERR_INPUT_FILE_UNSUPPORTED_CHANNEL_COUNT` | 1007 | 通道数越界 |
| `MAC_ERR_INPUT_FILE_TOO_SMALL` | 1008 | PCM 字节数为 0 |
| `MAC_ERR_INVALID_CHECKSUM` | 1009 | 仅 `FinalizeFile`,正常路径不会触发 |
| `MAC_ERR_INVALID_FUNCTION_PARAMETER` | 1012 | 重复 End / 销毁后调用 |
| `MAC_ERR_INSUFFICIENT_MEMORY` | 2000 | new 失败 |
| `MAC_ERR_USER_STOPPED_PROCESSING` | 4000 | `cbs.on_kill` 返回 STOP |
| `MAC_ERR_BAD_PARAMETER` | 5000 | 空指针 / level 越界 |
| `MAC_ERR_TOO_MUCH_DATA` | 6000 | buf 满 |
| `MAC_ERR_CANCELLED` | 7000 | 主动取消 |
| `MAC_ERR_INTERNAL` | 8000 | 线程 join 失败 / timeout |
| `MAC_ERR_UNDEFINED` | -1 | 未实现 / 暂未设置 |

> `mac_strerror(code)` 已实现,虽然当前简单返回 `MAC_ERR_<n>` 但接口稳定。

---

## 5. 内部数据流(横向时序图)

下面以 `mac_encoder_compress_frame_full` 的一次调用为例,展示 C API 到 APE 上游的完整链路:

```
用户
  │
  ▼
mac_encoder_compress_frame_full(c, usr, fill_cb)
  │  (mac_codec_t *c 持有 EncoderImpl + WriteBackend)
  ▼
EncoderImpl::PushBufFill(usr, fill_cb)
  │
  │  1. LockBuffer → &buf_[buf_tail_], avail
  │  2. nBytesToRead = min(avail, bytes_left)
  │                   ↳ 向下对齐 nBlockAlign
  │  3. got = fill_cb(usr, buf, nBytesToRead)
  │     ↳ 上游 CInputSource::GetData
  │  4. got% nBlockAlign == 0 ?
  │
  ▼
EncoderImpl::CommitBuffer(got)
  │
  │  buf_tail_ += got
  │  if (buf_tail_ >= buf_.size()):
  │      EncodeOneFrame(buf_.data())
  │      memmove 滑窗
  │
  ▼  (下一步真做)
CAPECompressCreate::EncodeFrame(pcm, frame_bytes)
  │
  │  worker = m_spAPECompressCore[next_worker]
  │  worker->WaitUntilReady()           ← 阻塞,等上一帧
  │  if (worker->GetFrameBytes() > 0)  ← 前一帧就绪
  │      WriteFrame(prev_buf, prev_bytes)
  │          ├─ SetSeekByte(idx++, pos)
  │          ├─ FixupFrame(...)        ← 上一帧尾巴移到本帧头
  │          ├─ MD5.AddData(buf, nBytes/4*4)
  │          ├─ m_spIO->Write(buf, nBytes/4*4)
  │          └─ m_nFinalWord / m_nFinalBytes
  │  worker->EncodeFrame(pcm, frame_bytes)
  │      memcpy 入 worker 的 m_spInputData
  │      m_semProcess.Post()
  │
  ▼ (worker 线程异步)
CAPECompressCore::Run()
  │  Wait(m_semProcess)
  │  Encode(m_spInputData, m_nInputBytes)
  │      ├─ ResetBitArray
  │      ├─ Prepare → CPrepare::Prepare → CRC / X,Y 转换 / special code
  │      ├─ per channel:
  │      │     m_aryPredictors[k]->Flush()
  │      │     m_spBitArray->FlushState(states[k])
  │      ├─ FlushBitArray
  │      ├─ for z: m_spBitArray->EncodeValue(
  │      │           m_aryPredictors[k]->CompressValue(...),
  │      │           states[k])
  │      ├─ BitArray.Finalize()
  │      └─ BitArray.AdvanceToByteBoundary()
  │  Post(m_semReady)
```

---

## 6. 文件清单与下一步拆分

| 已经写好的 | 内容 |
|---|---|
| `maclite2/maclite.h` | 完整公共 C 头 |
| `maclite2/srcs/codec.h` | 内部 C++ 类 `EncoderImpl` / `WriteBackend` / `WavReader` 声明 |
| `maclite2/srcs/encoder.cc` | 公开 C ABI 骨架 + `EncoderImpl::Init/PushFrame/PushBufFill/LockBuffer/CommitBuffer/End` 实现 |

**还需要补的 .cc 文件(按依赖顺序)**:

| 路径 | 任务 | 依赖 |
|---|---|---|
| `srcs/io.cc` | 实现 `FileWriteBackend`(已在 encoder.cc 内完成) + `CallbackWriteBackend`(已完成) + `StdLibFileIO`/`WinFileIO` adapter,把 write backend 与上游 `IAPEIO` 互换;`MemoryWriteBackend`(可选,用于 pipe) | 仅 stdio/Win32 |
| `srcs/wav_reader.cc` | 嗅探 RIFF/WAVE 头,实现 `WavReader`:对 `WAVE_FORMAT_PCM` 解 `fmt ` chunk,对 `IEEE_FLOAT`/`EXTENSIBLE` 子集也支持;提供 `GetFrame` → 一次性给 `nBlockAlign * N` 字节 PCM 块 | 标准 C stdio |
| `srcs/encoder_hub.cc` | 把 `EncoderImpl::EncodeOneFrame` / `End` 真正接到 `APECompressCreate::EncodeFrame / FinalizeFile`(把 `wb_` 包成 `IAPEIO` 实现通过 `std::unique_ptr` 管理,实现 `IAPEIO::Write/Seek/GetPosition/Create/Delete/...`) | codec.h |
| `srcs/bit_array.cc` | 搬运 `Source/MACLib/BitArray.{h,cpp}`,命名空间 `ape`,对外仅暴露 `CBitArray` | 上游 |
| `srcs/prepare.cc` | 搬运 `Prepare.{h,cpp}` 的 `Prepare`(Unprepare 留给解码器) | 上游 |
| `srcs/predictor_compress.cc` | 搬运 `NewPredictor.{h,cpp}` 的 `CPredictorCompress`;**删除** 文件末尾 `#include "Interim.h"` | 上游 |
| `srcs/predictor.h` | 抽象接口 `IPredictorCompress` | 上游 |
| `srcs/nn_filter.cc` | 搬运 `NNFilter.{h,cpp}`,改写 SIMD 派发,删除 NEON/RVV/AltiVec 分支,删除 Interim 分支 | 上游 |
| `srcs/nn_filter_kernels.cc` | SSE2/SSE4.1/AVX2/AVX512(含 VBMI2)的 inline 实现,**单文件** | 上游 4 个文件合并 |
| `srcs/ape_macros.h` | `APE_COMPRESSION_LEVEL_*`、`APE_FORMAT_FLAG_*`、`WAVEFORMATEX` 本机字节序版本、`APE_CLEAR`/`APE_NULL`/... | 搬运 All.h 的部分内容 |
| `srcs/crc.cc`,`srcs/md5.cc`,`srcs/roll_buffer.h`,`srcs/scaled_filter.h`,`srcs/atomic_sem.h` | 标准搬运 | — |
| `srcs/ape_version_flag.h` | `APE_VERSION_FLAG_INTERIM = (1 << 0)` 留下,但**整个 `Interim.h` 不引入** | — |
| `srcs/thread_pool.h/.cc`(可选) | `CThread` + `CSemaphore` 的 std::thread 实现 | pthread / std |
| `CMakeLists.txt` 修订 | 加入新 .cc 文件,继续坚持 "只 GCC/Clang,只 x86" | 当前未变 |
| `docs/COMPRESS_MIGRATION.md` | 已写,作为长期参考 | — |

---

## 7. 同步 / 异步 / 取消 / 错误的语义要点

| 现象 | 处理 |
|---|---|
| `finish` 时 `bg_thread` 仍在跑 | 默认 join;若 timeout 到则 `detach`,**不再** 等待该线程。**注意**:detach 后线程会继续持有 `AsyncCtx` 的所有权,可能要靠 `shared_ptr` 延长其生命周期。 |
| `End()` 重复调用 | 第二次起返回 `MAC_ERR_INVALID_FUNCTION_PARAMETER`,文件不再被改。 |
| `LockBuffer` 返回空 buf | 当前一帧刚被填到满 ⇒ `MAC_ERR_TOO_MUCH_DATA`,用户应该改用 `mac_encoder_compress_frame` 走已积累的 buf。 |
| `End()` 时 `bytes_left_ > 0` | 上游 `CAPECompress::ProcessBuffer(true)` 把阈值降为 0 提交尾帧即可;此时输入不再读、写尾帧。 |
| 文件输出突然 destroy | `mac_codec_destroy` 检测到 `bg_running` 会先 cancel + join;在同步模式若未调 `End`,会先内部 `End(force=true)`,然后释放资源。**注意**:实际可能写出"未完成 APE 文件",`cFileMD5` 还未回填。**目前阶段不承诺** 中途 destroy 是安全的,符合上游一致。 |
| `cancel` | 当前是空动作(见 §4.3 的"真正设计")。下一版要:`AsyncCtx::cancelled` + 包装 `on_kill`。 |

---

## 8. 测试计划

1. **同步一站式**:`mac_encoder_compress_wav_to_file` 输入已知 WAV,核对输出:
   - `cFileMD5` 与上游 COMPRESS_MIGRATION.md §7 列表正确
   - `nTotalFrames` 在解码端能正确播放
2. **异步**:后台线程跑同一文件,中途调用 `progress` / `cancel` 验证行为
3. **浮点 PCM**:`wFormatTag == 3 (IEEE_FLOAT)` 路径
4. **24 bit / 6 通道**:校验 mid-side / LFE 直通
5. **压力**:`n_total_bytes == -1`(未知长度)→`bUnknownLength` 路径,循环 `PushBufFill`,`read_cb` 在 EOF 时返回 0
6. **错误传播**:制造 IO 失败,确认错误码正确

---

## 9. 与下游 C 项目集成

集成方只要：
- 链接 `libmaclite.a`
- include 一个头:`#include "maclite.h"`
- 不用关心 C++ ABI 版本,完全 ABI 兼容 C

```c
#include "maclite.h"
#include <stdio.h>

static int32_t read_cb(void *u, void *buf, int64_t n) {
    return (int32_t)fread(buf, 1, (size_t)n, (FILE*)u);
}
static int64_t write_cb(void *u, const void *buf, int64_t n) {
    return fwrite(buf, 1, (size_t)n, (FILE*)u) == (size_t)n ? n : -MAC_ERR_IO_WRITE;
}

int main(int argc, char **argv) {
    mac_wavefmt_t fmt = {0};
    fmt.wFormatTag    = 1;          /* PCM */
    fmt.nChannels     = 2;
    fmt.nSamplesPerSec= 44100;
    fmt.wBitsPerSample= 16;
    fmt.nBlockAlign   = 4;
    fmt.nAvgBytesPerSec = 44100 * 4;

    mac_callbacks_t cbs = {0};

    int32_t rc = mac_encoder_compress_wav_to_file(
        argv[1], argv[2], MAC_LEVEL_NORMAL, &cbs);

    if (rc != MAC_OK) {
        fprintf(stderr, "encode failed: %s\n", mac_strerror(rc));
        return 1;
    }
    return 0;
}
```

下一阶段 `covert` 工具会按这个模式改写。
