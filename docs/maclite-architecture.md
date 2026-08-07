# maclite 编解码器架构设计文档

> 本文档基于 `MAC_1318_SDK`（Monkey's Audio 13.18 SDK）的源码梳理，目标是重新实现一个 **maclite**：仅包含编解码器，移除 3.97/3.99 之前的字节流格式，移除因历史错误引入的 24-bit 补救路径，去掉 x86 以外的 SIMD 实现（保留 x86 上的 SSE2/SSE4.1/AVX2/AVX512），并提供稳定、可被 C 调用的接口。

文档分四部分：

1. 总体分层与设计目标
2. 类继承关系与职责
3. 编码路径（端到端）
4. 解码路径（端到端）
5. maclite 改造清单（要做 / 不要做）

---

## 1. 总体分层

代码围绕一个核心观察：**APE 编码 = 通道化样本 → 中侧（X/Y）变换 → 多级自适应预测 → Range Coder 熵编码**。围绕这条管线，SDK 拆成清晰的若干层（自下而上）：

```
┌────────────────────────────────────────────────────────────────────┐
│  公开 C API（MACLib.cpp / MACDll.cpp）                              │
│  - CreateIAPECompress / CreateIAPEDecompress / DecompressFile 等    │
└────────────────────────────────────────────────────────────────────┘
                                  │
        ┌─────────────────────────┼──────────────────────────┐
        ▼                         ▼                          ▼
┌──────────────┐         ┌──────────────────┐         ┌──────────────┐
│ IAPECompress │         │  IAPEDecompress  │         │   IAPEInfo   │
│ (CAPECompress│         │  (CAPEDecompress)│         │  (CAPEInfo)  │
│   缓冲/调度) │         │  解码缓冲/调度   │         │  文件元数据  │
└──────────────┘         └──────────────────┘         └──────────────┘
        │                         │                          │
        ▼                         ▼                          ▼
┌──────────────────────────────────────────────────────────────────┐
│          帧编/解码核心（线程化的"Worker"）                       │
│   CAPECompressCore  : CThread，每帧 Run() 一次 Encode()          │
│   CAPEDecompressCore: CThread，每帧 Run() 一次 DecodeFrame()     │
└──────────────────────────────────────────────────────────────────┘
        │                         │
        ▼                         ▼
┌──────────────────┐      ┌──────────────────┐
│ BitArray          │      │ UnBitArray(Base) │
│ (Range 编码器)   │      │ (Range 解码器)   │
└──────────────────┘      └──────────────────┘
        │                         │
        └─────────┬───────────────┘
                  ▼
┌──────────────────────────────────────────────────────────────────┐
│       预测器 + I/O 适配 + 工具                                    │
│   IPredictorCompress / IPredictorDecompress（模板）                │
│   CPredictorCompress<int,short>  / ...<int64,int>                │
│   CPredictorDecompress3950toCurrent<...>                          │
│   CNNFilter<...>（含 SSE2/SSE4.1/AVX2/AVX512 派发）              │
│   CScaledFirstOrderFilter（简单 IIR）                             │
│   CRollBufferFast / CRollBuffer（环形历史）                       │
│                                                                  │
│   CPrepare（通道化 + 中侧变换 + CRC + Special 码检测）             │
│   IAPEIO / CWinFileIO / CStdLibFileIO / CMemoryIO / CWholeFileIO │
│   CFloatTransform（IEEE float ⇄ 内部表示）                         │
│   CMD5Helper、CRC、CCircleBuffer、CSemaphore、CThread              │
└──────────────────────────────────────────────────────────────────┘
```

要点：

- **范围**："maclite" 仅需 `Source/MACLib/` + `Source/Shared/` 下的部分（不需 MAC 应用、MACDll 插件、WAV 输入解析、APL、Tag、MFC UI、DirectShow、Wasabi）。
- **线程模型**：编码端每 `CAPECompressCore` 是一个 worker，对应一个帧；解码端每 `CAPEDecompressCore` 是一个 worker，同样对应一个帧。`APECompressCreate` / `APEDecompress` 用 `m_nNextWorker` 轮转调度，实现"pipeline + 多线程帧并行"。
- **同步**：每个 worker 持有一对 semaphore：`m_semProcess`（任务信号）、`m_semReady`（完成信号），构造时立即 `Wait()`，保证 `Run()` 阻塞直到 `EncodeFrame`/`DecodeFrame` 被调用。
- **API 形态**：内部以 `IAPECompress`/`IAPEDecompress`（继承自 `IAPEInfo`）做 C++ 入口；对外由 `extern "C"` 工厂函数（`CreateIAPECompress`、`CreateIAPEDecompress` 等）暴露，新加 C 接口只需再包一层。

---

## 2. 类继承关系与职责

### 2.1 公共 API 头（`Shared/MACLib.h` 与 `Source/MACLib/MACLib.h` 内容一致）

| 类型 | 角色 |
|---|---|
| `APE_DESCRIPTOR`（结构） | 文件最前 52 字节：魔数 `'MAC '/'MACF'`、`nVersionEncoder`(=3990)、`nVersionProgram`、各段大小、MD5 |
| `APE_HEADER`（结构） | 紧跟 descriptor 的 24 字节：压缩等级、格式 flag、每帧块数、末帧块数、总帧数、位深/通道/采样率 |
| `WAVE_HEADER` / `RF64_HEADER` | 解码后输出的 WAV/RF64 头结构（`WAVE_HEADER` ⇄ Cool Edit/Windows 兼容） |
| `IAPEProgressCallback` / `CAPEProgressCallbackInfo` | 进度回调（C 函数指针 + 用户数据） |
| `IAPEInfo` | 元数据查询接口：`GetInfo(APE_INFO_FIELDS, p1, p2)`；提供模板 `Get<T>()`、`GetIO()`、`GetTag()`、`GetFileInfo()` |
| `IAPEDecompress : IAPEInfo` | 解码接口：`GetData`、`Seek`、`SetNumberOfThreads` |
| `IAPECompress` | 编码接口：`Start/StartEx`、`AddData`、`LockBuffer/UnlockBuffer`、`AddDataFromInputSource`、`Finish`、`SetNumberOfThreads` |
| `APE_INFO_FIELDS`（枚举） | 1000+ = 文件元数据；2000+ = 解码器运行时状态 |
| `IID3v2Tag` | 仅声明，分析 ID3v2（maclite 实际上不需要带进来） |

外部 `extern "C"` 工厂函数：

