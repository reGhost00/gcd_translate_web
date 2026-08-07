# APE 编解码器结构分析

本文只分析当前仓库里和编解码器直接相关的部分，重点是 `Source\MACLib` 与 `Source\Shared`，并补充 `Source\MACDll` 里现有的“C 风格”包装层。目标是回答三个问题：

1. 现在的编解码器是怎么分层的。
2. 编码/解码各自的主路径是什么。
3. 哪些兼容层、补救路径、SIMD 分支和 API 形态会直接影响你后续重写 `maclite`。

## 1. 目录与模块总览

| 位置 | 作用 |
| --- | --- |
| `Source\MACLib\MACLib.h/.cpp` | 公开接口、工厂函数、整文件压缩/解压/转换/校验入口 |
| `Source\MACLib\APEInfo.*` | 打开文件、缓存元数据、统一查询 `GetInfo(...)` |
| `Source\MACLib\APEHeader.*` | 解析 APE 容器头，区分新旧文件格式 |
| `Source\MACLib\APECompress*` | 编码主路径：缓冲、分帧、线程调度、写文件、回填头部 |
| `Source\MACLib\APEDecompress*` | 解码主路径：分帧读取、线程调度、校验、输出重建 |
| `Source\MACLib\Prepare.*` | PCM 预处理/反预处理：声道重排、mid/side、CRC、静音帧判定 |
| `Source\MACLib\BitArray.*` | 新格式编码端范围编码器 |
| `Source\MACLib\UnBitArray*` | 各代文件格式的解码端熵解码器 |
| `Source\MACLib\NewPredictor.*` | 3.95+ 的预测器/反预测器 |
| `Source\MACLib\NNFilter*` | 高压缩等级的自适应 NN filter，带多架构 SIMD 分支 |
| `Source\MACLib\FloatTransform.*` | 32-bit float 的位模式变换 |
| `Source\MACLib\WAVInputSource.*` | WAV / AIFF / W64 / SND / CAF 输入适配层 |
| `Source\MACLib\Old\*` | 旧格式兼容解码分支（< 3.99，尤其 < 3.93） |
| `Source\MACDll\MACDll.cpp` + `Shared\MACDll.h` | 现有 DLL 句柄 API；表面是 C，内部仍然转发到 C++ 对象 |

## 2. 公开接口与对象关系

### 2.1 继承关系

```text
IAPEInfo
├─ IAPEDecompress
│  ├─ CAPEDecompress
│  └─ CAPEDecompressOld
└─ CAPEInfo

IAPECompress
└─ CAPECompress

IAPEIO
├─ CWinFileIO
├─ CStdLibFileIO
├─ CWholeFileIO
├─ CMemoryIO
├─ CBufferIO
└─ CHeaderIO

CThread
├─ CAPECompressCore
└─ CAPEDecompressCore

CInputSource
├─ CWAVInputSource
├─ CAIFFInputSource
├─ CW64InputSource
├─ CSNDInputSource
└─ CCAFInputSource

IPredictorCompress
└─ CPredictorCompress<INTTYPE, DATATYPE>

IPredictorDecompress
├─ CPredictorDecompress3950toCurrent<INTTYPE, DATATYPE>
├─ CPredictorDecompressInterim
└─ CPredictorDecompress3930to3950

CUnBitArrayBase
├─ CUnBitArray
├─ CUnBitArray3891To3989
└─ CUnBitArrayOld

CAntiPredictor
├─ CAntiPredictorFast*
├─ CAntiPredictorNormal*
├─ CAntiPredictorHigh*
└─ CAntiPredictorExtraHigh*
```

### 2.2 更重要的是组合关系

这个工程里真正决定结构的不是继承，而是组合：

