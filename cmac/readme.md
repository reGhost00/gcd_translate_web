# CMAC Lite
## 基于 Monkey's Audio SDK v13.18 重新实现的 ape 编解码器

此实现相较于原版：

- 使用 C 完全重写
- 仅支持最新编码 & 比特流格式，大幅精简代码
- 仅支持 sse / avx2 / avx512，大幅精简代码
- 仅支持 gcc / clang，大幅精简代码
- 支持 cmake & meson，仅生成静态库，无安装，预期使用方式是通过子模块嵌入现有项目
- 提供回调函数式的数据源


```
#include <stdio.h>
#include <stdint.h>
#include <cmac.h>

int main() {
    FILE* fin = fopen("your_ape_file.ape", "rb");
    fseek(fin, 0, SEEK_END);
    uint32_t ape_file_size = ftell(fin);    // NOTE: files larger then 4G are not supported
    uint8_t* ape_bytes = malloc(ape_file_size);
    feeks(fin, 0, SEEK_SET);
    fread(ape_bytes, ape_file_size, 1, fin);
    //
    //  1: create a `decoder`
    mac_decoder_t* dec = mac_decoder_new();
    //
    //  2: feed data to the `decoder`
    //  you can split and feed multiple times or just once with all
    uint32_t wav_file_size = ape_file_size;
    mac_decoder_submit_finish(dec, ape_bytes, &wav_file_size, NULL, NULL);
    mac_wavefmt_t fmt = {};
    uint8_t* wav_bytes = malloc(wav_file_size);
    mac_decoder_get_format(dec, &fmt, NULL);
    mac_decoder_submit_finish(dec, NULL, &wav_file_size, &wav_bytes, NULL);
    //
    //  done!
    //  wav_bytes is the PCM data of ape file.
    //  you can just play it or:
    mac_misc_wave_pcm_header_wrap(&wav_bytes, &fmt, &wav_file_size, NULL);
    FILE* fout = fopen("output_file.wav", "wb");
    fwrite(wav_bytes, wav_file_size, 1, fout);
}

```
### 低级 API

库提供两种使用模式：**推**和**推挽**  
当使用 `*new_with_source` 创建的解码/编码实例时使用**推挽**模式，其余均为**推**模式 
编码或解码的产物可以缓存在库内或直接在用户提供的缓冲区中生成

|行为|推|推挽|
|:--|:--|:--|
|创建实例 ||创建实例时提供回调函数|
|提供数据|*submit 且仅处理完整帧，不足 1 帧数据忽略或返回 NEED_MORE_DATA| *submit 但忽略输入数据，输入大小仅供参考。此模式下 submit 将至少生产 1 帧
|完成|*finish 且可以提供额外数据| *finish 但忽略输入数据和大小

submit + finish 均将产物缓存在库中，产物在库内连续缓存，submit 时返回的指向产物的弱指针仅限立刻消费使用。例如播放
另有 process 模式，产物直接在用户提供的缓冲区中生成。对于播放器等需要立刻消费的场景推荐使用此模式
这两种模式均围绕下面的函数展开

```
//
//  提交数据
bool mac_encoder_submit_frames(mac_encoder_t* enc, uint8_t** pcm, const uint8_t** ape, uint32_t* bytes, mac_error_t** err);
bool mac_decoder_submit_frames(mac_decoder_t* dec, uint8_t** ape, const uint8_t** pcm, uint32_t* bytes, mac_error_t** err);

//
//  获取产物
bool mac_encoder_finish(mac_encoder_t* enc, const uint8_t* pcm_tail, uint32_t* bytes, uint8_t** output, mac_error_t** err);
bool mac_decoder_submit_finish(mac_decoder_t* dec, const uint8_t* ape, uint32_t* bytes, uint8_t** output, mac_error_t** err);

//
//  提交数据同时获取产物（不使用库内缓存）
bool mac_decoder_process_frames(mac_decoder_t* dec, uint8_t** ape, uint32_t in_size, uint8_t* pcm, uint32_t* out_size, mac_error_t** err);

//  完成 process 模式；可在同一次调用中处理最后的输入，参数语义与 process_frames 相同
bool mac_decoder_process_finish(mac_decoder_t* dec, uint8_t** ape, uint32_t in_size, uint8_t* pcm, uint32_t* out_size, mac_error_t** err);
```

#### 推
此模式下，用户持续调用 `submit` 提交数据，最后使用 `finish` 完成所有数据提交，获取最终产物。注意：
`submit` 只会处理完整帧，不足 1 帧的数据将忽略
`finish` 会取出产物并重置状态，并且调用此函数时可以提供末尾最后的数据