```
CreateIAPETagFromIO / CreateIAPETagFromFilename   // maclite 不实现
CreateIAPEInfo(pErrorCode, pIO)
CreateIAPEDecompress(filename, ...)
CreateIAPEDecompressEx(pIO, ...)                  // 接收自定义 I/O
CreateIAPEDecompressEx2(pAPEInfo, start, finish, ...) // 从已有 IAPEInfo 上切片
CreateIAPECompress(pErrorCode)
+ 一批 DecompressFileW / CompressFileW / VerifyFileW 等便捷函数
```

**maclite 的新 C 接口**应当直接基于工厂函数，不必再保留文件级便捷函数（让调用方管理 buffer/seek）。

### 2.2 编码器链路

```
                 ┌──────────────────────┐
IAPECompress ───▶│  CAPECompress         │  缓冲 + I/O + 多线程派发
                 │  (APECompress.cpp)    │  m_spBuffer / m_nBufferHead/Tail
                 └──────────┬───────────┘
                            ▼
                 ┌──────────────────────┐
                 │  CAPECompressCreate   │  帧调度 + 文件格式生成
                 │  (APECompressCreate)  │  seek 表、MD5、帧写入
                 │                       │  m_spAPECompressCore[32]
                 └──────────┬───────────┘
                            ▼
                 ┌──────────────────────┐
                 │  CAPECompressCore     │  CThread：跑一帧
                 │  (APECompressCore)    │  Prepare → Encode → Flush
                 │  per-channel:         │
                 │   m_aryPredictors[]   │  → IPredictorCompress
                 │   m_aryBitArrayStates │  → CBitArray
                 └──────────┬───────────┘
                            ▼
                 ┌──────────────────────┐
                 │  CPrepare             │  通道化 + M/S + CRC + special
                 │  (Prepare.cpp)        │  m_spData[ ch * nFrameBlocks + i ]
                 └──────────────────────┘
```

**`CAPECompress` (`APECompress.cpp`)**

- 公开：`Start/StartEx`、`AddData`、`LockBuffer/UnlockBuffer`、`GetBufferBytesAvailable`、`AddDataFromInputSource`、`Finish`、`SetNumberOfThreads`。
- 私有：`ProcessBuffer(bool bFinalize)`、`HandleFloat(...)`、`m_spBuffer`、`m_spAPECompressCreate`、`m_spioOutput`、`m_bFloat`。
- **缓冲模型**：调用方通过 `LockBuffer` 直接写到环形 PCM 缓冲；`UnlockBuffer` 后 `ProcessBuffer` 把累积够一个 frame 的部分交给 `CAPECompressCreate::EncodeFrame`。
- **Float 处理**：若 `bFloat`（来自 `WAVE_FORMAT_IEEE_FLOAT` 或显式参数），`ProcessBuffer` 在编码前调用 `CFloatTransform::Process` 把 IEEE float 转成内部表示。

**`CAPECompressCreate` (`APECompressCreate.cpp`)**

- 公开：`Start`、`EncodeFrame`、`Finish`、`GetFullFrameBytes`、`GetTooMuchData`。
- 私有：
  - `InitializeFile` 写 descriptor / header / 空白 seek table / 原始 WAV header data。
  - `FinalizeFile` 回写 seek table、补全 `nAPEFrameDataBytes`、`nTerminatingDataBytes`、填入 MD5。
  - `WriteFrame` 写一个已编码帧并维护 seek 表。
  - `FixupFrame` **跨帧位流拼接**：当帧不是 4 字节整数倍时，保留首帧尾部的余字节，把下一帧的前 `nFinalBytes` 字节顶上去。这是 maclite 必须保留的细节（见 §5）。
- 持有：`m_spSeekTable`、`m_spIO`、`m_spAPECompressCore[32]`、`m_nThreads`、`m_nNextWorker`、`m_nFinalWord`、`m_nFinalBytes`、`CMD5Helper m_MD5`、`m_nFrameIndex`、`m_nLastFrameBlocks`。
- **轮转调度**：每次 `EncodeFrame` 取下一个 worker，先把上一帧的产物写盘，再让它编码当前帧；写盘前先 `WriteFrame`（更新 seek 表）再做 `FixupFrame`。
- **块数**：`m_nBlocksPerFrame` = 73728；`APE_COMPRESSION_LEVEL_EXTRA_HIGH` ×4；`APE_COMPRESSION_LEVEL_INSANE` ×16。

**`CAPECompressCore` (`APECompressCore.cpp`)**

- 继承 `CThread`。
- 公开：`EncodeFrame`、`WaitUntilReady`、`GetFrameBuffer/GetFrameBytes`、`Exit`。
- 工作循环 `Run()`：等 `m_semProcess` → 调 `Encode` → `m_semReady.Post`。
- `Encode` 流程：
  1. `m_spBitArray->ResetBitArray()`
  2. `Prepare`（CRC + special codes 编码）
  3. 对每通道：`m_aryPredictors[z]->Flush()` + `m_spBitArray->FlushState`
  4. `m_spBitArray->FlushBitArray()` 初始化 range coder
  5. 按通道数走不同分支（mono / stereo 普通 / stereo mid-side 隐式 / 多通道）：
     - **stereo 普通**（3950+）：先编码 Y(`m_spData[m_nMaxFrameBlocks+z]`)，用上一个 X 做上下文；再编码 X，用刚得到的 Y 做上下文。
     - **stereo pseudo**：仅编码 X，Y 直接置 0。
     - **stereo silence**：都置 0。
     - **mono**：仅一道。
     - **多通道 (>2)**：逐通道独立编码。
  6. `m_spBitArray->Finalize()` + `AdvanceToByteBoundary()`。
- 私有缓冲：`m_spInputData`（一帧原始 PCM）、`m_spData`（中间 int 缓冲，长度 `nMaxFrameBlocks * nChannels`）、`m_spBitArray`（Range 编码器输出）。

**`IPredictorCompress` / `CPredictorCompress<INTTYPE, DATATYPE>` (`NewPredictor.cpp`)**

- 接口：`CompressValue(int nA, int nB=0)` → 返回残余（residual），`Flush()`。
- 模板实例化：`<int, short>`（≤16-bit 用）、`<int64, int>`（32-bit 用）。
- 三阶段预测：
  1. **`CScaledFirstOrderFilter<INTTYPE,31,5>`**：`n - (m_nLastValue * 31) >> 5`，去除一阶低频漂移。
  2. **固定系数线性预测**（系数 `m_aryM[8]`）：4 抽头自回归（A 路）+ 5 抽头（B 路，使用 channel B），合并 `>> 10` 后从 stage1 输出里减去。
  3. **神经网络滤波器**（可选 1~3 个 `CNNFilter`），按压缩级别启用：
     - FAST：不启用
     - NORMAL：1× `(16, 11)`
     - HIGH：1× `(64, 11)`
     - EXTRA HIGH：1× `(256, 13)` + 1× `(32, 10)`
     - INSANE：1× `(1280, 15)` + 1× `(256, 13)` + 1× `(16, 11)`