| 拥有者 | 持有/调用的关键对象 | 职责 |
| --- | --- | --- |
| `CAPECompress` | `CAPECompressCreate` + 用户输入缓冲 | 对外的编码器门面，负责“吃 PCM、凑满一帧、交给底层” |
| `CAPECompressCreate` | 多个 `CAPECompressCore` + seek table + MD5 | 管文件头、线程池、按序写帧、最后回填 header |
| `CAPECompressCore` | `CPrepare` + `CPredictorCompress[]` + `CBitArray` | 真正把一帧 PCM 编成一帧 APE bitstream |
| `CAPEDecompress` | 多个 `CAPEDecompressCore` + `CCircleBuffer` | 对外的解码器门面，负责异步解帧、拼回顺序输出 |
| `CAPEDecompressCore` | `CUnBitArrayBase` + `IPredictorDecompress[]` + `CPrepare` | 真正把一帧 bitstream 还原成 PCM |
| `CAPEInfo` | `CAPEHeader` + `IAPETag` + `IAPEIO` | 统一管理容器元数据、seek table、原始 header/footer |
| `CInputSource` 子类 | `IAPEIO` | 把外部容器（WAV/AIFF/...）规范化成内部 PCM 流 |

## 3. 文件格式层：容器、帧、兼容性边界

### 3.1 当前写出的格式只有一代

`Source\Shared\All.h` 里 `APE_FILE_VERSION_NUMBER` 固定为 `3990`，也就是当前编码器只会写 APE 3.99 风格的新容器与新帧格式。

这点非常关键：**旧格式代码几乎全部都是“只读兼容层”，不是现行编码路径的一部分。**

### 3.2 新容器布局

`Source\MACLib\MACLib.h` 里把新格式描述为：

1. junk / 前置垃圾数据（主要是历史上的 ID3v2）
2. `APE_DESCRIPTOR`
3. `APE_HEADER`
4. seek table
5. 原始 header data
6. APE frame data
7. terminating data
8. tag

`CAPEHeader::FindDescriptor()` 会先跳过可能存在的 ID3v2，再扫描 `MAC ` / `MACF` 描述符。

### 3.3 新旧容器分界

`CAPEHeader::Analyze(...)` 的分发规则很简单：

- `>= 3980`：走 `AnalyzeCurrent(...)`
- `< 3980`：走 `AnalyzeOld(...)`

旧容器头 `APE_HEADER_OLD` 还依赖：

- `APE_FORMAT_FLAG_8_BIT`
- `APE_FORMAT_FLAG_24_BIT`
- `APE_FORMAT_FLAG_HAS_PEAK_LEVEL`
- `APE_FORMAT_FLAG_HAS_SEEK_ELEMENTS`

也就是说，如果你的新 `maclite` 只保留 3.99 之后的编解码器，`AnalyzeOld(...)` 连同这套旧头语义都可以整体移除。

### 3.4 帧边界并不是简单的“独立 byte blob”

现代编码路径里，每帧输出最终都会经过 `CAPECompressCreate::WriteFrame(...)` 的“对齐修补”：

- `CBitArray` 内部按 32-bit word 写范围编码流。
- 一帧结束时可能留下 `1~3` 个“尾巴字节”。
- `WriteFrame(...)` 用 `m_nFinalWord / m_nFinalBytes` 把上一帧剩余字节拼到下一次写出里。
- seek table 记录的是修补后逻辑帧起点。
- 解码端 `ScheduleFrameDecode(...)` 必须回退到 4-byte 边界，并通过 `nSeekRemainder` 告诉 `CUnBitArrayBase` 从哪个 bit/byte 偏移开始读。

这说明现有 3.99 bitstream 兼容实现虽然已经摆脱了更老的字节流/bit 流混合格式，但**帧仍然不是天然自包含的裸 byte slice**。如果新实现要保持现有文件兼容，这段对齐/补尾语义必须保留。

## 4. 打开文件与版本分发

### 4.1 入口

主要入口在 `Source\MACLib\MACLib.cpp`：

- `CreateIAPEInfo(...)`
- `CreateIAPEDecompress(...)`
- `CreateIAPEDecompressEx(...)`
- `CreateIAPECompress(...)`
- `CompressFileW2(...)`
- `DecompressCore(...)`
- `VerifyFileW2(...)`

### 4.2 `CreateIAPEDecompress(...)` 做了三件事

