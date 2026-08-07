# cmac vs 上游 Monkey's Audio SDK v13.18 — 差异与后续建议

> 对比基准：上游 MAC SDK v13.18（2026-07-01，C++/MSVC，开放源码）。
> 当前 cmac：2026-08-03 状态，C 重写，仅 v3990 bitstream。
> 既有的 `docs/todo.md` 聚焦在 3rd-party 解码修复，本文档覆盖更广的范围。

---

## 1. cmac 当前已实现（速览）

| 类别 | 已实现 |
|---|---|
| 语言 / 构建 | C23、CMake + Meson、GCC/Clang only、静态库 |
| SIMD | SSE4.2 / AVX2 / AVX512（仅在 predictor / 比特流层，**NN Filter 尚未移植**） |
| API 风格 | `mac_*_new` / `_new_with_source` / `_new_with_config` + `submit_frames` / `finish` / `process_frames` |
| 内存模型 | 推 / 推挽（`mac_data_source_t`）；高级拉 API 未实现（README `//todo`） |
| Bitstream | 仅 v3990，3 个压缩级别（FAST=1000 / NORMAL=2000 / HIGH=3000） |
| 输入 PCM | **16-bit signed LE、mono/stereo** |
| 输出 PCM | 16-bit LE |
| 容器 | DESCRIPTOR/HEADER/SEEK/HEADER_DATA/FRAME/TERMINATING/TAG；`mac_misc_ape_parse` + `mac_misc_ape_get_frame`；`int64_t seek_table64`（已支持 >4 GiB 回卷） |
| Tag | `mac_misc_tag_builder_t`（new/set/remove/wrap/parse）；tag reader API 缺失 |
| 工具链 | `tools/player`（miniaudio-based）、`tools/encode_random` / `decode_random` |
| 错误 / 日志 / 内存 | `mac_error_t` + `mac_misc_set_log_handler` + `mac_allocator_t` |
| 已实现的核心修复 | nSeekRemainder 跨帧 leftover；`mac_frame_decode_skip`；`mac_decoder_pad_tail` 0 补足末帧 |
| 线程基础设施 | `codec_ring_buffer_*` + `misc_orchestrator_*`（**已定义但无 caller**，为多线程 codec 铺路） |
| 多线程 codec | ❌ 实际未启用 |

---

## 2. 与上游 MAC SDK v13.18 的关键差异

### 2.1 比特流版本

- **上游**：v3.93+ 起全部历史 bitstream 都可解码（`APE_BACKWARDS_COMPATIBILITY` 块涵盖 v3.93–v3.99）。
- **cmac**：仅 v3990。**第三方老版本 APE 文件无法解码**（README 描述"仅支持最新编码 & 比特流格式"）。

### 2.2 输入 / 输出位深与声道

| 项 | 上游 | cmac |
|---|---|---|
| 位深 | 8 / 16 / 24 / 32-bit int + 32-bit float（v10.0+） | 仅 16-bit |
| 声道 | 1–32（含 5.1 / 7.1） | 仅 mono / stereo |
| Float（32-bit） | ✅ 编码 + 解码（v10.0+） | ❌ |
| 中间侧编码 | ✅（5.1 / 7.1 多声道） | ❌ |

注：`mac_misc_wave_*_header_wrap` 接受 8/16/24/32-bit，但 `ape_frame.c` 内 `mac_frame_encode/decode` 硬性 `channels != 1 && channels != 2` 拒绝，并依赖 16-bit PCM 布局——上游限制在更上层的 codec 层。

### 2.3 压缩级别

- **上游 5 级**：Fast (1000) / Normal (2000) / High (3000) / **Extra High (4000)** / **Insane (5000)**。
- **cmac 3 级**：仅 1000 / 2000 / 3000。`mac_frame_blocks_per_frame` 只对应 73728 / 73728·4 / 73728·16 三种 `blocks_per_frame`。

### 2.4 并行化