- 自适应：`m_rbAdapt` 把每个系数的符号打包成 ±1，然后按 `nOutput` 的方向更新 `m_aryM`。

**`CScaledFirstOrderFilter` (`ScaledFirstOrderFilter.h`)**

- 一阶 IIR：`Compress(n) = n - (m_nLastValue * MULTIPLY) >> SHIFT`，`Decompress` 镜像还原。
- 仅在 `NewPredictor` 里使用。

**`CNNFilter<INTTYPE, DATATYPE>` (`NNFilter.cpp` + `NNFilter*.cpp`)**

- 拥有 `m_paryM`（自适应系数）、`m_rbInput`（最近输入的 512 元素环形）、`m_rbDeltaM`（系数增量）、`m_nRunningAverage`。
- 计算：`output = input - ((M·Input + 1 << (shift-1)) >> shift)`（压缩），解码是镜像。
- 自适应：`AdaptGeneric` 把 `m_rbDeltaM[-order]` 累加到 `M`；`UPDATE_DELTA_NEW` 根据 |output| 动态调整 delta 大小（运行平均自适应步长）。
- **SIMD 派发**（保留 x86）：
  - `CompressImpl` / `DecompressImpl` 是成员函数指针，构造时按 CPU 特性 + `sizeof(INTTYPE)` + `nOrder` 选择 `CompressGeneric` / `CompressSSE2` / `CompressSSE41` / `CompressAVX2` / `CompressAVX512`。
  - **maclite 删除**：Neon、RVV、AltiVec 实现文件整组移除，对应的 `__arm*`、`__riscv`、`__powerpc` 分支删除；`GetNeonAvailable`、`GetRVVAvailable`、`GetAltiVecAvailable` 等 cpufeatures 调用清掉。
- 文件版本选择：当 `Version.m_nVersion < 3980`，解码强制 `DecompressGeneric`；当 `Version.m_nFlags & APE_VERSION_FLAG_INTERIM`，使用 `DecompressGenericInterim`（maclite **不要** interim 路径，见 §5）。

**`CBitArray` (`BitArray.cpp`)**

- Range coder 编码器：32-bit `low/range/help/buffer`，`ENCODE_FAST(RANGE_WIDTH, RANGE_TOTAL, SHIFT)`、`ENCODE_DIRECT(VALUE, SHIFT)` 宏写出"溢出符号 + 数值"。
- 模型：64 元素的 `RANGE_TOTAL`/`RANGE_WIDTH` 表（近似 Zipf 分布，小值出现概率高）。
- 每符号编码：sign-fold → `nOverflow = value / nPivotValue`（pivot = `nKSum/32`，并按需触发 OVERFLOW_PIVOT_VALUE=32768）；`nBase = value % nPivotValue`，pivot 大时按 16 位分两段输出。
- `Finalize` 收尾输出 4 个字节（`nTemp` + 3 个 0），`AdvanceToByteBoundary` 对齐到字节。

**`CPrepare` (`Prepare.cpp`)**

- **作用**：把多通道 PCM（任意位深/通道数）转换成内部 int 缓冲 `m_spData`，同时算 CRC 和 special code。
- **通道布局**：对 mono/stereo，`m_spData[0..nFrameBlocks-1]` 是 X/R，主声道；`m_spData[nFrameBlocks..2*nFrameBlocks-1]` 是 Y/L-R。
- **M/S 变换**（2 通道）：`Y = L - R`；`X = R + Y/2`。解码反向：`R = X - Y/2`；`L = R + Y`。
- **多通道**：按 WAVEFORMATEXT 通道顺序，LR 对 / C/LFE / Surround LR / Rear LR 等固定通道对做 M/S，其他通道直通。
- **CRC**：对原始字节计算（big-endian 上先 byte-swap），`CRC ^= 0xFFFFFFFF; CRC >>= 1; CRC |= (specialCodes ? 1<<31 : 0)`。
- **Special codes**：在 16-bit stereo 下检测 `LPeak==0`/`RPeak==0`/`Y==0` 整帧 → 对应 `SPECIAL_FRAME_LEFT/RIGHT_SILENCE`、`SPECIAL_FRAME_PSEUDO_STEREO`，编码时可大幅省位。
- maclite 改造：删除 `UnprepareOld`（旧版 bitstream）和 `Prepare` 中所有 24-bit 路径的写入 if 分支（保留读路径），保留 8/16/32-bit 整数与 32-bit float 的全部逻辑。

### 2.3 解码器链路

```
                  ┌───────────────────────┐
IAPEDecompress ──▶│ CAPEDecompress         │  I/O + 多线程帧调度 + 缓冲
                  │ (APEDecompress.cpp)    │  m_cbFrameBuffer (CCircleBuffer)
                  └──────────┬────────────┘
                             ▼
                  ┌───────────────────────┐
                  │ CAPEDecompressCore     │  CThread：跑一帧
                  │ (APEDecompressCore.cpp)│  StartFrame → Decode → EndFrame
                  │ per-channel:           │
                  │   m_aryPredictor[]     │  → IPredictorDecompress
                  │   m_aryBitArrayStates  │  → CUnBitArray
                  └──────────┬────────────┘
                             ▼
                  ┌───────────────────────┐
                  │ CUnBitArrayBase        │  Range 解码 + 缓冲管理
                  │  ↑ CUnBitArray (3990+) │  DecodeValueRange / FlushBitArray
                  │  ↑ UnBitArrayOld(<3900)│  (maclite 删除)
                  └───────────────────────┘
```

**`CAPEDecompress` (`APEDecompress.cpp`)**

- 构造时通过 `IAPEInfo` 拿到 `nBlockAlign`、`APE_INFO_BLOCKS_PER_FRAME`、`APE_INFO_TOTAL_FRAMES` 等。**硬性要求 `APE_INFO_FILE_VERSION >= 3930`**，并对 3990 以下的版本保留创建路径（maclite 删除）。
- 多线程：`m_spAPEDecompressCore[32]` + `m_nNextWorker` 轮转。
- `GetData(pBuffer, nBlocks, pBlocksRetrieved, pProcessing)`：
  - 确保 `InitializeDecompressor`（懒初始化，构造时不开线程）。
  - 通过 `m_cbFrameBuffer` 取已解码数据；若空，则 `WaitUntilReady` 一个 worker → 拷进 buffer → `ScheduleFrameDecode` 给它派下一个 frame（pipeline）。
  - 出错时往 buffer 灌静音。
  - 末尾 `CFloatTransform::Process`（如果 file 是 float）、signed-8 修正、字节序 swap（如果请求）。
