# MAC SDK v13.18 (APE) 编解码器结构分析

> 版本: Monkey's Audio SDK v13.18, 接口版本 16, 文件版本号 3990+
> 目标: 为 maclite 重构提供完整的技术参考

---

## 1. 项目整体架构

```
Source/
├── MACLib/                  ← 核心编解码库 (保留)
│   ├── Old/                 ← 3.93之前旧格式兼容 (可删除)
│   ├── NNFilter*.cpp        ← SIMD优化的NN滤波器 (需保留SSE2, 其余可删)
│   └── *.cpp/h              ← 编解码核心
├── Shared/                  ← 内部共享工具 (按需保留)
├── Console/                 ← 命令行工具 (可保留作参考)
├── MAC/                     ← Windows GUI (不需保留)
└── MACDll/                  ← DLL/插件封装 (不需保留)
```

---

## 2. 类继承关系

### 2.1 公共接口层 (IAPEInfo.h / MACLib.h)

```
IAPEInfo (纯虚, APE_INFO_FIELDS枚举)
├── CAPEInfo                     文件信息查询
└── IAPEDecompress (扩展IAPEInfo)
    ├── CAPEDecompress           现代格式解码器 (≥3990)
    └── CAPEDecompressOld        旧格式解码器 (<3930, APE_BACKWARDS_COMPATIBILITY)

IAPECompress (纯虚)
└── CAPECompress                 编码器入口
```

### 2.2 内部核心层

```
CThread (抽象线程基类, Source/Shared/)
├── CAPECompressCore             编码工作线程
└── CAPEDecompressCore           解码工作线程

CUnBitArrayBase (抽象比特流基类)
├── CUnBitArray                  现代Range Coder解码器 (≥3990)
├── CUnBitArrayOld               旧Rice解码器 (<3890)
└── CUnBitArray3891To3989        过渡期Range Coder (3891~3989)

IPredictorCompress (纯虚)
└── CPredictorCompress<INTTYPE, DATATYPE>  编码预测器模板

IPredictorDecompress (纯虚)
├── CPredictorDecompress3950toCurrent<INTTYPE, DATATYPE>  现代解码预测器
│   └── CPredictorDecompressInterim  24bit补救路径
└── CPredictorDecompress3930to3950  过渡期解码预测器 (旧)
```

### 2.3 NN滤波器 (模板类)

```
CNNFilter<INTTYPE, DATATYPE>
├── NNFilterGeneric.cpp          通用C++实现
├── NNFilterSSE2.cpp             x86 SSE2
├── NNFilterSSE4.1.cpp           x86 SSE4.1
├── NNFilterAVX2.cpp             x86 AVX2
├── NNFilterAVX512.cpp           x86 AVX-512
├── NNFilterNeon.cpp             ARM NEON
├── NNFilterRVV.cpp              RISC-V Vector
└── NNFilterAltiVec.cpp          PowerPC AltiVec
```

### 2.4 辅助组件

```
IAPEIO (纯虚I/O接口)
├── CWinFileIO                   Windows文件I/O
├── CStdLibFileIO                标准库文件I/O
├── CWholeFileIO                 整文件加载到内存
├── CMemoryIO                    内存缓冲区I/O
├── CBufferIO                    缓冲包装I/O
└── CHeaderIO                    头信息缓存I/O

CInputSource (抽象输入源)
├── CWAVInputSource              WAV格式
├── CAIFFInputSource             AIFF格式
├── CW64InputSource              W64格式
├── CSNDInputSource              SND格式
└── CCAFInputSource              CAF格式

其他:
  CBitArray          Range Coder编码器
  CPrepare           PCM ↔ 内部(X,Y)格式转换
  CMD5Helper         MD5校验
  CScaledFirstOrderFilter  一阶自适应滤波器
  CRollBuffer        滚动历史缓冲区
  CRollBufferFast    快速栈分配滚动缓冲区
  CSmartPtr           简易智能指针
```

---

## 3. 文件格式结构

### 3.1 APE文件布局

