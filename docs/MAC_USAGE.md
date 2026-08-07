# Monkey's Audio SDK (MACLib) 使用手册

> 基于 `decs/MAC_1318_SDK/`（MAC SDK 13.18，3-clause BSD）
> 适用版本：`APE_FILE_VERSION_NUMBER` 当前 `3990`（即 APE 格式 v3.99+）
> 本文聚焦**编码/解码相关 API**，附带播放、转码、IO 子类化、Tag 等用法。

---

## 目录

1. [总体架构](#1-总体架构)
2. [基础类型与命名约定](#2-基础类型与命名约定)
3. [解码：IAPEDecompress](#3-解码iapedecompress)
4. [编码：IAPECompress](#4-编码iapecompress)
5. [PCM → APE 一帧：低层 API](#5-pcm--ape-一帧低层-api)
6. [APE → PCM：低层 API](#6-ape--pcm-低层-api)
7. [APEV2 Tag 读写](#7-apev2-tag-读写)
8. [自定义 IO：实现 IAPEIO](#8-自定义-io实现-iapeio)
9. [Seek 与 Stream 模式](#9-seek-与-stream-模式)
10. [格式常量与工具函数](#10-格式常量与工具函数)
11. [动态库 (MACDll) 接口](#11-动态库-macdll-接口)
12. [错误码与平台宏](#12-错误码与平台宏)
13. [与播放器集成的注意事项](#13-与播放器集成的注意事项)

---

## 1. 总体架构

```
MAC_1318_SDK/
├── Shared/                 公开头 (include 给外部使用)
│   ├── All.h               平台/类型/兼容性
│   ├── MACLib.h            顶层 API：IAPECompress / IAPEDecompress / factory
│   ├── IAPEIO.h            自定义 IO 接口
│   └── IAPETag.h           APE Tag 接口
├── Source/Shared/          实现辅助 (BufferIO / Thread / WholeFileIO ...)
├── Source/MACLib/          核心编/解码
└── Source/MACDll/          仅 DLL 导出所需 (static link 不需要)
```

**编译产物**：`libmacdec.a`（静态库）。链接时只需要这一个。

**`APE_SUPPORT_COMPRESS` 宏**：默认在 `Shared/All.h:170` 开启，开启后才会编入 `APECompress*.cpp`。即使你只想解码，建议**保留该宏**——`APECompressCreate::InitializeFile` 等被 `CAPECompressCore` 在解码路径里隐式引用，关掉会导致 undefined reference。

**入口命名空间**：`APE::`，但工厂函数 `CreateIAPEDecompress` / `CreateIAPECompress` 是 `extern "C"` 全局函数（不在 `APE::` 内），调用时用 `::CreateIAPECompress(...)` 或 `APE::CreateIAPECompress(...)`（看编译器对 ADL 的判断）。

---

## 2. 基础类型与命名约定

| 类型 | 定义 | 用途 |
|---|---|---|
| `intn` | `int` (32/64 位平台都 32 位) | 32 位整数 |
| `int64` / `APE::int64` | `long long` | 64 位整数 |
| `WAVEFORMATEX` | `MACLib.h:62-67` | 简化版 MS WAVEFORMATEX |
| `APE_DESCRIPTOR` | 文件 descriptor | 长度/偏移 |
| `APE_HEADER` | 文件 header | 格式/时长/帧数 |
| `BLOCK` | 1 帧所有声道的交织样本 (`channels × bytesPerSample`) | 编/解码单位 |
| `str_utfn` | `wchar_t*` (Windows) / `char*` (Linux) | Unicode 路径 |
| `__stdcall` | Windows x86 上影响调用约定 | x64 忽略，Linux 上需 `#define __stdcall=`，否则 `MAC_1318_SDK/meson.build` 已处理 |

**有符号小端字节序**：与 PCM/WAV 兼容。

---

## 3. 解码：IAPEDecompress

### 3.1 工厂函数

```cpp
// 顶层声明在 Shared/MACLib.h:564-575 (extern "C")
APE::IAPEDecompress* CreateIAPEDecompress(
    const APE::str_utfn*  pFilename,        // 宽路径
    int*                  pErrorCode,
    bool                  bReadOnly         = true,
    bool                  bAnalyzeTagNow    = true,
    bool                  bReadWholeFile    = false);

APE::IAPEDecompress* CreateIAPEDecompressEx(
    APE::IAPEIO*          pIO,              // 自定义 IO
    int*                  pErrorCode);

APE::IAPEDecompress* CreateIAPEDecompressEx2(
    APE::IAPEInfo*        pAPEInfo,         // 已经分析好的 info
    int                   nStartBlock,
    int                   nFinishBlock,
    int*                  pErrorCode);

APE::IAPETag* CreateIAPETagFromFilename(
    const APE::str_utfn*  pFilename,
    bool                  bAnalyze          = true);
```

`ConvertFile` / `DecompressFile` 是高层一站式工具，内部其实就是 `CreateIAPEDecompress + CreateIAPECompress + 循环 AddData/Finish`。**不要把它们当成"压一帧"或"解一帧"的接口用**——它们只支持整文件。

### 3.2 解码主循环

```cpp
#include "All.h"
#include "MACLib.h"

APE::IAPEDecompress* dec = ::CreateIAPEDecompress(L"in.ape", &err, true, true, false);
if (!dec) { /* err 里有错误码 */ return; }

dec->SetNumberOfThreads(1); // 单线程，避免和上层线程打架

const int channels    = (int)dec->GetInfo(APE::IAPEDecompress::APE_INFO_CHANNELS);
const int bitsPer     = (int)dec->GetInfo(APE::IAPEDecompress::APE_INFO_BITS_PER_SAMPLE);
const int blockAlign  = (int)dec->GetInfo(APE::IAPEDecompress::APE_INFO_BLOCK_ALIGN);
const int sampleRate  = (int)dec->GetInfo(APE::IAPEDecompress::APE_INFO_SAMPLE_RATE);
const int64 totalBlk  =     dec->GetInfo(APE::IAPEDecompress::APE_DECOMPRESS_TOTAL_BLOCKS);

// 分配 block buffer：blockAlign 字节/block
unsigned char* buf = new unsigned char[1024 * blockAlign];

while (true) {
    int64 blocksRead = 0;
    int ret = dec->GetData(buf, 1024, &blocksRead);
    if (blocksRead == 0) break;          // EOF
    // buf[0..blocksRead*blockAlign] 是 16-bit / 24-bit PCM
    // ...
}

delete dec;
```

### 3.3 关键方法

```cpp
class IAPEDecompress : public IAPEInfo {
    // 解码
    virtual int GetData(
        unsigned char*            pBuffer,
        int64                     nBlocks,            // 想读的 block 数
        int64*                    pBlocksRetrieved,   // 实际读到的
        APE_GET_DATA_PROCESSING*  pProcessing = nullptr) = 0;

    // 跳转到第 nBlockOffset 个 block (从 0 开始)
    virtual int Seek(int64 nBlockOffset) = 0;

    virtual int SetNumberOfThreads(int nThreads) = 0;

    // 来自 IAPEInfo
    virtual int64 GetInfo(APE_INFO_FIELDS Field,
                          int64 nParam1 = 0,
                          int64 nParam2 = 0) = 0;
};
```

**`APE_GET_DATA_PROCESSING`**：通常传 `nullptr`，按默认（f32-style：做浮点处理、不做 8bit signed 处理、不做大小端处理）。需要特殊处理时再传。

### 3.4 Info Field 速查

详见 `Shared/MACLib.h:275-321`。

| Field | 类型 | 含义 |
|---|---|---|
| `APE_INFO_CHANNELS` | int64 | 通道数 |
| `APE_INFO_BITS_PER_SAMPLE` | int64 | 位深（APE 标准 16） |
| `APE_INFO_SAMPLE_RATE` | int64 | Hz |
| `APE_INFO_BLOCK_ALIGN` | int64 | `channels × bytesPerSample` |
| `APE_INFO_BLOCKS_PER_FRAME` | int64 | 一帧多少 block（内部用） |
| `APE_INFO_LENGTH_MS` | int64 | 时长（毫秒） |
| `APE_INFO_WAV_HEADER_BYTES` | int64 | WAV header 字节数 |
| `APE_DECOMPRESS_TOTAL_BLOCKS` | int64 | **总 block 数 = 总帧数**（对 APL/范围解码更准） |
| `APE_DECOMPRESS_CURRENT_BLOCK` | int64 | 当前游标（用于 cursor） |
| `APE_DECOMPRESS_LENGTH_MS` | int64 | 范围解码时本段时长 |

**对解码来说，"frame" == "block"**（APE 总是输出 interleaved PCM）。

---

## 4. 编码：IAPECompress

### 4.1 工厂

```cpp
APE::IAPECompress* enc = ::CreateIAPECompress(&err);  // 在 Shared/MACLib.h
```

### 4.2 Start 参数详解

```cpp
virtual int Start(
    const str_utfn*     pOutputFilename,
    const WAVEFORMATEX* pwfeInput,
    bool                bFloat,                    // 输入是浮点 PCM
    int64               nMaxAudioBytes,            // 上限（包含 terminator）
    int                 nCompressionLevel = APE_COMPRESSION_LEVEL_NORMAL,
    const void*         pHeaderData = nullptr,
    int64               nHeaderBytes  = CREATE_WAV_HEADER_ON_DECOMPRESSION,  // -1 = SDK 自动造
    int                 nFlags = 0) = 0;
```

**关键陷阱**：
- `nMaxAudioBytes` **必须是 PCM 的字节数（不含 WAV 头）**。如果你要做"流式/未知长度"，传 `MAX_AUDIO_BYTES_UNKNOWN`（`-1`），SDK 会按 2GB 上限分配 seek table（约 30KB 浪费）。
- `nHeaderBytes` 传 `CREATE_WAV_HEADER_ON_DECOMPRESSION` 时 `pHeaderData` 必须为 `nullptr`。
- **压完实际数据后，可以再 `AddData` 写 tag 内容**——`Finish()` 的 `pTerminatingData` 就是这个。

### 4.3 编码主循环（无锁版，最简单）

```cpp
APE::IAPECompress* enc = ::CreateIAPECompress(&err);

APE::WAVEFORMATEX wfe;
FillWaveFormatEx(&wfe, WAVE_FORMAT_PCM, 44100, 16, 2);

int ret = enc->Start(
    L"out.ape",
    &wfe,
    /*bFloat=*/false,
    /*nMaxAudioBytes=*/MAX_AUDIO_BYTES_UNKNOWN,
    APE_COMPRESSION_LEVEL_HIGH);

if (ret != 0) { delete enc; return; }

// 喂 PCM：每次任何字节数都行
const int CHUNK = 4096;
int16_t pcm[CHUNK * 2];
while (有数据) {
    // 填好 pcm[]（interleaved s16）
    int64 n = enc->AddData(
        reinterpret_cast<unsigned char*>(pcm),
        CHUNK * 2 * sizeof(int16_t));  // 注意：nBytes 是字节数
    if (n != 0) { /* 错误 */ }
}

enc->Finish(/*terminator=*/nullptr, 0, 0);  // 不写 tag
delete enc;
```

### 4.4 零拷贝：Lock/Unlock Buffer

```cpp
int64 avail = 0;
unsigned char* p = enc->LockBuffer(&avail);
// 拷 avail 字节到 p
int64 ret = enc->UnlockBuffer(/*nBytesAdded=*/avail, /*bProcess=*/true);
```

比 `AddData` 快一档（省了一次内部 memcpy）。

### 4.5 编码级别

| 常量 | 等级 |
|---|---|
| `APE_COMPRESSION_LEVEL_FAST` (=1000) | 最快 |
| `APE_COMPRESSION_LEVEL_NORMAL` (=2000) | 默认 |
| `APE_COMPRESSION_LEVEL_HIGH` (=3000) | **推荐** |
| `APE_COMPRESSION_LEVEL_EXTRA_HIGH` (=4000) | 极慢，收益小 |
| `APE_COMPRESSION_LEVEL_INSANE` (=5000) | 不推荐 |

### 4.6 多线程

`enc->SetNumberOfThreads(N)`，N=0 表示单线程；上限 32（见 `APECompressCreate.h:38` 的 `m_spAPECompressCore[32]`）。

---

## 5. PCM → APE 一帧：低层 API

如果你想要"`encode_to_ape(pcm, setting)` 压一帧"这样的接口，**SDK 没有单帧对外 API**。最接近的是：

### 5.1 用 `CAPECompressCreate` 一次性生成一帧

`APECompressCreate.h:26-29`：

```cpp
intn  GetFullFrameBytes() const;                   // 一个 frame 的输入字节数
int   EncodeFrame(const void* pInputData, int nInputBytes);  // 把一帧输入编码到内部 buffer
int   SetSeekByte(int nFrame, int64 nByteOffset);   // 写 seek table
int   Finish(const void* pTerminatingData, int64 nTerminatingBytes, int64 nWAVTerminatingBytes);
```

**但 `CAPECompressCreate` 头文件没有公开**——它在 `Source/MACLib/APECompressCreate.h` 是 `#ifdef APE_SUPPORT_COMPRESS` 包起来的，仅给 SDK 内部用。**外部只能用 `IAPECompress` 顶层接口**。

### 5.2 用 `CAPECompress` 做"流式每帧"模式

想要"输出一帧等一次"的效果：
- `LockBuffer` 拿到**输入 buffer**（不是输出）
- `UnlockBuffer(..., bProcess=true)` 触发内部 N 个 worker 并行压 frame
- worker 完成后 frame 写盘是 SDK 内部事

**结论**：没有干净的"一帧 PCM → 一帧 APE bytes"对外 API。APE 的"帧"是 APE 内部的寻址单元，**用户层只能传 PCM 字节流**。如果你要"成帧推进"，自行在外层维护 PCM 计数器即可。

### 5.3 直接读已编码好的 APE 帧

如果你已经有了 APE 帧字节（来自自己实现的编码器），想用 SDK 解：把整段字节当作 APE 文件 + 让 `CreateIAPEDecompressEx` 用自定义 `IAPEIO` 喂回去即可。

---

## 6. APE → PCM：低层 API

类似编码，`IAPEDecompress` 是唯一对外接口。**没有"解一帧"接口**——`GetData` 是按 block 拉。

如果想做"成帧推进"，自己用 `Seek(blockIndex)` + `GetData(buf, blocksPerFrame, &nRead)` 即可：

```cpp
const int64 blocksPerFrame = dec->GetInfo(APE_INFO_BLOCKS_PER_FRAME);
int64 frame = 0;
while (frame < totalBlocks) {
    dec->Seek(frame);
    int64 read = 0;
    dec->GetData(buf, blocksPerFrame, &read);
    // 处理 buf[0..read*blockAlign]
    frame += blocksPerFrame;
}
```

---

## 7. APEV2 Tag 读写

```cpp
// 读 tag
APE::IAPETag* tag = dec->GetTag();        // 通过 Get<IAPETag>(APE_INFO_TAG)
if (tag) {
    const char* artist = tag->GetField(APE_TAG_FIELD_ARTIST);
    // ...
    delete tag;
}

// 写 tag（用 CreateIAPETagFromFilename 后修改再 Save）
APE::IAPETag* tag = ::CreateIAPETagFromFilename(L"out.ape", false);
tag->SetField(APE_TAG_FIELD_ARTIST, "Hello");
tag->SetField(APE_TAG_FIELD_ALBUM,  "World");
tag->Save();
delete tag;
```

`APE_TAG_FIELD_*` 在 `Shared/IAPETag.h`。常用字段：
`APE_TAG_FIELD_ARTIST / ALBUM / TITLE / COMMENT / GENRE / YEAR / TRACK / COPYRIGHT / PUBLISHER / COMPOSER / ENCODER / RATING / PLAYCOUNT / REPLAYGAIN_*`。

---

## 8. 自定义 IO：实现 IAPEIO

`Shared/IAPEIO.h:13-41`：

```cpp
class IAPEIO {
public:
    virtual ~IAPEIO() { }
    virtual int   Open(const str_utfn* pName, bool bOpenReadOnly = false) = 0;
    virtual int   Close() = 0;
    virtual int   Read(void* pBuffer, int64 nBytesToRead, int64* pBytesRead = nullptr) = 0;
    virtual int   Write(const void* pBuffer, int64 nBytesToWrite, int64* pBytesWritten = nullptr) = 0;
    virtual int   Seek(int64 nPosition, SeekMethod nMethod) = 0;  // SeekFileBegin/Current/End
    virtual int   Create(const str_utfn* pName) = 0;
    virtual int   Delete() = 0;
    virtual int   SetEOF() = 0;
    virtual unsigned char* GetBuffer(int* pnBufferBytes) = 0;
    virtual int64 GetPosition() = 0;
    virtual int64 GetSize() = 0;
};
```

实现一个继承类，传给 `CreateIAPEDecompressEx(pIO, &err)`，就能从内存/网络/任意来源读 APE。

**现成实现**：`CStdLibFileIO`（Linux/默认）、`CWinFileIO`（Windows）。**直接用 `CreateIAPEDecompress(path, ...)` 就是用它们**。

---

## 9. Seek 与 Stream 模式

### Stream / On-the-fly 编码

- `Start()` 时 `pHeaderData=nullptr` + `nHeaderBytes=CREATE_WAV_HEADER_ON_DECOMPRESSION`
- SDK 解压时按 WAVEFORMATEX 重建 WAV header（不存进文件）

### Stream 解码（流式）

- 用 `CreateIAPEDecompress(path, &err, /*bReadOnly=*/true, /*bAnalyzeTagNow=*/true, /*bReadWholeFile=*/false)` —— 第三个 bool 控制是否把整个文件读进内存
- 大文件**必须** false

### Seek 性能

- `Seek(blockOffset)` 是按 frame 对齐的 seek——frame 内任意 block 都要从帧头开始读
- **不要每几毫秒 seek 一次**，否则解码器性能会很差

---

## 10. 格式常量与工具函数

```cpp
// Shared/MACLib.h
extern "C" {
    APE::int64 GetInterfaceCompatibility(int nVersion, bool bDisplayWarningsOnFailure, HWND hwndParent);
    APE::str_utf8* GetUTF8FromUTFN(const APE::str_utfn* pUTFN);
    APE::str_utfn* GetUTFNFromUTF8(const APE::str_utf8* pUTF8);
    int FillWaveFormatEx(APE::WAVEFORMATEX*, int nFormatTag, int nSampleRate, int nBitsPerSample, int nChannels);
    int FillWaveHeader(APE::WAVE_HEADER*, APE::int64 nAudioBytes, const APE::WAVEFORMATEX*, APE::intn nTerminatingBytes = 0);
    int GetAPEFileType(const APE::str_utfn*, APE::str_ansi cFileType[8]);
    void GetAPECompressionLevelName(int nLevel, APE::str_utfn* pOut, size_t nBuf, bool bTitleCase);
    void GetAPEModeName(APE::APE_MODES, APE::str_utfn* pOut, size_t nBuf, bool bActive);
    APE::IAPEIO* CreateIAPEIO();  // 工厂：返回 CStdLibFileIO / CWinFileIO
}
```

---

## 11. 动态库 (MACDll) 接口

如果你想不静态链接、走 `LoadLibrary("MACDll.dll")`：

- 头：`Shared/MACDll.h`
- 导出符号：所有 `c_APE*_*` 和 `c_APEDecompress_*`
- 用 `GetInterfaceCompatibility(APE_FILE_VERSION_NUMBER, TRUE, NULL)` 检查版本
- Sample 2（解压）和 Sample 3（压）已经演示了完整流程

**示例**：
```cpp
HMODULE h = LoadLibrary("MACDll.dll");
auto Create = (proc_APECompress_Create)GetProcAddress(h, "c_APECompress_Create");
auto StartW = (proc_APECompress_StartW)GetProcAddress(h, "c_APECompress_StartW");
auto AddData = (proc_APECompress_AddData)GetProcAddress(h, "c_APECompress_AddData");
auto Finish = (proc_APECompress_Finish)GetProcAddress(h, "c_APECompress_Finish");
auto Destroy = (proc_APECompress_Destroy)GetProcAddress(h, "c_APECompress_Destroy");

auto* enc = Create(&err);
StartW(enc, L"out.ape", &wfe, MAX_AUDIO_BYTES_UNKNOWN,
       APE_COMPRESSION_LEVEL_HIGH, nullptr, CREATE_WAV_HEADER_ON_DECOMPRESSION);
AddData(enc, pcmBytes, nBytes);
Finish(enc, nullptr, 0, 0);
Destroy(enc);
```

**注意**：`c_APECompress_AddData` 签名在头里：
```cpp
typedef APE::int64 (__stdcall *proc_APECompress_AddData)
    (APE_COMPRESS_HANDLE hAPECompress, unsigned char * pData, APE::int64 nBytes);
```

---

## 12. 错误码与平台宏

### 错误码

`Shared/All.h` 没集中列，常见值（在 `Source/MACLib/MACLib.cpp` 和 `APEDecompressCore.cpp` 里散落）：
- `ERROR_SUCCESS = 0`
- `ERROR_INVALID_INPUT_FILE`
- `ERROR_INVALID_OUTPUT_FILE`
- `ERROR_INVALID_CHECKSUM`
- `ERROR_UNDEFINED`
- `ERROR_APE_COMPRESS_TOO_MUCH_DATA`（超 nMaxAudioBytes）

### 平台宏

`Shared/All.h:9-32` 自动检测 `_WIN32 / __linux__ / __APPLE__ / __ANDROID__`，未识别时回退到 Windows。**显式 `#define PLATFORM_LINUX=1` 比自动检测稳**。

### __stdcall 问题

Linux GCC/Clang 不识别 `__stdcall`：
- x64：可忽略（MSVC `__stdcall` 在 x64 也是空）
- x86 Windows：必须保留，否则解码错乱
- 解决方案：`#define __stdcall=`（no-op），且 SDK 头文件应**在 SDK target 里统一定义**，不要在 consumer 那边各自分散定义（已在 `decs/MAC_1318_SDK/meson.build` 处理）

---

## 13. 与播放器集成的注意事项

### 13.1 线程模型

- APE 解码器**自带线程池**（NNFilter 用 SIMD + worker thread）
- 生产者线程 + 音频回调线程**之外的第三个线程**
- 建议：`SetNumberOfThreads(1)`，避免和 libuv 事件循环冲突
- 编码端同理：`enc->SetNumberOfThreads(N)`，`N=1` 最稳

### 13.2 输出格式

- APE 标准输出 16-bit signed PCM interleaved
- miniaudio 这边报告 `ma_format_s16`，miniaudio 内部做 s16→f32 转换
- **如果遇到 24-bit 或 float APE**（少见），需要：
  1. 运行时 `GetInfo(APE_INFO_BITS_PER_SAMPLE)` 检查
  2. 24-bit：miniaudio 没有原生 ma_format_s24，需要手动 shift 到 s32 → f32
  3. float：报告 `ma_format_f32` 直接给 miniaudio

### 13.3 Seek 单位

- miniaudio 用 PCM frame
- APE 用 block（= 1 帧当 interleaved）
- 1:1 直接映射：`Seek(frame)` ↔ `dec->Seek(frame)`

### 13.4 EOF / 错误传播

| APE 行为 | miniaudio 应返回 |
|---|---|
| `GetData` 返回 0 且 blocksRead > 0 | `MA_AT_END` + `*framesRead = blocksRead` |
| `GetData` 返回非 0 且 blocksRead == 0 | `MA_ERROR` |
| `GetData` 返回非 0 且 blocksRead > 0 | `MA_SUCCESS`（部分数据，继续） |
| `Seek` 返回 0 | `MA_SUCCESS` |
| `Seek` 返回非 0 | `MA_ERROR` |

### 13.5 文件路径

- `CreateIAPEDecompress` 要求 `str_utfn`（Windows 上是 `wchar_t*`）
- 用 `std::filesystem::path::wstring()` 把 `const char*` 转成 `std::wstring`，再 `.c_str()`
- 注意 Linux 上 `str_utfn` 是 `char*`，直接传 `path.c_str()` 即可

### 13.6 析构

```cpp
delete dec;  // 直接 delete IAPEDecompress* 即可
// 或用 APE_SAFE_DELETE(p)（在 All.h 定义）
```

不要 `free(p)`，它是 C++ 对象。

### 13.7 多文件/多格式混用

- 每个 `player_source_t` 一个 `ma_decoder`，每个 `ma_decoder` 持有一个 `IAPEDecompress`
- 解码线程里 `ma_decoder_read_pcm_frames()` → 自动调你的 vtable → 自动调 APE `GetData`
- APE 的内部线程池是延迟创建——首次 `GetData` 时才生成 worker
- **关 player 时**：先 `ma_device_stop` → `ma_device_uninit` → `ma_decoder_uninit`（触发你的 `fu_decoder_*_uninit`）→ 在那里 `delete dec`

---

## 附录 A：常见错误对照

| 现象 | 原因 | 修复 |
|---|---|---|
| `undefined reference to APE::GetAVX512Available()` | 没编 NNFilterAVX512.cpp | meson 里加进 sources |
| `undefined reference to APE::CreateIAPEDecompress` | 漏编 MACLib.cpp 或没链接 libmacdec | 检查 meson |
| `'CreateIAPEDecompress' is not a member of 'APE'` | 该函数在 `extern "C"` 不在 APE 命名空间 | 用 `::CreateIAPEDecompress(...)` |
| `'__stdcall' was not declared` | GCC 不识别 | 加 `-D__stdcall=` |
| 解码全是 0 | blockAlign 算错 | `GetInfo(APE_INFO_BLOCK_ALIGN)` |
| Seek 后下一段解码卡 | 跨 frame seek，没读完整 frame | 用 `APE_INFO_BLOCKS_PER_FRAME` 对齐 |
| 链接时一堆 `APE::APE_*` 模板符号丢失 | `APE_OVERRIDE` 没定义（C++ < 11） | meson 升 `cpp_std=c++17` |
| miniaudio 报 `MA_INVALID_FILE` | 你的 `_init_file` 返回错误 | 检查 `dec` 是否非空、断言是否触发 |

---

## 附录 B：流式编码最小模板（无 APE 文件 → 直接网络/内存）

如果要从内存 PCM 字节流生成 APE：

```cpp
#include "All.h"
#include "MACLib.h"

APE::IAPECompress* enc = ::CreateIAPECompress(&err);

APE::WAVEFORMATEX wfe;
FillWaveFormatEx(&wfe, WAVE_FORMAT_PCM, 44100, 16, 2);

const int64 totalBytes = ... ;  // 已知总字节数（流式传 MAX_AUDIO_BYTES_UNKNOWN）
enc->Start(L"out.ape", &wfe, false, totalBytes,
           APE_COMPRESSION_LEVEL_HIGH, nullptr,
           CREATE_WAV_HEADER_ON_DECOMPRESSION);

int16_t pcm[4096*2];
while (仍有数据) {
    int nSamples = 读(pcm, sizeof(pcm)) / sizeof(int16_t);
    enc->AddData((unsigned char*)pcm, nSamples * sizeof(int16_t));
}
enc->Finish(nullptr, 0, 0);
delete enc;
```

## 附录 C：流式解码最小模板

参见 §3.2。**注意**：要 streaming 模式，传 `CreateIAPEDecompress(path, &err, true, /*analyzeTagNow=*/false, /*readWholeFile=*/false)`，否则 SDK 会把整文件读进内存。

---

## 附录 D：与项目集成相关的文件

```
player_consol/
├── decs/MAC_1318_SDK/                SDK 原样
│   ├── meson.build                   本项目加入的构建脚本
│   ├── Shared/                       公共头
│   ├── Source/Shared/                实现辅助
│   └── Source/MACLib/                编/解码实现
├── miniaudio.ape.h                   [本项目] C++ 头
├── miniaudio.ape.cc                  [本项目] 自定义解码后端
└── main.cc                           [本项目] 注册 APE backend
```

**Include 路径**（meson 里 `macdec_includes`）：
- `decs/MAC_1318_SDK/Source/MACLib`
- `decs/MAC_1318_SDK/Source/Shared`
- `decs/MAC_1318_SDK/Shared`

**编译宏**：
- `PLATFORM_WINDOWS=1` (Windows) / `PLATFORM_LINUX=1` (Linux)
- `__stdcall=` (Linux only, GCC)
- SIMD: `-msse2 -msse4.1 -mavx2 -mavx512dq -mavx512bw` (x86_64 GCC)