- `Seek`：取消所有 in-flight frame，重新定位到 `nBaseFrame`，若不是块边界则丢弃前 `nBlocksToSkip` 个块（用一个临时 buffer 触发 `GetData`）。
- `GetInfo`：覆盖 `APE_DECOMPRESS_*` 字段和 ranged-mode 下的 WAV header 派生。

**`CAPEDecompressCore` (`APEDecompressCore.cpp`)**

- 构造只拿 `WAVEFORMATEX`、`nBlockAlign`、置好 semaphore。
- `DecodeFrame(nSkipBytes, nFrameBlocks)` 投递任务；`Run()` 真正跑：
  1. `InitializeDecompressor`（懒创建 predictors；按位深 `<32` 选 `<int,short>`，否则 `<int64,int>`；按 version `>= 3950` 选 `CPredictorDecompress3950toCurrent`，`< 3950` 走 `CPredictorDecompress3930to3950`（maclite 删除后者））。
  2. `StartFrame`：解码 stored CRC；读 special codes；flush predictors；flush bit array。
  3. `DecodeBlocksToFrameBuffer`：按通道数分支。
     - **2ch 普通 3950+**：每块先 `DecodeValueRange` 出 Y → `DecompressValue(Y, nLastX)` → 得 Y；再 `DecodeValueRange` 出 X → `DecompressValue(X, Y)` → 得 X；更新 `m_nLastX`；调用 `CPrepare::Unprepare` 写出 (R, L)。
     - 其他分支（mono / 4ch / 6ch / 8ch）：见源码分支，结构和 Prepare 对称。
  4. `EndFrame`：`Finalize` + 校验 CRC（`m_nCRC^0xFFFFFFFF >> 1 == m_nStoredCRC`）。
- 错误处理：catch 异常 → `m_bErrorDecodingCurrentFrame = true`；外层 `DecodeFrame` 主循环会再调一次（仅 24-bit 路径）—— **maclite 删除整段 `if (... == 24) ... interim`** 补救。

**`IPredictorDecompress` / `CPredictorDecompress3950toCurrent` (`NewPredictor.cpp`)**

- 镜像 `CPredictorCompress`：
  1. 先做 NN filter（顺序与压缩时相反：`m_spNNFilter2 → m_spNNFilter1 → m_spNNFilter`）。
  2. Stage1 自适应线性预测（系数 `m_aryMA/MB`）。
  3. 自适应更新 `m_aryMA/MB`。
  4. `CScaledFirstOrderFilter::Decompress`。
- 与 `CPredictorCompress` 的差别：维护 `m_nLastValueA`（解码端保留上一次的 X 解码值给 Y 用），使用两套环形 `m_rbPredictionA/B`、`m_rbAdaptA/B`。
- 文件版本 <3980 时 `CNNFilter::DecompressGeneric` 使用 `UPDATE_DELTA_OLD`（maclite 不再需要）。

**`CUnBitArrayBase` / `CUnBitArray` (`UnBitArrayBase.cpp` / `UnBitArray.cpp`)**

- `CUnBitArrayBase` 维护 `m_spBitArray`（uint32 数组）、`m_nCurrentBitIndex`、`m_nGoodBytes`；`FillBitArray` 把尾部剩余字节移到前端，再从 `m_pIO` 读新数据填充；`DecodeValueXBits(nBits)` 跨字读位。
- `CreateHelper` 一次性分配 16384 字节（`CUnBitArray`）或 16384 字节起。
- `CUnBitArray`（version >= 3990）：
  - `DecodeValueRange` 实现 range coder 解码：`pivot = max(ksum/32, 1)`；先 `DecodeOverflow`（得到 nOverflow + pivot）；再分两次 range 解码得 `nBase`；结果 `value = nBase + nOverflow*pivot`。
  - 当 pivot ≥ 2^16 时按 `nSplitFactor = 1 << nShiftBits` 拆成两段解码。
  - 每符号后更新 `nKSum`（按 `(value+1)/2 - (ksum+16)>>5`），并按 `K_SUM_MIN_BOUNDARY` 上下调整 `k`。
  - `FlushBitArray` 重新初始化 range coder 状态；`Finalize` 跳过尾部 padding 字节。
- `CreateUnBitArray(...)` 是工厂：version < 3990 → `UnBitArrayOld` / `UnBitArray3891To3989`；version ≥ 3990 → `CUnBitArray`。**maclite 直接保留 `CUnBitArray` 一个分支**。

**`CCircleBuffer` (`Shared/CircleBuffer.cpp`)**

- 环形 PCM 缓冲，`GetDirectWritePointer` / `UpdateAfterDirectWrite` 提供零拷贝写入；遇到 end-cap 时自动回卷；`Get` 拷贝出去。
- `UpdateCRC` 用 `CCRC` 增量算 CRC。

**`CFloatTransform` (`FloatTransform.cpp`)**

- IEEE float（标准 IEEE 754）⇄ 内部整数（"left-justified"）互转；用于 `APE_FORMAT_FLAG_FLOATING_POINT`。

### 2.4 文件 / I/O / 工具

| 类 | 文件 | 作用 |
|---|---|---|
| `IAPEIO` | `Shared/IAPEIO.h` | 抽象 I/O 接口（Open/Close/Read/Write/Seek/Create/Delete/SetEOF/GetBuffer/GetPosition/GetSize） |
| `CWinFileIO` | `Shared/WinFileIO.{h,cpp}` | Windows 后端（`CreateFile`/`ReadFile`/`WriteFile`） |
| `CStdLibFileIO` | `Shared/StdLibFileIO.{h,cpp}` | POSIX / stdio 后端 |
| `CMemoryIO` | `Shared/MemoryIO.{h,cpp}` | 内存后端（用于单帧缓存） |
| `CWholeFileIO` | `Shared/WholeFileIO.{h,cpp}` | 把流式 I/O 一次性读进内存（解决 `APE_FILE_SIZE_UNDEFINED`，如管道） |
| `CBufferIO` | `Shared/BufferIO.{h,cpp}` | 缓冲读 I/O（maclite 可选） |
| `CMD5Helper` | `Source/MACLib/MD5.{h,cpp}` | MD5；仅 `AddData/GetResult` 两个公开 API |
| `CCRC` | `Shared/CRC.{h,cpp}` | 帧 CRC（poly = 0x04C11DB7，按位实现） |
| `CThread` | `Shared/Thread.{h,cpp}` | 跨平台线程包装 |
| `CSemaphore` | `Shared/Semaphore.{h,cpp}` | 跨平台信号量 |
| `CRollBuffer` / `CRollBufferFast` | `Shared/RollBuffer.h` | 模板环形缓冲，`operator[]` 支持负下标 |