##### 解码器

```
//
//  `ape`   输入：原始 ape 数据；函数返回时会移动此指针已消费的大小
//  `pcm`   可选，如果提供且此次调用成功，修改为指向本次产物的弱指针。注意产物由库管理，此指针可能随时失效，用户获取此指针后应立刻消费，例如播放
//  `bytes` 输入：原始 ape 数据大小；输出：此次产物大小
//  
//  首次调用时会尝试解释文件头确定参数，如果因为提交的数据太少等原因无法解析文件头则此次调用失败
//  当调用成功时，函数会移动 ape 指针已经消费的大小并修改 bytes 指向的值为此次产物的大小
//  用户可以计算 ape 移动的距离是否等于原始数据大小判断后面是否还有不足 1 帧的数据未消费
//  并可以按 bytes 的值直接消费此次产物
bool mac_decoder_submit_frames(mac_decoder_t* dec, uint8_t** ape, const uint8_t** pcm, uint32_t* bytes, mac_error_t** err);

//
//  `ape`   可选输入，原始 ape 数据
//  `bytes` 如果 `ape` 不为 `NULL` 此指针指向的值表示 ape 中有效数据的大小。
//          函数返回时将修改为输出的 pcm 数据大小
//  `output`可选，输出数据
//  
//  用户在调用此函数时可以通过 ape 提供之前 submit 后剩余的数据，或直接通过此函数提供全部数据
//  注意函数将读取完整 1 帧数据，可能会超过 bytes 指定的大小，用户保证 ape 有效数据后面有足够空间
//  当未提供 output 参数时，调用此函数后将不能再次提交数据。output 输出将由用户负责释放
//  在通过此函数提交数据且解码此数据过程中出错时，会设置 err 且：
//  1 如果有缓存的产物，返回 true，输出缓存
//  2 如果没有缓存产物，返回 false
bool mac_decoder_submit_finish(mac_decoder_t* dec, const uint8_t* ape, uint32_t* bytes, uint8_t** output, mac_error_t** err);

```

#### 推挽
用户在创建编码/解码器时提供回调函数，其中必须包含 `read` 函数  
库不会主动调用这些函数，用户仍需调用 submit 推动生产流程

```
//
//  `ape`   忽略
//  `bytes` 期望读取的数据大小，可以为 0。注意此值只是"期望"，不代表实际读取的精确大小
//          库最少每次会读取 64k 字节
//          如果这是首次调用，库会自动读取足够数据直到成功解析文件头
//  其它行为同上
bool mac_decoder_submit_frames(mac_decoder_t* dec, uint8_t** ape, const uint8_t** pcm, uint32_t* bytes, mac_error_t** err);

//
//  `ape`   忽略
//  `bytes` 指向的值忽略
//  
//  调用此函数时会持续调用用户提供的 read 直到此函数返回 <= 0
//  解码已缓存的数据并输出
//  注意如果有已缓存的产物，即使 read 失败也不会报错
bool mac_decoder_submit_finish(mac_decoder_t* dec, const uint8_t* ape, uint32_t* bytes, uint8_t** output, mac_error_t** err);
```

### 高级 API

`mac_encoder_convert` 把一条 WAV（PCM16 或 IMA ADPCM）编成可直接落盘的 `.ape` blob。
只需给压缩等级；PCM 参数从文件头读取。库按约 10 s 一段、不超过 CPU 核数起线程。

```c
uint32_t n = 0;
mac_error_t* err = NULL;
uint8_t* ape = mac_encoder_convert("in.wav", MAC_ENCODE_LEVEL_NORMAL, NULL, &n, &err);
if (!ape) { mac_error_print_and_free(err); return 1; }
FILE* f = fopen("out.ape", "wb");
fwrite(ape, 1, n, f);
fclose(f);
mac_misc_free(ape);
```

命令行：`convert.cli [-level fast|normal|high|extra|insane] [file.wav ...]`
无参数时弹出文件选择框。输出写在同目录、后缀换成 `.ape`。

`mac_decoder_convert` 把一条 `.ape` 解成可直接落盘的 PCM16 WAV blob。按 seek 表切段，约 10 s 一段、不超过 CPU 核数起线程。

```c
uint8_t* wav = mac_decoder_convert("in.ape", NULL, &n, &err);
```

命令行：`convert.cli` 按后缀双向转换（`.wav` → `.ape`，`.ape` → `.wav`）。