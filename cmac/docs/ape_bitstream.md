# 原版 APE 比特流层（BitArray / UnBitArray）使用说明 + `@cmac` 迁移建议

> 本文面向 `@cmac/ape_bits` 模块的设计者，分两部分：
>
> - **第一部分**：对照原版 Monkey's Audio SDK（`Source/MACLib/BitArray.*` /
>   `UnBitArray.*`），梳理"比特流"在 APE 编解码中的用途、调用顺序与 API 形态。
> - **第二部分**：结合 `@cmac` **当前真实代码**（注意：`编解码架构文档.md` 与
>   实际实现已经脱钩，本文以 `libs/srcs/*.c` 为准），给出把这一层拆出来并接入的
>   具体建议。
>
> 我们要做的不是 C++→C 的 1:1 翻译，而是把**对外语义**抽出来作为新模块的目标：
> `ape_bitreader_t` / `ape_bitwriter_t` + 一个独立的 `ape_range_coder_state_t`。
> 第一部分钉死"语义契约"，第二部分把它落进 `@cmac` 当前 API。

---

# 第一部分：原版比特流层

## 一、定位：比特流层在整个 APE 中的角色

APE 编解码每一帧的 pipeline 都长这样：

```
PCM ─► [Prepare 阶段：拼装每声道、解码前过滤/预加重]
    ─► [Predictor 阶段：每声道减去预测值，输出残差 int N]
        ─► [Range Coder 阶段：自适应熵编码（这就是比特流做的事）]
            ─► [BitArray：把 range coder 的字节攒到帧缓冲、再加帧尾 finalization]

解码是其镜像：
帧字节 ─► [BitArray/UnBitArray + Range Coder 反向]
       ─► [Predictor 阶段：把残差加回预测]
           ─► [UnPrepare 阶段：拆声道、应用反向 filter]
               ─► PCM
```

比特流层（BitArray + Range Coder）只承担**第 3、4 步**——它不知道样本是什么、不知道
预测系数是什么、不知道有几个声道。它做的就是一件事：**把一串 `int N` 用自适应
range coder 编码成一串比特流**，并在每帧开头和末尾加上 framing 元数据
（CRC + 可选的 special codes + range coder 状态初始化）。

也就是说，比特流层有两条 **强约束**：

1. 它必须**跨帧可重入**：每帧开头要重新初始化 range coder 状态、每帧末尾要把
   range coder 残留清零（`Finalize`）。
2. 它和上层之间通过 `BIT_ARRAY_STATE` / `UNBIT_ARRAY_STATE` 这两个**显式随帧
   携带的 state** 解耦——上层负责 flush，编码器/解码器各自保存一份。

---

## 二、BitArray（编码侧）— `Source/MACLib/BitArray.h/.cpp`

### 2.1 数据结构与成员

```cpp
// BitArray.h
struct RANGE_CODER_STRUCT_COMPRESS {
    uint32 low;          // range coder 当前区间下界
    uint32 range;        // 当前区间长度
    uint32 help;         // 待 follow 的字节数（pending carry）
    uint8  buffer;       // 当前正在构造的字节
    uint8  padding[3];   // 对齐
};

struct BIT_ARRAY_STATE {
    uint32 nKSum;        // K-Sum 自适应参数（影响下一个 pivot 值）
};

class CBitArray {
    uint32* m_paryBitArray;          // 内部缓冲，按 32-bit 字访问
    uint32  m_nBitArrayBytes;        // 当前缓冲字节数（4 的倍数）
    uint32  m_nRefillThreshold;      // 触发扩容的位阈值
    uint32  m_nCurrentBitIndex;      // 当前写入位位置
    RANGE_CODER_STRUCT_COMPRESS m_RangeCoderInfo;
};
```

要点：

- 内部用 `uint32[]` 而不是 `uint8[]`，便于一次写 32 位，little-endian 下用宏
  `PUTC` 把字节散开到正确的字位置（`BitArray.cpp:113-116`）。
- `m_nCurrentBitIndex` 是**位**计数，不是字节——所有读写都按位。
- `m_RangeCoderInfo` 是 **range coder** 的状态，BitArray 把它和位缓冲合在一起。
  也就是说"bit array"这个名字其实暗含了一个嵌入式 range coder——这两层
  在我们的实现里要拆开（详见第三部分 §一）。

### 2.2 公开 API

| API | 作用 |
|-----|------|
| `CBitArray(uint32 nInitialBytes)` | 构造。预分配缓冲，置零；range coder 状态清零。`nInitialBytes` 向上取整到 4 的倍数。 |
| `~CBitArray()` | 释放 `m_paryBitArray`。 |
| `int EncodeUnsignedLong(uint32 n)` | 把 32 位原始值按位写入，不经过 range coder。每帧开头写 CRC / special codes 用的就是这个。 |
| `int EncodeValue(int64 nEncode, BIT_ARRAY_STATE& s)` | **核心**：把一个有符号 int 用自适应 range coder 编码到流里。 |
| `void AdvanceToByteBoundary()` | 把位指针向上对齐到字节边界（用于帧尾的字节对齐）。 |
| `void FlushState(BIT_ARRAY_STATE& s)` | 把 `s.nKSum` 重置为 `(1<<10)*16`（初始 K-sum）。 |
| `void FlushBitArray()` | `AdvanceToByteBoundary()` + range coder 状态置零。**每帧开头调用**。 |
| `void Finalize()` | 把 range coder 残留的低位字节输出，让解码端能识别 EOF。每帧末尾调用。 |
| `void ResetBitArray()` | 把整个缓冲清零、位指针归 0，不重置 range coder 状态。 |
| `unsigned char* GetBitArray()` | 取帧缓冲的字节指针。 |
| `uint32 GetBitArrayBytes()` | 已写入的字节数（按位指针 / 8 取整）。 |

### 2.3 一帧的调用顺序（来自 `APECompressCore.cpp`）