```
┌─────────────────────────┐  偏移 0
│ APE_DESCRIPTOR (72字节) │  文件描述符 (ID "MAC" + 版本 + 各区域大小)
├─────────────────────────┤
│ APE_HEADER (68字节)     │  文件头 (采样率/位深/通道数/压缩级别/帧信息)
├─────────────────────────┤
│ Seek Table              │  随机访问表 (每帧一个uint32偏移)
├─────────────────────────┤
│ Header Data (可选)      │  原始WAV头数据 (用于解码后重建)
├─────────────────────────┤
│ Frame 0                 │  编码帧数据 (范围编码)
│ Frame 1                 │
│ ...                     │
│ Frame N                 │
├─────────────────────────┤
│ Terminating Data (可选) │  WAV尾数据
├─────────────────────────┤
│ APE Tag (可选)          │  元数据标签
├─────────────────────────┤
│ ID3v1 Tag (可选)        │  ID3v1标签
└─────────────────────────┘
```

### 3.2 APE_DESCRIPTOR 结构

| 字段 | 大小 | 说明 |
|------|------|------|
| cID | 4 | "MAC" + 标志字符(' '=PCM, 'F'=Float) |
| nVersionEncoder | 2 | 编码器版本号 |
| nVersionProgram | 2 | 程序版本号 |
| nDescriptorBytes | 4 | 描述符大小 |
| nHeaderBytes | 4 | 文件头大小 |
| nSeekTableBytes | 4 | Seek表大小 |
| nHeaderDataBytes | 4 | WAV头数据大小 |
| nAPEFrameDataBytes | 4 | 帧数据总大小(低32位) |
| nAPEFrameDataBytesHigh | 4 | 帧数据总大小(高32位) |
| nTerminatingDataBytes | 4 | 终止数据大小 |
| cFileMD5 | 16 | MD5校验和 |

### 3.3 APE_HEADER 结构

| 字段 | 大小 | 说明 |
|------|------|------|
| nCompressionLevel | 2 | 压缩级别 (1000/2000/3000/4000/5000) |
| nFormatFlags | 2 | 格式标志 (8bit/24bit/float/AIFF等) |
| nChannels | 2 | 通道数 |
| nBitsPerSample | 2 | 比特/样本 |
| nSampleRate | 4 | 采样率 |
| nHeaderBytes | 4 | WAV头数据偏移 |
| nTerminatingBytes | 4 | WAV尾数据偏移 |
| nTotalFrames | 4 | 总帧数 |
| nFinalFrameBlocks | 4 | 最后一帧的块数 |
| nBlocksPerFrame | 4 | 每帧块数 |
| nSampleRatebpsPerSample | 4 | (未使用) |

### 3.4 帧内数据布局

每帧数据结构:
```
┌──────────────────────────┐
│ CRC (uint32, 32 bits)    │  帧CRC校验
├──────────────────────────┤
│ Special Codes (可选)      │  静音/伪立体声标志
├──────────────────────────┤
│ Channel 0 数据           │  Range编码的残差
│ Channel 1 数据           │
│ ...                      │
└──────────────────────────┘
```

---

## 4. 编码路径 (Compression Pipeline)

