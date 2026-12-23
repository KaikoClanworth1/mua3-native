// Direct execution of guest code on arm64 (Android): the transitions between host code and the game's own code.
// See direct_core.cpp and docs/android_plan.md.
//
// A thread's context (direct::Ctx, direct_core.h) starts with the guest register block (recomp::State); the host
// fields follow it. While a thread runs guest code:
//   - every register holds the guest's value, x18 included (Android reserves x18 for the host's shadow call stack,
//     the game uses it as an ordinary register: it is swapped at every transition);
//   - tpidr_el0 stays the host's thread pointer (guest reads and writes of it are patched), so the context is
//     always reachable through the app's slot of the C library's thread block;
//   - sp is the guest's stack. Host code runs on the thread's own host stack, below the frame of the
//     mua3_enter_guest call that entered the guest (ctx.host_sp).

#define ST_SP        248
#define ST_PC        256
#define ST_NZCV      264
#define ST_FPCR      268
#define ST_FPSR      272
#define ST_V         288
#define CTX_HOST_SP  864
#define CTX_HOST_X18 872
#define CTX_IN_GUEST 880
#define CTX_STUB_RET 888
#define TLS_CTX      16     // TLS_SLOT_APP of bionic's thread block

#define FRAME        192
#define FRAME_PREV   160    // the context's host_sp before this entry
#define FRAME_FPCR   168    // the host's FPCR

    .text
    .arch armv8-a+fp+simd

