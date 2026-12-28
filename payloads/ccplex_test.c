#include "types.h"
#include "t124.h"

/* Runs on Cortex-A15 CPU0 in DRAM at 0x80100000.
 * Writes proof of ARMv7 Cortex-A15 execution (MIDR, MPIDR, CPSR, DRAM self-check)
 * to PMC_SCRATCH42..46 (0x7000e548..0x7000e558) and reboots cleanly back to RCM. */
#define PMC_SCRATCH42 0x7000e548u
#define PMC_SCRATCH43 0x7000e54cu
#define PMC_SCRATCH44 0x7000e550u
#define PMC_SCRATCH45 0x7000e554u
#define PMC_SCRATCH46 0x7000e558u

static inline u32 r32(u32 a) { return *(volatile u32 *)a; }
static inline void w32(u32 a, u32 v) { *(volatile u32 *)a = v; }

__attribute__((used, noinline))
static void ccplex_main(void) {
    u32 midr = 0, mpidr = 0, cpsr = 0;
    __asm__ volatile ("mrc p15, 0, %0, c0, c0, 0" : "=r"(midr));
    __asm__ volatile ("mrc p15, 0, %0, c0, c0, 5" : "=r"(mpidr));
    __asm__ volatile ("mrs %0, cpsr" : "=r"(cpsr));

    /* Quick DRAM write/readback from Cortex-A15 at 0x90000000 and 0xF0000000. */
    w32(0x90000000u, 0xcafebabeu);
    w32(0xf0000000u, 0x12345678u);
    u32 dram_ok = (r32(0x90000000u) == 0xcafebabeu && r32(0xf0000000u) == 0x12345678u) ? 1u : 0u;

    w32(PMC_SCRATCH42, 0x41313521u); /* "A15!" */
    w32(PMC_SCRATCH43, midr);
    w32(PMC_SCRATCH44, mpidr);
    w32(PMC_SCRATCH45, cpsr);
    w32(PMC_SCRATCH46, 0xa1500000u | dram_ok);

    /* Reboot cleanly back to RCM. */
    w32(PMC_BASE + PMC_SCRATCH0, r32(PMC_BASE + PMC_SCRATCH0) | PMC_SCRATCH0_MODE_RCM);
    w32(PMC_BASE + PMC_CNTRL, r32(PMC_BASE + PMC_CNTRL) | PMC_CNTRL_MAIN_RST);
    for (;;) {}
}

__attribute__((naked, section(".init")))
void _start(void) {
    __asm__ volatile (
        "msr cpsr_c, #0xd3\n\t"      /* SVC mode, IRQ/FIQ masked */
        "ldr sp, =0x80200000\n\t"    /* 1 MiB stack in DRAM */
        "bl ccplex_main\n\t"
        "b .\n\t"
    );
}
