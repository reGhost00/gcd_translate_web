"""
One-shot fix script for the 4 active call sites of
mac_decoder_ape_working() in libs/srcs/decoder.c.

The function signature is now:

    bool mac_decoder_ape_working(mac_decoder_t* dec,
                                 const uint8_t* ape,
                                 uint32_t* available,    /* in: win bytes; out: remaining unconsumed */
                                 uint8_t** output,
                                 uint32_t* produced,
                                 mac_error_t** err);

Each call site must:
  * pass the in-window size via *available (an in-out parameter),
  * and recompute `consumed = in_size - available` after the call.

We MUST NOT touch the four `#ifdef _old` blocks.
"""

import sys
import pathlib

PATH = pathlib.Path(r"D:\dev\MAC_1318_SDK\cmac\libs\srcs\decoder.c")
src = PATH.read_text(encoding="utf-8")

# ---------------------------------------------------------------------------
# Edit #1 — mac_decoder_push_submit_blocks_working (active, around L873-898)
# ---------------------------------------------------------------------------
OLD_1 = (
    "static bool mac_decoder_push_submit_blocks_working(mac_decoder_t* dec, uint8_t** blob, const uint8_t** pcm, uint32_t* bytes, mac_error_t** err) {\n"
    "    uint8_t* base = *blob;\n"
    "    uint32_t available = *bytes;\n"
    "    uint32_t produced = 0;\n"
    "    uint8_t* pcm_out = NULL;\n"
    "    // if (MAC_UNLIKELY(!dec->ape_parsed)) {\n"
    "    //     /* Should be unreachable: constructors always start in PREPARE, and\n"
    "    //      * only prepare holds the parse step. Belt-and-suspenders guard. */\n"
    "    //     if (MAC_UNLIKELY(!mac_decoder_ensure_ape_parsed(dec, base, available, err)))\n"
    "    //         return false;\n"
    "    //     dec->state = E_DECODER_STATE_WORKING;\n"
    "    // }\n"
    "    if (MAC_UNLIKELY(!mac_decoder_ape_working(dec, base, &available, &pcm_out, &produced, err)))\n"
    "        return false;\n"
    "    if (!produced && dec->ape_frame_idx < dec->ape_info.total_frames) {\n"
    "            /* Incomplete window: do not mutate blob or bytes. */\n"
    "            mac_set_error_and_return(err, MAC_NEED_MORE_DATA, false);\n"
    "        }\n"
    "        /* available 出口是剩余字节数；caller 用 *bytes - available 算已消费 */\n"
    "        uint32_t consumed = *bytes - available;\n"
    "        *blob = base + consumed;\n"
    "        dec->ape_file_pos += consumed;\n"
    "        *bytes = produced;\n"
    "        if (pcm) *pcm = pcm_out;\n"
    "        return true;\n"
    "}\n"
)

NEW_1 = (
    "static bool mac_decoder_push_submit_blocks_working(mac_decoder_t* dec, uint8_t** blob, const uint8_t** pcm, uint32_t* bytes, mac_error_t** err) {\n"
    "    uint8_t* base = *blob;\n"
    "    uint32_t available = *bytes;\n"
    "    uint32_t produced = 0;\n"
    "    uint8_t* pcm_out = NULL;\n"
    "    // if (MAC_UNLIKELY(!dec->ape_parsed)) {\n"
    "    //     /* Should be unreachable: constructors always start in PREPARE, and\n"
    "    //      * only prepare holds the parse step. Belt-and-suspenders guard. */\n"
    "    //     if (MAC_UNLIKELY(!mac_decoder_ensure_ape_parsed(dec, base, available, err)))\n"
    "    //         return false;\n"
    "    //     dec->state = E_DECODER_STATE_WORKING;\n"
    "    // }\n"
    "    if (MAC_UNLIKELY(!mac_decoder_ape_working(dec, base, &available, &pcm_out, &produced, err)))\n"
    "        return false;\n"
    "    if (!produced && dec->ape_frame_idx < dec->ape_info.total_frames) {\n"
    "        /* Incomplete window: do not mutate blob or bytes. */\n"
    "        mac_set_error_and_return(err, MAC_NEED_MORE_DATA, false);\n"
    "    }\n"
    "    /* available 出口是剩余字节数；caller 用 *bytes - available 算已消费 */\n"
    "    uint32_t consumed = *bytes - available;\n"
    "    *blob = base + consumed;\n"
    "    dec->ape_file_pos += consumed;\n"
    "    *bytes = produced;\n"
    "    if (pcm) *pcm = pcm_out;\n"
    "    return true;\n"
    "}\n"
)