`CAPEInfo` / `APEHeader` / `WAVInputSource` / `APETag` 等都在 `Source/MACLib/` 下，但属于"应用层"——**maclite 可以把 `CAPEInfo` 砍掉，把 descriptor/header/seek 解析抽成纯函数；`APETag`、`WAVInputSource`、`APL` 相关代码全部不带**。

---

## 3. 编码路径（端到端）

> 全部路径对应一个调用方：`compressor->Start(...) → AddData(...) 多次 → Finish(...)`。

```
调用方
  │
  ▼
CAPECompress::Start(filename, wfe, bFloat, nMaxAudioBytes, level, ...)
  ├─ CreateIAPEIO() → m_spioOutput
  ├─ m_spioOutput->Create(filename)
  └─ m_spAPECompressCreate->Start(m_spioOutput, nThreads, wfe, nMaxAudioBytes, level, ...)
        ├─ 选择 m_nBlocksPerFrame  = 73728 / *4 / *16
        ├─ 启动 m_nThreads 个 CAPECompressCore worker（CThread::Start）
        └─ InitializeFile(m_spIO, wfe, nMaxFrames, level, pHeaderData, nHeaderBytes)
              ├─ 写 APE_DESCRIPTOR (52 字节)
              ├─ 写 APE_HEADER (24 字节)
              ├─ 写空 seek table (nMaxFrames * 4 字节)
              └─ 写原始 WAV header data（若有）

  ▼
CAPECompress::AddData(pData, nBytes)            ── 多次调用
  └─ while: LockBuffer → memcpy → UnlockBuffer → ProcessBuffer
        └─ ProcessBuffer
              ├─ if (bFloat) CFloatTransform::Process(buf, nSamples)
              └─ while tail-head >= m_spAPECompressCreate->GetFullFrameBytes():
                    ├─ EncodeFrame(buf+head, nFrameBytes)
                    │   └─ CAPECompressCreate::EncodeFrame(input, nInputBytes)
                    │         ├─ pWorker->WaitUntilReady()
                    │         ├─ if (pWorker->GetFrameBytes() > 0)
                    │         │      WriteFrame(pWorker->GetFrameBuffer(), pWorker->GetFrameBytes())
                    │         │        ├─ SetSeekByte(frameIndex, currentPos + m_nFinalBytes)
                    │         │        ├─ FixupFrame(...)           // 跨帧位流拼接
                    │         │        ├─ MD5.AddData(...)
                    │         │        ├─ m_spIO->Write(...)
                    │         │        └─ 更新 m_nFinalWord/Bytes
                    │         └─ pWorker->EncodeFrame(input, nInputBytes)  // 异步
                    │              ├─ memcpy 到 m_spInputData
                    │              ├─ m_nInputBytes = nInputBytes
                    │              └─ m_semProcess.Post()
                    └─ head += nFrameBytes
              └─ memmove 剩余

  ▼
CAPECompress::Finish(pTerminatingData, nTerminatingBytes, nWAVTerminatingBytes)
  ├─ ProcessBuffer(true)                       // 编码剩余尾巴（nThreshold=0）
  └─ m_spAPECompressCreate->Finish(...)
        ├─ 轮转所有 worker：WaitUntilReady → WriteFrame → Exit → Wait
        ├─ if (m_nFinalBytes == 0) m_nFinalWord = 0
        ├─ MD5.AddData(&m_nFinalWord, 4)
        ├─ m_spIO->Write(&m_nFinalWord, 4)     // 写最后余下的 4 字节
        └─ FinalizeFile(m_spIO, nFrames, nLastFrameBlocks, ...)
              ├─ 写 terminating data + MD5.AddData(nWAVTerminatingBytes)
              ├─ Seek(0) → 读 descriptor & header
              ├─ 填 nAPEFrameDataBytes (low/high) / nTerminatingDataBytes
              ├─ MD5 续算 APEHeader + seek table
              ├─ MD5.GetResult → APEDescriptor.cFileMD5
              └─ Seek(0) → 重写 descriptor + header + seek table
```

**`CAPECompressCore::Encode(input, nInputBytes)` 主循环**（worker 线程内）：

```
ResetBitArray
Prepare(input, nBytes, &specialCodes)              // CPrepare
  ├─ *pCRC = 0xFFFFFFFF
  ├─ 按位深/通道布局解 PCM → m_spData[ ch * nFrameBlocks + block ]
  │     （2ch:  Y= L-R;  X = R + Y/2）
  │     （mono: X = R; Y 不写）
  │     （4/6/8ch: 多对 M/S + 直通）
  ├─ CRC_update(pRawData)                          // CCRC
  ├─ 检测 16-bit stereo silence / pseudo-stereo → specialCodes
  └─ 返回 *pCRC = (CRC ^ 0xFFFFFFFF) >> 1 | (special?1<<31:0)
EncodeUnsignedLong(CRC)                            // 32 bit 直写
if (specialCodes) EncodeUnsignedLong(specialCodes)

for each channel:                                  // flush 每通道
    predictor->Flush()
    BitArray.FlushState(state[ch])

BitArray.FlushBitArray()                           // range coder 初始化

按通道数分支：
  2ch 普通 (3950+):
    for z in [0, nInputBlocks):
      Y_residual = predictor[1].CompressValue(m_spData[nMaxFrameBlocks + z], nLastX)
      BitArray.EncodeValue(Y_residual, state[1])
      X_residual = predictor[0].CompressValue(m_spData[z], m_spData[nMaxFrameBlocks + z])
      BitArray.EncodeValue(X_residual, state[0])
      nLastX = m_spData[z]
  2ch pseudo: 仅编码 X
  2ch silence: 都不编码
  mono: 单通道循环
  >2ch: 逐通道独立编码

BitArray.Finalize()
BitArray.AdvanceToByteBoundary()
```

**`CBitArray::EncodeValue(value, state)`**：见 §2.2；这里 range coder 输出连续的位流，跨帧时通过 `FixupFrame` 保留尾部不完整的 1~3 字节作为下一帧前缀。

