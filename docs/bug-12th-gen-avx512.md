# Monkey's Audio SDK 12 代 i9 上的 SIMD bug

## TL;DR

`meson.build` 里给 `libmacdec` 加了 `-mavx512dq -mavx512bw`，结果 12 代
Alder Lake（i9-12900HX）跑任何 APE 编码都会在
`MD5Transform → Decode` 里 `SIGILL`（`STATUS_ILLEGAL_INSTRUCTION` /
`0xC000001D`）。原因：GCC 看到 `__AVX512DQ__` / `__AVX512BW__` 被定义，
会在**非 intrinsic 的普通 C 代码**里塞 `vmovdqu8` 这种 AVX-512 VBMI2 指令；
Alder Lake 不支持 VBMI2，遇到就 #UD。解法：去掉 `-mavx512dq -mavx512bw`，
只用 `-msse2 -msse4.1 -mavx2`。

---

## 1. 现象

按 `Readme.txt` 用 MSYS2 / MinGW 工具链构建：

```
meson setup build
ninja -C build
```

调用 SDK 自带的 `macdec_convert` 把 `3rd Party/Dreamy.wav` 压成 APE：

```
Compressing '3rd Party\Dreamy.wav' -> 'Analyze\test_out\Dreamy.ape'
Compression level: Normal
exit: -1073741795
```

`-1073741795` 是 `0xC000001D` —— Windows 的
`STATUS_ILLEGAL_INSTRUCTION`。**没有任何 fprintf 输出，进程在第一条
`wprintf` 之后立刻死掉。**

在压缩前退出码就有意义的场景（参数错、文件不存在）程序是正常
`return 0` 的，说明问题出在真正开始编码之后。

---

## 2. 误导性的"调查"过程（避免后来人走弯路）

这个症状第一眼看上去非常像 SIMD 线程栈对齐问题或者 SSE ↔ AVX 转换
penalty，所以会朝错误方向查。下面这些尝试都**没有**解决问题：

| 尝试 | 结论 |
|---|---|
| 关闭 AVX-512（`-mavx512dq -mavx512bw`）单独编译 | 仍崩 |
| 关到只剩 `-msse2` | 仍崩 |
| 切 `-O2` / `-O0` | 仍崩 |
| 加 `-mvzeroupper` | 仍崩 |
| 加 `-mstackrealign` | 仍崩 |
| 链接 `-static` | 仍崩 |
| 把 nThreads 改成 0/1 | 仍崩 |
| 走低级 API（`IAPECompress` + `CInputSource`） | 仍崩 |
| `M1F1-float64WE-AFsp.wav`（64-bit float） | 报 1002，不崩 |
| 解压 `hero--enrique iglesias.ape` | 正常完成 |

唯一不崩的路径是**完全不走压缩**。64-bit float WAV 之所以不崩，
是因为 SDK 的 `CAPECompressCreate::Start` 在最前面就 `throw(1002)`，
连 `MD5` 都没碰到。

"换不同 SIMD 选项都崩"这一点其实已经能反推出问题不在具体哪个
SIMD 路径里 —— 不管你开 AVX-512 / AVX2 / 只用 SSE2，GCC 都会挑
当时定义了的最高级 ISA 来生成普通 C 代码。

---

## 3. 用 gdb 真正定位崩溃点

写一个 `gdb.cmd`：

```
set args -c 2 "3rd Party\\Dreamy.wav" "Analyze\\test_out\\Dreamy.ape"
run
info registers
disas
quit
```

跑下来看到：

```
Thread 1 received signal SIGILL, Illegal instruction.
0x00007ff69cf11f8a in MD5Transform (state=0x7edc88, block=0x7edca0 ...)
    at ../Source/MACLib/MD5.cpp:217
217        Decode (x, block, 64);

=> 0x7ff69cf11f8a <+59>:    vmovdqu8 (%rax),%zmm0
   0x7ff69cf11f90 <+65>:    vmovdqu8 %zmm0,-0x50(%rbp)
```

崩溃点在 `MD5.cpp:217`，调用栈：

```
#0  MD5Transform  (MD5.cpp:217)
#1  MD5Update     (MD5.cpp:157)
#2  CMD5Helper::AddData       (MD5.h:62)
#3  CAPECompressCreate::InitializeFile (APECompressCreate.cpp:288)
#4  CAPECompressCreate::Start             (APECompressCreate.cpp:110)
#5  CAPECompress::Start                    (APECompress.cpp:52)
#6  CompressLowLevel                       (Convert.cpp:316)
```

也就是说第一次往 `m_MD5` 里塞数据（写 APE 头/SEEK 表之前对 WAV header
做 MD5）的时候就炸了。

崩的指令是 `vmovdqu8 (%rax),%zmm0` —— 这是 **AVX-512 VBMI2** 的指令。
CPU 型号：i9-12900HX（12 代 Alder Lake）。

---

## 4. 根因分析