1. 按扩展名区分 `.apl` 与 `.ape/.mac`。
2. `.apl` 时先用 `CAPELink` 解析真实镜像文件 + block range。
3. 构造 `CAPEInfo`，再交给 `CreateIAPEDecompressCore(...)` 做版本分发。

### 4.3 版本分发表

`CreateIAPEDecompressCore(...)`、`CreateUnBitArray(...)` 和 `CAPEDecompressCore::InitializeDecompressor()` 组合起来后，真实的读取矩阵如下：

| 文件版本 | 顶层解码器 | 熵解码器 | 预测器 | 备注 |
| --- | --- | --- | --- | --- |
| `3990..当前` | `CAPEDecompress` | `CUnBitArray` | `CPredictorDecompress3950toCurrent` | 主线 |
| `4110` | `CAPEDecompress` | `CUnBitArray` | `CPredictorDecompress3950toCurrent` | 针对少量野生文件的特判 |
| `3950..3989` | `CAPEDecompress` | `CUnBitArray3891To3989` | `CPredictorDecompress3950toCurrent` | 旧范围编码流 |
| `3930..3949` | `CAPEDecompress` | `CUnBitArray3891To3989` | `CPredictorDecompress3930to3950` | 过渡期 |
| `< 3930` | `CAPEDecompressOld` | `CUnBitArrayOld` | `CAntiPredictor*` / `CUnMACOld` | 最老兼容层 |

这个表基本就是你后续裁剪兼容层的地图。

## 5. `CAPEInfo` / `CAPEHeader`：元数据与 seek 能力

### 5.1 `CAPEInfo`

`CAPEInfo` 是所有解码对象共享的“文件信息中心”：

- 打开 `IAPEIO`
- 必要时包装成 `CWholeFileIO`
- 调 `CAPEHeader` 解析容器
- 创建 `CAPETag`
- 对外提供统一的 `GetInfo(...)`

`APE_FILE_INFO` 里缓存了：

- 版本、压缩等级、flags
- `nBlocksPerFrame` / `nFinalFrameBlocks` / `nTotalFrames`
- 声道数、采样率、位深、block align
- seek byte table
- 原始 header data
- `APE_DESCRIPTOR`

### 5.2 `GetInfo(...)` 的历史包袱

名字叫 `APE_INFO_WAV_*`，但这里保存的不一定真的是 WAV：

- AIFF / W64 / SND / CAF 的原始 header/footer 也走同一套字段
- `APE_FORMAT_FLAG_AIFF/W64/SND/CAF` 用来描述原始外部容器

所以更准确的理解是：

- `APE_INFO_WAV_HEADER_DATA` = “原始容器的前置字节”
- `APE_INFO_WAV_TERMINATING_DATA` = “原始容器的尾部字节”

`WAV` 这个命名只是历史遗留。

### 5.3 另一个值得注意的点：`WAVEFORMATEX` 不足以表达完整语义

`CAPEInfo::GetInfo(APE_INFO_WAVEFORMATEX, ...)` 总是调用 `FillWaveFormatEx(..., WAVE_FORMAT_PCM, ...)`，并不会把：

- float
- big-endian
- signed 8-bit
- 原始容器类型

这些信息塞进 `WAVEFORMATEX`。

这些语义实际是靠 `APE_INFO_FORMAT_FLAGS` 额外携带的。也就是说，**现有 API 里“格式结构体”和“格式标志”是分裂的**；调用者不能只看 `WAVEFORMATEX`。

这对重新设计 C API 很重要。

## 6. 解码主路径

### 6.1 外层控制流：`CAPEDecompress`

`CAPEDecompress` 的职责不是解码算法本身，而是：

1. 接住 `IAPEInfo`
2. 管理 worker 数量
3. 维护当前位置 / range block
4. 维护一个 `CCircleBuffer`
5. 调度每个 worker 按帧解码
6. 在 `GetData(...)` 最后做必要的后处理

`InitializeDecompressor()` 会创建 `m_nThreads` 个 `CAPEDecompressCore`，每个 worker 都是单独的 `CThread`。

### 6.2 `GetData(...)` 的实际流程