```
                        ┌────────────────────────────────────┐
                        │        用户调用流程                 │
                        │                                    │
                        │ CompressFileW2()                   │
                        │   → CInputSource::CreateInputSource │
                        │   → CAPECompress::Start()          │
                        │   → 循环 AddDataFromInputSource()   │
                        │   → CAPECompress::Finish()          │
                        └──────────────┬─────────────────────┘
                                       │
                    ┌──────────────────▼──────────────────┐
                    │        CAPECompress                 │
                    │  (接口层: 缓冲管理/浮点转换)        │
                    │                                    │
                    │  ProcessBuffer():                   │
                    │    if float → CFloatTransform::Process │
                    │    → CAPECompressCreate::EncodeFrame│
                    └──────────────────┬──────────────────┘
                                       │
                    ┌──────────────────▼──────────────────┐
                    │     CAPECompressCreate              │
                    │  (多线程调度/文件写入/Seek表管理)    │
                    │                                    │
                    │  → 多线程轮询: m_spAPECompressCore[i]│
                    │  → WriteFrame(): 写入帧数据+更新seek │
                    │  → FinalizeFile(): 回写头信息/MD5    │
                    └──────────────────┬──────────────────┘
                                       │
                    ┌──────────────────▼──────────────────┐
                    │      CAPECompressCore               │
                    │  (每帧编码: 核心算法)                │
                    │                                    │
                    │  Encode():                          │
                    │    1. CPrepare::Prepare()           │
                    │       PCM → (X,Y)中侧变换           │
                    │    2. 编码CRC + Special Codes        │
                    │    3. 逐样本编码:                     │
                    │       for each sample:               │
                    │         residual = CPredictorCompress│
                    │           ::CompressValue(X, Y)      │
                    │         CBitArray::EncodeValue(res)  │
                    │    4. Finalize + AdvanceToByte       │
                    └──────────────────┬──────────────────┘
                                       │
              ┌────────────────────────┼────────────────────────┐
              │                        │                        │
    ┌─────────▼──────────┐  ┌─────────▼──────────┐  ┌─────────▼──────────┐
    │  CPredictorCompress │  │    CBitArray        │  │    CPrepare         │
    │  (编码预测器)        │  │  (Range Coder编码)  │  │  (格式转换)         │
    │                     │  │                     │  │                     │
    │  CompressValue():   │  │  EncodeValue():     │  │  Prepare():         │
    │   Stage1: 一阶预测   │  │   Range编码+Rice    │  │   8/16/24/32bit     │
    │   Stage2: 自适应偏移  │  │   溢出处理          │  │   立体声→中侧变换    │
    │   Stage3: NN滤波     │  │                     │  │   CRC计算           │
    │                     │  │                     │  │   特殊码检测         │
    └────────────────────┘  └────────────────────┘  └────────────────────┘
              │
    ┌─────────▼──────────┐
    │    CNNFilter        │
    │  (神经网络预测滤波)  │
    │                     │
    │  压缩级别→滤波器配置:│
    │  FAST:   无         │
    │  NORMAL: 16,11      │
    │  HIGH:   64,11      │
    │  XHIGH:  256,13     │
    │          32,10      │
    │  INSANE: 1280,15    │
    │          256,13     │
    │          16,11      │
    └────────────────────┘
```

### 4.1 CPrepare::Prepare() 详细流程

```
输入: 原始PCM (L,R 或单声道)
      │
      ▼
  8bit:   uint8 → int (符号扩展)
  16bit:  直接使用 (已经是int)
  24bit:  3字节 → int32 (符号扩展, 用到25bit有符号)
  32bit:  直接使用
      │
      ▼
  立体声中侧变换:
    X = L + R          (和/中, 有时编码为Y)
    Y = (R * 2) - X    (差/侧)
    等价于: Y = R - L
      │
      ▼
  输出: 内部(X,Y)格式
  CRC = CRC_update(0xFFFFFFFF, data)
  检测: 静音, 伪立体声, 单声道静音 等特殊码
```

### 4.2 编码预测器 (CPredictorCompress) 详细流程

```
CompressValue(_nA, _nB):
  输入: _nA = 当前X样本, _nB = 当前Y样本 (或0 for mono)
    │
    ▼
  Stage 1: 一阶自适应滤波
    nA = Stage1FilterA.Compress(_nA)   → nA = _nA - lastA (差分)
    nB = Stage1FilterB.Compress(_nB)   → nB = _nB - lastB
    │
    ▼
  Stage 2: 多阶自适应偏移
    predictionA = MA[0]*pred[-1] + MA[1]*pred[-2] + MA[2]*pred[-3] + MA[3]*pred[-4]
    predictionB = MB[0]*pred[-5] + ... + MB[8]*pred[-9]
    nOutput = nA - (predictionA + predictionB/2) >> 10
    │
    ▼
  自适应系数更新 (梯度下降式):
    MA[i] += sign(pred[i]) * sign(nOutput)
    │
    ▼
  Stage 3: NN滤波器链 (取决于压缩级别)
    nOutput → CNNFilter::Compress()
    │
    ▼
  输出: 残差值 → 送入 CBitArray::EncodeValue()
```

---

## 5. 解码路径 (Decompression Pipeline)