```cpp
// APECompressCore.cpp:84-96, 163-164
m_spBitArray->ResetBitArray();              // 复用缓冲前清零
Prepare(...);                               // 计算 CRC 和 special codes
RETURN_ON_ERROR(m_spBitArray->EncodeUnsignedLong(nCRC));         // 帧头：CRC
if (specialCodes != 0)
    RETURN_ON_ERROR(m_spBitArray->EncodeUnsignedLong(specialCodes)); // 可选

for (每个声道) {
    m_aryPredictors[c]->Flush();
    m_spBitArray->FlushState(m_aryBitArrayStates[c]);  // nKSum = (1<<10)*16
}
m_spBitArray->FlushBitArray();              // ★ Range coder 状态重置

for 每个样本/声道对:
    m_spBitArray->EncodeValue(predictor->CompressValue(...),
                              m_aryBitArrayStates[c]);

m_spBitArray->Finalize();                   // 收尾（输出 EOF 字节）
m_spBitArray->AdvanceToByteBoundary();      // 字节对齐

// 然后调用者取 GetFrameBuffer / GetFrameBytes 把这帧写入 seek table + 文件
```

**`FlushBitArray` 必须在每帧开头调用**——这就是 range coder 的"帧间重置"。
CBitArray 在编码里这么短的一句话其实干了两件事：先把缓冲位对齐到字节、再把
`m_RangeCoderInfo` 全部归零。

### 2.4 `EncodeValue` 的内部算法（要点）

`BitArray.cpp:196-297`，要做的事：

1. 把有符号 `nEncode` 转成无符号 Z 字形：`nEncode > 0 ? 2n-1 : -2n`。
2. 算 pivot：`pivot = max(state.nKSum / 32, 1)`。
3. `overflow = nEncode / pivot`、`base = nEncode % pivot`。
4. 若 `overflow ≥ MODEL_ELEMENTS-1 (=63)`，先发"special overflow"信号再直出 32 位。
5. 把 overflow 用 range coder + `RANGE_TOTAL[nOverflow]` / `RANGE_WIDTH[nOverflow]`
   表编码（自适应部分）。
6. 把 base 用 `range /= pivot` 的纯 range coder 编码（精确部分）；当 pivot 过大
   时切成两段以避免除零。
7. 更新 `state.nKSum`（EMA）：`nKSum += (nEncode+1)/2 - (nKSum+16)>>5`。

`MODEL_ELEMENTS = 64`，表是：

```cpp
// BitArray.cpp:31-32
const uint32 RANGE_TOTAL[64] = {0,19578,36160,...,65535};
const uint32 RANGE_WIDTH[64] = {19578,16582,12257,...,1};
```

这两个表在 `UnBitArray.cpp:24-28` 还有一份 `_2` 后缀的变体，是给**解码端**用的；
两者实际上一样（值相同），是为了在两端独立编译时方便维护。详见 §三。

### 2.5 `EncodeUnsignedLong` 的实现要点（`BitArray.cpp:157-182`）

不经过 range coder，纯按位写 32 位。代码就 4 行逻辑：

```cpp
uint32 nBitArrayIndex = m_nCurrentBitIndex >> 5;
const int nBitIndex   = m_nCurrentBitIndex & 31;
if (nBitIndex == 0)
    m_paryBitArray[nBitArrayIndex] = ConvertU32LE(n);
else {
    m_paryBitArray[nBitArrayIndex]     |= ConvertU32LE(n) >> nBitIndex;
    m_paryBitArray[nBitArrayIndex + 1]  = ConvertU32LE(n) << (32 - nBitIndex);
}
m_nCurrentBitIndex += 32;
```

这是 32 位跨字写入的标准实现。我们写 C 版时直接照搬即可。

### 2.6 扩容（`EnlargeBitArray`）

```cpp
// BitArray.cpp:75-97
nNewBytes = m_nBitArrayBytes / 10 * 12;       // +20%
nNewBytes = nNewBytes / 4 * 4;                 // 4 字节对齐
realloc + memset(新部分置零);
m_nRefillThreshold = m_nBitArrayBytes * 8 - MAX_ELEMENT_BITS - SAFE_ZONE_BITS;
// MAX_ELEMENT_BITS=128, SAFE_ZONE_BITS=32
```

写新值时若 `m_nCurrentBitIndex > m_nRefillThreshold` 就触发扩容。

---

## 三、UnBitArray（解码侧）

### 3.1 类层次

```cpp
// UnBitArrayBase.h
class CUnBitArrayBase {
public:
    enum DECODE_VALUE_METHOD : uint8 {
        DECODE_VALUE_METHOD_UNSIGNED_INT,    // 32 位原值（帧头 CRC / special codes）
        DECODE_VALUE_METHOD_UNSIGNED_RICE,   // 老格式用
        DECODE_VALUE_METHOD_X_BITS           // 老格式用
    };
    virtual ~CUnBitArrayBase();

    virtual int FillBitArray() = 0;
    virtual void GenerateArray(int* pOutputArray, int nElements, intn nBytesRequired) = 0;
    virtual uint32 DecodeValue(DECODE_VALUE_METHOD, int nParam1 = 0);
    virtual void AdvanceToByteBoundary();
    virtual bool EnsureBitsAvailable(uint32 nBits, bool bThrowExceptionOnFailure);
    virtual int64 DecodeValueRange(UNBIT_ARRAY_STATE&) { return 0; }
    virtual void FlushState(UNBIT_ARRAY_STATE&) {}
    virtual void FlushBitArray() {}
    virtual void Finalize() {}

protected:
    virtual uint32 DecodeValueXBits(uint32 nBits);
    inline uint32 DecodeByte();   // 8 位读取 + EnsureBitsAvailable

    uint32  m_nElements, m_nBytes, m_nBits, m_nGoodBytes;
    intn    m_nVersion;
    IAPEIO* m_pIO;
    int64   m_nFurthestReadByte;

    CSmartPtr<uint32> m_spBitArray;
    uint32  m_nCurrentBitIndex;
};

class CUnBitArray : public CUnBitArrayBase {
    CSmartPtr<RangeOverflowTable> m_spRangeTable;
    RANGE_CODER_STRUCT_DECOMPRESS m_RangeCoderInfo;
    // 3990+ 用这个
};
```

