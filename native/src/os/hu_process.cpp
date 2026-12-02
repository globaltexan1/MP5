// MP5's process system (the Hudson engine's HuPrc, game/process.c), switching natively.
//
// The engine runs many cooperative processes on one OS thread. Each has its own guest stack, and
// the original switches between them with gcsetjmp/gclongjmp: HuPrcCall saves its place and jumps
// into a process; HuPrcSleep / HuPrcChildWatch / HuPrcEnd jump back. Translated code keeps its call
// chain on the host stack, so a guest longjmp cannot move between stacks (it would just return).
// Here each process runs on a host fiber instead: HuPrcCall resumes a process's fiber where the
// original longjmps into it, and the three yielding functions switch back to the scheduler's fiber
// where the original longjmps to processjmpbuf. Creating, killing, linking children, and the rest
// stay translated. The logic follows game/process.c of the MP5 decompilation (CC0) line by line;
// the MP6 PC port (iirg4x/mp6-native-port) documents the same approach with coroutines.

#include "fault_handler.h"
#include "guest_memory.h"
#include "native_functions.h"
#include "os/host_fiber.h"
#include "runtime_log.h"

#include "guest_abi/guest_abi.h"


namespace {

using guest_memory::read16;
using guest_memory::read32;
using guest_memory::read8;
using guest_memory::write16;
using guest_memory::write32;

// Variables of game/process.c (MP5 symbols).
constexpr uint32_t PROCESS_TOP = 0x802886A4u;      // processtop
constexpr uint32_t PROCESS_CURRENT = 0x802886A0u;  // processcur
constexpr uint32_t PROCESS_COUNT = 0x8028869Cu;    // processcnt (u16)
constexpr uint32_t PROCESS_FUNCTION = 0x80288698u; // procfunc
// Functions it calls.
constexpr uint32_t HU_MEM_DIRECT_FREE = 0x8000AB38u;
constexpr uint32_t HU_PRC_CHILD_UNLINK = 0x8000CB7Cu;
constexpr uint32_t HU_PRC_CHILD_KILL = 0x8000CFDCu;
constexpr uint32_t HU_PRC_END = 0x8000D280u;

// HUPROCESS (include/game/process.h); jmp_buf holds doubles, so `jump` is 8-aligned at 0x30.
constexpr uint32_t NEXT = 0x00, PREVIOUS = 0x04, CHILD = 0x08, HEAP = 0x18, EXEC = 0x1C, STAT = 0x1E,
                   SLEEP = 0x24, JUMP_LR = 0x30, JUMP_SP = 0x38, DESTRUCTOR = 0x128;
constexpr uint16_t EXEC_NORMAL = 0, EXEC_SLEEP = 1, EXEC_CHILDWATCH = 2, EXEC_KILLED = 3;
constexpr uint16_t STAT_PAUSE = 0x1, STAT_UPAUSE = 0x2;
constexpr uint8_t HEAP_MAGIC = 165;  // memory.c's block magic: the process's heap is intact

// What a yield tells the scheduler, as the original's longjmp values.
constexpr int YIELD_NEXT = 1;      // go on with the next process
constexpr int YIELD_FINISHED = 2;  // the process ended: free its heap, then the next one

// Each process's fiber record, and the scheduler, live in the fiber arena (os/host_fiber.h):
// suspended processes point at them, so a save state must hold them at the same address.
struct ProcessFiber {
    host_fiber::Fiber* fiber = nullptr;
    uint32_t process = 0;  // 0: free entry
    bool end_on_resume = false;  // killed: HuPrcEnd runs when it is resumed
    CpuContext cpu{};
};

constexpr unsigned MAX_PROCESSES = 1024;
struct Scheduler {
    host_fiber::Fiber* fiber = nullptr;  // where HuPrcCall runs
    CpuContext* cpu = nullptr;           // its CpuContext
    int yield_value = 0;
    ProcessFiber* running = nullptr;     // the process whose fiber runs now
    ProcessFiber processes[MAX_PROCESSES];
};
constexpr unsigned ARENA_ROOT = 1;  // host_fiber::root index of this module
Scheduler& scheduler() {
    static Scheduler* const instance = static_cast<Scheduler*>(host_fiber::root(ARENA_ROOT, sizeof(Scheduler)));
    return *instance;
}
#define g_scheduler scheduler()
constexpr size_t PROCESS_FIBER_STACK = 4u << 20;

ProcessFiber* find_process(uint32_t process) {
    for (ProcessFiber& entry : g_scheduler.processes) {
        if (entry.process == process) return &entry;
    }
    return nullptr;
}

ProcessFiber* new_process_entry(uint32_t process) {
    for (ProcessFiber& entry : g_scheduler.processes) {
        if (entry.process == 0) {
            entry = ProcessFiber{};
            entry.process = process;
            return &entry;
        }
    }
    fault_handler::report_fatal("too many HuPrc processes");
}

uint32_t call_guest(CpuContext* cpu, uint32_t function, uint32_t first = 0) {
    cpu->gpr[3] = first;
    InvokeIndirectCpu(function, cpu);
    return cpu->gpr[3];
}

void switch_to(host_fiber::Fiber* fiber, CpuContext* cpu) {
    g_currentCpuContext = cpu;
    MkwApplyHostNiMode(cpu->fpscr);
    host_fiber::switch_to(fiber);
}

// From a process: back to HuPrcCall, as gclongjmp(&processjmpbuf, value). Returns when the
// scheduler resumes this process; a killed process then goes straight into HuPrcEnd.
void yield_to_scheduler(int value) {
    ProcessFiber* self = g_scheduler.running;
    if (self == nullptr) {
        fault_handler::report_fatal("a HuPrc yield outside of a process");
    }
    g_scheduler.yield_value = value;
    g_scheduler.running = nullptr;
    switch_to(g_scheduler.fiber, g_scheduler.cpu);
    // Resumed (the scheduler set g_scheduler.running back to this process).
    if (self->end_on_resume) {
        self->end_on_resume = false;
        call_guest(&self->cpu, HU_PRC_END);
        fault_handler::report_fatal("HuPrcEnd returned");
    }
}

void run_process(void* parameter) {
    auto* self = static_cast<ProcessFiber*>(parameter);
    CpuContext* cpu = &self->cpu;
    if (self->end_on_resume) {
        self->end_on_resume = false;
    } else {
        // As gclongjmp into the jmp_buf HuPrcCreate made: its function on its own stack.
        InvokeIndirectCpu(read32(self->process + JUMP_LR), cpu);
    }
    // The function returned (or the process was killed before it ever ran): end it.
    call_guest(cpu, HU_PRC_END);
    fault_handler::report_fatal("HuPrcEnd returned");
}

// Runs `process` until it yields: its first run starts its fiber, later runs resume it.
int run_until_yield(uint32_t process, bool killed) {
    ProcessFiber* slot = find_process(process);
    if (slot == nullptr) {
        slot = new_process_entry(process);
        slot->cpu = *g_scheduler.cpu;  // r2, r13 and the rest as gcsetjmp saved them in HuPrcCreate
        slot->cpu.gpr[1] = read32(process + JUMP_SP);
        slot->fiber = host_fiber::create(PROCESS_FIBER_STACK, run_process, slot);
    }
    slot->end_on_resume = killed;
    g_scheduler.running = slot;
    switch_to(slot->fiber, &slot->cpu);
    // Back from yield_to_scheduler.
    return g_scheduler.yield_value;
}

void forget_process(uint32_t process) {
    if (ProcessFiber* found = find_process(process)) {
        host_fiber::destroy(found->fiber);
        *found = ProcessFiber{};
    }
}

// void HuPrcCall(s32 tick)
void HuPrcCallNative(CpuContext* cpu) {
    const int32_t tick = static_cast<int32_t>(cpu->gpr[3]);
    host_fiber::Fiber* previous_fiber = g_scheduler.fiber;
    CpuContext* previous_cpu = g_scheduler.cpu;
    g_scheduler.fiber = host_fiber::current();
    g_scheduler.cpu = cpu;

    write32(PROCESS_CURRENT, read32(PROCESS_TOP));
    int ret = 0;
    while (true) {
        uint32_t current = read32(PROCESS_CURRENT);
        switch (ret) {
            case YIELD_FINISHED:
                forget_process(current);
                call_guest(cpu, HU_MEM_DIRECT_FREE, read32(current + HEAP));
                [[fallthrough]];
            case YIELD_NEXT:
                if (read8(read32(current + HEAP) + 4) != HEAP_MAGIC && ret != YIELD_FINISHED) {
                    runtime_log::error("process", "stack overlap error (process 0x%08X)", current);
                    fault_handler::report_fatal("a process overran its stack");
                }
                current = read32(current + NEXT);
                write32(PROCESS_CURRENT, current);
                break;
            default:
                break;
        }
        const uint32_t process = current;
        if (process == 0) {
            break;
        }
        write32(PROCESS_FUNCTION, read32(process + JUMP_LR));
        const uint16_t exec = read16(process + EXEC);
        if ((read16(process + STAT) & (STAT_PAUSE | STAT_UPAUSE)) && exec != EXEC_KILLED) {
            ret = YIELD_NEXT;
            continue;
        }
        switch (exec) {
            case EXEC_SLEEP: {
                const int32_t sleep = static_cast<int32_t>(read32(process + SLEEP));
                if (sleep > 0) {
                    const int32_t left = sleep - tick;
                    if (left <= 0) {
                        write32(process + SLEEP, 0);
                        write16(process + EXEC, EXEC_NORMAL);
                    } else {
                        write32(process + SLEEP, static_cast<uint32_t>(left));
                    }
                }
                ret = YIELD_NEXT;
                break;
            }
            case EXEC_CHILDWATCH:
                if (read32(process + CHILD) != 0) {
                    ret = YIELD_NEXT;
                } else {
                    write16(process + EXEC, EXEC_NORMAL);
                    ret = 0;
                }
                break;
            case EXEC_KILLED:
                write32(process + JUMP_LR, HU_PRC_END);
                ret = run_until_yield(process, true);
                break;
            case EXEC_NORMAL:
            default:
                ret = run_until_yield(process, false);
                break;
        }
    }
    g_scheduler.fiber = previous_fiber;
    g_scheduler.cpu = previous_cpu;
}
PPC_NATIVE_OVERRIDE_VOID(8000D490, HuPrcCallNative, (CpuContext * cpu), (cpu));

// void HuPrcSleep(s32 time)
void HuPrcSleepNative(CpuContext* cpu) {
    const int32_t time = static_cast<int32_t>(cpu->gpr[3]);
    const uint32_t process = read32(PROCESS_CURRENT);
    if (time != 0 && read16(process + EXEC) != EXEC_KILLED) {
        write16(process + EXEC, EXEC_SLEEP);
        write32(process + SLEEP, static_cast<uint32_t>(time));
    }
    yield_to_scheduler(YIELD_NEXT);
}
PPC_NATIVE_OVERRIDE_VOID(8000D380, HuPrcSleepNative, (CpuContext * cpu), (cpu));

// void HuPrcVSleep(void): HuPrcSleep(0).
void HuPrcVSleepNative(CpuContext* cpu) {
    cpu->gpr[3] = 0;
    HuPrcSleepNative(cpu);
}
PPC_NATIVE_OVERRIDE_VOID(8000D400, HuPrcVSleepNative, (CpuContext * cpu), (cpu));

// void HuPrcChildWatch(void)
void HuPrcChildWatchNative(CpuContext* cpu) {
    const uint32_t process = read32(PROCESS_CURRENT);
    if (read32(process + CHILD) != 0) {
        write16(process + EXEC, EXEC_CHILDWATCH);
        yield_to_scheduler(YIELD_NEXT);
    }
}
PPC_NATIVE_OVERRIDE_VOID(8000CE50, HuPrcChildWatchNative, (CpuContext * cpu), (cpu));

// void HuPrcEnd(void): kill its children, run its destructor, unlink it, and never come back.
void HuPrcEndNative(CpuContext* cpu) {
    const uint32_t process = read32(PROCESS_CURRENT);
    call_guest(cpu, HU_PRC_CHILD_KILL, process);
    call_guest(cpu, HU_PRC_CHILD_UNLINK, process);
    // gcTerminateProcess:
    if (const uint32_t destructor = read32(process + DESTRUCTOR); destructor != 0) {
        InvokeIndirectCpu(destructor, cpu);
    }
    const uint32_t next = read32(process + NEXT);
    const uint32_t previous = read32(process + PREVIOUS);
    if (next != 0) {
        write32(next + PREVIOUS, previous);
    }
    if (previous != 0) {
        write32(previous + NEXT, next);
    } else {
        write32(PROCESS_TOP, next);
    }
    write16(PROCESS_COUNT, static_cast<uint16_t>(read16(PROCESS_COUNT) - 1));
    yield_to_scheduler(YIELD_FINISHED);
    fault_handler::report_fatal("an ended process was resumed");
}
PPC_NATIVE_OVERRIDE_VOID(8000D280, HuPrcEndNative, (CpuContext * cpu), (cpu));

}  // namespace
