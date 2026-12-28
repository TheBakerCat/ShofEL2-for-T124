#ifndef BOOT_DUMP_H
#define BOOT_DUMP_H

/* Little-endian words on the USB wire. Data is emitted without host requests. */
#define BOOT_DUMP_MAGIC 0x31445442u /* BTD1 */
#define BOOT_DUMP_SECTOR_SIZE 512u
#define BOOT_DUMP_CHUNK_SECTORS 8u
#define BOOT_DUMP_PASSES 2u

/* Header is followed by 512 bytes of EXT_CSD only when status is zero. */
struct boot_dump_header {
    unsigned int magic;
    unsigned int status;
    unsigned int stage;
    unsigned int controller_status;
    unsigned int boot_sectors;
    unsigned int sector_size;
    unsigned int chunk_sectors;
    unsigned int passes;
};

/* Records are ordered by pass, partition (0 = boot0, 1 = boot1), sector.
 * A successful record is followed by count * 512 bytes. A failed record
 * has count == 0, no data, and ends the stream. */
struct boot_dump_record {
    unsigned int status;
    unsigned int stage;
    unsigned int controller_status;
    unsigned int pass;
    unsigned int partition;
    unsigned int sector;
    unsigned int count;
};

#endif