- `CUnBitArrayBase` 是**老版本共用的抽象基类**。`UnBitArrayOld.cpp` 和
  `CUnBitArray3891To3989` 也都继承它。我们首版只关心 `CUnBitArray`（3990+）。
- 真正干活的解码逻辑集中在 `CUnBitArray::GenerateArrayRange` + `DecodeValueRange`
  + `DecodeOverflow`（`UnBitArray.cpp`）。

### 3.2 缓冲区管理（`UnBitArrayBase.cpp`）

- 构造时分配 `16384` 字节（`UnBitArray.cpp:20`），按 `m_nCurrentBitIndex >> 5`
  当作"已消耗的字数"。
- `FillBitArray()`（`UnBitArrayBase.cpp:194-235`）做的事：
  1. 算 `nBitArrayIndex = m_nCurrentBitIndex >> 5`（已消耗的字数）
  2. 把剩余未读的字 `memmove` 到缓冲头
  3. 通过 `IAPEIO*` 从磁盘读 `nBytesToRead`，限制不超过 `m_nFurthestReadByte`
  4. 末尾没填到的字**置零**（防止解码时读到垃圾）
  5. 把 `m_nCurrentBitIndex &= 31`（mod 32），因为缓冲被前移了
- `EnsureBitsAvailable(nBits, throwOnFail)`（`UnBitArrayBase.cpp:116-142`）：
  当 `m_nCurrentBitIndex + nBits >= m_nGoodBytes * 8` 时触发 `FillBitArray()`，
  再不够就 throw(1) — 这是 range coder 异常路径。

### 3.3 `DecodeValueXBits`（读 N 位原始值）

`UnBitArrayBase.cpp:144-164`：跨字读 `nBits` 位，处理"高位落在左字、低位落在
右字"的情况。和 `EncodeUnsignedLong` 是镜像。

### 3.4 `DecodeByte`（8 位快速路径）

`UnBitArrayBase.h:78-87` 内联函数。先 `EnsureBitsAvailable(8, true)`，再读一个字节
（`>> (24 - bitOffset)` 取高 8 位）。`range coder` 的 byte refill 就是靠它。

### 3.5 `DecodeValue(METHOD_UNSIGNED_INT)`（帧头字段）

`UnBitArrayBase.cpp:186-192`：

```cpp
uint32 CUnBitArrayBase::DecodeValue(DECODE_VALUE_METHOD m, int) {
    if (m == DECODE_VALUE_METHOD_UNSIGNED_INT)
        return DecodeValueXBits(32);
    return 0;
}
```

CRC 和 special codes 的解码就走这里。

### 3.6 Range decoder 主入口（3990+）

`CUnBitArray::GenerateArrayRange(pOutputArray, nElements)`（`UnBitArray.cpp:232-244`）：

```cpp
UNBIT_ARRAY_STATE st;
FlushState(st);       // k=10, nKSum=(1<<k)*16
FlushBitArray();      // 字节对齐 + 从流里读两个字节初始化 range coder

for (int z = 0; z < nElements; z++)
    pOutputArray[z] = (int)DecodeValueRange(st);

Finalize();           // 跳到下一帧边界
```

### 3.7 `FlushState` / `FlushBitArray` / `Finalize`（`UnBitArray.cpp:205-230`）

- `FlushState`：`k=10, nKSum=(1<<10)*16`
- `FlushBitArray`：
  ```cpp
  AdvanceToByteBoundary();
  DecodeValueXBits(8);                      // skip 一个 dummy byte（编码侧写了）
  m_RangeCoderInfo.buffer = DecodeValueXBits(8);
  m_RangeCoderInfo.low   = m_RangeCoderInfo.buffer >> (8 - EXTRA_BITS); // EXTRA_BITS = 32-2)%8+1 = 7
  m_RangeCoderInfo.range = 1u << EXTRA_BITS;                            // 128
  ```
  **关键点**：解码端 range coder 的初始化字节不是从编码端"读"出来的，而是用
  编码端 Finalize 时留下的那个特殊字节的高 `EXTRA_BITS=7` 位初始化。这是个
  看起来怪但实际精巧的设计——编码端的 `Finalize` 写 4 字节，解码端只需要
  其中第二个字节的高 7 位即可重建 range coder 区间。
- `Finalize`：把 range coder 跳到下一帧字节边界，啥也不读。

### 3.8 `DecodeValueRange`（`UnBitArray.cpp:121-203`）

是 `EncodeValue` 的镜像：

1. `pivot = max(state.nKSum / 32, 1)`
2. `DecodeOverflow(pivot)`：从 `RANGE_TOTAL_2[]` 反查表得 nOverflow，更新 range。
   若 `nOverflow == MODEL_ELEMENTS-1` 再读 32 位直值；若是 `OVERFLOW_SIGNAL`
   就把 `pivot = 32768` 然后递归一次。
3. 解 base：`range /= pivot`，`low / range` → `nBase`，`low %= range`。
   pivot ≥ 2^16 时切两段（和编码端对称）。
4. `value = nBase + nOverflow * pivot`
5. 更新 `state.nKSum`、`state.k`（通过 `K_SUM_MIN_BOUNDARY[]` 表更新 k）
6. 转回有符号：`value & 1 ? (value>>1)+1 : -(value>>1)`

### 3.9 `RangeDecodeFast` 与 `RangeDecodeFastWithUpdate`

- `RangeDecodeFast(nShift)`（`UnBitArray.cpp:35-52`）：**只**做 byte refill，返回
  当前 `low / range`，**不更新** low/range——专门给 `DecodeOverflow` 中查表用。
- `RangeDecodeFastWithUpdate(nShift)`（`UnBitArray.cpp:54-86`）：同上但更新
  `low %= range`；给解 base 用。

### 3.10 `RangeOverflowTable`

`UnBitArrayBase.cpp:75-85`：把 16-bit `RANGE_TOTAL` 索引预计算成 8-bit `overflow`
值，省得每次二分。这是一个 64KB 查表，**解码端独有**——编码端不需要反查。

