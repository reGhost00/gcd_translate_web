# maclite 构建问题与解决方法

本文档记录在为 `mac_1318/lite` 库新增 C++ 翻译单元（具体来说就是
`mac_1318/lite/player/player_gui.cpp`）时遇到的链接/编译错误，分析根因，
给出当前采用的解决方案以及几个推荐的更彻底方案。

---

## 1. 现象

`mac_1318/lite` 库原本只被 `player_mixer.c` / `player_pull.c` 这两个
**C** 翻译单元使用，构建一直正常。

新增 C++ 源（`player_gui.cpp`）并把 `maclite` 静态库作为依赖之后，
**maclite 库自身** 在 C++ 编译模式下开始报 `redefinition of 'IAPEInfo'`、
`redefinition of 'IAPEIO'`、`redefinition of default argument` 等错误，
部分 `.cpp` 通过、部分失败（`APEDecompressCore.cpp`、`APEInfo.cpp`、
`maclite_core.cpp` 等），最终静态库没有 link 成功。

完整错误样例：

```
D:/dev/C/decoders/mac_1318/lite/maclite/Source/MACLib/MACLib.h:110:7:
  error: redefinition of 'IAPEProgressCallback'
D:/dev/C/decoders/mac_1318/lite/maclite/Shared/MACLib.h:110:7:
  note: previous definition is here
```

---

## 2. 根因分析

### 2.1 头文件目录布局

`maclite` 的头文件同时存在于两个目录：

```
mac_1318/lite/maclite/Shared/        # 公共头（公开给库外使用）
mac_1318/lite/maclite/Source/Shared/ # 内部实现头（与 Source/MACLib 配套）
mac_1318/lite/maclite/Source/MACLib/ # 内部实现头
```

许多头文件（`All.h`、`CharacterHelper.h`、`IAPEIO.h`、`IAPETag.h`、
`MACLib.h`、`NoWindows.h`、`SmartPtr.h`、`Version.h`、`Warnings.h`、
`WindowsEnvironment.h`）在 `Shared/` 和 `Source/Shared/` 各放了一份，
**内容完全相同**。这原本是为了兼容不同子目录源文件的相对 include 写法
（比如 `Source/MACLib/APECompress.cpp` 直接 `#include "All.h"`）。

而 `Source/MACLib/MACLib.h` 是 `Source/MACLib/` 自己独有的，没有副本。

### 2.2 原本的 CMakeLists 把三条路径都加进 `PRIVATE` include：

```cmake
target_include_directories(maclite PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/Shared
  ${CMAKE_CURRENT_SOURCE_DIR}/Source/Shared
  ${CMAKE_CURRENT_SOURCE_DIR}/Source/MACLib
)
```

### 2.3 C 编译下为何不报错

C 编译器对 `class IAPEInfo;`、`class IAPEIO;` 这种 C++ 写法
**不解析** `class` 关键字（按标识符处理），所以"重复声明"在 C 模式下
**合法**。`player_mixer.c` / `player_pull.c` 因此一直 OK。

### 2.4 C++ 编译下为何报错

clang 在 C++ 模式下严格按照 C++ 语义解析，两个不同物理路径的
`MACLib.h` 都会被展开为完整的 class 定义，第二次进入作用域时报
`redefinition`。错误的核心是**两个文件被当成不同的翻译单元输入**，导致
`#pragma once` 失效（clang 的 `#pragma once` 是基于规范化的真实文件系统
路径判定的，Windows 上两个不同前缀的路径在规范化后也不会合并）。

`Source/Shared/IAPEIO.h` 和 `Shared/IAPEIO.h` 内容相同、头保护
`#pragma once` 也都写了，但因为物理路径不同，clang 仍然认为它们是
两个不同文件。

### 2.5 另一个隐藏问题：`IAPETag.h` 只在 `Shared/`

`Shared/` 这一层不是 100% 冗余——`IAPETag.h` **只** 出现在 `Shared/`，
不在 `Source/Shared/`。`Source/MACLib/APETag.h` 内部需要 include
`IAPETag.h`，所以 include 路径里必须能查到 `IAPETag.h`。

把 `Shared/` 路径整个从 `PRIVATE include` 拿掉后，`APETag.h` 就找不到
`IAPETag.h`，编译会报 `fatal error: 'IAPETag.h' file not found`。

---

## 3. 当前采用的解决方法

只动 `mac_1318/lite/maclite/CMakeLists.txt`，**不动任何 `.h` / `.cpp`**：

1. 从 maclite 的 `PRIVATE` include 里**移除** `${CMAKE_CURRENT_SOURCE_DIR}/Shared`。
2. 把缺失的 `IAPETag.h` 从 `Shared/` **复制一份**到 `Source/Shared/`（这是
   新增文件，不是修改原文件）。
3. 这样 maclite 库的 `PRIVATE` include 只剩两条：
   - `Source/Shared/`（包含原本在 `Source/Shared/` 和 `Shared/` 里的所有头）
   - `Source/MACLib/`（包含 `MACLib.h`、`APETag.h` 等只在 `Source/MACLib/` 里的头）
