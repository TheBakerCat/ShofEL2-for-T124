#ifndef _DRAM_LOADER_H_
#define _DRAM_LOADER_H_

#define DRAM_LOADER_MAGIC     0x314c5244u /* DRL1 */
#define DRAM_LOADER_ACK_MAGIC 0x324c5244u /* DRL2 */
#define DRAM_LOADER_CHUNK     0x1000u

#define DRAM_BASE             0x80000000u
#define DRAM_END              0xffffffffu

enum {
    DRAM_CMD_TEST_REBOOT = 0,
    DRAM_CMD_EXEC_BPMP   = 1,
    DRAM_CMD_EXEC_CCPLEX = 2,
};

enum {
    DRAM_ERR_OK           = 0,
    DRAM_ERR_SDRAM_FAIL   = 1,
    DRAM_ERR_BAD_CMD      = 2,
    DRAM_ERR_BAD_RANGE    = 3,
    DRAM_ERR_USB_XFER     = 4,
    DRAM_ERR_CRC_MISMATCH = 5,
};

struct dram_loader_status {
    unsigned int magic;
    unsigned int init_rc;
    unsigned int ram_mb;
    unsigned int ram_code;
    unsigned int test_mask;
    unsigned int test_pass;
    unsigned int emem_cfg;
    unsigned int pllm_base;
};

struct dram_loader_cmd {
    unsigned int cmd;
    unsigned int load_addr;
    unsigned int entry_addr;
    unsigned int size;
    unsigned int expected_crc32;
};

struct dram_loader_ack {
    unsigned int magic;
    unsigned int status;
    unsigned int received_bytes;
    unsigned int actual_crc32;
};

#endif