- **上游 v11.0+**：单文件多线程编/解码（`-threads=N`，`APE_THREADS_AUTOMATIC` 用 CPU 核数），按帧分配到 worker。
- **cmac**：**单线程**。`codec_ring_buffer_*` + `misc_orchestrator_*` 已实现但无 caller；`APE_NNFilter_*` SIMD 路径也未移植。

### 2.5 文件大小 / seek 表

- **上游**：seek table 32-bit + `Convert32BitSeekTable` 回卷累加；>4 GiB 时写 RF64 风格的 descriptor。
- **cmac**：`mac_ape_info_t.seek_table64` 已实现 int64 回卷（✅）；`ape_file_size` 仍 `uint32_t`（README 注释 "files larger than 4G are not supported"），编码/解码路径全程 `uint32_t` 字节数。需补 `uint64_t` 大文件支持才能与上游对齐。

### 2.6 SIMD

- **上游**：runtime CPU 检测 + dispatch；SSE2 / SSE4.1 / AVX / AVX2 / AVX-512 / NEON / AltiVec / RVV。
- **cmac**：仅 SSE4.2 / AVX2 / AVX512 在 `ape_frame.c` 内做编译期检测（`MAC_HAVE_*_SUPPORT`）；**NNFilter SIMD 未移植**，predictor 仍走 scalar 路径。

### 2.7 输入格式（编码侧）

- **上游**：WAV / W64 / RF64 / CAF / AIFF / SND / WV / FLAC / ALAC / TAK / Opus / Shorten。
- **cmac**：仅接受 PCM 字节流（无头部解析）；编码端 WAV 解析在 `tools/convert.*.c` 中由 ffmpeg/libavformat 完成（库本身不感知）。

### 2.8 标签系统

| 项 | 上游 | cmac |
|---|---|---|
| APE tag | ✅ 完整 reader/writer（IAPETag） | ✅ Writer（`mac_misc_tag_builder_*`）；❌ Reader API（`tag_builder_parse` 可 parse 一个字节块，但缺 tag → decoder 的注入路径） |
| ID3v1 / ID3v2 | ✅ 读取 + 写入 + 互转 | ❌ |
| Cover Art | ✅ 嵌入/提取 | ❌（字段宏已定义，缺实现） |
| ReplayGain / Peak Level | ✅ | ❌ |

### 2.9 APE 容器特性

- **上游**：APL（APE Link，CUE 索引）生成 + 解析；pipe 流式编码；multi-CUE 链；verify（quick / slow 两种粒度）。
- **cmac**：❌ APL；❌ pipe encoder；❌ verify 区分。

### 2.10 回调与异步

- **上游**：`IAPEProgressCallback`（v13.13+）进度回调；`APE_KILL_CALLBACK`（v13.14+）取消回调；`APE_FLOAT_PROCESSING` 大文件流式 float 处理。
- **cmac**：同步阻塞 API。`mac_log_level_e` 提供日志但**无 progress / kill 机制**。长任务无法中途取消——对 GUI / 服务端不友好。

### 2.11 平台

- **上游**：Windows / macOS / Linux / Android / FreeBSD / PowerPC；MSVC / Clang / GCC / MinGW；32/64-bit；Arm64EC / ARM64 / AltiVec / RVV。
- **cmac**：GCC / Clang only；x86_64 + SSE4.2/AVX2/AVX512。**MSVC 不支持**；**ARM64 / NEON 不支持**；**WASM 不支持**。

### 2.12 工具与生态

- **上游**：`MAC.exe` GUI；`MACDll.dll`（COM-style）；Winamp 插件；Cool Edit 插件；DirectShow filter；命令行 `MAC.exe`。
- **cmac**：仅 `tools/player`（基于 miniaudio）+ `encode_random` / `decode_random` 测试程序。**无 GUI、无 DLL 导出、无外部播放器插件**。

### 2.13 错误码 / 状态码