```
                        ┌────────────────────────────────────┐
                        │        用户调用流程                 │
                        │                                    │
                        │ DecompressFileW2()                 │
                        │   → CreateIAPEDecompress()         │
                        │   → 循环 GetData()                 │
                        └──────────────┬─────────────────────┘
                                       │
                    ┌──────────────────▼──────────────────┐
                    │       CAPEDecompress                │
                    │  (接口层: 缓冲管理/帧调度)           │
                    │                                    │
                    │  GetData():                         │
                    │    → ScheduleFrameDecode()          │
                    │      读取帧数据到 CircleBuffer      │
                    │    → CAPECompressCore::DecodeFrame()│
                    │    → 从CircleBuffer读取解码后的PCM   │
                    └──────────────────┬──────────────────┘
                                       │
                    ┌──────────────────▼──────────────────┐
                    │     CAPEDecompressCore              │
                    │  (每帧解码: 核心算法)                │
                    │                                    │
                    │  DecodeFrame():                     │
                    │    1. StartFrame()                  │
                    │       - 读取CRC + Special Codes      │
                    │       - Flush所有Predictor和State    │
                    │       - FlushBitArray                │
                    │    2. DecodeBlocksToFrameBuffer()   │
                    │       逐样本解码:                     │
                    │         nY = UnBitArray::DecodeValue │
                    │         nX = UnBitArray::DecodeValue │
                    │         Y = Predictor[1]::Decompress│
                    │         X = Predictor[0]::Decompress│
                    │         Prepare::Unprepare(X,Y)     │
                    │           → PCM输出                  │
                    │    3. EndFrame()                     │
                    │       - Finalize + CRC校验           │
                    └──────────────────┬──────────────────┘
                                       │
              ┌────────────────────────┼────────────────────────┐
              │                        │                        │
    ┌─────────▼──────────┐  ┌─────────▼──────────┐  ┌─────────▼──────────┐
    │  PredictorDecompress│  │    CUnBitArray      │  │    CPrepare         │
    │  (解码预测器)        │  │  (Range Coder解码)  │  │  (格式转换)         │
    │                     │  │                     │  │                     │
    │  DecompressValue(): │  │  DecodeValueRange():│  │  Unprepare():       │
    │   Stage3: NN滤波    │  │   Range解码          │  │   (X,Y)→立体声     │
    │   Stage2: 自适应偏移  │  │   溢出解码           │  │   8/16/24/32bit    │
    │   Stage1: 一阶还原   │  │   Rice编码还原       │  │   输出PCM           │
    │                     │  │                     │  │                     │
    └────────────────────┘  └────────────────────┘  └────────────────────┘
```

### 5.1 CUnBitArray::DecodeValueRange() 详细流程

```
输入: UNBIT_ARRAY_STATE (k, nKSum)
    │
    ▼
  nRangeTotal = RangeDecodeFast(RANGE_OVERFLOW_SHIFT)
    │
    ▼
  nOverflow = RangeTable->Get(nRangeTotal)    // 查表得到溢出值
  low -= range * RANGE_TOTAL_1[nOverflow]     // 更新low
  range = range * RANGE_WIDTH_1[nOverflow]    // 更新range
    │
    ▼
  if nOverflow == MODEL_ELEMENTS-1:
    nTempK = RangeDecodeFastWithUpdate(5)     // 5bit编码的k
  else:
    nTempK = max(k-1, 0)
    │
    ▼
  if nTempK <= 16:
    nValue = RangeDecodeFastWithUpdate(nTempK) // 直接解码
  else:
    nX1 = RangeDecodeFastWithUpdate(16)
    nX2 = RangeDecodeFastWithUpdate(nTempK-16)
    nValue = nX1 | (nX2 << 16)
    │
    ▼
  nValue += nOverflow << nTempK              // 加上溢出偏移
    │
    ▼
  更新 nKSum (自适应)
  更新 k (Rice参数)
    │
    ▼
  输出: 有符号残差值 → 送入 Predictor::DecompressValue()
```

### 5.2 解码预测器 (CPredictorDecompress3950toCurrent) 详细流程