1. 保证 worker 已启动。
2. 根据 range/APL 限定本次最多能取多少 blocks。
3. 如果环形缓冲里没有可取数据：
   1. 等当前 worker 完成上一帧。
   2. 把该帧 PCM 填进 `CCircleBuffer`。
   3. 立刻给这个 worker 分派下一帧。
4. 从环形缓冲中拷贝给调用者。
5. 更新 `m_nCurrentBlock`。
6. 对输出缓冲做可选后处理。

### 6.3 帧调度：`ScheduleFrameDecode(...)`

每次调度时会：

- 用 seek table 算出逻辑帧起点
- 计算 `nSeekRemainder`
- 从 `seekByte - nSeekRemainder` 开始把整段帧数据读进 worker 的 `CMemoryIO`
- 再让 worker 从 `nSeekRemainder * 8` bit 位置开始真正解码

这就是现代文件仍然依赖“4-byte 对齐修补”的证据。

### 6.4 单帧解码：`CAPEDecompressCore`

每个 worker 的完整帧流程是：

1. `StartFrame()`
   - 读 CRC
   - 如果高位被置位，再读 `special codes`
   - flush predictor 与 bit-array state
2. `DecodeBlocksToFrameBuffer(...)`
   - `CUnBitArray*` 解出每个通道的残差
   - `IPredictorDecompress` 做反预测
   - `CPrepare::Unprepare(...)` 把内部 `X/Y` 或多通道排列恢复成 PCM block
   - 同时更新 CRC
3. `EndFrame()`
   - finalize 范围解码器
   - 比较 CRC

### 6.5 特殊帧

`Prepare` / `StartFrame` / `DecodeBlocksToFrameBuffer` 共同支持三类特殊帧：

- `SPECIAL_FRAME_MONO_SILENCE`
- `SPECIAL_FRAME_LEFT_SILENCE` / `RIGHT_SILENCE`
- `SPECIAL_FRAME_PSEUDO_STEREO`

这些 flag 的作用是让静音/伪立体声帧跳过不必要的残差流。

### 6.6 解码后的后处理

`CAPEDecompress::GetData(...)` 最后还会根据 `APE_INFO_FORMAT_FLAGS` 和调用者传入的 `APE_GET_DATA_PROCESSING` 做三种后处理：

1. `APE_FORMAT_FLAG_FLOATING_POINT`：再执行一次 `CFloatTransform::Process(...)`
2. `APE_FORMAT_FLAG_SIGNED_8_BIT`：把内部无符号 8-bit 还原成有符号 8-bit
3. `APE_FORMAT_FLAG_BIG_ENDIAN`：按样本宽度做字节交换

因此当前实现内部保存/校验的是**规范化后的 PCM**，不是原始外部容器的字节排布。

## 7. 编码主路径

### 7.1 外层控制流：`CAPECompress`

`CAPECompress` 是编码门面，主要负责：

- `Start(...)`：创建输出 `IAPEIO`
- 持有一个“凑一整帧”的 staging buffer
- `AddData(...)` / `LockBuffer(...)` / `UnlockBuffer(...)`
- `ProcessBuffer(...)`：每满一帧就交给底层
- `Finish(...)`

### 7.2 `CAPECompressCreate`

这是实际的“文件创建器”，负责：

- 校验输入格式
- 确定 `m_nBlocksPerFrame`
- 创建多个 `CAPECompressCore` worker
- 预写 `APE_DESCRIPTOR` + `APE_HEADER` + 空 seek table
- 顺序写每一帧
- 维护 seek table
- 维护 MD5
- 最后回填 frame count / final frame / frame data bytes / terminating bytes / MD5

`m_nBlocksPerFrame` 的策略是：

- `FAST/NORMAL/HIGH`：`73728`
- `EXTRA_HIGH`：`73728 * 4`
- `INSANE`：`73728 * 16`

### 7.3 单帧编码：`CAPECompressCore`

每个 worker 的单帧编码流程是：

1. `Prepare(...)`
   - `CPrepare::Prepare(...)`
   - 计算 CRC
   - 识别特殊帧
   - 把 PCM 变成内部的 `X/Y` 或多通道数组
