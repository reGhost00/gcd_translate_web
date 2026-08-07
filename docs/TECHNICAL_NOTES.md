# Monkey's Audio (MAC) SDK 技术文档

> 项目版本：13.18（接口版本 16）
> 来源：[http://monkeysaudio.com](http://monkeysaudio.com/)
> 许可证：3-clause BSD（详见 `License.txt`）
> 编译：CMake ≥ 3.0，启用 C++11。Windows / Linux / macOS / Android 跨平台。
> Windows 可用 `SDK.sln`，Linux/WSL 下用 `cmake . && cmake --build .`

Monkey's Audio 是一种**无损音频压缩**编解码器（扩展名 `.ape`）。本仓库是一个完整的 SDK，包含：

- 核心编解码器库 `libMAC`（支持 static / shared）
- 命令行工具 `mac`（位于 `Source/Console/`）
- 平台插件 DLL（Winamp 输入插件、DirectShow 源滤镜、CoolEdit/SoundForge 滤镜）
- 一组示例程序

---

## 1. 顶层目录结构

| 目录 | 用途 |
|---|---|
| `Shared/` | **对外公开头文件**（API 表面），下游项目应 `#include <MAC/All.h>` 等 |
| `Source/Shared/` | 跨平台基础设施（I/O 抽象、线程、CRC、字符集、CPU 探测等） |
| `Source/MACLib/` | 核心编解码器实现（预测器、NN 滤波器、位流、APE/ID3 tag、文件 I/O） |
| `Source/MACDll/` | 平台特定导出层：Winamp 输入插件、DirectShow 滤镜、CoolEdit 滤镜、DLL 主入口 |
| `Source/Console/` | 命令行工具 `MAC.exe`（`macutil` target） |
| `Decompress/`, `Compress/`, `Analyze/` | SDK 自带示例程序（命令行工程） |
| `3rd Party/` | 第三方绑定（`TMonkey` Delphi 包装） |
| `Source/Projects/` | 各 Visual Studio 版本（2017 / 2022 / XP）的工程文件 |

构建产物（`cmake`）：

- `libMAC.so` / `MACDll.dll`：共享库
- `libMAC.a` / `MAC.lib`：静态库（不启用 `BUILD_SHARED`）
- `MAC.exe` / `mac`：命令行工具（`macutil`）

---

## 2. 公共 API（`Shared/`）

下游应用**只应**包含此目录的头文件。`Source/Shared/` 中的同名文件是私有副本。

| 文件 | 用途 |
|---|---|
| `Shared/All.h` | 全局宏、平台检测、错误码、版本号、`WAVEFORMATEX`、`APE_FILE_INFO`、`APE_MODES` |
| `Shared/MACLib.h` | **核心 C++ API**：`IAPECompress`、`IAPEDecompress`、`IAPEInfo`、`IID3v2Tag` 接口；工厂函数 `CreateIAPE*`；一键式 `CompressFile` / `DecompressFile` / `ConvertFile` / `VerifyFile` |
| `Shared/MACDll.h` | **C 风格导出 API**（`MAC.DLL` / `libMAC.so`）：`GetVersionNumber`、`TagFileSimple`、`GetID3Tag`、以及基于句柄 `APE_COMPRESS_HANDLE` / `APE_DECOMPRESS_HANDLE` 的压缩/解压包装 |
| `Shared/IAPETag.h` | `IAPETag` / `IAPETagField` 接口；`ID3_TAG`、`APE_TAG_FOOTER`；标准字段名常量（Title/Artist/Album…） |
| `Shared/IAPEIO.h` | 通用文件 I/O 抽象接口（`Open` / `Read` / `Write` / `Seek` / `GetPosition` / `GetSize`）+ `SeekMethod` 枚举 |
| `Shared/Version.h` | 版本宏：`MAJOR=13`、`REVISION=18`、`INTERFACE=16` |
| `Shared/SmartPtr.h` | 轻量智能指针模板（无引用计数） |
| `Shared/CharacterHelper.h` | UTF-8 / UTF-16 / UTF-32 / ANSI 互转 |
| `Shared/WindowsEnvironment.h` / `NoWindows.h` / `Warnings.h` | 平台垫片与编译器警告抑制 |

---

## 3. 核心编解码 —— 压缩（`Source/MACLib/`）

### 3.1 主框架

| 文件 | 用途 |
|---|---|
| `MACLib/MACLib.h` / `MACLib.cpp` | 顶层入口：实现 `CreateIAPECompress` / `CreateIAPEDecompress` / `CreateIAPEInfo` 工厂；提供 `CompressFileW2` / `DecompressFileW2` / `VerifyFileW2` / `ConvertFileW2` 全文件操作；填充 WAV / WAVE_FORMAT_EX / RF64 头 |
| `MACLib/APECompress.h` / `.cpp` | `CAPECompress`：公开 API 包装器，封装 `Start / AddData / Finish` 流式调用与 `LockBuffer` / `UnlockBuffer` 缓冲管理 |
| `MACLib/APECompressCreate.h` / `.cpp` | `CAPECompressCreate`：负责 APE 文件帧写入、seek table 分配与回填、MD5 校验和计算、多线程 frame 创建调度 |
| `MACLib/APECompressCore.h` / `.cpp` | `CAPECompressCore`（继承 `CThread`）：**单帧**编码核心 —— 预测 + 范围编码（range coder）；用信号量与主线程握手；按压缩等级（Fast→Insane）实例化多组 `CPredictorCompress` |

### 3.2 编码侧辅助

| 文件 | 用途 |
|---|---|
| `MACLib/Prepare.h` / `.cpp` | `CPrepare`：压缩前样本预处理（位深归一化到 32-bit、左右声道→X/Y 转换、伪立体声检测、CRC 计算、识别静音帧等 special code 标记） |
| `MACLib/FloatTransform.h` / `.cpp` | IEEE float 样本 与 Monkey's Audio 内部整数表示之间的转换 |
| `MACLib/BitArray.h` / `.cpp` | `CBitArray`：编码端位流与 range coder 状态机（含 `RANGE_CODER_STRUCT_COMPRESS`、`BIT_ARRAY_STATE`） |
| `MACLib/MD5.h` / `.cpp` | RSA MD5 实现 + `CMD5Helper` 包装，用于 APE 文件完整性校验 |
| `MACLib/MACProgressHelper.h` / `.cpp` | 进度回调节流、`kill` 标志位处理 |

---

## 4. 核心编解码 —— 解压（`Source/MACLib/`）

### 4.1 主框架

| 文件 | 用途 |
|---|---|
| `MACLib/APEInfo.h` / `.cpp` | `CAPEInfo`（实现 `IAPEInfo`）：打开文件、读 descriptor / header / seek table、处理 APL link；`APE_FILE_INFO` 结构 |
| `MACLib/APEHeader.h` / `.cpp` | `CAPEHeader`：定位并解析 APE descriptor 与 header（区分 3.97 之前/之后格式），seek table 32→64 位扩展 |
| `MACLib/APEDecompress.h` / `.cpp` | `CAPEDecompress`（实现 `IAPEDecompress`）：多线程**帧解码调度器** + `CCircleBuffer` 帧缓冲；提供给上层 `GetData` / `Seek` 流式 API |
| `MACLib/APEDecompressCore.h` / `.cpp` | `CAPEDecompressCore`（继承 `CThread`）：**单帧**位流解码 + 预测器反推 + CRC 校验 + 静音特殊处理；调用 `CUnBitArray`、`NewPredictor`、`CPrepare` |
| `MACLib/UnBitArrayBase.h` / `.cpp` | `CUnBitArrayBase` 抽象位流读取：管理 32-bit 缓冲、range decoder 状态；按文件版本创建合适的 `CUnBitArray`（现代或旧版 `CUnBitArrayOld`） |
| `MACLib/UnBitArray.h` / `.cpp` | `CUnBitArray`：v3.99+ 现代格式的 range decoder（`DecodeValueRange` / `DecodeOverflow`） |
| `MACLib/APELink.h` / `.cpp` | `CAPELink`：解析 `.apl` 链接文件（Image File、Start Block、Finish Block）；实现大文件分块压缩的随机访问 |
| `MACLib/WAVInputSource.h` / `.cpp` | `CInputSource` 抽象 + `CreateInputSource` 工厂（自动识别 WAV / AIFF / W64 / SND / CAF 输入格式） |

### 4.2 旧版解码路径（兼容老格式）

| 文件 | 用途 |
|---|---|
| `MACLib/Old/APEDecompressOld.{h,cpp}` | 旧版（v3.98 及更早）解码器 |
| `MACLib/Old/APEDecompressCoreOld.{h,cpp}` | 旧版单帧解码核心 |
| `MACLib/Old/UnBitArrayOld.{h,cpp}` | 旧版位流 reader |
| `MACLib/Old/UnMACOld.cpp` | 旧版 MAC 主解码循环 |
| `MACLib/Old/NewPredictorOld.{h,cpp}` | 旧版预测器 |
| `MACLib/Old/AntiPredictorOld.{h,cpp}` `AntiPredictorExtraHighOld.cpp` `AntiPredictorFastOld.cpp` `AntiPredictorHighOld.cpp` `AntiPredictorNormalOld.cpp` | 各压缩等级对应的旧版预测器特化 |

### 4.3 临时格式补丁

| 文件 | 用途 |
|---|---|
| `MACLib/Interim.h` | `CPredictorDecompressInterim` + `DecompressGenericInterim`：2019-11 至 2022-08 之间因引入错误而打乱格式的 24-bit 文件专用回放路径 |

---

## 5. 预测器与 NN 滤波器（`Source/MACLib/`）

| 文件 | 用途 |
|---|---|
| `MACLib/Predictor.h` | 抽象接口 `IPredictorCompress` / `IPredictorDecompress` |
| `MACLib/NewPredictor.h` / `.cpp` | 现代预测器模板：`CPredictorCompress<INTTYPE, DATATYPE>`、`CPredictorDecompress3950toCurrent`；Fast→Insane 五级各自启用不同阶数的 NN 滤波 |
| `MACLib/ScaledFirstOrderFilter.h` | 模板一阶 IIR 滤波器 `CScaledFirstOrderFilter<MULTIPLY, SHIFT>`（Stage-1 阶段去相关） |
| `MACLib/NNFilter.h` / `.cpp` | `CNNFilter<INTTYPE, DATATYPE>`：自适应神经网络预测器，维护系数向量 M、输入环形缓冲、自适应学习；运行时通过函数指针 `CompressImpl` / `DecompressImpl` 选择最佳 SIMD 后端 |
| `MACLib/NNFilterCommon.h` | 跨 SIMD 实现的公用宏（`UPDATE_DELTA_NEW` / `UPDATE_DELTA_OLD`）、标量 `Adapt()` / `CalculateDotProduct()`、`GetSaturatedShortFromInt` |
| `MACLib/NNFilterGeneric.cpp` | 标量 C++ 通用实现（兜底） |
| `MACLib/NNFilterSSE2.cpp` | x86 SSE2 intrinsics |
| `MACLib/NNFilterSSE4.1.cpp` | x86 SSE4.1 intrinsics |
| `MACLib/NNFilterAVX2.cpp` | x86 AVX2 intrinsics |
| `MACLib/NNFilterAVX512.cpp` | x86 AVX-512 DQ+BW intrinsics |
| `MACLib/NNFilterNeon.cpp` | ARM NEON intrinsics（ARMv7 / ARM64） |
| `MACLib/NNFilterRVV.cpp` | RISC-V Vector intrinsics |
| `MACLib/NNFilterAltiVec.cpp` | PowerPC AltiVec / VMX intrinsics |

构建系统会根据编译器探测到的 CPU 架构自动选择要编译的 SIMD 源文件（见 `CMakeLists.txt` 211-236 行）。

---

## 6. APE / ID3 Tag 元数据（`Source/MACLib/`）

这是 SDK 与 ID3 关联的核心模块之一。Monkey's Audio 文件既可以使用 APE Tag v2.0，也可以包含 ID3v1 / ID3v2 标签，本仓库同时支持读和写。

| 文件 | 用途 |
|---|---|
| `MACLib/APETag.h` / `.cpp` | `CAPETag`（实现 `IAPETag`）+ `CAPETagField`：APE Tag v2.0、ID3v1.1 读/写/删除/枚举，二进制封面支持，UTF-8 文本，字段排序 |
| `Shared/IAPETag.h` | 上述接口的公开头文件 |
| `Source/Shared/ID3Genres.h` | 148 条标准 ID3v1 Genre 名称数组（ID3v1 ↔ APE Tag 转换时使用） |

支持的元数据操作（均通过 `CAPETag` / `IAPETag` / `MACDll.h` 中的 `TagFileSimple` 暴露）：

- 读取/写入/删除 APE Tag v2.0 字段（包括 binary 封面）
- 读取/写入/删除 ID3v1.1 Tag
- 与 ID3v2 Tag 的相互转换
- ID3v1 ↔ APE Tag 字段映射
- UTF-8 文本字段

---

## 7. 文件 I/O 抽象与缓冲（`Source/Shared/`）

| 文件 | 用途 |
|---|---|
| `Source/Shared/IAPEIO.h` | `IAPEIO` 抽象接口（用户也可实现自己的 I/O 后端） |
| `Source/Shared/WinFileIO.h` / `.cpp` | `CWinFileIO`：Win32 API I/O，支持管道 |
| `Source/Shared/StdLibFileIO.h` / `.cpp` | `CStdLibFileIO`：POSIX / 跨平台（fopen、fseek）I/O |
| `Source/Shared/MemoryIO.h` / `.cpp` | `CMemoryIO`：内存缓冲区 I/O（测试/嵌入式场景） |
| `Source/Shared/BufferIO.h` / `.cpp` | `CBufferIO`：在另一个 `IAPEIO` 上加 read-through 缓冲；`CHeaderIO`：缓存文件前 64 字节 |
| `Source/Shared/WholeFileIO.h` / `.cpp` | `CWholeFileIO`：一次性把整个源文件读到内存，提供内存式访问（64 MB 块增长） |
| `Source/Shared/CircleBuffer.h` / `.cpp` | `CCircleBuffer`：线程安全循环缓冲（end-cap 设计，支持直接写指针 + CRC 累加），用于多线程帧缓冲 |
| `Source/Shared/RollBuffer.h` | 模板 `CRollBuffer` / `CRollBufferFast`：固定窗口的滚动历史缓冲（NN 预测器的输入/DeltaM 历史） |

---

## 8. 基础设施与辅助工具（`Source/Shared/`, `Shared/`）

| 文件 | 用途 |
|---|---|
| `Source/Shared/All.h` | 平台 / 警告 / 类型 / 版本 / 错误码 集中定义 |
| `Source/Shared/Version.h` | 版本宏 |
| `Source/Shared/WindowsEnvironment.h` / `NoWindows.h` | 平台垫片 |
| `Source/Shared/Warnings.h` / `MFCWarnings.h` | MSVC / Clang 警告抑制 |
| `Source/Shared/MFCGlobals.h` | MFC `CString::FormatDuration` 等时间格式化 |
| `Source/Shared/SmartPtr.h` | 智能指针模板 |
| `Source/Shared/Thread.h` / `.cpp` | `CThread`：跨平台线程封装（Win32 `CreateThread` + `CRITICAL_SECTION` / POSIX pthread） |
| `Source/Shared/Semaphore.h` / `.cpp` | `CSemaphore`：编解码 worker 线程同步 |
| `Source/Shared/GlobalFunctions.h` / `.cpp` | 字节序转换（`Switch2/3/4/8Bytes`、`ConvertI16/32/64LE/BE`）、`FileExists`、`ReadSafe`、对齐分配、字符串比较、`GetNumberThreads` 解析 `APE_THREADS_AUTOMATIC` |
| `Source/Shared/CRC.h` / `.cpp` | CRC32 实现（可选 ARMv8 硬件指令） |
| `Source/Shared/CPUFeatures.h` / `.cpp` | 运行时 CPU 特性探测（SSE2/SSE4.1/AVX2/AVX512/Neon/RVV/AltiVec），通过 `cpuid` 或 `auxv` |
| `Source/Shared/CharacterHelper.h` / `.cpp` | UTF-8/16/32/ANSI 互转（Win32：`WideCharToMultiByte`；POSIX：`iconv`） |
| `Source/Shared/APETicks.h` | `CAPETicks`、`CAPEDuration`：跨平台计时 |
| `Source/Shared/GDIBitmapPtr.h` | GDI+ `Bitmap` 智能指针封装 |

---

## 9. DLL 导出与平台插件（`Source/MACDll/`）

| 文件 | 用途 |
|---|---|
| `MACDll/MACDll.cpp` | DLL 主入口：实现 `GetVersionNumber` / `GetLibraryVersionString` / `GetLibraryVersionNumber` / `GetLibraryInterfaceVersion` / `GetInterfaceCompatibility` / `TagFileSimple` / `GetID3Tag` / `RemoveTag` |
| `MACDll/MACDll.def` | DLL 导出符号表 |
| `MACDll/MACDll.rc` / `resource.h` | 资源文件、图标、对话框 |
| `MACDll/MACDllApp.h` / `.cpp` | MFC `CWinApp` 子类（注册 DirectShow） |
| `MACDll/stdafx.h` / `stdafx.cpp` | MFC 预编译头 |
| `MACDll/Winamp2.h` / `.cpp` | Winamp 输入插件（`winampGetInModule2`）—— 在 `Source/MACDll/wasabi/` 内含 Wasabi SDK |
| `MACDll/WinampSettingsDlg.h` / `.cpp` | Winamp 插件设置（线程优先级、忽略位流错误、抑制静音、缩放输出等） |
| `MACDll/In2.h` / `Out.h` | Winamp 输入/输出插件 SDK 头 |
| `MACDll/DirectShowFilter.h` / `.cpp` | DirectShow 源滤镜 `CAPESource`（`CLSID_APEDecoder`），让 Windows Media Player 等可播 APE |
| `MACDll/RegistryUtils.h` / `.cpp` | DirectShow COM 注册辅助 |
| `MACDll/CoolEdit.cpp` | CoolEdit / SoundForge 滤镜注册 |
| `MACDll/CEDecoder.cpp` | CoolEdit 解码滤镜（`OpenFilterInput` / `ReadFilterInput` / `CloseFilterInput`） |
| `MACDll/CEEncoder.cpp` | CoolEdit 编码滤镜 |
| `MACDll/Filters.h` | CoolEdit 滤镜 SDK 结构 |

---

## 10. 命令行工具（`Source/Console/`）

| 文件 | 用途 |
|---|---|
| `Console/Console.cpp` / `Console.h` | `mac` / `MAC.exe` 命令行工具：压缩、解压、转换、验证、tag 编辑 |

---

## 11. SDK 自带示例（`Decompress/`, `Compress/`, `Analyze/`）

| 目录 | 用途 |
|---|---|
| `Decompress/Sample 1` | 用一键 API `VerifyFile()` 验证 APE 文件完整性（带进度回调），静态链接 |
| `Decompress/Sample 2` | 用 `IAPEDecompress` 接口做 seek + `GetData` 随机访问解码，静态链接 |
| `Decompress/Sample 3` | 用 `GetProcAddress` **动态加载** `MACDll.dll` 进行解码（演示跨语言动态链接） |
| `Compress/Sample 1` | 用 `IAPECompress` + `LockBuffer` / `UnlockBuffer` 编码白噪声，静态链接 |
| `Compress/Sample 2` | 动态加载 `MACDll.dll` 进行 on-the-fly 编码 |
| `Analyze/Sample 1` | 打开 APE 文件并打印格式、时长、tag 字段等元数据 |

---

## 12. 核心模块关联图

```
+------------------------------------------------+
|              Public API (Shared/*.h)           |
|  IAPECompress  IAPEDecompress  IAPEInfo        |
|           IAPETag   IID3v2Tag   IAPEIO         |
+----------------+-------------------------------+
                 |
       CreateIAPE* factories (MACLib.cpp)
                 |
   +-------------+--------------+--------------+
   |             |              |              |
   v             v              v              v
CAPEDecompress  CAPECompress  CAPEInfo    CAPETag / ID3v1
  (multi-frame   (multi-frame (file open  (metadata read/write)
   scheduler)     writer)     & info)
   |             |              |
   v             v              v
CAPEDecompressCore CAPECompressCore   CAPEHeader
  (per-frame       (per-frame       (APE frame
   decoder)         encoder)         descriptor)
   |             |
   |             +-- CPrepare  +-- BitArray  +-- MD5
   |
   +-- CUnBitArrayBase / CUnBitArray (现代)
       CUnBitArrayOld (旧版 v3.98-)
        |
        +-- NewPredictor / CPredictorDecompress3950toCurrent
                |
                +-- CNNFilter  ─── CPUFeatures 选择 ──► SIMD 后端
                                (SSE2 / SSE4.1 / AVX2 / AVX512 /
                                 NEON / RVV / AltiVec / 标量)
```

---

## 13. 用 Monkey's Audio SDK 写一个播放器的指引

下面给出一个**最小可工作骨架**。要点：APE 文件自带 seek table，SDK 也内置 decode→PCM 全套流水线，**你不需要自己再写任何压缩/解压算法**。

> 备注：播放器**不需要也不应该**自己实现 SIMD 选型或预测器 —— 直接链接 `libMAC`（静态）或加载 `MACDll.dll`（动态）即可。所有 CPU 探测、SIMD dispatch、ID3/APE Tag、MD5、Seek table 都被库内部处理。

### 13.1 项目配置

- **静态链接**（推荐 C++ 项目）：链接 `MAC.lib` / `libMAC.a`，头文件包含 `Shared/All.h` 等。
- **动态链接**（跨语言/FFI 项目）：运行时 `LoadLibrary("MACDll.dll")` / `dlopen("libMAC.so")`，按 `Shared/MACDll.h` 用 `GetProcAddress` / `dlsym` 取函数指针。完全示例见 `Decompress/Sample 3` 和 `Compress/Sample 2`。

### 13.2 打开文件 + 取元数据

```cpp
#include <MAC/All.h>          // 或各自 #include <MAC/MACLib.h> 等

// 1) 创建解码器句柄
CSmartPtr<IAPEDecompress> pDec;
pDec.Assign(CreateIAPEDecompress(
    CreateIAPEIO(),  // 默认 = CStdLibFileIO
    true              /* bErrorHandledIfPartiallyProcessed */
));

// 2) 取 APE_FILE_INFO（含时长、采样率、声道、位深、tag 等）
APE_FILE_INFO info;
pDec->GetInfo(&info);

// 打印 info.TotalFrames / info.DurationMS / info.SampleRate / info.Channels
// info.FormatVersion / info.CompressionLevel / info.HasAPE / info.HasID3v1
```

### 13.3 解码 PCM 并送入音频后端

最小循环：

```cpp
// 申请解码 buffer；库内会按帧大小返回，不超过 GetInfo 报告的最大 block align
CSmartPtr<unsigned char> spBuf;
spBuf.Assign(new unsigned char[pDec->GetInfo(APE_INFO_BLOCK_ALIGN)]);

// Seek 到某时间（毫秒）
pDec->Seek(int64_t(targetTimeMs) * pDec->GetInfo(APE_INFO_SAMPLE_RATE) / 1000
           * pDec->GetInfo(APE_INFO_CHANNELS) * pDec->GetInfo(APE_INFO_BITS_PER_SAMPLE) / 8);

// 解码循环
while (running) {
    int nBlocksRead = 0;
    int status = pDec->GetData(spBuf,
                               pDec->GetInfo(APE_INFO_BLOCK_ALIGN),
                               &nBlocksRead);
    if (status == ERROR_INPUT_EMPTY || nBlocksRead == 0) break; // EOF
    feed_audio_backend(spBuf, nBlocksRead);                    // 例如 PortAudio/SDL2/ALSA
}
```

要点：

- `IAPEDecompress::Seek` 支持样本级随机访问（seek table 由库管理）。
- 解码输出**PCM 小端整数**（`info.FormatVersion >= 3990` 时依 `APE_INFO_BITS_PER_SAMPLE` 是 16/24 位）。
- 多线程解码由库内部 worker 完成，调用方线程只需读 `CCircleBuffer`。

### 13.4 读取曲目元数据（APE Tag / ID3v1）

```cpp
IAPETag *pTag = (IAPETag *)pDec->GetInfo(APE_INFO_TAG);
// 字段名常量在 Shared/IAPETag.h
CAPETagField *pField = pTag->GetTagField(APE_TAG_FIELD_TITLE);
if (pField) {
    std::string title(reinterpret_cast<const char*>(pField->GetFieldValue()));
    // ...
}
```

- APE Tag：键值对形式（Title/Artist/Album/Track/Genre/Year/Comment/Cover…），UTF-8。
- ID3v1：以 148 个内置 Genre 名表示；可调用 `ID3_TAG` 互转。
- 二进制封面：取 `IAPETagField` 的 `GetFieldValue()` + `GetFieldSize()`（例如 Album Art）。

### 13.5 写入 tag（可选：编辑曲目元数据）

```cpp
// C 风格 DLL API（动态链接）
int nRet = TagFileSimple("C:\\song.ape",
                         "Artist",  "Some Artist",
                         "Title",   "Some Title",
                         "Album",   "Some Album",
                         "Year",    "2026",
                         "Genre",   "Rock",
                         "Comment", "",
                         FALSE /* no remove */,
                         FALSE /* no ID3v1 */);
```

或者用 `CAPETag` / `IAPETag` 完整接口（添加任意键/二进制封面）。

### 13.6 暂停 / 恢复 / 跳转

- **暂停**：停止调用 `GetData`，记录当前已写样本位置 → 调用方音频后端自行静音即可。
- **恢复**：从当前位置继续 `GetData`。
- **跳转**：`Seek(samplePos)` —— seek table 完全在库内，不需要重新解码。
- **结束**：`pDec.Release()`（`CSmartPtr`）。

### 13.7 在自己项目里需要知道的事

| 关注点 | SDK 是否已处理 | 你要做的 |
|---|---|---|
| bitstream 解码 / range coder | 是（`CUnBitArray`） | 无 |
| SIMD dispatch | 是（`CPUFeatures` + `NNFilter*`） | 无 |
| 多线程解码 | 是（`CAPEDecompress` worker + 信号量） | 无 |
| Seek table 解析 / 生成 | 是 | 无 |
| MD5 校验 | 是 | 无 |
| APE / ID3 Tag 读写 | 是 | 只调 API |
| WAV 头 / 24-bit / float 输入 | 是（`WAVInputSource`） | 无 |
| 平台线程 / 文件 I/O | 是（`CThread` / `CStdLibFileIO`） | 可自实现 `IAPEIO` 注入（流式管道、网络源、内存解码等场景） |

---

## 14. 第三方绑定

| 目录 | 用途 |
|---|---|
| `3rd Party/TMonkey (Delphi)/` | Delphi 语言的 Monkey's Audio 绑定（`APEtag/` `ID3v1/` `ID3v2/` `Monkey/` 子模块） |

---

## 15. 快速参考 —— 头文件依赖图

```
Public app code
   |
   v
Shared/All.h
   |
   +-> Shared/MACLib.h
   |     +-> Shared/IAPETag.h
   |     +-> Shared/IAPEIO.h
   |     +-> Shared/Version.h
   +-> Shared/MACDll.h        (C 风格 DLL 入口)
   +-> Shared/SmartPtr.h
   +-> Shared/CharacterHelper.h
   +-> Shared/WindowsEnvironment.h / NoWindows.h
```

内部实现仅依赖 `Source/Shared/*` 的 `All.h` 等通用头，与 `Shared/*.h` 是**两份并行的副本**（一份对外、一份私有），内容一致。

---

## 16. 构建速查

```bash
# Linux / macOS / WSL
cmake .
cmake --build .

# 常用选项
cmake -DBUILD_SHARED=ON   .   # 构建 libMAC.so（默认）
cmake -DBUILD_SHARED=OFF  .   # 构建 libMAC.a（静态）
cmake -DBUILD_UTIL=ON     .   # 构建 mac 命令行工具（默认）
```

Windows 下可直接打开 `SDK.sln`，或用 CMake 生成 VS 工程。

---

## 17. 总结

- **核心库**主要在 `Source/MACLib/`：压缩（`APECompress*` + `Prepare` + `BitArray` + 预测器 + NN 滤波器）、解压（`APEDecompress*` + `UnBitArray*` + 预测器 + NN 滤波器）、元数据（`APETag` 实现 APE Tag / ID3v1）。
- **平台抽象**在 `Source/Shared/`：I/O、线程、信号量、CRC、CPU 探测、字符集。
- **对外 API**仅在 `Shared/`：下游项目只应包含此目录。
- **应用入口**：`MACLib.h` 提供一键函数（`CompressFile`/`DecompressFile`/`VerifyFile`）和面向对象接口（`IAPECompress`/`IAPEDecompress`/`IAPEInfo`）；`MACDll.h` 提供 C 风格导出。
- **写播放器**：链接（静态/动态）`libMAC` → 创建 `IAPEDecompress` → `GetInfo` 拿时长/采样率/声道/tag → `Seek` + `GetData` 循环喂 PCM → 收尾 `Release`。所有 SIMD、线程、CRC、Tag 都被库吸收，调用方只关心音频后端。