# ---------------------------------------------------------------------------
# Edit #2 — mac_decoder_push_finish (active, around L982-993)
# Inside the `if (E_DECODER_STATE_DONE != dec->state && blob && bytes && *bytes)` block.
# ---------------------------------------------------------------------------
OLD_2 = (
    "        uint32_t available = win_bytes;\n"
    "                uint32_t produced = 0;\n"
    "                uint8_t* pcm_out = NULL;  /* 不关心 PCM 起点 */\n"
    "                if (MAC_UNLIKELY(!mac_decoder_ape_working(dec, blob, &available, &pcm_out, &produced, err)))\n"
    "                    return false;\n"
    "                dec->ape_file_pos += available;\n"
)

NEW_2 = (
    "        uint32_t available = win_bytes;\n"
    "        uint32_t produced = 0;\n"
    "        uint8_t* pcm_out = NULL;  /* 不关心 PCM 起点 */\n"
    "        if (MAC_UNLIKELY(!mac_decoder_ape_working(dec, blob, &available, &pcm_out, &produced, err)))\n"
    "            return false;\n"
    "        dec->ape_file_pos += (win_bytes - available);\n"
)

# ---------------------------------------------------------------------------
# Edit #3 — mac_decoder_finish (pull path, around L1541-1550)
# ---------------------------------------------------------------------------
OLD_3 = (
    "            uint32_t available = win_bytes;\n"
    "                        uint32_t produced = 0;\n"
    "                        uint8_t* pcm_out = NULL;\n"
    "                        if (!mac_decoder_ape_working(dec, blob, &available, &pcm_out, &produced, err))\n"
    "                            return false;\n"
    "                        dec->ape_file_pos += available;\n"
)

NEW_3 = (
    "            uint32_t available = win_bytes;\n"
    "            uint32_t produced = 0;\n"
    "            uint8_t* pcm_out = NULL;\n"
    "            if (!mac_decoder_ape_working(dec, blob, &available, &pcm_out, &produced, err))\n"
    "                return false;\n"
    "            dec->ape_file_pos += (win_bytes - available);\n"
)

# ---------------------------------------------------------------------------
# Edit #4 — mac_decoder_process_frames (public API, around L1599-1633)
# Rename `consumed` to `available` (the in-out for the new signature), then
# recompute `consumed = in_size - available` after the call.
# ---------------------------------------------------------------------------
OLD_4 = (
    "    uint32_t in_size;\n"
    "    uint8_t* out_buf;\n"
    "    uint32_t produced = 0;\n"
    "    uint32_t consumed = 0;\n"
    "    mac_return_error_if_fail(dec && ape && *ape && bytes && *bytes, err, MAC_ERROR_BAD_PARAMETER);\n"
    "\n"
    "    in_size = *bytes;\n"
    "    out_buf = (pcm && *pcm) ? *pcm : NULL;\n"
    "    dec->process_mode = out_buf ? 1u : 0u;\n"
    "\n"
    "    if (E_DECODER_STATE_PREPARE == dec->state || !dec->ape_parsed) {\n"
    "        if (MAC_UNLIKELY(!mac_decoder_ensure_ape_parsed(dec, *ape, in_size, err))) {\n"
    "            dec->process_mode = 0;\n"
    "            return false;\n"
    "        }\n"
    "        dec->state = E_DECODER_STATE_WORKING;\n"
    "        dec->submit = mac_decoder_push_submit_blocks_working;\n"
    "    }\n"
    "    consumed = in_size;\n"
    "    if (MAC_UNLIKELY(!mac_decoder_ape_working(dec, *ape, &consumed, &out_buf, &produced, err))) {\n"
    "        dec->process_mode = 0;\n"
    "        return false;\n"
    "    }\n"
    "    if (!produced && dec->ape_frame_idx < dec->ape_info.total_frames) {\n"
    "        dec->process_mode = 0;\n"
    "        mac_set_error_and_return(err, MAC_NEED_MORE_DATA, false);\n"
    "    }\n"
    "    *ape += consumed;\n"
    "    dec->ape_file_pos += consumed;\n"
    "    *bytes = produced;\n"
    "    dec->process_mode = 0;\n"
    "    return true;\n"
    "}\n"
)

