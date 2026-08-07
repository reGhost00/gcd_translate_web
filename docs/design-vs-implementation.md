# 描述设计 vs 当前库实现 — 差异核对

日期：2026-08-05

结论预览：**绝大部分描述与实现一致**。真正的分歧集中在 4 处（见 §6）：
1. submit 的 `pcm` 参数实际是「NULL → sink 弱指针 / 非 NULL → 直通写用户 buffer」两档，不是描述里「给了 pcm 就改成弱指针」；
2. `mac_encoder_new_with_config` 只存在于编码器，解码器没有等价的 config 构造；
3. process 模式当前签名为 `(**, **, uint32_t*, **)`、要求 `*pcm` 非 NULL、无 `MAC_NEED_MORE_SPACE`、且**拒绝推挽**——与描述的「todo 重新设计」签名不一致；
4. 混合调用 submit/finish 与 process 时，**解码器**没有一个显式的 mode 位来报 `MAC_ERROR_INVALID_OPERATION`（编码器有）。

---

## 1. 解码 — 逐条核对

| # | 描述 | 当前实现 | 判定 |
|---|---|---|---|
| 1 | `mac_decoder_new` 建「推」，`mac_decoder_new_with_source` 建「推挽」 | 两者都在，且另有完整版 `mac_decoder_new_full`（decoder.c:1058-1078） | ✅ |
| 2 | 解码器有 prepare / working 状态，刚创建是 prepare | 状态枚举 `E_DECODER_STATE_{PREPARE,WORKING,PROCESS,DONE}`（decoder.c:21-27），push 初始 `submit = push_submit_blocks_prepare`（decoder.c:1032），`state` 初值 0 = PREPARE | ✅（实际还有 PROCESS/DONE 两态，描述只在 process 节提到 PROCESS，未提 DONE 是 finish 引入的） |
| 3 | 「推」模式经 `mac_decoder_submit_frames` 提交原始数据，`*blob`=原始数据、`*bytes`=大小 | `mac_decoder_submit_frames(dec, uint8_t** blob, const uint8_t** pcm, uint32_t* bytes, mac_error_t** err)`；要求 `dec && blob && bytes && *bytes`（decoder.c:1088-1095），dispatch 到 `dec->submit` | ✅（描述漏掉了第 3 个 `pcm` 参数，见 #7） |
| 4 | 函数只处理「完整帧」的数据 | `mac_decoder_ape_working` 里 `while (frame_idx < total)` 把窗口内**所有**完整帧都解掉（decoder.c:565-646）；不足一整帧的部分留在 `*blob` 不消费 | ⚠️ 若「完整 1 帧」指「每次最多 1 帧」则不符：一次可解多帧；若指「只处理完整帧、残帧留给下次」则一致。代码显然实现的是后者 |
| 5 | prepare 先尝试解析文件头，成功后进 working 并尝试解码 | `push_submit_blocks_prepare`：`ensure_ape_parsed` → `state=WORKING` → 立即调 working（decoder.c:704-712）| ✅ |
| 5a | （描述中的问题）数据刚好够解析文件头、没了，会怎样？ | 解码：透传进 working，`produced==0 && frame_idx<total` → 返回 `false` + `MAC_NEED_MORE_DATA`，`*blob`/`*bytes` 不变；但 `state` 已是 WORKING，下次 submit 直接走 working（decoder.c:691-694, 706-709）。**编码侧则相反**：`push_prepare` 中 `*bytes > data_offset` 才进 working，正好解析完头时跳过、`*bytes=0` **成功返回 true**、state 转 WORKING（encoder.c:375-386） | ⚠️ 解码返回 NEED_MORE_DATA、编码静默成功，两侧不对称 |
| 6 | 成功时 `*blob` 推进已消费、`*bytes` 改为本次产物大小 | `consumed = *bytes - available; *blob = base + consumed; *bytes = produced;`（decoder.c:695-701） | ✅ |
| 7 | 产物缓存在内部 sink；若提供了 `pcm` 会改 `*pcm` 指向本次产物（弱指针） | 见 `mac_decoder_ape_working`（decoder.c:541-667）：`*pcm` 若为 **NULL** → `c_byte_array_append(sink)` 并把 `*pcm = sink->data + prev`（弱指针，663）；`*pcm` 若**非 NULL** → 当成 caller 直通缓冲区，`memcpy` 写进用户 buffer，`*pcm` 保持不变（631-634） | ❌ **关键差异**。描述「提供了 pcm 就改成弱指针」只在“传 `&NULL`”时成立；`cmac.h:567-573` 的注释也与此相抵触（文档写“非 NULL 给弱指针”，代码是非 NULL 直通） |
| 8 | `mac_decoder_finish` 表示数据已给完 | `mac_decoder_finish(dec, blob, bytes, output, err)`（decoder.c:1127） | ✅ |
| 9 | finish 可经 `blob`/`*bytes` 给最后剩余数据 | push 走 `push_finish`（decoder.c:766-804）/ pull 走 blob 直通或 `pull_finish`（1139-1183） | ✅ |
| 10 | 不给 output → 切到 done，之后不能再 submit / 再以 blob·bytes 调 finish | `!output` 分支：`*bytes=sink->len; state=DONE; submit=submit_finish`（decoder.c:792-797）。DONE 后再 `submit_frames` → 走 `mac_decoder_submit_finish`，返回 `false` + `MAC_EOF`（466-472）；再调用带 blob 的 finish 因 `state==DONE` 跳过 blob 处理、只重报 sink 长度 | ✅ 主体一致；注意「不能再调」在实现里不是显式报错，而是 submit 报 EOF、finish 静默忽略 blob |
| 11 | 给 output → 返回 sink 数据并重置状态 | `*output = c_byte_array_steal(...)`；`state=PREPARE; submit=push_prepare; clear_session`（decoder.c:797-803） | ✅ |
| 12 | 可一次 `finish` 提供所有数据 | 测试 `dec_push_finish_driver` 整文件一次 finish（decode.random.c:622-647）；实现即 #10 的 blob 通道 | ✅ |
| 13 | （batch 态查询，描述未提）DONE 态才能取 format/frames | `get_format` 要求 DONE 或 PROCESS（decoder.c:1100-1107）；`get_frames` 要求 DONE（1113）。两次 `finish`（先 query 后 steal）之间调用 | 补充 |

