#include "types.h"
#include "t124.h"
#include "boot_dump.h"

/* SDHCI offsets and Tegra124 clock/pad registers. Pinmux indices 150-159
 * and function 0 are from coreboot's tegra124/include/soc/pinmux.h;
 * clock and calibration sequence follows the Tegra SDHCI conventions.
 * The board's eMMC power rail is left at its existing RCM setting. */
#define SD 0x700b0600u
#define CAR 0x60006000u
#define TIMER 0x60005010u
#define PINMUX 0x70003000u
#define BUF ((u32 *)0x40020000u)
#define IRQ_ERROR 0xffff8000u
#define R1_ERRORS 0xfdffa080u
#define RCA 0x00010000u
#define LIMIT 1000000u

enum { ST_CLOCK = 1, ST_CAL, ST_CMD0, ST_CMD1, ST_CMD2, ST_CMD3,
       ST_CMD7, ST_EXT_CSD, ST_SIZE, ST_SWITCH, ST_READ, ST_RESTORE,
       ST_USB };
enum { E_TIMEOUT = 1, E_CONTROLLER, E_CARD, E_UNSUPPORTED, E_USB };
static u32 error, stage, snapshot;
static u8 original_config;
static u32 have_config, possibly_switched;

typedef void (*usb_fn)(void *, u32, u32 *);
static u32 r32(u32 a) { return *(volatile u32 *)a; }
static void w32(u32 a, u32 v) { *(volatile u32 *)a = v; }
static u16 r16(u32 a) { return *(volatile u16 *)a; }
static void w16(u32 a, u16 v) { *(volatile u16 *)a = v; }
static u8 r8(u32 a) { return *(volatile u8 *)a; }
static void w8(u32 a, u8 v) { *(volatile u8 *)a = v; }
static int expired(u32 start, u32 us) { return (u32)(r32(TIMER) - start) >= us; }
static void delay_us(u32 us) { u32 start = r32(TIMER); while (!expired(start, us)) {} }
static int fail(u32 code) { error = code; snapshot = r32(SD + 0x30); return -1; }

static int usb_send(void *p, u32 n)
{
    usb_fn send = (usb_fn)(BOOTROM_EP1_IN_WRITE_IMM | 1u);
    u32 done = 0;
    send(p, n, &done);
    return done == n ? 0 : -1;
}
static void reboot(void)
{
    w32(PMC_BASE + PMC_SCRATCH0, r32(PMC_BASE + PMC_SCRATCH0) | PMC_SCRATCH0_MODE_RCM);
    w32(PMC_BASE + PMC_CNTRL, r32(PMC_BASE + PMC_CNTRL) | PMC_CNTRL_MAIN_RST);
    for (;;) {}
}
static int wait_irq(u32 mask, u32 timeout)
{
    u32 start = r32(TIMER), s;
    do {
        s = r32(SD + 0x30);
        if (s & IRQ_ERROR) return fail(E_CONTROLLER);
        if (s & mask) { w32(SD + 0x30, mask); return 0; }
    } while (!expired(start, timeout));
    return fail(E_TIMEOUT);
}
static int reset_lines(void)
{
    u32 start;
    w8(SD + 0x2f, 6);
    start = r32(TIMER);
    while (r8(SD + 0x2f) & 6) if (expired(start, LIMIT)) return fail(E_TIMEOUT);
    w32(SD + 0x30, 0xffffffffu);
    return 0;
}
/* cmd is the SDHCI command register, mode the transfer-mode register.
 * r1 selects commands whose response contains the eMMC R1 error bits. */
