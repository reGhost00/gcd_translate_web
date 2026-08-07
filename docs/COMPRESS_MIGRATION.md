# CompressFileW 编码路径迁移文档

> 目标项目：**maclite2** —— 基于 Monkey's Audio 13.18 / APE 3.99 核心代码裁出来的全新、独立的精简版 C 静态库。
>
> 范围：本文档覆盖从顶层便捷函数 `CompressFileW / CompressFileW2` 一路下降到单帧 range coder 的完整编码链路,作为 maclite2 高级编码 API 首次落地的设计蓝图。
>
> 前提约束(与 maclite2/readme.md 一致):
> - 编码输入**仅接受 PCM**(8/16/24/32-bit),不接受 WAV/AIFF/W64/SND/CAF 整文件转换
> - 接受通过流式 `AddData` 喂入整数 PCM
> - **不考虑** < 3990 的旧格式,**不考虑** `Interim.h` 24bit 错误补救
> - 仅面向 x86 gcc/clang/appleclang
> - 对外接口要求是 **ABI 兼容 C**

---

## 0. 顶层调用链(鸟瞰)

```
用户代码
  └─ mac_encoder_open(...) / mac_encoder_write(...) / mac_encoder_close(...)
       (maclite2 新增的 C 封装,本迁移文档要做的事)

底层真实链路(对照上游 ape 上实现):

  CompressFileA (char*)
    └─ ANSI→UTF-N 转换 ─────► CompressFileW
  CompressFileW (apertive wrapper)
    └─► CompressFileW2 (MACLib.cpp:438)            ← “一站式整文件压缩”
           ├─ CInputSource::CreateInputSource        (消除:maclite2 不读文件)
           ├─ CreateIAPECompress                     ◄── new CAPECompress
           ├─ spAPECompress->Start(...)              ◄── CAPECompressCreate::Start
           ├─ while (...)  AddDataFromInputSource ◄── CAPECompress::AddDataFromInputSource
           │      └─► AddData / LockBuffer + UnlockBuffer
           │      └─► ProcessBuffer
           │             └─► EncodeFrame             (单帧 N 字节)
           │                  └─► CAPECompressCreate::EncodeFrame (以 worker 异步)
           │                       └─► CAPECompressCore::Encode
           │                             ├─ Prepare (CPrepare::Prepare)
           │                             ├─ PredictorCompress<INTTYPE,DATATYPE>::CompressValue
           │                             │    ├─ Stage1: ScaledFirstOrderFilter
           │                             │    ├─ Stage2: 自适应 MA (9 系数)
           │                             │    └─ Stage3: NNFilter (含 SIMD 派发)
           │                             └─ CBitArray::EncodeValue (range coder)
           └─ Finish → FinalizeFile (写 APE_DESCRIPTOR / APE_HEADER / seek table / MD5)
```

**maclite2 改造重点**:`CompressFileW2` 的工厂函数不会出现在 maclite2 中(没有 WAV 头解析)。我们要实现的是 **`CAPECompress::Start / AddData / Finish` 这条 PCM 流**,把它包成 `mac_encoder_*` 系列 C 接口。

---

## 1. 涉及的文件清单

| 用途 | 上游文件(`D:\dev\MAC_1318_SDK\Source\...`) | 行 |
|---|---|---|
| 顶层 `CompressFileW / CompressFileW2` | `MACLib/MACLib.cpp` | 412-415 / 438-535 |
| 一站式接口声明 | `Shared/MACLib.h` | 584/591/598 |
| 用户面接口 `IAPECompress` | `Shared/MACLib.h` | 411-545 |
| 异步/缓冲封装 | `MACLib/APECompress.h` `.cpp` | 整个 |
| 多帧调度 + 文件框架 | `MACLib/APECompressCreate.h` `.cpp` | 整个 |
| 单帧编码核心(worker) | `MACLib/APECompressCore.h` `.cpp` | 整个 |
| 位深归一化 / L,R→X,Y / CRC / special-code | `MACLib/Prepare.h` `.cpp` | 整个 |
| Range coder 写端 | `MACLib/BitArray.h` `.cpp` | 整个 |
| 三段预测器 | `MACLib/Predictor.h`(interface),`NewPredictor.h` `.cpp` | 整 |
| 一阶去相关器 | `Shared/ScaledFirstOrderFilter.h` | 整 |
| 自适应 NN 主干 | `MACLib/NNFilter.h` `.cpp` `.cpp` | 整 |
| SIMD 实现(本版仅用 SSE2/SSE4.1/AVX2/AVX512) | `MACLib/NNFilterGeneric.cpp` `NNFilterSSE2.cpp` `NNFilterSSE4.1.cpp` `NNFilterAVX2.cpp` `NNFilterAVX512.cpp` | 整 |
| Float ↔ APE 整数变换 | `MACLib/FloatTransform.h` `.cpp` | 整 |
| MD5(A1v 哈希走查用) | `MACLib/MD5.cpp` + `Shared/MD5.h` | 整 |
| MD5 提供给 APEHeader finalize | `MACLib/MD5Helper`(MD5.cpp 内 cmd5helper) | 整 |
| 滚动历史缓冲 | `Shared/RollBuffer.h` | 整 |
| 帧推进信号量 | `Shared/Thread.h`/`.cpp`,`Semaphore.h`/`.cpp` | 整 |
| I/O 抽象 | `Shared/IAPEIO.h` | 整 |
| 输入 PCM 字节序转换 | `Shared/GlobalFunctions.h`/`.cpp`(`SwitchBufferBytes`、`ConvertU32LE` 等) | 整 |
| CRC32 | `Shared/CRC.h`/`.cpp` | 整 |
| CPU 特性探测 | `Shared/CPUFeatures.h`/`.cpp` | 整 |
| 进度回调 | `MACLib/MACProgressHelper.h`/`.cpp` | 整 |
| 平台基础设施 | `Shared/All.h`、`Warnings.h`、`WindowsEnvironment.h`、`NoWindows.h`、`Version.h`、`SmartPtr.h`、`Thread`、`Semaphore` | 整 |
| **ApeError 全集**(由 `ERROR_SUCCESS` 起) | `Shared/All.h:419-463` | — |
| 版本常量 | `Shared/All.h:143-148`,`Shared/Version.h` | — |

**需要明确删除**:`Source/MACLib/Interim.h`(及 `NewPredictor.h:99`、`NNFilterGeneric.cpp:87`、`APEDecompressCore.cpp:8` 对它的 `#include`),它是 24-bit 文件的 legacy 兼容补丁,maclite2 决定不兼容历史错误文件。

---

## 2. 关键数据类型/常量/宏(必须照搬)

### 2.1 错误码(`Shared/All.h:419-463`)

| 名称 | 值 |
|---|---|
| `ERROR_SUCCESS` | `0` |
| `ERROR_IO_READ` / `IO_WRITE` | 1000 / 1001 |
| `ERROR_INVALID_INPUT_FILE` / `_OUTPUT_FILE` | 1002 / 1003 |
| `ERROR_INPUT_FILE_TOO_LARGE` | 1004 |
| `ERROR_INPUT_FILE_UNSUPPORTED_BIT_DEPTH` | 1005 |
| `ERROR_INPUT_FILE_UNSUPPORTED_SAMPLE_RATE` | 1006 |
| `ERROR_INPUT_FILE_UNSUPPORTED_CHANNEL_COUNT` | 1007 |
| `ERROR_INPUT_FILE_TOO_SMALL` | 1008 |
| `ERROR_INVALID_CHECKSUM` | 1009 |
| `ERROR_INVALID_FUNCTION_PARAMETER` | 1012 |
| `ERROR_INSUFFICIENT_MEMORY` | 2000 |
| `ERROR_USER_STOPPED_PROCESSING` | 4000 |
| `ERROR_BAD_PARAMETER` | 5000 |
| `ERROR_APE_COMPRESS_TOO_MUCH_DATA` | 6000 |
| `ERROR_UNDEFINED` | -1 |

### 2.2 压缩级别与文件格式常量(`Shared/MACLib.h:73-91`)