---

## 4. 解码路径（端到端）

```
调用方
  │
  ▼
CreateIAPEDecompress(filename, &err, ...)
  ├─ new CAPEInfo(pErrorCode, filename, pTag, bAPL, bReadOnly, bAnalyzeTagNow, bReadWholeFile)
  │     ├─ CreateIAPEIO() → m_spIO; Open(filename)
  │     ├─ 如果 size == APE_FILE_SIZE_UNDEFINED 或 bReadWholeFile：CWholeFileIO 包一层
  │     └─ GetFileInformation()
  │           └─ CAPEHeader(m_spIO).Analyze(pInfo)
  │                 ├─ FindDescriptor(true)：跳过 ID3v2、扫描 "MAC "/"MACF"
  │                 ├─ if (version >= 3980) AnalyzeCurrent(pInfo)
  │                 │     ├─ 读 APE_DESCRIPTOR (52 字节)
  │                 │     ├─ 读 APE_HEADER (24 字节)
  │                 │     ├─ 填 APE_FILE_INFO 各字段
  │                 │     ├─ 计算 nTotalBlocks / nWAV*Bytes / nLengthMS / ...
  │                 │     ├─ 读 seek table (uint32[]) → Convert32BitSeekTable → spSeekByteTable64[]
  │                 │     ├─ 若 !APE_FORMAT_FLAG_CREATE_WAV_HEADER：读 spWaveHeaderData
  │                 │     └─ 各种 sanity check (nBlocksPerFrame, nFinalFrameBlocks)
  │                 └─ else AnalyzeOld(pInfo)                        ← maclite 删除
  ├─ if (version in {3990..APE_FILE_VERSION_NUMBER, 4110})           ← 4110 特殊情况保留？
  │       spAPEDecompress.Assign(new CAPEDecompress(&err, pAPEInfo))
  └─ else if (version 3930..APE_FILE_VERSION_NUMBER) CAPEDecompress ← maclite 删除
        else if (version < 3930) CAPEDecompressOld                  ← maclite 删除
        else error

  ▼
IAPEDecompress::GetData(pBuffer, nBlocks, pBlocksRetrieved, pProcessing)
  └─ CAPEDecompress::GetData(...)
        ├─ InitializeDecompressor()                     // 懒初始化
        │     ├─ new CAPEDecompressCore(...) × m_nThreads
        │     ├─ CThread::Start() × m_nThreads
        │     └─ Seek(0)
        └─ while (nBlocksLeft > 0):
              while (m_cbFrameBuffer 空 && !error):
                ├─ pWorker = m_spAPEDecompressCore[m_nNextWorker]
                ├─ pWorker->WaitUntilReady()
                ├─ if (error): 用静音填充 buffer
                ├─ else: pWorker->GetFrameData → m_cbFrameBuffer (零拷贝)
                ├─ if (m_nCurrentFrame < TOTAL_FRAMES):
                │      ScheduleFrameDecode(pWorker, m_nCurrentFrame++)
                │        ├─ nSeekRemainder = (SEEK_BYTE[n] - SEEK_BYTE[0]) % 4
                │        ├─ nFrameBytes = FRAME_BYTES[n] + nSeekRemainder + 4
                │        ├─ pWorker->GetInputBuffer(nFrameBytes)
                │        ├─ m_spIO->Seek(SEEK_BYTE[n] - nSeekRemainder, Begin)
                │        ├─ m_spIO->Read(...)
                │        └─ pWorker->DecodeFrame(nSeekRemainder, FRAME_BLOCKS[n])
                └─ m_nNextWorker = (m_nNextWorker + 1) % m_nThreads
              nBlocksThisPass = min(nBlocksLeft, buffer 中的块)
              m_cbFrameBuffer.Get(pBufferGet, nBlocksThisPass * nBlockAlign)
              nBlocksLeft -= nBlocksThisPass

        // 后处理
        if (FLOAT_FLAG) CFloatTransform::Process(buffer, nChannels * nBlocksDecoded)
        if (pProcessing.bApplySigned8BitProcessing) 修正 8-bit signed
        if (pProcessing.bApplyBigEndianProcessing) SwitchBufferBytes
```

**`CAPEDecompressCore::DecodeFrame()` 内部**（worker 线程）：

```
InitializeDecompressor()                              // 懒：创建 predictors
  ├─ m_cbFrameBuffer.CreateBuffer(nBlocksPerFrame * nBlockAlign, nBlockAlign*64)
  ├─ if (version >= 3950)  → CPredictorDecompress3950toCurrent<...>
  │     else               → CPredictorDecompress3930to3950          ← maclite 删除
  └─ 位深 <32 → <int,short>，否则 <int64,int>

StartFrame()
  ├─ m_nCRC = 0xFFFFFFFF
  ├─ m_nStoredCRC = UnBitArray.DecodeValue(UNSIGNED_INT)             // 32 bit
  ├─ if (APE_GET_USES_SPECIAL_FRAMES) && (storedCRC & 0x80000000):
  │      m_nSpecialCodes = UnBitArray.DecodeValue(UNSIGNED_INT)
  │      m_nStoredCRC &= 0x7FFFFFFF
  ├─ for ch: predictor->Flush(); UnBitArray.FlushState(state[ch])
  ├─ UnBitArray.FlushBitArray()                                      // range coder 重置
  └─ m_nLastX = 0

DecodeBlocksToFrameBuffer(nBlocks)                                    // 见 §2.3 分支
  for nBlocksProcessed in [0, nBlocks):
    按通道布局从 UnBitArray.DecodeValueRange(state[ch]) → predictor->DecompressValue → m_sparyChannelData
    CPrepare::Unprepare(m_sparyChannelData, wfe, m_cbFrameBuffer.GetDirectWritePointer())
    m_cbFrameBuffer.UpdateAfterDirectWrite(m_nBlockAlign)
  m_nCRC = m_cbFrameBuffer.UpdateCRC(m_nCRC, bytesPerBlock, actualBlocks * channels)
  if (实际写入块数 != 请求块数) m_bErrorDecodingCurrentFrame = true

EndFrame()
  ├─ UnBitArray.Finalize()
  └─ if ((m_nCRC ^ 0xFFFFFFFF) >> 1 != m_nStoredCRC) → m_bErrorDecodingCurrentFrame = true

错误路径：if (m_bErrorDecodingCurrentFrame):
  m_cbFrameBuffer.Empty()
  if (!m_bInterimMode && 24-bit): 进入 interim 模式重建 predictors  → maclite 删除
  else: nResult = ERROR_INVALID_CHECKSUM
```

