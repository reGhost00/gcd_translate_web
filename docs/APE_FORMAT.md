# Monkey's Audio (APE) Codec Documentation

## Overview

Monkey's Audio (APE) is a lossless audio compression format. Unlike lossy formats like MP3 or AAC, APE compresses audio without any quality loss, typically achieving 50-60% of the original file size.

## File Format Structure

```
┌─────────────────────────────────────────────┐
│ JUNK (optional)                             │
│   - Any data before APE_DESCRIPTOR          │
│   - Used by some tools that add ID3v2 tags  │
│   - NOT recommended for new implementations │
├─────────────────────────────────────────────┤
│ APE_DESCRIPTOR (52 bytes)                   │
│   - File identification ("MAC " or "MACF")  │
│   - Encoder version                         │
│   - Sizes of all sections                   │
│   - MD5 checksum                            │
├─────────────────────────────────────────────┤
│ APE_HEADER (24 bytes)                       │
│   - Compression level                       │
│   - Audio format details                    │
│   - Sample rate, bits, channels             │
├─────────────────────────────────────────────┤
│ SEEK TABLE (optional)                       │
│   - Array of uint32 offsets to frames       │
│   - Enables random access seeking           │
├─────────────────────────────────────────────┤
│ HEADER DATA (optional)                      │
│   - Pre-audio data from original file       │
├─────────────────────────────────────────────┤
│ APE FRAMES (compressed audio data)          │
│   - The actual compressed audio             │
│   - Organized in frames for seeking         │
├─────────────────────────────────────────────┤
│ TERMINATING DATA (optional)                 │
│   - Post-audio data from original file      │
│   - Not part of the compressed audio stream │
│   - Must not be used to stash leftover PCM  │
├─────────────────────────────────────────────┤
│ TAG (optional)                              │
│   - APE Tag or ID3v1 tag                    │
│   - Metadata (title, artist, album, etc.)   │
└─────────────────────────────────────────────┘
```

## Compression Levels

| Level | Value | Description |
|-------|-------|-------------|
| Fast | 1000 | Fastest, largest files |
| Normal | 2000 | Balanced (default) |
| High | 3000 | Good compression |
| Extra High | 4000 | Slow, smaller files |
| Insane | 5000 | Very slow, smallest files |

## Decoding APE Files

### Using the C++ API (Recommended)

```cpp
#include "All.h"
#include "MACLib.h"
using namespace APE;

// Open the APE file
int nRetVal = 0;
IAPEDecompress *pAPEDecompress = CreateIAPEDecompress(
    L"input.ape",    // Filename (wide string on Windows)
    &nRetVal,        // Error code output
    false,           // bReadOnly
    true,            // bAnalyzeTagNow
    false            // bReadWholeFile
);

if (pAPEDecompress == NULL) {
    printf("Error opening APE file (error: %d)\n", nRetVal);
    return -1;
}

// Get file information
int sampleRate = (int)pAPEDecompress->GetInfo(IAPEDecompress::APE_INFO_SAMPLE_RATE);
int channels = (int)pAPEDecompress->GetInfo(IAPEDecompress::APE_INFO_CHANNELS);
int bitsPerSample = (int)pAPEDecompress->GetInfo(IAPEDecompress::APE_INFO_BITS_PER_SAMPLE);
int64_t totalBlocks = pAPEDecompress->GetInfo(IAPEDecompress::APE_DECOMPRESS_TOTAL_BLOCKS);
int blockAlign = (int)pAPEDecompress->GetInfo(IAPEDecompress::APE_INFO_BLOCK_ALIGN);

printf("Sample Rate: %d Hz\n", sampleRate);
printf("Channels: %d\n", channels);
printf("Bits: %d\n", bitsPerSample);
printf("Total Blocks: %lld\n", totalBlocks);

// Allocate buffer for decoded data
// blockAlign = channels * (bitsPerSample / 8)
unsigned char *pBuffer = new unsigned char[1024 * blockAlign];

// Decode audio data
while (true) {
    int64 nBlocksRetrieved = 0;
    nRetVal = pAPEDecompress->GetData(
        pBuffer,           // Output buffer
        1024,              // Blocks to decode
        &nBlocksRetrieved, // Actual blocks retrieved
        NULL               // Processing options (NULL = default)
    );

    if (nBlocksRetrieved <= 0 || nRetVal != 0) {
        break; // EOF or error
    }

    // Process decoded data
    // Data format: int16/int24/int32 samples, interleaved channels
    int64 nBytesRetrieved = nBlocksRetrieved * blockAlign;
    // ... process audio data ...
}

// Seeking (random access)
int64_t blockOffset = 1000; // Seek to block 1000
pAPEDecompress->Seek(blockOffset);

// Cleanup
delete[] pBuffer;
delete pAPEDecompress;
```

### Using the C API (DLL)

