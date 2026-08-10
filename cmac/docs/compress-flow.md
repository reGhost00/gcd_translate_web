# Monkey's Audio (APE) 编码/解码流程文档

本工程为 Monkey's Audio SDK(版本 13.18),核心压缩/解压算法库全部位于
`Source/MACLib/`、`Source/Shared/`。示例程序在 `Compress/Sample 1`、`Compress/Sample 2`,
以及 `Decompress/Sample *`。

下面先给出整体编/解码流程的简要概述,再重点分析 **编码** 流程,最后回答关于
`CompressFileW2` 调用栈、`CMACProgressHelper`、`IAPECompress`、`CInputSource` 之间关系,
以及 `AddDataFromInputSource` 作用的问题。

---

## 1. 整体流程简述

### 1.1 解码(Decompress)流程

入口:`DecompressFileW2`(`Source/MACLib/MACLib.cpp:688`) → `DecompressCore`(同文件 :707)。

主要步骤:

1.  `CreateIAPEDecompress(pInputFilename, ...)` 打开 APE 文件,读取 `APE_DESCRIPTOR`
    与 `APE_HEADER`(`Source/MACLib/APEInfo.cpp` / `APEHeader.cpp`)。
2.  `spAPEDecompress->GetInfo(...)` 获取 `WAVEFORMATEX`、WAV 头字节数、总块数等元信息。
3.  主循环 `spAPEDecompress->GetData(...)`:
    - `CAPEDecompress::GetData`(`Source/MACLib/APEDecompress.cpp`)读取 seek table,
      派发到一组工作线程 `m_spAPEDecompressCore[]`。
    - `CAPEDecompressCore::Decode` 通过 `CUnBitArray`/`UnBitArrayBase` 反比特流,
      由 `CPredictorDecompress*`(`NewPredictor.h`) → `CNNFilter::Decompress` 进行反预测
      (恢复原始 PCM),再经 `CPrepare::Unprepare` 把 32-bit 整数转换回 16/24-bit PCM。
4.  写出 WAV(或调用 `ConvertFileW2` 时再用 `IAPECompress` 重新编码)。

### 1.2 编码(Compress)流程 —— **本文重点**

见下文。

---

## 2. 编码流程详解

### 2.1 三种使用方式

`Compress/Sample 1`(静态链接 `maclib.lib`)和 `Compress/Sample 2`(动态链接 `MACDll.dll`)
都演示了同一个高层 API:

```
IAPECompress * p = CreateIAPECompress();
p->Start(outputPath, &wfe, bFloat, nMaxBytes, level, ...);
// 三种喂数据方式之一:
//   1) p->AddData(pBuf, nBytes);
//   2) p->LockBuffer()/UnlockBuffer();
//   3) p->AddDataFromInputSource(pInputSource, ...);   // CompressFileW2 用这一种
p->Finish(terminatingData, terminatingBytes, wavTerminatingBytes);
```

### 2.2 分层结构

```
高层 API   ── IAPECompress  (Source/MACLib/APECompress.h 抽象基类)
              │
              ▼
缓冲/任务层 ── CAPECompress (Source/MACLib/APECompress.cpp)
              │   - 持有 m_spBuffer、m_nBufferHead/Tail 环形缓冲
              │   - Lock/Unlock/AddData/AddDataFromInputSource 都最终调用
              │     m_spAPECompressCreate->EncodeFrame(...)
              │
              ▼
帧调度层   ── CAPECompressCreate (Source/MACLib/APECompressCreate.cpp)
              │   - Start(): 创建 nThreads 个 CAPECompressCore 工作线程,
              │              写出 APE_DESCRIPTOR / APE_HEADER / 空 seek table
              │   - EncodeFrame(): 轮询 m_nNextWorker,把上一帧结果 WriteFrame
              │                    出去,再把本帧数据 memcpy 进 worker 并触发其
              │                    信号量 m_semProcess.Post()
              │   - Finish(): 等待所有 worker,写出 final word + FinalizeFile
              │              (回填 descriptor/header/seek table,计算 MD5)
              │
              ▼
核心算法层 ── CAPECompressCore (继承 CThread,Source/MACLib/APECompressCore.cpp)
              │   - Run() 线程主循环: 等待 m_semProcess → Encode() → Post m_semReady
              │   - Encode():
              │       ① CPrepare::Prepare(): 任意位深 → 32-bit,LR → XY,
              │                              计算 CRC,标记静音/伪立体声等
              │       ② m_aryPredictors[i]->Flush() (每个通道一个
              │          CPredictorCompress<int,int64>/<int,short>)
              │       ③ 逐样本调用 predictor->CompressValue() 得到残差,
              │          再用 m_spBitArray->EncodeValue() 写入比特流
              │       ④ m_spBitArray->Finalize() / AdvanceToByteBoundary()
              │
              ├─▶ CPredictorCompress (Source/MACLib/NewPredictor.h)
              │     - 3 个 CNNFilter + 2 个 ScaledFirstOrderFilter,
              │       自适应选择最佳预测输出
              │
              ├─▶ CNNFilter (Source/MACLib/NNFilter.h)
              │     - 神经网络预测器,有 SSE2 / SSE4.1 / AVX2 / AVX512 /
              │       NEON / AltiVec / RVV 等多套实现
              │
              └─▶ CBitArray (Source/MACLib/BitArray.cpp)
                    - 维护位流,供 EncodeValue / FlushState / Finalize 调用
```