- **上游**：`ERROR_APE_INVALID`、`ERROR_UNDEFINED`、`APE_KILL_CALLBACK` 标志、`APE_BACKWARDS_COMPATIBILITY` 标志等。
- **cmac**：`mac_error_code_e` + `mac_error_domain_e` + `MAC_OK / MAC_EOF / MAC_NEED_MORE_DATA` + `MAC_ERROR_*`。粒度与上游有差异（如缺 INVALID_CHECKSUM、UNSUPPORTED_FILE_VERSION 等专用码）。

---

## 3. 后续建议（按优先级）

### P1 — 兼容性与完整性

1. **多 bit-depth + 多声道**（`ape_frame.c` L988 / L851 移除 `channels != 1 && channels != 2` 限制；扩展 `predictor` / `unprepare_xy` 路径支持 1–N 声道；移植 24-bit / 32-bit / float 处理）。**这是与上游最显眼的差距**，也是 README 提到"物理约束可在后续放开"的目标。
2. **NN Filter SIMD 移植**（`MAC_HAVE_*_SUPPORT` 已就绪）：补 `NNFilterSSE4.1` / `NNFilterAVX2` / `NNFilterAVX512`（参考上游 `MACLib/NNFilter*.cpp`），**预估可带来 2–5× decode 提速**。
3. **`mac_decoder_seek_to_frame` / `mac_encoder_seek_to_frame`**（已在 `docs/design.md` 列为目标 API）。predictor 状态按帧重置 + `nSeekRemainder` 入口跳过。
4. **`mac_decoder_apply_ape_info(dec, info)`**：UI 已知 APE 容器信息时跳过二次 parse。
5. **多线程 codec**（接通 `misc_orchestrator_*` + `codec_ring_buffer_*`）：单文件多线程编码 + 解码，按帧分片。参考上游 `APECompressCreate::Start` 的 multi-thread 路径。
6. **高级拉 API**（README `//todo`）：`decode_to_wav(path) / encode_from_wav(path)`，基于 `mac_data_source_t` + `mac_data_sink_t`（后者需要新增）。

### P2 — 生态兼容

7. **Extra High / Insane 压缩级别**（4000 / 5000）：补 `mac_frame_blocks_per_frame` 表项 + NN Filter 拓扑（`APE_BACKWARDS_COMPATIBILITY` 已默认剔除对应旧文件，但输出可以新增）。
8. **APE tag reader API**：`mac_decoder_get_tag(dec, name)`、`mac_decoder_iterate_tag(dec, cb, usd)`。
9. **Cover Art 嵌入/提取**。
10. **ID3v1 / ID3v2 标签互转**（参考上游 `APETag.cpp`）。
11. **MSVC 支持**：移除 `__attribute__((target(...)))` 特性 / POSIX 依赖 / pthread 依赖（条件编译），或提供 MSVC 兼容层。
12. **>4 GiB 文件支持**：把 `mac_decoder_t` / `mac_encoder_t` 内的 `uint32_t ape_file_pos` / `uint32_t frames_bytes` 升 `uint64_t`，同时扩 `mac_ape_info_t` 字段类型。`seek_table64` 已就绪，只需扩字节计数器。
13. **APE_BACKWARDS_COMPATIBILITY**：在解码端支持 v3.93–v3.99 文件（保留旧 predictor 路径）。
14. **ARM64 / NEON SIMD**（与可移植性绑在一起：补 NEON NNFilter + NEON range coder）。
15. **Quick verify / slow verify**（仅读容器+CRC vs 完整解码比对）。

### P3 — 性能与生态

