// host_fiber.h's switch, for x86-64 Windows (Microsoft x64 calling convention).
//
// host_fiber_switch(uint64_t* save_rsp, uint64_t load_rsp): saves the callee-saved registers
// (rbx, rbp, rdi, rsi, r12-r15, xmm6-xmm15, MXCSR and the x87 control word) on the current
// stack, stores the stack pointer in *save_rsp, loads load_rsp and restores the other fiber's
// registers from its stack. Frame from the saved rsp up:
//   +0   xmm6 .. +144 xmm15, +160 MXCSR, +164 x87 control word
//   +168 r15, +176 r14, +184 r13, +192 r12, +200 rsi, +208 rdi, +216 rbx, +224 rbp, +232 return
// A new fiber's stack is laid out the same (host_fiber.cpp), returning into
// host_fiber_trampoline with r12 = its entry function and r13 = its parameter.

#if defined(_WIN64)
    .intel_syntax noprefix
    .text

    .globl host_fiber_switch
    .def host_fiber_switch; .scl 2; .type 32; .endef
host_fiber_switch:
    push rbp
    push rbx
    push rdi
    push rsi
    push r12
    push r13
    push r14
    push r15
    sub rsp, 168
    movaps [rsp + 0], xmm6
    movaps [rsp + 16], xmm7
    movaps [rsp + 32], xmm8
    movaps [rsp + 48], xmm9
    movaps [rsp + 64], xmm10
    movaps [rsp + 80], xmm11
    movaps [rsp + 96], xmm12
    movaps [rsp + 112], xmm13
    movaps [rsp + 128], xmm14
    movaps [rsp + 144], xmm15
    stmxcsr [rsp + 160]
    fnstcw [rsp + 164]
    mov [rcx], rsp
    mov rsp, rdx
    ldmxcsr [rsp + 160]
    fldcw [rsp + 164]
    movaps xmm6, [rsp + 0]
    movaps xmm7, [rsp + 16]
    movaps xmm8, [rsp + 32]
    movaps xmm9, [rsp + 48]
    movaps xmm10, [rsp + 64]
    movaps xmm11, [rsp + 80]
    movaps xmm12, [rsp + 96]
    movaps xmm13, [rsp + 112]
    movaps xmm14, [rsp + 128]
    movaps xmm15, [rsp + 144]
    add rsp, 168
    pop r15
    pop r14
    pop r13
    pop r12
    pop rsi
    pop rdi
    pop rbx
    pop rbp
    ret

    .globl host_fiber_trampoline
    .def host_fiber_trampoline; .scl 2; .type 32; .endef
host_fiber_trampoline:
    mov rcx, r13
    and rsp, -16
    sub rsp, 32
    call r12
    int3
#endif
