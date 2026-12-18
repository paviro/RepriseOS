/* SPDX-License-Identifier: GPL-3.0-only */
/* Pager prototype: abort entry and the task-side trampoline for payload/rvx/pager.c. */

.syntax unified
.cpu arm926ej-s
.arm
.text

#define PENDING_FAR 4
#define PENDING_PC 8
#define PENDING_CPSR 12
#define PENDING_BUSY 16

.global pager_write_spsr
.type pager_write_spsr,%function
pager_write_spsr:
    msr spsr_cxsf, r0
    bx lr

/* pager_clean_invalidate(start, end): clean and invalidate D-cache lines by address,
 * drain the write buffer. */
.global pager_clean_invalidate
.type pager_clean_invalidate,%function
pager_clean_invalidate:
    bic r0, r0, #31
1:
    mcr p15, 0, r0, c7, c14, 1
    add r0, r0, #32
    cmp r0, r1
    blo 1b
    mov r0, #0
    mcr p15, 0, r0, c7, c10, 4
    bx lr

.macro helper name
.global \name
.type \name,%function
\name:
.endm

helper probe_read_dfsr
    mrc p15, 0, r0, c5, c0, 0
    bx lr
helper probe_read_dfar
    mrc p15, 0, r0, c6, c0, 0
    bx lr
helper probe_read_spsr
    mrs r0, spsr
    bx lr
helper probe_clean
    bic r0, r0, #31
1:  mcr p15, 0, r0, c7, c10, 1
    add r0, r0, #32
    cmp r0, r1
    blo 1b
    mov r0, #0
    mcr p15, 0, r0, c7, c10, 4
    bx lr
helper probe_tlb_flush_entry
    mcr p15, 0, r0, c8, c7, 1
    bx lr
helper probe_tlb_flush_all
    mov r0, #0
    mcr p15, 0, r0, c8, c7, 0
    bx lr

/* The faulting SVC task resumes here, IRQs masked, with its own registers. Frame on
 * its stack: r0-r12, lr, then the original CPSR and PC. pager_fill may block. */
.global pager_trampoline
.type pager_trampoline,%function
pager_trampoline:
    sub sp, sp, #8
    push {r0-r12, lr}
    ldr r4, =pager_state
    ldr r4, [r4]
    ldr r0, [r4, #PENDING_PC]
    str r0, [sp, #60]
    ldr r1, [r4, #PENDING_CPSR]
    str r1, [sp, #56]
    ldr r0, [r4, #PENDING_FAR]
    mov r2, #0
    str r2, [r4, #PENDING_BUSY]
    mrs r2, cpsr
    bic r2, r2, #0xc0
    and r3, r1, #0xc0
    orr r2, r2, r3
    msr cpsr_c, r2
    ldr r1, [sp, #52]
    ldr r2, [sp, #60]
    ldr r3, =pager_fill
    blx r3
    mrs r2, cpsr
    orr r2, r2, #0xc0
    msr cpsr_c, r2
    ldr r0, [sp, #56]
    msr spsr_cxsf, r0
    pop {r0-r12, lr}
    add sp, sp, #4
    ldmfd sp!, {pc}^