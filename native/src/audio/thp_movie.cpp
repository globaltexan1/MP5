// The movies (THP), decoded natively.
//
// - THPVideoDecode: aurora's decoder (lib/dolphin/thp/THPDec.cpp, MIT) on the game's own
//   buffers. It writes Y, U and V as the GameCube's tiled I8 textures, which are plain
//   bytes, so the game's buffers take them as they are. The game's own decoder (translated)
//   fails on every frame here ("Fail to decode video data"), and the frame's sound, which
//   comes after its picture, was then never decoded.
// - THPAudioDecode: ported from aurora's lib/dolphin/thp/THPAudio.cpp (MIT), working on the
//   game's memory: the samples are written big-endian, as the game reads them.
//
// Las películas (THP), decodificadas de forma nativa.
//
// A frame's audio: a header of 80 bytes (the offset of the second channel's data, the
// sample count, each channel's 8 predictor pairs and its two starting samples), then each
// channel's ADPCM data, 8-byte blocks of a predictor/scale byte and 14 nibbles.

#include "guest_memory.h"
#include "native_functions.h"
#include "runtime_log.h"

#include <aurora/thp.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>

namespace {

constexpr uint32_t HEADER_SIZE = 80;

struct Channel {
    std::array<std::array<int16_t, 2>, 8> coefficients{};
    int16_t yn1 = 0;
    int16_t yn2 = 0;
};

Channel read_channel(uint32_t frame, uint32_t coefficients_offset, uint32_t history_offset) {
    Channel channel;
    for (uint32_t predictor = 0; predictor < 8; ++predictor) {
        for (uint32_t i = 0; i < 2; ++i) {
            channel.coefficients[predictor][i] =
                static_cast<int16_t>(guest_memory::read16(frame + coefficients_offset + (predictor * 2 + i) * 2));
        }
    }
    channel.yn1 = static_cast<int16_t>(guest_memory::read16(frame + history_offset));
    channel.yn2 = static_cast<int16_t>(guest_memory::read16(frame + history_offset + 2));
    return channel;
}

// Decodes `count` samples of one channel from `encoded` (host bytes) to every `stride`-th
// 16-bit sample at `output` (host bytes, big-endian).
void decode_channel(uint8_t* output, uint32_t stride, const uint8_t* encoded, uint32_t count, Channel channel) {
    uint32_t cursor = 1;
    uint32_t nibble_offset = 2;
    uint8_t predictor = (encoded[0] >> 4) & 7;
    uint8_t scale = encoded[0] & 15;
    for (uint32_t i = 0; i < count; ++i) {
        if ((nibble_offset & 15) == 0) {
            const uint8_t header = encoded[cursor++];
            predictor = (header >> 4) & 7;
            scale = header & 15;
            nibble_offset += 2;
        }
        uint8_t nibble;
        if (nibble_offset & 1) {
            nibble = encoded[cursor++] & 15;
        } else {
            nibble = encoded[cursor] >> 4;
        }
        ++nibble_offset;
        const int64_t sample = nibble >= 8 ? int64_t{nibble} - 16 : int64_t{nibble};
        const auto& coefficient = channel.coefficients[predictor];
        const int64_t accumulated = int64_t{coefficient[1]} * channel.yn2 + int64_t{coefficient[0]} * channel.yn1 +
                                    sample * (int64_t{1} << scale) * 2048;
        const int64_t rounded = std::clamp<int64_t>(accumulated * 32 + 0x8000, std::numeric_limits<int32_t>::min(),
                                                    std::numeric_limits<int32_t>::max());
        const auto decoded = static_cast<int16_t>(static_cast<int32_t>(rounded) >> 16);
        uint8_t* out = output + static_cast<size_t>(i) * stride * 2;
        out[0] = static_cast<uint8_t>(static_cast<uint16_t>(decoded) >> 8);
        out[1] = static_cast<uint8_t>(decoded);
        channel.yn2 = channel.yn1;
        channel.yn1 = decoded;
    }
}

// u32 THPAudioDecode(s16* buffer, u8* audioFrame, s32 flag): flag 1 writes one channel after
// the other, otherwise they are interleaved. Returns the samples per channel.
uint32_t THPAudioDecodeNative(uint32_t buffer, uint32_t frame, uint32_t flag) {
    if (buffer == 0 || frame == 0) {
        return 0;
    }
    const uint32_t second_channel_offset = guest_memory::read32(frame);
    const uint32_t count = guest_memory::read32(frame + 4);
    // Generous bound for the encoded data: 8 bytes per 14 samples, each channel.
    const uint32_t encoded_bytes = (count + 13) / 14 * 8 + 8;
    const uint8_t* first_data = guest_memory::host_pointer(frame + HEADER_SIZE, encoded_bytes);
    uint8_t* output = guest_memory::host_pointer(buffer, count * 4);
    if (first_data == nullptr || output == nullptr || count > 0x10000) {
        runtime_log::warning("thp", "audio frame at 0x%08X (%u samples) or buffer 0x%08X out of memory", frame,
                             count, buffer);
        return 0;
    }
    const uint32_t stride = flag == 1 ? 1 : 2;
    uint8_t* right_output = output;
    uint8_t* left_output = flag == 1 ? output + count * 2 : output + 2;
    decode_channel(left_output, stride, first_data, count, read_channel(frame, 8, 72));
    if (second_channel_offset == 0) {
        for (uint32_t i = 0; i < count; ++i) {
            right_output[i * stride * 2] = left_output[i * stride * 2];
            right_output[i * stride * 2 + 1] = left_output[i * stride * 2 + 1];
        }
    } else {
        const uint8_t* second_data =
            guest_memory::host_pointer(frame + HEADER_SIZE + second_channel_offset, encoded_bytes);
        if (second_data != nullptr) {
            decode_channel(right_output, stride, second_data, count, read_channel(frame, 40, 76));
        }
    }
    static int s_logged = 0;
    if (s_logged < 3) {
        ++s_logged;
        runtime_log::info("thp", "audio frame: %u samples, flag %u, second channel at +0x%X", count, flag,
                          second_channel_offset);
    }
    return count;
}
PPC_NATIVE_OVERRIDE(8016AC4C, THPAudioDecodeNative, uint32_t, (uint32_t buffer, uint32_t frame, uint32_t flag),
                    (buffer, frame, flag));

// s32 THPVideoDecode(void* file, void* tileY, void* tileU, void* tileV, void* work): 0 when
// the frame decoded. The work area (the locked cache) is not needed.
int32_t THPVideoDecodeNative(uint32_t file, uint32_t tile_y, uint32_t tile_u, uint32_t tile_v, uint32_t work) {
    if (!guest_memory::is_cached_main_memory(file)) {
        return 1;
    }
    // The frame's size is not passed: the decoder may read up to the end of main memory.
    const size_t readable = guest_memory::CACHED_MAIN_MEMORY_BASE + guest_memory::MAIN_MEMORY_SIZE - file;
    const void* data = guest_memory::host_pointer(file, readable);
    void* y = guest_memory::host_pointer(tile_y, 1);
    void* u = guest_memory::host_pointer(tile_u, 1);
    void* v = guest_memory::host_pointer(tile_v, 1);
    const s32 result = aurora_thp_decode_video(data, readable, y, u, v, 0, 0);
    static int s_failures = 0;
    if (result != 0 && s_failures < 4) {
        ++s_failures;
        runtime_log::warning("thp", "a video frame at 0x%08X did not decode (%d)", file, result);
    }
    return result;
}
PPC_NATIVE_OVERRIDE(8016370C, THPVideoDecodeNative, int32_t,
                    (uint32_t file, uint32_t tile_y, uint32_t tile_u, uint32_t tile_v, uint32_t work),
                    (file, tile_y, tile_u, tile_v, work));

}  // namespace
