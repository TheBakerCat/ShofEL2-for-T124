#include "types.h"
#include "t124.h"
#include "dram_loader.h"
#include "tn8_sdram_params.h"

/* Tegra 124 BootROM entry points (Thumb):
 * - 0x00101a14: NvBootColdBootSdramInit() - reads BCT @ 0x40000100,
 *   starts PLLM, waits for lock, calls NvBootSdramInit(0x00105c0c).
 * - 0x00105c9e: NvBootSdramQueryTotalSize() - probes 0x80000100 and
 *   returns MC_EMEM_CFG_0 & 0x3fff (RAM size in MiB).
 * - 0x0010388c: NvBootStrapReadRamCode() - returns RAM_CODE (0..3). */
#define BOOTROM_COLD_SDRAM_INIT    0x00101a14u
#define BOOTROM_SDRAM_QUERY_SIZE   0x00105c9eu
#define BOOTROM_STRAP_RAM_CODE     0x0010388cu

#define BCT_IRAM_BASE              0x40000100u
#define BCT_NUM_SDRAM_SETS_ADDR    (BCT_IRAM_BASE + 0x7f4u)
#define BCT_SDRAM_PARAMS_ADDR      (BCT_IRAM_BASE + 0x7f8u)

#define MC_EMEM_CFG_0              0x70019050u
#define CAR_BASE                   0x60006000u
#define CAR_PLLM_BASE_0            (CAR_BASE + 0x090u)
#define TIMER_US                   0x60005010u
#define PINMUX_BASE                0x70003000u
#define I2C5_BASE                  0x7000d000u
#define EVP_CPU_RESET_VECTOR_0     0x6000f100u
#define PMC_SCRATCH41              0x7000e544u

#define USB_BOUNCE_BUF             ((u8 *)0x40020000u)

typedef void (*ep1_x_imm_t)(void *buffer, u32 size, u32 *num_xfer);
typedef u32 (*u32_fn_t)(void);
typedef void (*jump_fn_t)(void);

static u32 r32(u32 a) { return *(volatile u32 *)a; }
static void w32(u32 a, u32 v) { *(volatile u32 *)a = v; }

static void delay_us(u32 us) {
    u32 start = r32(TIMER_US);
    while ((u32)(r32(TIMER_US) - start) < us) {}
}

/* Minimal PWR_I2C (I2C5 @ 0x7000d000) single-register 8-bit write for TPS65913. */
static void i2c5_init(void) {
    /* PWR_I2C_SCL_PZ6 (0x2b4), PWR_I2C_SDA_PZ7 (0x2b8): func 0, E_INPUT | OD, clear TRISTATE/IO_RESET. */
    w32(PINMUX_BASE + 0x2b4u, (r32(PINMUX_BASE + 0x2b4u) & ~0x17fu) | 0x60u);
    w32(PINMUX_BASE + 0x2b8u, (r32(PINMUX_BASE + 0x2b8u) & ~0x17fu) | 0x60u);

    /* Reset and clock I2C_SLOW (U bit 17) and I2C5 (H bit 15). */
    w32(CAR_BASE + 0x310u, 1u << 17); /* RST_DEV_U_SET */
    w32(CAR_BASE + 0x308u, 1u << 15); /* RST_DEV_H_SET */
    delay_us(5);
    w32(CAR_BASE + 0x128u, (3u << 30) | 1u); /* CLK_SOURCE_I2C5: CLK_M / 2 = 6 MHz */
    w32(CAR_BASE + 0x330u, 1u << 17); /* CLK_ENB_U_SET */
    w32(CAR_BASE + 0x328u, 1u << 15); /* CLK_ENB_H_SET */
    delay_us(5);
    w32(CAR_BASE + 0x314u, 1u << 17); /* RST_DEV_U_CLR */
    w32(CAR_BASE + 0x30cu, 1u << 15); /* RST_DEV_H_CLR */
    delay_us(5);

    w32(I2C5_BASE + 0x6cu, (0x07u << 16) | 1u); /* ~94 kHz */
    w32(I2C5_BASE + 0x00u, 0x2800u); /* NEW_MASTER_FSM | DEBOUNCE_2T */
    w32(I2C5_BASE + 0x8cu, 1u);      /* MSTR_CONFIG_LOAD */
    u32 start = r32(TIMER_US);
    while ((r32(I2C5_BASE + 0x8cu) & 1u) && (u32)(r32(TIMER_US) - start) < 50000u) {}
}