4. 由于 `Source/Shared/` 里的头文件物理路径统一，`#pragma once` 正常工作；
   C++ 模式下不再出现 `redefinition`。

具体改动：

`mac_1318/lite/maclite/CMakeLists.txt`:

```cmake
target_compile_definitions(maclite PRIVATE ${MACLITE_DEFINES})
target_include_directories(maclite
  PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
  PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/Source/Shared
    ${CMAKE_CURRENT_SOURCE_DIR}/Source/MACLib
)
```

新增文件（仅 1 个，由 `Shared/IAPETag.h` 拷贝而来）：

```
mac_1318/lite/maclite/Source/Shared/IAPETag.h
```

该文件**与** `Shared/IAPETag.h` **完全一致**，是 `Shared/` 那层冗余副本
的物理合并。

### 验证结果

```text
$ cmake --build build --target maclite
[1/33] Building CXX object .../maclite.dir/Source/Shared/BufferIO.cpp.obj
...
[32/33] Linking CXX static library .../libmaclite.a
[33/33] (no work to do)

$ cmake --build build --target maclite-player-gui
[1/2] Building CXX object .../player_gui.cpp.obj
[2/2] Linking CXX executable .../player_gui.exe
```

---

## 4. 推荐的更彻底的解决方法

当前方法是**最小变更**，但留下了 `Shared/` 整层冗余目录。下游如果还要
继续往 maclite 里加 C++ 源文件，每次都要担心头文件副本问题。推荐按以下
方向选一个做更彻底的整理：

### 方案 A（推荐）：合并 `Shared/` → `Source/Shared/`

最干净。把 `mac_1318/lite/maclite/Shared/` 整层**合并**进
`Source/Shared/`：

- `Source/Shared/` 里没有而 `Shared/` 里有的头（`IAPETag.h`）拷过去。
- `Source/Shared/` 里和 `Shared/` 里都有的头（`All.h`、
  `CharacterHelper.h`、`IAPEIO.h`、`MACLib.h`、`NoWindows.h`、
  `SmartPtr.h`、`Version.h`、`Warnings.h`、`WindowsEnvironment.h`）确认
  哈希一致后，删除 `Shared/` 副本，**只保留** `Source/Shared/` 的版本。
- 删除空的 `Shared/` 目录。
- maclite 的 `PRIVATE` include 维持只两条：`Source/Shared/` 和
  `Source/MACLib/`。
- 消费者要 include 的公共头仍然从 `Source/Shared/` 拿（路径变了，但
  公共头集合不变）。

这步做完之后，`Source/Shared/` 才是 maclite 唯一一份头文件目录，
以后再加 C++ 源不会再有"重定义"风险。

### 方案 B：给所有共享头加文件级 guard

让 `Shared/IAPEIO.h` 和 `Source/Shared/IAPEIO.h` 即使物理路径不同，
clang 也能识别为"同一头"。两种实现：

- **改头文件本身**（违反"不动头文件"约束）：把 `#pragma once` 替换为
  基于文件内容指纹的 `#ifndef MACLITE_IAPEIO_H_INCLUDED` 之类的传统
  include guard。两份同名的 `.h` 用同一个 guard 名，clang 第二次进入
  时会因为 guard 名字已被定义而跳过。这种方案的问题是 `Source/Shared`
  和 `Shared` 里的同名头必须**手工保持 guard 名一致**，未来加新头很
  容易忘。
- **使用 CMake 的 `target_precompile_headers`**：不解决根本问题，CMake
  的 PCH 是给整个 TU 预解析头，与"两个物理路径视为同一文件"无关。

### 方案 C：把所有 maclite 源文件编译成 C

把 `Source/MACLib/*.cpp` 和 `Source/Shared/*.cpp` 改成 C 编译。
问题：

- maclite 内部用 C++ 类（`IAPEDecompress`、`IAPECompress`、模板
  `CSmartPtr` 等），C 编译会失败。
- 这相当于把 maclite 重写为 C，工作量很大，且与 maclite "精简版"
  的设计目标冲突。

### 方案 D：把 maclite 重构为单一头树

类似方案 A，但更进一步：把 `Source/Shared/` 和 `Source/MACLib/`
的头整理进一个统一的 `include/maclite/internal/` 树，所有内部 include
写 `maclite/internal/xxx.h`，CMake 只用一条 include 路径。这是 maclite
"精简版"的下一次重整时可以考虑的方向，不在本文档范围内。

---

## 5. 兼容性说明

- 上述最小修复只动了 maclite 自己的 `CMakeLists.txt` 和新增了
  `Source/Shared/IAPETag.h` 一份副本。
- **没有**修改任何 `.h` / `.cpp` / `.inl` 源文件，diff 容易 review。
- `Source/Shared/IAPETag.h` 是 `Shared/IAPETag.h` 的精确字节级副本；
  后续清理 `Shared/` 时直接删 `Source/Shared/IAPETag.h`、再把
  `Source/Shared/` 整体对齐即可。
- 当前的 `player_mixer.c` / `player_pull.c` / `player_gui.cpp` 三个
  消费者都不受影响。