```c
#define APE_COMPRESSION_LEVEL_FAST          1000
#define APE_COMPRESSION_LEVEL_NORMAL        2000
#define APE_COMPRESSION_LEVEL_HIGH          3000
#define APE_COMPRESSION_LEVEL_EXTRA_HIGH    4000
#define APE_COMPRESSION_LEVEL_INSANE        5000

#define APE_FORMAT_FLAG_8_BIT               (1 << 0)   // 已废弃,仅用作位旗标
#define APE_FORMAT_FLAG_CRC                 (1 << 1)   // 已废弃
#define APE_FORMAT_FLAG_HAS_PEAK_LEVEL      (1 << 2)   // 已废弃
#define APE_FORMAT_FLAG_24_BIT              (1 << 3)   // 已废弃
#define APE_FORMAT_FLAG_HAS_SEEK_ELEMENTS   (1 << 4)
#define APE_FORMAT_FLAG_CREATE_WAV_HEADER   (1 << 5)
#define APE_FORMAT_FLAG_AIFF                (1 << 6)   // maclite2 不再需要
#define APE_FORMAT_FLAG_W64                 (1 << 7)
#define APE_FORMAT_FLAG_SND                 (1 << 8)
#define APE_FORMAT_FLAG_BIG_ENDIAN          (1 << 9)
#define APE_FORMAT_FLAG_CAF                 (1 << 10)
#define APE_FORMAT_FLAG_SIGNED_8_BIT        (1 << 11)
#define APE_FORMAT_FLAG_FLOATING_POINT      (1 << 12)

#define CREATE_WAV_HEADER_ON_DECOMPRESSION  -1
#define MAX_AUDIO_BYTES_UNKNOWN             -1
```

### 2.3 通道数上下限(`Shared/All.h:389-390`)

```c
#define APE_MINIMUM_CHANNELS 1
#define APE_MAXIMUM_CHANNELS 32
```

### 2.4 文件结构(均为 `#pragma pack(push, 4)` —— `Shared/MACLib.h:103,189-223`)

```c
struct APE_DESCRIPTOR {            // 总 52 字节
    char   cID[4];                 // 'MAC ' 或 'MACF'
    uint16 nVersionEncoder;        // APE_FILE_VERSION_NUMBER = 3990 (LE)
    uint16 nVersionProgram;        // (APE_VERSION_MAJOR*1000 + REV*10) (LE)
    uint32 nDescriptorBytes;       // sizeof(APE_DESCRIPTOR)
    uint32 nHeaderBytes;           // sizeof(APE_HEADER)
    uint32 nSeekTableBytes;        // nMaxFrames * 4
    uint32 nHeaderDataBytes;       // 0 或用户传进来的 header
    uint32 nAPEFrameDataBytes;     // 低 32 位
    uint32 nAPEFrameDataBytesHigh; // 高 32 位
    uint32 nTerminatingDataBytes;
    uint8  cFileMD5[16];
};

struct APE_HEADER {
    uint16 nCompressionLevel;
    uint16 nFormatFlags;
    uint32 nBlocksPerFrame;        // 73728 / 294912 / 1179648
    uint32 nFinalFrameBlocks;      // FinalizeFile 时回填
    uint32 nTotalFrames;           // FinalizeFile 时回填
    uint16 nBitsPerSample;
    uint16 nChannels;
    uint32 nSampleRate;
};
```

> 注意:`WAVEFORMATEX` 在 `All.h:312-340` 是 maclite 自有 1-byte-pack 版本;`Shared/MACLib.h:129-152, 158-186` 还有一份 4-byte-pack 版本对外暴露(**用这份对齐 DLL ABI**)—— 编码器内部 `APECompressCreate` 也使用 4-byte-pack 的镜像定义。

### 2.5 版本宏(`Shared/All.h:144-148`)

```c
#define APE_FILE_VERSION_NUMBER       3990
#define APE_PROGRAM_VERSION_NUMBER    130180     // (13 * 1000 + 18 * 10)
#define APE_VERSION_INTERIM           (1 << 0)   // legacy alias,不使用
```

### 2.6 字节序与平台探测(`All.h:377-384`)

```c
#define APE_LITTLE_ENDIAN     1234
#define APE_BIG_ENDIAN        4321

#if defined(_BIG_ENDIAN) || defined(__BIG_ENDIAN__) || (defined(__BYTE_ORDER__) && (__BYTE_ORDER__ == __ORDER_BIG_ENDIAN__))
  #define APE_BYTE_ORDER   APE_BIG_ENDIAN
#else
  #define APE_BYTE_ORDER   APE_LITTLE_ENDIAN
#endif
```

> **maclite2 不再支持 `APE_BIG_ENDIAN`**(只面向 x86)。仍保留宏以便 Prepare.cpp 里的 `SwitchBufferBytes` 不被预处理空跑,可以保留分支结构但强制 LE。

### 2.7 I/O 抽象(`Shared/IAPEIO.h`)

```cpp
enum SeekMethod : uint8 { SeekFileBegin = 0, SeekFileCurrent = 1, SeekFileEnd = 2 };

class IAPEIO {
public:
    virtual ~IAPEIO() {}
    virtual int Open(const str_utfn* pName, bool bOpenReadOnly = false) = 0;
    virtual int Close() = 0;
    virtual int Read(void* pBuffer, int64 nBytesToRead, int64* pBytesRead = nullptr) = 0;
    virtual int Write(const void* pBuffer, int64 nBytesToWrite, int64* pBytesWritten = nullptr) = 0;
    virtual int Seek(int64 nPosition, SeekMethod nMethod) = 0;
    virtual int Create(const str_utfn* pName) = 0;
    virtual int Delete() = 0;
    virtual int SetEOF() = 0;
    virtual unsigned char* GetBuffer(int* pnBufferBytes) = 0;
    virtual int64 GetPosition() = 0;
    virtual int64 GetSize() = 0;
};
```

`WAVEFORMATEX`(`All.h:312-340`) 与 `Shared/MACLib.h:129-152` 两种定义并存。内部使用前者(1-byte pack),文件写出使用后者(4-byte pack)。

---

## 3. 完整编码链路详述(含行级注释)

### 3.1 一站式外壳 `CompressFileW2`(`MACLib.cpp:438-535`)

职责 = "创建 Compress 实例 + 设线程 + 准备 header buffer + Start + 循环 AddData + Finish",具体步骤:

1. `CInputSource::CreateInputSource` 嗅探 WAV/AIFF/W64/SND/CAF 取一份 `WAVEFORMATEX + nAudioBlocks + nHeaderBytes + nTerminatingBytes + nFlags + pTag`。
   - **maclite2 跳过**,但要求调用方自己提供 `WAVEFORMATEX` 和 `nAudioBytes`(对应原 API 第 4-7 行)。
2. `nHeaderBytes > APE_WAV_HEADER_OR_FOOTER_MAXIMUM_BYTES (= 8 MiB)` → `throw ERROR_INPUT_FILE_TOO_LARGE`(`MACLib.cpp:456`)。
3. `nAudioBytes = nAudioBlocks * nBlockAlign`,若用户给的是 pipe → `nAudioBytes = MAX_AUDIO_BYTES_UNKNOWN`(主循环用 `bUnknownLengthFile` 终止条件,见 `MACLib.cpp:493`)。
4. 创建 `spAPECompress = CreateIAPECompress()`,设 `nThreads`(`MACLib.cpp:466-470`)。
5. **拉 header buffer、Start**:`spAPECompress->Start(pOutputFilename, &wfeInput, spInputSource->GetFloat(), nAudioBytes, nCompressionLevel, pHeaderData, nHeaderBytes, nFlags)`。
6. 主循环(对应 `MACLib.cpp:493-511`):
   ```cpp
   while ((nBytesLeft > 0) || bUnknownLengthFile) {
       int64 nBytesAdded = 0;
       int64 rv = spAPECompress->AddDataFromInputSource(spInputSource, nBytesLeft, &nBytesAdded);
       if (bUnknownLengthFile && rv == ERROR_IO_READ) break; // EOF
       else if (rv != ERROR_SUCCESS) throw rv;
       nBytesLeft -= nBytesAdded;
       if (nAudioBytes != -1) spMACProgressHelper->UpdateProgress(nAudioBytes - nBytesLeft);
       if (spMACProgressHelper->ProcessKillFlag() != ERROR_SUCCESS)
           throw ERROR_USER_STOPPED_PROCESSING;
   }
   ```
7. 收尾:write terminating data + `spAPECompress->Finish(pTerminatingData, nTerminatingBytes, nWAVTerminatingBytes)`(`MACLib.cpp:519`)。

**maclite2 等价路径**(目标):