16. **Pipe 流式编码**：编码端支持 `stdin → .ape`（参考上游 `MAC.exe -`）。
17. **APL (APE Link) 生成与解析**。
18. **WAV / W64 / RF64 / CAF / AIFF 输入**：把 `tools/convert.*.c` 里依赖 ffmpeg 的解析下沉到库内（自带格式嗅探）。已有 `mac_misc_wave_*_header_wrap` 但缺 reader。
19. **`mac_kill_callback` / `mac_progress_callback`**：库内异步回调机制；可放在 `mac_allocator_t` / `mac_log_handler_t` 旁边提供。
20. **`mac_decoder_process_frames` 的 helper 拓展**：增加 `mac_decoder_get_position_frames(dec)` / `get_bitrate()` / `get_position_ms()` 查询（播放器友好）。
21. **GUI / DirectShow / Winamp / Cool Edit 插件**（按需，距离当前较远）。

### P4 — 代码质量与文档

22. **`codec_ring_buffer_*` / `misc_orchestrator_*` 的归宿**：两者均已实现但无 caller——要么接入多线程 codec（P1-5）成为公共基础设施，要么暂时移到 `_unused/` 或 `#ifdef` 后直到有 caller。
23. **`mac_ape_info_t.seek_table` (`uint32_t*`) 与 `seek_table64` (`int64_t*`) 并存**：上游已弃用 32-bit 数组；考虑保留 `seek_table64`，移除 `seek_table` 以减少维护面（参考 `docs/todo.md` 已记录）。
24. **API 公开宏 `MAC_API` 在头文件中正确导出**：当前函数大多通过 `MAC_API` 标注，但 Windows DLL 导出场景未验证。补 `-DBUILDING_CMAC` + `__declspec(dllexport)` 路径以便后续做 DLL。
25. **meson 构建选项实际验证**：当前 `meson.build` 在 commit 列表里但未跑过；CI / dev shell 至少交叉验证一次 `meson setup builddir`。
26. **单元测试覆盖**：
    - `mac_frame_decode_skip` 的 n_skip_bytes=0/1/2/3 各路径（已知合成样本）
    - `mac_misc_ape_parse` 的 >4 GiB seek rollover 路径（合成 blob）
    - encoder 强制 leftover=1/2/3 + decoder 对齐端到端 round-trip
    - 损坏 APE 文件（truncated / CRC mismatch / seek 表不整除 4）错误传播路径
27. **README 完善**：高级 API（拉模式）目前是 `//todo` 占位，需要要么实现要么从文档移除。
28. **`docs/design.md` 中"目标 vs 现状"表更新**：把"已实现"和"未实现"分类明确，便于下次复盘。
29. **`mac_frame_encode` 入参 `int16_t* pcm` 仅 16-bit**：扩展到任意 bit-depth 需要重新设计入参类型（`void*` + bit-depth 参数，或模板）。与 P1-1 同步推进。
30. **`mac_misc_ape_md5_recompute` 校验与 encode-time MD5 计算的一致性测试**（上游有专门 quick-verify 测试）。

---

## 4. 一句话总结

> **cmac 当前在"窄而精"的位置**：仅 v3990 / 16-bit / mono+stereo / 单线程，但 3rd-party 解码、容器、tag 写入、跨帧 leftover 这条主线已经完整且经 ffmpeg 对比验证。
> **向上游对齐的主要瓶颈是三项**：
> 1. 多 bit-depth + 多声道（codec 层硬性限制）
> 2. NN Filter SIMD 移植（性能）
> 3. 多线程 codec（接通 `misc_orchestrator` / `codec_ring_buffer` 现有基础设施）
>
> 其他都是"补全"性质的工作（ID3、cover art、kill callback、MSVC、>4 GiB 等），可以按需排期。

---

## 5. 参考

- 上游 release history：<https://monkeysaudio.com/versionhistory.html>（v13.18 2026-07-01 起）
- cmac 设计文档：`docs/design.md`
- cmac 上一轮 TODO：`docs/todo.md`
- cmac 公共 API：`libs/cmac.h`
- 上游 SIMD 路径参考：`MACLib/NNFilter.cpp`、`MACLib/NNFilterAVX2.cpp`、`MACLib/NNFilterSSE.cpp`（第三方实现可参考 `bsnes`/`lossless-audio` fork）