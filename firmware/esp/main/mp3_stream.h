// MP3 を取得しながら少しずつデコードする（ESP-IDF に依存しない。読み書きは呼び出し側）。
// デコーダは components/minimp3（CC0）
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    void *ctx;
    // 読めたバイト数 / 0: 終わり / 負: 失敗（err に書く）
    int (*read)(void *ctx, uint8_t *buf, int cap, char *err, size_t err_cap);
    // PCM（16bit、channels チャンネルのインターリーブ、samples はチャンネルあたり）。
    // 0: 続ける / 0 以外: 失敗（err に書く）
    int (*write)(void *ctx, const int16_t *pcm, int samples, int channels, int hz, char *err,
                 size_t err_cap);
    // true なら止める（stop や次の play に置き換えられた）
    bool (*cancelled)(void *ctx);
} mp3_stream_io_t;

typedef enum { MP3_STREAM_OK = 0, MP3_STREAM_CANCELLED = 1, MP3_STREAM_ERROR = -1 } mp3_stream_result_t;

// デコーダと入出力のバッファに要るバイト数（呼び出し側が確保して渡す。PSRAM でよい）
size_t mp3_stream_work_size(void);

// 最後まで（または止められる・失敗するまで）読んでデコードして書く。
// work は mp3_stream_work_size() バイト（16 バイト境界）
mp3_stream_result_t mp3_stream_play(const mp3_stream_io_t *io, void *work, char *err, size_t err_cap);