```c
MACLITE_ENCODER e;
e = mac_encoder_open("/path/to/out.ape", &wfe, MAC_LITE_LEVEL_NORMAL);
mac_encoder_write(e, pcmBytes, nBytes);     // 内部按 nBlockAlign 切帧
mac_encoder_close(e);                       // 内部 Finish
```

`mac_encoder_open` 的内部 `Start` 必须完成 §3.2-§3.4 的全部初始化;`mac_encoder_close` 必须跑完 §3.6 的 `FinalizeFile`。

### 3.2 `CAPECompress` 用户面封装(`APECompress.h/.cpp`)

4 个成员变量最关键:
- `CSmartPtr<CAPECompressCreate> m_spAPECompressCreate;` —— 文件框架
- `int m_nThreads;`(默认 1)
- `CSmartPtr<unsigned char> m_spBuffer;` —— 一帧缓冲
- `m_nBufferHead / m_nBufferTail / m_nBufferSize;` —— 循环缓冲指针

`Start(pFilename, &wfe, bFloat, nMaxAudioBytes, level, pHeader, nHeaderBytes, nFlags)` 流程(`APECompress.cpp:37-64`):
1. `m_spioOutput = CreateIAPEIO()` —— 拿一个 `IAPEIO` 实现
2. `m_spioOutput->Create(pFilename)`
3. `HandleFloat(bFloat, pwfeInput)` —— 若 `wFormatTag == WAVE_FORMAT_IEEE_FLOAT` 强制 `bFloat = true`
4. `m_spAPECompressCreate->Start(m_spioOutput, m_nThreads, pwfeInput, nMaxAudioBytes, level, pHeader, nHeaderBytes, nFlags)`
5. 申请 `m_spBuffer = new unsigned char[m_spAPECompressCreate->GetFullFrameBytes()]`
6. 备份 `m_wfeInput`

`AddData(pData, nBytes)`(`APECompress.cpp:126-160`)循环填充 m_spBuffer(总长度 ≥ `GetFullFrameBytes()` 时就触发 ProcessBuffer)。

`ProcessBuffer(bool bFinalize=false)`(`APECompress.cpp:168-218`)是最关键的 PCM 切帧函数:
- 阈值:`(m_nBufferTail - m_nBufferHead) >= (bFinalize ? 0 : nFullFrameBytes)`
- 切帧大小 `nFrameBytes = min(nFullFrameBytes, m_nBufferTail - m_nBufferHead)`
- Float 模式 `nFrameBytes = (nFrameBytes / sizeof(float)) * sizeof(float)`,因为 `CFloatTransform::Process` 要求整样本
- Float 时调 `CFloatTransform::Process((uint32*)&m_spBuffer[m_nBufferHead], nFrameBytes/4)`
- 调 `m_spAPECompressCreate->EncodeFrame(&m_spBuffer[m_nBufferHead], nFrameBytes)` —— 这里**内部会触发 worker 异步编码**(以及落盘前一帧)
- `m_nBufferHead += nFrameBytes` 后,剩余字节 `memmove` 到 buffer 头

`Finish(pTerminatingData, nTerminatingBytes, nWAVTerminatingBytes)`(`APECompress.cpp:162-166`) → 一次 `ProcessBuffer(true)` + `m_spAPECompressCreate->Finish(...)`。

### 3.3 `CAPECompressCreate` 文件层(`APECompressCreate.h/.cpp`)

封装了一个"APE 文件模型":`APE_DESCRIPTOR + APE_HEADER + seekTable + headerData + 多帧 + terminatingData`,持有 `m_spAPECompressCore[32]`(`APE_MAXIMUM_CHANNELS` 上限)个 worker。

**`Start(IAPEIO*, nThreads, wfe, nMaxAudioBytes, level, pHeader, nHeaderBytes, nFlags)`**(`APECompressCreate.cpp:35-111`):

1. 参数校验:channels ∈ [1,32]、bits ∈ {8,16,24,32}、`wFormatTag ∈ {PCM/IEEE_FLOAT/EXTENSIBLE}`
2. `m_nBlocksPerFrame = 73728;`
   - `level == EXTRA_HIGH` ⇒ ×4
   - `level == INSANE` ⇒ ×16
3. 启动 `nThreads` 个 worker:`m_spAPECompressCore[i] = new CAPECompressCore(wfe, m_nBlocksPerFrame, level); m_spAPECompressCore[i]->Start();`
4. 计算 `nMaxFrames = nMaxAudioBlocks / m_nBlocksPerFrame`(若余数 +1);如果用户传 `MAX_AUDIO_BYTES_UNKNOWN` ⇒ `nMaxAudioBlocks = 0xFFFFFFFF`(此时 `nMaxFrames` 巨大)。
5. 调 `InitializeFile(...)` 写 descriptor + header + 全 0 seek table + 写入 header bytes。

**`EncodeFrame(pInputData, nInputBytes)`**(`APECompressCreate.cpp:118-145`):
- `nInputBlocks = nInputBytes / nBlockAlign`
- 拿到当前 worker:`pWorker = m_spAPECompressCore[m_nNextWorker]`
- 阻塞 `pWorker->WaitUntilReady()`(等信号量)
- 若 `pWorker->GetFrameBytes() > 0` ⇒ **`WriteFrame`(前面那一帧落盘)**
- 异步 `pWorker->EncodeFrame(pInputData, nInputBytes)`
- 更新 `m_nLastFrameBlocks` 和 round-robin 计数器

**`WriteFrame(pOutputData, nBytes)`**(`APECompressCreate.cpp:147-171`):
- `SetSeekByte(m_nFrameIndex++, m_spIO->GetPosition() + m_nFinalBytes)` —— 记录每帧 32 位字节偏移(解码端再处理 >4 GiB 文件的 high32 位)
- **`FixupFrame(pBuffer, nBytes, m_nFinalWord, m_nFinalBytes)`** —— 把上一帧未对齐 4 字节尾巴插到下一帧头部(`APECompressCreate.cpp:173-186`)
- `m_MD5.AddData(pOutputData, (nBytes/4)*4)`
- `m_spIO->Write(pOutputData, (nBytes/4)*4)`
- 缓存 `m_nFinalWord = (uint32*)pOutputData[nBytes/4]`、`m_nFinalBytes = nBytes%4`

**`Finish(...)`**(`APECompressCreate.cpp:188-217`):
1. round-robin 收集所有 worker,`WaitUntilReady` + `Exit` + `Wait` —— 并发布完所有未写入的帧
2. 落盘遗留尾巴 `m_nFinalWord` 一个 4 字节 + MD5 哈希
3. `FinalizeFile` 回填 `nFinalFrameBlocks / nTotalFrames / nAPEFrameDataBytes / nAPEFrameDataBytesHigh / nTerminatingDataBytes`
4. 把 `APE_DESCRIPTOR.cFileMD5` 塞进去 → seek 回 0 重写 descriptor + header + seek table

**`InitializeFile`**(`APECompressCreate.cpp:236-293`)写出 APE_DESCRIPTOR + APE_HEADER + 全 0 seek table(`nMaxFrames * 4` 字节)+ 用户提供的 header bytes。

**`FinalizeFile`**(`APECompressCreate.cpp:295-360`):
1. 记录 `nTailPosition = pIO->GetPosition()` 时机点(此时所有的 frame data 之后,seeking 区间起点)
2. 若有 terminating data 则追加 + MD5
3. seek 回 0,read descriptor 和 header,在内存里回填:
   - `nFinalFrameBlocks`、`nTotalFrames`
   - `nAPEFrameDataBytes = nTailPosition - (nDescriptorBytes + nHeaderBytes + nSeekTableBytes + nHeaderDataBytes)`
   - `nAPEFrameDataBytesHigh = nAPEFrameDataBytes >> 32`
   - `nTerminatingDataBytes = nWAVTerminatingBytes`
4. MD5 合并 `APE_HEADER + seekTable`,得到最终的 `cFileMD5`
5. seek 回 0,重写 descriptor + header + seek table

### 3.4 `CAPECompressCore` 单帧 worker(`APECompressCore.h/.cpp`,继承 `CThread`)