static u32 i2c5_write_reg(u8 addr8, u8 reg, u8 val) {
    w32(I2C5_BASE + 0x04u, (u32)addr8 & ~1u);
    w32(I2C5_BASE + 0x0cu, (u32)reg | ((u32)val << 8));
    w32(I2C5_BASE + 0x00u, 0x2800u | (1u << 1)); /* LENGTH = 2 bytes (1<<1) */
    w32(I2C5_BASE + 0x8cu, 1u);
    u32 start = r32(TIMER_US);
    while ((r32(I2C5_BASE + 0x8cu) & 1u) && (u32)(r32(TIMER_US) - start) < 50000u) {}

    w32(I2C5_BASE + 0x00u, 0x2800u | (1u << 1) | (1u << 9)); /* SEND */
    start = r32(TIMER_US);
    while ((r32(I2C5_BASE + 0x1cu) & 0x100u) && (u32)(r32(TIMER_US) - start) < 50000u) {}
    return r32(I2C5_BASE + 0x1cu);
}

static void pmc_pwrgate_on(u32 part_id) {
    u32 bit = 1u << part_id;
    if ((r32(PMC_BASE + 0x38u) & bit) != 0u) return;
    w32(PMC_BASE + 0x30u, 0x100u | part_id);
    while ((r32(PMC_BASE + 0x38u) & bit) == 0u) {}
}