---

## 四、谁在调用这些 API

### 4.1 编码侧（`APECompressCore.cpp`）

| 调用 | 行号 | 用途 |
|------|------|------|
| `new CBitArray(nDataSize/4*3)` | 21 | 构造；初始大小按"最坏情况 3/4 压缩比" |
| `ResetBitArray()` | 84 | 复用缓冲时清零 |
| `FlushState(state[ch])` | 93 | 每帧开头初始化每声道的 nKSum |
| `FlushBitArray()` | 96 | 每帧开头初始化 range coder |
| `EncodeValue(pred->CompressValue(...), state[ch])` | 121,122,131,138,148,158 | 编码每个残差 |
| `EncodeUnsignedLong(nCRC)` | 191 | 写帧头 CRC |
| `EncodeUnsignedLong(nSpecialCodes)` | 196 | 写帧头 special codes（可选） |
| `Finalize()` | 163 | 帧尾收尾 |
| `AdvanceToByteBoundary()` | 164 | 字节对齐 |
| `GetBitArray()` / `GetBitArrayBytes()` | 172,177 | 取帧缓冲供写文件 |

### 4.2 解码侧（`APEDecompressCore.cpp`）

| 调用 | 行号 | 用途 |
|------|------|------|
| `CreateUnBitArray(...)` | (构造时) | 工厂：按版本选 CUnBitArray / 3891~3989 / Old |
| `StartFrame()` | 385-417 | 每帧开头 |
| `DecodeValue(UNSIGNED_INT)` | 390 | 读帧头 CRC |
| `DecodeValue(UNSIGNED_INT)` | 399 | 读帧头 special codes（如果 CRC 高位有标记） |
| `FlushState(state[ch])` | 412 | 初始化每声道 nKSum + k |
| `FlushBitArray()` | 415 | range coder 初始化（读 dummy + buffer 字节） |
| `DecodeValueRange(state[ch])` | 286,310,322,323,338,339,363 | 读每个残差 |
| `EndFrame()` | 419-432 | 每帧末尾 |
| `Finalize()` | 422 | 跳过 range coder 残留到下帧边界 |
| `FillAndResetBitArray(0, nSkipBytes*8)` | 256 | seek 时重定位位指针 |

`StartFrame` / `EndFrame` 是解码侧的"帧间 wrapper"，对应编码侧的
`FlushBitArray + Finalize`。这两对必须语义对称，否则 roundtrip 直接挂。

### 4.3 版本分发（`UnBitArrayBase.cpp:21-70`）

`CreateUnBitArray` 是工厂函数，按 MAC 版本号选择具体实现：

- `< 3900` → `CUnBitArrayOld`（rice 编码）
- `3900-3989` → `CUnBitArray3891To3989`（range coder，但 `RANGE_TOTAL_1`）
- `>= 3990` → `CUnBitArray`（range coder，`RANGE_TOTAL_2`）

我们首版只实现 3990+，把老格式当 `MAC_ERROR_INVALID_INPUT_FILE`。

---

# 第二部分：迁移到 `@cmac` 的具体建议

> 这一部分**以 `@cmac` 当前真实代码为准**（不是 `编解码架构文档.md`——那份
> 文档描述的 `codec_orchestrator_t` 在当前代码里已经不存在了）。以下行号
> 都指向 `libs/srcs/*.c`。

## 一、与现有 API 的契合点

### 1.1 当前代码已经提供的基础设施

| 我们需要的 | `@cmac` 现成方案 | 出处 |
|-----------|----------------|------|
| 分配器（malloc/realloc/free + 可选对齐） | `def_alloc` + `mac_malloc/mac_realloc/mac_free/mac_align_*` | `libs/srcs/misc.c:158-202` |
| 自定义分配器接口 | `mac_misc_set_allocator` | `libs/cmac.h:48` |
| 错误对象 + 错误域 | `mac_error_t` + `mac_error_domain_e` + `MAC_ERROR_DOMAIN_*` | `libs/cmac.h:60-93` |
| 错误初始化/传播/释放 | `mac_error_init/propagate/free` | `libs/srcs/misc.c:206-278` |
| 日志（含 LIKELY/UNLIKELY 宏） | `misc_log` + `MAC_LIKELY/UNLIKELY` | `libs/srcs/misc.h:129`, `libs/srcs/misc.c:311` |
| 字节缓冲（PCMWAVE/ADPCM blob 都靠它） | `c_byte_array_t` + `c_byte_array_append/steal` | `comm/cter.h:75-101` |
| 类型化返回 (bool + mac_error_t**) | `mac_return_error_if_fail/true` 宏 | `libs/srcs/codec.c:10-13` 等 |
| `__stdcall` ABI | `MAC_API` | `libs/cmac.h:10-12` |
| CPU 检测 (SSE4.2/AVX2/AVX512-VBMI2) | CMake `MAC_HAVE_SSE42_SUPPORT`/`MAC_HAVE_AVX2_SUPPORT`/`MAC_HAVE_AVX512_SUPPORT` | `CMakeLists.txt:14-51` |
| 析构约定（`xxx_new`/`xxx_free` 或 `init`/`destroy`） | 已统一 | `design.md:9-30` |

**结论**：我们要做的是**纯新增一个模块**，不需要触动 `cmac.h`、`misc.c/h`、
`codec.c/h` 的任何东西。`ape_bits.c` 只需要 `#include "inner.h"` 就能拿到
`mac_malloc` 全家桶、`MAC_LIKELY/UNLIKELY`、`mac_error_init`，剩下的纯算法。

### 1.2 一个重要事实：当前 codec 路径**没有线程池**

`libs/srcs/encoder.c` 和 `libs/srcs/decoder.c` 的工作全部在调用线程上做：

- `mac_encoder_submit_frames` → `enc->submit` → `mac_encoder_push_submit_blocks_working` → **`adpcm_encode_block_ex` 在调用线程同步执行**（`encoder.c:147-170`）
- `mac_decoder_submit_frames` → `dec->submit` → `mac_decoder_push_submit_blocks_working` → **`adpcm_decode_block_ex` 在调用线程同步执行**（`decoder.c:147-184`）