### 2.3 一帧数据的压缩路径

```
CAPECompress::ProcessBuffer()
  └─ 取一帧(m_nBlocksPerFrame 块 = 73728 × (1 / 4 / 16),与压缩级别相关,
           见 APECompressCreate.cpp:77-81)
  └─ if (m_bFloat) CFloatTransform::Process(...)
  └─ m_spAPECompressCreate->EncodeFrame(buf, nFrameBytes)
        └─ 选 worker → pWorker->WaitUntilReady()
                    → WriteFrame(pWorker->GetFrameBuffer(), ...)
                    → pWorker->EncodeFrame(pInputData, nInputBytes)
                          (memcpy + Post 信号量)
        └─ 异步由 worker 线程执行 CAPECompressCore::Encode():
              Prepare → Predictor::Flush → 逐样本 Predictor::CompressValue
              → BitArray::EncodeValue → BitArray::Finalize
```

### 2.4 文件布局(由 `CAPECompressCreate::InitializeFile` / `FinalizeFile` 写出)

```
[ APE_DESCRIPTOR (52 字节) ]
[ APE_HEADER (32 字节)       ]
[ SeekTable (nMaxFrames * 4)  ]   ← 初始全 0,每写一帧时回填偏移
[ HeaderData (WAV 头)        ]   ← 或标记 CREATE_WAV_HEADER_ON_DECOMPRESSION
[ Frame 0 | Frame 1 | ...     ]
[ Final 4 字节 + Tail (TerminatingData / Tag) ]
[ FinalizeFile 再 Seek 回头部,补全 descriptor/header/seek table/MD5 ]
```

---

## 3. `CompressFileW2` 调用栈与内部组件

入口:`int __stdcall CompressFileW2(const str_utfn * pInputFilename, ...)`
位于 `Source/MACLib/MACLib.cpp:438`。

### 3.1 调用栈与流程