```cpp
#include "MACDll.h"

// Load the DLL
HMODULE hMAC = LoadLibrary(L"MACDll.dll");

// Get function pointers
typedef APE::IAPEDecompress* (__stdcall *CreateDecompFunc)(const wchar_t*, int*, bool, bool, bool);
CreateDecompFunc CreateDecomp = (CreateDecompFunc)GetProcAddress(hMAC, "CreateIAPEDecompress");

// Create decoder
int nRetVal = 0;
APE::IAPEDecompress *pDecoder = CreateDecomp(L"input.ape", &nRetVal, false, true, false);

// ... use decoder as above ...

// Cleanup
delete pDecoder;
FreeLibrary(hMAC);
```

## Encoding APE Files

### Using the C++ API

```cpp
#include "All.h"
#include "MACLib.h"
using namespace APE;

// Create encoder
IAPECompress *pAPECompress = CreateIAPECompress();

// Set input format
WAVEFORMATEX wfeFormat;
FillWaveFormatEx(&wfeFormat, WAVE_FORMAT_PCM, 44100, 16, 2);

// Start encoding
int64 nMaxAudioBytes = MAX_AUDIO_BYTES_UNKNOWN; // Or specific size
int nCompressionLevel = APE_COMPRESSION_LEVEL_NORMAL;

int nRetVal = pAPECompress->Start(
    L"output.ape",           // Output filename
    &wfeFormat,              // Input format
    false,                   // bFloat (false = integer samples)
    nMaxAudioBytes,          // Max audio bytes
    nCompressionLevel,       // Compression level
    NULL,                    // Header data (NULL for on-the-fly)
    CREATE_WAV_HEADER_ON_DECOMPRESSION, // Auto-create WAV header
    0                        // Flags
);

if (nRetVal != 0) {
    printf("Error starting encoder\n");
    delete pAPECompress;
    return -1;
}

// Feed audio data
// Method 1: Using AddData (simpler)
unsigned char audioBuffer[4096];
int64 nBytesToAdd = sizeof(audioBuffer);

while (hasAudioData) {
    // Fill audioBuffer with PCM data
    // ...

    int64 nResult = pAPECompress->AddData(audioBuffer, nBytesToAdd);
    if (nResult != 0) {
        printf("Error encoding (error: %lld)\n", nResult);
        break;
    }
}

// Method 2: Using LockBuffer/UnlockBuffer (faster)
while (hasAudioData) {
    int64 nBufferBytesAvailable = 0;
    unsigned char *pBuffer = pAPECompress->LockBuffer(&nBufferBytesAvailable);

    // Copy audio data directly into MAC's buffer
    int64 nBytesToCopy = min(nBufferBytesAvailable, audioBytesLeft);
    memcpy(pBuffer, audioData, nBytesToCopy);

    // Unlock and process
    pAPECompress->UnlockBuffer(nBytesToCopy, TRUE);
}

// Finalize the file
nRetVal = pAPECompress->Finish(NULL, 0, 0);
if (nRetVal != 0) {
    printf("Error finishing encoder\n");
}

// Cleanup
delete pAPECompress;
```

### Simple File Conversion

```cpp
// Using the simple conversion function
#include "MACLib.h"

APE::CAPEProgressCallbackInfo progressInfo;
progressInfo.m_pCallback = NULL;
progressInfo.m_ProgressCallback = NULL;
progressInfo.m_KillCallback = NULL;
progressInfo.m_pCallbackData = NULL;

int nRetVal = CompressFile(
    "input.wav",              // Input filename
    "output.ape",             // Output filename
    APE_COMPRESSION_LEVEL_NORMAL,
    &progressInfo,
    1,                        // Threads
    NULL                      // ID3v2 tag
);

if (nRetVal == 0) {
    printf("Compression successful!\n");
}
```

## Reading Tags (ID3/APE Tags)

```cpp
#include "All.h"
#include "IAPETag.h"
using namespace APE;

// Create tag reader
IAPETag *pTag = CreateIAPETagFromFilename(L"input.ape", true);

if (pTag) {
    // Check tag types
    bool hasID3 = pTag->GetHasID3Tag();
    bool hasAPE = pTag->GetHasAPETag();

    // Read specific fields
    wchar_t buffer[1024];
    int chars = 1024;

    // Title
    if (pTag->GetFieldString(L"Title", buffer, &chars) == 0) {
        wprintf(L"Title: %s\n", buffer);
    }

    // Artist
    chars = 1024;
    if (pTag->GetFieldString(L"Artist", buffer, &chars) == 0) {
        wprintf(L"Artist: %s\n", buffer);
    }

    // Album
    chars = 1024;
    if (pTag->GetFieldString(L"Album", buffer, &chars) == 0) {
        wprintf(L"Album: %s\n", buffer);
    }

    // Iterate all fields
    for (int i = 0; ; i++) {
        IAPETagField *pField = pTag->GetTagField(i);
        if (pField == NULL) break;

        const wchar_t *name = pField->GetFieldName();
        const char *value = pField->GetFieldValue();
        int valueSize = pField->GetFieldValueSize();

        if (valueSize < 128) {
            printf("  %S: %s\n", name, value);
        }
    }

    delete pTag;
}
```