/* Bring up Cortex-A15 CPU0 (G-cluster) following the Tegra 124 nvtboot sequence. */
static void ccplex_start(u32 entry_addr) {
    u32 diag = 0;

    /* 1. Select G-cluster (clear bit 0 of FLOW_CTLR_CLUSTER_CONTROL_0). */
    w32(FLOW_CTLR_BASE + 0x2cu, r32(FLOW_CTLR_BASE + 0x2cu) & ~1u);

    /* 2. Enable VDD_CPU on TPS65913 Palmas (slave 0xB0 on PWR_I2C) at 1.15 V (0x47). */
    i2c5_init();
    diag |= (i2c5_write_reg(0xb0u, 0xdfu, 0x00u) & 0xfu) << 0;
    diag |= (i2c5_write_reg(0xb0u, 0x20u, 0x01u) & 0xfu) << 4;
    diag |= (i2c5_write_reg(0xb0u, 0x23u, 0x47u) & 0xfu) << 8;

    /* 3. Enable hardware CPU_PWR_REQ and power-good timer in PMC. */
    w32(PMC_BASE + 0xc8u, 0x0007c830u);
    w32(PMC_BASE + 0x00u, (r32(PMC_BASE + 0x00u) & ~0x8000u) | 0x10000u);
    delay_us(2000);

    /* 4. Un-gate CRAIL (0), C0NC (15), CE0 (14) in PMC. */
    pmc_pwrgate_on(0u);
    pmc_pwrgate_on(15u);
    pmc_pwrgate_on(14u);

    /* 5. Perform Cortex-A15 L2/RAM repair (FLOW_CTLR_RAM_REPAIR_0). */
    w32(FLOW_CTLR_BASE + 0x40u, 1u);
    while ((r32(FLOW_CTLR_BASE + 0x40u) & 2u) == 0u) {}

    /* 6. Start PLLX at 696 MHz (12 MHz osc: M=1, N=58, P=0 -> 0x40003a01). */
    w32(CAR_BASE + 0x518u, r32(CAR_BASE + 0x518u) & ~8u); /* clear PLLX IDDQ */
    delay_us(2);
    u32 pllx = (58u << 8) | 1u; /* M=1, N=58, P=0 */
    w32(CAR_BASE + 0x0e0u, pllx | 0x80000000u); /* BYPASS */
    w32(CAR_BASE + 0x0e0u, pllx);
    w32(CAR_BASE + 0x0e4u, r32(CAR_BASE + 0x0e4u) | (1u << 18)); /* LOCK_ENABLE */
    w32(CAR_BASE + 0x0e0u, pllx | 0x40000000u); /* ENABLE */
    while ((r32(CAR_BASE + 0x0e0u) & (1u << 27)) == 0u) {} /* WAIT LOCK */

    /* 7. Clock MSELECT (PLLP / 4 = 102 MHz) and switch CCLK_G to PLLX. */
    w32(CAR_BASE + 0x3b4u, (r32(CAR_BASE + 0x3b4u) & ~0xe00000ffu) | 6u);
    w32(CAR_BASE + 0x360u, r32(CAR_BASE + 0x360u) | 8u); /* CLK_ENB_V_SET: MSELECT */
    w32(CAR_BASE + 0x020u, 0x20008888u); /* CCLK_BURST_POLICY: PLLX_OUT0 */
    w32(CAR_BASE + 0x024u, 0x80000000u); /* SUPER_CCLK_DIVIDER: enable */
    w32(CAR_BASE + 0x320u, 1u);          /* CLK_ENB_L_SET: CPU */
    w32(CAR_BASE + 0x440u, 3u);          /* CLK_ENB_CPUG | CPULP */

    /* 8. Set Cortex-A15 reset vector in EVP and save PMIC init diagnostics. */
    w32(EVP_CPU_RESET_VECTOR_0, entry_addr);
    w32(PMC_SCRATCH41, 0xc0000000u | diag);

    /* 9. Deassert MSELECT, apply Shield Tablet MSELECT_CONFIG_0 (0x03cf4020) and
     * SCLK (PLLP_OUT2 = 204 MHz in all burst states), and release CPUG/CPU0 resets & clocks. */
    w32(CAR_BASE + 0x028u, 0x20003333u); /* SCLK_BURST_POLICY: PLLP_OUT2 (204 MHz) */
    w32(CAR_BASE + 0x358u, r32(CAR_BASE + 0x358u) & ~8u);
    delay_us(2);
    w32(0x50060000u, 0x03cf4020u); /* MSELECT_CONFIG_0 */
    w32(CAR_BASE + 0x45cu, 0x20000000u); /* RST_CPUG_CMPLX_CLR: NONCPURESET */
    w32(CAR_BASE + 0x454u, 0x20000000u); /* CLK_CPUG_CMPLX_CLR */
    w32(CAR_BASE + 0x45cu, 0x41111001u); /* CLR CPU0 + L2 + DBG resets */
    w32(CAR_BASE + 0x454u, 0x41fff00fu); /* Unstop CPU clocks */

    /* 10. Halt BPMP cleanly so Cortex-A15 owns the system. */
    for (;;) {
        w32(FLOW_CTLR_BASE + FLOW_CTLR_HALT_COP_EVENTS_0,
            FLOW_CTLR_HALT_COP_FLOW_MODE_WAITEVENT);
    }
}

static void enter_rcm(void) {
    w32(PMC_BASE + PMC_SCRATCH0, r32(PMC_BASE + PMC_SCRATCH0) | PMC_SCRATCH0_MODE_RCM);
    w32(PMC_BASE + PMC_CNTRL, r32(PMC_BASE + PMC_CNTRL) | PMC_CNTRL_MAIN_RST);
    for (;;) {}
}

static int usb_send(void *buf, u32 len) {
    ep1_x_imm_t fn = (ep1_x_imm_t)(BOOTROM_EP1_IN_WRITE_IMM | 1u);
    u32 done = 0;
    fn(buf, len, &done);
    return done == len ? 0 : -1;
}

