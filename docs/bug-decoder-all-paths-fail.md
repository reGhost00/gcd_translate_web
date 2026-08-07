# cmac 解码器现状：`decode_random` 在 `3rd Party` 上全路径失败的原因与修复方案

> 适用范围：`cmac/libs/srcs/decoder.c`、`cmac/libs/srcs/codec.c`、`cmac/tools/decode.random.c`
>
> 基线：2026-08-04 当前工作树

## 1. 结论

`decode_random.exe` 现在看起来像是“所有路径都坏了”，但实际是 **两类问题叠在一起**：

1. `3rd Party` 里有 **2 个旧版 APE 样本**，cmac 当前本来就不支持，它们失败是预期行为。
2. 其余 **新版 APE 样本本应可解码**，但当前 `decoder.c` 有一个关键逻辑错误：
   `mac_decoder_seek_reminder_for()` 的保护条件写反了，导致合法 seek table 的
   remainder 永远被算成 `0`，跨 frame leftover 逻辑完全失效，最终在
   `mac_decoder_ape_working()` 里把合法 frame 当成坏帧，统一报
   `MAC_ERROR_DECODER_FRAME`。
3. pull 路径（`-type 3/4/7/8`）还额外有一个次级问题：prepare 重试时会重复 parse APE
   头，但 `mac_decoder_ensure_ape_parsed()` 覆盖 `dec->ape_info` 前没有释放旧 seek table，
   因而失败时会多出 `seek_table` / `seek_table64` 泄漏。

**所以，当前“全路径失败”的主因不是状态切换本身，而是 seek remainder / leftover 修复逻辑被彻底短路。**

状态切换设计仍然有问题，但它是 pull 路径的次级风险，不是这次 push 与 pull 一起全挂的第一原因。

---

## 2. 复现方式

按当前仓库约定，可直接用 `3rd Party` 目录做输入：

```powershell
$env:PATH = "D:\Scoop\apps\msys2\current\ucrt64\bin;$env:PATH"
cmake --build cmac\build --target decode_random --config Debug
cmac\build\tools\decode_random.exe D:\dev\MAC_1318_SDK\3rd Party
```

也可以单独跑某个类型，例如：

```powershell
cmac\build\tools\decode_random.exe -type 1 D:\dev\MAC_1318_SDK\3rd Party\hero--enrique iglesias.ape
cmac\build\tools\decode_random.exe -type 4 D:\dev\MAC_1318_SDK\3rd Party\hero--enrique iglesias.ape
```

当前观察到的现象可以分成下面两类：

| 样本类型 | 文件 | 当前表现 | 是否预期 |
| --- | --- | --- | --- |
| 旧版 APE | `Carpenters-Yesterday Once More.ape`、`Eagles-Hotel California.ape` | `Need more data: mac_misc_ape_parse` / `operation failed` | **是** |
| 新版 APE | 其余 7 个样本 | `Error: failed to decode frame: mac_decoder_ape_working` | **否** |

其中，`hero--enrique iglesias.ape` 在 8 条路径上的结果都能稳定复现：

- `-type 1/2/5/6`：push 路径全部 `DECODE FAILED`
- `-type 3/4/7/8`：pull 路径全部 `DECODE FAILED`
- pull 失败时还伴随：
  - `Memory leak: ... 636 bytes`
  - `Memory leak: ... 1272 bytes`

---

## 3. 为什么“不是单纯的状态切换 bug”

用户最直觉的怀疑是 state machine，因为 `decoder.c` 里确实有 PREPARE / WORKING / DONE
切换，而且 pull prepare 复用了 push prepare。

但这次现象不能只用状态切换解释，理由很直接：

1. **纯 push 路径 `-type 1/2/5/6` 也全部失败。**
2. 这 4 条路径根本不经过 `mac_data_source` 的 pull wrapper。
3. 它们和 pull 路径报的是同一个核心错误：`failed to decode frame: mac_decoder_ape_working`。

也就是说，**即便完全绕开 pull 状态机，现代样本仍然会在 frame decode 阶段失败**。
所以当前主因一定在公共解码路径，而不是只在 pull 状态切换上。

---

## 4. 旧版 APE 的失败：这是已知限制，不是本次主 bug