## 2. 编码 — 逐条核对

| # | 描述 | 当前实现 | 判定 |
|---|---|---|---|
| 14 | `mac_encoder_new_with_config` 提供输入流信息，直接进入 working | `mac_encoder_init_core` 带 cfg 时 `state=E_ENCODER_STATE_WORKING`（encoder.c:700-706），`submit = push_submit_blocks_working`（719-727）；公开入口 encoder.c:809-812 | ✅ |
| 15 | 编码器另有 `mac_encoder_new`（PREPARE 探测 WAV 头）与 `*_new_with_source`（推挽）| encoder.c:800-803 / 791-794 | ✅ |
| 16 | 其余同上（submit/finish） | 编码器 push working：按整 `samples_per_block*block_align` 帧消费，`*pcm` 推进、`*bytes`=本次产物字节、`*blob`=sink 弱指针（encoder.c:336-359）；prepare 探测 WAV 头（366-387）；finish（389-498） | ✅ 镜像解码器 |
| 17 | （对称差异）编码器 submit 无「直通」档，`*blob` 永远是 sink 弱指针 | `mac_encoder_push_submit_blocks_working` 只 append sink，无直通分支 | ✅ 与描述吻合 |

## 3. process 模式 — 逐条核对

| # | 描述 | 当前实现 | 判定 |
|---|---|---|---|
| 18 | 产物不缓存到 sink，不能与 submit/finish 混用 | 解码：`mac_decoder_process_frames` 直接 `mac_frame_decode` 写入用户 buffer，不碰 `dec->sink`（decoder.c:1217-1270）；编码：同名函数不 append sink、直接产出 APEF 包（encoder.c:898-964） | ✅ |
| 19 | 有专门 process 状态识别模式 | 解码：`E_DECODER_STATE_PROCESS`（decoder.c:24）；编码：`E_ENCODER_STATE_PROCESS` + 独立 `E_ENCODER_API_MODE_{NONE,BATCH,PROCESS}`（encoder.c:80-88） | ✅ |
| 20 | 只能在 prepare 状态调用（通常首次调用）；混用返回错误 | 解码 process：`state && state!=PROCESS → INVALID_OPERATION`（decoder.c:1221），即第一次进入必须 state==0(PREPARE)，二次调用要求 state==PROCESS。编码 process 宽容些：PREPARE（探测头）或 WORKING（`new_with_config` 进来）都可直接转 PROCESS（encoder.c:911-931） | ⚠️ 编码器可从 WORKING 进入（描述只说 prepare） |
| 21 | 混用 process 与 submit/finish 返回错误 | **编码器有 mode 护栏**：submit/finish 检查 `mode==PROCESS`→`INVALID_OPERATION`（encoder.c:859,978）；process 检查 `mode==BATCH`→`INVALID_OPERATION`（902）。**解码器没有 mode 位**：process 后 `dec->submit=mac_decoder_submit_finish`，再 submit 会返回 `MAC_EOF` 而非明文报错（decoder.c:1238, 466-472）；`finish` 倒是明确报 `PROCESS → INVALID_OPERATION`（1130） | ⚠️ 不对称：解码 submit 在 process 后只给 EOF，不给 INVALID_OPERATION |
| 22 | 推挽也支持（描述 todo 中的语义：`ape` 忽略、`in_size` 最小读取量）| 当前两个 process 都**硬性拒绝推挽**：`mac_return_error_if_true(dec->pull / enc->pull, … INVALID_OPERATION)`（decoder.c:1220 / encoder.c:901） | ❌ 未实现，与「推挽 ape 忽略」的描述相反 |
| 23 | 签名拟改为 `(dec, **ape, in_size, uint8_t* pcm, uint32_t* out_size, **err)` | 当前签名 `(dec, uint8_t** ape, uint8_t** pcm, uint32_t* bytes, **err)`（decoder.c:1217 / cmac.h:610）。`*bytes` 身兼两职（in=可用 APE 字节、out=产出 PCM 字节）；`*pcm` 必须非 NULL 且容量自管 | ⚠️ 见 §5 |

