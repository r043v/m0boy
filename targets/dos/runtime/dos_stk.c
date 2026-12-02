#include "dos_stk.h"

#include <string.h>

static uint32_t read_le(const DosX86Bus *bus, uint32_t address, unsigned width) {
    uint32_t value = 0;
    for (unsigned i = 0; i < width; ++i)
        value |= (uint32_t)bus->read(bus->context, address + i) << (8 * i);
    return value;
}

static uint32_t far_linear(uint32_t pointer) {
    return ((pointer >> 16) << 4) + (pointer & 0xffff);
}

// STK argument lists store the segment word before the offset word.
static uint32_t argument_pointer(const DosX86Bus *bus, uint32_t address) {
    uint32_t pointer = read_le(bus, address, 4);
    return far_linear((pointer << 16) | (pointer >> 16));
}

static bool fits(const DosStk *stk, uint32_t address, uint32_t bytes) {
    return address <= stk->ram_size && bytes <= stk->ram_size - address;
}

static void write_word(const DosX86Bus *bus, uint32_t address, uint16_t value) {
    bus->write(bus->context, address, value);
    bus->write(bus->context, address + 1, value >> 8);
}

static bool play(DosStk *stk, const DosX86Bus *bus, uint32_t args) {
    if (!fits(stk, args, 4)) return false;
    uint32_t descriptor = argument_pointer(bus, args);
    if (!fits(stk, descriptor, 16)) return false;
    uint32_t file = far_linear(read_le(bus, descriptor, 4));
    if (!fits(stk, file, 50)) return false;
    static const char signature[] = "DiamondWare Digitized\n";
    for (unsigned i = 0; i < sizeof signature; ++i)
        if (bus->read(bus->context, file + i) != (uint8_t)signature[i]) return false;
    unsigned rate = read_le(bus, file + 32, 2);
    unsigned channels = read_le(bus, file + 34, 1), bits = read_le(bus, file + 35, 1);
    uint32_t length = read_le(bus, file + 38, 4), frames = read_le(bus, file + 42, 4);
    uint32_t offset = read_le(bus, file + 46, 4);
    if (read_le(bus, file + 31, 1) || !rate || (channels != 1 && channels != 2) ||
        (bits != 8 && bits != 16) || offset < 50 || !fits(stk, file, offset) ||
        !fits(stk, file + offset, length) || !frames || frames > length / (channels * (bits / 8)))
        return false;
    unsigned slot = 0;
    while (slot < DOS_STK_VOICES && stk->voices[slot].id) ++slot;
    if (slot == DOS_STK_VOICES) { stk->error = 13; return false; }
    if (++stk->next_id < 10) stk->next_id = 10;
    stk->voices[slot] = (DosStkVoice){ .data = file + offset, .frames = frames,
        .rate = rate, .id = stk->next_id, .repeats = read_le(bus, descriptor + 4, 2),
        .channels = channels, .bits = bits };
    write_word(bus, descriptor + 10, stk->next_id);
    return true;
}

static bool music_next(DosStkMusic *music, const DosX86Bus *bus) {
    if (!music->remaining) {
        if (music->repeats && !--music->repeats) return false;
        music->cursor = music->start;
        music->remaining = music->events;
        memset(music->voices, 0, sizeof music->voices);
    }
    music->delay = 0;
    for (unsigned i = 0; i < 5 && music->cursor < music->end; ++i) {
        unsigned byte = read_le(bus, music->cursor++, 1);
        if (music->delay > UINT32_MAX >> 7) return false;
        music->delay = (music->delay << 7) | (byte & 127);
        if (!(byte & 128)) return true;
    }
    return false;
}

