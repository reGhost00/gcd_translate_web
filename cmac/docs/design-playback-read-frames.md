# 设计评审 + 落地状态：`mac_decoder_read_frames_*` 播放面

> 状态：**最小必要集已落地**（2026-08）。  
> 实现：`libs/srcs/decoder.c` playback region + `tools/comm/miniaudio.ape.playback.c`。  
> 默认 player 后端：`MAC_BUILD_WITH_PLAYER_PLAYBACK`。

---

## 1. 已实现 API

```c
/* cmac.h — playback 面（仅 push-pull：mac_decoder_new_with_source） */
bool     mac_decoder_read_frames_s16(dec, int16_t* out, uint64_t* frames, err);
bool     mac_decoder_read_frames_f32(dec, float* out,   uint64_t* frames, err);
uint64_t mac_decoder_seek_to_frame(dec, uint64_t frame_index, err);  /* 返回旧 cursor */
uint64_t mac_decoder_get_prev_frame(dec, err);                       /* 当前 cursor */
```

约定：

| 点 | 行为 |
|----|------|
| `frames` | **in/out 指针**：in=请求帧数，out=实际帧数（EOF 可短读；0=无数据 EOF） |
| 分派 | 首次成功后 `dec->handle.play.s16/f32` 指向 core；公开 API 经函数指针调用 |
| 状态 | PREPARE →（头解析）→ PLAYBACK；与 submit/process **互斥** |
| 无 `ensure_ready` | 头解析复用 `pull_process_frames_prepare`；状态机靠 `state` + handle |
| cursor | `get_prev_frame` ← `playback->cursor`（已交付帧） |
| seek | 有 seek table 时按 table + leftover；否则 rewind + 丢帧 |
| pending | 库内 `pcm_pending` 缓存未交付 s16，调用方无需自建 sink |

---

## 2. 内部结构

```c
typedef struct _mac_decoder_playback {
    mac_decoder_pull_t core;   /* 首成员：dec->pull 仍指向同一块 */
    uint8_t*  pcm_pending;
    uint64_t  cursor;
    uint32_t  pcm_cap, pcm_r, pcm_w;
} mac_decoder_playback_t;

typedef union _mac_decode_handle {
    submit_fn submit;
    process_fn process;
    struct { read_s16_fn s16; read_f32_fn f32; } play;
} mac_decode_handle_u;
```

首次 `read_frames_*` / `seek_to_frame`：

1. `state==PREPARE` → `mac_decoder_pull_process_frames_prepare`（读头）  
2. `realloc(pull → playback)`，清零扩展字段  
3. `state=PLAYBACK`，`handle.play.s16/f32 = core`  
4. core 循环：pending 交付 → `pull_process_frames_working` 补齐  

`process_frames` 仅允许 `PROCESS`；进入 PLAYBACK 后再调 process 返回 `INVALID_OPERATION`。

---

## 3. Player 后端

| 文件 | 宏 | 说明 |
|------|-----|------|
| `miniaudio.ape.playback.c` | `MAC_BUILD_WITH_PLAYER_PLAYBACK` | **默认**；薄封装 |
| `miniaudio.ape.process.c` | `MAC_BUILD_WITH_PLAYER_PROCESS` | 旧：自建 sink |
| `miniaudio.ape.push*.c` | PUSH / PUSH_PULL | 全文件解码 |

`fu_custom_decoder_ape_pb_t` 成员：`ds, onRead/Seek/Tell, format, dec, wfe, total, file, usd`  
（无 sink/cursor；cursor 走 `get_prev_frame`。）

---

## 4. 相对初稿的取舍

| 初稿建议 | 落地 |
|----------|------|
| `ensure_ready` 独立 API | **不做**；prepare 并入状态处理 |
| `get_cursor_in_pcm_frames` | 命名为 **`get_prev_frame`** |
| `seek_to_pcm_frame` | 命名为 **`seek_to_frame`**，返回旧位置 |
| `frames_read` 独立参数 | 合并进 `uint64_t* frames` in/out |
| `open_file` | 未做（后端仍桥接 FILE） |
| seek table | **已做**；无 table 时降级线性丢弃 |

---

## 5. 已知限制 / 后续

1. **f32** 分块 4096 帧、声道 ≤8（栈临时 s16）。  
2. seek 到 APE 帧中部依赖 decode+丢弃帧内前缀；极端大 `blocks_per_frame` 时 pending 会扩容。  
3. `reset` 清 pending/cursor，**不**自动 `src.seek(0)`。  
4. 单测：分块读 bit-exact、随机 seek round-trip 仍建议补 `tools/` 用例。  
5. 验证听感后可考虑删除 process/push 三套后端宏。

---

## 6. 使用示例

```c
mac_data_source_t src = { .read = ..., .seek = ..., .query = ... };
mac_decoder_t* dec = mac_decoder_new_with_source(&src, usd);

mac_wavefmt_t wfe;
uint64_t total = 0;
/* 触发头解析：seek(0) 或 read 任一即可 */
mac_decoder_seek_to_frame(dec, 0, NULL);
mac_decoder_get_format(dec, &wfe, NULL);
mac_decoder_get_frames(dec, &total, NULL);

float buf[1024 * 2];
uint64_t n = 1024;
while (mac_decoder_read_frames_f32(dec, buf, &n, NULL) && n) {
    /* play n frames */
    n = 1024;
}
uint64_t pos = mac_decoder_get_prev_frame(dec, NULL);
mac_decoder_seek_to_frame(dec, pos / 2, NULL);
```