**构造函数**(`APECompressCore.cpp:12-35`)准备工作:
- 双信号量:`m_semProcess(1)`、`m_semReady(1)`,初始 `m_semProcess.Wait()` —— worker 线程先 hold
- `m_spInputData` 长度 `nMaxFrameBlocks * nChannels * wfe->wBitsPerSample / 8`
- `m_spBitArray = new CBitArray(nDataSize / 4 * 3)`(一帧 bit 数组上限 0.75 × 帧字节数)
- `m_spData` 长度 `nMaxFrameBlocks * nChannels`(预备预测器输入;**注意每个声道被布局到独立区间 `m_spData[nChannel * nMaxFrameBlocks + z]`,而 2 通道 X,Y 时是 `m_spData[0..nBlocks-1]` + `m_spData[nMaxFrameBlocks..nMaxFrameBlocks+nBlocks-1]`**)
- 每声道一份 `IPredictorCompress`:
  - `<32bit` ⇒ `new CPredictorCompress<int, short>(level, wBitsPerSample)`
  - `==32bit` ⇒ `new CPredictorCompress<int64, int>(level, wBitsPerSample)`

`Run()`(`APECompressCore.cpp:51-63`)是个简单状态机:`m_semProcess.Wait()` → `Encode(...)` → `m_semReady.Post()`,退出条件 `m_bExit`。

`EncodeFrame(pInputData, nInputBytes)`(`APECompressCore.cpp:65-75`)只**复制**输入到 `m_spInputData` + post 一发 `m_semProcess`,立刻返回。编码在 worker 线程内异步做。

**`Encode(pInputData, nInputBytes)`**(`APECompressCore.cpp:77-168`)是核心单帧编码:

```text
1. m_spBitArray->ResetBitArray()
2. Prepare(pInputData, nInputBytes, &nSpecialCodes)
   ├─ CPrepare::Prepare(...)                  // 把 raw PCM 转 int32 中间表示
   └─ 写 CRC 到 m_spBitArray
       (若 special_codes != 0) 再写一个 uint32
3. for z in 0..31:
       if m_aryPredictors[z] != null:
           m_aryPredictors[z]->Flush()         // 重置状态(每帧都重置)
       m_spBitArray->FlushState(aryBitArrayStates[z])
4. m_spBitArray->FlushBitArray()               // 重置 range coder
5. 按 nChannels 分支调 Predictor + BitArray:
   - nChannels == 2:
       * L_silence & R_silence → 不编码
       * pseudo-stereo → 只编 X
       * 否则:对每个 block z,先编 Y 的 last-x(predictor-1, predictor[0]) ——
         注意 y 用 `nLastX`,x 用上一个 x 作差,看上去奇怪但和原版一致
   - nChannels == 1:
       * 不静音 → 全编
   - nChannels > 2:
       * 通道独立编,per channel
6. m_spBitArray->Finalize()                    // 收尾 nTemp = low>>SHIFT_BITS + 1 + PUTC
7. m_spBitArray->AdvanceToByteBoundary()       // 按 8 位对齐(给 fixup 用)
```

注意 **预测器用 predictor[1] 编 Y(用 nLastX 参数),predictor[0] 编 X(用本帧 X 作差)**(`APECompressCore.cpp:121-122`)。这是上流的错位调用,看似反直觉——但解码侧必须镜像。

### 3.5 `CPrepare::Prepare` 位深归一化 + L,R→X,Y + 24bit 字节序 + CRC + 静音探测(`Prepare.cpp:21-487`)

输入:`const unsigned char* pRawData` 帧内 **整字节序LE** 的 PCM 数据(`nChannels * nBlockAlign` 字节)。

输出:`int* pOutput`(每声道 `nFrameBlocks` 个 int32)**、** `*pSpecialCodes`**、** `*pCRC`

#### 3.5.1 CRC

```
CRC = 0xFFFFFFFF
big-endian 平台需先 SwitchBufferBytes to LE
CRC = CRC_update(CRC, pRawData, nTotalBlocks * nChannels * (bits/8))
再 SwitchBufferBytes 回去

CRC ^= 0xFFFFFFFF
CRC >>= 1                                  // 旧 "压缩位" 留给 BS 兼容位
if (specialCodes != 0) CRC |= (1u << 31)   // 在 CRC 末位顺便标记 special-code
```

#### 3.5.2 位深分支

| `wBitsPerSample` | 通道数 | 输入布局 | 输出 |
|---|---|---|---|
| 32 | 2 | int32 R, int32 L | `Y = L - R; X = R + Y/2` |
| 32 | 其他 | int32 R | `pOutput[ch*nb + i] = v` |
| 24 | 4, ≥6 | 3 字节 / 声道 LE | mid-side 配对(front/front, LR/center/sub/surround/rear) |
| 24 | 2 | R3B, L3B | mid-side |
| 24 | 1 | 3B | 直接缩放到 int |
| 24 | >2 一般 | 3B | 按通道填 |
| 16 | 1 | int16 | 同上,顺便检静音 `peak == 0` → `SPECIAL_FRAME_MONO_SILENCE` |
| 16 | 2 | int16 R, int16 L | mid-side,**额外**检测 pseudo-stereo(`Y 全 0`)→ `SPECIAL_FRAME_PSEUDO_STEREO` |
| 16 | 4/≥6 | int16s | mid-side |
| 8 | * | uint8 | 减 128 视为 signed |

**Special codes**(`Prepare.h:6-9`):

```c
#define SPECIAL_FRAME_MONO_SILENCE    1
#define SPECIAL_FRAME_LEFT_SILENCE    1
#define SPECIAL_FRAME_RIGHT_SILENCE   2
#define SPECIAL_FRAME_PSEUDO_STEREO   4
```

**24-bit 字节序常量**(`Prepare.cpp:8-16`,在本迁移里强制 LE):
```c
#if APE_BYTE_ORDER == APE_LITTLE_ENDIAN
  #define APE_24_SHIFT_1ST 0
  #define APE_24_SHIFT_2ND 8
  #define APE_24_SHIFT_3RD 16
#else
  #define APE_24_SHIFT_1ST 16
  #define APE_24_SHIFT_2ND 8
  #define APE_24_SHIFT_3RD 0
#endif
```
然后 `int R = (byte[0]<<0 | byte[1]<<8 | byte[2]<<16); R = (R<<8) >> 8;` —— 即 24bit signed 转 int32。

> 编码结束后解码侧要走 `CPrepare::Unprepare`(`Prepare.cpp:489-854`)做 X,Y→L,R 还原,本迁移暂时只关心编码路径。

### 3.6 `CPredictorCompress` 三段预测器(`NewPredictor.cpp:11-144`)

构造时按 level 选 NN filter 数量与 order / shift(`NewPredictor.cpp:22-47`):

| Level | NN Filters |
|---|---|
| FAST | none |
| NORMAL | `NN(order=16, shift=11)` |
| HIGH | `NN(64, 11)` |
| EXTRA_HIGH | `NN(256,13)` + `NN(32,10)` |
| INSANE | `NN(1024+256=1280,15)` + `NN(256,13)` + `NN(16,11)` |

**实例化参数组合**:
- `bits < 32` ⇒ `CPredictorCompress<int, short>`(`int=INTTYPE`,`short=DATATYPE`)
- `bits == 32` ⇒ `CPredictorCompress<int64, int>`

> 注意 `nOrder != 16 && nOrder % 32 != 0` 都会 throw(`NNFilter.cpp:19`)。

**`Flush()`**(`NewPredictor.cpp:57-78`)在每帧开始时调用,重置:
- 三个 NN 的 `Flush()`(= clear m_paryM、两个 CRollBuffer、nRunningAverage)
- 两个 CRollBufferFast + 两个 ScaledFirstOrderFilter
- 9 阶系数初值 `m_aryM = {..., 360, 317, -109, 98}`(中间 4 个有初值;其它 = 0)

**`CompressValue(int _nA, int _nB=0)`**(`NewPredictor.cpp:80-144`)真正做单样本编码:

```
if m_nCurrentIndex == WINDOW_BLOCKS(=256):  // 滚动一次
    rbPrediction.Roll(); rbAdapt.Roll(); idx=0

// Stage 1: 一阶去相关(per-channel filters)
A = Stage1FilterA.Compress(_nA)
B = Stage1FilterB.Compress(_nB)

// Stage 2: 自适应 MA(9 个 int 系数;每帧复位初值)
// 准备 9 个 ringbuffer entry(0/-1/-5 是 raw,其它是差分)
rbPrediction[0]  = A
rbPrediction[-2] = rbPrediction[-1] - rbPrediction[-2]
rbPrediction[-5] = B
rbPrediction[-6] = rbPrediction[-5] - rbPrediction[-6]

nPrediction = ((rb[-1] * M[7]) + ... + (rb[-9] * M[-1])) >> 10
nOutput = A - nPrediction

// adapt: M ← M + adapt * sign(nOutput)
for k in 0..8: M[-8+k] += adapt[-8+k] * ((nOutput<0) - (nOutput>0))

// Stage 3: NN filter(s)
if m_spNNFilter:
    nOutput = m_spNNFilter->Compress(nOutput)
    if m_spNNFilter1: nOutput = m_spNNFilter1->Compress(nOutput)
        if m_spNNFilter2: nOutput = m_spNNFilter2->Compress(nOutput)

return nOutput  // 直接作为 range coder 的"残差"
```