static bool music_play(DosStk *stk, const DosX86Bus *bus, uint32_t args) {
    if (!fits(stk, args, 4)) return false;
    uint32_t descriptor = argument_pointer(bus, args);
    if (!fits(stk, descriptor, 6)) return false;
    uint32_t file = far_linear(read_le(bus, descriptor, 4));
    if (!fits(stk, file, 52)) return false;
    static const char signature[] = "DiamondWare Music";
    for (unsigned i = 0; i < sizeof signature; ++i)
        if (bus->read(bus->context, file + i) != (uint8_t)signature[i]) return false;
    uint32_t length = read_le(bus, file + 24, 4), events = read_le(bus, file + 28, 4);
    uint32_t patches = read_le(bus, file + 32, 4), stream = read_le(bus, file + 36, 4);
    if (patches < 52 || patches > stream || !length || !events || events > length / 2 ||
        !fits(stk, file, stream) || !fits(stk, file + stream, length) ||
        read_le(bus, file + 44, 2) != 1) return false;
    stk->music = (DosStkMusic){ .start = file + stream, .end = file + stream + length,
        .patches = file + patches, .cursor = file + stream, .events = events,
        .remaining = events, .repeats = read_le(bus, descriptor + 4, 2) };
    return stk->music.active = music_next(&stk->music, bus);
}

static uint32_t music_step(unsigned pitch) {
    uint64_t frequency = (uint64_t)49716 * (pitch & 1023) << ((pitch >> 10) & 7);
    return (uint32_t)((frequency << 12) / DOS_AUDIO_RATE);
}

static void music_tick(DosStkMusic *music, const DosX86Bus *bus) {
    if (music->delay && --music->delay) return;
    static const uint8_t widths[] = {4, 1, 1, 2, 0, 2, 3, 0};
    for (unsigned event = 0; event < 1024; ++event) {
        if (music->cursor >= music->end) break;
        unsigned op = read_le(bus, music->cursor++, 1);
        if (op >= sizeof widths || widths[op] > music->end - music->cursor) break;
        uint32_t args = music->cursor;
        unsigned channel = widths[op] ? read_le(bus, args + (op == 3), 1) : 0;
        if (channel < sizeof music->voices / sizeof music->voices[0]) {
            DosStkFmVoice *voice = &music->voices[channel];
            switch (op) {
            case 0:
                voice->carrier = voice->modulator = 0;
                voice->level = 0;
                voice->attacking = true;
                voice->velocity = read_le(bus, args + 1, 1) / 255.0f;
                voice->step = music_step(read_le(bus, args + 2, 2));
                voice->keyed = true;
                break;
            case 2: voice->keyed = false; break;
            case 3: {
                uint32_t offset = 11 * read_le(bus, args, 1);
                if (offset + sizeof voice->patch <= music->start - music->patches) {
                    uint32_t patch = music->patches + offset;
                    for (unsigned i = 0; i < sizeof voice->patch; ++i)
                        voice->patch[i] = read_le(bus, patch + i, 1);
                }
                voice->gain = 1;
                break;
            }
            case 5: voice->gain = read_le(bus, args + 1, 1) / 127.0f; break;
            case 6: voice->step = music_step(read_le(bus, args + 1, 2)); break;
            }
        }
        music->cursor += widths[op];
        --music->remaining;
        if (!music_next(music, bus)) break;
        if (music->delay) return;
    }
    music->active = false;
}

// A two-operator FM voice with a parabolic sine approximation and OPL patch ratios.
static float wave(uint32_t phase, unsigned shape) {
    float x = (int32_t)(phase >> 16) / 32768.0f - 1.0f;
    float sample = 4.0f * x * (1.0f - (x < 0 ? -x : x));
    switch (shape & 3) {
    case 1: return sample > 0 ? sample : 0;
    case 2: return sample < 0 ? -sample : sample;
    case 3: return phase & UINT32_C(0x40000000) ? 0 : (sample < 0 ? -sample : sample);
    default: return sample;
    }
}