**`CUnBitArray::DecodeValueRange(state)`**：

```
pivot = max(state.nKSum/32, 1)
nOverflow = DecodeOverflow(pivot)               // 解溢出符号
if pivot >= 2^16:
  把 pivot 拆为 A = pivot/Split + 1, B = Split
  nBaseA = RangeDecode(A)
  nBaseB = RangeDecode(B)
  nBase = nBaseA * Split + nBaseB
else:
  nBase = RangeDecode(pivot)
value = nBase + nOverflow * pivot
更新 state.nKSum（自适应）
更新 state.k
return signed(value)
```

---

## 5. maclite 改造清单

### 5.1 必须保留

- `APE_DESCRIPTOR` / `APE_HEADER` 结构、`APE_FILE_VERSION_NUMBER = 3990`、`APE_PROGRAM_VERSION_NUMBER`。
- Range coder：完整保留 `CBitArray` + `CUnBitArray`（3990+ 单一路径）。
- 编码预测管线：`CScaledFirstOrderFilter` + `CPredictorCompress<int,short>` + 1~3 个 `CNNFilter`（按压缩级别）；`CPredictorCompress<int64,int>` 用于 32-bit。
- 解码预测管线：`CPredictorDecompress3950toCurrent<...>`，同样三层 NN filter（顺序反向）。
- `CPrepare`：保留 8/16/32-bit 整数与 32-bit IEEE float 的 `Prepare/Unprepare` 逻辑；保留多通道（4/6/8ch）的 M/S 映射。
- 多线程 + 帧调度：`CAPECompressCore`/`CAPEDecompressCore` 复用 `CThread/CSemaphore`；`m_nNextWorker` 轮转。
- 跨帧位流拼接 `FixupFrame`（这是格式硬约束，省略则解码端的 seek table 余字节算错）。
- seek table：用 descriptor 给的字节偏移；解码时 `nSeekRemainder = (SEEK_BYTE[n] - SEEK_BYTE[0]) % 4`。
- `CFloatTransform`：仅 32-bit IEEE float；不再支持 24-bit 转 float。
- `CMD5Helper`、`CCRC`、`IAPEIO` 抽象、文件/内存/整文件 I/O。
- C 接口：`CreateIAPECompress/CreateIAPEDecompress/CreateIAPEInfo` + 解码便捷函数。maclite 建议额外提供：
  ```c
  ape_decoder_create(const void* data, size_t size, ape_io_read_cb read_cb,
                     ape_io_seek_cb seek_cb, ape_io_tell_cb tell_cb, void* user,
                     ape_decoder_t** out, int* error);
  size_t ape_decoder_read_pcm(ape_decoder_t*, void* pcm, size_t frames);
  int    ape_decoder_seek(ape_decoder_t*, int64_t frame);
  void   ape_decoder_destroy(ape_decoder_t*);

  ape_encoder_create(ape_io_write_cb, ape_io_seek_cb, ape_io_tell_cb,
                     const ape_waveformat* wfe, int level, int n_threads,
                     ape_encoder_t**, int* error);
  int    ape_encoder_write_pcm(ape_encoder_t*, const void* pcm, size_t bytes);
  int    ape_encoder_finish(ape_encoder_t*);
  void   ape_encoder_destroy(ape_encoder_t*);
  ```
  I/O 用回调函数（`IAPEIO` 风格）替代直接文件依赖。

### 5.2 必须删除

| 模块 | 文件 | 删除原因 |
|---|---|---|
| `Old/` 全部 | `Source/MACLib/Old/*` | 仅用于 3.97 之前的旧位流，maclite 不支持 |
| `CAPEHeader::AnalyzeOld`、`APEInfo::APE_INFO_SEEK_BIT` 的旧表 | `APEHeader.cpp`、`APEInfo.cpp` | 同上 |
| `UnBitArrayOld`、`CUnBitArray3891To3989` 分支 | `UnBitArrayBase.cpp` | version < 3990 直接拒绝 |
| `CPredictorDecompress3930to3950` 分支 | `APEDecompressCore.cpp:172-189` | 同上 |
| 24-bit interim 路径 | `APEDecompressCore.cpp:240-264` + `Interim.h` + `DecompressGenericInterim` | "因错误引入的补救路径"明确目标 |
| `Prepare::Prepare` 中所有 24-bit 解 PCM 分支 | `Prepare.cpp` | 24-bit 不再支持 |
| `Prepare::Unprepare` 中所有 24-bit 写 PCM 分支 | `Prepare.cpp` | 同上 |
| `APE_FORMAT_FLAG_8_BIT` / `_CRC` / `_24_BIT` / `_HAS_PEAK_LEVEL` 处理 | `APEHeader.cpp` `APEInfo.cpp` | 历史 flag，全部 obsolete |
| `peak level` 字段 | `APE_FILE_INFO` | 已废弃 |
| Neon / RVV / AltiVec SIMD 实现 | `NNFilterNeon.cpp`、`NNFilterRVV.cpp`、`NNFilterAltiVec.cpp` + `NNFilter.h` 中的相关声明 | 用户明确"x86 以外的其它 simd"删除 |
| `GetNeon*` / `GetRVV*` / `GetAltiVec*` cpufeatures 调用 | `NNFilter.cpp` | 同上 |
| `WAVInputSource` | `Source/MACLib/WAVInputSource.*` | WAV 解析不属于 codec |
| `APETag` 整套（IAPETag / CAPETag / ID3v2 / ID3v1 / FLACTag） | `Source/MACLib/APETag.*`、`Source/MAC/APETag*`、`Source/MAC/FLACTag*`、`Source/MAC/ID3v2*` | 不属于 codec |
| `APL`（APE Link）相关 | `MACLib.cpp:4110` 特殊情况保留但 maclite 也可删除 | 极少用 |
| `MAC`（应用 GUI）、`MACDll`（DirectShow/Winamp/Cool Edit 插件） | `Source/MAC/*`、`Source/MACDll/*` | 不是 codec |
| `CAPEProgressHelper` | `Source/MACLib/MACProgressHelper.*` | 应用层 |
| `CREATE_WAV_HEADER_ON_DECOMPRESSION` 自动生成 WAV header | 由 `FillWaveHeader/FillRF64Header` 静态函数取代；C 接口侧由调用方负责 | 应用关注点分离 |
| `APE_GET_USES_CRC` 等版本相关宏 | `APEInfo.h` | 不再支持旧版 |
| `#ifdef APE_BACKWARDS_COMPATIBILITY` 全部 | 全文件 | 该宏不再需要，删除并解包相应分支 |
| `WAVE_FORMAT_EXTENSIBLE` 复杂判断 | `APECompress.cpp:66-68` | maclite 只接受 `WAVE_FORMAT_PCM` 和 `WAVE_FORMAT_IEEE_FLOAT` |
| `MAC.dll` 导出文件中的 `c_APECompress_*` ANSI 入口 | `MACDll.cpp` | maclite 仅保留 UTF-8/字节 I/O；C 接口由用户层提供 |
| `CEDecoder.cpp` / `CEEncoder.cpp` | `Source/MACDll/*` | 同上 |
| `MD5` 大文件支持中的非 codec 用法 | 无（非问题，但提醒 maclite 不需要 APE Tag 的 ID3 转 MD5） | — |