`CompressValue` 返回的 `int64` **不是最终的字节数,而是给 `CBitArray::EncodeValue` 的"残差"**。位流侧的进一步编码由 §3.7 完成。

### 3.7 `CBitArray::EncodeValue` Range coder(`BitArray.cpp:196-297`)

输入 `int64 nEncode`(残差,可正可负)。每帧开始时调 `FlushState` 把每声道的 `BIT_ARRAY_STATE.nKSum = (1 << 10) * 16 = 16384`(`BitArray.cpp:317`)。

```
编码步骤:
1. 符号折叠:nEncode = (nEncode > 0) ? nEncode*2-1 : -nEncode*2
2. pivot = max(state.nKSum / 32, 1)
3. overflow = nEncode / pivot
   if overflow 不能装入 uint32 → pivot := OVERFLOW_PIVOT_VALUE(32768)
                                          并在 bitstream 写一个特殊 overflow marker
4. base = nEncode - overflow * pivot
5. 更新 state:
   state.nKSum += (nEncode+1)/2 - ((state.nKSum+16) >> 5)   // 自适应 K
6. 编码 overflow:
   - 若 overflow < MODEL_ELEMENTS-1(=63) ⇒ 查 RANGE_WIDTH/RANGE_TOTAL 表 ENCODE_FAST
   - 否则编码"完全 K 标记"+ direct bits (overflow>>16, overflow&0xFFFF)
7. 编码 base:
   - 若 pivot >= 1<<16 ⇒ 二分两阶段编码
   - 否则直接 NORMALIZE + range /= pivot + low += range * base
```

Range coder 状态:32 位 `low + range`(通过 NORMALIZE 宏按字节位移出),以及 carry 跟踪 `buffer / help`(`BitArray.cpp:118-141`)。

**`EncodeUnsignedLong`**(`BitArray.cpp:157-182`)直接把 32 位 LE 写到 bit 数组(无 range coder)。

**`Finalize()`**(`BitArray.cpp:323-351`)写最终 4 字节(给解码器用)+ 收尾进位。

**`AdvanceToByteBoundary()`**(`BitArray.cpp:187-191`)把当前指针按 8 位对齐 —— 这是给 `WriteFrame` 切位流留余地。

> **本迁移的关键简化点**:`CBitArray` 没有 SIMD 加速(纯标量),其本质是 Schindler 风格 range coder + 静态表 + 自适应 K。完整照搬即可。

### 3.8 NN filter 主干 + SIMD 派发(`NNFilter.h/.cpp` + `NNFilter*.cpp`)

`CNNFilter<INTTYPE, DATATYPE>`(`NNFilter.h:16-74`)有两个虚指针:
- `CompressImpl` / `DecompressImpl`

构造时(`NNFilter.cpp:24-72`)按 `CPUFeatures` 探测结果选 `CompressAVX512 → AVX2 → SSE41 → SSE2` 之一,**x86 之外**走 `CompressNeon / CompressRVV / CompressAltiVec`。**maclite2 只保留 x86**,需要从 `NNFilter.cpp` 删除非 x86 分支。

**构造函数**:
- `nOrder != 16 && nOrder % 32 != 0` ⇒ `throw(1)`(`NNFilter.cpp:19-20`)
- `m_paryM = AllocateAligned(nOrder * sizeof(DATATYPE), 64)` —— SIMD 用 64B 对齐

**`Flush()`**(`NNFilter.cpp:99-105`):clear m_paryM / rbInput / rbDeltaM / runningAverage。

**通用算法(标量版 `NNFilterGeneric.cpp`)**:`CompressGeneric(INTTYPE nInput)` 的大致步骤(标量):
```
1. nRunningAverage <<= 1  (preparation ... NN_WINDOW_ELEMENTS=512 元素的环形)
2. 计算 deltaM -= dot(input_history, m_paryM)
3. adapt(deltaM, ...)
4. m_rbInput.IncrementFast / m_rbDeltaM.IncrementFast / 更新 nRunningAverage
5. return deltaM  // 即残差,给 CBitArray
```

NN 算法的精确写法参 `NNFilterGeneric.cpp` 的 `CompressGeneric` / `DecompressGeneric`。

**SIMD 实现**:maclite2 在 `maclite2/readme.md` 里说"原版 `NNFilter*`.cpp 的标量/SSE/AVX2 逻辑合并到了 `lite/libmaclite/Source/MACLib/NNFilterKernels.cpp`";**maclite2 应沿用此安排**——把 SSE2/SSE4.1/AVX2/AVX512/VBMI2 这五个 SIMD 文件的内联函数整体搬到 `srcs/nnfilter_kernels.cc`,并保留完全相同的 `__attribute__((target(...)))` 写法;再用 CMake `check_cxx_source_compiles` 在配置阶段决定启用哪些级别,运行时仍由 `CPUFeatures` 选指针。

**`DecompressGenericInterim`**(`Interim.h:113-136`)—— maclite2 不需要。**直接删掉 `Interim.h` 和 `NNFilter.cpp:80-84` 的兜底分支**(encode 路径不会触发,decode 也不会被引入)。

### 3.9 I/O 抽象(`Shared/IAPEIO.h`)

maclite2 用以下两种实现之一:
- `CWinFileIO`(`Source/Shared/WinFileIO.h/.cpp`,Win32 `CreateFileW`)
- `CStdLibFileIO`(`Source/Shared/StdLibFileIO.h/.cpp`,POSIX `fopen`)
- 以及 `CMemoryIO`(`Source/Shared/MemoryIO.h/.cpp`,流式回读)

按 maclite2 README,**`MAC_USE_PTHREAD` + `MAC_USE_STDIO` 决定使用** stdio 后端。本迁移推荐:
- `_WIN32 && MAC_USE_STDIO` ⇒ 用 `CStdLibFileIO`(MSYS2 clang/gcc 友好)
- 否则 Win32 用 `WinFileIO`,Linux 用 `StdLibFileIO`,Apple 同 Linux。

### 3.10 公共设施

- `CSmartPtr<T>`(`Shared/SmartPtr.h`)—— 单所有权智能指针,内存 layout 平凡;**仅**管理 `TYPE*` 单对象/数组,没有引用计数。`Assign(p, bArray=false, bDelete=true)`。
- `CRollBuffer<T, N, log2stride?>` / `CRollBufferFast` / `CRollBuffer`(`Shared/RollBuffer.h`)—— 环形历史,提供 `Roll()`(每 256 元素 roll 一次)、`IncrementFast`、`operator[](-n)` 负索引。
- `CScaledFirstOrderFilter<MULT, SHIFT>`(`Shared/ScaledFirstOrderFilter.h`)—— Stage 1 一阶 IIR。
- `CThread`/`CSemaphore`(`Shared/Thread.h/.cpp`、`Semaphore.h/.cpp`)。
- `MD5`(`Source/MACLib/MD5.cpp`)—— APEHeader finalize 时算 `cFileMD5`。
- `CRC32`(`Source/Shared/CRC.cpp`)—— `CRC_update`,用来给 Prepare 生成 32 位 CRC。
- `GlobalFunctions`(`Source/Shared/GlobalFunctions.cpp`):`SwitchBufferBytes`、`ConvertU32LE`、`ConvertU16LE`、`AllocateAligned(64)`、`GetNumberThreads` 等。

---

## 4. 数据结构生命周期总结