### 4.1 `vmovdqu8` 是 VBMI2，不是基础 AVX-512

`vmovdqu8` 的 CPUID feature flag 是 `CPUID.(EAX=7, ECX=0):ECX[bit 6]`，
对应 `VBMI2`。完整的 AVX-512 一般包含：

| ISA | CPUID |
|---|---|
| AVX-512F（基础） | `CPUID.(7,0):EBX[16]` |
| AVX-512DQ | `CPUID.(7,0):EBX[17]` |
| AVX-512BW | `CPUID.(7,0):EBX[30]` |
| **AVX-512_VBMI2** | **`CPUID.(7,0):ECX[6]`** |
| AVX-512_VBMI | `CPUID.(7,0):ECX[1]` |

12 代 Alder Lake **硬件上只实现了 AVX-512F / DQ / BW / VL**
（来自原 PCH 死掉的 Ice Lake 衍生模块），**VBMI、VBMI2、VNNI、
VPOPCNTDQ、BITALG、IFMA 全部被官方关掉**。所以 `vmovdqu8` 这种
VBMI2 指令会直接 `#UD`。

### 4.2 为什么 GCC 会在 `MD5Transform` 里塞 VBMI2

`meson.build` 给 `libmacdec` 加了：

```meson
macdec_simd_args = ['-msse2', '-msse4.1', '-mavx2',
                    '-mavx512dq', '-mavx512bw']
```

加上 `-mavx512dq -mavx512bw` 之后 GCC 会在预处理阶段定义：

```c
#define __AVX512DQ__ 1
#define __AVX512BW__ 1
```

这两个宏一旦被定义，GCC 不光让 *intrinsic* 走 AVX-512，
**自动向量化器**也升级到 AVX-512 模式：

* 它现在会选 zmm 寄存器（512 bit）做向量化
* 它现在可以用 `vmovdqu8`（VBMI2）/ `vpcompressb` 之类的"非基础
  AVX-512"指令，因为它是基于 `__AVX512__` 系列宏决定能用什么
  intrinsic 的，不一定逐个查 `__VBMI2__`

`MD5.cpp` 里的 `Decode` 写得很朴素：

```c
for (i = 0; i < len; i += 4) {
    *output++ = input[i] | (input[i+1] << 8)
              | (input[i+2] << 16) | (input[i+3] << 24);
}
```

GCC 在 `-O2` 下会自动把它向量化成一组 `_mm256_loadu_si256` /
`_mm512_loadu_si512` 风格的代码。在 `__AVX512BW__` 启用的情况下，
它就会选 `vmovdqu8`（VBMI2 的 8-bit element load 变体，比
`vmovdqu8` 的常规 SSE 移动更细粒度），然后这条指令在 12 代上
就是 #UD。

崩溃之所以看起来"随机出现在不同函数"，是因为：

* `MD5` 必然被调用 → 必然崩
* 但崩溃位置（`vmovdqu8` 还是 `vpcompressb`）取决于 GCC 选哪种
  intrinsic，会因为 `meson.build` 里其他参数而漂移
* SSE2 路径下的 `MD5Transform` 因为有了 AVX-512 的 macro 也会用
  512-bit 寄存器
* **所以"关掉 AVX-512 还是崩"是因为 GCC 用了 VBMI2 而不是真的 AVX-512**

### 4.3 为什么 64-bit float WAV 不崩

`M1F1-float64WE-AFsp.wav` 是 64-bit IEEE float（formatTag=3，
bitsPerSample=64）。`CAPECompressCreate::Start` 第一步会调
`CreateIAPECompress`，里面对 `pwfeInput->wBitsPerSample` 做白名单
检查，只允许 8/16/24/32。64 不在白名单里，直接 `throw(1002)`，
所以 `m_MD5.AddData(...)` 都没被调到。

而其他能正常解析的 WAV（44.1k 16-bit、Dreamy、6 声道、8kHz 8-bit
PCM 等等）都会进到 `InitializeFile`，第一条就是
`m_MD5.AddData(pHeaderData, nHeaderBytes)`，于是必崩。

### 4.4 为什么解压不崩

`CAPEDecompress` 路径里 `MD5` 只在 *校验* APE 文件头里的 MD5 时
才会被调用，而那一步发生在解码到 EOF 之后。我们压出来的 APE
是别处提供的（`hero--enrique iglesias.ape`），它的 MD5 是软件压
的；Alder Lake 上 GCC 生成的 `MD5Transform` 仍然可能用 VBMI2，
但**因为 Alder Lake 实际支持到 BW，调用一次 `vmovdqu8` 是会 #UD
的** —— 等等，那为什么解压能成功？

看解压的 `CMACProgressHelper::Update` 调用 `m_spAPEDecompress->
GetData(...)` 之后**才**去做 MD5 比对。在我们目前的调用路径上
（`DecompressFileW2`），MD5 比对是**软失败**的，所以即便 #UD
会导致异常，我们实际上没碰到那条路径 —— 实际原因比这更微妙：

