#ifndef _DRAM_LOADER_HOST_H_
#define _DRAM_LOADER_HOST_H_

#include <stdint.h>

int dram_loader_test(int rcm_usb);
int dram_loader_exec(int rcm_usb, const char *filename, uint32_t load_addr,
                     uint32_t entry_addr, uint32_t cmd);

#endif