`cmac/libs/srcs/codec.c` 的 `mac_misc_ape_parse()` 只按新版 descriptor 布局读 APE：

- `codec.c:627` 读取 `descriptor_bytes`
- `codec.c:628` 读取 `header_bytes`
- `codec.c:634` 假定 offset 36 处是 MD5
- `codec.c:636-643` 要求 `descriptor_bytes >= 52`、`header_bytes >= 24`

也就是它只接受类似下面这种新版头：

```text
4D 41 43 20 96 0F 00 00 34 00 00 00 18 00 00 00
```

`3rd Party` 里 7 个新版样本都是这个形态，offset 8 的 `descriptor_bytes == 52`。

但另外两份文件：

- `Carpenters-Yesterday Once More.ape`
- `Eagles-Hotel California.ape`

头部是：

```text
4D 41 43 20 82 0F D0 07 16 00 02 00 44 AC 00 00
```

这里 offset 8 读出来是 `0x00020016 = 131094`，这显然不是新版 descriptor size，
而是旧版 3.9x 头布局的其他字段。于是当前 parser 会把旧头误解成“超大 descriptor +
超大 header + 超大 seek table”，最后在 `codec.c:643` 之类的位置一路返回
`MAC_NEED_MORE_DATA` / `MAC_ERROR_INVALID_INPUT_FILE`。

**这部分失败符合预期**：当前精简版 cmac 不支持旧版 APE，不需要把它和现代样本的回归问题混在一起。

---

## 5. 新版 APE 全挂的主因：`mac_decoder_seek_reminder_for()` 条件写反

### 5.1 直接的代码错误

`decoder.c:362-367` 当前实现：

```c
static uint32_t mac_decoder_seek_reminder_for(const mac_ape_info_t* info, uint32_t frame_idx)
{
    if (MAC_UNLIKELY(info && info->seek_table64 && frame_idx < info->total_frames))
        return 0;
    int64_t delta = info->seek_table64[frame_idx] - info->seek_table64[0];
    return (uint32_t)((uint64_t)delta % 4u);
}
```

这个条件刚好写反了：

- **输入合法时**（`info` 非空、`seek_table64` 存在、`frame_idx` 合法）立即 `return 0`
- **输入非法时** 才继续往下做 `info->seek_table64[...]` 访问

在当前调用场景里，传入参数基本总是合法，所以这个函数实际上等价于：

```c
return 0;
```

### 5.2 为什么这会让所有新版样本最终都挂掉

`mac_decoder_ape_working()` 明确依赖这个 remainder 来做跨 frame leftover 修复：

- `decoder.c:563`：为当前 frame 计算 `want_first_skip`
- `decoder.c:588`：为当前 frame 计算 `nSkip`
- `decoder.c:630`：有 `nSkip` 时走 `mac_frame_decode_skip(...)`
- `decoder.c:632`：否则退回普通 `mac_frame_decode(...)`

而 `ape_frame.c` 这边的契约也写得很清楚：

- `ape_frame.c:997`：`data` 开头的 `n_skip_bytes` 是前一帧留下来的 cross-frame leftover
- `ape_frame.c:1017`：bit reader 会先跳过这段 leftover prefix
- `ape_frame.c:1123-1124`：encoder 写帧时就是按 `seek = file_pos + prev_leftover` 组织的

也就是说，**现代 APE 的 seek table 不是“可有可无的附加信息”，而是 decoder 还原 frame
边界时必须依赖的部分。**

### 5.3 现有样本为什么会“全挂”

`3rd Party` 里 7 个新版样本的 seek table 都包含大量非零 remainder。以
`hero--enrique iglesias.ape` 为例：

- `total_frames = 159`
- 前几个 seek 偏移：`29204, 125420, 269035, 423750, 573713, ...`
- 对首帧基址取模后的 remainder：`0, 0, 3, 2, 1, 1, 3, 1, ...`

其它 6 个新版样本也一样，非零 remainder 都很多，例如：

- `05. Concerto...ape`：86 帧里 66 帧 remainder 非零
- `08. Concerto...ape`：119 帧里 86 帧 remainder 非零
- `Despacito...ape`：137 帧里 101 帧 remainder 非零
- `K歌之王.ape`：135 帧里 100 帧 remainder 非零