```text
APECompress (用户面包装)
  ├─ Start():    new CAPECompressCreate + m_spioOutput=CreateIAPEIO()
  ├─ AddData():  填 m_spBuffer (nBlockAlign 对齐)
  ├─ ProcessBuffer(): 按 nBlockAlign 切帧,转 float?, EncodeFrame
  └─ Finish():   ProcessBuffer(true) + CAPECompressCreate::Finish

APECompressCreate (文件框架)
  ├─ Start():    启动 N 个 CAPECompressCore worker + InitializeFile
  ├─ EncodeFrame():  round-robin 取 worker;Wait 旧帧 + WriteFrame + 异步 EncodeFrame
  ├─ WriteFrame():   落 seek offset + FixupFrame + MD5 + Write
  └─ Finish():     收回所有 worker + 落 final word + FinalizeFile

CAPECompressCore (单帧 worker,继承 CThread)
  ├─ Run():      while (!m_bExit) Wait(m_semProcess) → Encode() → Post(m_semReady)
  ├─ Encode():   Reset / Prepare / Predictor / BitArray.EncodeValue / Finalize
  │  └─ Prepare():    CPrepare::Prepare 把 raw PCM → int32 中间表示 + CRC
  │  └─ Predictor[].CompressValue(): 三段(Stage1 IIR → Stage2 自适应 MA → Stage3 NN)
  │  └─ BitArray.EncodeValue():       Range coder + 自适应 K
  └─ 帧信号量交互:
        主线程:  WaitUntilReady() ──── 直到 worker 上一帧完成才写盘
        主线程:  EncodeFrame(input) ─── 投递新任务
        worker:  Encode() → Post(ready) ─── 不再被 main 阻塞后,主线程写盘前一帧

APE 文件布局(完整一次压缩落地):
  ┌──────────────────────────────────────┐
  │ APE_DESCRIPTOR (52 B)                 │  ← nVersionEncoder=3990, nVersionProgram=130180
  │ APE_HEADER (24 B)                     │  ← 通道数、采样率、bps、blocksPerFrame
  │ seek table (nMaxFrames × 4 B)         │  ← 全 0;FinalizeFile 回填字节偏移
  │ header data (nHeaderBytes)            │  ← 可空(maclite2 用户自选)
  │ APE frames (单帧由 FixupFrame 拼成)   │
  │ terminating data (nTerminatingBytes)  │  ← 可空
  └──────────────────────────────────────┘
       ↑                          ↑
       └── WriteFrame 后落 fixup 后的 frame data,
           字节偏移流入 seek table
```

---

## 5. maclite2 对外 API 形态设计建议(迁移目标)

> 编码器接口**对外完全 C ABI**,内部用 C++17 实现。**不暴露** `CAPECompress / CAPECompressCreate / CAPECompressCore` 这些命名。

### 5.1 推荐头文件布局

```c
/* include/maclite/mac_c.h - public C header */
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---------- 错误码(常量,与上游数值一致) ---------- */
#define MACLITE_ERR_SUCCESS                  0
#define MACLITE_ERR_IO_READ                  1000
#define MACLITE_ERR_IO_WRITE                 1001
#define MACLITE_ERR_INVALID_INPUT_FILE       1002
#define MACLITE_ERR_INVALID_OUTPUT_FILE      1003
#define MACLITE_ERR_INPUT_FILE_TOO_LARGE     1004
#define MACLITE_ERR_INPUT_FILE_UNSUPPORTED_BIT_DEPTH  1005
#define MACLITE_ERR_INPUT_FILE_UNSUPPORTED_SAMPLE_RATE 1006
#define MACLITE_ERR_INPUT_FILE_UNSUPPORTED_CHANNEL_COUNT 1007
#define MACLITE_ERR_INPUT_FILE_TOO_SMALL     1008
#define MACLITE_ERR_INSUFFICIENT_MEMORY      2000
#define MACLITE_ERR_USER_STOPPED_PROCESSING  4000
#define MACLITE_ERR_BAD_PARAMETER            5000
#define MACLITE_ERR_TOO_MUCH_DATA            6000
#define MACLITE_ERR_UNDEFINED               -1

/* ---------- 压缩级别(与 APE_COMPRESSION_LEVEL_*) ---------- */
#define MAC_LEVEL_FAST       1000
#define MAC_LEVEL_NORMAL     2000
#define MAC_LEVEL_HIGH       3000
#define MAC_LEVEL_EXTRA_HIGH 4000
#define MAC_LEVEL_INSANE     5000

/* ---------- WAV 描述(本机字节序 LE) ---------- */
typedef struct mac_wavefmt {
    uint16_t wFormatTag;       /* 1 = PCM, 3 = IEEE_FLOAT */
    uint16_t nChannels;        /* 1..32 */
    uint32_t nSamplesPerSec;
    uint32_t nAvgBytesPerSec;
    uint16_t nBlockAlign;
    uint16_t wBitsPerSample;   /* 8 / 16 / 24 / 32 */
    uint16_t cbSize;
} mac_wavefmt_t;

/* ---------- 编码器句柄 ---------- */
typedef struct mac_encoder mac_encoder_t;

/**
 * 创建编码器。
 * @param path_utf8   输出 .ape 文件路径(UTF-8 字节串)
 * @param fmt         PCM 描述(LE;wbpp ∈ {8,16,24,32};1..32 channels)
 * @param level       MAC_LEVEL_*
 * @param n_frames    计划编码的总块数(用 -1 = 不确定)
 * @param wav_header  可选 RIFF/WAV 头部原始字节(写入 APE 文件的 headerData 区)
 *                    若传 nullptr,等价于"解压时生成"标记
 * @param wav_header_bytes
 */
mac_encoder_t *mac_encoder_open(const char *path_utf8,
                                const mac_wavefmt_t *fmt,
                                int level,
                                int64_t n_frames,
                                const void *wav_header,
                                int64_t wav_header_bytes);

/**
 * 写入 PCM 数据。数据必须是 fmt->nBlockAlign 对齐。
 * 内部按 nBlocksPerFrame(73728/294912/1179648)切片。
 * @return ERROR_SUCCESS 或负数错误码(以及 ERROR_TOO_MUCH_DATA)
 */
int mac_encoder_write(mac_encoder_t *e, const void *pcm, int64_t bytes);

/**
 * 完成编码并写入 APE 文件结尾(seek table / MD5 / DESCRIPTOR 回填)。
 * 调用后 e 句柄失效。
 */
int mac_encoder_close(mac_encoder_t *e);

#ifdef __cplusplus
}
#endif
```

### 5.2 内部 C++ 实现要点

```cpp
/* srcs/encoder.cc - 实现 */

#include "codec.h"            // 内部 helper
#include "maclite.h"          // 公共头

struct mac_encoder {
    // 把 ape 上游 SmartPtr 字段直接用 std::unique_ptr<T, ...> 包一层
    std::unique_ptr<CAPECompressCreate> hub;
    std::unique_ptr<IAPEIO>             io;
    std::vector<unsigned char>          buf;     // 帧缓冲
    size_t                              buf_tail{0};
    size_t                              buf_head{0};
    int64_t                             n_block_align;
    int64_t                             n_want_bytes;     // 用户告知的总字节数
    int64_t                             n_left_bytes;
    bool                                unknown_length;
    bool                                is_float;
};

mac_encoder_t *mac_encoder_open(...) {
    auto e = new mac_encoder;
    e->is_float = (fmt->wFormatTag == 3 /*IEEE_FLOAT*/);

    // 1. 内部填 WAVEFORMATEX(镜像 ape 的 1-byte pack,LE 字段即可)
    WAVEFORMATEX wfe;
    wfe.wFormatTag    = fmt->wFormatTag;
    wfe.nChannels     = fmt->nChannels;
    wfe.nSamplesPerSec= fmt->nSamplesPerSec;
    wfe.nAvgBytesPerSec = fmt->nAvgBytesPerSec;
    wfe.nBlockAlign   = fmt->nBlockAlign;
    wfe.wBitsPerSample= fmt->wBitsPerSample;
    wfe.cbSize        = fmt->cbSize;

    e->io = CreateIAPEIO();
    e->io->Create(reinterpret_cast<const str_utfn*>(path_utf8));   // APE 期望 wchar_t,需要 UTF-8→UTF-N 转换

    e->hub = std::make_unique<CAPECompressCreate>();
    e->hub->Start(e->io.get(),
                  /*nThreads*/ 1,   // maclite2 先简化,后续视情况再放量
                  &wfe,
                  n_audio_bytes,
                  level,
                  wav_header, wav_header_bytes,
                  /*flags*/ 0);

    int64_t nfb = e->hub->GetFullFrameBytes();
    e->buf.resize(nfb);
    e->n_block_align = fmt->nBlockAlign;
    e->n_left_bytes  = n_audio_bytes;
    e->n_want_bytes  = n_audio_bytes;
    e->unknown_length = (n_audio_bytes == -1);
    return e;
}

int mac_encoder_write(mac_encoder_t *e, const void *pcm, int64_t bytes) {
    // 必须 nBlockAlign 对齐
    if (bytes % e->n_block_align != 0) return MACLITE_ERR_BAD_PARAMETER;
    const uint8_t* p = static_cast<const uint8_t*>(pcm);
    int64_t done = 0;
    while (done < bytes) {
        size_t avail = e->buf.size() - e->buf_tail;
        if (avail == 0) {
            // 编码一帧
            int rc = e->hub->EncodeFrame(e->buf.data(), (int)e->buf.size());
            if (rc != 0) return rc;
            e->buf_tail = 0;
            continue;
        }
        size_t cp = std::min<size_t>(avail, (size_t)(bytes - done));
        memcpy(e->buf.data() + e->buf_tail, p + done, cp);
        e->buf_tail += cp;
        done += cp;
    }
    return MACLITE_ERR_SUCCESS;
}

int mac_encoder_close(mac_encoder_t *e) {
    if (!e) return MACLITE_ERR_BAD_PARAMETER;
    // 编码残余(最后一帧可能小于 full-frame)
    if (e->buf_tail > 0) {
        int64_t remain_bytes = e->buf_tail;
        // 对齐到 nBlockAlign(不补 0,但 maclite2 不允许)
        // 以 e->hub->Finish 结尾即可
    }
    int rc = e->hub->Finish(nullptr, 0, 0);
    delete e;
    return rc;
}
```