`misc_orchestrator_t` 存在（`misc.c:378-538`），但 encoder/decoder 当前**没用到它**。
这跟 `ape_migration.md` 描述的"`codec_orchestrator_t` + inflight 任务模型"以及
`编解码架构文档.md` 描述的"`encode_task_payload_t`/`decode_task_payload_t`"
完全不同——这两份文档都是上一版的设计，已经被推翻。

**这意味着**：

- `ape_bits` 不需要考虑线程安全。`ape_bitreader_t`/`ape_bitwriter_t` 都是
  **单线程**对象（每帧一个）。
- `ape_range_coder_state_t` 也单线程——帧开头 init、帧末尾 finalize。
- APE 帧编码/解码的"任务"仍然走同步 push/pull 路径（详见下文 §三）。

### 1.3 错误码与原版不是一对一

`cmac.h:60-74` 的错误枚举与 `ape_migration.md` 写的不同，需要对齐：

| 原版 | `@cmac` 现状 | 我们用 |
|------|-------------|-------|
| `MAC_DECODER_NEED_MORE_DATA` | `MAC_NEED_MORE_DATA` | `MAC_NEED_MORE_DATA` |
| `MAC_ASYNC_STATE_PENDING` | **不存在** | n/a（已无异步路径） |
| `MAC_ERR_DECOMPRESSING_FRAME` | `MAC_ERROR_DECODER_FRAME` | `MAC_ERROR_DECODER_FRAME` |
| `MAC_ERR_INPUT_FILE_UNSUPPORTED_CHANNEL_COUNT` | 无 | 复用 `MAC_ERROR_INVALID_INPUT_FILE` |
| `MAC_ERR_INVALID_CHECKSUM` | 无 | 复用 `MAC_ERROR_INVALID_INPUT_FILE` |
| `MAC_ERR_UNSUPPORTED_FILE_TYPE` | 无 | 复用 `MAC_ERROR_INVALID_INPUT_FILE` |

`codec_task_finish` / `orchestrator_fail` 那一套异常路径都不存在了，所以
range coder 异常就用 `MAC_ERROR_DECODER_FRAME` 上抛，由 `decoder.c` 的
`mac_set_error_and_return` 负责。

### 1.4 错误域也要新增一个

`mac_error_domain_e`（`cmac.h:76-84`）目前有 `GLOBAL/CODEC/DECODE/ENCODE/WAVE/ORCH`，
没有"APE"专属。新模块用以下策略：

- `ape_format` 解析头/尾/seek table 失败 → `MAC_ERROR_DOMAIN_DECODE`（解码侧）
  或 `MAC_ERROR_DOMAIN_ENCODE`（编码侧），靠调用方上下文区分
- `ape_bits` / `ape_range_coder` 自身极少出错（除内存），出错了基本就是
  `MAC_ERROR_INSUFFICIENT_MEMORY` 或调用方传错参数 → `MAC_ERROR_DOMAIN_GLOBAL`

> 注意：现有 `ape_migration.md` §三里建议加 `MAC_ERROR_DOMAIN_APE`。
> 我们**不建议**新加域——`decode`/`encode` 已经能覆盖；新增域会改公共 API
> 形状，违背 `ape_migration.md §1.1` 的"API 不动"原则。

---

## 二、`ape_bits` 的具体形态

### 2.1 模块拆分

按 `ape_migration.md §三 Step 1` 的拆分，但落到 `@cmac` 的命名约定上：

```
libs/srcs/
├── ape_bits.h        # 裸 bit I/O + CRC32（对外公开）
├── ape_bits.c
├── ape_range_coder.h # 自适应 range coder（无字节缓冲，纯算法）
└── ape_range_coder.c
```

注：`ape_format` 是另一个模块（头/尾/seek table），不在本文范围内。

### 2.2 命名与约定

- 构造/析构用 `xxx_new`/`xxx_free`（设计文档 §20 强制约定）
- 不持有 `pthread_*` / `atomic_*`——单线程
- 用 `MAC_API` 标注公开符号（虽然 `ape_bits` 是库内模块不是公共 API，但
  保持一致方便后续抽出）
- 用 `MAC_LIKELY/UNLIKELY`（来自 `libs/srcs/inner.h`）

### 2.3 `ape_bits.h` 接口设计

```c
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "cmac.h"

typedef struct ape_bitreader ape_bitreader_t;
typedef struct ape_bitwriter ape_bitwriter_t;

/* ===== reader ===== */
ape_bitreader_t* MAC_API ape_bitreader_new(const uint8_t* bytes, size_t len);
void             MAC_API ape_bitreader_free(ape_bitreader_t* r);

/* 读 n_bits 位原始值；n_bits ∈ [1,32]；MSB-first */
uint32_t ape_bitreader_read_bits(ape_bitreader_t* r, uint32_t n_bits);

/* 读一个字节（8 位）—— range coder byte refill 用 */
uint32_t ape_bitreader_read_byte(ape_bitreader_t* r);

/* 把位指针向上对齐到字节边界 */
void     ape_bitreader_align_to_byte(ape_bitreader_t* r);

/* 位不足时返回 false；解码端 range coder 用此判定 EOF/损坏 */
bool     ape_bitreader_eof(const ape_bitreader_t* r);
size_t   ape_bitreader_consumed_bytes(const ape_bitreader_t* r);

/* ===== writer ===== */
ape_bitwriter_t* ape_bitwriter_new(size_t initial_bytes);

/* take_buffer=true 时 *out_bytes 接管内部缓冲，调用方用 mac_free 释放 */
void     ape_bitwriter_free(ape_bitwriter_t* w, bool take_buffer,
                            uint8_t** out_bytes, size_t* out_len);

int      ape_bitwriter_write_bits(ape_bitwriter_t* w, uint32_t v, uint32_t n_bits);
int      ape_bitwriter_write_byte(ape_bitwriter_t* w, uint8_t v);
void     ape_bitwriter_align_to_byte(ape_bitwriter_t* w);

size_t   ape_bitwriter_byte_count(const ape_bitwriter_t* w);
uint8_t* ape_bitwriter_peek(const ape_bitwriter_t* w, size_t* out_len);

/* ===== CRC ===== */
/* 多项式 0x04C11DB7，init=0xFFFFFFFF，final_xor=0xFFFFFFFF，与 MAC SDK 一致 */
uint32_t ape_crc32(const uint8_t* buf, size_t len);
uint32_t ape_crc32_update(uint32_t crc, const uint8_t* buf, size_t len);
```