但当前 `mac_decoder_seek_reminder_for()` 把它们全部算成 `0`。结果就是：

1. decoder 从不捕获真正需要的 leftover
2. `mac_decoder_assemble_frame_buf()` 基本不会按正确的 `nSkip` 组帧
3. 一旦解到需要 leftover 的 frame，送进 `mac_frame_decode()` 的 bitstream 就错位
4. 最终 `mac_frame_decode[_skip]()` 返回 false
5. `mac_decoder_ape_working()` 统一抛 `MAC_ERROR_DECODER_FRAME`

这正好解释了为什么：

- push `-type 1/2/5/6` 会失败
- pull `-type 3/4/7/8` 也会失败
- 报错点统一落在 `mac_decoder_ape_working`

### 5.4 与实际 trace 的对应

`hero--enrique iglesias.ape` 的 `-type 1` trace 中，前几次 submit 能成功推进到：

- `125420`
- `269035`
- `423750`

随后在继续解码时报：

```text
Error: failed to decode frame: mac_decoder_ape_working
```

而这个文件的 seek remainder 从第 2/3/4 个 frame 开始就已经出现 `3 / 2 / 1`。
这和“前几帧还能走，遇到需要 leftover 的 frame 后统一坏掉”的形态完全一致。

---

## 6. pull 路径的次级问题：prepare 重试会重复 parse，并泄漏旧 seek table

这不是“全路径失败”的主因，但它解释了为什么 pull 路径还会额外报泄漏。

### 6.1 当前调用链

- `decoder.c:884` `mac_decoder_pull_submit_blocks_prepare()`
- `decoder.c:897` 它在循环里调用 `mac_decoder_push_submit_blocks_prepare()`
- `decoder.c:715` `mac_decoder_push_submit_blocks_prepare()` 内部又会调用
  `mac_decoder_ensure_ape_parsed()`
- `decoder.c:294-297` `mac_decoder_ensure_ape_parsed()` 直接把 parse 结果写进
  `dec->ape_info`

但是 `mac_decoder_ensure_ape_parsed()` 在覆盖 `dec->ape_info` 之前并没有先
`mac_ape_info_free(&dec->ape_info)`，而 `mac_misc_ape_parse()` 本身会重新分配：

- `codec.c:676` `info->seek_table = mac_malloc(total_frames * 4)`
- `codec.c:677` `info->seek_table64 = mac_malloc(total_frames * 8)`

### 6.2 为什么泄漏大小刚好对得上

`hero--enrique iglesias.ape` 的 `total_frames = 159`，所以一套 seek table 的大小正好是：

- `159 * 4 = 636` bytes
- `159 * 8 = 1272` bytes

这和 pull 路径失败时看到的泄漏完全一致：

```text
Memory leak: ... 636 bytes
Memory leak: ... 1272 bytes
```

说明 pull prepare 在重试期间至少重复 parse 过一次，并把上一轮 parse 出来的
`seek_table` / `seek_table64` 覆盖丢失了。

### 6.3 这和“状态切换”之间的关系

这里确实能看到状态机设计不干净：

- `push_prepare()` 会把 `dec->state` 切到 `WORKING`
- 但 pull prepare 在自己的 while 循环里又反复回调 `push_prepare()`
- 直到 `decoder.c:918` 才把 `dec->submit` 改成 `mac_decoder_pull_submit_blocks_working`

这说明 pull prepare 的职责边界本来就不清晰：它一边做 header parse，一边做 frame
推进，一边又借用 push prepare 改状态。

**但这里的直接坏结果不是“因此所有现代文件都无法解码”，而是“因此 pull 失败时多了重复 parse 和泄漏”。**

---

## 7. 修复方案

建议按下面顺序修，不要一上来把状态机大改乱掉。

### 7.1 第一优先级：修正 seek remainder helper

把 `decoder.c:364` 的判断改成真正的参数保护：

```c
if (MAC_UNLIKELY(!(info && info->seek_table64 && frame_idx < info->total_frames)))
    return 0;
```

这是当前最关键的一步。只要这一步不改，push / pull 两侧都会继续在现代样本上报
`MAC_ERROR_DECODER_FRAME`。

### 7.2 第二优先级：让 parse 只发生一次，或覆盖前先释放旧表

至少要满足下面两者之一：