### 5.3 设计要点（实现注意）

1. **跨帧位流拼接**：实现 `FixupFrame` 务必使用 `SwitchBufferBytes` 做字节序 swap（little-endian 下不需要），因为 `m_nFinalWord` 是 32-bit 的位流尾部，跨边界时必须当成 word 处理。
2. **位深/INTTYPE 选择**：
   - `<= 16-bit` 用 `<int, short>`（神经网络系数是 short，节省带宽）。
   - `32-bit`（含 IEEE float 内部表示）用 `<int64, int>`。
   - 模板在 `NewPredictor.cpp` 末尾显式实例化两份。
3. **线程安全的 seek**：解码 `Seek()` 时先对每个 worker 调 `CancelFrame()`，再重置 `m_cbFrameBuffer`、`m_nCurrentBlock/Frame`；之后首帧解码可能因 cancel 跳过，需要调用方容忍"前 nBlockAlign*64 字节的静音或零"。
4. **位流错误**：解码端捕获 `throw(1)`，转 `m_bErrorDecodingCurrentFrame = true`，帧数据被清空（用静音顶上去）。maclite 不要在 24-bit 上做 interim retry；直接返回静音。
5. **多通道布局**：maclite 应在 `CPrepare` 里仅保留 8/16/32-bit PCM 与 32-bit float 的多通道实现；6/8 通道的 M/S 规则保留（这些是格式标准），但不再做 24-bit。
6. **C 接口封装**：
   - 内部仍用 C++ 类管理生命周期；C 句柄 = `void*`（或 opaque struct），构造/析构/读/写/查询分 4~6 个函数。
   - I/O 用回调 `ape_io_read_cb(buff, nBytes, user) -> int64_t`，理由：maclite 不绑定到文件。
   - 元数据查询用 `ape_decoder_get_info(decoder, APE_INFO_* 枚举, p1, p2)` 直接转发到 `IAPEInfo::GetInfo`。
7. **测试**：
   - 回归用例：用官方 13.18 编出 small/Normal/High/ExtraHigh/Insane 各一份；maclite 解码 → 字节级比对 PCM（除最后不足一个 frame 的尾块）。
   - 跨平台：保持 `ALL.h` 的平台宏（PLATFORM_WINDOWS / LINUX / APPLE / ANDROID），但**不为非 x86 提供 SIMD**；maclite 也不需要 Winamp/DirectShow 的 MFC 代码。
8. **错误码**：保留 `ERROR_SUCCESS`/`ERROR_INVALID_INPUT_FILE`/`ERROR_INVALID_CHECKSUM`/`ERROR_IO_READ/WRITE`/`ERROR_INSUFFICIENT_MEMORY` 等核心；删除 3000 系列的 DLL 错误。
9. **压缩参数**：
   - FAST（无 NN filter）= 非常快但压缩率差，maclite 仍保留作为最低档。
   - INSANE 仅在 32-bit 下有意义；`<=16-bit` 时只跑 1~2 个 NN filter 是合理的。

### 5.4 简化后的目标目录结构（参考）

```
maclite/
├── include/
│   ├── ape.h                  # 公开 C 接口（统一头）
│   └── ape_codec.h            # C++ 内部用（可选）
├── src/
│   ├── format/
│   │   ├── ape_descriptor.{h,cpp}
│   │   ├── ape_header.{h,cpp}     # 仅 AnalyzeCurrent
│   │   └── ape_seek_table.{h,cpp}
│   ├── io/
│   │   ├── io_iface.h
│   │   ├── io_file.h, io_file.cpp
│   │   └── io_memory.h, io_memory.cpp
│   ├── predict/
│   │   ├── predictor_iface.h
│   │   ├── predictor_compress.h, .cpp        # CPredictorCompress
│   │   ├── predictor_decompress.h, .cpp      # CPredictorDecompress3950toCurrent
│   │   ├── scaled_first_order_filter.h
│   │   └── roll_buffer.h
│   ├── nn/
│   │   ├── nn_filter.h, nn_filter.cpp        # 仅 Generic + SSE2/SSE41/AVX2/AVX512
│   │   ├── nn_filter_sse2.cpp
│   │   ├── nn_filter_sse41.cpp
│   │   ├── nn_filter_avx2.cpp
│   │   └── nn_filter_avx512.cpp
│   ├── entropy/
│   │   ├── bit_array.h, .cpp       # range coder 编码
│   │   └── unbit_array.h, .cpp     # range coder 解码（仅 3990+ 路径）
│   ├── prepare/
│   │   └── prepare.h, prepare.cpp  # 通道化 + M/S + CRC + special
│   ├── thread/
│   │   ├── thread.h, thread.cpp
│   │   └── semaphore.h, semaphore.cpp
│   ├── core/
│   │   ├── compress_core.h, .cpp   # CAPECompressCore → EncoderCore
│   │   ├── compress_create.h, .cpp # CAPECompressCreate → Encoder
│   │   ├── decompress_core.h, .cpp # CAPEDecompressCore → DecoderCore
│   │   └── decompress.h, .cpp      # CAPEDecompress → Decoder
│   ├── float/
│   │   └── float_transform.h, .cpp
│   ├── md5/
│   │   └── md5.h, md5.cpp
│   └── crc/
│       └── crc.h, crc.cpp
└── tests/
    └── regression.cpp
```

### 5.5 一句话总结

> maclite = `{APE_DESCRIPTOR/HEADER/SeekTable}` + `{CBitArray, CUnBitArray}` + `{CPrepare(无 24-bit, 无 interim)}` + `{CPredictorCompress/Decompress(无 3930/24bit 路径, 仅 x86 SIMD)}` + `{CAPECompress* × CAPEDecompress*(无 seek bit 表, 仅 uint32 seek table)}`，对外只暴露 `IAPEIO` 抽象 + 少量 C 函数。