```
DecompressValue(_nA, _nB):
  输入: _nA = 解码残差值, _nB = 辅助信息 (Y通道)
    │
    ▼
  Stage 3 (逆序): NN滤波器链
    nA = CNNFilter2::Decompress(nA)  (如果有)
    nA = CNNFilter1::Decompress(nA)  (如果有)
    nA = CNNFilter::Decompress(nA)
    │
    ▼
  Stage 2: 自适应偏移还原
    predictionA = MA[0]*predA[0] + MA[1]*predA[1] + MA[2]*predA[2] + MA[3]*predA[3]
    predictionB = MB[0]*predB[0] + ... + MB[4]*predB[4]
    nCurrentA = nA + (predictionA + predictionB/2) >> 10
    │
    ▼
  自适应系数更新
    MA[i] += sign(pred[i]) * sign(nA)
    MB[i] += sign(pred[i]) * sign(nA)
    │
    ▼
  Stage 1: 一阶还原
    result = Stage1FilterA.Decompress(nCurrentA)   → 恢复原始值
    lastValueA = nCurrentA
    │
    ▼
  输出: 解码后的X样本值
```

### 5.3 CPrepare::Unprepare() 详细流程

```
输入: (X, Y) 内部格式
    │
    ▼
  立体声逆变换:
    R = (X + Y) / 2
    L = X - R
    (或等价: L = (X - Y) / 2, R = L + Y)
    │
    ▼
  位深还原:
    8bit:  int → uint8 (截断)
    16bit: 直接输出
    24bit: int32 → 3字节 (截断到24bit)
    32bit: 直接输出
    │
    ▼
  输出: PCM字节流 (交错L,R,L,R...)
```

---

## 6. 关键数据结构

### 6.1 UNBIT_ARRAY_STATE (Range Coder解码状态)

```cpp
struct UNBIT_ARRAY_STATE {
    uint32 k;       // Rice参数 (自适应)
    uint32 nKSum;   // 累计和 (用于自适应调整k)
};
```

### 6.2 BIT_ARRAY_STATE (Range Coder编码状态)

```cpp
struct BIT_ARRAY_STATE {
    // 编码端对应的Rice状态
};
```

### 6.3 RANGE_CODER_STRUCT_COMPRESS (Range编码器内部状态)

```cpp
struct RANGE_CODER_STRUCT_COMPRESS {
    uint32 low;
    uint32 range;
    uint32 buffer;
    uint32 count;
    // ... 辅助变量
};
```

### 6.4 RANGE_CODER_STRUCT_DECOMPRESS (Range解码器内部状态)

```cpp
struct RANGE_CODER_STRUCT_DECOMPRESS {
    uint32 low;
    uint32 range;
    uint32 buffer;
    uint32 count;
};
```

### 6.5 APE_VERSION

```cpp
struct APE_VERSION {
    int m_nVersion;    // 文件版本号 (如 3990, 3950)
    int m_nFlags;      // 标志 (如 APE_VERSION_FLAG_INTERIM)
};
```

---

## 7. 压缩级别与帧大小

| 级别 | 值 | blocksPerFrame | NN Filter配置 |
|------|-----|---------------|---------------|
| FAST | 1000 | 73728 | 无 |
| NORMAL | 2000 | 73728 | CNNFilter(16,11) |
| HIGH | 3000 | 73728 | CNNFilter(64,11) |
| EXTRA_HIGH | 4000 | 294912 (4×) | CNNFilter(256,13) + CNNFilter(32,10) |
| INSANE | 5000 | 1179648 (16×) | CNNFilter(1280,15) + CNNFilter(256,13) + CNNFilter(16,11) |

**注**: blocksPerFrame × 通道数 × (bitsPerSample/8) = 帧字节大小

---

## 8. 版本分支与兼容性代码

### 8.1 版本号关键节点

| 版本号 | 变更说明 |
|--------|---------|
| < 3320 | 最古老的格式, 多种AntiPredictor变体 |
| 3320~3929 | 旧格式过渡期, 仍使用CAntiPredictor系列 |
| 3930~3950 | 过渡期格式, 使用CPredictorDecompress3930to3950 |
| 3950+ | 现代格式, 使用CPredictorDecompress3950toCurrent |
| 3980+ | 现代头格式 (APE_HEADER) |
| 3990+ | 当前格式, 使用CAPEDecompress (Range Coder) |
| 4110 | 少数特殊文件 |

### 8.2 可删除的旧兼容代码

**文件列表** (全部在 `Source/MACLib/Old/` 目录):