static int command(u32 cmd, u32 arg, u32 mode, int r1)
{
    u32 start = r32(TIMER), busy = 1u;
    if ((cmd & 3u) == 3u || (cmd & 0x20u)) busy |= 2u;
    while (r32(SD + 0x24) & busy) if (expired(start, LIMIT)) return fail(E_TIMEOUT);
    w32(SD + 0x30, 0xffffffffu);
    w32(SD + 0x08, arg);
    w32(SD + 0x0c, (cmd << 16) | mode);
    if (wait_irq(1, LIMIT)) return -1;
    if (r1 && (r32(SD + 0x10) & R1_ERRORS)) return fail(E_CARD);
    if ((cmd & 3u) == 3u) {
        start = r32(TIMER);
        while (r32(SD + 0x24) & 2u) {
            if (r32(SD + 0x30) & IRQ_ERROR) return fail(E_CONTROLLER);
            if (expired(start, 5000000u)) return fail(E_TIMEOUT);
        }
    }
    return 0;
}
static int read_block(u32 cmd, u32 arg, u32 *out)
{
    u32 i;
    w16(SD + 0x04, 512);
    w16(SD + 0x06, 1);
    if (command(cmd, arg, 0x10, 1)) return -1;
    if (wait_irq(0x20, LIMIT)) return -1;
    for (i = 0; i < 128; i++) out[i] = r32(SD + 0x20);
    return wait_irq(2, LIMIT);
}
static int ext_csd(void) { return read_block(0x083a, 0, BUF); }
static int switch_config(u8 value)
{
    if (command(0x061b, 0x03b30000u | ((u32)value << 8), 0, 1)) return -1;
    if (command(0x0d1a, RCA, 0, 1)) return -1;
    return 0;
}
static int restore(void)
{
    if (!have_config || !possibly_switched) return 0;
    stage = ST_RESTORE;
    /* Abort a failed data transfer before attempting the partition switch. */
    if (reset_lines()) return -1;
    if (switch_config(original_config)) return -1;
    if (ext_csd()) return -1;
    if (((u8 *)BUF)[179] != original_config) return fail(E_CARD);
    possibly_switched = 0;
    return 0;
}
static int initialize(void)
{
    u32 i, v, start;
    stage = ST_CLOCK;
    /* CLK, CMD and DAT0..7: SDMMC4 function, no tristate, clear IO_RESET/OD,
     * input enabled (including CLK loopback) and pull-ups, matching BootROM. */
    for (i = 150; i <= 159; i++) {
        u32 a = PINMUX + i * 4u;
        v = (r32(a) & ~0x17fu) | 0x28u;
        w32(a, v);
    }
    w32(CAR + 0x300, 1u << 15);
    delay_us(5);
    w32(CAR + 0x164, 0x20); /* PLLP / 17: nominal 24 MHz */
    w32(CAR + 0x320, 1u << 15);
    delay_us(5);
    w32(CAR + 0x304, 1u << 15);
    delay_us(5);
    w8(SD + 0x2f, 1);
    start = r32(TIMER);
    while (r8(SD + 0x2f) & 1) if (expired(start, LIMIT)) return fail(E_TIMEOUT);
    stage = ST_CAL;
    w32(SD + 0x1e0, r32(SD + 0x1e0) | 0x80000000u);
    w32(SD + 0x1e4, r32(SD + 0x1e4) | 0xa0000000u);
    delay_us(1);
    start = r32(TIMER);
    while (r32(SD + 0x1ec) & 0x80000000u) {
        if (expired(start, LIMIT)) {
            w32(SD + 0x1e0, r32(SD + 0x1e0) & ~0x80000000u);
            return fail(E_TIMEOUT);
        }
    }
    w32(SD + 0x1e0, r32(SD + 0x1e0) & ~0x80000000u);
    stage = ST_CLOCK;
    w8(SD + 0x28, 0); /* 1-bit, PIO */
    v = r32(SD + 0x40);
    w8(SD + 0x29, (v & (1u << 24)) ? 0x0e : (v & (1u << 25)) ? 0x0c : 0x0a);
    w8(SD + 0x29, r8(SD + 0x29) | 1u);
    w8(SD + 0x2e, 0x0e);
    w32(SD + 0x34, 0x00ff0033u);
    w32(SD + 0x38, 0);
    w16(SD + 0x2c, 0x2001); /* divide by 64, 375 kHz */
    start = r32(TIMER);
    while (!(r16(SD + 0x2c) & 2)) if (expired(start, LIMIT)) return fail(E_TIMEOUT);
    w16(SD + 0x2c, r16(SD + 0x2c) | 4);
    delay_us(1000);
    stage = ST_CMD0;
    if (command(0x0000, 0, 0, 0)) return -1;
    delay_us(1000);
    stage = ST_CMD1;
    start = r32(TIMER);
    do {
        if (command(0x0102, 0x40ff8080u, 0, 0)) return -1;
        v = r32(SD + 0x10);
        if (v & 0x80000000u) break;
        delay_us(1000);
    } while (!expired(start, 2000000u));
    if (!(v & 0x80000000u)) return fail(E_TIMEOUT);
    if (!(v & 0x40000000u)) return fail(E_UNSUPPORTED);
    stage = ST_CMD2;
    if (command(0x0209, 0, 0, 0)) return -1;
    stage = ST_CMD3;
    if (command(0x031a, RCA, 0, 1)) return -1;
    stage = ST_CMD7;
    if (command(0x071b, RCA, 0, 1)) return -1;
    stage = ST_CLOCK;
    w16(SD + 0x2c, r16(SD + 0x2c) & ~4u);
    w16(SD + 0x2c, 0x0101); /* divide by 2, 12 MHz */
    start = r32(TIMER);
    while (!(r16(SD + 0x2c) & 2)) if (expired(start, LIMIT)) return fail(E_TIMEOUT);
    w16(SD + 0x2c, r16(SD + 0x2c) | 4);
    delay_us(100);
    stage = ST_EXT_CSD;
    if (ext_csd()) return -1;
    original_config = ((u8 *)BUF)[179];
    have_config = 1;
    stage = ST_SIZE;
    if (!((u8 *)BUF)[226] || ((u8 *)BUF)[192] < 3) return fail(E_UNSUPPORTED);
    return 0;
}
__attribute__((used, noinline)) static void run(void)
{
    struct boot_dump_header h;
    struct boot_dump_record rec;
    u32 sectors = 0, pass = 0, part = 0, sector = 0, count, i;
    error = stage = snapshot = have_config = possibly_switched = 0;
    if (!initialize()) sectors = (u32)((u8 *)BUF)[226] * 256u;
    h.magic = BOOT_DUMP_MAGIC; h.status = error; h.stage = stage;
    h.controller_status = snapshot; h.boot_sectors = sectors;
    h.sector_size = 512; h.chunk_sectors = 8; h.passes = 2;
    if (usb_send(&h, sizeof(h))) goto done;
    if (error) goto done;
    if (usb_send(BUF, 512)) goto done;
    for (pass = 0; pass < BOOT_DUMP_PASSES; pass++) {
        for (part = 0; part < 2; part++) {
            stage = ST_SWITCH;
            /* The command may reach the card even if its response is lost. */
            possibly_switched = 1;
            if (switch_config((original_config & ~7u) | (part + 1u))) goto failed;
            for (sector = 0; sector < sectors; sector += count) {
                count = sectors - sector;
                if (count > BOOT_DUMP_CHUNK_SECTORS) count = BOOT_DUMP_CHUNK_SECTORS;
                stage = ST_READ;
                for (i = 0; i < count; i++)
                    if (read_block(0x113a, sector + i, BUF + i * 128u)) goto failed;
                rec.status = rec.stage = rec.controller_status = 0;
                rec.pass = pass; rec.partition = part; rec.sector = sector; rec.count = count;
                if (usb_send(&rec, sizeof(rec)) || usb_send(BUF, count * 512u)) goto done;
            }
        }
    }
    if (restore()) goto failed;
    rec.status = rec.stage = rec.controller_status = 0;
    rec.pass = BOOT_DUMP_PASSES; rec.partition = rec.sector = rec.count = 0;
    (void)usb_send(&rec, sizeof(rec));
    goto done;
failed:
    {
        u32 saved_error = error, saved_stage = stage, saved_snapshot = snapshot;
        if (!restore()) { error = saved_error; stage = saved_stage; snapshot = saved_snapshot; }
        rec.status = error; rec.stage = stage; rec.controller_status = snapshot;
        rec.pass = pass; rec.partition = part; rec.sector = sector; rec.count = 0;
        (void)usb_send(&rec, sizeof(rec));
    }
done:
    (void)restore();
    reboot();
}
/* No compiler-generated prologue may use the ROM stack before changing SP. */
__attribute__((naked, section(".init"))) void entry(void)
{
    __asm__ volatile ("ldr r0, =0x4003f000\n\tmov sp, r0\n\tbl run\n\tb .");
}