NEW_4 = (
    "    uint32_t in_size;\n"
    "    uint8_t* out_buf;\n"
    "    uint32_t produced = 0;\n"
    "    uint32_t available = 0;\n"
    "    mac_return_error_if_fail(dec && ape && *ape && bytes && *bytes, err, MAC_ERROR_BAD_PARAMETER);\n"
    "\n"
    "    in_size = *bytes;\n"
    "    out_buf = (pcm && *pcm) ? *pcm : NULL;\n"
    "    dec->process_mode = out_buf ? 1u : 0u;\n"
    "\n"
    "    if (E_DECODER_STATE_PREPARE == dec->state || !dec->ape_parsed) {\n"
    "        if (MAC_UNLIKELY(!mac_decoder_ensure_ape_parsed(dec, *ape, in_size, err))) {\n"
    "            dec->process_mode = 0;\n"
    "            return false;\n"
    "        }\n"
    "        dec->state = E_DECODER_STATE_WORKING;\n"
    "        dec->submit = mac_decoder_push_submit_blocks_working;\n"
    "    }\n"
    "    available = in_size;\n"
    "    if (MAC_UNLIKELY(!mac_decoder_ape_working(dec, *ape, &available, &out_buf, &produced, err))) {\n"
    "        dec->process_mode = 0;\n"
    "        return false;\n"
    "    }\n"
    "    if (!produced && dec->ape_frame_idx < dec->ape_info.total_frames) {\n"
    "        dec->process_mode = 0;\n"
    "        mac_set_error_and_return(err, MAC_NEED_MORE_DATA, false);\n"
    "    }\n"
    "    /* available 出口是窗口中剩余未消费的字节数 */\n"
    "    uint32_t consumed = in_size - available;\n"
    "    *ape += consumed;\n"
    "    dec->ape_file_pos += consumed;\n"
    "    *bytes = produced;\n"
    "    dec->process_mode = 0;\n"
    "    return true;\n"
    "}\n"
)

# ---------------------------------------------------------------------------
# Apply each edit with a uniqueness check.
# ---------------------------------------------------------------------------

def apply(text, old, new, label):
    n = text.count(old)
    if n == 0:
        raise RuntimeError(f"[{label}] old_text not found.")
    if n > 1:
        raise RuntimeError(f"[{label}] old_text matched {n} times; expected exactly 1.")
    return text.replace(old, new, 1)

results = []
for i, (o, n, lbl) in enumerate(
    [
        (OLD_1, NEW_1, "Edit#1 push_submit_blocks_working (active)"),
        (OLD_2, NEW_2, "Edit#2 push_finish (active)"),
        (OLD_3, NEW_3, "Edit#3 decoder_finish (pull path)"),
        (OLD_4, NEW_4, "Edit#4 process_frames (public API)"),
    ],
    start=1,
):
    before_count = src.count(o)
    if before_count != 1:
        results.append((i, lbl, False, f"matches={before_count}"))
        print(f"[FAIL] {lbl}: old_text matches={before_count} (expected 1)")
        continue
    src = src.replace(o, n, 1)
    after_count = src.count(o)
    results.append((i, lbl, True, "ok"))
    print(f"[OK]   {lbl}: replaced (post-replace matches={after_count})")

PATH.write_text(src, encoding="utf-8")

# Sanity: make sure we never touched _old blocks.
# The _old blocks for these four functions are easily identified by their
# pre-edit text — they are simply not modified.  Spot-check by counting the
# occurrence of the OLD patterns *as they existed pre-edit* in the new file.
# After our edits, OLD_1/2/3/4 should be 0 each.  The unique _old block
# markers (e.g. `if (MAC_UNLIKELY(!mac_decoder_ape_working(dec, base, win, &consumed`))
# should still be present in the _old block of push_submit_blocks_working.
_old_check = src.count(
    "if (MAC_UNLIKELY(!mac_decoder_ape_working(dec, base, win, &consumed, &produced, pcm, NULL, 0, err)))"
)
print(f"[CHK]  _old push_submit_blocks_working signature line still present: {_old_check} (expected >=1)")

print("\nSummary:")
for i, lbl, ok, info in results:
    print(f"  Edit#{i} {lbl}: {'OK' if ok else 'FAIL'} ({info})")