### 2.4 `ape_range_coder.h` 接口设计

```c
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ape_bits.h"

/* 解码侧多一个 k，编码侧忽略 */
typedef struct ape_k_state {
    uint32_t nKSum;
    uint32_t k;       /* 仅解码侧使用 */
} ape_k_state_t;

typedef struct ape_rc_enc ape_rc_enc_t;       /* 编码端 range coder */
typedef struct ape_rc_dec ape_rc_dec_t;       /* 解码端 range coder */

/* ===== encoder ===== */
ape_rc_enc_t* ape_rc_enc_new(void);
void          ape_rc_enc_free(ape_rc_enc_t* e);

/* 每帧开头调用：writer 位指针应对齐到字节 */
void ape_rc_enc_begin_frame(ape_rc_enc_t* e, ape_k_state_t* k,
                            ape_bitwriter_t* w);

/* 写一个有符号 int（Z 字形 + 自适应范围编码） */
int ape_rc_enc_encode_value(ape_rc_enc_t* e, ape_k_state_t* k,
                            ape_bitwriter_t* w, int64_t value);

/* 写一个 32-bit 原值（CRC / special codes） */
int ape_rc_enc_write_u32(ape_rc_enc_t* e, ape_bitwriter_t* w, uint32_t v);

/* 每帧末尾调用 */
void ape_rc_enc_end_frame(ape_rc_enc_t* e, ape_bitwriter_t* w);

/* ===== decoder ===== */
ape_rc_dec_t* ape_rc_dec_new(void);
void          ape_rc_dec_free(ape_rc_dec_t* d);

/* 每帧开头：先 ape_bitreader_align_to_byte，再 ape_rc_dec_begin_frame */
void ape_rc_dec_begin_frame(ape_rc_dec_t* d, ape_k_state_t* k,
                            ape_bitreader_t* r);

/* 读一个有符号 int */
int64_t ape_rc_dec_decode_value(ape_rc_dec_t* d, ape_k_state_t* k,
                                ape_bitreader_t* r);

/* 读一个 32-bit 原值 */
uint32_t ape_rc_dec_read_u32(ape_rc_dec_t* d, ape_bitreader_t* r);

/* 每帧末尾：跳过 range coder 残留到下帧边界 */
void ape_rc_dec_end_frame(ape_rc_dec_t* d, ape_bitreader_t* r);

/* 流不可信时设错误；下次读返回 0 */
bool ape_rc_dec_got_error(const ape_rc_dec_t* d);
```

### 2.5 与 `mac_error_t**` 的集成

`ape_bits` / `ape_range_coder` **不**直接产 `mac_error_t`——按照
`@cmac` 现有约定，**底层模块不持有 error 上下文**：

- `malloc` 失败 → 返回 `NULL`；调用方负责判空 + `mac_set_error`
- 读溢出 / range coder 异常 → `ape_rc_dec_got_error()` 置位，调用方在
  `decoder.c` 里统一 `mac_error_init(err, MAC_ERROR_DOMAIN_DECODE,
  MAC_ERROR_DECODER_FRAME, ...)`

这是和原 MAC SDK 不同的设计选择——原版用 `throw(1)`/`ERROR_INVALID_INPUT_FILE`
等传出去。我们用返回值 + 错误标志更贴合 `@cmac` 的 `mac_return_error_if_xxx`
宏族。

---

## 三、与 `decoder.c` / `encoder.c` 的衔接

### 3.1 当前单帧循环（以 encoder 为例）

`encoder.c:147-170` 的核心循环：

```c
for (uint32_t i = 0; i < blocks; i++) {
    size_t wrote = enc->cfg.storage_block_align;
    adpcm_encode_block_ex(enc->adpcm, enc->buff, &wrote, curr, ...);
    c_byte_array_append(enc->sink, enc->buff, (uint32_t)wrote);
    enc->frames += enc->cfg.samples_per_block;
    curr += enc->cfg.samples_per_block * enc->cfg.pcm_format.channels;
}
```

**单帧 = 1 个 ADPCM block（505 个样本）**。迁移到 APE 后单帧 = 1 个 APE frame
（典型 73728 个样本）。

### 3.2 替换为 APE 后的单帧循环（伪代码）

**编码侧**（替换 `encoder.c:147-170` 的内层 `for`）：

```c
static bool mac_encoder_push_submit_ape_frame(
    mac_encoder_t* enc,
    ape_encoder_state_t* ape,    // 新增成员：每 encoder 一份 range coder state
    const int16_t* pcm, uint32_t pcm_frames,   // pcm_frames = frame_samples
    mac_error_t** err)
{
    // 1. predictor：把 PCM 转成残差（ape_predict.h）
    ape_predictor_t* pred = ape->predictor;
    int64_t* residuals = ape->residual_buf;
    ape_predictor_encode(pred, residuals, pcm, pcm_frames, enc->cfg.pcm_format.channels);

    // 2. range coder：把残差写入 enc->buff
    ape_bitwriter_t* w = ape_bitwriter_new(pcm_frames * enc->cfg.pcm_format.channels * 4);
    ape_rc_enc_begin_frame(ape->rc_enc, &ape->k_state, w);
    ape_rc_enc_write_u32(ape->rc_enc, w, ape->frame_crc);     // 头：CRC
    if (ape->frame_special)
        ape_rc_enc_write_u32(ape->rc_enc, w, ape->frame_special);

    for (uint32_t i = 0; i < pcm_frames; i++)
        for (uint16_t c = 0; c < enc->cfg.pcm_format.channels; c++)
            ape_rc_enc_encode_value(ape->rc_enc, &ape->k_states[c], w, residuals[i*ch+c]);

    ape_rc_enc_end_frame(ape->rc_enc, w);
    ape_bitwriter_align_to_byte(w);

    // 3. 取结果，append 到 sink
    size_t wrote;
    uint8_t* out;
    ape_bitwriter_free(w, true, &out, &wrote);
    c_byte_array_append(enc->sink, out, (uint32_t)wrote);
    mac_free(out);
    return true;
}
```

