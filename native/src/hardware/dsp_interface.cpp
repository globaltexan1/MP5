// See dsp_interface.h. Register layout and the DSP's behaviour from Dolphin's DSP.cpp and
// its DSP-HLE (DSPHLE.cpp, MailHandler.cpp, UCodes/ROM.cpp, UCodes/INIT.cpp).

#include "hardware/dsp_interface.h"
#include "save_state.h"

#include "audio/audio_output.h"
#include "audio/dsp_programs.h"
#include "cpu_registers.h"
#include "guest_memory.h"
#include "hardware/audio_interface.h"
#include "hardware/audio_memory.h"
#include "hardware/processor_interface.h"
#include "hardware/register_image.h"
#include "runtime_log.h"

#include <algorithm>
#include <cstring>
#include <deque>

namespace dsp_interface {
namespace {

constexpr uint32_t MAIL_TO_DSP_HIGH = BASE + 0x00;
constexpr uint32_t MAIL_TO_DSP_LOW = BASE + 0x02;  // writing it sends the mail
constexpr uint32_t MAIL_FROM_DSP_HIGH = BASE + 0x04;
constexpr uint32_t MAIL_FROM_DSP_LOW = BASE + 0x06;
constexpr uint32_t CONTROL = BASE + 0x0A;
constexpr uint32_t ARAM_MODE = BASE + 0x16;
constexpr uint32_t ARAM_DMA_MEMORY_ADDRESS = BASE + 0x20;  // high half at 0x20, low half at 0x22
constexpr uint32_t ARAM_DMA_ARAM_ADDRESS = BASE + 0x24;    // 0x24 and 0x26
constexpr uint32_t ARAM_DMA_COUNT = BASE + 0x28;           // 0x28 and 0x2A; writing the low half starts it
constexpr uint32_t AUDIO_DMA_START = BASE + 0x30;          // 0x30 and 0x32: the buffer to play
constexpr uint32_t AUDIO_DMA_CONTROL = BASE + 0x36;        // enable bit and length in 32-byte blocks
constexpr uint32_t AUDIO_DMA_BLOCKS_LEFT = BASE + 0x3A;

// Bits of the control register (Dolphin's UDSPControl).
constexpr uint16_t RESET = 0x0001u;
constexpr uint16_t HALT = 0x0004u;
constexpr uint16_t AUDIO_DMA_INTERRUPT = 0x0008u;
constexpr uint16_t AUDIO_DMA_INTERRUPT_MASK = 0x0010u;
constexpr uint16_t ARAM_DMA_INTERRUPT = 0x0020u;
constexpr uint16_t ARAM_DMA_INTERRUPT_MASK = 0x0040u;
constexpr uint16_t DSP_INTERRUPT = 0x0080u;
constexpr uint16_t DSP_INTERRUPT_MASK = 0x0100u;
constexpr uint16_t INIT_CODE_RUNNING = 0x0400u;
constexpr uint16_t INIT = 0x0800u;
constexpr uint16_t INTERRUPT_STATUS_BITS = AUDIO_DMA_INTERRUPT | ARAM_DMA_INTERRUPT | DSP_INTERRUPT;

// The mail of the small "init" program that OSInit runs once on the DSP (Dolphin's
// DSP-HLE INIT microcode sends the same value). The boot ROM and the game's programs are
// in audio/dsp_programs.h.
constexpr uint32_t MAIL_FROM_INIT_PROGRAM = 0x80544348u;
// How long the init program runs, in time-base ticks (Dolphin's measurement).
constexpr uint64_t INIT_PROGRAM_TICKS = 130;

constexpr uint32_t DMA_ALIGNMENT_MASK = 0x1Fu;  // the DMA moves 32-byte units
constexpr uint32_t PHYSICAL_ADDRESS_MASK = 0x03FFFFFFu;
constexpr uint32_t FROM_ARAM_TO_MEMORY = 0x80000000u;

// The audio DMA reads the buffer to play in blocks of 32 bytes: 8 stereo frames of
// 16-bit samples.
constexpr uint16_t AUDIO_DMA_ENABLE = 0x8000u;
constexpr uint16_t AUDIO_DMA_LENGTH_MASK = 0x7FFFu;
constexpr uint32_t AUDIO_DMA_BLOCK_BYTES = 32;
constexpr uint32_t FRAMES_PER_BLOCK = AUDIO_DMA_BLOCK_BYTES / 4;
// How far the audio DMA may fall behind the time base before it gives up on the sound it
// missed (a tenth of a second): when the game keeps the interrupts off longer than that,
// what it missed is skipped instead of played late.
constexpr uint64_t MAX_TICKS_BEHIND = cpu_registers::TIME_BASE_TICKS_PER_SECOND / 10;

struct AudioDma {
    uint32_t current_address = 0;  // the block that plays next
    uint32_t blocks_left = 0;      // in the buffer being played
    uint64_t next_block_at = 0;    // the time base when it plays
};

struct DspState {
    uint16_t control = 0;
    uint16_t mail_to_dsp_high = 0;  // as written: reading the register clears its top bit
    std::deque<uint32_t> mails_from_dsp;
    uint32_t last_mail_from_dsp = 0;
    uint64_t init_program_ends_at = 0;
    AudioDma audio_dma;
};
DspState g_dsp;

void update_interrupt_line() {
    const uint16_t control = g_dsp.control;
    const bool asserted = ((control & AUDIO_DMA_INTERRUPT) && (control & AUDIO_DMA_INTERRUPT_MASK)) ||
                          ((control & ARAM_DMA_INTERRUPT) && (control & ARAM_DMA_INTERRUPT_MASK)) ||
                          ((control & DSP_INTERRUPT) && (control & DSP_INTERRUPT_MASK));
    processor_interface::set_interrupt(processor_interface::DSP_INTERRUPT, asserted);
}

void raise_interrupt(uint16_t interrupt) {
    g_dsp.control |= interrupt;
    update_interrupt_line();
}

void write_control(uint16_t value) {
    const uint16_t before = g_dsp.control;
    uint16_t control = (before & INTERRUPT_STATUS_BITS & ~value) |  // writing 1 acknowledges
                       (value & ~(INTERRUPT_STATUS_BITS | RESET | INIT_CODE_RUNNING));
    // A program starting on the DSP replaces whatever mails were waiting with its greeting.
    if (value & RESET) {
        g_dsp.mails_from_dsp.clear();
        dsp_programs::reset();
    }
    if ((before & INIT) && !(value & INIT)) {
        g_dsp.mails_from_dsp.clear();
        g_dsp.mails_from_dsp.push_back(MAIL_FROM_INIT_PROGRAM);
        g_dsp.init_program_ends_at = cpu_registers::time_base() + INIT_PROGRAM_TICKS;
    }
    if (before & INIT_CODE_RUNNING) {
        control |= INIT_CODE_RUNNING;
    }
    g_dsp.control = control;
    update_interrupt_line();
}

uint16_t read_control() {
    if (cpu_registers::time_base() < g_dsp.init_program_ends_at) {
        g_dsp.control |= INIT_CODE_RUNNING;
    } else {
        g_dsp.control &= ~INIT_CODE_RUNNING;
    }
    return g_dsp.control;
}

// The DMA engine copies between main memory and ARAM; on the console it takes time and
// interrupts at the end, here it is done at once. There is no expansion ARAM, so ARAM
// addresses past 16 MiB wrap around, which is how the game's size check (__ARChecksize)
// finds 16 MiB.
void run_aram_dma() {
    const uint32_t count = register_image::read_pair(ARAM_DMA_COUNT);
    const uint32_t length = count & ~FROM_ARAM_TO_MEMORY & ~DMA_ALIGNMENT_MASK;
    const uint32_t memory_address =
        register_image::read_pair(ARAM_DMA_MEMORY_ADDRESS) & PHYSICAL_ADDRESS_MASK & ~DMA_ALIGNMENT_MASK;
    const uint32_t aram_address =
        register_image::read_pair(ARAM_DMA_ARAM_ADDRESS) & (audio_memory::SIZE - 1) & ~DMA_ALIGNMENT_MASK;
    uint8_t* memory = guest_memory::host_pointer(guest_memory::physical_to_cached(memory_address), length);
    if (memory != nullptr && aram_address + uint64_t{length} <= audio_memory::SIZE) {
        uint8_t* aram = audio_memory::data() + aram_address;
        if (count & FROM_ARAM_TO_MEMORY) {
            std::memcpy(memory, aram, length);
        } else {
            std::memcpy(aram, memory, length);
            audio_memory::mark_written(aram_address, length);
        }
    } else {
        runtime_log::warning("dsp", "ARAM DMA out of range: memory 0x%08X, ARAM 0x%08X, 0x%X bytes", memory_address,
                             aram_address, length);
    }
    // The count reads back as zero once the transfer is over (its direction bit stays).
    register_image::write16(ARAM_DMA_COUNT, static_cast<uint16_t>((count & FROM_ARAM_TO_MEMORY) >> 16));
    register_image::write16(ARAM_DMA_COUNT + 2, 0);
    raise_interrupt(ARAM_DMA_INTERRUPT);
}

// ---- The audio DMA ----
//
// It plays a buffer of the game's memory 32 bytes at a time, at the DSP's sample rate.
// It interrupts when it starts a buffer (when the game enables it, and each time it goes
// back to the start), so that the game can prepare the next one while this one plays:
// the next buffer is whatever the start and length registers say when this one ends.
//
// On the console the interrupt arrives on time. Here the game takes interrupts when it
// lets them in (guest_os.h), which can be tens of milliseconds late, and its handler is
// what makes the sound of the next buffer (through AX). So the DMA waits at the start of
// each buffer until the game has taken its interrupt, and catches up when it has: the
// sound comes out in bursts, which audio_output.h evens out, and never plays a buffer the
// game has not refilled.

bool audio_dma_enabled() { return (register_image::read16(AUDIO_DMA_CONTROL) & AUDIO_DMA_ENABLE) != 0; }

// The interrupt of the buffer that just started is pending and the game listens for it.
bool waiting_for_game() {
    return (g_dsp.control & AUDIO_DMA_INTERRUPT) != 0 && (g_dsp.control & AUDIO_DMA_INTERRUPT_MASK) != 0;
}

uint64_t ticks_per_block() {
    return cpu_registers::TIME_BASE_TICKS_PER_SECOND * FRAMES_PER_BLOCK / audio_interface::dsp_sample_rate();
}

void load_audio_buffer() {
    g_dsp.audio_dma.current_address =
        register_image::read_pair(AUDIO_DMA_START) & PHYSICAL_ADDRESS_MASK & ~DMA_ALIGNMENT_MASK;
    g_dsp.audio_dma.blocks_left = register_image::read16(AUDIO_DMA_CONTROL) & AUDIO_DMA_LENGTH_MASK;
}

void write_audio_dma_control(uint16_t value) {
    const bool was_enabled = audio_dma_enabled();
    register_image::write16(AUDIO_DMA_CONTROL, value);
    // While a buffer plays, new values only take effect when it ends.
    if (!was_enabled && (value & AUDIO_DMA_ENABLE)) {
        load_audio_buffer();
        g_dsp.audio_dma.next_block_at = cpu_registers::time_base() + ticks_per_block();
        raise_interrupt(AUDIO_DMA_INTERRUPT);
    }
}

void play_audio_block() {
    const uint8_t* block = guest_memory::host_pointer(guest_memory::physical_to_cached(g_dsp.audio_dma.current_address),
                                                      AUDIO_DMA_BLOCK_BYTES);
    if (block != nullptr) {
        audio_output::play(block, FRAMES_PER_BLOCK, audio_interface::dsp_sample_rate());
    }
    if (g_dsp.audio_dma.blocks_left > 0) {
        --g_dsp.audio_dma.blocks_left;
        g_dsp.audio_dma.current_address += AUDIO_DMA_BLOCK_BYTES;
    }
    if (g_dsp.audio_dma.blocks_left == 0) {
        load_audio_buffer();
        raise_interrupt(AUDIO_DMA_INTERRUPT);
    }
}

}  // namespace

void send_mail_to_cpu(uint32_t mail, bool interrupt) {
    g_dsp.mails_from_dsp.push_back(mail);
    if (interrupt) {
        raise_interrupt(DSP_INTERRUPT);
    }
}

void advance() {
    if (!audio_dma_enabled()) {
        return;
    }
    const uint64_t now = cpu_registers::time_base();
    if (now > g_dsp.audio_dma.next_block_at + MAX_TICKS_BEHIND) {
        g_dsp.audio_dma.next_block_at = now;
    }
    const uint64_t block_ticks = ticks_per_block();
    while (g_dsp.audio_dma.next_block_at <= now && !waiting_for_game()) {
        play_audio_block();
        g_dsp.audio_dma.next_block_at += block_ticks;
    }
}

uint64_t next_audio_buffer_time() {
    if (!audio_dma_enabled() || waiting_for_game()) {
        return UINT64_MAX;  // nothing happens until the game takes the interrupt
    }
    const uint64_t blocks = std::max<uint32_t>(g_dsp.audio_dma.blocks_left, 1);
    return g_dsp.audio_dma.next_block_at + (blocks - 1) * ticks_per_block();
}

void write(uint32_t address, uint16_t value) {
    switch (address) {
        case CONTROL:
            write_control(value);
            return;
        case MAIL_FROM_DSP_HIGH:
        case MAIL_FROM_DSP_LOW:
            return;  // only the DSP writes these
        case ARAM_DMA_COUNT + 2:
            register_image::write16(address, value);
            run_aram_dma();
            return;
        case MAIL_TO_DSP_HIGH:
            register_image::write16(address, value);
            g_dsp.mail_to_dsp_high = value;
            return;
        case MAIL_TO_DSP_LOW:
            register_image::write16(address, value);
            dsp_programs::receive_mail((uint32_t{g_dsp.mail_to_dsp_high} << 16) | value);
            return;
        case AUDIO_DMA_CONTROL:
            write_audio_dma_control(value);
            return;
        case AUDIO_DMA_BLOCKS_LEFT:
            return;  // read only
        default:
            register_image::write16(address, value);
            return;
    }
}

// Mails from the DSP can be seen while it runs (not halted); reading the low half takes
// the mail, after which the high half reads with its "mail waiting" bit clear.
void refresh(uint32_t address) {
    const bool halted = (g_dsp.control & HALT) != 0;
    switch (address) {
        case CONTROL:
            register_image::write16(address, read_control());
            return;
        case MAIL_FROM_DSP_HIGH:
            if (!halted && !g_dsp.mails_from_dsp.empty()) {
                g_dsp.last_mail_from_dsp = g_dsp.mails_from_dsp.front();
            }
            register_image::write16(address, static_cast<uint16_t>(g_dsp.last_mail_from_dsp >> 16));
            return;
        case MAIL_FROM_DSP_LOW:
            if (!halted && !g_dsp.mails_from_dsp.empty()) {
                g_dsp.last_mail_from_dsp = g_dsp.mails_from_dsp.front();
                g_dsp.mails_from_dsp.pop_front();
            }
            register_image::write16(address, static_cast<uint16_t>(g_dsp.last_mail_from_dsp));
            g_dsp.last_mail_from_dsp &= ~0x80000000u;
            return;
        case MAIL_TO_DSP_HIGH:
            // The DSP takes every mail at once, so the "mail pending" bit is never set.
            register_image::write16(address, register_image::read16(address) & 0x7FFFu);
            return;
        case ARAM_MODE:
            register_image::write16(address, 1);  // ARAM ready
            return;
        case AUDIO_DMA_BLOCKS_LEFT:
            // Counted from zero: the last block reads 0.
            register_image::write16(
                address, static_cast<uint16_t>(g_dsp.audio_dma.blocks_left > 0 ? g_dsp.audio_dma.blocks_left - 1 : 0));
            return;
        default:
            return;
    }
}

// The mailbox queue is a deque: saved as a count and its mails.
SAVE_STATE_MODULE(dsp_interface,
                  [](save_state::Writer& w) {
                      w.value(g_dsp.control);
                      w.value(g_dsp.mail_to_dsp_high);
                      const uint32_t count = static_cast<uint32_t>(g_dsp.mails_from_dsp.size());
                      w.value(count);
                      for (const uint32_t mail : g_dsp.mails_from_dsp) w.value(mail);
                      w.value(g_dsp.last_mail_from_dsp);
                      w.value(g_dsp.init_program_ends_at);
                      w.value(g_dsp.audio_dma);
                  },
                  [](save_state::Reader& r) {
                      r.value(g_dsp.control);
                      r.value(g_dsp.mail_to_dsp_high);
                      uint32_t count = 0;
                      r.value(count);
                      g_dsp.mails_from_dsp.clear();
                      for (uint32_t i = 0; i < count && r.ok(); ++i) {
                          uint32_t mail = 0;
                          r.value(mail);
                          g_dsp.mails_from_dsp.push_back(mail);
                      }
                      r.value(g_dsp.last_mail_from_dsp);
                      r.value(g_dsp.init_program_ends_at);
                      r.value(g_dsp.audio_dma);
                  });

}  // namespace dsp_interface
