// See audio_output.h.

#include "audio/audio_output.h"

#include "game_clock.h"
#include "runtime_log.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <thread>
#include <cmath>
#include <vector>

namespace audio_output {
namespace {

constexpr int CHANNELS = 2;
constexpr int BYTES_PER_FRAME = CHANNELS * static_cast<int>(sizeof(int16_t));

// The sound arrives in bursts, as the game takes its audio interrupts (see
// dsp_interface.h). The device starts once this much sound is waiting, and the speed
// control below keeps about this much waiting: the margin that covers the time between
// bursts.
constexpr double TARGET_MILLISECONDS = 60;
// Beyond this much waiting, new sound is dropped instead of piling up.
constexpr double MAX_QUEUED_MILLISECONDS = 250;
// The audio DMA plays 8 frames at a time; they go to SDL in batches of 5 ms at 32 kHz.
constexpr size_t BATCH_FRAMES = 160;

// Speed control, as in Dolphin's mixer. The PC's clock paces the audio DMA and the sound
// card plays by its own clock; the two never run at exactly the same speed, so over
// minutes the waiting sound would drain (gaps) or pile up (dropped sound). The playback
// speed follows how far the waiting sound is from the target, averaged over about 30
// batches: at most half a percent faster or slower, which the ear does not notice.
constexpr double MAX_SPEED_CHANGE = 0.005;
constexpr double SPEED_CHANGE_PER_MILLISECOND = MAX_SPEED_CHANGE / 50;  // 50 ms off: the maximum
constexpr double AVERAGING = 1.0 / 32;
// The speed is only set again when it moves by more than this.
constexpr double SPEED_RESOLUTION = 0.00005;

struct Output {
    SDL_AudioStream* stream = nullptr;
    uint32_t sample_rate = 0;
    bool playing = false;  // the device opens paused, and pauses again if the sound runs out
    bool failed = false;
    double average_queued_milliseconds = TARGET_MILLISECONDS;
    double speed = 1.0;
    std::vector<int16_t> batch;  // host order, left channel first
};
Output g_output;
std::atomic<float> g_volume{1.f};  // kept apart from the output, which starts over when it closes

bool open_stream(uint32_t sample_rate) {
    if (g_output.failed) {
        return false;
    }
    if (SDL_WasInit(SDL_INIT_AUDIO) == 0 && !SDL_InitSubSystem(SDL_INIT_AUDIO)) {
        runtime_log::warning("audio", "no sound: SDL's audio did not start (%s)", SDL_GetError());
        g_output.failed = true;
        return false;
    }
    const SDL_AudioSpec spec{SDL_AUDIO_S16, CHANNELS, static_cast<int>(sample_rate)};
    g_output.stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, nullptr, nullptr);
    if (g_output.stream == nullptr) {
        runtime_log::warning("audio", "no sound: the playback device did not open (%s)", SDL_GetError());
        g_output.failed = true;
        return false;
    }
    g_output.sample_rate = sample_rate;
    SDL_SetAudioStreamGain(g_output.stream, g_volume);
    SDL_AudioSpec device{};
    int device_frames = 0;
    SDL_GetAudioDeviceFormat(SDL_GetAudioStreamDevice(g_output.stream), &device, &device_frames);
    runtime_log::info("audio", "playing at %u Hz on %s (the device plays %d Hz, %d frames at a time)", sample_rate,
                      SDL_GetCurrentAudioDriver(), device.freq, device_frames);
    return true;
}

// When the whole game runs faster (game_clock.h) its sound comes that much faster too, and
// plays that much faster (and higher): the speed control works around the game's speed,
// and the margin, counted in the game's sound, grows with it.
void adjust_speed(double queued_milliseconds) {
    const double game_speed = game_clock::speed_percent() / static_cast<double>(game_clock::NORMAL_SPEED_PERCENT);
    g_output.average_queued_milliseconds += (queued_milliseconds - g_output.average_queued_milliseconds) * AVERAGING;
    const double target = TARGET_MILLISECONDS * game_speed;
    const double speed =
        game_speed * (1.0 + std::clamp((g_output.average_queued_milliseconds - target) * SPEED_CHANGE_PER_MILLISECOND,
                                       -MAX_SPEED_CHANGE, MAX_SPEED_CHANGE));
    if (std::abs(speed - g_output.speed) > SPEED_RESOLUTION) {
        g_output.speed = speed;
        SDL_SetAudioStreamFrequencyRatio(g_output.stream, static_cast<float>(speed));
    }
}

// Hands the batch to SDL, and starts, pauses or adjusts the device by what is waiting.
void flush_batch() {
    if (g_output.batch.empty()) {
        return;
    }
    // SDL counts what is waiting in the format it was given: 16-bit stereo at the DSP's rate.
    const double bytes_per_millisecond = g_output.sample_rate / 1000.0 * BYTES_PER_FRAME;
    const int batch_bytes = static_cast<int>(g_output.batch.size() * sizeof(int16_t));
    int queued_bytes = SDL_GetAudioStreamQueued(g_output.stream);
    if (g_output.playing && queued_bytes == 0) {
        // The sound ran out (the game kept its interrupts off for a while): wait for the
        // margin again rather than play each burst as it comes, with a gap after each.
        SDL_PauseAudioStreamDevice(g_output.stream);
        g_output.playing = false;
    }
    if (queued_bytes <= MAX_QUEUED_MILLISECONDS * bytes_per_millisecond) {
        SDL_PutAudioStreamData(g_output.stream, g_output.batch.data(), batch_bytes);
        queued_bytes += batch_bytes;
    }
    g_output.batch.clear();

    const double queued_milliseconds = queued_bytes / bytes_per_millisecond;
    if (!g_output.playing) {
        if (queued_milliseconds >= TARGET_MILLISECONDS) {
            SDL_ResumeAudioStreamDevice(g_output.stream);
            g_output.playing = true;
            g_output.average_queued_milliseconds = queued_milliseconds;
        }
        return;
    }
    adjust_speed(queued_milliseconds);
}

// ---- The audio thread ----
//
// The game's thread only copies each block the audio DMA plays into a ring (play() below);
// this thread takes them out every few milliseconds, converts them and hands them to SDL,
// with the speed control. (Converting and handing over one 32-byte block at a time, thousands
// a second, was a third of the game thread's own work in quiet scenes.)

constexpr size_t RING_BYTES = size_t{1} << 18;  // a power of two: about 2 s at 32 kHz
constexpr auto DRAIN_INTERVAL = std::chrono::milliseconds(4);

struct Ring {
    std::array<uint8_t, RING_BYTES> bytes{};
    std::atomic<size_t> write{0};  // bytes ever written (only the game's thread changes it)
    std::atomic<size_t> read{0};   // bytes ever read (only the audio thread changes it)
};
Ring g_ring;
std::atomic<uint32_t> g_rate{0};        // the DSP's sample rate, as the game's thread last saw it
std::atomic<bool> g_volume_changed{false};
std::thread g_thread;
std::atomic<bool> g_stop{false};
std::mutex g_wake_mutex;
std::condition_variable g_wake;

void drain() {
    const size_t read = g_ring.read.load(std::memory_order_relaxed);
    const size_t write = g_ring.write.load(std::memory_order_acquire);
    if (write == read) {
        return;
    }
    const uint32_t rate = g_rate.load(std::memory_order_relaxed);
    if (g_output.stream == nullptr && !open_stream(rate)) {
        g_ring.read.store(write, std::memory_order_release);  // no device: the sound is dropped
        return;
    }
    if (rate != g_output.sample_rate) {
        flush_batch();
        const SDL_AudioSpec spec{SDL_AUDIO_S16, CHANNELS, static_cast<int>(rate)};
        SDL_SetAudioStreamFormat(g_output.stream, &spec, nullptr);
        g_output.sample_rate = rate;
    }
    for (size_t at = read; at + 4 <= write; at += 4) {
        const uint8_t* frame = &g_ring.bytes[at & (RING_BYTES - 1)];  // frames never straddle the end
        const auto right = static_cast<int16_t>((frame[0] << 8) | frame[1]);
        const auto left = static_cast<int16_t>((frame[2] << 8) | frame[3]);
        g_output.batch.push_back(left);
        g_output.batch.push_back(right);
        if (g_output.batch.size() >= BATCH_FRAMES * CHANNELS) {
            flush_batch();
        }
    }
    g_ring.read.store(write - (write - read) % 4, std::memory_order_release);
}

void run_audio_thread() {
    while (!g_stop.load(std::memory_order_relaxed)) {
        {
            std::unique_lock lock(g_wake_mutex);
            g_wake.wait_for(lock, DRAIN_INTERVAL);
        }
        if (g_volume_changed.exchange(false) && g_output.stream != nullptr) {
            SDL_SetAudioStreamGain(g_output.stream, g_volume);
        }
        drain();
    }
}

void start_thread_once() {
    static std::once_flag started;
    std::call_once(started, [] { g_thread = std::thread(run_audio_thread); });
}

}  // namespace