static int usb_recv(void *buf, u32 len) {
    ep1_x_imm_t fn = (ep1_x_imm_t)(BOOTROM_EP1_OUT_READ_IMM | 1u);
    u32 done = 0;
    fn(buf, len, &done);
    return done == len ? 0 : -1;
}

static void copy_u32(volatile u32 *dst, const u32 *src, u32 words) {
    for (u32 i = 0; i < words; i++) {
        dst[i] = src[i];
    }
}

static void copy_bytes(u8 *dst, const u8 *src, u32 len) {
    u32 i = 0;
    if ((((uintptr_t)dst | (uintptr_t)src) & 3u) == 0u) {
        u32 *d32 = (u32 *)dst;
        const u32 *s32 = (const u32 *)src;
        u32 words = len >> 2;
        for (u32 w = 0; w < words; w++) d32[w] = s32[w];
        i = words << 2;
    }
    for (; i < len; i++) dst[i] = src[i];
}

static u32 crc32_update(u32 crc, const u8 *data, u32 len) {
    crc = ~crc;
    for (u32 i = 0; i < len; i++) {
        crc ^= (u32)data[i];
        for (u32 b = 0; b < 8; b++) {
            u32 mask = -(crc & 1u);
            crc = (crc >> 1) ^ (0xedb88320u & mask);
        }
    }
    return ~crc;
}

static u32 sdram_init_tn8(void) {
    /* Populate all 4 BCT SdramParams slots in IRAM so any ram_code works. */
    volatile u32 *slot = (volatile u32 *)BCT_SDRAM_PARAMS_ADDR;
    for (u32 i = 0; i < 4; i++) {
        copy_u32(slot + i * TN8_SDRAM_PARAMS_WORDS, tn8_sdram_params, TN8_SDRAM_PARAMS_WORDS);
    }
    w32(BCT_NUM_SDRAM_SETS_ADDR, 4u);

    u32_fn_t init_fn = (u32_fn_t)(BOOTROM_COLD_SDRAM_INIT | 1u);
    return init_fn();
}

static u32 sdram_probe(u32 ram_mb, u32 *out_mask) {
    static const u32 addrs[8] = {
        0x80000000u, 0x81000000u, 0x88000000u, 0x90000000u,
        0xa0000000u, 0xc0000000u, 0xe0000000u, 0xfffff000u,
    };
    u32 mask = 0, pass = 0;
    if (ram_mb == 0) {
        *out_mask = 0;
        return 0;
    }
    u32 max_off = (ram_mb >= 2048u) ? 0x7fffffffu : ((ram_mb << 20) - 1u);

    /* Phase 1: write distinct patterns to all test addresses (catches aliasing). */
    for (u32 i = 0; i < 8; i++) {
        if ((addrs[i] - DRAM_BASE) > max_off) continue;
        mask |= (1u << i);
        w32(addrs[i] + 0u, 0xa55a0001u ^ (i * 0x11111111u));
        w32(addrs[i] + 4u, 0x5aa5fffeu ^ (i * 0x01234567u));
    }

    /* Phase 2: read back and invert. */
    for (u32 i = 0; i < 8; i++) {
        if (!(mask & (1u << i))) continue;
        u32 e0 = 0xa55a0001u ^ (i * 0x11111111u);
        u32 e1 = 0x5aa5fffeu ^ (i * 0x01234567u);
        if (r32(addrs[i] + 0u) == e0 && r32(addrs[i] + 4u) == e1) {
            w32(addrs[i] + 0u, ~e0);
            w32(addrs[i] + 4u, ~e1);
            if (r32(addrs[i] + 0u) == ~e0 && r32(addrs[i] + 4u) == ~e1) {
                pass |= (1u << i);
            }
        }
    }

    *out_mask = mask;
    return pass;
}