2. flush predictor / bit-array state
3. 写入 CRC 和 special codes
4. 对每个样本调用 `CPredictorCompress::CompressValue(...)`
5. 交给 `CBitArray::EncodeValue(...)` 写进范围编码流
6. `Finalize()` 结束该帧 bitstream

### 7.4 `WriteFrame(...)` 与跨帧补尾

`CAPECompressCreate::WriteFrame(...)` 的顺序是：

1. 用当前位置写 seek table 条目
2. 调 `FixupFrame(...)` 把上一帧的残留字节拼到本次输出头部
3. 把完整 32-bit words 喂给 MD5
4. 写入文件
5. 保存新的 `m_nFinalWord / m_nFinalBytes`

最后 `Finish(...)` 会把剩余 `m_nFinalWord` 再写一个完整 32-bit word。

所以现代 APE 编码不是“每帧直接落盘”；中间还有一层 word 对齐与尾巴传递。

## 8. `CPrepare`：编解码两边共同的“样本语义层”

`CPrepare` 是整个 codec 最值得单独抽出来看的层，因为它是“字节流”和“预测器”之间的边界。

### 8.1 编码时做什么

`Prepare(...)` 会：

1. 计算 CRC
2. 把输入字节解析成整型样本
3. 对 2 声道/4 声道/6+ 声道做固定的声道重排与 mid/side
4. 检测静音/伪立体声 special codes

### 8.2 2 声道内部表示

对双声道，内部不是直接编码 `L/R`，而是：

- `Y = L - R`
- `X = R + Y / 2`

解码时再在 `Unprepare(...)` 里恢复：

- `R = X - Y / 2`
- `L = R + Y`

### 8.3 多声道规则

多声道并不是“所有通道都 mid/side”：

- 4 声道：前左右一对、后左右一对
- 6+ 声道：前左右一对、环绕左右一对、可选后左右一对
- center / LFE 通道通常直通，不做 mid/side
- 额外剩余通道直接按通道平铺

这意味着当前格式隐含了**固定的声道分组假设**，并不是完全通用的声道矩阵编码。

### 8.4 8-bit、big-endian、float 的处理方式

外部 `CInputSource` 会先做规范化：

- signed 8-bit -> unsigned 8-bit
- big-endian -> 本机字节序

然后 `Prepare(...)` 才看到数据。

float 则不在 `Prepare(...)` 里处理，而是在：

- 编码前：`CAPECompress::ProcessBuffer(...)` 先调用 `CFloatTransform::Process(...)`
- 解码后：`CAPEDecompress::GetData(...)` 再调用同一个变换恢复

## 9. 预测器与 NNFilter

### 9.1 `CPredictorCompress` / `CPredictorDecompress3950toCurrent`

主线预测器大体是三段式：

1. **一级**：`CScaledFirstOrderFilter`
2. **二级**：小规模自适应线性预测（`m_aryM*` + `CRollBufferFast`）
3. **三级**：可选 `CNNFilter`

压缩等级越高，`CNNFilter` 链越长：

| 压缩等级 | NNFilter 组合 |
| --- | --- |
| FAST | 无 |
| NORMAL | `16/11` |
| HIGH | `64/11` |
| EXTRA_HIGH | `256/13` + `32/10` |
| INSANE | `1280/15` + `256/13` + `16/11` |

### 9.2 `CNNFilter`

`CNNFilter` 不是深度学习网络，而是一个高阶自适应 FIR 风格滤波器：

- `m_rbInput` 保存历史输入
- `m_rbDeltaM` 保存权重更新方向
- `m_paryM` 是权重数组
- 每个样本都算一次 dot product
- 再根据当前残差更新权重

### 9.3 SIMD 选择

运行时在 `NNFilter.cpp` 里按 CPU 能力切换实现：

- x86/x64：SSE2 / SSE4.1 / AVX2 / AVX512
- ARM：Neon
- RISC-V：RVV
- PowerPC：AltiVec

编译时则在 `CMakeLists.txt.bak` 里按目标架构决定是否把这些 `.cpp` 编进来。

如果你的新 `maclite` 只保留 x86 SIMD，那么需要动的地方不只是删文件，还包括：