## Converting Between Formats

```cpp
// APE to WAV
DecompressFileW(L"input.ape", L"output.wav", &progressInfo, 1);

// WAV to APE
CompressFileW(L"input.wav", L"output.ape", APE_COMPRESSION_LEVEL_NORMAL,
              &progressInfo, 1, NULL);

// APE to APE (re-compress at different level)
ConvertFileW(L"input.ape", L"output.ape", APE_COMPRESSION_LEVEL_HIGH,
             &progressInfo, 1);
```

## Issues and Quirks

### 1. Thread Safety

The `IAPEDecompress` and `IAPECompress` interfaces are **NOT thread-safe**. You must not call methods from multiple threads simultaneously. For multi-threaded decoding:

```cpp
// Create separate decoder instances for each thread
IAPEDecompress *pDecoder1 = CreateIAPEDecompress(L"input.ape", &nRetVal);
IAPEDecompress *pDecoder2 = CreateIAPEDecompress(L"input.ape", &nRetVal);

// Or use SetNumberOfThreads for internal parallelism
pDecoder->SetNumberOfThreads(4);
```

### 2. Block vs Sample Terminology

APE uses "blocks" throughout the API, where a **block** = one sample from each channel. For stereo 16-bit audio:
- 1 block = 2 samples (L, R)
- 1 block = 4 bytes

This can be confusing because some documentation uses "samples" to mean individual channel values.

### 3. Seek Table Limitations

- The seek table is written at file creation time and cannot be resized
- `MAX_AUDIO_BYTES_UNKNOWN` allocates space for up to 2GB of audio (~4 hours at CD quality)
- If you know the exact size, specify it for better seek table efficiency

### 4. Memory Usage During Compression

Higher compression levels use significantly more memory:
- Fast: ~10MB
- Normal: ~20MB
- High: ~40MB
- Extra High: ~80MB
- Insane: ~160MB

### 5. Endianness

APE files are stored in **little-endian** format. On big-endian systems, you must byte-swap the audio data.

### 6. Floating Point Audio

APE supports floating-point audio (WAV_FORMAT_EXTENSIBLE with IEEE float). Set `bFloat = true` in `Start()` when encoding float data.

### 7. Error Handling

The decoder is resilient to corruption - it will output silence for corrupted frames rather than failing completely. However, the MD5 checksum in the header can verify file integrity:

```cpp
// Verify file integrity
int nResult = VerifyFile("input.ape", &progressInfo, false, 1);
if (nResult == 0) {
    printf("File is intact\n");
} else {
    printf("File may be corrupted\n");
}
```

### 8. Large File Support

- APE files can theoretically be up to 2^32 blocks
- At 44100Hz stereo 16-bit, this is ~13 hours
- For longer files, consider using APL (Monkey's Audio Link) files

### 9. Platform Considerations

- The SDK uses `__stdcall` calling convention on Windows
- On non-Windows platforms, you may need to adjust calling conventions
- The `str_utfn` type is `wchar_t` on Windows, but may be `char` on other platforms

### 10. Decoder State

After `GetData()` returns 0 blocks or an error, the decoder is in an undefined state. You must call `Seek()` before attempting to decode again.

## Building the SDK

### Linux/macOS

```bash
cmake .
cmake --build .
```

### Windows (Visual Studio)

Open `SDK.sln` and build the desired configuration.

### Windows (CMake)

```bash
cmake -B build -G "Visual Studio 17 2022"
cmake --build build --config Release
```

## API Reference

### Key Classes

| Class | Purpose |
|-------|---------|
| `IAPEDecompress` | Decoding and analysis |
| `IAPECompress` | Encoding |
| `IAPEInfo` | File information queries |
| `IAPETag` | Tag reading/writing |

### Key Functions

| Function | Purpose |
|----------|---------|
| `CreateIAPEDecompress()` | Create decoder instance |
| `CreateIAPECompress()` | Create encoder instance |
| `CreateIAPETagFromFilename()` | Read tags from file |
| `CompressFile()` | Simple file compression |
| `DecompressFile()` | Simple file decompression |
| `VerifyFile()` | Verify file integrity |
| `FillWaveFormatEx()` | Fill WAV format structure |

### Error Codes

| Code | Name | Description |
|------|------|-------------|
| 0 | ERROR_SUCCESS | No error |
| -1 | ERROR_INVALID_INPUT | Invalid input |
| -2 | ERROR_UNSUPPORTED_COMPRESSION_LEVEL | Unknown compression level |
| -3 | ERROR_INVALID_CRC | CRC check failed |
| -4 | ERROR_INSUFFICIENT_DATA | Not enough data |
| -5 | ERROR_TOO_MUCH_DATA | Too much data (exceeds max) |

## License

Monkey's Audio SDK is licensed under the 3-clause BSD license.
See: https://monkeysaudio.com/license.html