**解码侧**（替换 `decoder.c:147-184` 的内层 `while`）：

```c
while (consumed + ape_frame_size <= *bytes) {
    ape_bitreader_t* r = ape_bitreader_new(curr, ape_frame_size);
    ape_rc_dec_begin_frame(ape->rc_dec, &ape->k_state, r);
    uint32_t stored_crc = ape_rc_dec_read_u32(ape->rc_dec, r);
    /* (special codes 略) */

    int64_t* residuals = ape->residual_buf;
    for (uint32_t i = 0; i < frame_samples; i++)
        for (uint16_t c = 0; c < channels; c++)
            residuals[i*ch+c] = ape_rc_dec_decode_value(ape->rc_dec, &ape->k_states[c], r);

    if (ape_rc_dec_got_error(ape->rc_dec)) {
        ape_bitreader_free(r);
        mac_set_error_and_return(err, MAC_ERROR_DECODER_FRAME, false);
    }
    ape_rc_dec_end_frame(ape->rc_dec, r);

    // 校验 CRC（可选，ape_migration §11.5 提到 fast 级别 max_err < 200）
    uint32_t actual_crc = ape_crc32(dec->buff, produced);
    if (actual_crc != stored_crc) { /* 仅 high+ 级别强校验 */ }

    // predictor 反向：残差 → PCM
    ape_predictor_decode(pred, dec->buff, residuals, frame_samples, channels);

    c_byte_array_append(dec->sink, dec->buff, produced);
    consumed += ape_frame_size;
    curr += ape_frame_size;
}
```

### 3.3 `ape_encoder_state_t` / `ape_decoder_state_t` 的归属

APE 的 range coder state 是**每帧 reset** 的（`FlushState`/`FlushBitArray`），
所以**不能**长期挂在 `mac_encoder_t` 上作为一份——但**可以**挂在上面，因为每帧
开头都重新 init。每编码器持有：

```c
// 在 mac_encoder_t 里新增
struct ape_encoder_state {
    ape_rc_enc_t*      rc;
    ape_k_state_t      k_states[APE_MAXIMUM_CHANNELS];
    ape_predictor_t*   predictor[APE_MAXIMUM_CHANNELS];
    int64_t*           residual_buf;
    uint32_t           frame_samples;
    // ... 视具体 predictor/filter 需要加字段
} ape;
```

每解码器一份镜像。注意：

- **范围 coder state 在 `ape_k_state_t` 里**——这是 per-channel 的。
  `ape_rc_enc_t` / `ape_rc_dec_t` 里**只**放 low/range/help/buffer 这种"算法
  内部寄存器"，不沾通道。
- `residual_buf` 容量 = `frame_samples * channels`。
- `frame_samples` 来自 `ape_format_t`（下一模块）；首版固定 73728。

### 3.4 `mac_encoder_finish` / `mac_decoder_finish` 的尾部

ape_migration.md §三 Step 3.4 已经说清楚：

```c
// mac_encoder_finish 末尾
ape_format_t fmt = ape_format_build_header(&enc->ape);
c_byte_array_t* blob = c_byte_array_new();
ape_format_write_header(&fmt, blob);
c_byte_array_append(blob, enc->sink->data, enc->sink->len);   // 各帧字节
ape_format_write_seek_table(&enc->seek_table, blob);
ape_format_write_footer(blob);
*output = c_byte_array_steal(blob, bytes);
```

这一段全部发生在调用线程上，**不**走线程池。

### 3.5 不需要触碰的东西

| 文件 | 是否要改 | 原因 |
|------|---------|------|
| `comm/cter.{c,h}` | 否 | 容器已够用 |
| `libs/cmac.h` | 否 | 公共 API 保持不动 |
| `libs/srcs/misc.{c,h}` | 否 | 已经提供我们需要的宏/分配器/日志 |
| `libs/srcs/codec.{c,h}` | 否 | 当前只是 ring buffer，不依赖 codec 调度 |
| `tools/covert.c` / `player.c` | 仅文案/后缀 | 见 `ape_migration.md §三 Step 6` |
| `CMakeLists.txt` / `meson.build` | 加 `srcs/ape_*.c` 到 glob | 见下文 §五 |

---

## 四、关键实现要点

### 4.1 位序：MSB-first

原版宏 `PUTC` 把字节写到**高位**（`BitArray.cpp:113-116`）。`ape_bitwriter_t`
要保留这个约定——编码端 Finalize 时写的 4 字节、解码端 FlushBitArray 时读的
2 字节，都依赖这个位序。

### 4.2 跨字读写

`EncodeUnsignedLong`（32 位原值落到非对齐位置）要拆成左字高位 + 右字低位两段
（`BitArray.cpp:170-177`）。`DecodeValueXBits` 同理
（`UnBitArrayBase.cpp:144-164`）。little-endian 下：

```c
static uint32_t rd_u32_le(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8)
         | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
```

直接照搬 `@cmac` 里 `misc_wave_rd_u32_le`（`encoder.c:67-70`）的写法。

### 4.3 AdvanceToByteBoundary 方向

编码端是**向上对齐**：`(bit_idx + 7) & ~7`，等效 `bit_idx += (8 - bit_idx%8)%8`。
原版 `BitArray.cpp:188-191` 的 while 循环等价。

### 4.4 解码侧 dummy byte

编码端 `FlushBitArray` 不写 dummy；**解码端必须读一个 8-bit 丢弃**
（`UnBitArray.cpp:214`）。这是为了对称——编码端 Finalize 时写 4 字节，
第 1 字节是缓冲填充，第 2 字节的高 7 位是 range coder 初始码字。