## 4. 描述的「示例用法」能否按现状跑通

逐段对照 `decoder.c:1217` 的实现：

```c
// 描述第 2 步：只给 16 字节探头
mac_decoder_process_frames(dec, &ape_data, ape_data_size, NULL, NULL, &err);
```
当前签名要求 `*pcm` 非 NULL、`*bytes` 非 0（decoder.c:1219），传 NULL 直接 `BAD_PARAMETER`，且没有独立的 `in_size`。→ **不能按描述原样调用**。

- 描述 case1（够解析头但不够 1 帧，无产物 → 返回 true 并推进 ape）：当前实现此时 `consumed==22（APEF 头20+BAD包）…` 实际是 `!consumed && !produced → 返回 false + MAC_NEED_MORE_DATA`，`*ape` 不推进（decoder.c:1264-1265）。注意一旦 APEF 头解析成功后 state 已是 PROCESS，用户重试时会从**原始窗口起点**再次交给 while 循环，头 20 字节已经被跳过但 `*ape` 未动，可能反复 NEED_MORE_DATA 直到凑够整包。→ **语义不同**：现在返回 NEED_MORE_DATA，不推进。
- 描述 case2（头+可产多帧但没给 output → false + `MAC_NEED_MORE_SPACE`）：当前实现没有“输出容量”概念，不会发 `MAC_NEED_MORE_SPACE`；`MAC_NEED_MORE_SPACE` 这个错误码在解码器侧从未被使用。
- 描述 EOF 前的“最后 1 帧”提交：当前 `while (available >= 8u)` 按 `[frame_bytes][pcm_frames][body]` 读包（1247-1262），不存在“一帧”粒度约束，最后不足整包时返回 NEED_MORE_DATA。