__attribute__((used, noinline))
static void run(void) {
    struct dram_loader_status st;
    struct dram_loader_cmd cmd;
    struct dram_loader_ack ack;

    u32_fn_t ram_code_fn = (u32_fn_t)(BOOTROM_STRAP_RAM_CODE | 1u);
    u32_fn_t query_sz_fn = (u32_fn_t)(BOOTROM_SDRAM_QUERY_SIZE | 1u);

    st.magic = DRAM_LOADER_MAGIC;
    st.ram_code = ram_code_fn();
    st.init_rc = sdram_init_tn8();
    st.ram_mb = (st.init_rc == 0) ? query_sz_fn() : 0u;
    st.emem_cfg = r32(MC_EMEM_CFG_0);
    st.pllm_base = r32(CAR_PLLM_BASE_0);
    st.test_pass = sdram_probe(st.ram_mb, &st.test_mask);

    if (usb_send(&st, sizeof(st)) != 0) enter_rcm();
    if (usb_recv(&cmd, sizeof(cmd)) != 0) enter_rcm();

    if (cmd.cmd == DRAM_CMD_TEST_REBOOT) {
        enter_rcm();
    }

    ack.magic = DRAM_LOADER_ACK_MAGIC;
    ack.status = DRAM_ERR_OK;
    ack.received_bytes = 0;
    ack.actual_crc32 = 0;

    if (st.init_rc != 0 || st.ram_mb == 0 || st.test_pass != st.test_mask) {
        ack.status = DRAM_ERR_SDRAM_FAIL;
        (void)usb_send(&ack, sizeof(ack));
        enter_rcm();
    }

    if (cmd.cmd != DRAM_CMD_EXEC_BPMP && cmd.cmd != DRAM_CMD_EXEC_CCPLEX) {
        ack.status = DRAM_ERR_BAD_CMD;
        (void)usb_send(&ack, sizeof(ack));
        enter_rcm();
    }

    /* Validate target load range stays strictly inside DRAM. */
    if (cmd.size == 0 || cmd.load_addr < DRAM_BASE ||
        (cmd.load_addr - DRAM_BASE) > (DRAM_END - DRAM_BASE) ||
        cmd.size > (DRAM_END - cmd.load_addr + 1u)) {
        ack.status = DRAM_ERR_BAD_RANGE;
        (void)usb_send(&ack, sizeof(ack));
        enter_rcm();
    }

    u32 remaining = cmd.size;
    u32 dst = cmd.load_addr;
    u32 crc = 0;
    while (remaining > 0) {
        u32 chunk = remaining > DRAM_LOADER_CHUNK ? DRAM_LOADER_CHUNK : remaining;
        if (usb_recv(USB_BOUNCE_BUF, chunk) != 0) {
            ack.status = DRAM_ERR_USB_XFER;
            ack.actual_crc32 = crc;
            (void)usb_send(&ack, sizeof(ack));
            enter_rcm();
        }
        copy_bytes((u8 *)dst, USB_BOUNCE_BUF, chunk);
        crc = crc32_update(crc, (const u8 *)dst, chunk);
        dst += chunk;
        remaining -= chunk;
        ack.received_bytes += chunk;
    }

    ack.actual_crc32 = crc;
    if (crc != cmd.expected_crc32) {
        ack.status = DRAM_ERR_CRC_MISMATCH;
        (void)usb_send(&ack, sizeof(ack));
        enter_rcm();
    }

    (void)usb_send(&ack, sizeof(ack));

    if (cmd.cmd == DRAM_CMD_EXEC_CCPLEX) {
        ccplex_start(cmd.entry_addr);
    }

    jump_fn_t entry_fn = (jump_fn_t)cmd.entry_addr;
    entry_fn();
    enter_rcm();
}

__attribute__((naked, section(".init")))
void entry(void) {
    __asm__ volatile ("ldr r0, =0x4003f000\n\tmov sp, r0\n\tbl run\n\tb .");
}