### 4.5 FlushState 初值

- 编码侧 / 解码侧都用：`nKSum = (1<<10)*16 = 16384`
- 解码侧还要：`k = 10`（`UnBitArray.cpp:206-209`）

### 4.6 K_SUM_MIN_BOUNDARY

只在解码侧更新 `k`（`UnBitArray.cpp:7`），编码侧不需要。`ape_k_state_t` 的
`k` 字段对编码侧忽略。

### 4.7 OVERFLOW_SIGNAL / OVERFLOW_PIVOT_VALUE

- `OVERFLOW_SIGNAL = 1`
- `OVERFLOW_PIVOT_VALUE = 32768`

当 `nOverflow == MODEL_ELEMENTS-1` 时编码端用 32 位直出；如果这 32 位恰好
等于 1，就表示"真正的 pivot 已经被 32768 替换、重做一次"。**务必保留**，
否则小 pivot 大值会乱码。

### 4.8 CRC32 多项式

`0x04C11DB7`，init = `0xFFFFFFFF`，final_xor = `0xFFFFFFFF`。和 zlib 的
`crc32()` 字节级一致（**前提是输入输出长度都 < 4GB**，超出后 zlib 会切换到
`crc32_z`）。`ape_crc32` 自己实现一份 ~200 行的查表法即可。

### 4.9 大小端

只支持 little-endian。`@cmac` 的 `misc_wave_rd_*_le` 已经硬编码小端，我们
沿用即可。

### 4.10 错误恢复

range coder 一旦 `range == 0`（即解码遇到损坏数据），原版 `throw(1)`。
在 `@cmac` 我们用 `ape_rc_dec_got_error(d) == true` 表示此状态，调用方在
`decoder.c` 的 working 状态机里发现后 `mac_set_error_and_return(err,
MAC_ERROR_DECODER_FRAME, false)`。

---

## 五、构建系统改动

### 5.1 CMake（`libs/CMakeLists.txt`）

当前：

```cmake
file(GLOB SRCS_LIBS "./srcs/*.c" "./comm/*.c")
add_library(cmac ${SRCS_LIBS} ${SRCS_COMM})
target_compile_definitions(cmac PRIVATE ${ARGS} MAC_TEST_APE)
```

新增 `ape_bits.c` / `ape_range_coder.c` 后会自动被 glob 捕获，**无需修改**。
但需要确认：

- `MAC_TEST_APE` 当前把整个 `encoder.c`/`decoder.c` 包起来
  （`encoder.c:1`、`decoder.c:1`），新增的 `ape_*.c` 也要走这个宏
- 注释里说的"`file(GLOB "./srcs/*.c")`"——glob 已经覆盖新文件

### 5.2 Meson（`meson.build`）

需要手动列出新文件：

```meson
maclite_lib = static_library(
    'maclite',
    sources: files(
        'srcs/ape_bits.c',
        'srcs/ape_range_coder.c',
        # ... 其他文件
    ),
    ...
)
```

具体行号要等读 `meson.build` 后再定。**这里只是个占位提醒**，不是最终 patch。

### 5.3 SIMD 调度

`ape_migration.md §三 Step 4` 提到的：

- range coder 字节拷贝 / CRC32 / predictor 内积 → SSE4.2/AVX2
- filter 32-bit 卷积 → AVX2
- range coder 字面量位打包 → AVX512-VBMI2（`vpshrdw`）

**L1 阶段先不上 SIMD**——纯 C 实现先跑通单测，SIMD 作为后续 PR 加进来。
CMake `MAC_HAVE_*_SUPPORT` 缓存值已存在（`CMakeLists.txt:14-51`），后续用
`#ifdef MAC_HAVE_SSE42_SUPPORT` 之类切换。

### 5.4 不要为 24bit 写补救路径

`design.md:6` 已明确"移除 24bit 补救路径"。`set_format` 校验时只接受 16/32
位（含 IEEE float 视作 32）；CRC 计算也只走这两个位深。

---

## 六、L1 单元测试入口

参考 `ape_migration.md §11.4`。建议落盘到 `libs/srcs/test_ape_bits.c`
（与 L2/L3 解耦，先不上 meson 测试子项目）：

1. **bitwriter+bitreader roundtrip**：随机 32-bit 段、跨字边界、未对齐起点
2. **align_to_byte**：连续写若干位后 align，读出来位指针应是 8 的倍数
3. **crc32**：与 zlib `crc32()` 同输入同输出
4. **完整 range coder roundtrip**：随机 int64 序列 → encode → finalize →
   取字节流 → init + flush_dec → decode → 必须字节级一致（**这是 L1 里
   最重要的一条**，保证我们 range coder 实现对了）
5. **整帧 roundtrip**：CRC + special codes（带/不带） + 100 个残差 +
   finalize，验证解码端能读回 CRC 并比对通过

测试函数用 `static` + `assert` 即可，先不接 `meson test`。后续 L2/L3 再
建 `tests/ape/` 子目录。

---

## 七、相关文件速查（迁移后）

| 原版文件 | 在新项目里的归宿 |
|---------|------------------|
| `Source/MACLib/BitArray.h` | `libs/srcs/ape_bits.h`（拆分后保留 API 文档） |
| `Source/MACLib/BitArray.cpp` | `libs/srcs/ape_bits.c` + `libs/srcs/ape_range_coder.c`（按 §二拆分） |
| `Source/MACLib/UnBitArrayBase.h` | `libs/srcs/ape_range_coder.h`（基类相关代码下沉到 reader/writer） |
| `Source/MACLib/UnBitArrayBase.cpp` | `libs/srcs/ape_range_coder.c`（解码侧 RANGE_TOTAL_2 + RangeOverflowTable） |
| `Source/MACLib/UnBitArray.h` | （不需要——我们只支持 3990+） |
| `Source/MACLib/UnBitArray.cpp` | `libs/srcs/ape_range_coder.c`（解码算法实现） |
| `Source/MACLib/Old/UnBitArrayOld.{h,cpp}` | **不移植**：老格式首版拒绝 |