| 文件 | 说明 | 可删? |
|------|------|------|
| `APEDecompressOld.cpp/h` | 3.92前的解码器 | **是** |
| `APEDecompressCoreOld.cpp/h` | 3.92前的解码核心 | **是** |
| `UnBitArrayOld.cpp/h` | 旧Rice/Rice解码器 | **是** |
| `UnMACOld.cpp/h` | 旧帧解码逻辑 | **是** |
| `NewPredictorOld.cpp/h` | 3930~3950预测器 | **是** |
| `AntiPredictorOld.cpp/h` | 旧AntiPredictor基类 | **是** |
| `AntiPredictorFastOld.cpp` | 旧Fast AntiPredictor | **是** |
| `AntiPredictorNormalOld.cpp` | 旧Normal AntiPredictor | **是** |
| `AntiPredictorHighOld.cpp` | 旧High AntiPredictor | **是** |
| `AntiPredictorExtraHighOld.cpp` | 旧ExtraHigh AntiPredictor | **是** |

**条件编译开关**: `APE_BACKWARDS_COMPATIBILITY` (在 All.h 中定义)

### 8.3 24bit 补救路径 (Interim Mode)

**位置**: `APEDecompressCore.cpp:242-258`

```cpp
if ((m_bInterimMode == false) && (nBitsPerSample == 24))
{
    m_bInterimMode = true;
    // 重建所有predictor为CPredictorDecompressInterim
    // 使用APE_VERSION_FLAG_INTERIM标志
}
```

**原因**: 在v8.50引入32bit支持时, 编码器错误地使用了int64进行一些运算, 导致部分24bit文件编码不正确。Interim模式是解码端的补救措施, 在CRC失败时用int64重新解码。

**涉及文件**:
- `Interim.h` - CPredictorDecompressInterim定义
- `NewPredictor.cpp` - CNNFilter::DecompressGenericInterim()

**可删除?**: **是** (maclite不需要这个补救路径)

---

## 9. SIMD 优化文件

### 9.1 当前支持的平台

| 平台 | 文件 | 可保留? |
|------|------|---------|
| x86/x64 | `NNFilterSSE2.cpp` | **是** (核心) |
| x86/x64 | `NNFilterSSE4.1.cpp` | 可选 |
| x86/x64 | `NNFilterAVX2.cpp` | 可选 |
| x86/x64 | `NNFilterAVX512.cpp` | 可选 |
| ARM | `NNFilterNeon.cpp` | 按需 |
| RISC-V | `NNFilterRVV.cpp` | 按需 |
| PowerPC | `NNFilterAltiVec.cpp` | 删除 |
| 通用 | `NNFilterGeneric.cpp` | **是** (后备) |

### 9.2 NNFilter SIMD 实现模式

所有SIMD变体遵循相同的模式:
```
Compress/Decompress:
  1. 加载历史样本 (CRollBuffer)
  2. SIMD点积: dot = sum(history[i] * coeff[i])
  3. SIMD适应: coeff[i] += sign * sign(output) * delta
  4. 饱和处理
```

---

## 10. 多线程架构

### 10.1 编码端

```
CAPECompressCreate (主调度器)
├── m_spAPECompressCore[0]  ← 工作线程0
├── m_spAPECompressCore[1]  ← 工作线程1
├── ...
└── m_spAPECompressCore[N]  ← 工作线程N (最大32)
```

- **调度方式**: 循环轮询 (Round-Robin)
- **同步**: 双信号量 (semProcess, semReady)
- **帧调度**: m_nNextWorker = (m_nNextWorker + 1) % nThreads

### 10.2 解码端

```
CAPEDecompress (主调度器)
├── m_spAPEDecompressCore[0]  ← 工作线程0
├── ...
└── m_spAPEDecompressCore[N]  ← 工作线程N (最大32)
```

- **帧缓冲**: CircleBuffer (环形缓冲区) 用于帧间同步
- **调度**: 主线程调用 ScheduleFrameDecode() 填充帧数据, 工作线程解码

---

## 11. 特殊码 (Special Codes)

```cpp
#define SPECIAL_FRAME_LEFT_SILENCE    0x00000001
#define SPECIAL_FRAME_RIGHT_SILENCE   0x00000002
#define SPECIAL_FRAME_PSEUDO_STEREO   0x00000004
#define SPECIAL_FRAME_MONO_SILENCE    0x00000008
```