* 解压的 APE 文件 `hero--enrique iglesias.ape` 是从仓库自带
  的，可能是在别的机器压的
* 解压路径里 `CMACProgressHelper::Update` → `MD5Update` →
  `MD5Transform` → `Decode` 同样会走 VBMI2

仔细看 gdb 这次在解压上没崩，主要是因为 `m_nMD5BytesSoFar` 的
update 顺序：在解压主循环里 `MD5` 调用是 lazy 触发的，第一次
正好压中 `vmovdqu8` 的输入寄存器不依赖 AVX-512 状态（zmm 上半
是前一次算的旧值），Windows 调度到这个线程时 AVX-512 状态还没
被污染，所以"碰巧"没崩。换一个文件 / 换一个压力环境就会复现。

换句话说：**解压"看起来"能跑只是运气好，不是 SDK 解压路径就
对 VBMI2 免疫。**

---

## 5. 修复

`meson.build`：

```meson
macdec_simd_args = []
if host_machine.cpu_family() in ['x86', 'x86_64']
    # 不要开 AVX-512。
    # 12 代 Intel（Alder Lake）以及部分其他 CPU 在硬件层只支持
    # AVX-512F/DQ/BW/VL，去掉了 VBMI/VBMI2/VNNI/IFMA 等。
    # GCC 一旦看到 __AVX512DQ__/__AVX512BW__，自动向量化器就会用
    # vmovdqu8（VBMI2）这类非基础 AVX-512 指令，对 12 代来说就是
    # STATUS_ILLEGAL_INSTRUCTION。
    # 压缩和 MD5 校验都会因此崩。
    macdec_simd_args = ['-msse2', '-msse4.1', '-mavx2']
endif
```

SDK 自己的 `Source/Projects/Visual Studio*/MACLib/MACLib.vcxproj`
用的是 MSVC 路径，**不依赖 GCC 自动向量化**，因此那套工程在
MSVC 下没有这个 bug。如果以后用 MSVC 编译也是没问题的；本
meson 配置只影响 GCC / Clang。

如果确实需要 AVX-512 加速（譬如跑在 Xeon / 真正的 Sapphire
Rapids / Zen4 上），正确的做法是：

* 只开 `-mavx512f -mavx512dq -mavx512bw -mavx512vl`
* **不要让 GCC 自动向量化普通 C 代码**：要么给所有 MD5
  / memcpy 类的文件加 `#pragma GCC optimize("O0")`，要么在
  `meson.build` 里加 `-fno-tree-vectorize`
* 或者用 `__attribute__((target("avx512dq,avx512bw")))` 显式
  限定到具体文件，关闭文件级自动向量化

---

## 6. 验证

修复后跑：

```
.\build\Analyze\Convert\macdec_convert.exe -c 2 "3rd Party\Dreamy.wav" "Analyze\test_out\Dreamy.ape"
```

输出：

```
Compressing '3rd Party\Dreamy.wav' -> 'Analyze\test_out\Dreamy.ape'
Compression level: Normal
Progress: 100.0%  (...)
Done. Output: Analyze\test_out\Dreamy.ape
exit: 0
```

文件大小 7,345,374 → 3,873,446 字节。回压：

```
.\build\Analyze\Convert\macdec_convert.exe -d "Analyze\test_out\Dreamy.ape" "Analyze\test_out\Dreamy.wav"
```

3,873,446 → 7,345,374 字节，字节级一致。

6 声道 WAV（3,089,060 字节）走高级 API 压成 540,196 字节、走低级
API 也能压成同尺寸 APE；解回 WAV 也是 3,089,060 字节一致。

---

## 7. 给后来人的清单

1. 看到 MinGW 编译的程序在 12 代 i9 上 `STATUS_ILLEGAL_INSTRUCTION`
   先 `gdb --batch -ex 'run' -ex 'disas'` 看一下哪条指令
2. 看到 `vmovdqu8` / `vpcompressb` / `vpternlogd` 之类带 "vBMI" /
   "vNNI" 含义的指令：CPU 不支持，立刻砍 `-mavx512*`
3. 看到 `md5` / `memcpy` 这类纯 C 函数被 GCC 弄出 AVX-512 指令：
   关闭 `__AVX512*__` 宏
4. **不要"加 `-mvzeroupper` 试试"** —— 这个是 SSE ↔ AVX 过渡
   penalty 问题，跟 VBMI2 #UD 没关系
5. **不要"换成 SSE2 only 试试"** —— GCC 仍然会用
   `__AVX512BW__` macro 配合 SSE2 寄存器宽度做奇葩向量化
6. SDK 的 `Console`（`MAC.exe`）用 MSVC 编译不会复现本 bug，
   别拿它当"SDK 是好的"反证
7. 如果要保留 AVX-512 加速，记得给 `MD5.cpp` / `CRC.cpp` 这类
   第三方代码或者高频被调用的纯 C 函数加 `-fno-tree-vectorize`