## 5. process 签名差距明细（描述 todo vs 现状）

| 维度 | 描述（todo） | 现状 `mac_decoder_process_frames`/`mac_encoder_process_frames` |
|---|---|---|
| 输入大小 | 独立 `in_size` 入参 | 并入 `*bytes`（in） |
| 输出大小 | `uint32_t* out_size`（in=容量、out=产物大小），支持 `MAC_NEED_MORE_SPACE` 回传所需大小 | `*bytes`（out），无容量语义、假定 user buffer 足够大，不发 NEED_MORE_SPACE |
| 输出地址 | `uint8_t* pcm`（缓冲指针，可 NULL 仅做探测） | `uint8_t** pcm` 且 `*pcm` 必须非 NULL |
| 推挽 | 支持：`ape` 忽略、`in_size`=最小读取量（0 或有产物；`~0U` 直到 EOF） | 直接 `INVALID_OPERATION` 拒绝 `pull` |
| 混用保护 | submit/finish × process → 错误 | 编码器 OK（mode 位）；解码器 submit 只回 EOF |
| 探测头失败 | `NEED_MORE_DATA`、不改 `ape` | 一致（`ape_decoder_try_parse_header` bytes<20 → NEED_MORE_DATA，`*ape` 不动，decoder.c:1233-1234） |

## 6. 结论：4 处必须记录的分歧

1. **submit 的 `pcm` 是三级语义（NULL→sink 弱指针 / 非 NULL→直通 buffer / NEED_MORE 不变），而描述（及 `cmac.h` 注释）只写了「给了 pcm 就改成弱指针」**。直通模式的“用户 buffer 至少要能装下本次所有帧 PCM（典型 `总剩余帧数*block_align`）”契约也没有写进文档。
2. **process 的 NEED_MORE_DATA 行为与描述 case1 相反**：够解析头但不够整包时，当前返回 `false`+`NEED_MORE_DATA` 且不推进 `*ape`；描述想要「返回 true 并推进」。若要实现描述语义，`state==PROCESS` 后重试不能从窗口起点重读 APEF 头。
3. **process 签名、NEED_MORE_SPACE 与推挽支持都未落地**——这正是描述里打了 `todo` 的部分，实现仍是旧的 `(**,**,uint32_t*,**)` 形态，且拒绝 `pull`，解码器也不会发 `MAC_NEED_MORE_SPACE`。
4. **解码器混用提交没有 mode 护栏**：编码器靠 `E_ENCODER_API_MODE` 在 submit/finish/process 三方互斥；解码器 process 后 submit 会落到 `mac_decoder_submit_finish`（`MAC_EOF`），而非明确的 `INVALID_OPERATION`。

次要（非分歧，但需知晓）：
- 解码器多出 `DONE` 态（仅 batch finish 置位）与 `get_format/get_frames` 的 DONE/PROCESS 态门控；
- 解码器「只处理完整帧」指“窗口内所有完整帧”，一次 submit 可产出多帧；
- 处理文件头后立即无数据的场景两侧不对称（解码 `NEED_MORE_DATA` / 编码静默成功）。

## 7. 测试程序覆盖核对

- `decode.random.c`：4 条 driver —— push_submit / push_finish / source_submit / source_finish（decode.random.c:752-766）。**覆盖了 §1 的 #1-12**，但全部走 `pcm=NULL`（sink 弱指针路径），**未覆盖直通模式**、**未测 process**。
- `encode.random.c`：9 条 driver —— 4 条 batch（config/WORKING + wav/PREPARE × submit/finish）+ 4 条 wav 变体 + type 9 `test_convert_process_with_cmac`（encode.random.c:1338-1348）。**额外用 `mac_decoder_process_frames` 做了 process 流 roundtrip 验证**（`decode_process_stream`，encode.random.c:1367-1424）。
- process 流产物（`APEF` 头 + framed 包）只能被 `mac_decoder_process_frames` 消费，`3rd Party/` 里没有 APEF 文件，process 解码路径只经由 encode.random 内部 roundtrip 覆盖。