```
CompressFileW2                                            [MACLib.cpp:438]
 ├─ 1. CInputSource::CreateInputSource(pInputFilename,…) [WAVInputSource.cpp:15]
 │      └─ 读 64 字节头,匹配 WAV/AIFF/W64/SND/CAF
 │         返回 CWAVInputSource * 等具体子类之一
 │         顺便填好 WAVEFORMATEX、nAudioBlocks、nHeaderBytes、nTerminatingBytes、nFlags
 ├─ 2. CreateIAPECompress() → new CAPECompress
 ├─ 3. spAPECompress->SetNumberOfThreads(nThreads)         [APECompress.cpp:31]
 ├─ 4. spInputSource->GetHeaderData(spBuffer)              [WAVInputSource.cpp:642]
 │      └─ 取出 WAV 头部字节,用于写到 APE 的 HeaderData 段
 ├─ 5. spAPECompress->Start(...)                           [APECompress.cpp:37]
 │      └─ m_spioOutput = CreateIAPEIO();  m_spioOutput->Create(pOutputFilename)
 │      └─ m_spAPECompressCreate->Start(...)
 │              ├─ 创建 nThreads 个 CAPECompressCore 并 Start()
 │              └─ InitializeFile(): 写出 descriptor+header+空 seek table
 ├─ 6. spMACProgressHelper = new CMACProgressHelper(nAudioBytes, pProgressCallback)
 │                                                       [MACProgressHelper.cpp:8]
 ├─ 7. **主循环**:
 │      while (nBytesLeft > 0 || bUnknownLengthFile) {
 │          int64 nBytesAdded = 0;
 │          nRetVal = spAPECompress->AddDataFromInputSource(
 │                          spInputSource.GetPtr(), nBytesLeft, &nBytesAdded);
 │                                                       [APECompress.cpp:220]
 │              ├─ LockBuffer(): 拿到 m_spBuffer 中空闲区指针
 │              ├─ pInputSource->GetData(pBuffer, nBlocks, &nBlocksAdded)
 │              │       └─ CWAVInputSource::GetData [WAVInputSource.cpp:621]
 │              │            m_spIO->Read(pBuffer, nBytes, &nBytesRead)
 │              ├─ UnlockBuffer(nBytesRead, true)
 │              │       └─ CAPECompress::ProcessBuffer()
 │              │              └─ 取满一帧就 m_spAPECompressCreate->EncodeFrame(...)
 │              │                     → CAPECompressCore (异步线程)
 │              │                          → Prepare / Predictor / BitArray
 │          nBytesLeft -= nBytesAdded;
 │          spMACProgressHelper->UpdateProgress(nAudioBytes - nBytesLeft);
 │          if (spMACProgressHelper->ProcessKillFlag() != ERROR_SUCCESS)
 │              throw ERROR_USER_STOPPED_PROCESSING;
 │      }
 ├─ 8. spInputSource->GetTerminatingData(spBuffer)        [WAVInputSource.cpp:667]
 ├─ 9. spAPECompress->Finish(spBuffer, nTerminatingBytes, nTerminatingBytes)
 │                                                       [APECompress.cpp:162]
 │      ├─ ProcessBuffer(true)  // 把残留数据压完
 │      └─ m_spAPECompressCreate->Finish(...)
 │              ├─ 等所有 worker 退出并写出剩余帧
 │              ├─ 写 final word + FinalizeFile()
 │              │      └─ Seek 回文件头,补全 descriptor/header/seek table/MD5
 └─ 析构: spAPECompress / spInputSource / spioOutput 全部按 CSmartPtr 自动释放
```

### 3.2 `CMACProgressHelper` / `IAPECompress` / `CInputSource` 之间的关系

三者**职责正交**,由 `CompressFileW2` 在上层协调:

| 组件 | 角色 | 关键文件 |
|---|---|---|
| **CInputSource** | 抽象"输入源",封装任意格式(WAV/AIFF/W64/SND/CAF)的 PCM 数据读取;统一接口 `GetData / GetHeaderData / GetTerminatingData / GetUnknownLengthFile / GetFloat`。基类 + 5 个具体子类都在 `WAVInputSource.h/.cpp`。 | `Source/MACLib/WAVInputSource.{h,cpp}` |
| **IAPECompress / CAPECompress** | 抽象"压缩器",对外提供 `Start / AddData / AddDataFromInputSource / Finish`;内部维护一块 PCM 输入缓冲 + 一个 `CAPECompressCreate`。**完全不知道输入源是什么格式**,只通过 `CInputSource*` 抽象接口拿数据。 | `Source/MACLib/APECompress.{h,cpp}`、`MACLib.h` |
| **CMACProgressHelper** | 纯粹的进度/取消辅助类,只和调用者提供的 `CAPEProgressCallbackInfo`(回调函数或 `IAPEProgressCallback*`)打交道。它**不**属于编码器,**不**属于输入源,只是被 `CompressFileW2` 拿来在每轮循环里调用 `UpdateProgress` 和 `ProcessKillFlag`。 | `Source/MACLib/MACProgressHelper.{h,cpp}` |

**协作关系**(用一句话概括):

> `CompressFileW2` 是 **协调者** —— 它先创建 `CInputSource`(拿到原始 PCM 数据通道),
> 再创建 `IAPECompress`(拿到 APE 输出通道),然后在循环里把
> `CInputSource::GetData` 喂给 `IAPECompress::AddDataFromInputSource`,
> 并在循环外层用 `CMACProgressHelper` 汇报进度 / 检查用户取消。