void play(const uint8_t* frames, uint32_t frame_count, uint32_t sample_rate) {
    if (game_clock::resimulating()) return;  // rollback: this audio was played the first time
    start_thread_once();
    g_rate.store(sample_rate, std::memory_order_relaxed);
    const size_t bytes = size_t{frame_count} * 4;
    const size_t write = g_ring.write.load(std::memory_order_relaxed);
    const size_t read = g_ring.read.load(std::memory_order_acquire);
    if (RING_BYTES - (write - read) < bytes) {
        return;  // the audio thread fell two seconds behind: drop this block
    }
    const size_t at = write & (RING_BYTES - 1);
    const size_t first = std::min(bytes, RING_BYTES - at);
    std::memcpy(&g_ring.bytes[at], frames, first);
    std::memcpy(&g_ring.bytes[0], frames + first, bytes - first);
    g_ring.write.store(write + bytes, std::memory_order_release);
}

void set_volume(float volume) {
    g_volume = std::clamp(volume, 0.f, 1.f);
    g_volume_changed = true;
}

void shutdown() {
    if (g_thread.joinable()) {
        g_stop = true;
        g_wake.notify_one();
        g_thread.join();
    }
    if (g_output.stream != nullptr) {
        SDL_DestroyAudioStream(g_output.stream);
        g_output = Output{};
    }
}

}  // namespace audio_output