1. `mac_decoder_ensure_ape_parsed()` 已经有完整 `ape_info` 时直接返回，不再重复 parse；
2. 如果确实要重 parse，先 `mac_ape_info_free(&dec->ape_info)` 再覆盖。

更稳妥的做法是两步都做：

- 对“已解析完成”的 decoder 直接短路返回
- 对“重新解析同一流”的异常路径先 free 旧表

这样能同时解决：

- pull prepare 重试时的 636 / 1272 泄漏
- 状态机异常回退时的结构覆盖风险

### 7.3 第三优先级：清理 pull prepare 的职责边界

建议把 pull prepare 改成下面这种职责划分：

1. 先拉数据直到 **header 能 parse 成功**
2. header 成功后，不再继续走 `mac_decoder_push_submit_blocks_prepare()`
3. 后续 frame 推进统一走 working 逻辑
4. 只在真正准备把控制权交还给调用方时，再把 `dec->submit` 设成 pull working

也就是：

- prepare 负责“从未解析”到“已解析”
- working 负责“已解析”之后的 frame 消费

不要让 pull prepare 在一次 while 里反复借用 push prepare 去改 `dec->state` 和
`dec->submit`。

### 7.4 第四优先级：把旧版 APE 的报错收敛成明确的“不支持”

这不是功能性阻塞，但建议顺手把旧版文件的错误从模糊的 `NEED_MORE_DATA`
收敛成更明确的“当前不支持旧版 APE 容器”，避免测试时误判成现代路径 regression。

如果精简版 cmac 的目标明确就是“不支持旧版 APE”，那就应该尽早报
`MAC_ERROR_INVALID_INPUT_FILE`，而不是在整个文件都给全了以后还继续提示
`Need more data`。

---

## 8. 修复后的验收标准

建议继续用 `3rd Party` 目录做回归，标准应明确区分“预期不支持”和“回归失败”。

### 8.1 预期结果

运行：

```powershell
1..8 | ForEach-Object {
    cmac\build\tools\decode_random.exe -type $_ D:\dev\MAC_1318_SDK\3rd Party
}
```

修复后应满足：

1. `Carpenters-Yesterday Once More.ape`、`Eagles-Hotel California.ape`
   继续失败，但报错应明确表示“旧版 / 不支持”；
2. 其余 7 个新版样本：
   - `-type 1..8` 全部可跑通
   - `cmac decode` 能输出非零 frame 数
   - `PCM MATCH`
3. 不应再出现：
   - `Error: failed to decode frame: mac_decoder_ape_working`
   - `Memory leak: ... 636 bytes`
   - `Memory leak: ... 1272 bytes`

### 8.2 为什么这个验收足够

这个目录同时覆盖了：

- 旧版容器（预期不支持）
- 新版容器
- push 路径
- pull 路径
- submit 驱动
- finish 驱动

如果这套矩阵通过，基本就能确认：

- seek remainder / leftover 恢复正常
- pull prepare 不再重复 parse 泄漏
- `decode_random` 的 8 条路径语义重新一致

---

## 9. 建议的实施顺序

为了降低回归风险，建议按下面顺序改：

1. **只修 `mac_decoder_seek_reminder_for()`**
2. 先看 push `-type 1/2/5/6` 是否恢复
3. 再修 pull prepare 的重复 parse / 泄漏
4. 再看 pull `-type 3/4/7/8` 是否恢复
5. 最后再决定要不要改善旧版 APE 的报错信息

这样可以把“现代样本 frame 解码失败”和“pull 路径状态机/泄漏问题”拆开验证，
避免一次改太多后难以判断是哪一步起效。

---

## 10. 结论回顾

当前 `decode_random` 在 `3rd Party` 上表现为“全路径失败”，真正拆开后是：

- **两份旧版 APE 失败：预期行为**
- **七份新版 APE 失败：`mac_decoder_seek_reminder_for()` 条件写反造成的主回归**
- **pull 路径额外泄漏：重复 parse 覆盖 `ape_info` 造成的次级问题**

因此，修复重点应放在：

1. 先恢复正确的 seek remainder / leftover 处理；
2. 再收敛 pull prepare 的重复 parse 与状态切换职责；
3. 旧版 APE 只需要给出更清晰的“不支持”诊断，不必强行兼容。