它们之间没有继承、没有组合,纯粹是平级的"三个工具类"被一个 driver 函数拼装起来。
这也是为什么 `CompressFileW2` 把这三者都声明为 `CSmartPtr<...>` 局部变量
(`MACLib.cpp:443-445`)。

### 3.3 `spAPECompress->AddDataFromInputSource` 这一行的作用

**是的,这一行就是用来读原始数据的**。但要注意它有两层含义:

1. **字面上**:它从 `pInputSource`(本例是 `CWAVInputSource`)把一"批"原始 PCM 字节
   拷贝到编码器内部的 `m_spBuffer` 里。

   实现见 `APECompress.cpp:220`:
   ```cpp
   int64 CAPECompress::AddDataFromInputSource(CInputSource * pInputSource,
                                              int64 nMaxBytes, int64 * pBytesAdded)
   {
       unsigned char * pBuffer = LockBuffer(&nBytesAvailable); // 拿到内部缓冲空闲区
       int nBlocksToAdd = ... ;                                 // 按块对齐
       pInputSource->GetData(pBuffer, nBlocksToAdd, &nBlocksAdded); // ← 读原始数据
       UnlockBuffer(nBytesRead, true);                          // 触发 ProcessBuffer → 编码
   }
   ```

2. **触发链**:拷贝完调用 `UnlockBuffer(..., true)` → `CAPECompress::ProcessBuffer()` →
   一旦攒够一帧(`m_nBlocksPerFrame * nBlockAlign` 字节)就调用
   `CAPECompressCreate::EncodeFrame(...)`,把这一帧丢给 `CAPECompressCore` 工作线程
   进行真正的预测+比特流编码。**真正"重"的计算都在这一步发生,且是异步的。**

所以答用户问题:

> Q2:`spAPECompress->AddDataFromInputSource` 这行用于读原始数据吗?

是的,但**精确地说**它做的是"从 `CInputSource` 取一段原始 PCM → 推进压缩器内部缓冲 →
(若满一帧)异步触发编码"。它本身只负责"喂数据 + 触发处理",真正的解码预测等重活在
`CAPECompressCore::Encode` 中由工作线程完成。

---

## 4. 参考代码位置速查

| 关注点 | 文件:行 |
|---|---|
| 编码高层入口 | `Source/MACLib/MACLib.cpp:438` |
| 编码接口定义 | `Source/MACLib/MACLib.h:411` |
| 编码实现(缓冲/调度) | `Source/MACLib/APECompress.cpp:14` |
| 帧调度 + 多线程 worker | `Source/MACLib/APECompressCreate.cpp:35` |
| 核心编码循环 | `Source/MACLib/APECompressCore.cpp:77` |
| 输入源工厂 | `Source/MACLib/WAVInputSource.cpp:15` |
| WAV 输入读取 | `Source/MACLib/WAVInputSource.cpp:621` |
| 进度辅助 | `Source/MACLib/MACProgressHelper.cpp:8` |
| 解码高层入口 | `Source/MACLib/MACLib.cpp:688` / `DecompressCore :707` |
| 解码实现 | `Source/MACLib/APEDecompress.cpp` |
| 解码核心 | `Source/MACLib/APEDecompressCore.cpp` |
| 准备阶段(位深转换/XY/CRC) | `Source/MACLib/Prepare.{h,cpp}` |
| 预测器 | `Source/MACLib/NewPredictor.{h,cpp}` |
| NN 滤波器(多平台 SIMD) | `Source/MACLib/NNFilter.{h,cpp}` |
| 比特流写入 | `Source/MACLib/BitArray.{h,cpp}` |



我给播放器 @cmac\tools\player.c 添加了 ape 解码后端，其中 process 模式的在播放时会出现卡顿或抖动，这种现象在 seek 之后变得更严重，感觉是解码出来的数据有空隙或重叠。其它模式的后端是正常的但是那些都是先解码整个文件，使用时有明显卡顿。请修复 @cmac\tools\comm\miniaudio.ape.process.c 中的卡顿问题，然后写一个文档描述错误原因以及和其它后端例如 opus 的对比：现在 ape 解码后端 fu_custom_decoder_ape_t 明显比其它后端更复杂，多了很多成员。如何精简这些成员？是不是现在库的设计还有不足的地方？