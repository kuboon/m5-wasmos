// minimp3 の実装をここで 1 回だけ展開する（MP3 だけ。RISC-V なので SIMD なし）
#define MINIMP3_IMPLEMENTATION
#define MINIMP3_ONLY_MP3
#define MINIMP3_NO_SIMD
#include "minimp3.h"