当帧被检测为静音或伪立体声时, 编码器跳过实际编码, 直接标记。解码器读取这些标记后生成零填充。

---

## 12. 为 maclite 重构的建议

### 12.1 核心保留文件

```
Source/MACLib/
├── APECompress.cpp/h          编码入口
├── APECompressCore.cpp/h      编码核心
├── APECompressCreate.cpp/h    文件创建
├── APEDecompress.cpp/h        解码入口
├── APEDecompressCore.cpp/h    解码核心
├── APEInfo.cpp/h              文件信息
├── APEHeader.cpp/h            头解析
├── APETag.cpp/h               标签 (可选)
├── BitArray.cpp/h             Range编码器
├── UnBitArray.cpp/h           Range解码器
├── UnBitArrayBase.cpp/h       解码基类
├── Prepare.cpp/h              格式转换
├── NewPredictor.cpp/h         预测器
├── NNFilter.cpp/h             NN滤波器 (通用)
├── NNFilterSSE2.cpp           SSE2优化 (x86)
├── NNFilterCommon.h           SIMD公共代码
├── ScaledFirstOrderFilter.h   一阶滤波器
├── FloatTransform.cpp/h       浮点转换
├── MD5.cpp/h                  校验
├── Predictor.h                预测器接口
├── WAVInputSource.cpp/h       输入源 (可简化)
├── MACProgressHelper.cpp/h    进度回调
└── MACLib.cpp                 工厂函数
```

### 12.2 需要重写/简化的核心

1. **去掉 `Old/` 整个目录** - 不需要旧格式兼容
2. **去掉 Interim 模式** - 删除 `Interim.h` 和 24bit 补救逻辑
3. **精简 NNFilter** - 只保留 Generic + SSE2 (或按目标平台选择)
4. **添加 C 兼容接口** - 参考 `Shared/MACDll.h` 的设计
5. **重写 I/O 层** - 简化 IAPEIO, 去掉不必要的实现
6. **去掉 C++ 命名空间** - 使用纯 C 前缀

### 12.3 推荐的最小模块划分

```
maclite/
├── include/
│   └── maclite.h              C API 头文件
├── src/
│   ├── core/
│   │   ├── encoder.cpp        编码器
│   │   ├── decoder.cpp        解码器
│   │   ├── header.cpp         文件头读写
│   │   └── format.cpp         PCM格式转换
│   ├── codec/
│   │   ├── rangecoder.cpp     Range Coder
│   │   ├── predictor.cpp      预测器
│   │   ├── nnfilter.cpp       NN滤波器 (可含SSE2)
│   │   └── firstorder.cpp     一阶滤波器
│   └── utils/
│       ├── md5.cpp            校验
│       ├── io.cpp             I/O抽象
│       └── cpu.cpp            CPU特性检测
└── CMakeLists.txt
```

---

## 13. 关键实现细节

### 13.1 Range Coder 编码参数

```cpp
#define MODEL_ELEMENTS 16          // Range表元素数
#define RANGE_OVERFLOW_SHIFT 16    // 溢出移位量
#define BOTTOM_VALUE 0x00800000    // Range底部阈值
#define EXTRA_BITS 8               // 额外精度位
```

### 13.2 自适应Rice参数

```cpp
// 初始值
k = 10
kSum = (1 << k) * 16 = 16384

// 自适应规则
kSum += (value + 1) / 2 - (kSum + 16) / 32
if kSum < K_SUM_MIN_BOUNDARY[k]: k--
if kSum >= K_SUM_MIN_BOUNDARY[k+1]: k++
```

### 13.3 CRC算法

```
每帧: CRC = 0xFFFFFFFF → 逐样本XOR更新 → 右移1位 → 与存储的CRC比较
整体: MD5(APE_DESCRIPTOR + APE_HEADER + SeekTable + 帧数据)
```

### 13.4 字节序

所有文件数据以 **Little-Endian** 存储, 跨平台时使用 `ConvertU32LE()` / `ConvertU16LE()` 转换。

---

*文档生成日期: 2026-07-12*
*基于: MAC SDK v13.18 源码分析*
