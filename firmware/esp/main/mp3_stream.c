// MP3 のストリーム再生（mp3_stream.h）。
//
// 入力は IN_CAP のバッファに溜め、半分を切ったら読み足す。minimp3 は同期を確かめるのに
// 後ろの数フレームを見るので、バッファにはいつも数 KB 以上あるようにする
// （128kbps で 1 フレーム 418 バイト、320kbps で 1044 バイト）。
// 先頭の ID3v2 タグ（カバー画像で数百 KB になることがある）は読み捨てる。

#include "mp3_stream.h"

#include <stdio.h>
#include <string.h>

#include "minimp3.h"

#define IN_CAP (16 * 1024)

typedef struct {
    mp3dec_t dec;
    int16_t pcm[MINIMP3_MAX_SAMPLES_PER_FRAME];
    uint8_t in[IN_CAP];
} work_t;

size_t mp3_stream_work_size(void) { return sizeof(work_t); }

// ID3v2 タグ全体（ヘッダ・フッタ込み）の長さ。タグでなければ 0
static size_t id3v2_size(const uint8_t *p, int len) {
    if (len < 10 || memcmp(p, "ID3", 3) != 0) return 0;
    if ((p[6] | p[7] | p[8] | p[9]) & 0x80) return 0;  // syncsafe でない
    size_t size = ((size_t)p[6] << 21) | ((size_t)p[7] << 14) | ((size_t)p[8] << 7) | p[9];
    return size + 10 + ((p[5] & 0x10) ? 10 : 0);
}

mp3_stream_result_t mp3_stream_play(const mp3_stream_io_t *io, void *work, char *err, size_t err_cap) {
    work_t *w = work;
    mp3dec_init(&w->dec);
    int start = 0, end = 0;  // w->in[start..end) が未処理
    bool eof = false, first = true;
    size_t skip = 0;   // まだ読み捨てるバイト数（ID3v2）
    long frames = 0;   // 音が出たフレーム数

    for (;;) {
        if (io->cancelled(io->ctx)) return MP3_STREAM_CANCELLED;

        // 読み足す（最初は満杯まで）
        if (!eof && (end - start < IN_CAP / 2 || (first && end < IN_CAP))) {
            memmove(w->in, w->in + start, end - start);
            end -= start;
            start = 0;
            int r = io->read(io->ctx, w->in + end, IN_CAP - end, err, err_cap);
            if (r < 0) return MP3_STREAM_ERROR;
            if (r == 0) {
                eof = true;
            } else {
                end += r;
            }
            continue;
        }
        if (first) {
            first = false;
            skip = id3v2_size(w->in, end);
        }
        if (skip) {
            size_t n = (size_t)(end - start) < skip ? (size_t)(end - start) : skip;
            start += n;
            skip -= n;
            if (skip && eof) break;
            continue;
        }
        if (end - start <= 0) break;

        mp3dec_frame_info_t info = {0};
        int samples = mp3dec_decode_frame(&w->dec, w->in + start, end - start, w->pcm, &info);
        if (info.frame_bytes <= 0) {
            // 足りない（終わりの端切れ）
            if (eof) break;
            // 読み足しても変わらないはずはないが、念のため 1 バイト進めて無限ループを避ける
            start++;
            continue;
        }
        start += info.frame_bytes;
        if (samples > 0) {
            frames++;
            if (io->write(io->ctx, w->pcm, samples, info.channels, info.hz, err, err_cap) != 0) {
                return MP3_STREAM_ERROR;
            }
        }
    }
    if (frames == 0) {
        snprintf(err, err_cap, "MP3 として読めません");
        return MP3_STREAM_ERROR;
    }
    return MP3_STREAM_OK;
}