static int32_t music_sample(DosStk *stk, const DosX86Bus *bus) {
    DosStkMusic *music = &stk->music;
    if (!music->active || music->paused) return 0;
    uint64_t period = (uint64_t)DOS_AUDIO_RATE * (stk->music_divisor ? stk->music_divisor : 65536);
    music->phase += 1193182;
    if (music->phase >= period) {
        music->phase %= period;
        music_tick(music, bus);
        if (!music->active) return 0;
    }
    static const uint8_t ratios2[] = {1, 2, 4, 6, 8, 10, 12, 14, 16, 18, 20, 20, 24, 24, 30, 30};
    float mix = 0;
    for (unsigned i = 0; i < sizeof music->voices / sizeof music->voices[0]; ++i) {
        DosStkFmVoice *v = &music->voices[i];
        if (!v->keyed && v->level <= 0.0001f) continue;
        unsigned attack = v->patch[5] >> 4, decay = v->patch[5] & 15, release = v->patch[7] & 15;
        if (!v->keyed) v->level *= 1.0f - (release + 1) * (release + 1) / 90000.0f;
        else if (v->level < 0.995f && v->attacking)
            v->level += (1.0f - v->level) * (attack + 1) * (attack + 1) / 24000.0f;
        else {
            v->attacking = false;
            float sustain = (15 - (v->patch[7] >> 4)) / 15.0f;
            v->level += (sustain - v->level) * (decay + 1) * (decay + 1) / 120000.0f;
        }
        v->modulator += (v->step >> 1) * ratios2[v->patch[0] & 15];
        v->carrier += (v->step >> 1) * ratios2[v->patch[1] & 15];
        float modulator = wave(v->modulator, v->patch[8]) * (63 - (v->patch[2] & 63)) / 63.0f;
        int32_t modulation = (int32_t)(modulator * (1 + ((v->patch[10] >> 1) & 7)) * 120000000.0f);
        float signal = v->patch[10] & 1 ? wave(v->carrier, v->patch[9]) + modulator :
                                        wave(v->carrier + (uint32_t)modulation, v->patch[9]);
        mix += signal * v->level * v->gain * v->velocity * (63 - (v->patch[3] & 63)) / 63.0f;
    }
    return (int32_t)(mix * 4200.0f * stk->music_volume / 255.0f);
}