// Guest state out of the registers. On entry: the stub pushed the guest's x29 and x30 on the guest stack and x30
// is the stub's return address. On exit: x19 = context, sp = host stack, x18 and FPCR the host's.
.macro SAVE_GUEST
    mrs     x29, tpidr_el0
    ldr     x29, [x29, #TLS_CTX]
    stp     x0, x1, [x29, #0]
    stp     x2, x3, [x29, #16]
    stp     x4, x5, [x29, #32]
    stp     x6, x7, [x29, #48]
    stp     x8, x9, [x29, #64]
    stp     x10, x11, [x29, #80]
    stp     x12, x13, [x29, #96]
    stp     x14, x15, [x29, #112]
    stp     x16, x17, [x29, #128]
    stp     x18, x19, [x29, #144]
    stp     x20, x21, [x29, #160]
    stp     x22, x23, [x29, #176]
    stp     x24, x25, [x29, #192]
    stp     x26, x27, [x29, #208]
    str     x28, [x29, #224]
    ldr     x18, [x29, #CTX_HOST_X18]
    str     wzr, [x29, #CTX_IN_GUEST]
    ldp     x9, x10, [sp]
    stp     x9, x10, [x29, #232]            // x29, x30
    add     x9, sp, #16
    str     x9, [x29, #ST_SP]
    str     x30, [x29, #CTX_STUB_RET]
    mrs     x9, nzcv
    str     w9, [x29, #ST_NZCV]
    mrs     x9, fpcr
    str     w9, [x29, #ST_FPCR]
    mrs     x9, fpsr
    str     w9, [x29, #ST_FPSR]
    add     x9, x29, #ST_V
    stp     q0, q1, [x9, #0]
    stp     q2, q3, [x9, #32]
    stp     q4, q5, [x9, #64]
    stp     q6, q7, [x9, #96]
    stp     q8, q9, [x9, #128]
    stp     q10, q11, [x9, #160]
    stp     q12, q13, [x9, #192]
    stp     q14, q15, [x9, #224]
    stp     q16, q17, [x9, #256]
    stp     q18, q19, [x9, #288]
    stp     q20, q21, [x9, #320]
    stp     q22, q23, [x9, #352]
    stp     q24, q25, [x9, #384]
    stp     q26, q27, [x9, #416]
    stp     q28, q29, [x9, #448]
    stp     q30, q31, [x9, #480]
    mov     x19, x29
    ldr     x9, [x19, #CTX_HOST_SP]
    mov     sp, x9
    ldr     x9, [sp, #FRAME_FPCR]
    msr     fpcr, x9
    mov     x29, #0
.endm

// Flags, floating-point state and vectors from the context in \base (x9 is used).
.macro LOAD_FP base
    ldr     w9, [\base, #ST_FPCR]
    msr     fpcr, x9
    ldr     w9, [\base, #ST_FPSR]
    msr     fpsr, x9
    ldr     w9, [\base, #ST_NZCV]
    msr     nzcv, x9
    add     x9, \base, #ST_V
    ldp     q0, q1, [x9, #0]
    ldp     q2, q3, [x9, #32]
    ldp     q4, q5, [x9, #64]
    ldp     q6, q7, [x9, #96]
    ldp     q8, q9, [x9, #128]
    ldp     q10, q11, [x9, #160]
    ldp     q12, q13, [x9, #192]
    ldp     q14, q15, [x9, #224]
    ldp     q16, q17, [x9, #256]
    ldp     q18, q19, [x9, #288]
    ldp     q20, q21, [x9, #320]
    ldp     q22, q23, [x9, #352]
    ldp     q24, q25, [x9, #384]
    ldp     q26, q27, [x9, #416]
    ldp     q28, q29, [x9, #448]
    ldp     q30, q31, [x9, #480]
.endm

// void mua3_enter_guest(direct::Ctx* ctx)
// Runs guest code from the context's registers. Returns when the guest comes back to the host: the return stub
// (a guest function called from the host returned), or an exit asked for at a system call or hook.
    .globl  mua3_enter_guest
    .type   mua3_enter_guest, %function
mua3_enter_guest:
    sub     sp, sp, #FRAME
    stp     x19, x20, [sp, #0]
    stp     x21, x22, [sp, #16]
    stp     x23, x24, [sp, #32]
    stp     x25, x26, [sp, #48]
    stp     x27, x28, [sp, #64]
    stp     x29, x30, [sp, #80]
    stp     d8, d9, [sp, #96]
    stp     d10, d11, [sp, #112]
    stp     d12, d13, [sp, #128]
    stp     d14, d15, [sp, #144]
    ldr     x9, [x0, #CTX_HOST_SP]
    mrs     x10, fpcr
    stp     x9, x10, [sp, #FRAME_PREV]
    mov     x9, sp
    str     x9, [x0, #CTX_HOST_SP]
    str     x18, [x0, #CTX_HOST_X18]
    mrs     x9, tpidr_el0
    str     x0, [x9, #TLS_CTX]
    // falls through
    .size   mua3_enter_guest, .-mua3_enter_guest

// x0 = context: every register from it, then to its pc. x17 is the one register that does not get the guest's
// value (it carries the target): callers resume only where the procedure-call scratch registers are dead (a
// function's entry, a return address, a trampoline).
    .type   mua3_resume_guest, %function
mua3_resume_guest:
    mov     x16, x0
    mov     w9, #1
    str     w9, [x16, #CTX_IN_GUEST]
    LOAD_FP x16
    ldr     x9, [x16, #ST_SP]
    mov     sp, x9
    ldr     x17, [x16, #ST_PC]
    ldp     x0, x1, [x16, #0]
    ldp     x2, x3, [x16, #16]
    ldp     x4, x5, [x16, #32]
    ldp     x6, x7, [x16, #48]
    ldp     x8, x9, [x16, #64]
    ldp     x10, x11, [x16, #80]
    ldp     x12, x13, [x16, #96]
    ldp     x14, x15, [x16, #112]
    ldp     x18, x19, [x16, #144]
    ldp     x20, x21, [x16, #160]
    ldp     x22, x23, [x16, #176]
    ldp     x24, x25, [x16, #192]
    ldp     x26, x27, [x16, #208]
    ldp     x28, x29, [x16, #224]
    ldr     x30, [x16, #240]
    ldr     x16, [x16, #128]
    br      x17
    .size   mua3_resume_guest, .-mua3_resume_guest

// x19 = context, guest state saved, on the host stack: back into the mua3_enter_guest call that entered.
    .type   mua3_exit_to_host, %function
mua3_exit_to_host:
    ldr     x9, [x19, #CTX_HOST_SP]
    mov     sp, x9
    ldp     x9, x10, [sp, #FRAME_PREV]
    str     x9, [x19, #CTX_HOST_SP]
    msr     fpcr, x10
    ldp     x21, x22, [sp, #16]
    ldp     x23, x24, [sp, #32]
    ldp     x25, x26, [sp, #48]
    ldp     x27, x28, [sp, #64]
    ldp     x29, x30, [sp, #80]
    ldp     d8, d9, [sp, #96]
    ldp     d10, d11, [sp, #112]
    ldp     d12, d13, [sp, #128]
    ldp     d14, d15, [sp, #144]
    ldp     x19, x20, [sp, #0]
    add     sp, sp, #FRAME
    ret
    .size   mua3_exit_to_host, .-mua3_exit_to_host

// A patched system call (svc, or a counter read: see direct_core.cpp). The site's stub:
//     stp x29, x30, [sp, #-16]! ; ldr x30, =mua3_svc_common ; blr x30 ; ldp x29, x30, [sp], #16 ; b site + 4
// mua3_svc_entry(ctx) handles it and returns 0 (continue after the site), 1 (continue at the context's pc) or
// 2 (leave guest code).
    .globl  mua3_svc_common
    .type   mua3_svc_common, %function
mua3_svc_common:
    SAVE_GUEST
    mov     x0, x19
    bl      mua3_svc_entry
    cbnz    w0, 1f
    // back to the stub: everything from the context, x29 / x30 through the stub's own pop
    mov     x29, x19
    mov     w9, #1
    str     w9, [x29, #CTX_IN_GUEST]
    LOAD_FP x29
    ldr     x9, [x29, #ST_SP]
    sub     x9, x9, #16
    mov     sp, x9
    ldp     x9, x10, [x29, #232]
    stp     x9, x10, [sp]
    ldr     x30, [x29, #CTX_STUB_RET]
    ldp     x0, x1, [x29, #0]
    ldp     x2, x3, [x29, #16]
    ldp     x4, x5, [x29, #32]
    ldp     x6, x7, [x29, #48]
    ldp     x8, x9, [x29, #64]
    ldp     x10, x11, [x29, #80]
    ldp     x12, x13, [x29, #96]
    ldp     x14, x15, [x29, #112]
    ldp     x16, x17, [x29, #128]
    ldp     x18, x19, [x29, #144]
    ldp     x20, x21, [x29, #160]
    ldp     x22, x23, [x29, #176]
    ldp     x24, x25, [x29, #192]
    ldp     x26, x27, [x29, #208]
    ldr     x28, [x29, #224]
    ret
1:  cmp     w0, #1
    b.ne    mua3_exit_to_host
    mov     x0, x19
    b       mua3_resume_guest
    .size   mua3_svc_common, .-mua3_svc_common

// A hooked guest function's entry (the same stub as a system call's, with this target). mua3_hook_entry(ctx) runs
// the host function, which leaves the next guest pc in the context; returns 0 to continue there, else leave.
    .globl  mua3_hook_common
    .type   mua3_hook_common, %function
mua3_hook_common:
    SAVE_GUEST
    mov     x0, x19
    bl      mua3_hook_entry
    cbnz    w0, mua3_exit_to_host
    mov     x0, x19
    b       mua3_resume_guest
    .size   mua3_hook_common, .-mua3_hook_common

// Where a guest function called from the host returns to (its x30).
    .globl  mua3_return_common
    .type   mua3_return_common, %function
mua3_return_common:
    SAVE_GUEST
    b       mua3_exit_to_host
    .size   mua3_return_common, .-mua3_return_common

// void mua3_signal_entry(int sig, siginfo_t* info, void* ucontext)
// Registered with the kernel directly. A fault raised in guest code arrives with the guest's x18: the host's goes
// back in before any host code runs (the kernel restores the interrupted x18 from the signal frame on return).
    .globl  mua3_signal_entry
    .type   mua3_signal_entry, %function
mua3_signal_entry:
    mrs     x9, tpidr_el0
    ldr     x9, [x9, #TLS_CTX]
    cbz     x9, 1f
    ldr     w10, [x9, #CTX_IN_GUEST]
    cbz     w10, 1f
    ldr     x18, [x9, #CTX_HOST_X18]
1:  b       mua3_signal_handler
    .size   mua3_signal_entry, .-mua3_signal_entry