> **要点**:
> 1. **数据完整性保护**:`AddData / Write` 必须坚持 `nBlockAlign` 对齐(详见 §3.5、§3.6 在 multi-channel X,Y 矩阵布局时的假设)。
> 2. **终止前最后一帧**:`APECompress::ProcessBuffer(bFinalize=true)` 把 threshold 降为 0,允许推一帧少于 `nBlocksPerFrame` 的尾部帧。maclite2 的 `mac_encoder_close` 要走这条路。
> 3. **未知长度**:暂不支持,要求用户告知 `n_frames`,或写一个 deadline 模式(下次再考虑)。
> 4. **跨平台路径**:`UTF-8 → wchar_t`。maclite2 CMake 已经选 `MAC_USE_STDIO` 或 `IO_USE_WIN_FILE_IO`,对应 `CStdLibFileIO::Create(name)` 或 `CWinFileIO::Create(name)`,后者用 `CreateFileW` 不需要额外 UTF-8 转换。

### 5.3 模块化文件清单(迁移到 maclite2)

| 上游文件 | maclite2 目标位置 | 备注 |
|---|---|---|
| `Shared/All.h` (1-byte pack 部分) | `maclite2/include/maclite/All.h` | 内含 `APE_NULL`、`APE_MIN/MAX`、`EXPAND_*`、`WAVEFORMATEX`、`APE_COMPRESSION_LEVEL_*`、`ERROR_*` |
| `Shared/Version.h` | 同上 | (13, 18) |
| `Shared/SmartPtr.h` | `maclite2/srcs/csptr.h`(或者直接用 `std::unique_ptr`) | **强烈建议**:在 maclite2 里把 `CSmartPtr` 用 `std::unique_ptr<T,D>` 替代,只保留 I/O 那两份;不引第三方依赖 |
| `Shared/IAPEIO.h` | `maclite2/include/maclite/IAPEIO.h` | 保留 |
| `Shared/WinFileIO.h/.cpp`(Win 路径)+ `Shared/StdLibFileIO.h/.cpp`(Linux/macOS) | `maclite2/srcs/io.cc`(`MAC_USE_STDIO` 走 stdio 后端) | 见 maclite2 CMake |
| `Shared/BufferIO.h/.cpp` 和 `Shared/MemoryIO.h/.cpp` | maclite2 不需要,删 |
| `Shared/WholeFileIO.h/.cpp` | 不需要(编码路径用流式 I/O 即可) |
| `Shared/RollBuffer.h` | `maclite2/srcs/RollBuffer.h` | 保留 |
| `Shared/ScaledFirstOrderFilter.h` | `maclite2/srcs/ScaledFirstOrderFilter.h` | 保留 |
| `Shared/CRC.cpp`/`.h` | `maclite2/srcs/crc.cc` | 保留 |
| `Shared/GlobalFunctions.cpp`/`.h` | 拆分:`ConvertU32LE/16LE`、`SwitchBufferBytes`、`GetNumberThreads`、`AllocateAligned(64)`、`memcpy_safe`、`wcs_*_safe` 等 |
| `Shared/Thread.h/.cpp`、`Semaphore.h/.cpp` | **改 pthread 实现**(Windows 上用 mingw pthread) |
| `Shared/CPUFeatures.h/.cpp` | `maclite2/srcs/cpu_features.cc` | 只保留 SSE2/SSE4.1/AVX2/AVX512 探测 |
| `Shared/APETicks.h` | 不需要(进度回调由 maclite2 自己负责) |
| `Shared/CharacterHelper.h/.cpp` | **保留 `wcs*_safe`、`str*_safe` 用于跨平台路径**;UTF-8↔UTF-N 可以直接走 Win32 API,Linux 上用 iconv |
| `MACLib/APECompress.h/.cpp` | `maclite2/srcs/encoder.cc` 的 `APECompress` 部分 |
| `MACLib/APECompressCreate.h/.cpp` | `maclite2/srcs/encoder_hub.cc` |
| `MACLib/APECompressCore.h/.cpp` | `maclite2/srcs/encoder_core.cc` |
| `MACLib/BitArray.h/.cpp` | `maclite2/srcs/bit_array.cc` |
| `MACLib/Prepare.h/.cpp` | `maclite2/srcs/prepare.cc`(只保留 Prepare;Unprepare 走 decoder 模块) |
| `MACLib/Predictor.h` | `maclite2/srcs/predictor.h` |
| `MACLib/NewPredictor.h/.cpp` | `maclite2/srcs/predictor_compress.cc` |
| `MACLib/NNFilter.h/.cpp` + `NNFilterCommon.h` | `maclite2/srcs/nn_filter.cc` |
| `MACLib/NNFilterGeneric.cpp` + `NNFilterSSE2.cpp` + `NNFilterSSE4.1.cpp` + `NNFilterAVX2.cpp` + `NNFilterAVX512.cpp` | **`maclite2/srcs/nn_filter_kernels.cc`**(单文件,以 `__attribute__((target(...)))` 切实现) |
| `MACLib/FloatTransform.h/.cpp` | `maclite2/srcs/float_transform.cc` |
| `MACLib/MD5.cpp`+`MD5.h` | `maclite2/srcs/md5.cc` |
| `MACLib/MACProgressHelper.h/.cpp` | 不需要(进度用 `mac_encoder_*` 回调由调用方实现) |
| `MACLib/MACLib.h` 中的 `WAVE_HEADER` `RF64_HEADER` `APE_DESCRIPTOR` `APE_HEADER` `WAVEFORMATEX` | `maclite2/include/maclite/APEFormat.h` |
| `Interim.h` | **删除**,并删除 `NewPredictor.h:99`、`NNFilterGeneric.cpp:87`、`APEDecompressCore.cpp:8` 三处 `#include` |

---

## 6. 风险点 / 易踩坑

1. **`APECompress::ProcessBuffer` 的 fixup 边界**
   帧尾按 `nBlocksPerFrame * nBlockAlign` 切,但**最后一帧**(`nInputBytes / nBlockAlign < nBlocksPerFrame` 且 `m_nLastFrameBlocks < nBlocksPerFrame` 时) `CAPECompressCreate::EncodeFrame` 会返回 `ERROR_UNDEFINED`(`APECompressCreate.cpp:122-125`)。
   **`APECompress::Finish` → `ProcessBuffer(true)` 主动突破阈值**(threshold 设为 0),允许尾部帧写入。maclite2 的 `mac_encoder_close` 必须保证走 `bFinalize=true` 这条路。

2. **`WriteFrame` 的字节对齐**
   `WriteFrame` 用 `m_MD5.AddData(pOutputData, (nBytes/4)*4)` 和 `m_spIO->Write(pOutputData, (nBytes/4)*4)`,**只写 4 字节对齐的字节**;多余 1-3 字节缓存到 `m_nFinalWord / m_nFinalBytes`,下一帧 `FixupFrame` 把它"焊"到头部(`APECompressCreate.cpp:147-186`)。