- `NNFilter.h/.cpp`
- `CPUFeatures.h/.cpp`
- `CMakeLists`

## 10. 熵编码层：`CBitArray` / `CUnBitArray*`

### 10.1 新主线：`CBitArray` / `CUnBitArray`

3.99 主线使用范围编码：

- 残差先映射到 unsigned zigzag 形式
- `nKSum / 32` 生成自适应 pivot
- overflow 用范围编码的 symbol 表示
- base 用按 pivot 划分后的值表示

解码侧 `CUnBitArray::DecodeValueRange(...)` 正好反向执行同一流程。

### 10.2 旧过渡层：`CUnBitArray3891To3989`

这个类说明 3.93~3.98 虽然已经不再是最老 Rice/bit seek 方案，但帧熵编码规则仍与 3.99 不同，所以不能简单拿主线 `CUnBitArray` 去读。

### 10.3 最老层：`CUnBitArrayOld`

最老一代不仅解码器不同，还需要：

- bit-level seek table
- `CUnMACOld`
- `CAntiPredictor*`
- `UnprepareOld(...)`
- 旧 checksum 逻辑

如果你的新项目明确不再读 3.97/3.99 之前的格式，这一层是最适合整体剥离的区域。

## 11. 旧兼容层与 24-bit 补救路径

### 11.1 `< 3.93` 的完整旧解码栈

