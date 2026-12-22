#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    NES_WIDTH = 256,
    NES_HEIGHT = 240,
    NES_AUDIO_RATE = 48000,
    NES_ROM_LIMIT = 16 * 1024 * 1024,
    NES_A = 1 << 0,
    NES_B = 1 << 1,
    NES_SELECT = 1 << 2,
    NES_START = 1 << 3,
    NES_UP = 1 << 4,
    NES_DOWN = 1 << 5,
    NES_LEFT = 1 << 6,
    NES_RIGHT = 1 << 7
};

typedef struct NesCore NesCore;

// ROM 缓冲由调用方持有，必须比核心存活更久。
NesCore *nesCoreOpen(uint8_t *rom, size_t size);
void nesCoreClose(NesCore *core);
uint64_t nesCoreFrameNs(const NesCore *core);
// 输出一帧 RGBA8888；音频由核心持有，下一帧开始时失效。负数表示无法继续执行。
int nesCoreFrame(NesCore *core, unsigned buttons, uint32_t *pixels, const float **audio);

#ifdef __cplusplus
}
#endif