3. **`APECompress::HandleFloat` 的提前设标志**
   - 即使调用方没显式设 `bFloat=true`,只要 `wFormatTag == WAVE_FORMAT_IEEE_FLOAT`,就被强制 `bFloat=true`(`APECompress.cpp:284-288`)。
   - maclite2 若接受 `WAVE_FORMAT_EXTENSIBLE`,需类似处理(暂时可不实现)。
   - `APECompressCreate::Start` 又会根据 `bFloat` 设 `nFlags |= APE_FORMAT_FLAG_FLOATING_POINT`,并把 descriptor 改成 `MACF` 而非 `MAC `。

4. **`APECompressCore` 内部状态清零**
   预测器每帧都 `Flush()`。**`Flush()` 把 MA 系数清成初值**,意味着**每帧独立训练**——这与 ape 的帧级独立性一致。**别**以为预测器会跨帧记忆,跨帧信息只通过 I/O seek table,不在状态机里。

5. **`APECompressCore::Encode` 的 2-channel 顺序细节**
   ```cpp
   m_spBitArray->EncodeValue(m_aryPredictors[1]->CompressValue(m_spData[m_nMaxFrameBlocks + z], nLastX), m_aryBitArrayStates[1]);
   m_spBitArray->EncodeValue(m_aryPredictors[0]->CompressValue(m_spData[z], m_spData[m_nMaxFrameBlocks + z]), m_aryBitArrayStates[0]);
   ```
   - **预测器 `[1]`(Y) 先编**,接收 `nLastX`,把 X 作为预测器的第二输入
   - 然后 `[0]`(X) 编,用同一时刻的 Y 作第二输入
   - 看上去顺序相反,实际是 ape 的解耦设计——确保解码端能镜像。
   - 解码路径见 `DecompressValue`(`NewPredictor.cpp:228`),`m_rbPredictionA[0] = m_nLastValueA`(上一帧 X)+ Y 一起 → 然后还原 X → 重置 nLastValueA。

6. **`InitializeFile` 写入的 APEHeader 中 `nFormatFlags` 拼接**
   `APECompressCreate.cpp:268-270`:
   ```cpp
   nFormatFlags = nFlags;
   if (nHeaderBytes == CREATE_WAV_HEADER_ON_DECOMPRESSION)
       nFormatFlags |= APE_FORMAT_FLAG_CREATE_WAV_HEADER;
   ```
   注意 `nFlags` 入口可能就被 `Start()` 改了(浮点时 `nFlags |= APE_FORMAT_FLAG_FLOATING_POINT`)。

7. **`FinalizeFile` 中的 MD5 顺序**
   MD5 必须按下列顺序算(`APECompressCreate.cpp:159, 211, 347-349`):
   - **head 主循环**:`m_MD5.AddData(pOutputData, nBytes/4*4)` × 每一帧
   - **结尾**: `m_MD5.AddData(&m_nFinalWord, 4)`
   - **terminating bytes**:`m_MD5.AddData(pTerminatingData, nWAVTerminatingBytes)`
   - **header**(在 seek 回 0 之后):`m_MD5.AddData(&APEHeader, sizeof(APEHeader))` + `m_MD5.AddData(m_spSeekTable, m_nMaxFrames*4)`
   - **结果** 写入 `APEDescriptor.cFileMD5`
   若顺序错误,解码端 `ERROR_INVALID_CHECKSUM`。

8. **`NNFilter` 必须 `nOrder=16` 或 `nOrder%32==0`**
   否则 throw,在 `NewPredictor.cpp:46,186` 是唯一允许的 nOrder 值:16, 32, 64, 256, 1024+(1024+256=1280),对应正常到 insane 各档。
   注意:constructor 的检查里 `(nOrder != 16) && ((nOrder % 32) != 0)` ⇒ throw,所以 `1280 % 32 == 0` 才合法;`nOrder = (1024 + 256)` 也会过。

9. **NN 算法在 big-endian 上的 byte-swap 行为**
   `NORMALIZE_RANGE_CODER` 的 `PUTC` 宏区分 LE/BE(`BitArray.cpp:112-116`)。**maclite2 不支持 BE**,请显式删除 BE 分支(可能仅触发 `APE_BIG_ENDIAN` 编译器不易等到)。

10. **`APECompressCreate::SetSeekByte` 的溢出**
    `nSeekEntry` 是 `uint32`(32 位偏移)。ape 文件支持 4 GiB 数据是直接写 32 位偏移,>4 GiB 文件解码时 `APEDescriptor.nAPEFrameDataBytes + (nAPEFrameDataBytesHigh << 32)` 还原 64 位偏移,**写入时不溢出**(以 wrap-around 实现)。`FinalizeFile` 重计算 `nFrameDataBytes`(从 seek 起算)然后 32+32 位分割写入。

11. **`APECompress::ProcessBuffer` 的 `nFrameBytes` 算术**
    当 `m_bFloat` 为 true,`nFrameBytes` 必须以 4 字节为粒度切片(整 float 个数,`APECompress.cpp:181-183`)。所以**切帧前**用户要保证 float 的 PCM 缓冲区按 float 对齐;若 int PCM 给到 `nBlockAlign` 整数倍即 OK。

12. **`APECompressCore::~CAPECompressCore` 析构**
    会 `Exit() + Wait()`,等 worker 线程跑完再 `delete [] m_aryPredictors`。**主线程 close 时,先要保证 main 不再投递新帧**(即所有 EncodeFrame 的 worker 都处于 ready 状态),否则工作线程在 `m_semProcess.Wait()` 时立刻退出,但**还有正在执行的 `Encode` 必须等到结束**;这是 CThread 实现保证的。

---

## 7. 验证建议

1. **单元测试**:对 1-channel 8/16/24/32-bit PCM 做编码 → 解码(可用 ape 上游的 decoder 或 maclite2 的 decoder),MD5 必须一致。
2. **跨线程**:模拟 `nThreads = 1, 2, 4`,确认帧顺序、MD5、seek table 都一致。
3. **极端帧大小**:`nFrames = 1`(总块数 < nBlocksPerFrame)、`nFrames = nBlocksPerFrame`(整一帧)、`nFrames = nBlocksPerFrame+1`(两帧)。
4. **Float 32**:`wFormatTag = WAVE_FORMAT_IEEE_FLOAT`。
5. **多通道**:6 通道 16-bit WAV 体(中间环绕布局),确认 `CPrepare` 的 6 通道 mid-side 路径无误。
6. **已知标准文件**:拿一个已用 ape 13.18 编码的 .ape,用 maclite2 解码,比对(后者是 decoder 模块的验证,本次迁移不做)。
7. **跨编译器**:GCC 13/14/15 + Clang 17/18 + appleclang 16,确保 `-O2` / `-O3 -ffast-math` 都能编过。

---

## 8. 总结

编码路径在 maclite2 上要做的事,实质上是把 `Source/MACLib/` 下 7 个核心类(`APECompress / APECompressCreate / APECompressCore / CPrepare / CPredictorCompress / CBitArray / IBitArray`)和它们依赖的 `RollBuffer / ScaledFirstOrderFilter / NNFilter + SIMD / MD5 / CRC / GlobalFunctions / Thread / Semaphore` 抄一遍,**删掉** `Interim.h` + `NewPredictor.h` 中的 `#include "Interim.h"` + `NNFilter.cpp` 中 dispatch 的 Interim 分支,**再** 用一层 C 包装(`mac_encoder_open / write / close`)对外。

APE 文件格式版本始终 `3990`;PCM 输入只接受 8/16/24/32-bit、`nChannels ∈ [1,32]`、`wFormatTag ∈ {PCM, IEEE_FLOAT}`;线程默认 1,后续可暴露调参;SIMD 调度保留 SSE2/SSE4.1/AVX2/AVX512(可选 VBMI2)四档,删除 ARM/RISC-V/PowerPC 实现。

上行调用链的"PCM 入口"在 maclite2 里就是 `mac_encoder_open` + `mac_encoder_write`;上行 `CompressFileW2` 里的 `CInputSource::CreateInputSource` 嗅探与 `nFlags` 推测(AIFF/W64/SND/CAF)在 maclite2 中**完全省略**,这部分代码逻辑(以及 WAVInputSource.cpp 等)直接不进 maclite2 的编码模块。