`Old\` 目录不是零散 helper，而是一整套平行世界：

- `CAPEDecompressOld`
- `CUnMACOld`
- `CAPEDecompressCoreOld`
- `CUnBitArrayOld`
- `CAntiPredictor*`
- `CPrepare::UnprepareOld(...)`

它和主线代码共享的东西很少，基本是独立维护的 legacy stack。

### 11.2 `3930..3989` 的“半旧半新”路径

这一段更麻烦，因为它不在 `Old\` 里完全自洽，而是和主线解码器交错：

- 顶层还是 `CAPEDecompress`
- 但 `CreateUnBitArray(...)` 会选旧熵解码器
- `3950` 以下还要换旧 predictor

所以如果你以后做裁剪，不能只删 `Old\` 目录，还要删掉主线里的版本分支。

### 11.3 `Interim.h`：24-bit 兼容补丁

这是当前代码里最“补救型”的路径。

行为是：

1. 先按正常 3.95+ 预测器解 24-bit 帧。
2. 如果 CRC 错误，并且当前还没进 interim mode：
   - 删掉已有 predictor
   - 用 `APE_VERSION_FLAG_INTERIM` 重建 `CPredictorDecompressInterim`
   - 回到同一帧重新解一遍
3. 再错就报 `ERROR_INVALID_CHECKSUM`

也就是说：

- 文件头里没有正式版本号告诉你“这是 interim 文件”
- 识别完全靠“24-bit + 正常解码 CRC 失败”
- 兼容逻辑是在解码时动态回退

如果你的目标是去掉这条补救路径，`Interim.h`、`APE_VERSION_FLAG_INTERIM` 以及 `CAPEDecompressCore::DecodeFrame()` 中的重试逻辑都属于同一组删除对象。

## 12. 整文件入口：压缩、解压、转换、校验

### 12.1 `CompressFileW2(...)`

高层整文件压缩流程是：

1. `CInputSource::CreateInputSource(...)`
2. 读取 header / footer
3. `CreateIAPECompress()`
4. `Start(...)`
5. 循环 `AddDataFromInputSource(...)`
6. `Finish(...)`

### 12.2 `DecompressCore(...)`

高层整文件解压/转换共用一个主循环：

- 输出 WAV/原始容器：写 header -> `GetData(...)` -> 写 terminating data
- 输出 APE：写 header data -> `GetData(...)` -> 重新 `Start(...)` / `AddData(...)` / `Finish(...)`

有一个细节很重要：

- 当输出模式是“再编码成 APE”时，`APE_GET_DATA_PROCESSING` 会关闭 signed-8-bit 与 big-endian 后处理
- 因为编码器要吃的是**规范化 PCM**
- 而不是已经恢复到 AIFF/SND/CAF 原始字节序的流

### 12.3 `VerifyFileW2(...)`

校验有两条路：

- **快校验**：对 3.98+ 新文件，直接按 descriptor 中记录的顺序重算 MD5，不做完整解码
- **慢校验**：走完整解码流程

这部分对重写不是核心，但说明当前容器已经把“整文件内容校验”上升到了 descriptor 级别。

## 13. 现有 “C 接口” 的真实情况

### 13.1 `MACLib.h` 的 `extern "C"` 不是完整 C API

`Shared\MACLib.h` 虽然导出了：

- `CreateIAPEDecompress(...)`
- `CreateIAPECompress(...)`
- `CompressFile(...)` / `DecompressFile(...)` / ...

但返回值仍然是 **C++ 纯虚接口指针**，调用方仍需通过虚函数表使用对象。

### 13.2 `MACDll.h` / `MACDll.cpp` 的句柄包装更接近 C，但仍偏 Windows DLL 风格

它做的是：

- `void *` 句柄
- `__stdcall`
- `c_APEDecompress_*`
- `c_APECompress_*`

但内部本质上只是 `static_cast<IAPEDecompress *>(handle)->...` 这样的薄转发。

所以它有两个局限：

1. **不是跨平台的稳定 C ABI 设计**。
2. **对象生命周期和能力边界仍然跟 C++ 类绑定**。

如果新 `maclite` 想做“真正的兼容 C 接口”，更自然的方案应该是：

- 定义纯 C 的 opaque handle
- 定义纯 C 的 option/config/result struct
- 把版本分发、线程数、输入输出回调、错误码都放在 C 层协议里
- 不把 C++ 类层直接暴露出去

## 14. 对新 `maclite` 重写最有价值的裁剪边界

结合你现在的目标，当前工程最适合拆分的边界大概是：

### 14.1 可以整体移除的层

1. `Source\MACLib\Old\*`
2. `CAPEHeader::AnalyzeOld(...)`
3. `CreateIAPEDecompressCore(...)` 里 `< 3990` 的分支
4. `CreateUnBitArray(...)` 里 `< 3990` 的分支
5. `CAPEDecompressCore::InitializeDecompressor()` 里 `< 3950` 的 predictor 分支
6. `Interim.h` 与 24-bit 重试逻辑
7. `NNFilterNeon.cpp` / `NNFilterRVV.cpp` / `NNFilterAltiVec.cpp`

### 14.2 仍然必须保留的核心

如果要继续兼容当前 3.99 文件，至少要保留：

1. `APE_DESCRIPTOR` / `APE_HEADER` 新容器语义
2. seek table 解析
3. `CBitArray` / `CUnBitArray` 这一代范围编码
4. `CPredictorCompress` / `CPredictorDecompress3950toCurrent`
5. `CPrepare` 的当前样本语义与声道分组规则
6. `FloatTransform`（如果继续读写 float）
7. 跨帧补尾的对齐规则

### 14.3 最值得重做而不是照搬的地方

1. **C API 设计**：当前并不干净。
2. **格式语义表达**：`WAVEFORMATEX` 与 `FORMAT_FLAGS` 分裂。
3. **容器适配层**：`APE_INFO_WAV_*` 这种历史命名容易误导。
4. **编码/写帧接口**：可以把“帧内编码”和“文件容器回填”彻底分开。
5. **线程模型**：当前是“每帧一个 worker + 顺序 drain”，重写时可以更显式。

## 15. 一句话总结

当前 Monkey's Audio 代码库里，**真正的主线编解码器只覆盖 3.99 新格式**；其余大量复杂度主要来自：

- 老版本解码兼容
- 24-bit interim 补救
- 多容器输入适配
- 多架构 SIMD
- 历史 API 包袱

如果你的新 `maclite` 目标是“只保留现代 codec 核心 + x86 SIMD + 干净 C 接口”，那么这个仓库最应该保留的是：

- `Prepare`
- `BitArray` / `UnBitArray`
- `NewPredictor` / `NNFilter`
- 新容器头写读逻辑
- 以及围绕它们重新设计的更干净 API 与模块边界。