bool dos_stk_call(DosStk *stk, const DosX86Bus *bus, DosX86 *cpu) {
    if (!bus->write || (uint16_t)cpu->reg[X86_EBX] != 0x6969) return false;
    unsigned command = cpu->reg[X86_EBX] >> 16;
    uint16_t input = cpu->reg[X86_EAX], result = 1;
    uint32_t args = far_linear(cpu->reg[X86_EAX]);
    switch (command) {
    case 0: result = stk->error; break;
    case 1: break;
    case 4:
        stk->music.active = false;
        memset(stk->voices, 0, sizeof stk->voices);
        break;
    case 2: { // Sound Kit device capabilities.
        if (!fits(stk, args, 8)) return false;
        uint32_t out = argument_pointer(bus, args + 4);
        if (!fits(stk, out, 64)) return false;
        for (unsigned i = 0; i < 64; ++i) bus->write(bus->context, out + i, 0);
        break;
    }
    case 3: // Initialize.
        stk->volume = stk->music_volume = 255;
        stk->digital_rate = 11025;
        break;
    case 5: result = input == 0x6969 ? 11 : 0; break;
    case 6: stk->volume = input > 255 ? 255 : input; break;
    case 7: stk->music_volume = input > 255 ? 255 : input; break;
    case 8:
        stk->error = 10;
        if (!play(stk, bus, args)) result = 0;
        else stk->error = 0;
        break;
    case 9: { // Query a digital voice by its playback ID.
        if (!fits(stk, args, 6)) return false;
        uint32_t out = argument_pointer(bus, args + 2);
        if (!fits(stk, out, 2)) return false;
        uint16_t id = read_le(bus, args, 2), status = 0;
        for (unsigned i = 0; i < DOS_STK_VOICES; ++i)
            if (id && stk->voices[i].id == id) status = 1;
        write_word(bus, out, status);
        break;
    }
    case 10: stk->digital_rate = input ? input : 11025; break;
    case 11: {
        if (!fits(stk, args, 4)) return false;
        uint32_t out = argument_pointer(bus, args);
        if (!fits(stk, out, 2)) return false;
        write_word(bus, out, stk->digital_rate);
        break;
    }
    case 12: { // Validate the DWD header copied by the protected-mode wrapper.
        if (!fits(stk, args, 8)) return false;
        uint32_t file = argument_pointer(bus, args), out = argument_pointer(bus, args + 4);
        if (!fits(stk, file, 50) || !fits(stk, out, 2)) return false;
        static const char signature[] = "DiamondWare Digitized\n";
        result = 1;
        for (unsigned i = 0; i < sizeof signature; ++i)
            if (bus->read(bus->context, file + i) != (uint8_t)signature[i]) result = 0;
        write_word(bus, out, result ? 0 : 1);
        stk->error = result ? 0 : 10;
        break;
    }
    case 13:
        for (unsigned i = 0; i < DOS_STK_VOICES; ++i)
            if (stk->voices[i].id == input) stk->voices[i].id = 0;
        break;
    case 15:
        memset(stk->voices, 0, sizeof stk->voices);
        break;
    case 16: stk->digital_paused = true; break;
    case 17: stk->digital_paused = false; break;
    case 18:
        result = music_play(stk, bus, args);
        stk->error = result ? 0 : 17;
        break;
    case 19: {
        if (!fits(stk, args, 4)) return false;
        uint32_t out = argument_pointer(bus, args);
        if (!fits(stk, out, 2)) return false;
        write_word(bus, out, stk->music.active ? 1 : 0);
        break;
    }
    case 20: stk->music.active = false; break;
    case 21: stk->music.paused = true; break;
    case 22: stk->music.paused = false; break;
    case 23:
        if (input > 3) result = 0;
        else stk->music_divisor = 65536u >> input;
        break;
    case 24: stk->music_divisor = 65536; break;
    default: return false;
    }
    cpu->reg[X86_ECX] = result;
    return true;
}

void dos_stk_mix(DosStk *stk, const DosX86Bus *bus, unsigned frames) {
    int16_t output[256 * 2];
    while (frames) {
        unsigned batch = frames < 256 ? frames : 256;
        for (unsigned i = 0; i < batch; ++i) {
            int32_t mix[2] = {0, 0};
            for (unsigned ch = 0; ch < DOS_STK_VOICES; ++ch) {
                DosStkVoice *v = &stk->voices[ch];
                if (!v->id || stk->digital_paused) continue;
                unsigned bytes = v->bits / 8;
                uint32_t address = v->data + v->cursor * v->channels * bytes;
                for (unsigned side = 0; side < 2; ++side) {
                    uint32_t raw = read_le(bus, address + (v->channels == 2 ? side * bytes : 0), bytes);
                    int32_t value = bytes == 1 ? ((int32_t)(raw ^ 128) - 128) * 256 :
                                                 (int32_t)(raw ^ 32768) - 32768;
                    mix[side] += value;
                }
                v->fraction += v->rate;
                while (v->fraction >= DOS_AUDIO_RATE && v->id) {
                    v->fraction -= DOS_AUDIO_RATE;
                    if (++v->cursor == v->frames) {
                        v->cursor = 0;
                        if (v->repeats && !--v->repeats) v->id = 0;
                    }
                }
            }
            int32_t music = music_sample(stk, bus);
            for (unsigned side = 0; side < 2; ++side) {
                int32_t value = mix[side] * stk->volume / 255 + music;
                output[2 * i + side] = value > 32767 ? 32767 : value < -32768 ? -32768 : value;
            }
        }
        if (bus->audio) bus->audio(bus->context, output, batch);
        frames -= batch;
    }
}
