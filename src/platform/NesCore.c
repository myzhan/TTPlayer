#include "NesCore.h"
#include "emulator.h"

struct NesCore {
    Emulator *emulator;
    unsigned buttons;
};

static bool validHeader(const uint8_t *rom, size_t size) {
    if (size < 16 || size > NES_ROM_LIMIT || memcmp(rom, "NES\x1a", 4) != 0) return false;
    const size_t offset = (rom[6] & 4) ? 528 : 16;
    size_t prg = rom[4];
    const size_t chr = rom[5];
    if ((rom[7] & 12) == 8) {
        // 核心只支持线性 PRG 长度、低字节 CHR 长度和固定大小的 RAM。
        if ((rom[9] & 0xf0) || (rom[9] & 15) == 15) return false;
        prg |= (size_t)(rom[9] & 15) << 8;
        if ((rom[10] & 15) > 10 || (rom[10] >> 4) > 10 || (rom[11] & 15) > 9 || (rom[11] >> 4) > 9) return false;
        if (!chr && (rom[11] & 15) < 7 && (rom[11] >> 4) < 7) return false;
    } else if (rom[8] > 8) {
        return false;
    }
    // 核心靠文件长度识别 trainer；不把带杂项 ROM 的镜像误作不带 trainer 的卡带。
    if (offset == 528 && size % 8192 != offset) return false;
    return prg != 0 && offset + prg * 16384 + chr * 8192 <= size;
}

static void readJoypad(SystemInput *input, void *userData, bool strobe) {
    (void)strobe;
    const NesCore *core = userData;
    *input = (SystemInput){0};
    input->port[0].joyp = (JoypadInput){
        .down = (core->buttons & NES_DOWN) != 0,
        .up = (core->buttons & NES_UP) != 0,
        .left = (core->buttons & NES_LEFT) != 0,
        .right = (core->buttons & NES_RIGHT) != 0,
        .start = (core->buttons & NES_START) != 0,
        .select = (core->buttons & NES_SELECT) != 0,
        .B = (core->buttons & NES_B) != 0,
        .A = (core->buttons & NES_A) != 0,
    };
}

NesCore *nesCoreOpen(uint8_t *rom, size_t size) {
    if (!rom || !validHeader(rom, size)) return NULL;
    NesCore *core = calloc(1, sizeof(*core));
    if (!core) return NULL;
    const EmulatorInit init = {.rom = {rom, size}, .audio_frequency = NES_AUDIO_RATE, .audio_frames = 2048};
    core->emulator = emulator_new(&init);
    if (!core->emulator) {
        free(core);
        return NULL;
    }
    emulator_set_joypad_callback(core->emulator, readJoypad, core);
    return core;
}

void nesCoreClose(NesCore *core) {
    if (!core) return;
    // 上游 emulator_delete 只销毁核心和 PPU 表，不释放采样缓冲。
    free(emulator_get_audio_buffer(core->emulator)->data);
    emulator_delete(core->emulator);
    free(core);
}

uint64_t nesCoreFrameNs(const NesCore *core) {
    const Emulator *emu = core->emulator;
    return UINT64_C(1000000000) * emu->master_ticks_per_frame / emu->master_ticks_per_second;
}

int nesCoreFrame(NesCore *core, unsigned buttons, uint32_t *pixels, const float **audio) {
    core->buttons = buttons;
    Emulator *emu = core->emulator;
    AudioBuffer *buffer = emulator_get_audio_buffer(emu);
    buffer->position = buffer->data;
    const Ticks limit = emulator_get_ticks(emu) + 2 * (Ticks)emu->master_ticks_per_frame;
    const EmulatorEvent event = emulator_run_until(emu, limit);
    if (!(event & EMULATOR_EVENT_NEW_FRAME) || (event & EMULATOR_EVENT_INVALID_OPCODE)) return -1;
    emulator_convert_frame_buffer(emu, pixels);
    *audio = buffer->data;
    return (int)audio_buffer_get_frames(buffer);
}
